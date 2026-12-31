// =============================================================================
// crave_solve_phases.cpp — Phase-1 Size & Phase-2 Fixed-Size CRAVE Solvers
// =============================================================================
//
// Architectural invariants:
//   * Caller (`SvppCraveSolver::SolveImpl`) holds `detail::CraveGlobalMutex()`,
//     sets `crave::ScopedSolverBackendGuard`, `crave::set_sv_signedness(true)`,
//     and enters `crave::ScopedRngGuard` before invoking either phase.
//   * Phase 1 (`SolvePhase1Sizes`) models dynamic array `.size()` as a 32-bit
//     signed `int` constrained to `[0, size_cap]` — matching IEEE 1800-2023
//     §7.5.2 / §7.10.2.1 and Phase-2 `CArraySizeExpr` lowering identically.
//   * Every variable ID (both persistent `randc` and per-solve variables) is
//     allocated via `crave::new_var_id()` to preclude ID collisions.
//   * Every active random variable is anchored with a `$var_*` tautology so
//     CRAVE's partitioner always includes unconstrained fields, and Z3 models
//     are canonicalized via `CanonicalizeMultiVarZ3Partitions()`.
// =============================================================================

/// @file crave_solve_phases.cpp
/// @brief Phase-1 dynamic-array size solving and Phase-2 fixed-size solving for `SvppCraveSolver`.

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <crave/RandomSeedManager.hpp>
#include <crave/backend/Randc.hpp>
#include <crave/backend/SolveOrder.hpp>
#include <crave/backend/VariableGenerator.hpp>
#include <crave/frontend/Variable.hpp>
#include <crave/ir/ConstraintManager.hpp>
#include <crave/ir/ConstraintPartitioner.hpp>
#include <crave/ir/Context.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/VariableContainer.hpp>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Deduplicates fields by name (last/derived declaration wins, matching `field_index`).
[[nodiscard]] std::vector<const ir::RandFieldDecl*> DeduplicateFields(
    const std::vector<ir::RandFieldDecl>& fields) {
  std::unordered_map<std::string_view, size_t> last_idx;
  last_idx.reserve(fields.size());
  for (size_t i = 0u; i < fields.size(); ++i) {
    last_idx[fields[i].name] = i;
  }
  std::vector<const ir::RandFieldDecl*> out;
  out.reserve(last_idx.size());
  for (size_t i = 0u; i < fields.size(); ++i) {
    if (last_idx[fields[i].name] == i) {
      out.push_back(&fields[i]);
    }
  }
  return out;
}

}  // namespace

