// =============================================================================
// crave_canonical.cpp — Deterministic Z3 Partition Model Canonicalization
// =============================================================================
//
// Architectural invariants:
//   * Z3 returns a fixed minimal model dependent on internal symbol hashes; this
//     pass re-solves each non-`dist` partition incrementally by binary-splitting
//     64-bit MSB-to-LSB bit slices towards a deterministic `active_rng` target.
//   * `randc` and `solve-before` variables are pinned to their `VariableGenerator`
//     assignments so cyclic permutations and solve-ordering distributions remain
//     exact.
//   * Truly unconstrained single-variable partitions (containing only `$var_*`)
//     take an O(1) fast path drawing directly from `DrawRandomLogic4()`.
//   * Bit decoding and PRNG draws delegate to shared helpers in `crave_expr.cpp`.
// =============================================================================

/// @file crave_canonical.cpp
/// @brief Deterministic seed-driven Z3 partition canonicalization via incremental bit-splitting.

#include <algorithm>
#include <crave/backend/FactoryMetaSMT.hpp>
#include <crave/backend/VariableGenerator.hpp>
#include <crave/ir/ConstraintPartition.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <cstdint>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Extracts bits `[lo..hi]` (width `<= 64`) of `v` into an unsigned `uint64_t`.
[[nodiscard]] uint64_t ExtractSliceU64(const Logic4& v, uint32_t lo, uint32_t hi) noexcept {
  uint64_t acc = 0u;
  for (uint32_t b = lo; b <= hi; ++b) {
    if (v.Bit(b) == Bit4::kOne) {
      acc |= (uint64_t{1} << (b - lo));
    }
  }
  return acc;
}

/// @brief Builds a width-fixed CRAVE node for `v[hi:lo] == val` (or `!= val`).
[[nodiscard]] crave::NodePtr MakeSliceCompare(const VarInfo& vi, uint32_t lo, uint32_t hi,
                                              uint64_t val, bool is_eq) {
  const uint32_t slice_w = hi - lo + 1u;
  const bool full_var = (lo == 0u && hi + 1u == vi.width);
  crave::NodePtr lhs = full_var ? vi.node
                                : crave::NodePtr(new crave::Bitslice(vi.node, static_cast<int>(hi),
                                                                     static_cast<int>(lo)));
  const bool rhs_signed = full_var && vi.is_signed;
  crave::NodePtr rhs(new crave::Constant(val, slice_w, rhs_signed));
  crave::NodePtr cmp = is_eq ? crave::NodePtr(new crave::EqualOpr(lhs, rhs))
                             : crave::NodePtr(new crave::NotEqualOpr(lhs, rhs));
  crave::FixWidthVisitor fwv;
  return crave::NodePtr(fwv.fixWidth(*cmp));
}

/// @brief Pins every bit of `vi` in `[lo..hi]` (width `<= 64`) deterministically towards `target`.
/// Invariant: `cur_model` is always a valid model of all assertions committed to `solver`.
void FixSliceRange(crave::metaSMTVisitor& solver, const VarInfo& vi, const Logic4& target,
                   Logic4& cur_model, bool& model_valid, uint32_t lo, uint32_t hi) {
  const uint64_t target_u = ExtractSliceU64(target, lo, hi);
  const uint64_t cur_u = ExtractSliceU64(cur_model, lo, hi);
  if (cur_u == target_u) {
    crave::NodePtr eq = MakeSliceCompare(vi, lo, hi, target_u, /*is_eq=*/true);
    solver.makeAssertion(*eq);
    return;
  }

  // Try matching the entire slice to `target` in one incremental check.
  crave::NodePtr eq_target = MakeSliceCompare(vi, lo, hi, target_u, /*is_eq=*/true);
  solver.makeAssumption(*eq_target);
  if (solver.solve(/*ignoreSofts=*/true)) {
    model_valid = true;
    solver.makeAssertion(*eq_target);
    std::string bits;
    if (solver.read(*vi.node, bits)) {
      cur_model = DecodeBitsWithFallback(bits, vi.width, vi.is_signed, target);
    } else {
      for (uint32_t b = lo; b <= hi; ++b) {
        cur_model.SetBit(b, target.Bit(b));
      }
    }
    return;
  }
  model_valid = false;

  // Single bit failed to match `target` -> opposite bit (`cur_model[lo]`) is uniquely forced.
  if (lo == hi) {
    crave::NodePtr eq_cur = MakeSliceCompare(vi, lo, hi, cur_u, /*is_eq=*/true);
    solver.makeAssertion(*eq_cur);
    return;
  }

  // Fast skip: if the entire slice is uniquely forced to `cur_u`, commit it in 1 check.
  crave::NodePtr neq_cur = MakeSliceCompare(vi, lo, hi, cur_u, /*is_eq=*/false);
  solver.makeAssumption(*neq_cur);
  if (!solver.solve(/*ignoreSofts=*/true)) {
    model_valid = false;
    crave::NodePtr eq_cur = MakeSliceCompare(vi, lo, hi, cur_u, /*is_eq=*/true);
    solver.makeAssertion(*eq_cur);
    return;
  }
  model_valid = true;

  // Split MSB half first so higher bits are decided deterministically before lower bits.
  const uint32_t mid = lo + (hi - lo + 1u) / 2u;
  FixSliceRange(solver, vi, target, cur_model, model_valid, mid, hi);
  FixSliceRange(solver, vi, target, cur_model, model_valid, lo, mid - 1u);
}

