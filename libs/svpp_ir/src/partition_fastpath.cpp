/// @file partition_fastpath.cpp
/// @brief Force-target scanning and 2-state <=32-bit fast-path cone eligibility checks
///        consumed by `BuildPartitionPlan`.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <variant>

#include "partition_internal.hpp"

namespace svpp::ir::detail {

namespace {

bool IsTwoStateFastSignal(const SimDesign& design, const std::vector<bool>& forced_sigs,
                          SignalId sig, bool for_write = false) noexcept {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return false;
  }
  if (sig.Index() < forced_sigs.size() && forced_sigs[sig.Index()]) {
    return false;
  }
  const SimSignal& s = design.signals[sig.Index()];
  if (s.hvl_kind != HvlKind::kNone || s.is_real || s.four_state || s.width == 0u || s.width > 32u) {
    return false;
  }
  if (for_write && s.backing_net.IsValid()) {
    return false;
  }
  return true;
}

bool IsTwoStateFastExpr(const SimDesign& design, const std::vector<bool>& forced_sigs,
                        const IrExpr& expr) noexcept {
  if (expr.cached_width > 32u) {
    return false;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          if (node.is_real || node.is_unsized_fill) {
            return false;
          }
          return node.value.Width() <= 32u && node.value.IsKnown();
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          return IsTwoStateFastSignal(design, forced_sigs, node.signal);
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          return !node.four_state && node.width >= 1u && node.width <= 32u;
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.op == IrUnaryOp::kPostInc || node.op == IrUnaryOp::kPreInc ||
              node.op == IrUnaryOp::kPostDec || node.op == IrUnaryOp::kPreDec) {
            return false;
          }
          return node.operand != nullptr && IsTwoStateFastExpr(design, forced_sigs, *node.operand);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          if (node.op == IrBinaryOp::kDiv || node.op == IrBinaryOp::kMod ||
              node.op == IrBinaryOp::kPow || node.op == IrBinaryOp::kWildEq ||
              node.op == IrBinaryOp::kWildNeq || node.op == IrBinaryOp::kImplies ||
              node.op == IrBinaryOp::kIff) {
            return false;
          }
          return node.lhs != nullptr && node.rhs != nullptr &&
                 IsTwoStateFastExpr(design, forced_sigs, *node.lhs) &&
                 IsTwoStateFastExpr(design, forced_sigs, *node.rhs);
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          return node.cond != nullptr && node.then_expr != nullptr && node.else_expr != nullptr &&
                 IsTwoStateFastExpr(design, forced_sigs, *node.cond) &&
                 IsTwoStateFastExpr(design, forced_sigs, *node.then_expr) &&
                 IsTwoStateFastExpr(design, forced_sigs, *node.else_expr);
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > 32u) {
            return false;
          }
          return node.operand != nullptr && IsTwoStateFastExpr(design, forced_sigs, *node.operand);
        } else {
          return false;
        }
      },
      expr.node);
}

bool IsTwoStateFastLval(const SimDesign& design, const std::vector<bool>& forced_sigs,
                        const IrLvalue& lval) noexcept {
  if (lval.hvl_kind != HvlKind::kNone || lval.is_real || lval.four_state || lval.width == 0u ||
      lval.width > 32u) {
    return false;
  }
  if (const auto* sl = std::get_if<SignalLval>(&lval.target); sl != nullptr) {
    return !sl->slice.has_value() && sl->ClockingSkew() == 0u &&
           !sl->ClockingBlockId().has_value() &&
           IsTwoStateFastSignal(design, forced_sigs, sl->signal, /*for_write=*/true);
  }
  if (const auto* ll = std::get_if<LocalLval>(&lval.target); ll != nullptr) {
    return !ll->slice.has_value() && !ll->four_state && ll->width >= 1u && ll->width <= 32u;
  }
  return false;
}

}  // namespace

