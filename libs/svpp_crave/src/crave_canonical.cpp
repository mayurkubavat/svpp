// =============================================================================
// crave_canonical.cpp — Deterministic Z3 Partition Model Canonicalization
// =============================================================================
//
// Architectural invariants:
//   * Z3 returns a fixed minimal model dependent on internal symbol hashes; this
//     pass re-solves each non-`dist` partition incrementally by binary-splitting
//     64-bit MSB-to-LSB bit slices towards a deterministic `active_rng` target.
//   * All per-solve state (live `read_references`, `pinned_vars`, active softs,
//     and bit-split slice commitments) is passed via `solver.makeAssumption(...)`
//     so warm `crave::SolverPtr` instances assert hard constraints ONCE and stay
//     clean across solves (`Z3_Backend::solve()` pushes/pops assumptions).
//   * Pure-hard small Z3 partitions (`<= 8` free vars, `<= 256` free bits, no
//     `dist`/`randc`/`solve-before`/softs) bypass `VariableGenerator` completely
//     and solve+canonicalize in a single Z3 solver context (cutting cold startup
//     Z3 contexts in half while remaining 100% bit-identical).
//   * `randc` and `solve-before` variables are pinned to their `VariableGenerator`
//     assignments so cyclic permutations and solve-ordering distributions remain
//     exact.
// =============================================================================

/// @file crave_canonical.cpp
/// @brief Deterministic seed-driven Z3 partition canonicalization and single-solver fast path.

#include <algorithm>
#include <chrono>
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

constexpr size_t kMaxCanonicalVars = 8u;
constexpr uint64_t kMaxCanonicalBits = 256u;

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

/// @brief Submits `committed` assumptions plus optional `extra` and runs `solver.solve(true)`.
[[nodiscard]] bool SolveWithCommitted(crave::metaSMTVisitor& solver,
                                      const std::vector<crave::NodePtr>& committed,
                                      const crave::NodePtr& extra = crave::NodePtr()) {
  for (const crave::NodePtr& a : committed) {
    solver.makeAssumption(*a);
  }
  if (extra) {
    solver.makeAssumption(*extra);
  }
  return solver.solve(/*ignoreSofts=*/true);
}

/// @brief Pins every bit of `vi` in `[lo..hi]` (width `<= 64`) deterministically towards `target`
/// using assumption-only incremental queries so `solver` remains permanently reusable.
/// Invariant: `cur_model` is always a valid model of all assertions + `committed_assumptions`.
void FixSliceRange(crave::metaSMTVisitor& solver, const VarInfo& vi, const Logic4& target,
                   Logic4& cur_model, bool& model_valid, uint32_t lo, uint32_t hi,
                   std::vector<crave::NodePtr>& committed_assumptions) {
  const uint64_t target_u = ExtractSliceU64(target, lo, hi);
  const uint64_t cur_u = ExtractSliceU64(cur_model, lo, hi);
  if (cur_u == target_u) {
    committed_assumptions.push_back(MakeSliceCompare(vi, lo, hi, target_u, /*is_eq=*/true));
    return;
  }

  // Try matching the entire slice to `target` in one assumption-based incremental check.
  crave::NodePtr eq_target = MakeSliceCompare(vi, lo, hi, target_u, /*is_eq=*/true);
  if (SolveWithCommitted(solver, committed_assumptions, eq_target)) {
    model_valid = true;
    committed_assumptions.push_back(std::move(eq_target));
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
    committed_assumptions.push_back(MakeSliceCompare(vi, lo, hi, cur_u, /*is_eq=*/true));
    return;
  }

  // Fast skip: if the entire slice is uniquely forced to `cur_u`, commit it in 1 check.
  crave::NodePtr neq_cur = MakeSliceCompare(vi, lo, hi, cur_u, /*is_eq=*/false);
  if (!SolveWithCommitted(solver, committed_assumptions, neq_cur)) {
    model_valid = false;
    committed_assumptions.push_back(MakeSliceCompare(vi, lo, hi, cur_u, /*is_eq=*/true));
    return;
  }
  // Solver's last model satisfied `neq_cur` rather than `cur_model`; mark `model_valid = false`
  // so subsequent free variables refresh a model satisfying all `committed_assumptions`.
  model_valid = false;

  // Split MSB half first so higher bits are decided deterministically before lower bits.
  const uint32_t mid = lo + (hi - lo + 1u) / 2u;
  FixSliceRange(solver, vi, target, cur_model, model_valid, mid, hi, committed_assumptions);
  FixSliceRange(solver, vi, target, cur_model, model_valid, lo, mid - 1u, committed_assumptions);
}

