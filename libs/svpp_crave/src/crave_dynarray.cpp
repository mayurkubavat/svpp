// =============================================================================
// crave_dynarray.cpp — Dynamic Array `.size()` Two-Phase Filtering Helpers
// =============================================================================
//
// Architectural invariants:
//   * IEEE 1800-2023 §18.5.8 requires dynamic/queue `.size()` constraints to be
//     solved before allocating element variables; this module identifies which
//     active random dynamic arrays have `.size()` constraints, computes a safe
//     upper bound (`[kDefaultDynArraySizeCap, kHardDynArraySizeCap]`), and
//     filters Phase-1 items to omit any item referencing dynamic-array elements.
//   * Element-free constraints (including `arr.size()`, scalars, and fixed-size
//     arrays) are preserved in Phase 1 so size variables respect coupled scalar
//     constraints before Phase-2 element allocation.
// =============================================================================

/// @file crave_dynarray.cpp
/// @brief Dynamic-array `.size()` discovery, length cap estimation, and Phase-1 item filtering.

#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <unordered_set>
#include <variant>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Default upper bound on unconstrained dynamic-array lengths during Phase 1.
constexpr uint32_t kDefaultDynArraySizeCap = 256u;

/// @brief Absolute upper bound preventing pathological solver blow-up on huge size constants.
constexpr uint32_t kHardDynArraySizeCap = 4096u;

