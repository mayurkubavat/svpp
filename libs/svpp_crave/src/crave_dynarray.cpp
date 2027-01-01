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

[[nodiscard]] bool ExprRefsDynArraySize(const ir::ConstraintExpr* e,
                                        const std::unordered_set<std::string>& dyn_arrays) {
  if (e == nullptr) {
    return false;
  }
  auto rec = [&](const ir::ConstraintExprPtr& p) { return ExprRefsDynArraySize(p.get(), dyn_arrays); };
  return std::visit(
      [&](const auto& sn) -> bool {
        using ST = std::decay_t<decltype(sn)>;
        if constexpr (std::is_same_v<ST, ir::CArraySizeExpr>) {
          if (dyn_arrays.contains(sn.array_name)) {
            return true;
          }
          for (const std::string& d : dyn_arrays) {
            if (!sn.outer_hops.empty() && MatchOuterHopsFieldName(d, sn.outer_hops)) {
              return true;
            }
          }
          return false;
        } else if constexpr (std::is_same_v<ST, ir::CUnaryExpr> ||
                             std::is_same_v<ST, ir::CCastExpr>) {
          return rec(sn.operand);
        } else if constexpr (std::is_same_v<ST, ir::CBinaryExpr>) {
          return rec(sn.lhs) || rec(sn.rhs);
        } else if constexpr (std::is_same_v<ST, ir::CTernaryExpr>) {
          return rec(sn.cond) || rec(sn.then_expr) || rec(sn.else_expr);
        } else if constexpr (std::is_same_v<ST, ir::CSliceExpr>) {
          return rec(sn.base);
        } else if constexpr (std::is_same_v<ST, ir::CSysFuncExpr>) {
          return rec(sn.arg);
        } else if constexpr (std::is_same_v<ST, ir::CInsideExpr>) {
          return rec(sn.value) || std::ranges::any_of(sn.ranges, [&](const ir::CInsideRange& r) {
                   return rec(r.low) || rec(r.high);
                 });
        } else if constexpr (std::is_same_v<ST, ir::CLoopFoldExpr>) {
          return rec(sn.init_expr) || rec(sn.limit_expr) || rec(sn.step_expr) || rec(sn.init_acc) ||
                 rec(sn.body_expr);
        } else {
          return false;
        }
      },
      e->node);
}