Result<std::pair<std::map<std::string, size_t>, sim::SolveOutcome>>
SvppCraveSolver::SolvePhase1Sizes(
    const sim::SolveRequest& req, const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::unordered_set<std::string>& dyn_arrays,
    const std::unordered_map<std::string, uint32_t>& size_caps,
    const std::vector<std::vector<std::pair<std::string, size_t>>>& blocked_tuples,
    std::mt19937& active_rng) {
  crave::VariableContainer vcon;
  crave::Context ctx(&vcon);
  crave::ConstraintManager cm;
  crave::SolveOrder solve_order;

  std::unordered_map<std::string, VarInfo> vars;
  std::map<std::string, VarInfo> size_vars;
  std::unordered_map<std::string, uint32_t> dyn_array_elem_widths;
  std::unordered_map<std::string, size_t> fixed_sizes;
  std::unordered_map<std::string, std::vector<std::string>> array_elem_names;
  int next_local_cid = 1;

  auto alloc_tmp_var = [&](uint32_t width, bool is_signed, bool is_rand) -> VarInfo {
    const uint32_t w = std::max<uint32_t>(1u, width);
    const int vid = crave::new_var_id();
    crave::NodePtr node = ctx.new_var(static_cast<unsigned>(vid), w, is_signed);
    return VarInfo{
        .id = vid,
        .width = w,
        .is_signed = is_signed,
        .is_rand = is_rand,
        .is_randc = false,
        .node = node,
    };
  };

  const std::vector<const ir::RandFieldDecl*> dedup_fields = DeduplicateFields(fields);
  const std::unordered_set<std::string> referenced_names =
      CollectReferencedFieldNames(blocks, fields);
  std::unordered_set<std::string> emitted_names;
  for (const ir::RandFieldDecl* fp : dedup_fields) {
    const ir::RandFieldDecl& f = *fp;
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    if (f.is_array) {
      if (dyn_arrays.contains(f.name)) {
        // IEEE 1800-2023 §7.5.2: `.size()` returns a 32-bit signed `int` in `[0, arr_cap]`,
        // matching Phase-2 `CArraySizeExpr` signedness identically.
        const uint32_t arr_cap = size_caps.contains(f.name) ? size_caps.at(f.name) : 256u;
        dyn_array_elem_widths.emplace(f.name, std::max<uint32_t>(1u, f.elem_width));
        VarInfo svi = alloc_tmp_var(32u, /*is_signed=*/true, /*is_rand=*/true);
        crave::FixWidthVisitor fwv;
        crave::NodePtr non_neg(
            new crave::GreaterEqualOpr(svi.node, new crave::Constant(0u, 32u, true)));
        crave::NodePtr cap_c(new crave::LessEqualOpr(
            svi.node, new crave::Constant(static_cast<uint64_t>(arr_cap), 32u, true)));
        crave::NodePtr bounds(new crave::LogicalAndOpr(non_neg, cap_c));
        const int cid = next_local_cid++;
        const std::string cname = fmt::format("$size_cap_{}", f.name);
        emitted_names.insert(cname);
        cm.makeConstraint(cname, cid, fwv.fixWidth(*bounds), &ctx, false, false);
        size_vars.emplace(f.name, std::move(svi));
      } else if (referenced_names.contains(f.name)) {
        size_t arr_len = f.fixed_array_size;
        const auto ait = req.array_values.find(f.name);
        if (ait != req.array_values.end() && !ait->second.empty()) {
          arr_len = ait->second.size();
        }
        fixed_sizes[f.name] = arr_len;
        std::vector<std::string> elem_names;
        elem_names.reserve(arr_len);
        for (size_t idx = 0; idx < arr_len; ++idx) {
          const std::string ename = ArrayElemKey(f.name, idx);
          elem_names.push_back(ename);
          VarInfo evi = alloc_tmp_var(f.elem_width, f.elem_signed, effective_rand);
          if (!effective_rand) {
            Logic4 cur = Logic4::Zero(f.elem_width, f.elem_signed);
            if (ait != req.array_values.end() && idx < ait->second.size()) {
              cur = ait->second[idx];
            }
            crave::FixWidthVisitor fwv;
            crave::NodePtr pin(new crave::EqualOpr(evi.node, MakeCraveConstant(cur)));
            const int cid = next_local_cid++;
            const std::string cname = fmt::format("$p1_pin_{}", ename);
            emitted_names.insert(cname);
            cm.makeConstraint(cname, cid, fwv.fixWidth(*pin), &ctx, false, false);
          } else {
            crave::FixWidthVisitor fwv;
            crave::NodePtr taut(new crave::EqualOpr(evi.node, evi.node));
            const int cid = next_local_cid++;
            const std::string cname = fmt::format("$p1_var_{}", ename);
            emitted_names.insert(cname);
            cm.makeConstraint(cname, cid, fwv.fixWidth(*taut), &ctx, false, false);
          }
          vars.emplace(ename, evi);
        }
        array_elem_names.emplace(f.name, std::move(elem_names));
      }
    } else if (effective_rand && referenced_names.contains(f.name)) {
      // Treat randc as regular rand in Phase 1 so randc cycle state isn't consumed twice.
      VarInfo vi = alloc_tmp_var(f.width, f.is_signed, true);
      crave::FixWidthVisitor fwv;
      crave::NodePtr taut(new crave::EqualOpr(vi.node, vi.node));
      const int cid = next_local_cid++;
      const std::string cname = fmt::format("$p1_var_{}", f.name);
      emitted_names.insert(cname);
      cm.makeConstraint(cname, cid, fwv.fixWidth(*taut), &ctx, false, false);
      vars.emplace(f.name, std::move(vi));
    }
  }

  LowerContext lc{
      .req = req,
      .vcon = vcon,
      .ctx = ctx,
      .cm = cm,
      .solve_order = solve_order,
      .vars = vars,
      .array_sizes = fixed_sizes,
      .array_elem_names = array_elem_names,
      .array_size_vars = &size_vars,
      .dyn_array_elem_widths = &dyn_array_elem_widths,
      .emitted_constraint_names = std::move(emitted_names),
      .next_local_cid = next_local_cid,
  };

  for (const ir::ConstraintBlockIR* blk : blocks) {
    lc.item_seq = 0;
    for (const ir::ConstraintItem& item : blk->items) {
      SVPP_RETURN_IF_ERROR(EmitPhase1ConstraintItem(lc, blk->name, item, crave::NodePtr(),
                                                    blk->is_soft, dyn_arrays));
    }
  }

  // Add blocking clauses forbidding size tuples that caused Phase 2 UNSAT.
  for (size_t bi = 0; bi < blocked_tuples.size(); ++bi) {
    crave::NodePtr clause;
    for (const auto& [aname, prev_len] : blocked_tuples[bi]) {
      const auto svit = size_vars.find(aname);
      if (svit == size_vars.end()) {
        continue;
      }
      crave::NodePtr neq(new crave::NotEqualOpr(
          svit->second.node, new crave::Constant(static_cast<uint64_t>(prev_len), 32u, true)));
      clause = clause ? crave::NodePtr(new crave::LogicalOrOpr(clause, neq)) : neq;
    }
    if (clause) {
      crave::FixWidthVisitor fwv;
      const int cid = lc.AllocLocalConstraintId();
      const std::string cname = lc.AllocUniqueConstraintName(fmt::format("$p1_block_{}", bi));
      cm.makeConstraint(cname, cid, fwv.fixWidth(*clause), &ctx, false, false);
    }
  }

  crave::ConstraintPartitioner partitioner;
  partitioner.mergeConstraints(cm);
  partitioner.partition(&vcon);

  std::unordered_map<int, VarInfo> active_by_id;
  for (const auto& [aname, svi] : size_vars) {
    (void)aname;
    active_by_id.emplace(svi.id, svi);
  }
  for (const auto& [vname, vi] : vars) {
    (void)vname;
    if (vi.is_rand) {
      active_by_id.emplace(vi.id, vi);
    }
  }

  CrvProfileStats* prof_ptr = crv_profile_enabled_ ? &crv_profile_ : nullptr;
  std::vector<DirectSamplePartition> direct_parts;
  std::vector<crave::ConstraintPartition> after_direct;
  ExtractDirectSamplePartitions(vcon, partitioner.getPartitions(), solve_order, active_by_id,
                                direct_parts, after_direct);
  DirectSampleOutcome direct_out = SolveDirectSamplePartitions(direct_parts, active_rng, prof_ptr);
  if (!direct_out.sat) {
    sim::SolveOutcome p1_out;
    p1_out.sat = false;
    p1_out.unsat_cores = std::move(direct_out.unsat_cores);
    p1_out.diagnostic = fmt::format("UNSAT in dynamic array size phase under {}", backend_name_);
    return std::make_pair(std::map<std::string, size_t>{}, std::move(p1_out));
  }

  std::vector<SingleSolverZ3Partition> single_z3_parts;
  std::vector<crave::ConstraintPartition> vargen_parts;
  if (backend_ == CraveBackend::kZ3) {
    ExtractSingleSolverZ3Partitions(vcon, after_direct, solve_order, active_by_id, single_z3_parts,
                                    vargen_parts);
  } else {
    vargen_parts = std::move(after_direct);
  }
  SingleSolverZ3Outcome single_z3_out =
      SolveSingleSolverZ3Partitions(vcon, single_z3_parts, active_rng, prof_ptr);
  if (!single_z3_out.sat) {
    sim::SolveOutcome p1_out;
    p1_out.sat = false;
    p1_out.unsat_cores = std::move(single_z3_out.unsat_cores);
    p1_out.diagnostic = fmt::format("UNSAT in dynamic array size phase under {}", backend_name_);
    return std::make_pair(std::map<std::string, size_t>{}, std::move(p1_out));
  }

  std::optional<crave::VariableGenerator> var_gen;
  std::optional<crave::VariableGenerator> fallback_gen;
  crave::VariableGenerator* active_gen = nullptr;
  bool ok = true;
  if (!vargen_parts.empty()) {
    var_gen.emplace(vcon);
    if (!solve_order.empty()) {
      var_gen->setSolveOrder(solve_order);
    }
    var_gen->reset(vargen_parts);
    if (crv_profile_enabled_ && backend_ == CraveBackend::kZ3) {
      crv_profile_.z3_solvers_built += vargen_parts.size();
    }
    active_gen = &*var_gen;
    const auto z3_t0 = crv_profile_enabled_ ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
    ok = var_gen->solve();
    if (!ok && !solve_order.empty()) {
      // IEEE 1800-2023 §18.5.10: `solve ... before` must never turn a SAT constraint system UNSAT.
      fallback_gen.emplace(vcon);
      fallback_gen->reset(vargen_parts);
      if (crv_profile_enabled_ && backend_ == CraveBackend::kZ3) {
        crv_profile_.z3_solvers_built += vargen_parts.size();
      }
      ok = fallback_gen->solve();
      if (ok) {
        active_gen = &*fallback_gen;
      }
    }
    if (crv_profile_enabled_) {
      crv_profile_.z3_partitions_solved += vargen_parts.size();
      crv_profile_.z3_solve_ns +=
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - z3_t0)
                                    .count());
    }
  }

  sim::SolveOutcome p1_out;
  p1_out.sat = ok;
  if (!p1_out.sat) {
    p1_out.unsat_cores =
        fallback_gen ? fallback_gen->analyseContradiction() : var_gen->analyseContradiction();
    p1_out.diagnostic = fmt::format("UNSAT in dynamic array size phase under {}", backend_name_);
    return std::make_pair(std::map<std::string, size_t>{}, std::move(p1_out));
  }

  std::map<std::string, size_t> solved_sizes;
  for (const auto& [aname, svi] : size_vars) {
    if (const auto dit = direct_out.assignments.find(svi.id); dit != direct_out.assignments.end()) {
      solved_sizes[aname] = static_cast<size_t>(dit->second.ToU64().value_or(0u));
      continue;
    }
    if (const auto sit = single_z3_out.assignments.find(svi.id);
        sit != single_z3_out.assignments.end()) {
      solved_sizes[aname] = static_cast<size_t>(sit->second.ToU64().value_or(0u));
      continue;
    }
    std::string bits;
    if (active_gen != nullptr && active_gen->read(svi.id, bits)) {
      const Logic4 lv = DecodeCraveBits(bits, 32u, true, active_rng);
      solved_sizes[aname] = static_cast<size_t>(lv.ToU64().value_or(0u));
    } else {
      solved_sizes[aname] = 0u;
    }
  }
  return std::make_pair(std::move(solved_sizes), std::move(p1_out));
}