/// @brief Re-solves one Z3 partition with pinned `randc`/ordered vars and randomized free vars.
void CanonicalizeOnePartition(const crave::VariableContainer& vcon,
                              const crave::ConstraintPartition& cp,
                              const std::unordered_set<std::string>& inactive_softs,
                              const std::vector<VarInfo>& pinned_vars,
                              const std::vector<VarInfo>& free_vars,
                              const crave::VariableGenerator& var_gen, std::mt19937& active_rng,
                              std::unordered_map<int, Logic4>& overrides) {
  // Bound recursive bit-splitting on large coupled partitions (e.g. wide unique arrays or many
  // coupled sum/range variables) so we keep the already-valid `var_gen` solution instead of
  // issuing thousands of incremental Z3 queries. Small partitions (`<= 8` free vars and `<= 256`
  // total free bits) keep exact seeded bit-splitting for determinism and uniformity.
  constexpr size_t kMaxCanonicalVars = 8u;
  constexpr uint64_t kMaxCanonicalBits = 256u;
  if (free_vars.size() > kMaxCanonicalVars) {
    return;
  }
  uint64_t total_free_bits = 0u;
  for (const VarInfo& fv : free_vars) {
    total_free_bits += fv.width;
    if (total_free_bits > kMaxCanonicalBits) {
      return;
    }
  }

  crave::SolverPtr solver(crave::FactoryMetaSMT::getNewInstance(crave::Z3));
  if (!solver) {
    return;
  }

  // Assert all hard constraints and all active soft constraints in this partition.
  for (const crave::ConstraintPtr& c : cp) {
    if (!c) {
      continue;
    }
    if (c->isSoft() && inactive_softs.contains(c->name())) {
      continue;
    }
    solver->makeAssertion(*c->expr());
  }

  // Assert current values of any live state-variable `read_references` used in this partition.
  for (const auto& [ref_vid, ref_expr] : vcon.read_references) {
    if (ref_expr && cp.supportSet().contains(ref_vid)) {
      crave::NodePtr re = ref_expr->expr();
      crave::FixWidthVisitor fwv;
      crave::NodePtr fixed(fwv.fixWidth(*re));
      solver->makeAssertion(*fixed);
    }
  }

  // Pin randc / solve-before variables to the values already chosen by VariableGenerator.
  for (const VarInfo& pv : pinned_vars) {
    std::string bits;
    if (!var_gen.read(pv.id, bits)) {
      continue;
    }
    const Logic4 val =
        DecodeBitsWithFallback(bits, pv.width, pv.is_signed, Logic4::Zero(pv.width, pv.is_signed));
    crave::NodePtr pin(new crave::EqualOpr(pv.node, MakeCraveConstant(val)));
    crave::FixWidthVisitor fwv;
    crave::NodePtr fixed(fwv.fixWidth(*pin));
    solver->makeAssertion(*fixed);
  }

  // Verify initial satisfiability and obtain a valid baseline model.
  if (!solver->solve(/*ignoreSofts=*/true)) {
    return;
  }
  bool model_valid = true;

  // Iteratively pin every free variable towards a deterministic RNG target so the final
  // assignment is uniquely forced and completely independent of Z3 internal symbol hashes.
  for (const VarInfo& fv : free_vars) {
    const Logic4 target = DrawRandomLogic4(fv.width, fv.is_signed, active_rng);
    if (!model_valid) {
      if (!solver->solve(/*ignoreSofts=*/true)) {
        return;
      }
      model_valid = true;
    }
    std::string bits;
    Logic4 cur_model = target;
    if (solver->read(*fv.node, bits)) {
      cur_model = DecodeBitsWithFallback(bits, fv.width, fv.is_signed, target);
    }

    // Process in <= 64-bit chunks from MSB to LSB so every slice fits in crave::Constant.
    for (uint32_t hi = fv.width; hi > 0u;) {
      const uint32_t chunk_w = std::min<uint32_t>(hi, 64u);
      const uint32_t lo = hi - chunk_w;
      FixSliceRange(*solver, fv, target, cur_model, model_valid, lo, hi - 1u);
      hi = lo;
    }
    overrides.emplace(fv.id, cur_model);
  }
}

}  // namespace

