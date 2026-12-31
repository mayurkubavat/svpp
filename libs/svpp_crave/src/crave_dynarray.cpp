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

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Default upper bound on unconstrained dynamic-array lengths during Phase 1.
constexpr uint32_t kDefaultDynArraySizeCap = 256u;

/// @brief Absolute upper bound preventing pathological solver blow-up on huge size constants.
constexpr uint32_t kHardDynArraySizeCap = 4096u;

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
          if (!node.outer_hops.empty()) {
            for (const std::string& d : dyn_arrays) {
              if (MatchOuterHopsFieldName(d, node.outer_hops)) {
                return true;
              }
            }
            for (const ir::CIndexedPathHop& hop : node.outer_hops) {
              if (hop.index && ExprRefsDynArrayElem(*hop.index, dyn_arrays)) {
                return true;
              }
            }
          }
          return node.index && ExprRefsDynArrayElem(*node.index, dyn_arrays);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          for (const ir::CIndexedPathHop& hop : node.outer_hops) {
            if (hop.index && ExprRefsDynArrayElem(*hop.index, dyn_arrays)) {
              return true;
            }
          }
          return false;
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

/// @brief Atomic constraint summary used for per-array `.size()` cap scoping.
struct SizeScopeEntry {
  std::unordered_set<std::string> size_arrays;
  std::unordered_set<std::string> scalar_vars;
  uint32_t max_const = 0u;
};

