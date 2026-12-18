#include <fmt/format.h>

#include <algorithm>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

bool IsInternalConstraintName(std::string_view name) noexcept {
  return name.starts_with("__var_") || name.starts_with("__pin_") ||
         name.starts_with("__p1_var_") || name.starts_with("__p1_pin_") ||
         name.starts_with("__p1_block_") || name.starts_with("__size_cap_");
}

std::string NormalizeConstraintBlockName(std::string_view raw) {
  if (const size_t hash = raw.find('#'); hash != std::string_view::npos) {
    return std::string(raw.substr(0u, hash));
  }
  return std::string(raw);
}

void CollectExprVarNames(const ir::ConstraintExpr& expr,
                         const std::unordered_set<std::string>& rand_names,
                         const std::unordered_set<std::string>& bound_iters,
                         std::set<std::string>& out_vars) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (!bound_iters.contains(node.name) && rand_names.contains(node.name)) {
            out_vars.insert(node.name);
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          if (rand_names.contains(node.array_name)) {
            out_vars.insert(node.array_name);
          }
          if (!node.field_suffix.empty()) {
            // Also record object-array field reference `arr.<field>` or matching prefixed rand var.
            const std::string pfx_prefix = fmt::format("{}__elem_", node.array_name);
            const std::string sfx_dot = fmt::format(".{}", node.field_suffix);
            for (const std::string& rn : rand_names) {
              if (rn.starts_with(pfx_prefix) && rn.ends_with(sfx_dot)) {
                out_vars.insert(rn);
              }
            }
          }
          if (node.index) {
            CollectExprVarNames(*node.index, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (rand_names.contains(node.array_name)) {
            out_vars.insert(node.array_name);
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          if (rand_names.contains(node.array_name)) {
            out_vars.insert(node.array_name);
          }
          if (node.with_expr) {
            auto next_iters = bound_iters;
            if (!node.item_var.empty()) {
              next_iters.insert(node.item_var);
            }
            if (!node.index_var.empty()) {
              next_iters.insert(node.index_var);
            }
            CollectExprVarNames(*node.with_expr, rand_names, next_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          if (node.operand) {
            CollectExprVarNames(*node.operand, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.lhs) {
            CollectExprVarNames(*node.lhs, rand_names, bound_iters, out_vars);
          }
          if (node.rhs) {
            CollectExprVarNames(*node.rhs, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          if (node.cond) {
            CollectExprVarNames(*node.cond, rand_names, bound_iters, out_vars);
          }
          if (node.then_expr) {
            CollectExprVarNames(*node.then_expr, rand_names, bound_iters, out_vars);
          }
          if (node.else_expr) {
            CollectExprVarNames(*node.else_expr, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          if (node.base) {
            CollectExprVarNames(*node.base, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          if (node.operand) {
            CollectExprVarNames(*node.operand, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (node.arg) {
            CollectExprVarNames(*node.arg, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          if (node.value) {
            CollectExprVarNames(*node.value, rand_names, bound_iters, out_vars);
          }
          for (const ir::CInsideRange& r : node.ranges) {
            if (r.low) {
              CollectExprVarNames(*r.low, rand_names, bound_iters, out_vars);
            }
            if (r.high) {
              CollectExprVarNames(*r.high, rand_names, bound_iters, out_vars);
            }
          }
        }
      },
      expr.node);
}

void CollectItemVarNames(const ir::ConstraintItem& item,
                         const std::unordered_set<std::string>& rand_names,
                         const std::unordered_set<std::string>& bound_iters,
                         std::set<std::string>& out_vars) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          if (node.expr) {
            CollectExprVarNames(*node.expr, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          if (node.target) {
            CollectExprVarNames(*node.target, rand_names, bound_iters, out_vars);
          }
          for (const ir::DistItemIR& di : node.items) {
            if (di.low) {
              CollectExprVarNames(*di.low, rand_names, bound_iters, out_vars);
            }
            if (di.high) {
              CollectExprVarNames(*di.high, rand_names, bound_iters, out_vars);
            }
            if (di.weight) {
              CollectExprVarNames(*di.weight, rand_names, bound_iters, out_vars);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          if (node.cond) {
            CollectExprVarNames(*node.cond, rand_names, bound_iters, out_vars);
          }
          for (const ir::ConstraintItem& sub : node.body) {
            CollectItemVarNames(sub, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          if (node.cond) {
            CollectExprVarNames(*node.cond, rand_names, bound_iters, out_vars);
          }
          for (const ir::ConstraintItem& sub : node.then_body) {
            CollectItemVarNames(sub, rand_names, bound_iters, out_vars);
          }
          for (const ir::ConstraintItem& sub : node.else_body) {
            CollectItemVarNames(sub, rand_names, bound_iters, out_vars);
          }
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (t) {
              CollectExprVarNames(*t, rand_names, bound_iters, out_vars);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          if (rand_names.contains(node.array_name)) {
            out_vars.insert(node.array_name);
          }
          auto next_iters = bound_iters;
          next_iters.insert(node.iter_var);
          for (const ir::ConstraintItem& sub : node.body) {
            CollectItemVarNames(sub, rand_names, next_iters, out_vars);
          }
        }
      },
      item.node);
}

bool BlockHasAnyHardItem(const ir::ConstraintBlockIR& blk) noexcept {
  if (blk.is_soft) {
    return false;
  }
  for (const ir::ConstraintItem& item : blk.items) {
    if (const auto* ce = std::get_if<ir::ConstraintExprItem>(&item.node); ce != nullptr) {
      if (!ce->is_soft) {
        return true;
      }
    } else if (const auto* dc = std::get_if<ir::DistConstraintItem>(&item.node); dc != nullptr) {
      if (!dc->is_soft) {
        return true;
      }
    } else if (!std::holds_alternative<ir::SolveOrderItem>(item.node)) {
      return true;
    }
  }
  return false;
}

}  // namespace

void RefineUnsatOutcome(sim::SolveOutcome& outcome, std::string_view backend_name,
                        const std::vector<ir::RandFieldDecl>& fields,
                        const std::vector<const ir::ConstraintBlockIR*>& blocks,
                        const sim::SolveRequest& req, const SatSubsetCheckFn& is_subset_sat) {
  // 1. Collect all active block names (preserving declaration order, deduplicating).
  std::vector<std::string> all_hard_names;
  std::unordered_set<std::string> known_names;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr || blk->name.empty()) {
      continue;
    }
    if (known_names.insert(blk->name).second && BlockHasAnyHardItem(*blk)) {
      all_hard_names.push_back(blk->name);
    }
  }

  // 2. Normalize raw cores returned by CRAVE (strip `#N` suffixes and internal `__var_*` names).
  std::vector<std::string> candidate;
  std::unordered_set<std::string> seen_cand;
  for (const auto& raw_core : outcome.unsat_cores) {
    for (const std::string& raw_name : raw_core) {
      if (IsInternalConstraintName(raw_name)) {
        continue;
      }
      std::string bname = NormalizeConstraintBlockName(raw_name);
      if (known_names.contains(bname) && seen_cand.insert(bname).second) {
        candidate.push_back(std::move(bname));
      }
    }
    if (!candidate.empty()) {
      break;
    }
  }
  if (candidate.empty()) {
    candidate = all_hard_names;
  }

  // 3. Deletion-based MUS minimization: guarantee every block remaining in `mus` is necessary
  //    for unsatisfiability (strictly excluding unrelated satisfied constraints).
  if (is_subset_sat && !candidate.empty()) {
    std::unordered_set<std::string> cur_set(candidate.begin(), candidate.end());
    if (is_subset_sat(cur_set)) {
      // Initial candidate wasn't UNSAT by itself; widen to all active hard blocks.
      candidate = all_hard_names;
      cur_set.clear();
      cur_set.insert(candidate.begin(), candidate.end());
    }
    if (!is_subset_sat(cur_set)) {
      std::vector<std::string> mus;
      mus.reserve(candidate.size());
      for (const std::string& bname : candidate) {
        cur_set.erase(bname);
        if (is_subset_sat(cur_set)) {
          // Removing `bname` made the system SAT -> `bname` is essential to the MUS.
          cur_set.insert(bname);
          mus.push_back(bname);
        }
      }
      if (!mus.empty()) {
        candidate = std::move(mus);
      }
    }
  }

  // Sort deterministically while keeping clean readable order.
  outcome.unsat_cores.clear();
  if (!candidate.empty()) {
    outcome.unsat_cores.push_back(candidate);
  }

  // 4. Identify all active rand/randc variables referenced by the conflicting constraint blocks.
  std::unordered_set<std::string> rand_names;
  for (const ir::RandFieldDecl& f : fields) {
    bool eff = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      eff = eff && mit->second;
    }
    if (eff) {
      rand_names.insert(f.name);
    }
  }
  const std::unordered_set<std::string> core_set(candidate.begin(), candidate.end());
  std::set<std::string> involved_vars;
  const std::unordered_set<std::string> empty_iters;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr || !core_set.contains(blk->name)) {
      continue;
    }
    for (const ir::ConstraintItem& item : blk->items) {
      CollectItemVarNames(item, rand_names, empty_iters, involved_vars);
    }
  }
  outcome.conflicting_vars.assign(involved_vars.begin(), involved_vars.end());

  // 5. Format clear structured human-readable diagnostic.
  std::ostringstream diag;
  diag << "UNSAT under " << backend_name;
  if (!outcome.unsat_cores.empty()) {
    diag << " — minimal conflicting constraint(s): ";
    for (size_t ci = 0; ci < outcome.unsat_cores.size(); ++ci) {
      if (ci > 0u) {
        diag << "; ";
      }
      diag << "{";
      for (size_t cj = 0; cj < outcome.unsat_cores[ci].size(); ++cj) {
        if (cj > 0u) {
          diag << ", ";
        }
        diag << outcome.unsat_cores[ci][cj];
      }
      diag << "}";
    }
  }
  if (!outcome.conflicting_vars.empty()) {
    diag << " involving rand variable(s): {";
    for (size_t vi = 0; vi < outcome.conflicting_vars.size(); ++vi) {
      if (vi > 0u) {
        diag << ", ";
      }
      diag << outcome.conflicting_vars[vi];
    }
    diag << "}";
  }
  outcome.diagnostic = diag.str();
}

}  // namespace svpp::crave_adapter::detail
