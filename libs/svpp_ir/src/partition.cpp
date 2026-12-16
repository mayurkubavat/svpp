#include "svpp/ir/partition.hpp"

#include <algorithm>
#include <numeric>
#include <type_traits>
#include <unordered_set>
#include <variant>

namespace svpp::ir {

namespace {

bool IsNumericSignal(const SimDesign& design, SignalId sig) noexcept {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return false;
  }
  const SimSignal& meta = design.signals[sig.Index()];
  return meta.hvl_kind == HvlKind::kNone && !meta.is_real;
}

bool IsNumericArray(const SimDesign& design, ArrayId arr) noexcept {
  return arr.IsValid() && arr.Index() < design.arrays.size();
}

bool AllLocalsNumeric(const SimProcess& proc) noexcept {
  for (const LocalSlotMeta& lm : proc.locals) {
    if (lm.hvl_kind != HvlKind::kNone || lm.is_real) {
      return false;
    }
  }
  return true;
}

bool IsParallelSafeExpr(const SimDesign& design, const IrExpr& expr, bool allow_locals,
                        uint32_t& cost) noexcept {
  ++cost;
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          return !node.is_real;
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          return IsNumericSignal(design, node.signal);
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          return allow_locals;
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          if (!IsNumericArray(design, node.array)) {
            return false;
          }
          for (const IrExprPtr& idx : node.indices) {
            if (idx != nullptr && !IsParallelSafeExpr(design, *idx, allow_locals, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignmentIrExpr>) {
          return false;  // Requires ordered writes to simulation state.
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          // Reject inc/dec expressions because they mutate state inside `EvalExpr`.
          if (node.op == IrUnaryOp::kPostInc || node.op == IrUnaryOp::kPreInc ||
              node.op == IrUnaryOp::kPostDec || node.op == IrUnaryOp::kPreDec) {
            return false;
          }
          return node.operand == nullptr ||
                 IsParallelSafeExpr(design, *node.operand, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          return (node.lhs == nullptr ||
                  IsParallelSafeExpr(design, *node.lhs, allow_locals, cost)) &&
                 (node.rhs == nullptr || IsParallelSafeExpr(design, *node.rhs, allow_locals, cost));
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          return (node.cond == nullptr ||
                  IsParallelSafeExpr(design, *node.cond, allow_locals, cost)) &&
                 (node.then_expr == nullptr ||
                  IsParallelSafeExpr(design, *node.then_expr, allow_locals, cost)) &&
                 (node.else_expr == nullptr ||
                  IsParallelSafeExpr(design, *node.else_expr, allow_locals, cost));
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !IsParallelSafeExpr(design, *el, allow_locals, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr &&
              !IsParallelSafeExpr(design, *node.dyn_count, allow_locals, cost)) {
            return false;
          }
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !IsParallelSafeExpr(design, *el, allow_locals, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          // The pure worker evaluator cannot report a failing active-tag check.
          if (node.tag_check) {
            return false;
          }
          return (node.base == nullptr ||
                  IsParallelSafeExpr(design, *node.base, allow_locals, cost)) &&
                 (node.lsb_expr == nullptr ||
                  IsParallelSafeExpr(design, *node.lsb_expr, allow_locals, cost));
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int) {
            return false;
          }
          return node.operand == nullptr ||
                 IsParallelSafeExpr(design, *node.operand, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr &&
              !IsParallelSafeExpr(design, *node.value, allow_locals, cost)) {
            return false;
          }
          for (const InsideIrRange& r : node.ranges) {
            if (r.low != nullptr && !IsParallelSafeExpr(design, *r.low, allow_locals, cost)) {
              return false;
            }
            if (r.high != nullptr && !IsParallelSafeExpr(design, *r.high, allow_locals, cost)) {
              return false;
            }
          }
          return true;
        } else {
          // SV function calls, DPI/sysfunc calls, HVL heap/method/randomize ops mutate shared
          // Kernel::Impl runtime state and must execute on the deterministic serial wave.
          return false;
        }
      },
      expr.node);
}

bool IsParallelSafeLvalue(const SimDesign& design, const IrLvalue& lval, bool allow_locals,
                          uint32_t& cost) noexcept {
  if (lval.hvl_kind != HvlKind::kNone) {
    return false;
  }
  return std::visit(
      [&](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval>) {
          if (!IsNumericSignal(design, target.signal) || target.clocking_skew != 0u ||
              target.clocking_block_id.has_value()) {
            return false;
          }
          return !target.slice.has_value() || target.slice->lsb_expr == nullptr ||
                 IsParallelSafeExpr(design, *target.slice->lsb_expr, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, ArrayLval>) {
          if (!IsNumericArray(design, target.array)) {
            return false;
          }
          for (const IrExprPtr& idx : target.indices) {
            if (idx != nullptr && !IsParallelSafeExpr(design, *idx, allow_locals, cost)) {
              return false;
            }
          }
          return !target.slice.has_value() || target.slice->lsb_expr == nullptr ||
                 IsParallelSafeExpr(design, *target.slice->lsb_expr, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, LocalLval>) {
          if (!allow_locals) {
            return false;
          }
          return !target.slice.has_value() || target.slice->lsb_expr == nullptr ||
                 IsParallelSafeExpr(design, *target.slice->lsb_expr, allow_locals, cost);
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!IsParallelSafeLvalue(design, part, allow_locals, cost)) {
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

bool IsParallelSafePureStmt(const SimDesign& design, const IrStmt& stmt, bool ff_nba_mode,
                            uint32_t& cost) noexcept {
  ++cost;
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NopStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            if (s != nullptr && !IsParallelSafePureStmt(design, *s, ff_nba_mode, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          if (node.intra_delay != nullptr || node.intra_cycle_delay != nullptr ||
              node.rhs == nullptr) {
            return false;
          }
          if (ff_nba_mode) {
            // In pure always_ff parallel mode: signal/array writes MUST be non-blocking (`<=`),
            // while local loop/scratch variable writes MUST be blocking (`=`).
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
            // In pure always_comb parallel mode: all assignments must be blocking (`=`).
            if (node.non_blocking) {
              return false;
            }
          }
          return IsParallelSafeExpr(design, *node.rhs, true, cost) &&
                 IsParallelSafeLvalue(design, node.lhs, true, cost);
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          if (node.cond == nullptr || !IsParallelSafeExpr(design, *node.cond, true, cost)) {
            return false;
          }
          if (node.then_branch != nullptr &&
              !IsParallelSafePureStmt(design, *node.then_branch, ff_nba_mode, cost)) {
            return false;
          }
          if (node.else_branch != nullptr &&
              !IsParallelSafePureStmt(design, *node.else_branch, ff_nba_mode, cost)) {
            return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          if (node.selector == nullptr || !IsParallelSafeExpr(design, *node.selector, true, cost)) {
            return false;
          }
          for (const CaseIrItem& item : node.items) {
            for (const IrExprPtr& pat : item.patterns) {
              if (pat != nullptr && !IsParallelSafeExpr(design, *pat, true, cost)) {
                return false;
              }
            }
            if (item.body != nullptr &&
                !IsParallelSafePureStmt(design, *item.body, ff_nba_mode, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& init : node.init) {
            if (init != nullptr && !IsParallelSafePureStmt(design, *init, ff_nba_mode, cost)) {
              return false;
            }
          }
          if (node.cond != nullptr && !IsParallelSafeExpr(design, *node.cond, true, cost)) {
            return false;
          }
          for (const IrStmtPtr& step : node.step) {
            if (step != nullptr && !IsParallelSafePureStmt(design, *step, ff_nba_mode, cost)) {
              return false;
            }
          }
          uint32_t body_cost = 0;
          if (node.body != nullptr &&
              !IsParallelSafePureStmt(design, *node.body, ff_nba_mode, body_cost)) {
            return false;
          }
          cost += body_cost * 4u;
          return true;
        } else {
          return false;
        }
      },
      stmt.node);
}

void CollectExprReadSignals(const IrExpr& expr, std::unordered_set<uint32_t>& sigs,
                            std::unordered_set<uint32_t>& arrs) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, SignalReadExpr>) {
          sigs.insert(node.signal.raw);
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          arrs.insert(node.array.raw);
          for (const IrExprPtr& idx : node.indices) {
            if (idx != nullptr) {
              CollectExprReadSignals(*idx, sigs, arrs);
            }
          }
        } else if constexpr (std::is_same_v<T, AssignmentIrExpr>) {
          CollectExprReadSignals(*node.rhs, sigs, arrs);
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.operand != nullptr) {
            CollectExprReadSignals(*node.operand, sigs, arrs);
          }
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          if (node.lhs != nullptr) {
            CollectExprReadSignals(*node.lhs, sigs, arrs);
          }
          if (node.rhs != nullptr) {
            CollectExprReadSignals(*node.rhs, sigs, arrs);
          }
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          if (node.cond != nullptr) {
            CollectExprReadSignals(*node.cond, sigs, arrs);
          }
          if (node.then_expr != nullptr) {
            CollectExprReadSignals(*node.then_expr, sigs, arrs);
          }
          if (node.else_expr != nullptr) {
            CollectExprReadSignals(*node.else_expr, sigs, arrs);
          }
        } else if constexpr (std::is_same_v<T, ConcatIrExpr> ||
                             std::is_same_v<T, ReplicateIrExpr>) {
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr) {
              CollectExprReadSignals(*el, sigs, arrs);
            }
          }
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          if (node.base != nullptr) {
            CollectExprReadSignals(*node.base, sigs, arrs);
          }
          if (node.lsb_expr != nullptr) {
            CollectExprReadSignals(*node.lsb_expr, sigs, arrs);
          }
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.operand != nullptr) {
            CollectExprReadSignals(*node.operand, sigs, arrs);
          }
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr) {
            CollectExprReadSignals(*node.value, sigs, arrs);
          }
          for (const InsideIrRange& r : node.ranges) {
            if (r.low != nullptr) {
              CollectExprReadSignals(*r.low, sigs, arrs);
            }
            if (r.high != nullptr) {
              CollectExprReadSignals(*r.high, sigs, arrs);
            }
          }
        }
      },
      expr.node);
}