/// @brief Walks `expr` collecting `.size()` refs, scalar variable refs, and bounded constants.
void CollectSizeScopeExpr(const ir::ConstraintExpr& expr, SizeScopeEntry& out,
                          const std::unordered_set<std::string>* candidate_dyn_arrays) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          if (const auto u = node.value.ToU64(); u.has_value() && *u <= kHardDynArraySizeCap) {
            out.max_const = std::max<uint32_t>(out.max_const, static_cast<uint32_t>(*u));
          }
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          out.scalar_vars.insert(node.name);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (node.outer_hops.empty()) {
            out.size_arrays.insert(node.array_name);
          } else {
            if (candidate_dyn_arrays != nullptr) {
              for (const std::string& cand : *candidate_dyn_arrays) {
                if (MatchOuterHopsFieldName(cand, node.outer_hops)) {
                  out.size_arrays.insert(cand);
                }
              }
            }
            for (const ir::CIndexedPathHop& hop : node.outer_hops) {
              if (hop.index) {
                CollectSizeScopeExpr(*hop.index, out, candidate_dyn_arrays);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          out.scalar_vars.insert(node.array_name);
          if (node.with_expr) {
            CollectSizeScopeExpr(*node.with_expr, out, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          out.scalar_vars.insert(node.array_name);
          if (node.index) {
            CollectSizeScopeExpr(*node.index, out, candidate_dyn_arrays);
          }
          for (const ir::CIndexedPathHop& hop : node.outer_hops) {
            if (hop.index) {
              CollectSizeScopeExpr(*hop.index, out, candidate_dyn_arrays);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          if (node.operand) {
            CollectSizeScopeExpr(*node.operand, out, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.lhs) {
            CollectSizeScopeExpr(*node.lhs, out, candidate_dyn_arrays);
          }
          if (node.rhs) {
            CollectSizeScopeExpr(*node.rhs, out, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          if (node.cond) {
            CollectSizeScopeExpr(*node.cond, out, candidate_dyn_arrays);
          }
          if (node.then_expr) {
            CollectSizeScopeExpr(*node.then_expr, out, candidate_dyn_arrays);
          }
          if (node.else_expr) {
            CollectSizeScopeExpr(*node.else_expr, out, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          if (node.base) {
            CollectSizeScopeExpr(*node.base, out, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          if (node.operand) {
            CollectSizeScopeExpr(*node.operand, out, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (node.arg) {
            CollectSizeScopeExpr(*node.arg, out, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          if (node.value) {
            CollectSizeScopeExpr(*node.value, out, candidate_dyn_arrays);
          }
          for (const ir::CInsideRange& r : node.ranges) {
            if (r.low) {
              CollectSizeScopeExpr(*r.low, out, candidate_dyn_arrays);
            }
            if (r.high) {
              CollectSizeScopeExpr(*r.high, out, candidate_dyn_arrays);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          if (node.init_expr) {
            CollectSizeScopeExpr(*node.init_expr, out, candidate_dyn_arrays);
          }
          if (node.limit_expr) {
            CollectSizeScopeExpr(*node.limit_expr, out, candidate_dyn_arrays);
          }
          if (node.step_expr) {
            CollectSizeScopeExpr(*node.step_expr, out, candidate_dyn_arrays);
          }
          if (node.init_acc) {
            CollectSizeScopeExpr(*node.init_acc, out, candidate_dyn_arrays);
          }
          if (node.body_expr) {
            CollectSizeScopeExpr(*node.body_expr, out, candidate_dyn_arrays);
          }
        }
      },
      expr.node);
}

/// @brief Flattens a constraint item into atomic `SizeScopeEntry` records (preserving guard deps).
void CollectSizeScopeItem(const ir::ConstraintItem& item, const SizeScopeEntry& guard_ctx,
                          std::vector<SizeScopeEntry>& out_entries,
                          const std::unordered_set<std::string>* candidate_dyn_arrays) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          SizeScopeEntry e = guard_ctx;
          if (node.expr) {
            CollectSizeScopeExpr(*node.expr, e, candidate_dyn_arrays);
          }
          out_entries.push_back(std::move(e));
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          SizeScopeEntry e = guard_ctx;
          if (node.target) {
            CollectSizeScopeExpr(*node.target, e, candidate_dyn_arrays);
          }
          for (const ir::DistItemIR& di : node.items) {
            if (di.low) {
              CollectSizeScopeExpr(*di.low, e, candidate_dyn_arrays);
            }
            if (di.high) {
              CollectSizeScopeExpr(*di.high, e, candidate_dyn_arrays);
            }
            if (di.weight) {
              CollectSizeScopeExpr(*di.weight, e, candidate_dyn_arrays);
            }
          }
          out_entries.push_back(std::move(e));
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          SizeScopeEntry next_g = guard_ctx;
          if (node.cond) {
            CollectSizeScopeExpr(*node.cond, next_g, candidate_dyn_arrays);
          }
          for (const ir::ConstraintItem& sub : node.body) {
            CollectSizeScopeItem(sub, next_g, out_entries, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          SizeScopeEntry next_g = guard_ctx;
          if (node.cond) {
            CollectSizeScopeExpr(*node.cond, next_g, candidate_dyn_arrays);
          }
          for (const ir::ConstraintItem& sub : node.then_body) {
            CollectSizeScopeItem(sub, next_g, out_entries, candidate_dyn_arrays);
          }
          for (const ir::ConstraintItem& sub : node.else_body) {
            CollectSizeScopeItem(sub, next_g, out_entries, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          for (const ir::ConstraintItem& sub : node.body) {
            CollectSizeScopeItem(sub, guard_ctx, out_entries, candidate_dyn_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          SizeScopeEntry e = guard_ctx;
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (t) {
              CollectSizeScopeExpr(*t, e, candidate_dyn_arrays);
            }
          }
          out_entries.push_back(std::move(e));
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          SizeScopeEntry e = guard_ctx;
          for (const ir::ConstraintExprPtr& ex : node.before_exprs) {
            if (ex) {
              CollectSizeScopeExpr(*ex, e, candidate_dyn_arrays);
            }
          }
          for (const ir::ConstraintExprPtr& ex : node.after_exprs) {
            if (ex) {
              CollectSizeScopeExpr(*ex, e, candidate_dyn_arrays);
            }
          }
          out_entries.push_back(std::move(e));
        }
      },
      item.node);
}

}  // namespace

std::unordered_set<std::string> CollectSizeConstrainedDynArrays(
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks, const sim::SolveRequest& req) {
  std::unordered_set<std::string> candidate_dyn;
  for (const ir::RandFieldDecl& f : fields) {
    if (!f.is_array || !f.is_dynamic_array) {
      continue;
    }
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    if (effective_rand) {
      candidate_dyn.insert(f.name);
    }
  }
  if (candidate_dyn.empty()) {
    return {};
  }
  std::vector<SizeScopeEntry> entries;
  const SizeScopeEntry empty_guard;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr) {
      continue;
    }
    for (const ir::ConstraintItem& item : blk->items) {
      CollectSizeScopeItem(item, empty_guard, entries, &candidate_dyn);
    }
  }
  std::unordered_set<std::string> result;
  for (const SizeScopeEntry& e : entries) {
    for (const std::string& s : e.size_arrays) {
      if (candidate_dyn.contains(s)) {
        result.insert(s);
      }
    }
  }
  return result;
}

std::unordered_map<std::string, uint32_t> ComputeDynArraySizeCaps(
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::unordered_set<std::string>& dyn_arrays,
    const std::unordered_map<std::string, Logic4>& state_values) {
  std::vector<SizeScopeEntry> entries;
  const SizeScopeEntry empty_guard;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr) {
      continue;
    }
    for (const ir::ConstraintItem& item : blk->items) {
      CollectSizeScopeItem(item, empty_guard, entries, &dyn_arrays);
    }
  }

  std::unordered_map<std::string, uint32_t> caps;
  caps.reserve(dyn_arrays.size());
  for (const std::string& arr_name : dyn_arrays) {
    uint32_t max_const = 0u;
    std::unordered_set<std::string> coupled_vars;
    std::unordered_set<std::string> coupled_arrays{arr_name};
    std::vector<bool> used(entries.size(), false);

    // Seed with entries directly referencing `arr_name.size()`.
    for (size_t i = 0u; i < entries.size(); ++i) {
      if (entries[i].size_arrays.contains(arr_name)) {
        used[i] = true;
        max_const = std::max(max_const, entries[i].max_const);
        coupled_vars.insert(entries[i].scalar_vars.begin(), entries[i].scalar_vars.end());
        coupled_arrays.insert(entries[i].size_arrays.begin(), entries[i].size_arrays.end());
      }
    }

    // Follow variables and `.size()` arrays transitively coupled to `arr_name.size()`
    // (e.g. `a.size() == b.size(); b.size() == 512` or `d.size() == len; len < 512`),
    // while ignoring completely unrelated constraints (e.g. `addr < 32'h1000_0000`).
    bool changed = !coupled_vars.empty() || coupled_arrays.size() > 1u;
    while (changed) {
      changed = false;
      for (size_t i = 0u; i < entries.size(); ++i) {
        if (used[i]) {
          continue;
        }
        bool overlaps = false;
        for (const std::string& v : entries[i].scalar_vars) {
          if (coupled_vars.contains(v)) {
            overlaps = true;
            break;
          }
        }
        if (!overlaps) {
          for (const std::string& a : entries[i].size_arrays) {
            if (coupled_arrays.contains(a)) {
              overlaps = true;
              break;
            }
          }
        }
        if (overlaps) {
          used[i] = true;
          max_const = std::max(max_const, entries[i].max_const);
          for (const std::string& v : entries[i].scalar_vars) {
            if (coupled_vars.insert(v).second) {
              changed = true;
            }
          }
          for (const std::string& a : entries[i].size_arrays) {
            if (coupled_arrays.insert(a).second) {
              changed = true;
            }
          }
        }
      }
    }

    for (const std::string& v : coupled_vars) {
      if (const auto sit = state_values.find(v); sit != state_values.end()) {
        if (const auto u = sit->second.ToU64(); u.has_value() && *u <= kHardDynArraySizeCap) {
          max_const = std::max<uint32_t>(max_const, static_cast<uint32_t>(*u));
        }
      }
    }

    caps.emplace(arr_name,
                 std::min(std::max(max_const, kDefaultDynArraySizeCap), kHardDynArraySizeCap));
  }
  return caps;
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
          bool touches_dyn = false;
          std::vector<std::string> dyn_targets;
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (!t) {
              continue;
            }
            if (ExprRefsDynArrayElem(*t, dyn_arrays)) {
              touches_dyn = true;
              continue;
            }
            if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node);
                vr != nullptr && dyn_arrays.contains(vr->name)) {
              touches_dyn = true;
              dyn_targets.push_back(vr->name);
            }
          }
          if (!touches_dyn) {
            return EmitConstraintItem(lc, bname, item, guard, block_soft);
          }
          // Phase-1 cardinality bound: for any dynamic array `d` with element width `w <= 16`,
          // `unique { d }` requires `d.size() <= 2^w` so Phase 1 never picks an impossible size.
          if (lc.array_size_vars != nullptr && lc.dyn_array_elem_widths != nullptr) {
            for (const std::string& dname : dyn_targets) {
              const auto svit = lc.array_size_vars->find(dname);
              const auto wit = lc.dyn_array_elem_widths->find(dname);
              if (svit == lc.array_size_vars->end() || wit == lc.dyn_array_elem_widths->end()) {
                continue;
              }
              const uint32_t ew = wit->second;
              if (ew >= 1u && ew <= 16u) {
                const uint64_t dom_card = uint64_t{1} << ew;
                crave::NodePtr body(new crave::LessEqualOpr(
                    svit->second.node, new crave::Constant(dom_card, 32u, true)));
                crave::NodePtr full =
                    guard ? crave::NodePtr(new crave::LogicalOrOpr(new crave::NotOpr(guard), body))
                          : body;
                crave::FixWidthVisitor fwv;
                crave::NodePtr fixed(fwv.fixWidth(*full));
                const int cid = lc.AllocLocalConstraintId();
                const std::string raw_name =
                    (lc.item_seq == 0u) ? bname : fmt::format("{}#{}", bname, lc.item_seq);
                ++lc.item_seq;
                const std::string cname = lc.AllocUniqueConstraintName(raw_name);
                lc.cm.makeConstraint(cname, cid, fixed, &lc.ctx, block_soft, false);
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          if (!node.outer_hops.empty()) {
            const auto p = ResolveConcreteIndexedPath(node.outer_hops, lc.req.state_values,
                                                      lc.iter_env, lc.array_sizes, &lc.vars,
                                                      &lc.req.array_values);
            if (!p.has_value() || p->empty() || dyn_arrays.contains(*p)) {
              return OkStatus();
            }
          } else if (dyn_arrays.contains(node.array_name)) {
            return OkStatus();
          }
          const ForeachIterRange rng = ResolveForeachItemRange(lc, node);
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

namespace {

[[nodiscard]] const crave::Constant* AsIntConst64Local(const crave::NodePtr& n) noexcept {
  if (!n) {
    return nullptr;
  }
  const auto* c = dynamic_cast<const crave::Constant*>(n.get());
  return (c != nullptr && !c->isBool() && c->bitsize() >= 1u && c->bitsize() <= 64u) ? c : nullptr;
}

[[nodiscard]] std::optional<bool> AsConstBoolTruthLocal(const crave::NodePtr& n) noexcept {
  if (!n) {
    return std::nullopt;
  }
  const auto* c = dynamic_cast<const crave::Constant*>(n.get());
  if (c == nullptr || c->bitsize() > 64u) {
    return std::nullopt;
  }
  return c->isBool() ? (c->value() != 0u) : ((c->value() & MaskForWidth(c->bitsize())) != 0u);
}

[[nodiscard]] WideInt128 ConstSignedVal128Local(const crave::Constant& c) {
  const uint32_t w = c.bitsize();
  const uint64_t m = MaskForWidth(w);
  const uint64_t bits = c.value() & m;
  if (c.sign() && (bits & (uint64_t{1} << (w - 1u))) != 0u) {
    return static_cast<WideInt128>(static_cast<int64_t>(w >= 64u ? bits : (bits | ~m)));
  }
  return static_cast<WideInt128>(bits);
}

}  // namespace

crave::NodePtr TryFoldUnaryConst(ir::CUnaryOp op, const crave::NodePtr& operand) {
  if (op == ir::CUnaryOp::kLogNot) {
    const auto b = AsConstBoolTruthLocal(operand);
    return b.has_value() ? crave::NodePtr(new crave::Constant(!*b)) : crave::NodePtr();
  }
  const crave::Constant* c = AsIntConst64Local(operand);
  if (c == nullptr) {
    return {};
  }
  const uint32_t w = c->bitsize();
  const uint64_t m = MaskForWidth(w);
  const uint64_t raw = c->value() & m;
  switch (op) {
    case ir::CUnaryOp::kPlus:
      return operand;
    case ir::CUnaryOp::kMinus:
      // IEEE 1800-2023 §11.8.2: only `-0` is invariant across wider unsigned/signed contexts.
      return (raw == 0u) ? crave::NodePtr(new crave::Constant(0u, w, c->sign())) : crave::NodePtr();
    case ir::CUnaryOp::kBitNot:
      // Context-width-sensitive (`~0` fills extended bits with 1s); always keep unfolded for Z3.
      return {};
    case ir::CUnaryOp::kRedOr:
      return {new crave::Constant(raw != 0u)};
    case ir::CUnaryOp::kRedNor:
      return {new crave::Constant(raw == 0u)};
    case ir::CUnaryOp::kRedAnd:
      return {new crave::Constant(raw == m)};
    case ir::CUnaryOp::kRedNand:
      return {new crave::Constant(raw != m)};
    case ir::CUnaryOp::kRedXor:
      return {new crave::Constant((std::popcount(raw) & 1) != 0)};
    case ir::CUnaryOp::kRedXnor:
      return {new crave::Constant((std::popcount(raw) & 1) == 0)};
    case ir::CUnaryOp::kLogNot:
      return {};
  }
  return {};
}

crave::NodePtr TryFoldTernaryConst(const crave::NodePtr& cond, const crave::NodePtr& then_n,
                                   const crave::NodePtr& else_n) {
  const auto cb = AsConstBoolTruthLocal(cond);
  if (!cb.has_value()) {
    return {};
  }
  const crave::Constant* tc = AsIntConst64Local(then_n);
  const crave::Constant* ec = AsIntConst64Local(else_n);
  if (tc != nullptr && ec != nullptr) {
    const uint32_t rw = std::max(tc->bitsize(), ec->bitsize());
    const bool rs = tc->sign() && ec->sign();
    if (!(rw == 1u && rs)) {
      const crave::Constant* pick = *cb ? tc : ec;
      if (rs && pick->bitsize() != rw && ConstSignedVal128Local(*pick) < WideInt128{0}) {
        return {};
      }
      const uint64_t val = rs ? (WideSignedToU64(ConstSignedVal128Local(*pick)) & MaskForWidth(rw))
                              : (pick->value() & MaskForWidth(pick->bitsize()));
      return {new crave::Constant(val, rw, rs)};
    }
  } else if ((crave::is_boolean_ir_node(*then_n) && crave::is_boolean_ir_node(*else_n)) ||
             (crave::expr_width_ir_node(*then_n, true) ==
                  crave::expr_width_ir_node(*else_n, true) &&
              crave::expr_signed_ir_node(*then_n, true) ==
                  crave::expr_signed_ir_node(*else_n, true))) {
    return *cb ? then_n : else_n;
  }
  return {};
}

crave::NodePtr TryFoldSliceConst(const crave::NodePtr& base, uint32_t msb, uint32_t lsb) {
  const crave::Constant* bc = AsIntConst64Local(base);
  const uint32_t slice_w = msb - lsb + 1u;
  if (bc == nullptr || slice_w > 64u) {
    return {};
  }
  const uint64_t raw = bc->value() & MaskForWidth(bc->bitsize());
  const uint64_t sv = (lsb >= 64u) ? 0u : ((raw >> lsb) & MaskForWidth(slice_w));
  return {new crave::Constant(sv, slice_w, false)};
}

crave::NodePtr TryFoldCastConst(const crave::NodePtr& op, uint32_t target_width, bool want_signed,
                                bool orig_1bit_signed) {
  const crave::Constant* oc = AsIntConst64Local(op);
  if (oc == nullptr || orig_1bit_signed) {
    return {};
  }
  const uint32_t out_w = (target_width > 0u) ? target_width : oc->bitsize();
  if (out_w > 64u || (out_w == 1u && want_signed)) {
    return {};
  }
  const uint64_t raw = oc->sign()
                           ? (WideSignedToU64(ConstSignedVal128Local(*oc)) & MaskForWidth(out_w))
                           : ((oc->value() & MaskForWidth(oc->bitsize())) & MaskForWidth(out_w));
  return {new crave::Constant(raw, out_w, want_signed)};
}

}  // namespace svpp::crave_adapter::detail