/// @brief Walks `expr` collecting dynamic-array `.size()` targets and bounded numeric constants.
void CollectSizeRefsExpr(const ir::ConstraintExpr& expr, std::unordered_set<std::string>& out_names,
                         uint32_t& max_const) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          if (const auto u = node.value.ToU64(); u.has_value() && *u <= kHardDynArraySizeCap) {
            max_const = std::max<uint32_t>(max_const, static_cast<uint32_t>(*u));
          }
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          out_names.insert(node.array_name);
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          if (node.with_expr) {
            CollectSizeRefsExpr(*node.with_expr, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          if (node.index) {
            CollectSizeRefsExpr(*node.index, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          if (node.operand) {
            CollectSizeRefsExpr(*node.operand, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.lhs) {
            CollectSizeRefsExpr(*node.lhs, out_names, max_const);
          }
          if (node.rhs) {
            CollectSizeRefsExpr(*node.rhs, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          if (node.cond) {
            CollectSizeRefsExpr(*node.cond, out_names, max_const);
          }
          if (node.then_expr) {
            CollectSizeRefsExpr(*node.then_expr, out_names, max_const);
          }
          if (node.else_expr) {
            CollectSizeRefsExpr(*node.else_expr, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          if (node.base) {
            CollectSizeRefsExpr(*node.base, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          if (node.operand) {
            CollectSizeRefsExpr(*node.operand, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (node.arg) {
            CollectSizeRefsExpr(*node.arg, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          if (node.value) {
            CollectSizeRefsExpr(*node.value, out_names, max_const);
          }
          for (const ir::CInsideRange& r : node.ranges) {
            if (r.low) {
              CollectSizeRefsExpr(*r.low, out_names, max_const);
            }
            if (r.high) {
              CollectSizeRefsExpr(*r.high, out_names, max_const);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          if (node.init_expr) {
            CollectSizeRefsExpr(*node.init_expr, out_names, max_const);
          }
          if (node.limit_expr) {
            CollectSizeRefsExpr(*node.limit_expr, out_names, max_const);
          }
          if (node.step_expr) {
            CollectSizeRefsExpr(*node.step_expr, out_names, max_const);
          }
          if (node.init_acc) {
            CollectSizeRefsExpr(*node.init_acc, out_names, max_const);
          }
          if (node.body_expr) {
            CollectSizeRefsExpr(*node.body_expr, out_names, max_const);
          }
        }
      },
      expr.node);
}

/// @brief Recursively collects `.size()` references and bounded constants across a constraint item.
void CollectSizeRefsItem(const ir::ConstraintItem& item, std::unordered_set<std::string>& out_names,
                         uint32_t& max_const) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          if (node.expr) {
            CollectSizeRefsExpr(*node.expr, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          if (node.target) {
            CollectSizeRefsExpr(*node.target, out_names, max_const);
          }
          for (const ir::DistItemIR& di : node.items) {
            if (di.low) {
              CollectSizeRefsExpr(*di.low, out_names, max_const);
            }
            if (di.high) {
              CollectSizeRefsExpr(*di.high, out_names, max_const);
            }
            if (di.weight) {
              CollectSizeRefsExpr(*di.weight, out_names, max_const);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          for (const ir::ConstraintExprPtr& e : node.before_exprs) {
            if (e) {
              CollectSizeRefsExpr(*e, out_names, max_const);
            }
          }
          for (const ir::ConstraintExprPtr& e : node.after_exprs) {
            if (e) {
              CollectSizeRefsExpr(*e, out_names, max_const);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          if (node.cond) {
            CollectSizeRefsExpr(*node.cond, out_names, max_const);
          }
          for (const ir::ConstraintItem& sub : node.body) {
            CollectSizeRefsItem(sub, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          if (node.cond) {
            CollectSizeRefsExpr(*node.cond, out_names, max_const);
          }
          for (const ir::ConstraintItem& sub : node.then_body) {
            CollectSizeRefsItem(sub, out_names, max_const);
          }
          for (const ir::ConstraintItem& sub : node.else_body) {
            CollectSizeRefsItem(sub, out_names, max_const);
          }
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (t) {
              CollectSizeRefsExpr(*t, out_names, max_const);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          for (const ir::ConstraintItem& sub : node.body) {
            CollectSizeRefsItem(sub, out_names, max_const);
          }
        }
      },
      item.node);
}

/// @brief Returns `true` if `expr` indexes or reduces elements of any dynamic array in
/// `dyn_arrays`.
[[nodiscard]] bool ExprRefsDynArrayElem(const ir::ConstraintExpr& expr,
                                        const std::unordered_set<std::string>& dyn_arrays) {
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          if (dyn_arrays.contains(node.array_name)) {
            return true;
          }
          return node.index && ExprRefsDynArrayElem(*node.index, dyn_arrays);
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          if (dyn_arrays.contains(node.array_name)) {
            return true;
          }
          return node.with_expr && ExprRefsDynArrayElem(*node.with_expr, dyn_arrays);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          return node.operand && ExprRefsDynArrayElem(*node.operand, dyn_arrays);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          return (node.lhs && ExprRefsDynArrayElem(*node.lhs, dyn_arrays)) ||
                 (node.rhs && ExprRefsDynArrayElem(*node.rhs, dyn_arrays));
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return (node.cond && ExprRefsDynArrayElem(*node.cond, dyn_arrays)) ||
                 (node.then_expr && ExprRefsDynArrayElem(*node.then_expr, dyn_arrays)) ||
                 (node.else_expr && ExprRefsDynArrayElem(*node.else_expr, dyn_arrays));
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return node.base && ExprRefsDynArrayElem(*node.base, dyn_arrays);
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return node.operand && ExprRefsDynArrayElem(*node.operand, dyn_arrays);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          return node.arg && ExprRefsDynArrayElem(*node.arg, dyn_arrays);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          if (node.value && ExprRefsDynArrayElem(*node.value, dyn_arrays)) {
            return true;
          }
          for (const ir::CInsideRange& r : node.ranges) {
            if ((r.low && ExprRefsDynArrayElem(*r.low, dyn_arrays)) ||
                (r.high && ExprRefsDynArrayElem(*r.high, dyn_arrays))) {
              return true;
            }
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          auto refs_dyn_size = [&](auto&& self, const ir::ConstraintExpr* e) -> bool {
            if (e == nullptr) {
              return false;
            }
            return std::visit(
                [&](const auto& sn) -> bool {
                  using ST = std::decay_t<decltype(sn)>;
                  if constexpr (std::is_same_v<ST, ir::CArraySizeExpr>) {
                    return dyn_arrays.contains(sn.array_name);
                  } else if constexpr (std::is_same_v<ST, ir::CUnaryExpr>) {
                    return self(self, sn.operand.get());
                  } else if constexpr (std::is_same_v<ST, ir::CBinaryExpr>) {
                    return self(self, sn.lhs.get()) || self(self, sn.rhs.get());
                  } else if constexpr (std::is_same_v<ST, ir::CTernaryExpr>) {
                    return self(self, sn.cond.get()) || self(self, sn.then_expr.get()) ||
                           self(self, sn.else_expr.get());
                  } else if constexpr (std::is_same_v<ST, ir::CSliceExpr>) {
                    return self(self, sn.base.get());
                  } else if constexpr (std::is_same_v<ST, ir::CCastExpr>) {
                    return self(self, sn.operand.get());
                  } else if constexpr (std::is_same_v<ST, ir::CSysFuncExpr>) {
                    return self(self, sn.arg.get());
                  } else if constexpr (std::is_same_v<ST, ir::CInsideExpr>) {
                    if (self(self, sn.value.get())) {
                      return true;
                    }
                    for (const ir::CInsideRange& r : sn.ranges) {
                      if (self(self, r.low.get()) || self(self, r.high.get())) {
                        return true;
                      }
                    }
                    return false;
                  } else if constexpr (std::is_same_v<ST, ir::CLoopFoldExpr>) {
                    return self(self, sn.init_expr.get()) || self(self, sn.limit_expr.get()) ||
                           self(self, sn.step_expr.get()) || self(self, sn.init_acc.get()) ||
                           self(self, sn.body_expr.get());
                  } else {
                    return false;
                  }
                },
                e->node);
          };
          if (refs_dyn_size(refs_dyn_size, node.init_expr.get()) ||
              refs_dyn_size(refs_dyn_size, node.limit_expr.get()) ||
              refs_dyn_size(refs_dyn_size, node.step_expr.get())) {
            return true;
          }
          return (node.init_expr && ExprRefsDynArrayElem(*node.init_expr, dyn_arrays)) ||
                 (node.limit_expr && ExprRefsDynArrayElem(*node.limit_expr, dyn_arrays)) ||
                 (node.step_expr && ExprRefsDynArrayElem(*node.step_expr, dyn_arrays)) ||
                 (node.init_acc && ExprRefsDynArrayElem(*node.init_acc, dyn_arrays)) ||
                 (node.body_expr && ExprRefsDynArrayElem(*node.body_expr, dyn_arrays));
        } else {
          return false;
        }
      },
      expr.node);
}

}  // namespace

std::unordered_set<std::string> CollectSizeConstrainedDynArrays(
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks, const sim::SolveRequest& req) {
  std::unordered_set<std::string> size_refs;
  uint32_t unused_max = 0;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    for (const ir::ConstraintItem& item : blk->items) {
      CollectSizeRefsItem(item, size_refs, unused_max);
    }
  }
  std::unordered_set<std::string> result;
  for (const ir::RandFieldDecl& f : fields) {
    if (!f.is_array || !f.is_dynamic_array || !size_refs.contains(f.name)) {
      continue;
    }
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    if (effective_rand) {
      result.insert(f.name);
    }
  }
  return result;
}

uint32_t ComputeDynArraySizeCap(const std::vector<const ir::ConstraintBlockIR*>& blocks) {
  std::unordered_set<std::string> unused_refs;
  uint32_t max_const = kDefaultDynArraySizeCap;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    for (const ir::ConstraintItem& item : blk->items) {
      CollectSizeRefsItem(item, unused_refs, max_const);
    }
  }
  return std::min(std::max(max_const, kDefaultDynArraySizeCap), kHardDynArraySizeCap);
}

Status EmitPhase1ConstraintItem(LowerContext& lc, const std::string& bname,
                                const ir::ConstraintItem& item, const crave::NodePtr& guard,
                                bool block_soft,
                                const std::unordered_set<std::string>& dyn_arrays) {
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          if (node.is_disable_soft) {
            return EmitConstraintItem(lc, bname, item, guard, block_soft);
          }
          if (!node.expr || ExprRefsDynArrayElem(*node.expr, dyn_arrays)) {
            return OkStatus();
          }
          return EmitConstraintItem(lc, bname, item, guard, block_soft);
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          if (!node.target || ExprRefsDynArrayElem(*node.target, dyn_arrays)) {
            return OkStatus();
          }
          for (const ir::DistItemIR& di : node.items) {
            if ((di.low && ExprRefsDynArrayElem(*di.low, dyn_arrays)) ||
                (di.high && ExprRefsDynArrayElem(*di.high, dyn_arrays)) ||
                (di.weight && ExprRefsDynArrayElem(*di.weight, dyn_arrays))) {
              return OkStatus();
            }
          }
          return EmitConstraintItem(lc, bname, item, guard, block_soft);
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          for (const ir::ConstraintExprPtr& e : node.before_exprs) {
            if (e && ExprRefsDynArrayElem(*e, dyn_arrays)) {
              return OkStatus();
            }
          }
          for (const ir::ConstraintExprPtr& e : node.after_exprs) {
            if (e && ExprRefsDynArrayElem(*e, dyn_arrays)) {
              return OkStatus();
            }
          }
          return EmitConstraintItem(lc, bname, item, guard, block_soft);
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          if (!node.cond || ExprRefsDynArrayElem(*node.cond, dyn_arrays)) {
            return OkStatus();
          }
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr cond, LowerConstraintExpr(lc, *node.cond));
          crave::NodePtr combined =
              guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
          for (const ir::ConstraintItem& sub : node.body) {
            SVPP_RETURN_IF_ERROR(
                EmitPhase1ConstraintItem(lc, bname, sub, combined, block_soft, dyn_arrays));
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          if (!node.cond || ExprRefsDynArrayElem(*node.cond, dyn_arrays)) {
            return OkStatus();
          }
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr cond, LowerConstraintExpr(lc, *node.cond));
          crave::NodePtr then_g =
              guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
          for (const ir::ConstraintItem& sub : node.then_body) {
            SVPP_RETURN_IF_ERROR(
                EmitPhase1ConstraintItem(lc, bname, sub, then_g, block_soft, dyn_arrays));
          }
          if (!node.else_body.empty()) {
            crave::NodePtr not_c(new crave::NotOpr(cond));
            crave::NodePtr else_g =
                guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, not_c)) : not_c;
            for (const ir::ConstraintItem& sub : node.else_body) {
              SVPP_RETURN_IF_ERROR(
                  EmitPhase1ConstraintItem(lc, bname, sub, else_g, block_soft, dyn_arrays));
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (!t || ExprRefsDynArrayElem(*t, dyn_arrays)) {
              return OkStatus();
            }
            if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node);
                vr != nullptr && dyn_arrays.contains(vr->name)) {
              return OkStatus();
            }
          }
          return EmitConstraintItem(lc, bname, item, guard, block_soft);
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          if (dyn_arrays.contains(node.array_name)) {
            return OkStatus();
          }
          const ForeachIterRange rng = ResolveForeachRange(node.array_name, lc.array_sizes);
          const auto saved = lc.iter_env;
          for (size_t i = 0; i < rng.count; ++i) {
            lc.iter_env[node.iter_var] = rng.start + static_cast<int64_t>(i) * rng.step;
            for (const ir::ConstraintItem& sub : node.body) {
              SVPP_RETURN_IF_ERROR(
                  EmitPhase1ConstraintItem(lc, bname, sub, guard, block_soft, dyn_arrays));
            }
          }
          lc.iter_env = saved;
          return OkStatus();
        }
      },
      item.node);
}

}  // namespace svpp::crave_adapter::detail
