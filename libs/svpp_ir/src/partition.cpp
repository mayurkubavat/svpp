/// @file partition.cpp
/// @brief Deterministic write-set analysis, parallel/fast-path eligibility classification,
///        and LPT-balanced bucket partitioning (`BuildPartitionPlan`).

#include "svpp/ir/partition.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <type_traits>
#include <unordered_set>
#include <variant>

#include "partition_internal.hpp"

namespace svpp::ir {

namespace {

struct SlotMaps {
  std::span<const SignalId> sigs;
  std::span<const ArrayId> arrs;
};

bool IsNumericSignal(const SimDesign& design, const SlotMaps& sm, SignalId sig) noexcept {
  sig = ResolveTemplateSignal(sig, sm.sigs);
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return false;
  }
  const SimSignal& meta = design.signals[sig.Index()];
  return meta.hvl_kind == HvlKind::kNone && !meta.is_real;
}

bool IsNumericArray(const SimDesign& design, const SlotMaps& sm, ArrayId arr) noexcept {
  arr = ResolveTemplateArray(arr, sm.arrs);
  if (!arr.IsValid() || arr.Index() >= design.arrays.size()) {
    return false;
  }
  const SimArray& meta = design.arrays[arr.Index()];
  return meta.hvl_elem_kind == HvlKind::kNone && !meta.elem_is_real;
}

bool AllLocalsNumeric(const std::vector<LocalSlotMeta>& locals) noexcept {
  for (const LocalSlotMeta& lm : locals) {
    if (lm.hvl_kind != HvlKind::kNone || lm.is_real) {
      return false;
    }
  }
  return true;
}

struct PureSubInfo {
  const std::vector<bool>& eligible;
  const std::vector<uint32_t>& costs;
};

bool IsParallelSafeExpr(const SimDesign& design, const SlotMaps& sm, const PureSubInfo& subs,
                        const IrExpr& expr, bool allow_locals, uint32_t& cost) noexcept {
  if (cost < std::numeric_limits<uint32_t>::max()) {
    ++cost;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          return !node.is_real;
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          return IsNumericSignal(design, sm, node.signal);
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          return allow_locals;
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          const ArrayId arr = ResolveTemplateArray(node.array, sm.arrs);
          if (!IsNumericArray(design, sm, arr) ||
              node.indices.size() != design.arrays[arr.Index()].dims.size()) {
            return false;
          }
          for (const IrExprPtr& idx : node.indices) {
            if (idx != nullptr && !IsParallelSafeExpr(design, sm, subs, *idx, allow_locals, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignmentIrExpr>) {
          return false;  // Requires ordered writes to simulation state.
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.op == IrUnaryOp::kPostInc || node.op == IrUnaryOp::kPreInc ||
              node.op == IrUnaryOp::kPostDec || node.op == IrUnaryOp::kPreDec) {
            return false;
          }
          return node.operand == nullptr ||
                 IsParallelSafeExpr(design, sm, subs, *node.operand, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          return (node.lhs == nullptr ||
                  IsParallelSafeExpr(design, sm, subs, *node.lhs, allow_locals, cost)) &&
                 (node.rhs == nullptr ||
                  IsParallelSafeExpr(design, sm, subs, *node.rhs, allow_locals, cost));
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          return (node.cond == nullptr ||
                  IsParallelSafeExpr(design, sm, subs, *node.cond, allow_locals, cost)) &&
                 (node.then_expr == nullptr ||
                  IsParallelSafeExpr(design, sm, subs, *node.then_expr, allow_locals, cost)) &&
                 (node.else_expr == nullptr ||
                  IsParallelSafeExpr(design, sm, subs, *node.else_expr, allow_locals, cost));
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !IsParallelSafeExpr(design, sm, subs, *el, allow_locals, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr &&
              !IsParallelSafeExpr(design, sm, subs, *node.dyn_count, allow_locals, cost)) {
            return false;
          }
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !IsParallelSafeExpr(design, sm, subs, *el, allow_locals, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          if (node.tag_check || node.is_real || node.is_string) {
            return false;
          }
          return (node.base == nullptr ||
                  IsParallelSafeExpr(design, sm, subs, *node.base, allow_locals, cost)) &&
                 (node.lsb_expr == nullptr ||
                  IsParallelSafeExpr(design, sm, subs, *node.lsb_expr, allow_locals, cost));
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id) {
            return false;
          }
          return node.operand == nullptr ||
                 IsParallelSafeExpr(design, sm, subs, *node.operand, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr &&
              !IsParallelSafeExpr(design, sm, subs, *node.value, allow_locals, cost)) {
            return false;
          }
          for (const InsideIrRange& r : node.ranges) {
            if (r.low != nullptr &&
                !IsParallelSafeExpr(design, sm, subs, *r.low, allow_locals, cost)) {
              return false;
            }
            if (r.high != nullptr &&
                !IsParallelSafeExpr(design, sm, subs, *r.high, allow_locals, cost)) {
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
              if (node.args.size() != 1u || node.args[0] == nullptr) {
                return false;
              }
              return IsParallelSafeExpr(design, sm, subs, *node.args[0], allow_locals, cost);
            default:
              return false;
          }
        } else if constexpr (std::is_same_v<T, FuncCallIrExpr>) {
          if (node.preserve_this || node.subprogram_id >= subs.eligible.size() ||
              !subs.eligible[node.subprogram_id]) {
            return false;
          }
          for (const IrExprPtr& a : node.args) {
            if (a != nullptr && !IsParallelSafeExpr(design, sm, subs, *a, allow_locals, cost)) {
              return false;
            }
          }
          const uint32_t sc = subs.costs[node.subprogram_id];
          cost = (cost > std::numeric_limits<uint32_t>::max() - sc)
                     ? std::numeric_limits<uint32_t>::max()
                     : (cost + sc);
          return true;
        } else {
          return false;
        }
      },
      expr.node);
}

bool IsParallelSafeSlice(const SimDesign& design, const SlotMaps& sm, const PureSubInfo& subs,
                         const BitSliceTarget& slice, bool allow_locals, uint32_t& cost) noexcept {
  for (const BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (cur->lsb_expr != nullptr &&
        !IsParallelSafeExpr(design, sm, subs, *cur->lsb_expr, allow_locals, cost)) {
      return false;
    }
  }
  return true;
}

bool IsParallelSafeLvalue(const SimDesign& design, const SlotMaps& sm, const PureSubInfo& subs,
                          const IrLvalue& lval, bool allow_locals, uint32_t& cost) noexcept {
  if (lval.hvl_kind != HvlKind::kNone || lval.is_real) {
    return false;
  }
  return std::visit(
      [&](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval>) {
          if (!IsNumericSignal(design, sm, target.signal) || target.ClockingSkew() != 0u ||
              target.ClockingBlockId().has_value()) {
            return false;
          }
          return !target.slice.has_value() ||
                 IsParallelSafeSlice(design, sm, subs, *target.slice, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayLval>>) {
          if (target == nullptr || !IsNumericArray(design, sm, target->array)) {
            return false;
          }
          for (const IrExprPtr& idx : target->indices) {
            if (idx != nullptr && !IsParallelSafeExpr(design, sm, subs, *idx, allow_locals, cost)) {
              return false;
            }
          }
          return !target->slice.has_value() ||
                 IsParallelSafeSlice(design, sm, subs, *target->slice, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, LocalLval>) {
          if (!allow_locals) {
            return false;
          }
          return !target.slice.has_value() ||
                 IsParallelSafeSlice(design, sm, subs, *target.slice, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!IsParallelSafeLvalue(design, sm, subs, part, allow_locals, cost)) {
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

bool LvalueContainsOnlyLocal(const IrLvalue& lval) noexcept {
  return std::holds_alternative<LocalLval>(lval.target);
}

bool LvalueContainsLocal(const IrLvalue& lval) noexcept {
  if (std::holds_alternative<LocalLval>(lval.target)) {
    return true;
  }
  if (const auto* cat = std::get_if<ConcatLval>(&lval.target); cat != nullptr) {
    for (const IrLvalue& part : cat->parts) {
      if (LvalueContainsLocal(part)) {
        return true;
      }
    }
  }
  return false;
}

bool IsParallelSafePureStmt(const SimDesign& design, const SlotMaps& sm, const PureSubInfo& subs,
                            const IrStmt& stmt, bool ff_nba_mode, uint32_t& cost) noexcept {
  if (cost < std::numeric_limits<uint32_t>::max()) {
    ++cost;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NopStmt> || std::is_same_v<T, BreakIrStmt> ||
                      std::is_same_v<T, ContinueIrStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            if (s != nullptr && !IsParallelSafePureStmt(design, sm, subs, *s, ff_nba_mode, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          if (node.HasIntraTiming() || node.rhs == nullptr) {
            return false;
          }
          if (ff_nba_mode) {
            if (LvalueContainsOnlyLocal(node.lhs)) {
              if (node.non_blocking) {
                return false;
              }
            } else {
              if (!node.non_blocking || LvalueContainsLocal(node.lhs)) {
                return false;
              }
            }
          } else {
            if (node.non_blocking) {
              return false;
            }
          }
          return IsParallelSafeExpr(design, sm, subs, *node.rhs, true, cost) &&
                 IsParallelSafeLvalue(design, sm, subs, node.lhs, true, cost);
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          if (node.cond == nullptr ||
              !IsParallelSafeExpr(design, sm, subs, *node.cond, true, cost)) {
            return false;
          }
          if (node.then_branch != nullptr &&
              !IsParallelSafePureStmt(design, sm, subs, *node.then_branch, ff_nba_mode, cost)) {
            return false;
          }
          if (node.else_branch != nullptr &&
              !IsParallelSafePureStmt(design, sm, subs, *node.else_branch, ff_nba_mode, cost)) {
            return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          if (node.selector == nullptr ||
              !IsParallelSafeExpr(design, sm, subs, *node.selector, true, cost)) {
            return false;
          }
          for (const CaseIrItem& item : node.items) {
            for (const IrExprPtr& pat : item.patterns) {
              if (pat != nullptr && !IsParallelSafeExpr(design, sm, subs, *pat, true, cost)) {
                return false;
              }
            }
            if (item.body != nullptr &&
                !IsParallelSafePureStmt(design, sm, subs, *item.body, ff_nba_mode, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& init : node.init) {
            if (init != nullptr &&
                !IsParallelSafePureStmt(design, sm, subs, *init, ff_nba_mode, cost)) {
              return false;
            }
          }
          if (node.cond != nullptr &&
              !IsParallelSafeExpr(design, sm, subs, *node.cond, true, cost)) {
            return false;
          }
          for (const IrStmtPtr& step : node.step) {
            if (step != nullptr &&
                !IsParallelSafePureStmt(design, sm, subs, *step, ff_nba_mode, cost)) {
              return false;
            }
          }
          uint32_t body_cost = 0;
          if (node.body != nullptr &&
              !IsParallelSafePureStmt(design, sm, subs, *node.body, ff_nba_mode, body_cost)) {
            return false;
          }
          const uint32_t scaled = (body_cost > std::numeric_limits<uint32_t>::max() / 4u)
                                      ? std::numeric_limits<uint32_t>::max()
                                      : (body_cost * 4u);
          cost = (cost > std::numeric_limits<uint32_t>::max() - scaled)
                     ? std::numeric_limits<uint32_t>::max()
                     : (cost + scaled);
          return true;
        } else {
          return false;
        }
      },
      stmt.node);
}

bool CollectExprReadSignals(const SlotMaps& sm, const IrExpr& expr,
                            std::unordered_set<uint32_t>& sigs, std::unordered_set<uint32_t>& arrs);

bool CollectSliceReadSignals(const SlotMaps& sm, const BitSliceTarget& slice,
                             std::unordered_set<uint32_t>& sigs,
                             std::unordered_set<uint32_t>& arrs) {
  for (const BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (cur->lsb_expr != nullptr && !CollectExprReadSignals(sm, *cur->lsb_expr, sigs, arrs)) {
      return false;
    }
  }
  return true;
}

bool CollectLvalReadSignals(const SlotMaps& sm, const IrLvalue& lval,
                            std::unordered_set<uint32_t>& sigs,
                            std::unordered_set<uint32_t>& arrs) {
  return std::visit(
      [&](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval> || std::is_same_v<T, LocalLval>) {
          return !target.slice.has_value() ||
                 CollectSliceReadSignals(sm, *target.slice, sigs, arrs);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayLval>>) {
          if (target == nullptr) {
            return false;
          }
          for (const IrExprPtr& idx : target->indices) {
            if (idx != nullptr && !CollectExprReadSignals(sm, *idx, sigs, arrs)) {
              return false;
            }
          }
          return !target->slice.has_value() ||
                 CollectSliceReadSignals(sm, *target->slice, sigs, arrs);
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!CollectLvalReadSignals(sm, part, sigs, arrs)) {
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

bool CollectExprReadSignals(const SlotMaps& sm, const IrExpr& expr,
                            std::unordered_set<uint32_t>& sigs,
                            std::unordered_set<uint32_t>& arrs) {
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr> || std::is_same_v<T, LocalReadExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          sigs.insert(ResolveTemplateSignal(node.signal, sm.sigs).raw);
          return true;
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          arrs.insert(ResolveTemplateArray(node.array, sm.arrs).raw);
          for (const IrExprPtr& idx : node.indices) {
            if (idx != nullptr && !CollectExprReadSignals(sm, *idx, sigs, arrs)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignmentIrExpr>) {
          return (node.lhs == nullptr || CollectLvalReadSignals(sm, *node.lhs, sigs, arrs)) &&
                 (node.rhs == nullptr || CollectExprReadSignals(sm, *node.rhs, sigs, arrs));
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          return node.operand == nullptr || CollectExprReadSignals(sm, *node.operand, sigs, arrs);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          return (node.lhs == nullptr || CollectExprReadSignals(sm, *node.lhs, sigs, arrs)) &&
                 (node.rhs == nullptr || CollectExprReadSignals(sm, *node.rhs, sigs, arrs));
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          return (node.cond == nullptr || CollectExprReadSignals(sm, *node.cond, sigs, arrs)) &&
                 (node.then_expr == nullptr ||
                  CollectExprReadSignals(sm, *node.then_expr, sigs, arrs)) &&
                 (node.else_expr == nullptr ||
                  CollectExprReadSignals(sm, *node.else_expr, sigs, arrs));
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !CollectExprReadSignals(sm, *el, sigs, arrs)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr &&
              !CollectExprReadSignals(sm, *node.dyn_count, sigs, arrs)) {
            return false;
          }
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !CollectExprReadSignals(sm, *el, sigs, arrs)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          return (node.base == nullptr || CollectExprReadSignals(sm, *node.base, sigs, arrs)) &&
                 (node.lsb_expr == nullptr ||
                  CollectExprReadSignals(sm, *node.lsb_expr, sigs, arrs));
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          return node.operand == nullptr || CollectExprReadSignals(sm, *node.operand, sigs, arrs);
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr && !CollectExprReadSignals(sm, *node.value, sigs, arrs)) {
            return false;
          }
          for (const InsideIrRange& r : node.ranges) {
            if (r.low != nullptr && !CollectExprReadSignals(sm, *r.low, sigs, arrs)) {
              return false;
            }
            if (r.high != nullptr && !CollectExprReadSignals(sm, *r.high, sigs, arrs)) {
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
                     CollectExprReadSignals(sm, *node.args[0], sigs, arrs);
            default:
              return false;
          }
        } else {
          return false;
        }
      },
      expr.node);
}

bool CollectLvalTargets(const SlotMaps& sm, const IrLvalue& lval,
                        std::unordered_set<uint32_t>& write_sigs,
                        std::unordered_set<uint32_t>& write_arrs,
                        std::unordered_set<uint32_t>& read_sigs,
                        std::unordered_set<uint32_t>& read_arrs) {
  return std::visit(
      [&](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval>) {
          write_sigs.insert(ResolveTemplateSignal(target.signal, sm.sigs).raw);
          return !target.slice.has_value() ||
                 CollectSliceReadSignals(sm, *target.slice, read_sigs, read_arrs);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayLval>>) {
          if (target == nullptr) {
            return false;
          }
          write_arrs.insert(ResolveTemplateArray(target->array, sm.arrs).raw);
          for (const IrExprPtr& idx : target->indices) {
            if (idx != nullptr && !CollectExprReadSignals(sm, *idx, read_sigs, read_arrs)) {
              return false;
            }
          }
          return !target->slice.has_value() ||
                 CollectSliceReadSignals(sm, *target->slice, read_sigs, read_arrs);
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!CollectLvalTargets(sm, part, write_sigs, write_arrs, read_sigs, read_arrs)) {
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

bool IsSplittableIndependentCombStmt(const SlotMaps& sm, const IrStmt* body, bool has_locals,
                                     uint32_t cost) {
  if (body == nullptr || has_locals || cost < 256u) {
    return false;
  }
  const auto* blk = std::get_if<BlockIrStmt>(&body->node);
  if (blk == nullptr || blk->stmts.size() < 4u) {
    return false;
  }
  std::unordered_set<uint32_t> write_sigs;
  std::unordered_set<uint32_t> write_arrs;
  std::unordered_set<uint32_t> read_sigs;
  std::unordered_set<uint32_t> read_arrs;
  for (const IrStmtPtr& s : blk->stmts) {
    if (s == nullptr) {
      continue;
    }
    const auto* asgn = std::get_if<AssignIrStmt>(&s->node);
    if (asgn == nullptr || asgn->non_blocking || asgn->rhs == nullptr) {
      return false;
    }
    std::unordered_set<uint32_t> stmt_write_sigs;
    std::unordered_set<uint32_t> stmt_write_arrs;
    if (!CollectLvalTargets(sm, asgn->lhs, stmt_write_sigs, stmt_write_arrs, read_sigs,
                            read_arrs)) {
      return false;
    }
    for (uint32_t ws : stmt_write_sigs) {
      if (!write_sigs.insert(ws).second) {
        return false;
      }
    }
    for (uint32_t wa : stmt_write_arrs) {
      if (!write_arrs.insert(wa).second) {
        return false;
      }
    }
    if (!CollectExprReadSignals(sm, *asgn->rhs, read_sigs, read_arrs)) {
      return false;
    }
  }
  for (uint32_t ws : write_sigs) {
    if (read_sigs.contains(ws)) {
      return false;
    }
  }
  for (uint32_t wa : write_arrs) {
    if (read_arrs.contains(wa)) {
      return false;
    }
  }
  return true;
}

bool AllLevelEvents(const std::vector<Sensitivity>& events) noexcept {
  if (events.empty()) {
    return false;
  }
  for (const Sensitivity& s : events) {
    if (s.edge != IrEdge::kLevel) {
      return false;
    }
  }
  return true;
}

bool IsParallelSafeContAssign(const SimDesign& design, const SlotMaps& sm, const PureSubInfo& subs,
                              const SimProcess& proc, uint32_t& cost) noexcept {
  const IrExpr* cont_rhs = design.ProcessContRhs(proc);
  const IrStmt* body = design.ProcessBody(proc);
  if (cont_rhs != nullptr && !IsParallelSafeExpr(design, sm, subs, *cont_rhs, false, cost)) {
    return false;
  }
  if (body != nullptr) {
    const auto* assign = std::get_if<AssignIrStmt>(&body->node);
    if (assign == nullptr) {
      return false;
    }
    if (assign->rhs != nullptr &&
        !IsParallelSafeExpr(design, sm, subs, *assign->rhs, false, cost)) {
      return false;
    }
    if (!IsParallelSafeLvalue(design, sm, subs, assign->lhs, false, cost)) {
      return false;
    }
  }
  return true;
}

bool IsParallelSafeGate(const SimDesign& design, const SlotMaps& sm, const PureSubInfo& subs,
                        const SimProcess& proc, uint32_t& cost) noexcept {
  if (!proc.gate_spec.has_value()) {
    return true;
  }
  const GateEvalSpec& spec = *proc.gate_spec;
  if (spec.data_expr != nullptr &&
      !IsParallelSafeExpr(design, sm, subs, *spec.data_expr, false, cost)) {
    return false;
  }
  if (spec.ctrl_expr != nullptr &&
      !IsParallelSafeExpr(design, sm, subs, *spec.ctrl_expr, false, cost)) {
    return false;
  }
  for (const IrExprPtr& ex : spec.extra_inputs) {
    if (ex != nullptr && !IsParallelSafeExpr(design, sm, subs, *ex, false, cost)) {
      return false;
    }
  }
  return true;
}

}  // namespace

PartitionPlan BuildPartitionPlan(const SimDesign& design, uint32_t num_partitions) {
  const uint32_t kParts = std::max<uint32_t>(1, num_partitions);
  const size_t n = design.processes.size();
  PartitionPlan plan;
  plan.num_partitions = kParts;
  plan.process_partition.resize(n, 0u);
  plan.buckets.resize(kParts);
  plan.parallel_eligible.resize(n, false);
  plan.parallel_comb_eligible.resize(n, false);
  plan.parallel_block_split.resize(n, false);
  plan.parallel_level_comb.resize(n, false);
  plan.parallel_ff_eligible.resize(n, false);
  plan.two_state_cone_eligible.resize(n, false);
  plan.four_state_narrow_cone_eligible.resize(n, false);
  plan.four_state_wide256_cone_eligible.resize(n, false);
  plan.signal_is_forced_target.resize(design.signals.size(), false);
  plan.design_has_procedural_force = false;
  plan.process_cost.resize(n, 1u);

  std::vector<uint32_t> sub_costs;
  detail::BuildPureSubprogramMask(design, plan.pure_subprogram_eligible, sub_costs);
  const PureSubInfo subs{.eligible = plan.pure_subprogram_eligible, .costs = sub_costs};

  for (const SimProcess& p : design.processes) {
    detail::ScanStmtForceTargets(p.body.get(), plan.signal_is_forced_target,
                                 plan.design_has_procedural_force);
  }
  for (const SimSubprogram& sub : design.subprograms) {
    for (const IrStmtPtr& s : sub.body) {
      detail::ScanStmtForceTargets(s.get(), plan.signal_is_forced_target,
                                   plan.design_has_procedural_force);
    }
  }
  for (const SimConcurrentAssert& a : design.assertions) {
    detail::ScanStmtForceTargets(a.pass_stmt.get(), plan.signal_is_forced_target,
                                 plan.design_has_procedural_force);
    detail::ScanStmtForceTargets(a.fail_stmt.get(), plan.signal_is_forced_target,
                                 plan.design_has_procedural_force);
  }

  for (size_t i = 0; i < n; ++i) {
    const SimProcess& proc = design.processes[i];
    const SlotMaps sm{.sigs = design.ProcessSigTable(proc), .arrs = design.ProcessArrTable(proc)};
    const IrStmt* body = design.ProcessBody(proc);
    const auto& locals = design.ProcessLocals(proc);
    uint32_t cost = 1u;
    if (proc.kind == SimProcessKind::kGatePrimitive) {
      plan.parallel_eligible[i] = IsParallelSafeGate(design, sm, subs, proc, cost);
    } else if (proc.kind == SimProcessKind::kContinuousAssign) {
      plan.parallel_eligible[i] = IsParallelSafeContAssign(design, sm, subs, proc, cost);
    } else if (proc.kind == SimProcessKind::kAlwaysComb && !proc.is_reactive && body != nullptr &&
               AllLocalsNumeric(locals)) {
      if (IsParallelSafePureStmt(design, sm, subs, *body, false, cost)) {
        plan.parallel_comb_eligible[i] = true;
        plan.parallel_block_split[i] =
            IsSplittableIndependentCombStmt(sm, body, !locals.empty(), cost);
      }
    } else if ((proc.kind == SimProcessKind::kAlwaysFf || proc.kind == SimProcessKind::kAlways) &&
               !proc.is_reactive && body != nullptr && AllLocalsNumeric(locals)) {
      auto has_iff_or_cb = [](const std::vector<Sensitivity>& evs) noexcept {
        for (const Sensitivity& s : evs) {
          if (s.iff_expr != nullptr || s.clocking_block_id.has_value()) {
            return true;
          }
        }
        return false;
      };
      if (const auto* ew = std::get_if<EventWaitIrStmt>(&body->node);
          ew != nullptr && !ew->events.empty() && ew->array_events.empty() &&
          ew->dynamic_events.empty() && !ew->sequence_monitor.has_value() &&
          !has_iff_or_cb(ew->events) && ew->body != nullptr) {
        if (proc.kind == SimProcessKind::kAlways && AllLevelEvents(ew->events)) {
          uint32_t comb_cost = 1u;
          if (IsParallelSafePureStmt(design, sm, subs, *ew->body, false, comb_cost)) {
            plan.parallel_level_comb[i] = true;
            plan.parallel_block_split[i] =
                IsSplittableIndependentCombStmt(sm, ew->body.get(), !locals.empty(), comb_cost);
            cost = comb_cost;
          } else {
            uint32_t latch_cost = 1u;
            if (IsParallelSafePureStmt(design, sm, subs, *ew->body, true, latch_cost)) {
              plan.parallel_ff_eligible[i] = true;
              cost = latch_cost;
            }
          }
        } else if (IsParallelSafePureStmt(design, sm, subs, *ew->body, true, cost)) {
          plan.parallel_ff_eligible[i] = true;
        }
      }
    }
    detail::ClassifyProcessFastPath(design, plan, i);
    plan.process_cost[i] = std::max<uint32_t>(1u, cost);
  }

  // Gather canonical write sets for parallel-eligible processes once to drive both
  // topological combinational levelization and disjoint-write partition assignment.
  std::vector<std::vector<uint32_t>> proc_sig_writes(n);
  std::vector<std::vector<uint32_t>> proc_arr_writes(design.arrays.empty() ? 0u : n);
  for (size_t i = 0u; i < n; ++i) {
    const bool is_comb = plan.parallel_eligible[i] || plan.parallel_comb_eligible[i] ||
                         plan.parallel_level_comb[i];
    if (!is_comb && !plan.parallel_ff_eligible[i]) {
      continue;
    }
    detail::GatherProcessWriteSets(
        design, design.processes[i], proc_sig_writes[i],
        (is_comb && !proc_arr_writes.empty()) ? &proc_arr_writes[i] : nullptr);
  }

  detail::ComputeTopologicalCombLevels(design, plan, proc_sig_writes, proc_arr_writes);
  detail::AssignPartitionsAndDisjointCommitSafety(design, plan, proc_sig_writes);
  return plan;
}

}  // namespace svpp::ir
