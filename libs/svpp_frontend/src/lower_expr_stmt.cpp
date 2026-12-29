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

template <typename NodeT>
ir::IrStmtPtr MakeIrStmt(NodeT&& node, SourceLoc loc) {
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::forward<NodeT>(node), .loc = loc});
}

template <typename NodeT>
ir::IrExprPtr MakeIrExpr(NodeT&& node, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::forward<NodeT>(node), .loc = loc});
}

template <typename T, size_t N>
std::optional<T> LookupMap(const std::pair<std::string_view, T> (&tbl)[N],
                           std::string_view k) noexcept {
  for (const auto& [name, val] : tbl) {
    if (name == k)
      return val;
  }
  return std::nullopt;
}

std::optional<ir::DisplayKind> SeverityTaskKind(std::string_view name) noexcept {
  static constexpr std::pair<std::string_view, ir::DisplayKind> kMap[] = {
      {"$fatal", ir::DisplayKind::kFatal},
      {"$error", ir::DisplayKind::kError},
      {"$warning", ir::DisplayKind::kWarning},
      {"$info", ir::DisplayKind::kInfo},
  };
  return LookupMap(kMap, name);
}

std::optional<ir::DisplayKind> DisplayTaskKind(std::string_view name) noexcept {
  static constexpr std::pair<std::string_view, ir::DisplayKind> kMap[] = {
      {"$display", ir::DisplayKind::kDisplay},     {"$write", ir::DisplayKind::kWrite},
      {"$strobe", ir::DisplayKind::kStrobe},       {"$monitor", ir::DisplayKind::kMonitor},
      {"$monitoron", ir::DisplayKind::kMonitorOn}, {"$monitoroff", ir::DisplayKind::kMonitorOff},
  };
  if (const auto dk = LookupMap(kMap, name); dk.has_value())
    return dk;
  return SeverityTaskKind(name);
}

size_t FallbackHvlDims(ir::HvlKind hk, ir::HvlKind ehk) noexcept {
  return ehk != ir::HvlKind::kNone ? 2u : (hk != ir::HvlKind::kNone ? 1u : 0u);
}

const lang::ResolvedType* FindStructType(
    const std::unordered_map<std::string, lang::ResolvedType>& m, const std::string& k) {
  const auto it = m.find(k);
  return (it != m.end() && !it->second.struct_fields.empty()) ? &it->second : nullptr;
}

std::optional<ir::FileIoIrStmt::Kind> FileIoTaskKind(std::string_view name) noexcept {
  using K = ir::FileIoIrStmt::Kind;
  static constexpr std::pair<std::string_view, K> kMap[] = {
      {"$fclose", K::kFclose}, {"$fwrite", K::kFwrite}, {"$fdisplay", K::kFdisplay},
      {"$fscanf", K::kFscanf}, {"$fgets", K::kFgets},
  };
  return LookupMap(kMap, name);
}

const ir::ConstExpr* AsPlainIntConst(const ir::IrExprPtr& e) noexcept {
  const auto* c = (e != nullptr) ? std::get_if<ir::ConstExpr>(&e->node) : nullptr;
  return (c != nullptr && !c->is_unsized_fill && !c->is_real) ? c : nullptr;
}

/// Strictly IEEE 1800-2023 §6.24.1 & §11.8.2 constant folder for already-lowered cast IR.
std::optional<Logic4> TryFoldCastConst(const ir::CastIrExpr& cast) {
  if (cast.to_real || cast.to_string || cast.to_string_id || cast.from_real_to_int ||
      cast.self_determined_operand || cast.target_width == 0u || cast.operand == nullptr) {
    return std::nullopt;
  }
  std::optional<Logic4> val;
  if (const auto* c = AsPlainIntConst(cast.operand); c != nullptr) {
    val = c->value;
  } else if (const auto* b = std::get_if<ir::BinaryIrExpr>(&cast.operand->node);
             b != nullptr && (b->op == ir::IrBinaryOp::kAdd || b->op == ir::IrBinaryOp::kSub ||
                              b->op == ir::IrBinaryOp::kMul)) {
    const auto* lc = AsPlainIntConst(b->lhs);
    const auto* rc = AsPlainIntConst(b->rhs);
    if (lc != nullptr && rc != nullptr) {
      const uint32_t ctx_w = std::max({cast.target_width, lc->value.Width(), rc->value.Width()});
      const bool ctx_signed = lc->value.IsSigned() && rc->value.IsSigned();
      const Logic4 lv = lc->value.Resize(ctx_w, ctx_signed);
      const Logic4 rv = rc->value.Resize(ctx_w, ctx_signed);
      val = (b->op == ir::IrBinaryOp::kAdd)
                ? lv.Add(rv)
                : ((b->op == ir::IrBinaryOp::kSub) ? lv.Sub(rv) : lv.Mul(rv));
    }
  }
  if (!val.has_value())
    return std::nullopt;
  const bool dst_signed = cast.target_signed.value_or(val->IsSigned());
  Logic4 folded =
      val->Resize(cast.target_width, val->IsSigned()).Resize(cast.target_width, dst_signed);
  if (cast.to_two_state) {
    if (!folded.IsKnown())
      return std::nullopt;  // Preserve runtime xprop 2-state loss warning.
    folded = folded.ToTwoState();
  }
  return folded;
}