bool CollectLvalTargets(const IrLvalue& lval, std::unordered_set<uint32_t>& write_sigs,
                        std::unordered_set<uint32_t>& write_arrs,
                        std::unordered_set<uint32_t>& read_sigs,
                        std::unordered_set<uint32_t>& read_arrs) {
  return std::visit(
      [&](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval>) {
          write_sigs.insert(target.signal.raw);
          if (target.slice.has_value() && target.slice->lsb_expr != nullptr) {
            CollectExprReadSignals(*target.slice->lsb_expr, read_sigs, read_arrs);
          }
          return true;
        } else if constexpr (std::is_same_v<T, ArrayLval>) {
          write_arrs.insert(target.array.raw);
          for (const IrExprPtr& idx : target.indices) {
            if (idx != nullptr) {
              CollectExprReadSignals(*idx, read_sigs, read_arrs);
            }
          }
          if (target.slice.has_value() && target.slice->lsb_expr != nullptr) {
            CollectExprReadSignals(*target.slice->lsb_expr, read_sigs, read_arrs);
          }
          return true;
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!CollectLvalTargets(part, write_sigs, write_arrs, read_sigs, read_arrs)) {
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

/// Returns true if a pure combinational block (`always_comb` or Verilog-2001 `always @(*)`)
/// is a flat list of >= 4 blocking assignments whose RHS/index expressions never read any
/// signal or array written by the block (e.g. wide CRC/LFSR XOR matrices).
bool IsSplittableIndependentCombStmt(const IrStmt* body, bool has_locals, uint32_t cost) {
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
    if (!CollectLvalTargets(asgn->lhs, write_sigs, write_arrs, read_sigs, read_arrs)) {
      return false;
    }
    CollectExprReadSignals(*asgn->rhs, read_sigs, read_arrs);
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

bool IsParallelSafeContAssign(const SimDesign& design, const SimProcess& proc,
                              uint32_t& cost) noexcept {
  if (proc.cont_rhs != nullptr && !IsParallelSafeExpr(design, *proc.cont_rhs, false, cost)) {
    return false;
  }
  if (proc.body != nullptr) {
    const auto* assign = std::get_if<AssignIrStmt>(&proc.body->node);
    if (assign == nullptr) {
      return false;
    }
    if (assign->rhs != nullptr && !IsParallelSafeExpr(design, *assign->rhs, false, cost)) {
      return false;
    }
    if (!IsParallelSafeLvalue(design, assign->lhs, false, cost)) {
      return false;
    }
  }
  return true;
}

bool IsParallelSafeGate(const SimDesign& design, const SimProcess& proc, uint32_t& cost) noexcept {
  if (!proc.gate_spec.has_value()) {
    return true;
  }
  const GateEvalSpec& spec = *proc.gate_spec;
  if (spec.data_expr != nullptr && !IsParallelSafeExpr(design, *spec.data_expr, false, cost)) {
    return false;
  }
  if (spec.ctrl_expr != nullptr && !IsParallelSafeExpr(design, *spec.ctrl_expr, false, cost)) {
    return false;
  }
  for (const IrExprPtr& ex : spec.extra_inputs) {
    if (ex != nullptr && !IsParallelSafeExpr(design, *ex, false, cost)) {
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
  plan.process_cost.resize(n, 1u);

  for (size_t i = 0; i < n; ++i) {
    const SimProcess& proc = design.processes[i];
    uint32_t cost = 1u;
    if (proc.kind == SimProcessKind::kGatePrimitive) {
      plan.parallel_eligible[i] = IsParallelSafeGate(design, proc, cost);
    } else if (proc.kind == SimProcessKind::kContinuousAssign) {
      plan.parallel_eligible[i] = IsParallelSafeContAssign(design, proc, cost);
    } else if (proc.kind == SimProcessKind::kAlwaysComb && !proc.is_reactive &&
               proc.body != nullptr && AllLocalsNumeric(proc)) {
      if (IsParallelSafePureStmt(design, *proc.body, false, cost)) {
        plan.parallel_comb_eligible[i] = true;
        plan.parallel_block_split[i] =
            IsSplittableIndependentCombStmt(proc.body.get(), !proc.locals.empty(), cost);
      }
    } else if ((proc.kind == SimProcessKind::kAlwaysFf || proc.kind == SimProcessKind::kAlways) &&
               !proc.is_reactive && proc.body != nullptr && AllLocalsNumeric(proc)) {
      if (const auto* ew = std::get_if<EventWaitIrStmt>(&proc.body->node);
          ew != nullptr && !ew->events.empty() && ew->dynamic_events.empty() &&
          ew->body != nullptr) {
        if (proc.kind == SimProcessKind::kAlways && AllLevelEvents(ew->events)) {
          uint32_t comb_cost = 1u;
          if (IsParallelSafePureStmt(design, *ew->body, false, comb_cost)) {
            plan.parallel_level_comb[i] = true;
            plan.parallel_block_split[i] =
                IsSplittableIndependentCombStmt(ew->body.get(), !proc.locals.empty(), comb_cost);
            cost = comb_cost;
          }
        } else if (IsParallelSafePureStmt(design, *ew->body, true, cost)) {
          plan.parallel_ff_eligible[i] = true;
        }
      }
    }
    plan.process_cost[i] = std::max<uint32_t>(1u, cost);
  }

  // Weight-balanced LPT bin packing (heaviest processes assigned first, ProcessId tie-breaker).
  std::vector<size_t> order(n);
  for (size_t i = 0; i < n; ++i) {
    order[i] = i;
  }
  std::ranges::stable_sort(
      order, [&](size_t a, size_t b) { return plan.process_cost[a] > plan.process_cost[b]; });
  std::vector<uint64_t> bucket_load(kParts, 0u);
  for (size_t idx : order) {
    uint32_t best = 0u;
    for (uint32_t p = 1u; p < kParts; ++p) {
      if (bucket_load[p] < bucket_load[best]) {
        best = p;
      }
    }
    plan.process_partition[idx] = best;
    bucket_load[best] += plan.process_cost[idx];
    plan.buckets[best].push_back(design.processes[idx].id);
  }
  // Keep every bucket sorted by ascending ProcessId for deterministic order.
  for (auto& b : plan.buckets) {
    std::ranges::sort(b, [](ProcessId a, ProcessId b_id) { return a.raw < b_id.raw; });
  }
  return plan;
}

}  // namespace svpp::ir
