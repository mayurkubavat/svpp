#include "svpp/ir/partition.hpp"

#include <algorithm>
#include <type_traits>
#include <variant>

namespace svpp::ir {

namespace {

bool IsParallelSafeExpr(const IrExpr& expr) noexcept {
  return std::visit(
      [](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr> || std::is_same_v<T, StringConstExpr> ||
                      std::is_same_v<T, SignalReadExpr> || std::is_same_v<T, LocalReadExpr> ||
                      std::is_same_v<T, ThisIrExpr> || std::is_same_v<T, NullIrExpr> ||
                      std::is_same_v<T, DollarIrExpr> || std::is_same_v<T, ScopeHandleIrExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          for (const IrExprPtr& idx : node.indices) {
            if (idx != nullptr && !IsParallelSafeExpr(*idx)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          return node.operand == nullptr || IsParallelSafeExpr(*node.operand);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          return (node.lhs == nullptr || IsParallelSafeExpr(*node.lhs)) &&
                 (node.rhs == nullptr || IsParallelSafeExpr(*node.rhs));
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          return (node.cond == nullptr || IsParallelSafeExpr(*node.cond)) &&
                 (node.then_expr == nullptr || IsParallelSafeExpr(*node.then_expr)) &&
                 (node.else_expr == nullptr || IsParallelSafeExpr(*node.else_expr));
        } else if constexpr (std::is_same_v<T, ConcatIrExpr> ||
                             std::is_same_v<T, ReplicateIrExpr>) {
          for (const IrExprPtr& el : node.parts) {
            if (el != nullptr && !IsParallelSafeExpr(*el)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          return (node.base == nullptr || IsParallelSafeExpr(*node.base)) &&
                 (node.lsb_expr == nullptr || IsParallelSafeExpr(*node.lsb_expr));
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          return node.operand == nullptr || IsParallelSafeExpr(*node.operand);
        } else if constexpr (std::is_same_v<T, ScopeArrayIndexIrExpr>) {
          return node.index_expr == nullptr || IsParallelSafeExpr(*node.index_expr);
        } else {
          // SV function calls, DPI/sysfunc calls, HVL heap/method/randomize ops mutate shared
          // Kernel::Impl runtime state (sync_call_depth, current_local_metas_, hvl_heap, etc.)
          // and must execute on the deterministic serial wave.
          return false;
        }
      },
      expr.node);
}

bool IsParallelSafeLvalue(const IrLvalue& lval) noexcept {
  return std::visit(
      [](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval>) {
          return !target.slice.has_value() || target.slice->lsb_expr == nullptr ||
                 IsParallelSafeExpr(*target.slice->lsb_expr);
        } else if constexpr (std::is_same_v<T, ArrayLval>) {
          for (const IrExprPtr& idx : target.indices) {
            if (idx != nullptr && !IsParallelSafeExpr(*idx)) {
              return false;
            }
          }
          return !target.slice.has_value() || target.slice->lsb_expr == nullptr ||
                 IsParallelSafeExpr(*target.slice->lsb_expr);
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!IsParallelSafeLvalue(part)) {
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

bool IsParallelSafeContAssign(const SimProcess& proc) noexcept {
  if (proc.cont_rhs != nullptr && !IsParallelSafeExpr(*proc.cont_rhs)) {
    return false;
  }
  if (proc.body != nullptr) {
    const auto* assign = std::get_if<AssignIrStmt>(&proc.body->node);
    if (assign == nullptr) {
      return false;
    }
    if (assign->rhs != nullptr && !IsParallelSafeExpr(*assign->rhs)) {
      return false;
    }
    if (!IsParallelSafeLvalue(assign->lhs)) {
      return false;
    }
  }
  return true;
}

}  // namespace

PartitionPlan BuildPartitionPlan(const SimDesign& design, uint32_t num_partitions) {
  const uint32_t kParts = std::max<uint32_t>(1, num_partitions);
  PartitionPlan plan;
  plan.num_partitions = kParts;
  plan.process_partition.resize(design.processes.size(), 0u);
  plan.buckets.resize(kParts);
  plan.parallel_eligible.resize(design.processes.size(), false);

  // Processes eligible for parallel wave evaluation: pure combinational continuous assigns
  // (free of function/HVL/sysfunc calls) and gate primitives.
  for (size_t i = 0; i < design.processes.size(); ++i) {
    const SimProcess& proc = design.processes[i];
    const bool eligible =
        (proc.kind == SimProcessKind::kGatePrimitive) ||
        (proc.kind == SimProcessKind::kContinuousAssign && IsParallelSafeContAssign(proc));
    plan.parallel_eligible[i] = eligible;
    const auto bucket = static_cast<uint32_t>(i % kParts);
    plan.process_partition[i] = bucket;
    plan.buckets[bucket].push_back(proc.id);
  }
  return plan;
}

}  // namespace svpp::ir