bool TryApplyBuiltinCast(std::string_view target, ir::CastIrExpr& cast) {
  struct Spec {
    std::string_view name;
    uint32_t w;
    bool sgn, two, from_real;
  };
  static constexpr Spec kSpecs[] = {
      {"int", 32, true, true, true},       {"integer", 32, true, false, false},
      {"shortint", 16, true, true, false}, {"longint", 64, true, true, false},
      {"byte", 8, true, true, false},      {"time", 64, false, false, false},
      {"bit", 1, false, true, false},      {"logic", 1, false, false, false},
      {"reg", 1, false, false, false},
  };
  for (const Spec& s : kSpecs) {
    if (target == s.name) {
      cast.target_width = s.w;
      cast.target_signed = s.sgn;
      cast.to_two_state = s.two;
      cast.from_real_to_int = s.from_real;
      return true;
    }
  }
  return false;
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
        return MakeIrStmt(
            std::make_unique<ir::CastIrStmt>(ir::CastIrStmt{
                .dest = std::move(dst), .src = std::move(src), .silent_on_fail = true}),
            expr.loc);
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
    auto one = MakeIrExpr(ir::ConstExpr{.value = Logic4::FromU64(32, 1, true)}, expr.loc);
    auto rhs =
        MakeIrExpr(ir::BinaryIrExpr{.op = is_inc ? ir::IrBinaryOp::kAdd : ir::IrBinaryOp::kSub,
                                    .lhs = std::move(cur),
                                    .rhs = std::move(one)},
                   expr.loc);
    return MakeIrStmt(
        ir::AssignIrStmt{.non_blocking = false, .lhs = std::move(lhs), .rhs = std::move(rhs)},
        expr.loc);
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
        ds.args.push_back(MakeIrExpr(ir::StringConstExpr{.value = "%s: " + id->name}, expr.loc));
        ds.args.push_back(
            MakeIrExpr(ir::StringConstExpr{.value = sources_.FormatLoc(expr.loc)}, expr.loc));
        return MakeIrStmt(std::move(ds), expr.loc);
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
    auto lower_task_call = [&](uint32_t sub_id,
                               bool preserve_this = false) -> Result<ir::IrStmtPtr> {
      ir::TaskCallIrStmt tc{.subprogram_id = sub_id, .preserve_this = preserve_this};
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(sub_id, call->args, call->arg_names, sidx, fb,
                                                pkg_ctx, expr.loc, tc.args, tc.arg_lvals));
      return MakeIrStmt(std::move(tc), expr.loc);
    };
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
        return MakeIrStmt(std::move(fin), expr.loc);
      }
      auto lower_fmt_args = [&](size_t start, std::vector<ir::IrExprPtr>& out) -> Status {
        for (size_t ai = start; ai < call->args.size(); ++ai) {
          const lang::ExprPtr& a = call->args[ai];
          if (a == nullptr) {
            out.push_back(std::make_unique<ir::IrExpr>(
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
          out.push_back(std::move(ia));
        }
        return OkStatus();
      };
      if (const auto dk = DisplayTaskKind(cid->name); dk.has_value()) {
        ir::DisplayIrStmt ds{.kind = *dk};
        SVPP_RETURN_IF_ERROR(lower_fmt_args(0u, ds.args));
        return MakeIrStmt(std::move(ds), expr.loc);
      }
      if ((cid->name == "$swrite" || cid->name == "$sformat") && call->args.size() >= 2 &&
          call->args[0] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst_lv, LowerLvalue(*call->args[0], sidx, fb));
        ir::SysFuncIrExpr sf{.kind = ir::SysFuncKind::kSformatf};
        SVPP_RETURN_IF_ERROR(lower_fmt_args(1u, sf.args));
        return MakeIrStmt(ir::AssignIrStmt{.non_blocking = false,
                                           .lhs = std::move(dst_lv),
                                           .rhs = MakeIrExpr(std::move(sf), expr.loc)},
                          expr.loc);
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
        const auto aid = LookupScopeArray(*sidx, aid_expr->name);
        if (!aid.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("unknown unpacked array '{}' in {}", aid_expr->name, cid->name),
              expr.loc));
        }
        ir::ReadMemIrStmt rm;
        rm.is_hex = (cid->name == "$readmemh");
        rm.filename_expr = std::move(fname);
        rm.array = *aid;
        if (call->args.size() >= 3 && call->args[2] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(rm.start_expr,
                                LowerExpr(*call->args[2], sidx, fb, nullptr, pkg_ctx));
        }
        if (call->args.size() >= 4 && call->args[3] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(rm.finish_expr,
                                LowerExpr(*call->args[3], sidx, fb, nullptr, pkg_ctx));
        }
        return MakeIrStmt(std::move(rm), expr.loc);
      }
      if (cid->name == "$cast" && call->args.size() >= 2 && call->args[0] != nullptr &&
          call->args[1] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst, LowerLvalue(*call->args[0], sidx, fb));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr src,
                              LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
        return MakeIrStmt(std::make_unique<ir::CastIrStmt>(
                              ir::CastIrStmt{.dest = std::move(dst), .src = std::move(src)}),
                          expr.loc);
      }
      if (const auto fio_kind = FileIoTaskKind(cid->name); fio_kind.has_value()) {
        ir::FileIoIrStmt fio{.kind = *fio_kind};
        if (fio.kind == ir::FileIoIrStmt::Kind::kFgets) {
          if (call->args.size() >= 2 && call->args[0] != nullptr && call->args[1] != nullptr) {
            SVPP_ASSIGN_OR_RETURN(fio.fd_expr,
                                  LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr str_e,
                                  LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
            fio.args.push_back(std::move(str_e));
            SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*call->args[0], fb, call->args[0]->loc));
            auto lv = LowerLvalue(*call->args[0], sidx, fb);
            fio.arg_lvals.push_back(lv ? std::optional(std::move(*lv)) : std::nullopt);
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
              SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*call->args[i], fb, call->args[i]->loc));
              auto lv = LowerLvalue(*call->args[i], sidx, fb);
              fio.arg_lvals.push_back(lv ? std::optional(std::move(*lv)) : std::nullopt);
            } else {
              fio.arg_lvals.emplace_back(std::nullopt);
            }
          }
        }
        return MakeIrStmt(std::move(fio), expr.loc);
      }
      if (cid->name == "$set_coverage_db_name" || cid->name == "$load_coverage_db") {
        ir::CovDbIrStmt cdb;
        cdb.is_load = (cid->name == "$load_coverage_db");
        if (!call->args.empty()) {
          SVPP_ASSIGN_OR_RETURN(cdb.path_expr,
                                LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
        }
        return MakeIrStmt(std::move(cdb), expr.loc);
      }
      if (cid->name == "$value$plusargs" || cid->name == "$sscanf" || cid->name == "$fseek" ||
          cid->name == "$rewind" || cid->name == "$ungetc" || cid->name == "$fgetc") {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr pe, LowerExpr(expr, sidx, fb, nullptr, pkg_ctx));
        return MakeIrStmt(
            ir::IfIrStmt{.cond = std::move(pe),
                         .cond_text = {},
                         .then_branch = MakeIrStmt(ir::NopStmt{}, SourceLoc::Unknown()),
                         .else_branch = nullptr},
            SourceLoc::Unknown());
      }
      if (auto io_time = TryLowerIoAndTimeStmt(*call, cid->name, sidx, fb, pkg_ctx, expr.loc);
          io_time.has_value()) {
        return std::move(*io_time);
      }
      // Other system tasks (`$dumpfile`, `$dumpvars`, etc.) -> Nop for now.
      return MakeIrStmt(ir::NopStmt{}, expr.loc);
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
          return MakeIrStmt(ir::NopStmt{}, expr.loc);
        }
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("base class '{}' has no method '{}'", base_def.name, mem->member),
            expr.loc));
      }
      if (mem->member != "new") {
        SVPP_RETURN_IF_ERROR(CheckMethodAccess(base_def, mem->member, expr.loc));
      }
      return lower_task_call(*target_sub, /*preserve_this=*/true);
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
      return MakeIrStmt(
          ir::RandomizeIrStmt{.expr = std::make_unique<ir::RandomizeIrExpr>(std::move(re))},
          expr.loc);
    }

    // HVL method call statement (`sem.get()`, `mb.put()`, `q.push_back()`, `obj.method()`).
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem != nullptr) {
      if (mem->member == "randomize") {
        SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(*call, sidx, fb, pkg_ctx));
        return MakeIrStmt(
            ir::RandomizeIrStmt{.expr = std::make_unique<ir::RandomizeIrExpr>(std::move(re))},
            expr.loc);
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
        ir::HvlMethodCallIrStmt mc{.receiver = std::move(recv), .method = mem->member};
        if (auto rlv = LowerLvalue(*mem->base, sidx, fb))
          mc.receiver_lval = std::move(*rlv);
        std::optional<uint32_t> method_sub_id;
        if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef) {
          if (const auto mit = cdef->vtable.find(mem->member); mit != cdef->vtable.end())
            method_sub_id = mit->second,
            mc.static_subprogram_id = ResolveStaticMethodTarget(*cdef, mem->member);
        } else if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
                   if_sidx && *if_sidx < scopes_.size()) {
          const ScopeId sc_id = scopes_[*if_sidx].scope_id;
          if (sc_id.IsValid() && sc_id.Index() < design_.scopes.size()) {
            const auto& subs = design_.scopes[sc_id.Index()].subprograms;
            if (const auto mit = subs.find(mem->member); mit != subs.end())
              method_sub_id = mit->second;
          }
        }
        const lang::ResolvedType* q_elem_hint = nullptr;
        std::optional<lang::ResolvedType> owned_q_hint;
        const bool is_q_push =
            !method_sub_id.has_value() &&
            (mem->member == "push_back" || mem->member == "push_front" || mem->member == "insert");
        const size_t val_i = (mem->member == "insert") ? 1u : 0u;
        const bool empty_pat =
            is_q_push && val_i < call->args.size() && call->args[val_i] &&
            std::holds_alternative<lang::AssignPatternExpr>(call->args[val_i]->node) &&
            std::get<lang::AssignPatternExpr>(call->args[val_i]->node).items.empty();
        if (is_q_push && !empty_pat) {
          size_t idx_depth = 0u;
          const lang::Expr* root_e = mem->base.get();
          while (const auto* nix = root_e ? std::get_if<lang::IndexExpr>(&root_e->node) : nullptr) {
            if (!nix->base)
              break;
            ++idx_depth;
            root_e = nix->base.get();
          }
          const lang::ResolvedType* struct_rt = nullptr;
          size_t total_udims = 0u;
          bool resolved = false;
          auto d_udims = [&](const lang::DataType& dt, const auto& vd, const lang::ResolvedType& rt,
                             std::optional<size_t> sc) -> size_t {
            const auto* u = rt.unpacked_dims.empty() ? LookupTypedefUnpackedDims(dt, sc) : nullptr;
            return vd.size() + (u ? u->size() : rt.unpacked_dims.size());
          };
          auto res_cls = [&](const ir::SimClassDef& cdef, const std::string& nm) {
            if (const auto fit = cdef.field_index.find(nm); fit != cdef.field_index.end()) {
              resolved = true;
              const auto& fm = cdef.fields[fit->second];
              if (cdef.id.Index() < class_field_types_.size())
                struct_rt = FindStructType(class_field_types_[cdef.id.Index()], nm);
              if (!struct_rt)
                return;
              total_udims = fm.unpacked_dims.size();
              const ClassId own = fm.owner_class.IsValid() ? fm.owner_class : cdef.id;
              if (own.Index() < class_ast_by_id_.size() && class_ast_by_id_[own.Index()])
                for (const lang::VarDecl& f : class_ast_by_id_[own.Index()]->fields)
                  if (!f.is_static && f.name == nm) {
                    total_udims =
                        std::max(total_udims, d_udims(f.type, f.unpacked_dims, *struct_rt, sidx));
                    break;
                  }
              if (total_udims == 0u)
                total_udims = FallbackHvlDims(fm.hvl_kind, fm.hvl_elem_kind);
            } else if (cdef.static_fields.contains(nm)) {
              resolved = true;
              ClassId w = cdef.id;
              for (uint32_t g = 0u; g < 32u && w.IsValid();
                   ++g, w = design_.classes[w.Index()].base_class)
                if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()])
                  for (const lang::VarDecl& f : class_ast_by_id_[w.Index()]->fields)
                    if (f.is_static && f.name == nm) {
                      owned_q_hint = ResolveDataTypeFull(f.type, sidx);
                      if (!owned_q_hint->struct_fields.empty()) {
                        struct_rt = &(*owned_q_hint);
                        total_udims = d_udims(f.type, f.unpacked_dims, *owned_q_hint, sidx);
                      }
                      return;
                    }
            }
          };
          auto res_scope = [&](size_t ts, const std::string& nm) {
            const ScopeContext& sc = scopes_[ts];
            const ScopeBinding b = LookupScopeBinding(ts, nm);
            if (b.signal.has_value()) {
              resolved = true;
              if (b.type == nullptr || b.type->struct_fields.empty())
                return;
              struct_rt = b.type;
              const std::string& key = design_.signals[b.signal->Index()].name;
              auto scan = [&](const auto& list) {
                for (const lang::ElaboratedSignal& es : list)
                  if (es.name == key) {
                    total_udims = std::max(total_udims, es.unpacked_dims.size());
                    break;
                  }
              };
              if (sc.elab) {
                scan(sc.elab->Signals());
                scan(sc.elab->Ports());
                if (key == nm && sc.elab->decl) {
                  for (const lang::ModuleItem& it : sc.elab->decl->items)
                    if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd && vd->name == nm)
                      total_udims = std::max(total_udims,
                                             d_udims(vd->type, vd->unpacked_dims, *struct_rt, ts));
                  for (const lang::PortDecl& pd : sc.elab->decl->ports)
                    if (pd.name == nm)
                      total_udims =
                          std::max(total_udims, d_udims(pd.type, pd.unpacked_dims, *struct_rt, ts));
                }
              }
              if (total_udims == 0u) {
                const auto& sg = design_.signals[b.signal->Index()];
                total_udims = FallbackHvlDims(sg.hvl_kind, sg.hvl_elem_kind);
              }
            } else if (b.array.has_value()) {
              resolved = true;
              if (b.type != nullptr && !b.type->struct_fields.empty()) {
                struct_rt = b.type;
                total_udims =
                    design_.arrays[b.array->Index()].dims.size() + b.type->unpacked_dims.size();
              }
            }
          };
          if (const auto* rid = root_e ? std::get_if<lang::IdentExpr>(&root_e->node) : nullptr;
              rid && rid->package_scope.empty() && rid->scope_chain.empty()) {
            if (fb) {
              if (const auto lit = fb->slot_by_name.find(rid->name);
                  lit != fb->slot_by_name.end()) {
                resolved = true;
                if ((struct_rt = FindStructType(fb->type_by_name, rid->name)) != nullptr) {
                  const auto dit = fb->slot_unpacked_dims.find(lit->second);
                  const auto& lm = (*fb->slots)[lit->second];
                  total_udims = dit != fb->slot_unpacked_dims.end()
                                    ? dit->second
                                    : FallbackHvlDims(lm.hvl_kind, lm.hvl_elem_kind);
                }
              } else if (const auto stit = fb->static_signals.find(rid->name);
                         stit != fb->static_signals.end()) {
                resolved = true;
                if ((struct_rt = FindStructType(fb->static_types, rid->name)) != nullptr) {
                  const auto dit = fb->static_sig_unpacked_dims.find(stit->second.raw);
                  const auto& sg = design_.signals[stit->second.Index()];
                  total_udims = dit != fb->static_sig_unpacked_dims.end()
                                    ? dit->second
                                    : FallbackHvlDims(sg.hvl_kind, sg.hvl_elem_kind);
                }
              } else if (const auto sait = fb->static_arrays.find(rid->name);
                         sait != fb->static_arrays.end()) {
                resolved = true;
                if ((struct_rt = FindStructType(fb->static_types, rid->name)) != nullptr)
                  total_udims = design_.arrays[sait->second.Index()].dims.size() +
                                struct_rt->unpacked_dims.size();
              }
            }
            if (!resolved && current_class_.IsValid())
              res_cls(design_.classes[current_class_.Index()], rid->name);
            if (!resolved && sidx)
              res_scope(*sidx, rid->name);
          } else if (const auto* rm =
                         root_e ? std::get_if<lang::MemberExpr>(&root_e->node) : nullptr;
                     rm && rm->base) {
            if (const auto* bcdef = ResolveExprClassDef(*rm->base, sidx, fb))
              res_cls(*bcdef, rm->member);
            else if (const auto ts = ResolveHierarchicalScopeTarget(*rm->base, sidx, fb))
              res_scope(*ts, rm->member);
          }
          const lang::ResolvedType* raw_hint =
              resolved ? ((struct_rt && total_udims == idx_depth + 1u) ? struct_rt : nullptr)
                       : InferBaseStructType(*mem->base, sidx, fb);
          if (raw_hint != nullptr) {
            if (!owned_q_hint.has_value() || raw_hint != &(*owned_q_hint))
              owned_q_hint = *raw_hint;
            owned_q_hint->unpacked_dims.clear();
            q_elem_hint = &(*owned_q_hint);
          }
        }
        SVPP_RETURN_IF_ERROR(method_sub_id.has_value()
                                 ? LowerOrderedCallArgs(*method_sub_id, call->args, call->arg_names,
                                                        sidx, fb, pkg_ctx, expr.loc, mc.args,
                                                        mc.arg_lvals, &mc.default_arg_mask)
                                 : LowerHvlCallArgs(call->args, sidx, fb, pkg_ctx, q_elem_hint,
                                                    mem->member == "insert", expr.loc, mc.args,
                                                    mc.arg_lvals));
        return MakeIrStmt(std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc)), expr.loc);
      }
    }

    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid && cid->package_scope.empty() && cid->scope_chain.empty()) {
      if (const auto lsub = TryResolveLocalImportSubprogram(cid->name, fb))
        return lower_task_call(*lsub);
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (const auto smit = cdef.static_methods.find(cid->name);
            smit != cdef.static_methods.end()) {
          SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
          return lower_task_call(smit->second);
        }
        if (const auto vit = cdef.vtable.find(cid->name); vit != cdef.vtable.end()) {
          SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
          ir::HvlMethodCallIrStmt mc{
              .receiver = MakeIrExpr(ir::ThisIrExpr{}, expr.loc),
              .method = cid->name,
              .static_subprogram_id = ResolveStaticMethodTarget(cdef, cid->name)};
          SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(vit->second, call->args, call->arg_names, sidx,
                                                    fb, pkg_ctx, expr.loc, mc.args, mc.arg_lvals,
                                                    &mc.default_arg_mask));
          return MakeIrStmt(std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc)), expr.loc);
        }
        if ((cid->name == "pre_randomize" || cid->name == "post_randomize") && call->args.empty())
          return MakeIrStmt(
              std::make_unique<ir::HvlMethodCallIrStmt>(ir::HvlMethodCallIrStmt{
                  .receiver = MakeIrExpr(ir::ThisIrExpr{}, expr.loc), .method = cid->name}),
              expr.loc);
        if (const auto enc_sm = LookupEnclosingStaticMethod(current_class_, cid->name)) {
          SVPP_RETURN_IF_ERROR(
              CheckMethodAccess(design_.classes[enc_sm->first.Index()], cid->name, expr.loc));
          return lower_task_call(enc_sm->second);
        }
      }
    }

    // User task / void-function call (local, package-scoped, or hierarchical `u_b0.do_write(...)`).
    SVPP_ASSIGN_OR_RETURN(const uint32_t sub_id, ResolveCallee(*call->callee, sidx, pkg_ctx));
    return lower_task_call(sub_id);
  }

  return MakeIrStmt(ir::NopStmt{}, expr.loc);
}