void ScanStmtForceTargets(const IrStmt* stmt, std::vector<bool>& forced_sigs,
                          bool& any_force) noexcept {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ForceReleaseIrStmt>) {
          any_force = true;
          if (node.signal.IsValid() && node.signal.Index() < forced_sigs.size()) {
            forced_sigs[node.signal.Index()] = true;
          }
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            ScanStmtForceTargets(s.get(), forced_sigs, any_force);
          }
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          ScanStmtForceTargets(node.then_branch.get(), forced_sigs, any_force);
          ScanStmtForceTargets(node.else_branch.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          for (const CaseIrItem& item : node.items) {
            ScanStmtForceTargets(item.body.get(), forced_sigs, any_force);
          }
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& s : node.init) {
            ScanStmtForceTargets(s.get(), forced_sigs, any_force);
          }
          for (const IrStmtPtr& s : node.step) {
            ScanStmtForceTargets(s.get(), forced_sigs, any_force);
          }
          ScanStmtForceTargets(node.body.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<AssertIrStmt>>) {
          if (node != nullptr) {
            ScanStmtForceTargets(node->pass_stmt.get(), forced_sigs, any_force);
            ScanStmtForceTargets(node->fail_stmt.get(), forced_sigs, any_force);
          }
        } else if constexpr (std::is_same_v<T, ExpectIrStmt> ||
                             std::is_same_v<T, WaitOrderIrStmt>) {
          ScanStmtForceTargets(node.pass_stmt.get(), forced_sigs, any_force);
          ScanStmtForceTargets(node.fail_stmt.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, WhileIrStmt> || std::is_same_v<T, RepeatIrStmt> ||
                             std::is_same_v<T, ForeverIrStmt> || std::is_same_v<T, DelayIrStmt> ||
                             std::is_same_v<T, EventWaitIrStmt> ||
                             std::is_same_v<T, WaitCondIrStmt> ||
                             std::is_same_v<T, WaitEventHandleIrStmt> ||
                             std::is_same_v<T, CycleDelayIrStmt>) {
          ScanStmtForceTargets(node.body.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, ForkIrStmt>) {
          for (const IrStmtPtr& b : node.branches) {
            ScanStmtForceTargets(b.get(), forced_sigs, any_force);
          }
        }
      },
      stmt->node);
}

bool IsTwoStateFastStmt(const SimDesign& design, const std::vector<bool>& forced_sigs,
                        const IrStmt& stmt) noexcept {
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NopStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            if (s != nullptr && !IsTwoStateFastStmt(design, forced_sigs, *s)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          return !node.HasIntraTiming() && node.rhs != nullptr &&
                 IsTwoStateFastLval(design, forced_sigs, node.lhs) &&
                 IsTwoStateFastExpr(design, forced_sigs, *node.rhs);
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          if (node.qualifier != IrBranchQualifier::kNone) {
            return false;
          }
          if (node.cond == nullptr || !IsTwoStateFastExpr(design, forced_sigs, *node.cond)) {
            return false;
          }
          if (node.then_branch != nullptr &&
              !IsTwoStateFastStmt(design, forced_sigs, *node.then_branch)) {
            return false;
          }
          if (node.else_branch != nullptr &&
              !IsTwoStateFastStmt(design, forced_sigs, *node.else_branch)) {
            return false;
          }
          return true;
        } else {
          return false;
        }
      },
      stmt.node);
}

bool AllLocalsTwoStateFast(const SimProcess& proc) noexcept {
  for (const LocalSlotMeta& lm : proc.locals) {
    if (lm.hvl_kind != HvlKind::kNone || lm.is_real || lm.four_state || lm.width == 0u ||
        lm.width > 32u) {
      return false;
    }
  }
  return true;
}

namespace {

enum class SubVisitState : uint8_t {
  kUnvisited = 0,
  kVisiting = 1,
  kVisited = 2,
};

constexpr uint32_t SaturatingAddCost(uint32_t base, uint32_t delta) noexcept {
  return (base > std::numeric_limits<uint32_t>::max() - delta)
             ? std::numeric_limits<uint32_t>::max()
             : (base + delta);
}

bool IsNumericSubSignal(const SimDesign& design, SignalId sig) noexcept {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return false;
  }
  const SimSignal& meta = design.signals[sig.Index()];
  return meta.hvl_kind == HvlKind::kNone && !meta.is_real;
}

bool IsNumericSubArray(const SimDesign& design, ArrayId arr) noexcept {
  return arr.IsValid() && arr.Index() < design.arrays.size() &&
         design.arrays[arr.Index()].hvl_elem_kind == HvlKind::kNone;
}

bool EvalSubPureDfs(const SimDesign& design, uint32_t sub_id, std::vector<SubVisitState>& visit,
                    std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs);