Result<sim::SolveOutcome> SvppCraveSolver::SolveFixedSizesOnce(
    const sim::SolveRequest& req, const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::map<std::string, size_t>& size_overrides, std::mt19937& active_rng,
    bool record_unsat, bool refine_unsat, bool consume_randc,
    const std::unordered_set<std::string>* skip_wide_randc_excl) {
  auto finish_unsat = [&](sim::SolveOutcome& out) -> sim::SolveOutcome {
    out.sat = false;
    if (refine_unsat) {
      auto check_fixed_sat = [&](const std::unordered_set<std::string>& active_names) -> bool {
        std::vector<const ir::ConstraintBlockIR*> sub;
        sub.reserve(blocks.size());
        for (const ir::ConstraintBlockIR* b : blocks) {
          if (b != nullptr && active_names.contains(b->name)) {
            sub.push_back(b);
          }
        }
        std::mt19937 probe_rng(seed_);
        crave::ScopedRngGuard probe_guard(&probe_rng);
        auto r = SolveFixedSizesOnce(req, fields, sub, size_overrides, probe_rng,
                                     /*record_unsat=*/false, /*refine_unsat=*/false,
                                     /*consume_randc=*/false, /*skip_wide_randc_excl=*/nullptr);
        return r.has_value() && r->sat;
      };
      RefineUnsatOutcome(out, backend_name_, fields, blocks, req, check_fixed_sat);
    } else {
      RefineUnsatOutcome(out, backend_name_, fields, blocks, req, {});
    }
    if (record_unsat) {
      unsat_history_.push_back(out);
    }
    return out;
  };

  // Build an isolated per-solve VariableContainer + Context + ConstraintManager.
  crave::VariableContainer vcon;
  crave::Context ctx(&vcon);
  crave::ConstraintManager cm;
  crave::SolveOrder solve_order;

  std::unordered_map<std::string, VarInfo> vars;
  std::unordered_map<std::string, size_t> array_sizes;
  std::unordered_map<std::string, std::vector<std::string>> array_elem_names;
  std::vector<std::pair<std::string, VarInfo>> active_rand_scalars;
  std::vector<std::pair<std::string, std::vector<VarInfo>>> active_rand_arrays;
  int next_local_cid = 1;

  auto allocate_var = [&](const std::string& name, uint32_t width, bool is_signed, bool is_rand,
                          bool is_randc) -> Result<VarInfo> {
    const uint32_t w = std::max<uint32_t>(1u, width);
    int vid = -1;
    const bool use_crave_randc = is_randc && (w <= crave::randc_max_bitsize);
    if (use_crave_randc) {
      const ObjectRandcKey rkey{.obj_raw = req.object_id.raw, .field_name = name};
      const auto rit = randc_var_ids_.find(rkey);
      if (rit != randc_var_ids_.end()) {
        vid = rit->second;
      } else {
        vid = crave::new_var_id();
        randc_var_ids_.emplace(rkey, vid);
        crave::set_randc(vid, true);
      }
    } else {
      vid = crave::new_var_id();
    }
    crave::NodePtr node = ctx.new_var(static_cast<unsigned>(vid), w, is_signed);
    VarInfo vi{
        .id = vid,
        .width = w,
        .is_signed = is_signed,
        .is_rand = is_rand,
        .is_randc = use_crave_randc,
        .node = node,
    };
    vars.emplace(name, vi);
    return vi;
  };

  // Register declared fields (scalars and arrays), deduplicating derived-shadowed fields.
  const std::vector<const ir::RandFieldDecl*> dedup_fields = DeduplicateFields(fields);
  const std::unordered_set<std::string> referenced_names =
      CollectReferencedFieldNames(blocks, fields);
  for (const ir::RandFieldDecl* fp : dedup_fields) {
    const ir::RandFieldDecl& f = *fp;
    if (!f.is_array) {
      continue;
    }
    size_t arr_len = f.fixed_array_size;
    const auto ait = req.array_values.find(f.name);
    if (const auto soit = size_overrides.find(f.name); soit != size_overrides.end()) {
      arr_len = soit->second;
    } else if (ait != req.array_values.end() && !ait->second.empty()) {
      arr_len = ait->second.size();
    }
    array_sizes[f.name] = arr_len;
  }
  FastUniqueArrayPlan fast_unique = PlanFastUniqueArrays(req, dedup_fields, blocks, array_sizes);
  if (fast_unique.unsat) {
    sim::SolveOutcome unsat_out;
    unsat_out.unsat_cores = std::move(fast_unique.unsat_cores);
    return finish_unsat(unsat_out);
  }

  std::vector<UnconstrainedRandScalar> unconstrained_rand_scalars;
  std::vector<UnconstrainedRandScalar> unconstrained_wide_randc;
  std::vector<UnconstrainedRandArray> unconstrained_rand_arrays;
  std::unordered_set<std::string> emitted_names;
  for (const ir::RandFieldDecl* fp : dedup_fields) {
    const ir::RandFieldDecl& f = *fp;
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    const uint32_t eff_w = std::max<uint32_t>(1u, f.width);
    const bool is_randc = consume_randc && effective_rand && (f.qual == ir::RandQualifier::kRandc);
    const bool is_wide_randc = is_randc && (eff_w > crave::randc_max_bitsize);
    const bool is_referenced = referenced_names.contains(f.name);

    if (f.is_array) {
      const size_t arr_len = array_sizes[f.name];
      const auto ait = req.array_values.find(f.name);
      if (fast_unique.arrays.contains(f.name)) {
        continue;
      }
      if (!is_referenced) {
        if (effective_rand) {
          unconstrained_rand_arrays.push_back(UnconstrainedRandArray{
              .name = f.name,
              .length = arr_len,
              .elem_width = std::max<uint32_t>(1u, f.elem_width),
              .elem_signed = f.elem_signed,
          });
        }
        continue;
      }
      std::vector<VarInfo> elem_vars;
      std::vector<std::string> elem_names;
      elem_vars.reserve(arr_len);
      elem_names.reserve(arr_len);
      for (size_t idx = 0; idx < arr_len; ++idx) {
        const std::string ename = ArrayElemKey(f.name, idx);
        elem_names.push_back(ename);
        SVPP_ASSIGN_OR_RETURN(
            VarInfo evi, allocate_var(ename, f.elem_width, f.elem_signed, effective_rand, false));
        if (!effective_rand) {
          Logic4 cur = Logic4::Zero(f.elem_width, f.elem_signed);
          if (ait != req.array_values.end() && idx < ait->second.size()) {
            cur = ait->second[idx];
          }
          crave::FixWidthVisitor fwv;
          crave::NodePtr pin(new crave::EqualOpr(evi.node, MakeCraveConstant(cur)));
          const int cid = next_local_cid++;
          const std::string cname = fmt::format("$pin_{}", ename);
          emitted_names.insert(cname);
          cm.makeConstraint(cname, cid, fwv.fixWidth(*pin), &ctx, false, false);
        } else {
          // Ensure unconstrained random array elements appear in a partition.
          crave::FixWidthVisitor fwv;
          crave::NodePtr taut(new crave::EqualOpr(evi.node, evi.node));
          const int cid = next_local_cid++;
          const std::string cname = fmt::format("$var_{}", ename);
          emitted_names.insert(cname);
          cm.makeConstraint(cname, cid, fwv.fixWidth(*taut), &ctx, false, false);
        }
        elem_vars.push_back(std::move(evi));
      }
      array_elem_names.emplace(f.name, std::move(elem_names));
      if (effective_rand) {
        active_rand_arrays.emplace_back(f.name, std::move(elem_vars));
      }
    } else if (effective_rand) {
      if (!is_referenced && (f.qual != ir::RandQualifier::kRandc || is_wide_randc)) {
        if (is_wide_randc) {
          unconstrained_wide_randc.push_back(UnconstrainedRandScalar{
              .name = f.name,
              .width = eff_w,
              .is_signed = f.is_signed,
          });
        } else {
          unconstrained_rand_scalars.push_back(UnconstrainedRandScalar{
              .name = f.name,
              .width = eff_w,
              .is_signed = f.is_signed,
          });
        }
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(VarInfo vi, allocate_var(f.name, f.width, f.is_signed, true, is_randc));
      // Anchor constrained/randc vars with `v == v` so CRAVE's partitioner always includes them.
      crave::FixWidthVisitor fwv;
      crave::NodePtr taut(new crave::EqualOpr(vi.node, vi.node));
      const int cid = next_local_cid++;
      const std::string cname = fmt::format("$var_{}", f.name);
      emitted_names.insert(cname);
      cm.makeConstraint(cname, cid, fwv.fixWidth(*taut), &ctx, false, false);
      if (is_wide_randc &&
          (skip_wide_randc_excl == nullptr || !skip_wide_randc_excl->contains(f.name))) {
        const ObjectRandcKey rkey{.obj_raw = req.object_id.raw, .field_name = f.name};
        if (const auto hit = wide_randc_history_.find(rkey);
            hit != wide_randc_history_.end() && !hit->second.empty()) {
          EmitWideRandcExclusions(ctx, cm, emitted_names, next_local_cid, f.name, vi, hit->second);
        }
      }
      active_rand_scalars.emplace_back(f.name, std::move(vi));
    }
  }

  auto draw_unconstrained = [&](sim::SolveOutcome& out) {
    for (const UnconstrainedRandScalar& us : unconstrained_rand_scalars) {
      out.assignments.emplace(us.name, DrawRandomLogic4(us.width, us.is_signed, active_rng));
    }
    for (const UnconstrainedRandScalar& uw : unconstrained_wide_randc) {
      const ObjectRandcKey rkey{.obj_raw = req.object_id.raw, .field_name = uw.name};
      const auto hit = wide_randc_history_.find(rkey);
      static const std::vector<Logic4> kEmptyHist;
      const auto& hist = (hit != wide_randc_history_.end()) ? hit->second : kEmptyHist;
      out.assignments.emplace(
          uw.name, SampleUnconstrainedWideRandc(uw.width, uw.is_signed, hist, active_rng));
    }
    for (const UnconstrainedRandArray& ua : unconstrained_rand_arrays) {
      std::vector<Logic4> elems;
      elems.reserve(ua.length);
      for (size_t idx = 0u; idx < ua.length; ++idx) {
        elems.push_back(DrawRandomLogic4(ua.elem_width, ua.elem_signed, active_rng));
      }
      out.array_assignments.emplace(ua.name, std::move(elems));
    }
    SampleFastUniqueArrays(fast_unique, active_rng, out.array_assignments);
  };

  bool has_any_constraint_items = false;
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr) {
      continue;
    }
    for (const ir::ConstraintItem& item : blk->items) {
      if (!fast_unique.absorbed_items.contains(&item)) {
        has_any_constraint_items = true;
        break;
      }
    }
    if (has_any_constraint_items) {
      break;
    }
  }
  if (active_rand_scalars.empty() && active_rand_arrays.empty() && !has_any_constraint_items) {
    sim::SolveOutcome outcome;
    outcome.sat = true;
    draw_unconstrained(outcome);
    return outcome;
  }

  LowerContext lc{
      .req = req,
      .vcon = vcon,
      .ctx = ctx,
      .cm = cm,
      .solve_order = solve_order,
      .vars = vars,
      .array_sizes = array_sizes,
      .array_elem_names = array_elem_names,
      .absorbed_items = &fast_unique.absorbed_items,
      .emitted_constraint_names = std::move(emitted_names),
      .next_local_cid = next_local_cid,
  };

  for (const ir::ConstraintBlockIR* blk : blocks) {
    lc.item_seq = 0;
    for (const ir::ConstraintItem& item : blk->items) {
      SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, blk->name, item, crave::NodePtr(), blk->is_soft));
    }
  }

  // Partition constraints & extract zero-Z3 direct partitions + single-solver Z3 partitions.
  const auto build_t0 = crv_profile_enabled_ ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
  crave::ConstraintPartitioner partitioner;
  partitioner.mergeConstraints(cm);
  partitioner.partition(&vcon);

  std::unordered_map<int, VarInfo> active_by_id;
  active_by_id.reserve(active_rand_scalars.size() + active_rand_arrays.size() * 4u);
  for (const auto& [fname, vi] : active_rand_scalars) {
    (void)fname;
    active_by_id.emplace(vi.id, vi);
  }
  for (const auto& [aname, elems] : active_rand_arrays) {
    (void)aname;
    for (const VarInfo& evi : elems) {
      active_by_id.emplace(evi.id, evi);
    }
  }

  std::vector<DirectSamplePartition> direct_parts;
  std::vector<crave::ConstraintPartition> after_direct;
  ExtractDirectSamplePartitions(vcon, partitioner.getPartitions(), solve_order, active_by_id,
                                direct_parts, after_direct);
  std::vector<SingleSolverZ3Partition> single_z3_parts;
  std::vector<crave::ConstraintPartition> vargen_parts;
  if (backend_ == CraveBackend::kZ3) {
    ExtractSingleSolverZ3Partitions(vcon, after_direct, solve_order, active_by_id, single_z3_parts,
                                    vargen_parts);
  } else {
    vargen_parts = std::move(after_direct);
  }
  if (crv_profile_enabled_) {
    crv_profile_.build_ns +=
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - build_t0)
                                  .count());
  }

  CrvProfileStats* prof_ptr = crv_profile_enabled_ ? &crv_profile_ : nullptr;
  sim::SolveOutcome outcome;
  DirectSampleOutcome direct_out = SolveDirectSamplePartitions(direct_parts, active_rng, prof_ptr);
  if (!direct_out.sat) {
    outcome.unsat_cores = std::move(direct_out.unsat_cores);
    return finish_unsat(outcome);
  }
  SingleSolverZ3Outcome single_z3_out =
      SolveSingleSolverZ3Partitions(vcon, single_z3_parts, active_rng, prof_ptr);
  if (!single_z3_out.sat) {
    outcome.unsat_cores = std::move(single_z3_out.unsat_cores);
    return finish_unsat(outcome);
  }

  outcome.inactive_softs = std::move(direct_out.inactive_softs);
  std::unordered_map<int, Logic4> canonical_overrides;
  std::optional<crave::VariableGenerator> var_gen;
  std::optional<crave::VariableGenerator> fallback_gen;
  crave::VariableGenerator* active_gen = nullptr;

  if (!vargen_parts.empty()) {
    var_gen.emplace(vcon);
    if (!solve_order.empty()) {
      var_gen->setSolveOrder(solve_order);
    }
    var_gen->reset(vargen_parts);
    if (crv_profile_enabled_ && backend_ == CraveBackend::kZ3) {
      crv_profile_.z3_solvers_built += vargen_parts.size();
    }

    std::vector<std::tuple<int, bool, crave::RandcState>> saved_randc;
    if (!solve_order.empty()) {
      for (const auto& [fname, vi] : active_rand_scalars) {
        (void)fname;
        if (vi.is_randc) {
          crave::RandcState st;
          const bool active = crave::snapshot_randc_state(vi.id, st);
          saved_randc.emplace_back(vi.id, active, std::move(st));
        }
      }
    }

    active_gen = &*var_gen;
    bool used_solve_order = !solve_order.empty();
    const auto z3_t0 = crv_profile_enabled_ ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
    bool ok = var_gen->solve();
    if (!ok && !solve_order.empty()) {
      // IEEE 1800-2023 §18.5.10: `solve ... before` must never turn a SAT constraint system UNSAT.
      var_gen->undoRandc();
      for (const auto& [vid, active, st] : saved_randc) {
        crave::restore_randc_state(vid, active, st);
      }
      fallback_gen.emplace(vcon);
      fallback_gen->reset(vargen_parts);
      if (crv_profile_enabled_ && backend_ == CraveBackend::kZ3) {
        crv_profile_.z3_solvers_built += vargen_parts.size();
      }
      ok = fallback_gen->solve();
      if (ok) {
        active_gen = &*fallback_gen;
        used_solve_order = false;
      } else {
        fallback_gen->undoRandc();
        for (const auto& [vid, active, st] : saved_randc) {
          crave::restore_randc_state(vid, active, st);
        }
      }
    }
    if (crv_profile_enabled_) {
      crv_profile_.z3_partitions_solved += vargen_parts.size();
      crv_profile_.z3_solve_ns +=
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - z3_t0)
                                    .count());
    }
    if (!ok) {
      outcome.unsat_cores =
          fallback_gen ? fallback_gen->analyseContradiction() : var_gen->analyseContradiction();
      return finish_unsat(outcome);
    }

    std::vector<std::string> vg_inactive = active_gen->getInactiveSofts();
    outcome.inactive_softs.insert(outcome.inactive_softs.end(),
                                  std::make_move_iterator(vg_inactive.begin()),
                                  std::make_move_iterator(vg_inactive.end()));
    if (backend_ == CraveBackend::kZ3) {
      const crave::SolveOrder empty_order;
      canonical_overrides = CanonicalizeMultiVarZ3Partitions(
          vcon, vargen_parts, used_solve_order ? solve_order : empty_order, outcome.inactive_softs,
          active_rand_scalars, active_rand_arrays, *active_gen, active_rng,
          /*warm_solvers=*/nullptr, prof_ptr, &lc.guarded_dist_refs);
    }
  }
  outcome.sat = true;

  auto resolve_var = [&](const VarInfo& vi) -> Logic4 {
    if (const auto dit = direct_out.assignments.find(vi.id); dit != direct_out.assignments.end()) {
      return dit->second;
    }
    if (const auto sit = single_z3_out.assignments.find(vi.id);
        sit != single_z3_out.assignments.end()) {
      return sit->second;
    }
    if (const auto cit = canonical_overrides.find(vi.id); cit != canonical_overrides.end()) {
      return cit->second;
    }
    if (active_gen != nullptr) {
      std::string bits;
      if (active_gen->read(vi.id, bits)) {
        return DecodeCraveBits(bits, vi.width, vi.is_signed, active_rng);
      }
    }
    return DrawRandomLogic4(vi.width, vi.is_signed, active_rng);
  };

  for (const auto& [fname, vi] : active_rand_scalars) {
    outcome.assignments.emplace(fname, resolve_var(vi));
  }
  for (const auto& [aname, elem_vars] : active_rand_arrays) {
    std::vector<Logic4> solved_elems;
    solved_elems.reserve(elem_vars.size());
    for (const VarInfo& evi : elem_vars) {
      solved_elems.push_back(resolve_var(evi));
    }
    outcome.array_assignments.emplace(aname, std::move(solved_elems));
  }
  draw_unconstrained(outcome);

  return outcome;
}

}  // namespace svpp::crave_adapter::detail