[[nodiscard]] bool IsVarAnchorName(std::string_view name) noexcept {
  return name.starts_with("$var_") || name.starts_with("$p1_var_");
}

[[nodiscard]] std::string LabelForPartition(const crave::ConstraintPartition& cp,
                                            std::string_view fallback_prefix) {
  for (const crave::ConstraintPtr& c : cp) {
    if (c && !IsVarAnchorName(c->name())) {
      return c->name();
    }
  }
  return std::string(fallback_prefix);
}

/// @brief Re-solves one Z3 partition using a warm assumption-based solver (`warm_solver`).
/// Permanent assertions contain ONLY hard constraints; live `read_references`, `pinned_vars`,
/// active soft constraints, and bit-split slices are passed via `makeAssumption`.
/// Returns `true` if SAT (and writes canonicalized values into `overrides`), `false` if UNSAT.
[[nodiscard]] bool CanonicalizePartitionWithSolver(
    const crave::VariableContainer& vcon, const crave::ConstraintPartition& cp,
    const std::unordered_set<std::string>& inactive_softs, const std::vector<VarInfo>& pinned_vars,
    const std::vector<VarInfo>& free_vars, const crave::VariableGenerator* var_gen,
    std::mt19937& active_rng, crave::SolverPtr& warm_solver,
    std::unordered_map<int, Logic4>& overrides, CrvProfileStats* profile) {
  // Isolate CRAVE's process-global RNG from `metaSMTVisitorImpl::solve`'s internal
  // `random_shuffle(assumptions_)` so Z3 probe counts never perturb `active_rng` draws
  // across warm reused vs fresh solvers.
  std::mt19937 solver_rng(1u);
  crave::ScopedRngGuard solver_rng_guard(&solver_rng);
  if (!warm_solver) {
    warm_solver.reset(crave::FactoryMetaSMT::getNewInstance(crave::Z3));
    if (!warm_solver) {
      return var_gen != nullptr;
    }
    if (profile != nullptr) {
      ++profile->z3_solvers_built;
    }
    // Permanently assert ONLY hard constraints once per warm solver lifecycle.
    for (const crave::ConstraintPtr& c : cp) {
      if (!c || !c->isEnabled() || c->isSoft()) {
        continue;
      }
      warm_solver->makeAssertion(*c->expr());
    }
  }

  std::vector<crave::NodePtr> committed_assumptions;
  committed_assumptions.reserve(free_vars.size() * 4u + pinned_vars.size() + 8u);

  // Pass active soft constraints via assumptions so soft activation can change across solves.
  for (const crave::ConstraintPtr& c : cp) {
    if (!c || !c->isEnabled() || !c->isSoft()) {
      continue;
    }
    if (!inactive_softs.contains(c->name())) {
      committed_assumptions.push_back(c->expr());
    }
  }

  // Pass live values of any state-variable `read_references` used in this partition via
  // assumptions.
  for (const auto& [ref_vid, ref_expr] : vcon.read_references) {
    if (ref_expr && cp.supportSet().contains(ref_vid)) {
      crave::NodePtr re = ref_expr->expr();
      crave::FixWidthVisitor fwv;
      committed_assumptions.push_back(crave::NodePtr(fwv.fixWidth(*re)));
    }
  }

  // Pin `randc` / `solve-before` variables to values chosen by `VariableGenerator`.
  if (var_gen != nullptr) {
    for (const VarInfo& pv : pinned_vars) {
      std::string bits;
      if (!var_gen->read(pv.id, bits)) {
        continue;
      }
      const Logic4 val = DecodeBitsWithFallback(bits, pv.width, pv.is_signed,
                                                Logic4::Zero(pv.width, pv.is_signed));
      crave::NodePtr pin(new crave::EqualOpr(pv.node, MakeCraveConstant(val)));
      crave::FixWidthVisitor fwv;
      committed_assumptions.push_back(crave::NodePtr(fwv.fixWidth(*pin)));
    }
  }

  // Verify initial satisfiability and obtain a valid baseline model.
  if (!SolveWithCommitted(*warm_solver, committed_assumptions)) {
    return false;
  }
  bool model_valid = true;

  // Iteratively pin every free variable towards a deterministic RNG target so the final
  // assignment is uniquely forced and completely independent of Z3 internal symbol hashes.
  for (const VarInfo& fv : free_vars) {
    const Logic4 target = DrawRandomLogic4(fv.width, fv.is_signed, active_rng);
    if (!model_valid) {
      if (!SolveWithCommitted(*warm_solver, committed_assumptions)) {
        return false;
      }
      model_valid = true;
    }
    std::string bits;
    Logic4 cur_model = target;
    if (warm_solver->read(*fv.node, bits)) {
      cur_model = DecodeBitsWithFallback(bits, fv.width, fv.is_signed, target);
    }

    // Process in <= 64-bit chunks from MSB to LSB so every slice fits in crave::Constant.
    for (uint32_t hi = fv.width; hi > 0u;) {
      const uint32_t chunk_w = std::min<uint32_t>(hi, 64u);
      const uint32_t lo = hi - chunk_w;
      FixSliceRange(*warm_solver, fv, target, cur_model, model_valid, lo, hi - 1u,
                    committed_assumptions);
      hi = lo;
    }
    overrides.emplace(fv.id, cur_model);
  }
  return true;
}

}  // namespace