Status Lowerer::LowerHvlCallArgs(const std::vector<lang::ExprPtr>& ast_args,
                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                 const std::string& pkg_ctx, const lang::ResolvedType* elem_hint,
                                 bool insert_shift, SourceLoc loc,
                                 std::vector<ir::IrExprPtr>& out_args,
                                 std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                                 std::optional<uint32_t> callee_sub_id) {
  const PendingSubprogram* callee_ps = nullptr;
  const auto* cargs = (callee_sub_id.has_value() && *callee_sub_id < design_.subprograms.size())
                          ? &design_.subprograms[*callee_sub_id].args
                          : nullptr;
  if (callee_sub_id.has_value()) {
    const auto pit =
        std::ranges::find(pending_subprograms_, *callee_sub_id, &PendingSubprogram::id);
    callee_ps = (pit != pending_subprograms_.end()) ? &*pit : nullptr;
  }
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ExprPtr& a = ast_args[ai];
    if (a == nullptr) {
      out_args.push_back(MakeConstU32(0u, loc));
      out_lvals.emplace_back(std::nullopt);
      continue;
    }
    const lang::ResolvedType* ah =
        callee_sub_id.has_value() ? LookupSubprogramArgType(*callee_sub_id, ai) : nullptr;
    std::optional<lang::ResolvedType> synth_ah =
        (callee_ps != nullptr && (ah == nullptr || ah->unpacked_dims.empty()))
            ? BuildSubprogramArgPatternHint(callee_ps, ai)
            : std::nullopt;
    if (synth_ah.has_value() && (ah == nullptr || !synth_ah->unpacked_dims.empty())) {
      ah = &*synth_ah;
    }
    ah = (ah != nullptr) ? ah : (insert_shift && ai != 1u ? nullptr : elem_hint);
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, ah, pkg_ctx));
    out_args.push_back(std::move(ae));
    const auto* am = (cargs != nullptr && ai < cargs->size()) ? &(*cargs)[ai] : nullptr;
    const bool allow_const_ref = (am != nullptr && am->dir == ir::ArgDir::kRef && am->is_const);
    if (am != nullptr && am->dir != ir::ArgDir::kInput && !allow_const_ref) {
      SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*a, fb, a->loc));
    }
    auto lv = LowerLvalue(*a, sidx, fb, allow_const_ref);
    out_lvals.emplace_back(lv.has_value() ? std::optional(std::move(*lv)) : std::nullopt);
  }
  return OkStatus();
}

