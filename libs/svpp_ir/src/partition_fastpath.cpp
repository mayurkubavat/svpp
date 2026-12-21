/// @file partition_fastpath.cpp
/// @brief Force-target scanning and 2-state <=32-bit fast-path cone eligibility checks
///        consumed by `BuildPartitionPlan`.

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
    return !sl->slice.has_value() && sl->clocking_skew == 0u &&
           !sl->clocking_block_id.has_value() &&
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
        } else if constexpr (std::is_same_v<T, AssertIrStmt> || std::is_same_v<T, ExpectIrStmt> ||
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
          return node.intra_delay == nullptr && node.intra_cycle_delay == nullptr &&
                 node.rhs != nullptr && IsTwoStateFastLval(design, forced_sigs, node.lhs) &&
                 IsTwoStateFastExpr(design, forced_sigs, *node.rhs);
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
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

}  // namespace svpp::ir::detail
