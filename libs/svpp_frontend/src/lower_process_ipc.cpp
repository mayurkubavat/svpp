/**
 * @file lower_process_ipc.cpp
 * @brief IEEE 1800-2023 §9.7 `process` class handles, `wait_order`, `force`/`release`, and
 * hierarchical lvalue helpers.
 */
#include <fmt/format.h>

#include <algorithm>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {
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
        id->name == "$dumpflush") {
      ir::DumpControlIrStmt dc;
      if (id->name == "$dumpoff") {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpOff;
      } else if (id->name == "$dumpon") {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpOn;
      } else if (id->name == "$dumpflush") {
        dc.kind = ir::DumpControlIrStmt::Kind::kDumpFlush;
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
      if (cdef.vtable.contains(id->name)) {
        if (auto acc = CheckMethodAccess(cdef, id->name, expr.loc); !acc.has_value()) {
          return std::unexpected(std::move(acc).error());
        }
        ir::HvlMethodCallIrStmt mc;
        mc.receiver =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        mc.method = id->name;
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
      }
      // IEEE 1800-2023 §18.6.1: built-in `pre_randomize` / `post_randomize` paren-less call.
      if (id->name == "pre_randomize" || id->name == "post_randomize") {
        ir::HvlMethodCallIrStmt mc;
        mc.receiver =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        mc.method = id->name;
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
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

    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      if (auto acc = CheckMethodAccess(*cdef, mem->member, expr.loc); !acc.has_value()) {
        return std::unexpected(std::move(acc).error());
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
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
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
                  .intra_delay = nullptr,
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
  ir::ForceReleaseIrStmt::Kind fk = ir::ForceReleaseIrStmt::Kind::kForce;
  if (node.kind == lang::ForceReleaseStmt::Kind::kRelease) {
    fk = ir::ForceReleaseIrStmt::Kind::kRelease;
  } else if (node.kind == lang::ForceReleaseStmt::Kind::kAssign) {
    fk = ir::ForceReleaseIrStmt::Kind::kAssign;
  } else if (node.kind == lang::ForceReleaseStmt::Kind::kDeassign) {
    fk = ir::ForceReleaseIrStmt::Kind::kDeassign;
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

}  // namespace svpp::frontend::detail