/// @brief Returns `true` if `expr` indexes or reduces elements of any dynamic array in
/// `dyn_arrays`.
[[nodiscard]] bool ExprRefsDynArrayElem(const ir::ConstraintExpr& expr,
                                        const std::unordered_set<std::string>& dyn_arrays) {
  auto rec = [&](const ir::ConstraintExprPtr& p) {
    return p && ExprRefsDynArrayElem(*p, dyn_arrays);
  };
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          if (dyn_arrays.contains(node.array_name)) {
            return true;
          }
          if (!node.outer_hops.empty()) {
            for (const std::string& d : dyn_arrays) {
              if (MatchOuterHopsFieldName(d, node.outer_hops, node.field_suffix)) {
                return true;
              }
            }
            for (const ir::CIndexedPathHop& hop : node.outer_hops) {
              if (rec(hop.index)) {
                return true;
              }
            }
          } else if (!node.field_suffix.empty()) {
            for (const std::string& d : dyn_arrays) {
              if (MatchSingleHopFieldName(d, node.array_name, node.field_suffix)) {
                return true;
              }
            }
          }
          return rec(node.index);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          return std::ranges::any_of(node.outer_hops,
                                     [&](const ir::CIndexedPathHop& hop) { return rec(hop.index); });
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          return dyn_arrays.contains(node.array_name) || rec(node.with_expr);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr> ||
                             std::is_same_v<T, ir::CCastExpr>) {
          return rec(node.operand);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          return rec(node.lhs) || rec(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return rec(node.cond) || rec(node.then_expr) || rec(node.else_expr);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return rec(node.base);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          return rec(node.arg);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          return rec(node.value) || std::ranges::any_of(node.ranges, [&](const ir::CInsideRange& r) {
                   return rec(r.low) || rec(r.high);
                 });
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          if (ExprRefsDynArraySize(node.init_expr.get(), dyn_arrays) ||
              ExprRefsDynArraySize(node.limit_expr.get(), dyn_arrays) ||
              ExprRefsDynArraySize(node.step_expr.get(), dyn_arrays)) {
            return true;
          }
          return rec(node.init_expr) || rec(node.limit_expr) || rec(node.step_expr) ||
                 rec(node.init_acc) || rec(node.body_expr);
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

/// @brief Context for concrete outer-loop and `outer_hops` resolution during Phase-1 size discovery.
struct SizeScopeContext {
  const std::unordered_set<std::string>* candidate_dyn_arrays = nullptr;
  std::unordered_map<std::string, Logic4> non_rand_state;
  std::unordered_map<std::string, size_t> array_sizes;
  const std::unordered_map<std::string, std::vector<Logic4>>* array_values = nullptr;
  std::unordered_map<std::string, int64_t> iter_env;
};

/// @brief Builds `SizeScopeContext` excluding active `rand`/`randc` scalars from `non_rand_state`
/// so constant folding never freezes active random variables.
[[nodiscard]] SizeScopeContext BuildSizeScopeContext(
    const std::vector<ir::RandFieldDecl>& fields, const sim::SolveRequest& req,
    const std::unordered_set<std::string>& candidate_dyn_arrays) {
  SizeScopeContext sctx;
  sctx.candidate_dyn_arrays = &candidate_dyn_arrays;
  sctx.array_values = &req.array_values;

  std::unordered_set<std::string> active_rand_scalars;
  std::unordered_map<std::string_view, size_t> last_idx;
  last_idx.reserve(fields.size());
  for (size_t i = 0u; i < fields.size(); ++i) {
    last_idx[fields[i].name] = i;
  }
  for (size_t i = 0u; i < fields.size(); ++i) {
    if (last_idx[fields[i].name] != i) {
      continue;
    }
    const ir::RandFieldDecl& f = fields[i];
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    if (f.is_array) {
      if (!candidate_dyn_arrays.contains(f.name)) {
        size_t len = f.fixed_array_size;
        if (const auto ait = req.array_values.find(f.name);
            ait != req.array_values.end() && !ait->second.empty()) {
          len = ait->second.size();
        }
        sctx.array_sizes.emplace(f.name, len);
      }
    } else if (effective_rand) {
      active_rand_scalars.insert(f.name);
    }
  }
  for (const auto& [k, v] : req.array_values) {
    if (!candidate_dyn_arrays.contains(k) && !sctx.array_sizes.contains(k)) {
      sctx.array_sizes.emplace(k, v.size());
    }
  }
  for (const auto& [k, v] : req.state_values) {
    if (!active_rand_scalars.contains(k)) {
      sctx.non_rand_state.emplace(k, v);
    }
  }
  return sctx;
}

/// @brief Walks `expr` collecting `.size()` refs, scalar variable refs, and bounded constants.
void CollectSizeScopeExpr(const ir::ConstraintExpr& expr, SizeScopeEntry& out,
                          const SizeScopeContext& sctx) {
  auto sub = [&](const ir::ConstraintExprPtr& p) {
    if (p) {
      CollectSizeScopeExpr(*p, out, sctx);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          if (const auto u = node.value.ToU64(); u.has_value() && *u <= kHardDynArraySizeCap) {
            out.max_const = std::max<uint32_t>(out.max_const, static_cast<uint32_t>(*u));
          }
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = sctx.iter_env.find(node.name); iit != sctx.iter_env.end()) {
            if (iit->second >= 0 && static_cast<uint64_t>(iit->second) <= kHardDynArraySizeCap) {
              out.max_const = std::max<uint32_t>(out.max_const, static_cast<uint32_t>(iit->second));
            }
          } else {
            out.scalar_vars.insert(node.name);
          }
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (node.outer_hops.empty()) {
            out.size_arrays.insert(node.array_name);
          } else {
            const auto concrete = ResolveConcreteIndexedPath(node.outer_hops, sctx.non_rand_state,
                                                             sctx.iter_env, sctx.array_sizes,
                                                             nullptr, sctx.array_values);
            if (concrete.has_value()) {
              if (!concrete->empty()) {
                out.size_arrays.insert(*concrete);
              }
            } else if (sctx.candidate_dyn_arrays != nullptr) {
              for (const std::string& cand : *sctx.candidate_dyn_arrays) {
                if (MatchOuterHopsFieldName(cand, node.outer_hops)) {
                  out.size_arrays.insert(cand);
                }
              }
            }
            for (const ir::CIndexedPathHop& hop : node.outer_hops) {
              sub(hop.index);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          out.scalar_vars.insert(node.array_name);
          sub(node.with_expr);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          out.scalar_vars.insert(node.array_name);
          if (!node.field_suffix.empty()) {
            if (const auto ck = ResolveConcreteArrayKeyFromIndexExpr(
                    node, sctx.non_rand_state, sctx.iter_env, sctx.array_sizes, nullptr,
                    sctx.array_values);
                ck.has_value() && !ck->empty()) {
              out.scalar_vars.insert(*ck);
            }
          }
          sub(node.index);
          for (const ir::CIndexedPathHop& hop : node.outer_hops) {
            sub(hop.index);
          }
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr> ||
                             std::is_same_v<T, ir::CCastExpr>) {
          sub(node.operand);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          sub(node.lhs);
          sub(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          sub(node.cond);
          sub(node.then_expr);
          sub(node.else_expr);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          sub(node.base);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          sub(node.arg);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          sub(node.value);
          for (const ir::CInsideRange& r : node.ranges) {
            sub(r.low);
            sub(r.high);
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          sub(node.init_expr);
          sub(node.limit_expr);
          sub(node.step_expr);
          sub(node.init_acc);
          sub(node.body_expr);
        }
      },
      expr.node);
}

/// @brief Flattens a constraint item into atomic `SizeScopeEntry` records (preserving guard deps
/// and unrolling concrete outer `foreach` loops so `outer_hops` `.size()` targets resolve
/// precisely).
void CollectSizeScopeItem(const ir::ConstraintItem& item, const SizeScopeEntry& guard_ctx,
                          std::vector<SizeScopeEntry>& out_entries, SizeScopeContext& sctx) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          SizeScopeEntry e = guard_ctx;
          if (node.expr) {
            CollectSizeScopeExpr(*node.expr, e, sctx);
          }
          out_entries.push_back(std::move(e));
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          SizeScopeEntry e = guard_ctx;
          if (node.target) {
            CollectSizeScopeExpr(*node.target, e, sctx);
          }
          for (const ir::DistItemIR& di : node.items) {
            if (di.low) {
              CollectSizeScopeExpr(*di.low, e, sctx);
            }
            if (di.high) {
              CollectSizeScopeExpr(*di.high, e, sctx);
            }
            if (di.weight) {
              CollectSizeScopeExpr(*di.weight, e, sctx);
            }
          }
          out_entries.push_back(std::move(e));
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          if (node.cond) {
            if (const auto cv = TryEvalConstI64(*node.cond, sctx.non_rand_state, sctx.iter_env,
                                                sctx.array_sizes);
                cv.has_value()) {
              if (*cv != 0) {
                for (const ir::ConstraintItem& sub : node.body) {
                  CollectSizeScopeItem(sub, guard_ctx, out_entries, sctx);
                }
              }
              return;
            }
          }
          SizeScopeEntry next_g = guard_ctx;
          if (node.cond) {
            CollectSizeScopeExpr(*node.cond, next_g, sctx);
          }
          for (const ir::ConstraintItem& sub : node.body) {
            CollectSizeScopeItem(sub, next_g, out_entries, sctx);
          }
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          if (node.cond) {
            if (const auto cv = TryEvalConstI64(*node.cond, sctx.non_rand_state, sctx.iter_env,
                                                sctx.array_sizes);
                cv.has_value()) {
              const auto& taken = (*cv != 0) ? node.then_body : node.else_body;
              for (const ir::ConstraintItem& sub : taken) {
                CollectSizeScopeItem(sub, guard_ctx, out_entries, sctx);
              }
              return;
            }
          }
          SizeScopeEntry next_g = guard_ctx;
          if (node.cond) {
            CollectSizeScopeExpr(*node.cond, next_g, sctx);
          }
          for (const ir::ConstraintItem& sub : node.then_body) {
            CollectSizeScopeItem(sub, next_g, out_entries, sctx);
          }
          for (const ir::ConstraintItem& sub : node.else_body) {
            CollectSizeScopeItem(sub, next_g, out_entries, sctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          SizeScopeEntry loop_guard = guard_ctx;
          for (const ir::CIndexedPathHop& hop : node.outer_hops) {
            if (hop.index) {
              CollectSizeScopeExpr(*hop.index, loop_guard, sctx);
            }
          }
          std::optional<ForeachIterRange> concrete_rng;
          if (node.outer_hops.empty()) {
            if (node.array_name.starts_with("__fixed:")) {
              concrete_rng = ResolveForeachRange(node.array_name, sctx.array_sizes);
            } else if (sctx.candidate_dyn_arrays == nullptr ||
                       !sctx.candidate_dyn_arrays->contains(node.array_name)) {
              if (const auto it = sctx.array_sizes.find(node.array_name);
                  it != sctx.array_sizes.end()) {
                concrete_rng = ForeachIterRange{.start = 0, .step = 1, .count = it->second};
              }
            }
          } else {
            const auto p = ResolveConcreteIndexedPath(node.outer_hops, sctx.non_rand_state,
                                                      sctx.iter_env, sctx.array_sizes, nullptr,
                                                      sctx.array_values);
            if (p.has_value()) {
              if (p->empty()) {
                return;
              }
              if (sctx.candidate_dyn_arrays == nullptr || !sctx.candidate_dyn_arrays->contains(*p)) {
                const size_t sz = sctx.array_sizes.contains(*p) ? sctx.array_sizes.at(*p) : 0u;
                concrete_rng = ForeachIterRange{.start = 0, .step = 1, .count = sz};
              }
            }
          }
          const auto saved_iter = sctx.iter_env;
          if (concrete_rng.has_value() && concrete_rng->count <= kHardDynArraySizeCap) {
            for (size_t i = 0u; i < concrete_rng->count; ++i) {
              if (!node.iter_var.empty()) {
                sctx.iter_env[node.iter_var] =
                    concrete_rng->start + static_cast<int64_t>(i) * concrete_rng->step;
              }
              for (const ir::ConstraintItem& sub : node.body) {
                CollectSizeScopeItem(sub, loop_guard, out_entries, sctx);
              }
            }
          } else {
            std::optional<Logic4> shadowed_state;
            if (!node.iter_var.empty()) {
              sctx.iter_env.erase(node.iter_var);
              if (const auto sit = sctx.non_rand_state.find(node.iter_var);
                  sit != sctx.non_rand_state.end()) {
                shadowed_state = sit->second;
                sctx.non_rand_state.erase(sit);
              }
            }
            for (const ir::ConstraintItem& sub : node.body) {
              CollectSizeScopeItem(sub, loop_guard, out_entries, sctx);
            }
            if (shadowed_state.has_value()) {
              sctx.non_rand_state.insert_or_assign(node.iter_var, std::move(*shadowed_state));
            }
          }
          sctx.iter_env = saved_iter;
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          SizeScopeEntry e = guard_ctx;
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (t) {
              CollectSizeScopeExpr(*t, e, sctx);
            }
          }
          out_entries.push_back(std::move(e));
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          SizeScopeEntry e = guard_ctx;
          for (const ir::ConstraintExprPtr& ex : node.before_exprs) {
            if (ex) {
              CollectSizeScopeExpr(*ex, e, sctx);
            }
          }
          for (const ir::ConstraintExprPtr& ex : node.after_exprs) {
            if (ex) {
              CollectSizeScopeExpr(*ex, e, sctx);
            }
          }
          out_entries.push_back(std::move(e));
        }
      },
      item.node);
}

[[nodiscard]] std::optional<bool> ConstCondTruthLocal(const crave::NodePtr& n) noexcept {
  if (!n) {
    return std::nullopt;
  }
  const auto* c = dynamic_cast<const crave::Constant*>(n.get());
  if (c == nullptr || c->bitsize() > 64u) {
    return std::nullopt;
  }
  return c->isBool() ? (c->value() != 0u) : ((c->value() & MaskForWidth(c->bitsize())) != 0u);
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
  SizeScopeContext sctx = BuildSizeScopeContext(fields, req, candidate_dyn);
  std::vector<SizeScopeEntry> entries;
  const SizeScopeEntry empty_guard;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr) {
      continue;
    }
    for (const ir::ConstraintItem& item : blk->items) {
      CollectSizeScopeItem(item, empty_guard, entries, sctx);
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
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::unordered_set<std::string>& dyn_arrays, const sim::SolveRequest& req) {
  SizeScopeContext sctx = BuildSizeScopeContext(fields, req, dyn_arrays);
  std::vector<SizeScopeEntry> entries;
  const SizeScopeEntry empty_guard;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr) {
      continue;
    }
    for (const ir::ConstraintItem& item : blk->items) {
      CollectSizeScopeItem(item, empty_guard, entries, sctx);
    }
  }

  const auto& state_values = req.state_values;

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
          if (const auto ct = ConstCondTruthLocal(cond); ct.has_value()) {
            if (!*ct) {
              return OkStatus();
            }
            for (const ir::ConstraintItem& sub : node.body) {
              SVPP_RETURN_IF_ERROR(
                  EmitPhase1ConstraintItem(lc, bname, sub, guard, block_soft, dyn_arrays));
            }
            return OkStatus();
          }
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
          if (const auto ct = ConstCondTruthLocal(cond); ct.has_value()) {
            const auto& taken = *ct ? node.then_body : node.else_body;
            for (const ir::ConstraintItem& sub : taken) {
              SVPP_RETURN_IF_ERROR(
                  EmitPhase1ConstraintItem(lc, bname, sub, guard, block_soft, dyn_arrays));
            }
            return OkStatus();
          }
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
            if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node);
                vr != nullptr && dyn_arrays.contains(vr->name)) {
              touches_dyn = true;
              dyn_targets.push_back(vr->name);
              continue;
            }
            if (const auto* idx = std::get_if<ir::CArrayIndexExpr>(&t->node);
                idx != nullptr && !idx->field_suffix.empty()) {
              const auto ck = ResolveConcreteArrayKeyFromIndexExpr(
                  *idx, lc.req.state_values, lc.iter_env, lc.array_sizes, &lc.vars,
                  &lc.req.array_values);
              if (ck.has_value() && !ck->empty() && dyn_arrays.contains(*ck)) {
                touches_dyn = true;
                dyn_targets.push_back(*ck);
                continue;
              }
            }
            if (ExprRefsDynArrayElem(*t, dyn_arrays)) {
              touches_dyn = true;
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

}  // namespace svpp::crave_adapter::detail