void ExtractSingleSolverZ3Partitions(const crave::VariableContainer& vcon,
                                     const std::vector<crave::ConstraintPartition>& in_partitions,
                                     const crave::SolveOrder& solve_order,
                                     const std::unordered_map<int, VarInfo>& active_by_id,
                                     std::vector<SingleSolverZ3Partition>& out_single_z3,
                                     std::vector<crave::ConstraintPartition>& out_vargen) {
  out_single_z3.clear();
  out_vargen.clear();
  out_vargen.reserve(in_partitions.size());

  std::unordered_set<int> solve_order_vars;
  for (const auto& [before_id, after_id] : solve_order.pairs()) {
    solve_order_vars.insert(before_id);
    solve_order_vars.insert(after_id);
  }

  for (const crave::ConstraintPartition& cp : in_partitions) {
    bool eligible = true;
    std::vector<VarInfo> free_vars;
    uint64_t total_free_bits = 0u;

    for (const int vid : cp.supportSet()) {
      if (vcon.dist_ref_to_var_map.contains(vid) || solve_order_vars.contains(vid)) {
        eligible = false;
        break;
      }
      if (const auto ait = active_by_id.find(vid); ait != active_by_id.end()) {
        if (ait->second.is_randc) {
          eligible = false;
          break;
        }
        free_vars.push_back(ait->second);
        total_free_bits += ait->second.width;
        if (free_vars.size() > kMaxCanonicalVars || total_free_bits > kMaxCanonicalBits) {
          eligible = false;
          break;
        }
      }
    }

    if (eligible && !free_vars.empty()) {
      for (const crave::ConstraintPtr& c : cp) {
        if (!c || !c->isEnabled()) {
          continue;
        }
        if (c->isSoft() || c->isCover() || !c->expr()) {
          eligible = false;
          break;
        }
      }
    } else {
      eligible = false;
    }

    if (eligible) {
      out_single_z3.push_back(SingleSolverZ3Partition{
          .partition = cp,
          .label = LabelForPartition(cp, "z3_single"),
          .free_vars = std::move(free_vars),
          .warm_solver = nullptr,
      });
    } else {
      out_vargen.push_back(cp);
    }
  }
}

SingleSolverZ3Outcome SolveSingleSolverZ3Partitions(
    const crave::VariableContainer& vcon, std::vector<SingleSolverZ3Partition>& partitions,
    std::mt19937& active_rng, CrvProfileStats* profile) {
  SingleSolverZ3Outcome out;
  out.sat = true;
  if (partitions.empty()) {
    return out;
  }
  const auto total_t0 = (profile != nullptr) ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
  const std::unordered_set<std::string> empty_inactive_softs;
  const std::vector<VarInfo> empty_pinned;

  for (SingleSolverZ3Partition& sp : partitions) {
    const auto pt0 = (profile != nullptr) ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    // Pure `$var_*` tautology anchor on single variable (e.g. >64b or 1b signed): draw directly.
    if (sp.free_vars.size() == 1u) {
      bool only_anchor = true;
      for (const crave::ConstraintPtr& c : sp.partition) {
        if (c && !IsVarAnchorName(c->name())) {
          only_anchor = false;
          break;
        }
      }
      if (only_anchor) {
        const VarInfo& fv = sp.free_vars[0];
        out.assignments.emplace(fv.id, DrawRandomLogic4(fv.width, fv.is_signed, active_rng));
        continue;
      }
    }

    const bool sat = CanonicalizePartitionWithSolver(
        vcon, sp.partition, empty_inactive_softs, empty_pinned, sp.free_vars,
        /*var_gen=*/nullptr, active_rng, sp.warm_solver, out.assignments, profile);
    if (profile != nullptr) {
      ++profile->z3_partitions_solved;
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - pt0)
                                                .count());
      RecordCrvPartitionTiming(*profile, "z3_single:" + sp.label, dt);
    }
    if (!sat) {
      out.sat = false;
      std::vector<std::string> core;
      for (const crave::ConstraintPtr& c : sp.partition) {
        if (c && !c->isSoft() && !IsVarAnchorName(c->name())) {
          core.push_back(c->name());
        }
      }
      if (!core.empty()) {
        out.unsat_cores.push_back(std::move(core));
      }
      break;
    }
  }

  if (profile != nullptr) {
    profile->canonicalize_ns +=
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - total_t0)
                                  .count());
  }
  return out;
}

