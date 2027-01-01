/**
 * @file lower_process_ipc.cpp
 * @brief IEEE 1800-2023 §9.7 `process` class handles, `wait_order`, `force`/`release`, and
 * hierarchical lvalue helpers.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <utility>

#include "lower_crv_util.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;
bool InferConstraintExprSigned(const ir::ConstraintExpr& ce) noexcept;

ir::ConstraintExprPtr MakeConstraintDollarBound(const ir::ConstraintExpr& target, bool is_high,
                                                SourceLoc loc) {
  const uint32_t w = std::max<uint32_t>(1u, InferConstraintExprWidth(target));
  const bool is_signed = InferConstraintExprSigned(target);
  Logic4 val = Logic4::Zero(w, is_signed);
  if (!is_high) {
    if (is_signed) {
      val.SetBit(w - 1u, Bit4::kOne);
    }
  } else if (!is_signed) {
    val = val.BitNot();
  } else {
    for (uint32_t b = 0u; b + 1u < w; ++b) {
      val.SetBit(b, Bit4::kOne);
    }
  }
  return std::make_shared<ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = ir::CConstExpr{.value = std::move(val)}, .loc = loc});
}

namespace {

struct ForbidAssignmentExpr {
  LocalFrameBuilder* frame;
  bool previous;

  explicit ForbidAssignmentExpr(LocalFrameBuilder* fb)
      : frame(fb), previous(fb && std::exchange(fb->assignment_forbidden, true)) {}
  ~ForbidAssignmentExpr() {
    if (frame) {
      frame->assignment_forbidden = previous;
    }
  }
};

}  // namespace

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerParenlessExprAsStmt(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx) {
  // 1. Bare identifier statement (`$finish;`, `m_hb_process;`, `my_task;`).
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (id->name == "$finish" || id->name == "$stop" || id->name == "$exit") {
      return std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::FinishIrStmt{.is_stop = (id->name == "$stop"), .is_exit = (id->name == "$exit")},
          .loc = expr.loc,
      });
    }
    if (id->name == "$monitoron" || id->name == "$monitoroff") {
      ir::DisplayIrStmt ds;
      ds.kind =
          (id->name == "$monitoron") ? ir::DisplayKind::kMonitorOn : ir::DisplayKind::kMonitorOff;
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds), .loc = expr.loc});
    }
    if (id->name == "$printtimescale") {
      return std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::TimeSysTaskIrStmt{.kind = ir::TimeSysTaskIrStmt::Kind::kPrintTimescale},
          .loc = expr.loc,
      });
    }
    if (id->name == "$fflush") {
      return std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::FileIoIrStmt{.kind = ir::FileIoIrStmt::Kind::kFflush},
          .loc = expr.loc,
      });
    }
    if (id->name == "$dumpvars" || id->name == "$dumpoff" || id->name == "$dumpon" ||
        id->name == "$dumpflush" || id->name == "$dumpall" || id->name == "$fsdbDumpvars" ||
        id->name == "$fsdbDumpoff" || id->name == "$fsdbDumpon" || id->name == "$fsdbDumpflush") {
      ir::DumpControlIrStmt dc;
      if (id->name == "$dumpoff" || id->name == "$fsdbDumpoff") {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpOff;
      } else if (id->name == "$dumpon" || id->name == "$fsdbDumpon") {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpOn;
      } else if (id->name == "$dumpflush" || id->name == "$fsdbDumpflush") {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpFlush;
      } else if (id->name == "$dumpall") {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpAll;
      } else {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpVars;
      }
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(dc), .loc = expr.loc});
    }
    if (id->package_scope.empty() && id->scope_chain.empty() && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto smit = cdef.static_methods.find(id->name); smit != cdef.static_methods.end()) {
        if (auto acc = CheckMethodAccess(cdef, id->name, expr.loc); !acc.has_value()) {
          return std::unexpected(std::move(acc).error());
        }
        ir::TaskCallIrStmt tc;
        tc.subprogram_id = smit->second;
        const std::vector<lang::ExprPtr> empty_args;
        const std::vector<std::string> empty_names;
        if (auto ar = LowerOrderedCallArgs(smit->second, empty_args, empty_names, sidx, fb, pkg_ctx,
                                           expr.loc, tc.args, tc.arg_lvals);
            !ar.has_value()) {
          return std::unexpected(std::move(ar).error());
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
      }
      if (const auto vit = cdef.vtable.find(id->name); vit != cdef.vtable.end()) {
        if (auto acc = CheckMethodAccess(cdef, id->name, expr.loc); !acc.has_value()) {
          return std::unexpected(std::move(acc).error());
        }
        ir::HvlMethodCallIrStmt mc;
        mc.receiver =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        mc.method = id->name;
        mc.static_subprogram_id = ResolveStaticMethodTarget(cdef, id->name);
        const std::vector<lang::ExprPtr> empty_args;
        const std::vector<std::string> empty_names;
        if (auto ar = LowerOrderedCallArgs(vit->second, empty_args, empty_names, sidx, fb, pkg_ctx,
                                           expr.loc, mc.args, mc.arg_lvals, &mc.default_arg_mask);
            !ar.has_value()) {
          return std::unexpected(std::move(ar).error());
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc)), .loc = expr.loc});
      }
      // IEEE 1800-2023 §18.6.1: built-in `pre_randomize` / `post_randomize` paren-less call.
      if (id->name == "pre_randomize" || id->name == "post_randomize") {
        ir::HvlMethodCallIrStmt mc;
        mc.receiver =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        mc.method = id->name;
        mc.static_subprogram_id = ResolveStaticMethodTarget(cdef, id->name);
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc)), .loc = expr.loc});
      }
    }
    if (const auto sub_id = ResolveSubprogram(id->package_scope, id->name, sidx, pkg_ctx);
        sub_id.has_value()) {
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = *sub_id;
      const std::vector<lang::ExprPtr> empty_args;
      const std::vector<std::string> empty_names;
      if (auto ar = LowerOrderedCallArgs(*sub_id, empty_args, empty_names, sidx, fb, pkg_ctx,
                                         expr.loc, tc.args, tc.arg_lvals);
          !ar.has_value()) {
        return std::unexpected(std::move(ar).error());
      }
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
    }
    return std::nullopt;
  }

  // 2. Paren-less member call statement (`proc.kill;`, `super.method;`, `obj.task_name;`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    if (std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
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
        if (mem->member == "new" || mem->member == "pre_randomize" ||
            mem->member == "post_randomize") {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
        }
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("base class '{}' has no method '{}'", base_def.name, mem->member),
            expr.loc));
      }
      if (mem->member != "new") {
        if (auto acc = CheckMethodAccess(base_def, mem->member, expr.loc); !acc.has_value()) {
          return std::unexpected(std::move(acc).error());
        }
      }
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = *target_sub;
      tc.preserve_this = true;
      const std::vector<lang::ExprPtr> empty_args;
      const std::vector<std::string> empty_names;
      if (auto ar = LowerOrderedCallArgs(*target_sub, empty_args, empty_names, sidx, fb, pkg_ctx,
                                         expr.loc, tc.args, tc.arg_lvals);
          !ar.has_value()) {
        return std::unexpected(std::move(ar).error());
      }
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
    }

    if (const auto hier_sub = TryResolveHierarchicalSubprogram(*mem, sidx, fb);
        hier_sub.has_value()) {
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = *hier_sub;
      const std::vector<lang::ExprPtr> empty_args;
      const std::vector<std::string> empty_names;
      if (auto ar = LowerOrderedCallArgs(*hier_sub, empty_args, empty_names, sidx, fb, pkg_ctx,
                                         expr.loc, tc.args, tc.arg_lvals);
          !ar.has_value()) {
        return std::unexpected(std::move(ar).error());
      }
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
    }

    const bool is_hier_scope_call =
        ResolveHierarchicalScopeTarget(*mem->base, sidx, fb).has_value();
    if (is_hier_scope_call) {
      auto sub_res = ResolveCallee(expr, sidx, pkg_ctx);
      if (!sub_res.has_value()) {
        return std::unexpected(std::move(sub_res).error());
      }
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = *sub_res;
      const std::vector<lang::ExprPtr> empty_args;
      const std::vector<std::string> empty_names;
      if (auto ar = LowerOrderedCallArgs(*sub_res, empty_args, empty_names, sidx, fb, pkg_ctx,
                                         expr.loc, tc.args, tc.arg_lvals);
          !ar.has_value()) {
        return std::unexpected(std::move(ar).error());
      }
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
    }

    std::optional<uint32_t> method_sub_id;
    std::optional<uint32_t> static_sub_id;
    if (const ir::SimClassDef* cdef = ResolveMethodReceiverClassDef(*mem->base, sidx, fb);
        cdef != nullptr) {
      if (auto acc = CheckMethodAccess(*cdef, mem->member, expr.loc); !acc.has_value()) {
        return std::unexpected(std::move(acc).error());
      }
      if (const auto mit = cdef->vtable.find(mem->member); mit != cdef->vtable.end()) {
        method_sub_id = mit->second;
        static_sub_id = ResolveStaticMethodTarget(*cdef, mem->member);
      }
    } else if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
               if_sidx.has_value() && *if_sidx < scopes_.size()) {
      const ScopeId sc_id = scopes_[*if_sidx].scope_id;
      if (sc_id.IsValid() && sc_id.Index() < design_.scopes.size()) {
        const auto& subs = design_.scopes[sc_id.Index()].subprograms;
        if (const auto mit = subs.find(mem->member); mit != subs.end()) {
          method_sub_id = mit->second;
        }
      }
    }
    auto recv_res = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
    if (!recv_res.has_value()) {
      return std::unexpected(std::move(recv_res).error());
    }
    ir::HvlMethodCallIrStmt mc;
    mc.receiver = std::move(*recv_res);
    if (auto rlv = LowerLvalue(*mem->base, sidx, fb); rlv.has_value()) {
      mc.receiver_lval = std::move(*rlv);
    }
    mc.method = mem->member;
    mc.static_subprogram_id = static_sub_id;
    if (method_sub_id.has_value()) {
      const std::vector<lang::ExprPtr> empty_args;
      const std::vector<std::string> empty_names;
      if (auto ar = LowerOrderedCallArgs(*method_sub_id, empty_args, empty_names, sidx, fb, pkg_ctx,
                                         expr.loc, mc.args, mc.arg_lvals, &mc.default_arg_mask);
          !ar.has_value()) {
        return std::unexpected(std::move(ar).error());
      }
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc)), .loc = expr.loc});
  }

  return std::nullopt;
}

Result<ir::IrStmtPtr> Lowerer::LowerWaitOrderStmt(const lang::WaitOrderStmt& node, SourceLoc loc,
                                                  std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                  const std::string& pkg_ctx) {
  ir::WaitOrderIrStmt wo;
  wo.events.reserve(node.events.size());
  for (const lang::ExprPtr& ev : node.events) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered, LowerExpr(*ev, sidx, fb, nullptr, pkg_ctx));
    wo.events.push_back(std::move(lowered));
  }
  if (node.pass_stmt != nullptr) {
    SVPP_ASSIGN_OR_RETURN(wo.pass_stmt, LowerStmt(*node.pass_stmt, sidx, fb, pkg_ctx));
  }
  if (node.fail_stmt != nullptr) {
    SVPP_ASSIGN_OR_RETURN(wo.fail_stmt, LowerStmt(*node.fail_stmt, sidx, fb, pkg_ctx));
  }
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(wo), .loc = loc});
}

Result<ir::IrStmtPtr> Lowerer::LowerForceReleaseStmt(const lang::ForceReleaseStmt& node,
                                                     SourceLoc loc, std::optional<size_t> sidx,
                                                     LocalFrameBuilder* fb,
                                                     const std::string& pkg_ctx) {
  const ForbidAssignmentExpr restrict_assignment(fb);
  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*node.lhs, sidx, fb));
  if (node.kind == lang::ForceReleaseStmt::Kind::kAssign ||
      node.kind == lang::ForceReleaseStmt::Kind::kDeassign) {
    SVPP_RETURN_IF_ERROR(CheckProceduralTarget(lhs, node.lhs->loc));
  }
  ir::ForceReleaseIrStmt::Kind fk = ir::ForceReleaseIrStmt::Kind::kForce;
  if (node.kind == lang::ForceReleaseStmt::Kind::kRelease) {
    fk = ir::ForceReleaseIrStmt::Kind::kRelease;
  } else if (node.kind == lang::ForceReleaseStmt::Kind::kAssign) {
    fk = ir::ForceReleaseIrStmt::Kind::kAssign;
  } else if (node.kind == lang::ForceReleaseStmt::Kind::kDeassign) {
    fk = ir::ForceReleaseIrStmt::Kind::kDeassign;
  }
  auto all_signal_leaves = [](auto&& self, const ir::IrLvalue& lv) noexcept -> bool {
    if (std::holds_alternative<ir::SignalLval>(lv.target)) {
      return true;
    }
    if (const auto* cl = std::get_if<ir::ConcatLval>(&lv.target)) {
      return !cl->parts.empty() &&
             std::ranges::all_of(cl->parts, [&](const ir::IrLvalue& p) { return self(self, p); });
    }
    return false;
  };
  if (std::holds_alternative<ir::ConcatLval>(lhs.target) &&
      all_signal_leaves(all_signal_leaves, lhs)) {
    const bool has_rhs =
        (fk == ir::ForceReleaseIrStmt::Kind::kForce || fk == ir::ForceReleaseIrStmt::Kind::kAssign);
    if (has_rhs && node.rhs == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "force/assign requires a right-hand expression", loc));
    }
    const uint32_t total_width = lhs.width;
    std::vector<ir::IrLvalue> leaves;
    auto flatten = [&](auto&& self, ir::IrLvalue&& lv) -> void {
      if (auto* cl = std::get_if<ir::ConcatLval>(&lv.target)) {
        for (ir::IrLvalue& part : cl->parts) {
          self(self, std::move(part));
        }
      } else {
        leaves.push_back(std::move(lv));
      }
    };
    flatten(flatten, std::move(lhs));
    ir::BlockIrStmt blk;
    blk.stmts.reserve(leaves.size());
    uint32_t rem_bits = total_width;
    for (ir::IrLvalue& leaf : leaves) {
      if (leaf.width == 0u) {
        continue;
      }
      rem_bits = (rem_bits >= leaf.width) ? (rem_bits - leaf.width) : 0u;
      auto* leaf_sl = std::get_if<ir::SignalLval>(&leaf.target);
      ir::IrExprPtr leaf_rhs;
      std::vector<SignalId> rhs_reads;
      if (has_rhs) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_rhs,
                              LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
        if (total_width > 0u) {
          base_rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::CastIrExpr{.target_width = total_width,
                                     .target_signed = std::nullopt,
                                     .operand = std::move(base_rhs)},
              .loc = loc,
          });
        }
        leaf_rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::SliceIrExpr{.base = std::move(base_rhs),
                                    .lsb_expr = MakeConstU32(rem_bits, loc),
                                    .width = leaf.width,
                                    .result_signed = false,
                                    .base_lsb = 0,
                                    .base_descending = true,
                                    .raw_zero_based = true},
            .loc = loc,
        });
        CollectExprReads(*leaf_rhs, rhs_reads);
        std::ranges::sort(rhs_reads);
        rhs_reads.erase(std::ranges::unique(rhs_reads).begin(), rhs_reads.end());
      }
      blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::ForceReleaseIrStmt{
                  .kind = fk,
                  .signal = leaf_sl->signal,
                  .slice = std::move(leaf_sl->slice),
                  .rhs = std::move(leaf_rhs),
                  .rhs_reads = std::move(rhs_reads),
              },
          .loc = loc,
      }));
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk), .loc = loc});
  }
  auto* sl = std::get_if<ir::SignalLval>(&lhs.target);
  if (sl == nullptr) {
    if (node.kind == lang::ForceReleaseStmt::Kind::kAssign) {
      if (node.rhs == nullptr) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "procedural assign requires a right-hand expression", loc));
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr rhs, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
      return std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::AssignIrStmt{
                  .non_blocking = false,
                  .lhs = std::move(lhs),
                  .rhs = std::move(rhs),
              },
          .loc = loc,
      });
    }
    if (node.kind == lang::ForceReleaseStmt::Kind::kDeassign) {
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "force/release target must be a signal", loc));
  }
  ir::IrExprPtr rhs;
  std::vector<SignalId> rhs_reads;
  if (node.rhs != nullptr) {
    SVPP_ASSIGN_OR_RETURN(rhs, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
    CollectExprReads(*rhs, rhs_reads);
    std::ranges::sort(rhs_reads);
    rhs_reads.erase(std::ranges::unique(rhs_reads).begin(), rhs_reads.end());
  }
  return std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node =
          ir::ForceReleaseIrStmt{
              .kind = fk,
              .signal = sl->signal,
              .slice = std::move(sl->slice),
              .rhs = std::move(rhs),
              .rhs_reads = std::move(rhs_reads),
          },
      .loc = loc,
  });
}

std::optional<ir::IrLvalue> Lowerer::TryLowerHierarchicalSignalLvalue(const lang::MemberExpr& mem,
                                                                      std::optional<size_t> sidx,
                                                                      LocalFrameBuilder* fb) const {
  const auto target_sidx = ResolveHierarchicalScopeTarget(*mem.base, sidx, fb);
  if (!target_sidx.has_value() || *target_sidx >= scopes_.size()) {
    return std::nullopt;
  }
  const ScopeContext& tctx = scopes_[*target_sidx];
  const auto sid = tctx.FindDirectSignal(mem.member);
  if (!sid.has_value()) {
    return std::nullopt;
  }
  const ir::SimSignal& s = design_.signals[sid->Index()];
  return ir::IrLvalue{
      .target = ir::SignalLval{.signal = *sid, .slice = std::nullopt},
      .width = s.width,
      .is_signed = s.is_signed,
      .four_state = s.four_state,
      .is_real = s.is_real,
      .hvl_kind = s.hvl_kind,
      .class_id = s.class_id,
      .enum_id = s.enum_id,
  };
}

bool Lowerer::IsProcessScopeIdent(const lang::IdentExpr& id) noexcept {
  return id.package_scope == "process" || id.package_scope == "std::process" ||
         (id.scope_chain.size() == 2u && id.scope_chain[0].name == "std" &&
          id.scope_chain[1].name == "process");
}

std::optional<int64_t> Lowerer::LookupProcessStateEnum(const lang::IdentExpr& id) noexcept {
  if (!IsProcessScopeIdent(id)) {
    return std::nullopt;
  }
  if (id.name == "FINISHED")
    return 0;
  if (id.name == "RUNNING")
    return 1;
  if (id.name == "WAITING")
    return 2;
  if (id.name == "SUSPENDED")
    return 3;
  if (id.name == "KILLED")
    return 4;
  return std::nullopt;
}

ir::ConstraintExprPtr CloneConstraintExpr(const ir::ConstraintExpr& ce) {
  auto mk = [&](ir::ConstraintExprVariant v) {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = ce.loc});
  };
  auto c = [](const ir::ConstraintExprPtr& p) -> ir::ConstraintExprPtr {
    return p ? CloneConstraintExpr(*p) : nullptr;
  };
  return std::visit(
      [&](const auto& n) -> ir::ConstraintExprPtr {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr> || std::is_same_v<T, ir::CVarRefExpr> ||
                      std::is_same_v<T, ir::CArraySizeExpr>)
          return mk(n);
        else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>)
          return mk(ir::CArrayIndexExpr{n.array_name, c(n.index), n.elem_width, n.elem_signed,
                                        n.field_suffix});
        else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>)
          return mk(ir::CArrayReduceExpr{n.array_name, n.op, c(n.with_expr), n.item_var,
                                         n.index_var, n.elem_width, n.elem_signed, n.is_obj_array});
        else if constexpr (std::is_same_v<T, ir::CUnaryExpr>)
          return mk(ir::CUnaryExpr{n.op, c(n.operand)});
        else if constexpr (std::is_same_v<T, ir::CBinaryExpr>)
          return mk(ir::CBinaryExpr{n.op, c(n.lhs), c(n.rhs)});
        else if constexpr (std::is_same_v<T, ir::CTernaryExpr>)
          return mk(ir::CTernaryExpr{c(n.cond), c(n.then_expr), c(n.else_expr)});
        else if constexpr (std::is_same_v<T, ir::CSliceExpr>)
          return mk(ir::CSliceExpr{c(n.base), n.msb, n.lsb});
        else if constexpr (std::is_same_v<T, ir::CCastExpr>)
          return mk(ir::CCastExpr{n.target_width, n.target_signed, c(n.operand)});
        else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>)
          return mk(ir::CSysFuncExpr{n.kind, c(n.arg)});
        else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>)
          return mk(ir::CLoopFoldExpr{n.iter_var, n.iter_width, n.iter_signed, c(n.init_expr),
                                      c(n.limit_expr), n.cond_op, n.cond_signed, n.cmp_width,
                                      c(n.step_expr), n.acc_var, n.result_width, n.result_signed,
                                      n.reverse_fold, c(n.init_acc), c(n.body_expr), n.max_iters});
        else {
          ir::CInsideExpr out{.value = c(n.value), .ranges = {}};
          for (const auto& r : n.ranges)
            out.ranges.push_back({c(r.low), c(r.high), r.is_tol_plus_minus, r.is_tol_plus_pct});
          return mk(std::move(out));
        }
      },
      ce.node);
}

uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;

namespace {
ir::ConstraintExprPtr MkCrv(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}
}  // namespace

std::optional<int64_t> CrvPureConstI64(const ir::ConstraintExprPtr& e) noexcept {
  const auto* ce = e ? std::get_if<ir::CConstExpr>(&e->node) : nullptr;
  const auto u = (ce && ce->value.IsKnown()) ? ce->value.Resize(64u, ce->value.IsSigned()).ToU64()
                                             : std::nullopt;
  return u ? std::optional<int64_t>(static_cast<int64_t>(*u)) : std::nullopt;
}

ir::ConstraintExprPtr CrvPureFoldU(ir::CUnaryOp op, ir::ConstraintExprPtr opnd, SourceLoc loc) {
  const auto* ce = std::get_if<ir::CConstExpr>(&opnd->node);
  if (ce && ce->value.IsKnown() && ce->value.Width() <= 64u) {
    if (op == ir::CUnaryOp::kPlus)
      return opnd;
    if (const auto u = ce->value.Resize(64u, ce->value.IsSigned()).ToU64()) {
      const uint32_t w = std::max<uint32_t>(1u, ce->value.Width());
      const uint64_t m = (w >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1u), r = *u & m;
      using U = ir::CUnaryOp;
      if (op == U::kMinus || op == U::kBitNot)
        return MkCrv(ir::CConstExpr{Logic4::FromU64(w, ((op == U::kMinus) ? (~r + 1u) : ~r) & m,
                                                    ce->value.IsSigned())},
                     loc);
      const bool b = (op == U::kLogNot || op == U::kRedNor) ? !r
                     : (op == U::kRedAnd)                   ? (r == m)
                     : (op == U::kRedNand)                  ? (r != m)
                     : (op == U::kRedOr)                    ? (r != 0u)
                     : (op == U::kRedXor)                   ? ((std::popcount(r) & 1) != 0)
                                                            : ((std::popcount(r) & 1) == 0);
      return MkCrv(ir::CConstExpr{Logic4::FromU64(1u, b, false)}, loc);
    }
  }
  return MkCrv(ir::CUnaryExpr{op, std::move(opnd)}, loc);
}

ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc) {
  const auto* lc = std::get_if<ir::CConstExpr>(&lhs->node);
  const auto* rc = std::get_if<ir::CConstExpr>(&rhs->node);
  if (lc && rc && lc->value.IsKnown() && rc->value.IsKnown() && lc->value.Width() <= 64u &&
      rc->value.Width() <= 64u) {
    const uint32_t w = std::max(lc->value.Width(), rc->value.Width()), lw = lc->value.Width();
    const bool sgn = lc->value.IsSigned() && rc->value.IsSigned();
    const auto lu = lc->value.Resize(64u, sgn).ToU64(), ru = rc->value.Resize(64u, sgn).ToU64();
    if (lu && ru) {
      const uint64_t a = *lu, b = *ru, lm = (lw >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << lw) - 1u);
      const auto sa = static_cast<int64_t>(a), sb = static_cast<int64_t>(b);
      using O = ir::CBinaryOp;
      if (op >= O::kLogAnd && op <= O::kGe) {
        const bool v = (op == O::kLogAnd)    ? (a && b)
                       : (op == O::kLogOr)   ? (a || b)
                       : (op == O::kImplies) ? (!a || b)
                       : (op == O::kIff)     ? ((a != 0u) == (b != 0u))
                       : (op == O::kEq)      ? (a == b)
                       : (op == O::kNeq)     ? (a != b)
                       : (op == O::kLt)      ? (sgn ? sa < sb : a < b)
                       : (op == O::kLe)      ? (sgn ? sa <= sb : a <= b)
                       : (op == O::kGt)      ? (sgn ? sa > sb : a > b)
                                             : (sgn ? sa >= sb : a >= b);
        return MkCrv(ir::CConstExpr{Logic4::FromU64(1u, v, false)}, loc);
      }
      if (op >= O::kShl) {
        const auto sl = lc->value.Resize(64u, lc->value.IsSigned()).ToU64();
        const auto sr = rc->value.Resize(64u, false).ToU64();
        if (!sl || !sr)
          return MkCrv(ir::CBinaryExpr{op, std::move(lhs), std::move(rhs)}, loc);
        const uint64_t sh = *sr;
        const auto ssa = static_cast<int64_t>(*sl);
        const uint64_t v = (op == O::kShl || op == O::kAShl) ? (sh >= 64u ? 0u : (*sl << sh))
                           : (op == O::kAShr && lc->value.IsSigned())
                               ? static_cast<uint64_t>(sh >= 64u ? (ssa < 0 ? -1 : 0) : (ssa >> sh))
                               : (sh >= 64u ? 0u : ((*sl & lm) >> sh));
        return MkCrv(ir::CConstExpr{Logic4::FromU64(lw, v, lc->value.IsSigned())}, loc);
      }
      if ((op != O::kDiv && op != O::kMod) || b != 0u) {
        const bool md = (sgn && sa == std::numeric_limits<int64_t>::min() && sb == -1);
        const uint64_t v =
            (op == O::kAdd)   ? (a + b)
            : (op == O::kSub) ? (a - b)
            : (op == O::kMul) ? (a * b)
            : (op == O::kDiv)
                ? (md ? static_cast<uint64_t>(sa) : (sgn ? static_cast<uint64_t>(sa / sb) : a / b))
            : (op == O::kMod)    ? (md ? 0u : (sgn ? static_cast<uint64_t>(sa % sb) : a % b))
            : (op == O::kBitAnd) ? (a & b)
            : (op == O::kBitOr)  ? (a | b)
            : (op == O::kBitXor) ? (a ^ b)
                                 : ~(a ^ b);
        return MkCrv(ir::CConstExpr{Logic4::FromU64(w, v, sgn)}, loc);
      }
    }
  }
  return MkCrv(ir::CBinaryExpr{op, std::move(lhs), std::move(rhs)}, loc);
}

ir::ConstraintExprPtr CrvPureFoldT(ir::ConstraintExprPtr c, ir::ConstraintExprPtr t,
                                   ir::ConstraintExprPtr e, SourceLoc loc) {
  if (const auto cv = CrvPureConstI64(c))
    return *cv ? std::move(t) : std::move(e);
  return MkCrv(ir::CTernaryExpr{std::move(c), std::move(t), std::move(e)}, loc);
}

ir::ConstraintExprPtr CrvPureFoldSlice(ir::ConstraintExprPtr base, uint32_t msb, uint32_t lsb,
                                       SourceLoc loc) {
  if (msb < lsb)
    std::swap(msb, lsb);
  const uint32_t sw = msb - lsb + 1u;
  if (const auto* ce = std::get_if<ir::CConstExpr>(&base->node); ce && ce->value.IsKnown()) {
    Logic4 out = Logic4::Zero(sw, false);
    for (uint32_t b = 0u; b < sw; ++b)
      out.SetBit(b, (lsb + b < ce->value.Width()) ? ce->value.Bit(lsb + b) : Bit4::kZero);
    return MkCrv(ir::CConstExpr{std::move(out)}, loc);
  }
  return MkCrv(ir::CSliceExpr{std::move(base), msb, lsb}, loc);
}

ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn) {
  if (!val || w == 0u || w > 4096u)
    return val;
  if (const auto* ce = std::get_if<ir::CConstExpr>(&val->node); ce && ce->value.IsKnown())
    return MkCrv(ir::CConstExpr{ce->value.Resize(w, ce->value.IsSigned()).Resize(w, sgn)},
                 val->loc);
  if (const auto* cc = std::get_if<ir::CCastExpr>(&val->node);
      cc && cc->target_width == w && cc->target_signed == sgn)
    return val;
  const SourceLoc vloc = val->loc;
  return MkCrv(ir::CCastExpr{w, sgn, std::move(val)}, vloc);
}

ir::ConstraintExprPtr CrvPureMatchCasezLit(const ir::ConstraintExprPtr& sel, const lang::Expr& pat,
                                           bool allow_x) {
  const auto* lit = std::get_if<lang::IntLiteralExpr>(&pat.node);
  auto lv = lit ? Logic4::ParseSvLiteral(lit->raw) : std::nullopt;
  if (!lv || lv->IsKnown())
    return nullptr;
  const uint32_t pw = std::max<uint32_t>({1u, lv->Width(), InferConstraintExprWidth(*sel)});
  Logic4 msk = Logic4::Zero(pw, false), val = Logic4::Zero(pw, false);
  for (uint32_t b = 0u; b < pw; ++b) {
    const Bit4 bit = (b < lv->Width()) ? lv->Bit(b) : Bit4::kZero;
    if (bit == Bit4::kX) {
      if (!allow_x)
        return MkCrv(ir::CConstExpr{Logic4::Zero(1u, false)}, pat.loc);
      continue;
    }
    if (bit != Bit4::kZ) {
      msk.SetBit(b, Bit4::kOne);
      val.SetBit(b, bit);
    }
  }
  return CrvPureFoldB(ir::CBinaryOp::kEq,
                      CrvPureFoldB(ir::CBinaryOp::kBitAnd, CloneConstraintExpr(*sel),
                                   MkCrv(ir::CConstExpr{msk}, pat.loc), pat.loc),
                      MkCrv(ir::CConstExpr{val}, pat.loc), pat.loc);
}

}  // namespace svpp::frontend::detail