std::unordered_map<int, Logic4> CanonicalizeMultiVarZ3Partitions(
    const crave::VariableContainer& vcon, const std::vector<crave::ConstraintPartition>& partitions,
    const crave::SolveOrder& solve_order, const std::vector<std::string>& inactive_soft_list,
    const std::vector<std::pair<std::string, VarInfo>>& active_rand_scalars,
    const std::vector<std::pair<std::string, std::vector<VarInfo>>>& active_rand_arrays,
    const crave::VariableGenerator& var_gen, std::mt19937& active_rng) {
  std::unordered_map<int, Logic4> overrides;
  std::unordered_map<int, VarInfo> active_by_id;
  for (const auto& [name, vi] : active_rand_scalars) {
    (void)name;
    active_by_id.emplace(vi.id, vi);
  }
  for (const auto& [aname, elems] : active_rand_arrays) {
    (void)aname;
    for (const VarInfo& evi : elems) {
      active_by_id.emplace(evi.id, evi);
    }
  }
  if (active_by_id.empty()) {
    return overrides;
  }

  std::unordered_set<int> ordered_before_ids;
  for (const auto& [before_id, after_id] : solve_order.pairs()) {
    (void)after_id;
    ordered_before_ids.insert(before_id);
  }
  std::unordered_set<std::string> inactive_softs(inactive_soft_list.begin(),
                                                 inactive_soft_list.end());

  for (const crave::ConstraintPartition& cp : partitions) {
    bool has_dist_ref = false;
    std::vector<VarInfo> pinned_vars;
    std::vector<VarInfo> free_vars;
    for (const int vid : cp.supportSet()) {
      if (vcon.dist_ref_to_var_map.contains(vid)) {
        has_dist_ref = true;
        break;
      }
      const auto ait = active_by_id.find(vid);
      if (ait == active_by_id.end()) {
        continue;
      }
      if (ait->second.is_randc || ordered_before_ids.contains(vid)) {
        pinned_vars.push_back(ait->second);
      } else {
        free_vars.push_back(ait->second);
      }
    }
    if (has_dist_ref || free_vars.empty()) {
      continue;
    }
    // Fast-path: truly unconstrained single-variable partition containing only the synthetic
    // `$var_*` tautology anchor -> draw uniformly from `active_rng` without invoking Z3.
    if (free_vars.size() == 1u && pinned_vars.empty()) {
      bool only_var_taut = true;
      for (const crave::ConstraintPtr& c : cp) {
        if (!c) {
          continue;
        }
        if (!c->name().starts_with("$var_")) {
          only_var_taut = false;
          break;
        }
      }
      if (only_var_taut) {
        const VarInfo& fv = free_vars[0];
        overrides.emplace(fv.id, DrawRandomLogic4(fv.width, fv.is_signed, active_rng));
        continue;
      }
    }
    CanonicalizeOnePartition(vcon, cp, inactive_softs, pinned_vars, free_vars, var_gen, active_rng,
                             overrides);
  }
  return overrides;
}

}  // namespace svpp::crave_adapter::detail
