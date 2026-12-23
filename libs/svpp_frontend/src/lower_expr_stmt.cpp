/**
 * @file lower_expr_stmt.cpp
 * @brief Expression-statement lowering for system tasks, OOP/HVL void calls, and task invocations
 * (`Lowerer::LowerExprAsStmt`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::optional<ir::DisplayKind> SeverityTaskKind(std::string_view name) {
  if (name == "$fatal")
    return ir::DisplayKind::kFatal;
  if (name == "$error")
    return ir::DisplayKind::kError;
  if (name == "$warning")
    return ir::DisplayKind::kWarning;
  if (name == "$info")
    return ir::DisplayKind::kInfo;
  return std::nullopt;
}

}  // namespace

Result<ir::IrStmtPtr> Lowerer::LowerExprAsStmt(const lang::Expr& expr, std::optional<size_t> sidx,
                                               LocalFrameBuilder* fb, const std::string& pkg_ctx) {
  // 0. `void'(expr);` — unwrap void cast statement (e.g. `void'(obj.randomize());`).
  // IEEE 1800-2023 §6.24.2: `void'($cast(dst, src))` invokes the function form of `$cast` and
  // discards its boolean return value without raising a runtime error on type/enum mismatch.
  if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node);
      cast != nullptr && cast->target_type == "void" && cast->operand != nullptr) {
    if (const auto* inner_call = std::get_if<lang::CallExpr>(&cast->operand->node);
        inner_call != nullptr && inner_call->args.size() >= 2 && inner_call->args[0] != nullptr &&
        inner_call->args[1] != nullptr) {
      if (const auto* cid = std::get_if<lang::IdentExpr>(&inner_call->callee->node);
          cid != nullptr && cid->name == "$cast") {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst, LowerLvalue(*inner_call->args[0], sidx, fb));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr src,
                              LowerExpr(*inner_call->args[1], sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node =
                ir::CastIrStmt{
                    .dest = std::move(dst), .src = std::move(src), .silent_on_fail = true},
            .loc = expr.loc,
        });
      }
    }
    return LowerExprAsStmt(*cast->operand, sidx, fb, pkg_ctx);
  }

  // 0b. §7.12 in-place array ordering statement (`sort`, `rsort`, `reverse`, `shuffle`).
  if (auto am_stmt = TryLowerArrayMethodStmt(expr, sidx, fb, pkg_ctx, expr.loc);
      am_stmt.has_value()) {
    return std::move(*am_stmt);
  }

  // 1. `i++` / `i--` / `++i` / `--i` desugared into `i = i +/- 1`.
  if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node);
      u != nullptr && (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc ||
                       u->op == lang::UnaryOp::kPostDec || u->op == lang::UnaryOp::kPreDec)) {
    const bool is_inc = (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc);
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*u->operand, sidx, fb));
    SVPP_RETURN_IF_ERROR(CheckProceduralTarget(lhs, u->operand->loc));
    SVPP_RETURN_IF_ERROR(CheckEnumAssignment(lhs, expr, true, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerExpr(*u->operand, sidx, fb, nullptr, pkg_ctx));
    auto one = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(32, 1, true)},
        .loc = expr.loc,
    });
    auto rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = is_inc ? ir::IrBinaryOp::kAdd : ir::IrBinaryOp::kSub,
                                 .lhs = std::move(cur),
                                 .rhs = std::move(one)},
        .loc = expr.loc,
    });
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.non_blocking = false,
                                 .lhs = std::move(lhs),
                                 .rhs = std::move(rhs),
                                 .intra_delay = nullptr},
        .loc = expr.loc,
    });
  }

  // IEEE 1800-2023 §20.10. An omitted argument list has the same severity
  // and control flow as an empty one. Emit the call site when no message
  // was supplied. Keep the path separate from the display format string.
  const auto* call = std::get_if<lang::CallExpr>(&expr.node);
  if (call == nullptr || call->args.empty()) {
    const auto& callee = call == nullptr ? expr : *call->callee;
    if (const auto* id = std::get_if<lang::IdentExpr>(&callee.node); id != nullptr) {
      if (const auto severity = SeverityTaskKind(id->name)) {
        ir::DisplayIrStmt ds{.kind = *severity};
        ds.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::StringConstExpr{.value = "%s: " + id->name}, .loc = expr.loc}));
        ds.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::StringConstExpr{.value = sources_.FormatLoc(expr.loc)}, .loc = expr.loc}));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds), .loc = expr.loc});
      }
    }
  }

  // 1b. IEEE 1800-2023 §20.11 Runtime Assertion Control tasks (`$asserton`, `$assertoff`,
  // `$assertkill`, `$assertpasson/off`, `$assertfailon/off`, `$assertnonvacuouson`,
  // `$assertvacuousoff`, `$assertcontrol`) — both parenthesized and paren-less forms.
  if (auto ac_stmt = TryLowerAssertControlStmt(expr, sidx, fb, pkg_ctx); ac_stmt.has_value()) {
    return std::move(*ac_stmt);
  }

  // 2. Paren-less system tasks, class/module task calls, and member calls (`p.kill;`, `m_hb;`).
  if (auto parenless = TryLowerParenlessExprAsStmt(expr, sidx, fb, pkg_ctx);
      parenless.has_value()) {
    return std::move(*parenless);
  }

  // 3. Call expression (`$display(...)`, `$readmemh(...)`, `s1.latch_write()`,
  // `split_nibbles(...)`).
  if (call != nullptr) {
    // System tasks.
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && !cid->name.empty() && cid->name[0] == '$') {
      if (cid->name == "$finish" || cid->name == "$stop" || cid->name == "$exit") {
        ir::FinishIrStmt fin{
            .is_stop = (cid->name == "$stop"),
            .is_exit = (cid->name == "$exit"),
            .diag_level = nullptr,
        };
        if (!fin.is_exit && !call->args.empty() && call->args[0] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(fin.diag_level,
                                LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = std::move(fin),
            .loc = expr.loc,
        });
      }
      const auto severity = SeverityTaskKind(cid->name);
      if (cid->name == "$display" || cid->name == "$write" || cid->name == "$strobe" ||
          cid->name == "$monitor" || cid->name == "$monitoron" || cid->name == "$monitoroff" ||
          severity.has_value()) {
        ir::DisplayIrStmt ds;
        if (cid->name == "$write")
          ds.kind = ir::DisplayKind::kWrite;
        else if (cid->name == "$strobe")
          ds.kind = ir::DisplayKind::kStrobe;
        else if (cid->name == "$monitor")
          ds.kind = ir::DisplayKind::kMonitor;
        else if (cid->name == "$monitoron")
          ds.kind = ir::DisplayKind::kMonitorOn;
        else if (cid->name == "$monitoroff")
          ds.kind = ir::DisplayKind::kMonitorOff;
        else if (severity)
          ds.kind = *severity;
        for (const lang::ExprPtr& a : call->args) {
          if (a == nullptr) {
            // IEEE 1800 §21.2.1: a null argument in $display/$write/$strobe/$monitor displays a
            // single space character.
            ds.args.push_back(std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::StringConstExpr{.value = " "}, .loc = expr.loc}));
            continue;
          }
          ir::IrExprPtr ia;
          if (auto arr_fmt = TryLowerFormatArgExpr(*a, sidx, fb, pkg_ctx); arr_fmt.has_value()) {
            SVPP_ASSIGN_OR_RETURN(ia, std::move(*arr_fmt));
          } else {
            SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
            AttachFormatPrintInfo(*ia, *a, sidx, fb);
          }
          ds.args.push_back(std::move(ia));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds), .loc = expr.loc});
      }
      if ((cid->name == "$swrite" || cid->name == "$sformat") && call->args.size() >= 2 &&
          call->args[0] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst_lv, LowerLvalue(*call->args[0], sidx, fb));
        ir::SysFuncIrExpr sf;
        sf.kind = ir::SysFuncKind::kSformatf;
        for (size_t ai = 1; ai < call->args.size(); ++ai) {
          if (call->args[ai] == nullptr) {
            sf.args.push_back(std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::StringConstExpr{.value = " "}, .loc = expr.loc}));
            continue;
          }
          ir::IrExprPtr ia;
          if (auto arr_fmt = TryLowerFormatArgExpr(*call->args[ai], sidx, fb, pkg_ctx);
              arr_fmt.has_value()) {
            SVPP_ASSIGN_OR_RETURN(ia, std::move(*arr_fmt));
          } else {
            SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*call->args[ai], sidx, fb, nullptr, pkg_ctx));
            AttachFormatPrintInfo(*ia, *call->args[ai], sidx, fb);
          }
          sf.args.push_back(std::move(ia));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node =
                ir::AssignIrStmt{
                    .non_blocking = false,
                    .lhs = std::move(dst_lv),
                    .rhs = std::make_unique<ir::IrExpr>(
                        ir::IrExpr{.node = std::move(sf), .loc = expr.loc}),
                    .intra_delay = nullptr,
                },
            .loc = expr.loc,
        });
      }
      if (cid->name == "$readmemh" || cid->name == "$readmemb") {
        if (call->args.size() < 2 || call->args[0] == nullptr || call->args[1] == nullptr) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("{} requires at least 2 arguments", cid->name), expr.loc));
        }
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr fname,
                              LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
        const auto* aid_expr = std::get_if<lang::IdentExpr>(&call->args[1]->node);
        if (aid_expr == nullptr || !sidx.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "$readmem target must be an unpacked array", expr.loc));
        }
        const auto ait = scopes_[*sidx].arrays.find(aid_expr->name);
        if (ait == scopes_[*sidx].arrays.end()) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("unknown unpacked array '{}' in {}", aid_expr->name, cid->name),
              expr.loc));
        }
        ir::ReadMemIrStmt rm;
        rm.is_hex = (cid->name == "$readmemh");
        rm.filename_expr = std::move(fname);
        rm.array = ait->second;
        if (call->args.size() >= 3 && call->args[2] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(rm.start_expr,
                                LowerExpr(*call->args[2], sidx, fb, nullptr, pkg_ctx));
        }
        if (call->args.size() >= 4 && call->args[3] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(rm.finish_expr,
                                LowerExpr(*call->args[3], sidx, fb, nullptr, pkg_ctx));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(rm), .loc = expr.loc});
      }
      if (cid->name == "$cast" && call->args.size() >= 2 && call->args[0] != nullptr &&
          call->args[1] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst, LowerLvalue(*call->args[0], sidx, fb));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr src,
                              LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = ir::CastIrStmt{.dest = std::move(dst), .src = std::move(src)},
            .loc = expr.loc,
        });
      }
      if (cid->name == "$fclose" || cid->name == "$fwrite" || cid->name == "$fdisplay" ||
          cid->name == "$fscanf" || cid->name == "$fgets") {
        ir::FileIoIrStmt fio;
        if (cid->name == "$fclose") {
          fio.kind = ir::FileIoIrStmt::Kind::kFclose;
        } else if (cid->name == "$fwrite") {
          fio.kind = ir::FileIoIrStmt::Kind::kFwrite;
        } else if (cid->name == "$fdisplay") {
          fio.kind = ir::FileIoIrStmt::Kind::kFdisplay;
        } else if (cid->name == "$fscanf") {
          fio.kind = ir::FileIoIrStmt::Kind::kFscanf;
        } else {
          fio.kind = ir::FileIoIrStmt::Kind::kFgets;
        }
        if (fio.kind == ir::FileIoIrStmt::Kind::kFgets) {
          if (call->args.size() >= 2 && call->args[0] != nullptr && call->args[1] != nullptr) {
            SVPP_ASSIGN_OR_RETURN(fio.fd_expr,
                                  LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr str_e,
                                  LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
            fio.args.push_back(std::move(str_e));
            if (auto lv = LowerLvalue(*call->args[0], sidx, fb); lv.has_value()) {
              fio.arg_lvals.emplace_back(std::move(*lv));
            } else {
              fio.arg_lvals.emplace_back(std::nullopt);
            }
          }
        } else if (!call->args.empty() && call->args[0] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(fio.fd_expr, LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
          for (size_t i = 1; i < call->args.size(); ++i) {
            if (call->args[i] == nullptr) {
              fio.args.push_back(std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::StringConstExpr{.value = " "}, .loc = expr.loc}));
              fio.arg_lvals.emplace_back(std::nullopt);
              continue;
            }
            ir::IrExprPtr ia;
            if ((cid->name == "$fwrite" || cid->name == "$fdisplay") &&
                TryLookupUnpackedArrayArg(*call->args[i], sidx, fb).has_value()) {
              if (auto arr_fmt = TryLowerFormatArgExpr(*call->args[i], sidx, fb, pkg_ctx);
                  arr_fmt.has_value()) {
                SVPP_ASSIGN_OR_RETURN(ia, std::move(*arr_fmt));
              }
            }
            if (ia == nullptr) {
              SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*call->args[i], sidx, fb, nullptr, pkg_ctx));
              if (cid->name == "$fwrite" || cid->name == "$fdisplay") {
                AttachFormatPrintInfo(*ia, *call->args[i], sidx, fb);
              }
            }
            fio.args.push_back(std::move(ia));
            if (fio.kind == ir::FileIoIrStmt::Kind::kFscanf && i >= 2) {
              if (auto lv = LowerLvalue(*call->args[i], sidx, fb); lv.has_value()) {
                fio.arg_lvals.emplace_back(std::move(*lv));
              } else {
                fio.arg_lvals.emplace_back(std::nullopt);
              }
            } else {
              fio.arg_lvals.emplace_back(std::nullopt);
            }
          }
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fio), .loc = expr.loc});
      }
      if (cid->name == "$set_coverage_db_name" || cid->name == "$load_coverage_db") {
        ir::CovDbIrStmt cdb;
        cdb.is_load = (cid->name == "$load_coverage_db");
        if (!call->args.empty()) {
          SVPP_ASSIGN_OR_RETURN(cdb.path_expr,
                                LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(cdb), .loc = expr.loc});
      }
      if (cid->name == "$value$plusargs" || cid->name == "$sscanf" || cid->name == "$fseek" ||
          cid->name == "$rewind" || cid->name == "$ungetc" || cid->name == "$fgetc") {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr pe, LowerExpr(expr, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = ir::IfIrStmt{.cond = std::move(pe),
                                 .cond_text = {},
                                 .then_branch = std::make_unique<ir::IrStmt>(ir::IrStmt{
                                     .node = ir::NopStmt{}, .loc = SourceLoc::Unknown()}),
                                 .else_branch = nullptr},
            .loc = SourceLoc::Unknown(),
        });
      }
      if (auto io_time = TryLowerIoAndTimeStmt(*call, cid->name, sidx, fb, pkg_ctx, expr.loc);
          io_time.has_value()) {
        return std::move(*io_time);
      }
      // Other system tasks (`$dumpfile`, `$dumpvars`, etc.) -> Nop for now.
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
    }

    // `super.new(...)` and `super.method(...)` base-class dispatch!
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
        mem != nullptr && std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
      if (!current_class_.IsValid()) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "'super' used outside of class", expr.loc));
      }
      const ClassId base_cid = design_.classes[current_class_.Index()].base_class;
      if (!base_cid.IsValid()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "'super' used in class with no base class", expr.loc));
      }
      const ir::SimClassDef& base_def = design_.classes[base_cid.Index()];
      std::optional<uint32_t> target_sub;
      if (mem->member == "new") {
        target_sub = base_def.constructor_id;
      } else if (const auto mit = base_def.vtable.find(mem->member); mit != base_def.vtable.end()) {
        target_sub = mit->second;
      }
      if (!target_sub.has_value()) {
        // Base class has implicit default constructor or built-in pre/post_randomize (§18.6.1) ->
        // no-op.
        if (mem->member == "new" ||
            ((mem->member == "pre_randomize" || mem->member == "post_randomize") &&
             call->args.empty())) {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
        }
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("base class '{}' has no method '{}'", base_def.name, mem->member),
            expr.loc));
      }
      if (mem->member != "new") {
        SVPP_RETURN_IF_ERROR(CheckMethodAccess(base_def, mem->member, expr.loc));
      }
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = *target_sub;
      tc.preserve_this = true;
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*target_sub, call->args, call->arg_names, sidx, fb,
                                                pkg_ctx, expr.loc, tc.args, tc.arg_lvals));
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
    }

    // `rand_mode(v)` / `constraint_mode(v)` setter statement (object-, field-, or class-local).
    if (auto mode_stmt = TryLowerCrvModeStmt(*call, sidx, fb, pkg_ctx, expr.loc);
        mode_stmt.has_value()) {
      return std::move(*mode_stmt);
    }

    // `std::randomize(...) [with { ... }]` or bare class `randomize()` statement
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && cid->name == "randomize") {
      SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(*call, sidx, fb, pkg_ctx));
      return std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node = ir::RandomizeIrStmt{.expr = std::move(re)}, .loc = expr.loc});
    }

    // HVL method call statement (`sem.get()`, `mb.put()`, `q.push_back()`, `obj.method()`).
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem != nullptr) {
      if (mem->member == "randomize") {
        SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(*call, sidx, fb, pkg_ctx));
        return std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = ir::RandomizeIrStmt{.expr = std::move(re)}, .loc = expr.loc});
      }
      // Distinguish hierarchical module task call (`u_b0.do_write(...)`,
      // `parent_mod.uvm_ms_info(...)`) from HVL method call!
      const bool is_hier_scope_call =
          ResolveHierarchicalScopeTarget(*mem->base, sidx, fb).has_value();
      if (!is_hier_scope_call) {
        if (mem->member == "push_back" || mem->member == "push_front" ||
            mem->member == "pop_back" || mem->member == "pop_front" || mem->member == "insert" ||
            mem->member == "delete" || mem->member == "itoa" || mem->member == "hextoa" ||
            mem->member == "octtoa" || mem->member == "bintoa" || mem->member == "realtoa" ||
            mem->member == "putc") {
          SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*mem->base, fb, expr.loc));
        }
        SVPP_ASSIGN_OR_RETURN(auto static_stmt, TryLowerStaticHandleMethodStmt(
                                                    *call, *mem, sidx, fb, pkg_ctx, expr.loc));
        if (static_stmt.has_value())
          return std::move(*static_stmt);
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                              LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
        ir::HvlMethodCallIrStmt mc;
        mc.receiver = std::move(recv);
        if (auto rlv = LowerLvalue(*mem->base, sidx, fb); rlv.has_value()) {
          mc.receiver_lval = std::move(*rlv);
        }
        mc.method = mem->member;
        std::optional<uint32_t> method_sub_id;
        if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
            cdef != nullptr) {
          if (const auto mit = cdef->vtable.find(mem->member); mit != cdef->vtable.end()) {
            method_sub_id = mit->second;
          }
        }
        const lang::ResolvedType* q_elem_hint =
            (!method_sub_id.has_value() &&
             (mem->member == "push_back" || mem->member == "push_front" || mem->member == "insert"))
                ? InferBaseStructType(*mem->base, sidx, fb)
                : nullptr;
        SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(call->args, sidx, fb, pkg_ctx, q_elem_hint,
                                              mem->member == "insert", expr.loc, mc.args,
                                              mc.arg_lvals, method_sub_id));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
      }
    }

    // Bare class method statement inside a class (`build_phase(phase);`, `write(tx);`).
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
        current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto smit = cdef.static_methods.find(cid->name);
          smit != cdef.static_methods.end()) {
        SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
        const ir::SimSubprogram& callee_sub = design_.subprograms[smit->second];
        ir::TaskCallIrStmt tc;
        tc.subprogram_id = smit->second;
        for (size_t i = 0; i < call->args.size(); ++i) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                                LowerExpr(*call->args[i], sidx, fb, nullptr, pkg_ctx));
          tc.args.push_back(std::move(ae));
          if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
            SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*call->args[i], sidx, fb));
            tc.arg_lvals.emplace_back(std::move(lv));
          } else {
            tc.arg_lvals.emplace_back(std::nullopt);
          }
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
      }
      if (const auto vit = cdef.vtable.find(cid->name); vit != cdef.vtable.end()) {
        SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
        ir::HvlMethodCallIrStmt mc;
        mc.receiver =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        mc.method = cid->name;
        SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(call->args, sidx, fb, pkg_ctx, nullptr, false,
                                              expr.loc, mc.args, mc.arg_lvals, vit->second));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
      }
      // IEEE 1800-2023 §18.6.1: every class implicitly has built-in `pre_randomize()` /
      // `post_randomize()`. Dispatch via `this` so runtime overrides run and base classes no-op.
      if ((cid->name == "pre_randomize" || cid->name == "post_randomize") && call->args.empty()) {
        ir::HvlMethodCallIrStmt mc;
        mc.receiver =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        mc.method = cid->name;
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
      }
    }

    // User task / void-function call (local, package-scoped, or hierarchical
    // `u_b0.do_write(...)`).
    SVPP_ASSIGN_OR_RETURN(const uint32_t sub_id, ResolveCallee(*call->callee, sidx, pkg_ctx));
    ir::TaskCallIrStmt tc;
    tc.subprogram_id = sub_id;
    SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(sub_id, call->args, call->arg_names, sidx, fb,
                                              pkg_ctx, expr.loc, tc.args, tc.arg_lvals));
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
}

}  // namespace svpp::frontend::detail