Result<ir::IrExprPtr> Lowerer::LowerCastExprExt(const lang::CastExpr& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  std::optional<lang::ResolvedType> type_hint;
  ir::CastIrExpr cast;
  if (node.target_type == "signed" || node.target_type == "unsigned") {
    cast.target_signed = (node.target_type == "signed");
  } else if (node.target_type == "real" || node.target_type == "shortreal" ||
             node.target_type == "realtime") {
    cast.target_width = 64;
    cast.to_real = true;
  } else if (node.target_type == "string") {
    cast.to_string = true;
  } else if (!node.target_type.empty() && !TryApplyBuiltinCast(node.target_type, cast)) {
    lang::DataType named_dt{.kind = lang::BaseTypeKind::kNamed,
                            .type_name = lang::CompactString(node.target_type),
                            .package_name = lang::CompactString(node.package_scope)};
    lang::ResolvedType rt = ResolveDataTypeFull(named_dt, sidx);
    if (rt.kind == lang::BaseTypeKind::kNamed && rt.struct_fields.empty() &&
        rt.enum_members.empty() &&
        (LookupClassByName(rt.type_name, sidx) || LookupClassByName(node.target_type, sidx)))
      return LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx);
    if (rt.kind == lang::BaseTypeKind::kString) {
      cast.to_string = true;
    } else if (rt.kind == lang::BaseTypeKind::kReal) {
      cast.target_width = 64, cast.to_real = true;
    } else {
      cast.target_width = rt.width, cast.target_signed = rt.is_signed,
      cast.to_two_state = !rt.four_state;
    }
    type_hint = std::move(rt);
  } else if (node.target_type.empty() && node.width_expr != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t w, EvalStaticI64(*node.width_expr, sidx.value_or(0)));
    cast.target_width = static_cast<uint32_t>(std::max<int64_t>(1, w));
  }
  SVPP_ASSIGN_OR_RETURN(
      cast.operand,
      LowerExpr(*node.operand, sidx, fb, type_hint.has_value() ? &(*type_hint) : nullptr, pkg_ctx));
  if (!type_hint.has_value()) {
    if (auto folded = TryFoldCastConst(cast); folded.has_value())
      return MakeIrExpr(ir::ConstExpr{.value = std::move(*folded)}, loc);
  }
  return MakeIrExpr(std::move(cast), loc);
}

}  // namespace svpp::frontend::detail