bool IsPureSubExpr(const SimDesign& design, const IrExpr& expr, std::vector<SubVisitState>& visit,
                   std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  cost = SaturatingAddCost(cost, 1u);
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          return !node.is_real;
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          return IsNumericSubSignal(design, node.signal);
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          if (!IsNumericSubArray(design, node.array) ||
              node.indices.size() != design.arrays[node.array.Index()].dims.size()) {
            return false;
          }
          for (const IrExprPtr& idx : node.indices) {
            if (idx != nullptr && !IsPureSubExpr(design, *idx, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.op == IrUnaryOp::kPostInc || node.op == IrUnaryOp::kPreInc ||
              node.op == IrUnaryOp::kPostDec || node.op == IrUnaryOp::kPreDec) {
            return false;
          }
          return node.operand == nullptr ||
                 IsPureSubExpr(design, *node.operand, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          return (node.lhs == nullptr ||
                  IsPureSubExpr(design, *node.lhs, visit, pure_subs, sub_costs, cost)) &&
                 (node.rhs == nullptr ||
                  IsPureSubExpr(design, *node.rhs, visit, pure_subs, sub_costs, cost));
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          return (node.cond == nullptr ||
                  IsPureSubExpr(design, *node.cond, visit, pure_subs, sub_costs, cost)) &&
                 (node.then_expr == nullptr ||
                  IsPureSubExpr(design, *node.then_expr, visit, pure_subs, sub_costs, cost)) &&
                 (node.else_expr == nullptr ||
                  IsPureSubExpr(design, *node.else_expr, visit, pure_subs, sub_costs, cost));
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !IsPureSubExpr(design, *el, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr &&
              !IsPureSubExpr(design, *node.dyn_count, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !IsPureSubExpr(design, *el, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          if (node.tag_check || node.is_real || node.is_string) {
            return false;
          }
          return (node.base == nullptr ||
                  IsPureSubExpr(design, *node.base, visit, pure_subs, sub_costs, cost)) &&
                 (node.lsb_expr == nullptr ||
                  IsPureSubExpr(design, *node.lsb_expr, visit, pure_subs, sub_costs, cost));
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id) {
            return false;
          }
          return node.operand == nullptr ||
                 IsPureSubExpr(design, *node.operand, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr &&
              !IsPureSubExpr(design, *node.value, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          for (const InsideIrRange& r : node.ranges) {
            if (r.low != nullptr &&
                !IsPureSubExpr(design, *r.low, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
            if (r.high != nullptr &&
                !IsPureSubExpr(design, *r.high, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, SysFuncIrExpr>) {
          switch (node.kind) {
            case SysFuncKind::kIsUnknown:
            case SysFuncKind::kOneHot:
            case SysFuncKind::kOneHot0:
            case SysFuncKind::kCountOnes:
            case SysFuncKind::kClog2:
            case SysFuncKind::kSigned:
            case SysFuncKind::kUnsigned:
            case SysFuncKind::kBits:
              return node.args.size() == 1u && node.args[0] != nullptr &&
                     IsPureSubExpr(design, *node.args[0], visit, pure_subs, sub_costs, cost);
            default:
              return false;
          }
        } else if constexpr (std::is_same_v<T, FuncCallIrExpr>) {
          if (node.preserve_this || node.subprogram_id >= design.subprograms.size()) {
            return false;
          }
          if (!EvalSubPureDfs(design, node.subprogram_id, visit, pure_subs, sub_costs)) {
            return false;
          }
          for (const IrExprPtr& a : node.args) {
            if (a != nullptr && !IsPureSubExpr(design, *a, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          cost = SaturatingAddCost(cost, sub_costs[node.subprogram_id]);
          return true;
        } else {
          return false;
        }
      },
      expr.node);
}

bool IsPureSubSlice(const SimDesign& design, const BitSliceTarget& slice,
                    std::vector<SubVisitState>& visit, std::vector<bool>& pure_subs,
                    std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  for (const BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (cur->lsb_expr != nullptr &&
        !IsPureSubExpr(design, *cur->lsb_expr, visit, pure_subs, sub_costs, cost)) {
      return false;
    }
  }
  return true;
}

bool IsPureSubLocalLvalue(const SimDesign& design, const IrLvalue& lval,
                          std::vector<SubVisitState>& visit, std::vector<bool>& pure_subs,
                          std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  if (lval.hvl_kind != HvlKind::kNone || lval.is_real) {
    return false;
  }
  return std::visit(
      [&](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, LocalLval>) {
          return !target.slice.has_value() ||
                 IsPureSubSlice(design, *target.slice, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!IsPureSubLocalLvalue(design, part, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else {
          return false;
        }
      },
      lval.target);
}

bool IsPureSubStmt(const SimDesign& design, const IrStmt& stmt, std::vector<SubVisitState>& visit,
                   std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  cost = SaturatingAddCost(cost, 1u);
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NopStmt> || std::is_same_v<T, BreakIrStmt> ||
                      std::is_same_v<T, ContinueIrStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            if (s != nullptr && !IsPureSubStmt(design, *s, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          if (node.non_blocking || node.HasIntraTiming() || node.rhs == nullptr) {
            return false;
          }
          return IsPureSubLocalLvalue(design, node.lhs, visit, pure_subs, sub_costs, cost) &&
                 IsPureSubExpr(design, *node.rhs, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          if (node.cond == nullptr ||
              !IsPureSubExpr(design, *node.cond, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          if (node.then_branch != nullptr &&
              !IsPureSubStmt(design, *node.then_branch, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          if (node.else_branch != nullptr &&
              !IsPureSubStmt(design, *node.else_branch, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          if (node.selector == nullptr ||
              !IsPureSubExpr(design, *node.selector, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          for (const CaseIrItem& item : node.items) {
            for (const IrExprPtr& pat : item.patterns) {
              if (pat != nullptr &&
                  !IsPureSubExpr(design, *pat, visit, pure_subs, sub_costs, cost)) {
                return false;
              }
            }
            if (item.body != nullptr &&
                !IsPureSubStmt(design, *item.body, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& init : node.init) {
            if (init != nullptr &&
                !IsPureSubStmt(design, *init, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          if (node.cond != nullptr &&
              !IsPureSubExpr(design, *node.cond, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          for (const IrStmtPtr& step : node.step) {
            if (step != nullptr &&
                !IsPureSubStmt(design, *step, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          uint32_t body_cost = 0u;
          if (node.body != nullptr &&
              !IsPureSubStmt(design, *node.body, visit, pure_subs, sub_costs, body_cost)) {
            return false;
          }
          cost = SaturatingAddCost(cost, body_cost > (std::numeric_limits<uint32_t>::max() / 4u)
                                             ? std::numeric_limits<uint32_t>::max()
                                             : (body_cost * 4u));
          return true;
        } else if constexpr (std::is_same_v<T, ReturnIrStmt>) {
          return node.value == nullptr ||
                 IsPureSubExpr(design, *node.value, visit, pure_subs, sub_costs, cost);
        } else {
          return false;
        }
      },
      stmt.node);
}

bool EvalSubPureDfs(const SimDesign& design, uint32_t sub_id, std::vector<SubVisitState>& visit,
                    std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs) {
  if (sub_id >= design.subprograms.size()) {
    return false;
  }
  if (visit[sub_id] == SubVisitState::kVisited) {
    return pure_subs[sub_id];
  }
  if (visit[sub_id] == SubVisitState::kVisiting) {
    return false;  // Conservatively reject direct/mutual recursion.
  }
  visit[sub_id] = SubVisitState::kVisiting;

  const SimSubprogram& sub = design.subprograms[sub_id];
  bool ok = !sub.is_task && !sub.is_dpi_import && !sub.returns_void && !sub.return_is_real &&
            !sub.return_is_shortreal && sub.return_slot < sub.locals.size();
  if (ok) {
    for (const LocalSlotMeta& lm : sub.locals) {
      if (lm.hvl_kind != HvlKind::kNone || lm.is_real || !lm.embedded_handle_offsets.empty()) {
        ok = false;
        break;
      }
    }
  }
  if (ok) {
    for (const SubprogramArgMeta& arg : sub.args) {
      if (arg.dir != ArgDir::kInput || arg.is_real || arg.is_shortreal || arg.is_open_array ||
          arg.local_slot >= sub.locals.size()) {
        ok = false;
        break;
      }
    }
  }
  uint32_t cost = 1u;
  if (ok) {
    for (const IrStmtPtr& st : sub.body) {
      if (st != nullptr && !IsPureSubStmt(design, *st, visit, pure_subs, sub_costs, cost)) {
        ok = false;
        break;
      }
    }
  }

  pure_subs[sub_id] = ok;
  sub_costs[sub_id] = std::max<uint32_t>(1u, cost);
  visit[sub_id] = SubVisitState::kVisited;
  return ok;
}

}  // namespace

void BuildPureSubprogramMask(const SimDesign& design, std::vector<bool>& pure_subs,
                             std::vector<uint32_t>& sub_costs) {
  const size_t n = design.subprograms.size();
  pure_subs.assign(n, false);
  sub_costs.assign(n, 1u);
  std::vector<SubVisitState> visit(n, SubVisitState::kUnvisited);
  for (uint32_t i = 0; i < n; ++i) {
    if (visit[i] == SubVisitState::kUnvisited) {
      (void)EvalSubPureDfs(design, i, visit, pure_subs, sub_costs);
    }
  }
}

}  // namespace svpp::ir::detail