std::unordered_map<int, Logic4> CanonicalizeMultiVarZ3Partitions(
    const crave::VariableContainer& vcon, const std::vector<crave::ConstraintPartition>& partitions,
    const crave::SolveOrder& solve_order, const std::vector<std::string>& inactive_soft_list,
    const std::vector<std::pair<std::string, VarInfo>>& active_rand_scalars,
    const std::vector<std::pair<std::string, std::vector<VarInfo>>>& active_rand_arrays,
    const crave::VariableGenerator& var_gen, std::mt19937& active_rng,
    std::vector<crave::SolverPtr>* warm_solvers, CrvProfileStats* profile,
    const std::unordered_map<int, VarInfo>* guarded_dist_refs) {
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

  if (warm_solvers != nullptr && warm_solvers->size() < partitions.size()) {
    warm_solvers->resize(partitions.size());
  }

  const auto total_t0 = (profile != nullptr) ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};

  for (size_t pidx = 0u; pidx < partitions.size(); ++pidx) {
    const crave::ConstraintPartition& cp = partitions[pidx];
    bool has_dist_ref = false;
    bool has_unguarded_dist_ref = false;
    std::vector<VarInfo> pinned_vars;
    std::vector<VarInfo> free_vars;
    std::vector<VarInfo> dist_target_free_vars;
    std::unordered_set<int> dist_target_ids;
    for (const int vid : cp.supportSet()) {
      if (const auto dit = vcon.dist_ref_to_var_map.find(vid);
          dit != vcon.dist_ref_to_var_map.end()) {
        has_dist_ref = true;
        dist_target_ids.insert(dit->second);
        if (guarded_dist_refs != nullptr) {
          if (const auto git = guarded_dist_refs->find(vid); git != guarded_dist_refs->end()) {
            pinned_vars.push_back(git->second);
            continue;
          }
        }
        has_unguarded_dist_ref = true;
        break;
      }
    }
    if (has_unguarded_dist_ref) {
      continue;
    }
    for (const int vid : cp.supportSet()) {
      if (vcon.dist_ref_to_var_map.contains(vid)) {
        continue;
      }
      const auto ait = active_by_id.find(vid);
      if (ait == active_by_id.end()) {
        continue;
      }
      if (ait->second.is_randc || ordered_before_ids.contains(vid)) {
        pinned_vars.push_back(ait->second);
      } else if (has_dist_ref && dist_target_ids.contains(vid)) {
        dist_target_free_vars.push_back(ait->second);
      } else {
        free_vars.push_back(ait->second);
      }
    }
    free_vars.insert(free_vars.end(), dist_target_free_vars.begin(), dist_target_free_vars.end());
    if (free_vars.empty()) {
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
        if (!IsVarAnchorName(c->name())) {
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

    if (free_vars.size() > kMaxCanonicalVars) {
      continue;
    }
    uint64_t total_free_bits = 0u;
    for (const VarInfo& fv : free_vars) {
      total_free_bits += fv.width;
      if (total_free_bits > kMaxCanonicalBits) {
        break;
      }
    }
    if (total_free_bits > kMaxCanonicalBits) {
      continue;
    }

    const auto pt0 = (profile != nullptr) ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    crave::SolverPtr local_solver;
    crave::SolverPtr& slot = (warm_solvers != nullptr) ? (*warm_solvers)[pidx] : local_solver;
    (void)CanonicalizePartitionWithSolver(vcon, cp, inactive_softs, pinned_vars, free_vars,
                                          &var_gen, active_rng, slot, overrides, profile);
    if (profile != nullptr) {
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - pt0)
                                                .count());
      RecordCrvPartitionTiming(*profile, "z3_canon:" + LabelForPartition(cp, "part"), dt);
    }
  }

  if (profile != nullptr) {
    profile->canonicalize_ns +=
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - total_t0)
                                  .count());
  }
  return overrides;
}

}  // namespace svpp::crave_adapter::detail
