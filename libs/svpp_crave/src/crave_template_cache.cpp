// =============================================================================
// crave_template_cache.cpp — Per-`class_id` Lowered CRAVE Constraint Template Cache
// =============================================================================
//
// Architectural invariants:
//   * Caller (`SvppCraveSolver::SolveImpl`) holds `detail::CraveGlobalMutex()`,
//     configures `crave::ScopedSolverBackendGuard`, `crave::set_sv_signedness(true)`,
//     and enters `crave::ScopedRngGuard` before invoking `TrySolveWithTemplateCache`.
//   * Templates are keyed by `(class_id, object_id_if_randc, field_rand_mask,
//     constraint_mode_mask, array_sizes)`. Any non-rand scalar state variable
//     (`<= 64` bits) is bound via `StateVarRefExpr` (`vcon.read_references`) and
//     refreshed from `req.state_values` before every solve so stale state values
//     are NEVER baked into cached constraints.
//   * Requests containing non-rand arrays, `> 64`-bit state variables, or
//     state-dependent `dist` bounds/weights automatically fall back to the
//     uncached path without polluting the cache.
// =============================================================================

/// @file crave_template_cache.cpp
/// @brief Reusable per-`class_id` CRAVE constraint template cache and state-var rebinding.

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <crave/backend/Randc.hpp>
#include <crave/backend/SolveOrder.hpp>
#include <crave/backend/VariableGenerator.hpp>
#include <crave/ir/ConstraintManager.hpp>
#include <crave/ir/ConstraintPartitioner.hpp>
#include <crave/ir/Context.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/VariableContainer.hpp>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

void SvppCraveSolver::InvalidateClassTemplates(uint32_t class_id_raw) {
  for (auto it = template_cache_.begin(); it != template_cache_.end();) {
    if (it->first.class_id_raw == class_id_raw) {
      it = template_cache_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = uncacheable_keys_.begin(); it != uncacheable_keys_.end();) {
    if (it->class_id_raw == class_id_raw) {
      it = uncacheable_keys_.erase(it);
    } else {
      ++it;
    }
  }
}

void SvppCraveSolver::InvalidateObjectTemplates(uint32_t object_id_raw) {
  for (auto it = template_cache_.begin(); it != template_cache_.end();) {
    if (it->first.has_randc && it->first.object_id_raw == object_id_raw) {
      it = template_cache_.erase(it);
    } else {
      ++it;
    }
  }
}

void SvppCraveSolver::ClearAllTemplates() {
  template_cache_.clear();
  uncacheable_keys_.clear();
}

Result<std::optional<sim::SolveOutcome>> SvppCraveSolver::TrySolveWithTemplateCache(
    const sim::SolveRequest& req, const ir::ConstraintClassIR& cls,
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks, std::mt19937& active_rng,
    bool record_unsat, bool refine_unsat) {
  // 1. Deduplicate fields (derived overrides base) and build structural cache key.
  std::unordered_map<std::string_view, size_t> last_field_idx;
  last_field_idx.reserve(fields.size());
  for (size_t i = 0u; i < fields.size(); ++i) {
    last_field_idx[fields[i].name] = i;
  }
  std::vector<const ir::RandFieldDecl*> dedup_fields;
  dedup_fields.reserve(last_field_idx.size());
  for (size_t i = 0u; i < fields.size(); ++i) {
    if (last_field_idx[fields[i].name] == i) {
      dedup_fields.push_back(&fields[i]);
    }
  }

  const std::unordered_set<std::string> referenced_names =
      CollectReferencedFieldNames(blocks, fields);

  TemplateCacheKey key;
  key.class_id_raw = cls.class_id.raw;
  key.field_rand_mask.reserve(dedup_fields.size());
  bool has_active_randc = false;
  std::unordered_set<std::string_view> active_rand_array_names;
  std::unordered_map<std::string, size_t> active_rand_array_sizes;

  for (const ir::RandFieldDecl* fp : dedup_fields) {
    const ir::RandFieldDecl& f = *fp;
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    key.field_rand_mask.push_back(effective_rand);
    if (f.is_array) {
      if (!effective_rand) {
        if (referenced_names.contains(f.name)) {
          // Referenced non-rand arrays pin per-element state values -> fall back to uncached.
          return std::optional<sim::SolveOutcome>{};
        }
        continue;
      }
      active_rand_array_names.insert(f.name);
      size_t arr_len = f.fixed_array_size;
      if (const auto ait = req.array_values.find(f.name);
          ait != req.array_values.end() && !ait->second.empty()) {
        arr_len = ait->second.size();
      }
      key.array_sizes.push_back(arr_len);
      active_rand_array_sizes.emplace(f.name, arr_len);
    } else if (effective_rand && f.qual == ir::RandQualifier::kRandc) {
      if (std::max<uint32_t>(1u, f.width) > crave::randc_max_bitsize) {
        // Wide `randc` (`> 16` bits) uses dynamic per-solve history exclusions -> bypass cache.
        return std::optional<sim::SolveOutcome>{};
      }
      has_active_randc = true;
    }
  }
  if (HasLargeUniqueArrayCandidate(blocks, active_rand_array_sizes)) {
    // Large `unique` arrays (`>= kFastUniqueArrayThreshold`) use the $O(N)$ distinct sampler.
    return std::optional<sim::SolveOutcome>{};
  }
  for (const auto& [arr_name, _] : req.array_values) {
    if (!active_rand_array_names.contains(arr_name) && referenced_names.contains(arr_name)) {
      // Referenced external / non-field array values can vary across calls -> bypass cache.
      return std::optional<sim::SolveOutcome>{};
    }
  }
  key.has_randc = has_active_randc;
  key.object_id_raw = has_active_randc ? req.object_id.raw : 0u;

  key.constraint_mode_mask.reserve(cls.constraints.size());
  for (const ir::ConstraintBlockIR& blk : cls.constraints) {
    bool enabled = blk.enabled_by_default;
    if (const auto mit = req.constraint_mode.find(blk.name); mit != req.constraint_mode.end()) {
      enabled = mit->second;
    }
    key.constraint_mode_mask.push_back(enabled);
  }

  if (uncacheable_keys_.contains(key)) {
    return std::optional<sim::SolveOutcome>{};
  }

  // 2. Lookup or build the lowered & partitioned CRAVE template.
  ClassSolveTemplate* tmpl = nullptr;
  if (const auto tit = template_cache_.find(key); tit != template_cache_.end()) {
    tmpl = tit->second.get();
    if (crv_profile_enabled_) {
      ++crv_profile_.template_hits;
    }
  } else {
    if (crv_profile_enabled_) {
      ++crv_profile_.template_misses;
    }
    const auto build_t0 = crv_profile_enabled_ ? std::chrono::steady_clock::now()
                                               : std::chrono::steady_clock::time_point{};
    auto built = std::make_unique<ClassSolveTemplate>();
    built->vcon = std::make_unique<crave::VariableContainer>();
    built->ctx = std::make_unique<crave::Context>(built->vcon.get());
    built->cm = std::make_unique<crave::ConstraintManager>();

    std::unordered_map<std::string, VarInfo> vars;
    std::unordered_map<std::string, size_t> array_sizes;
    std::unordered_map<std::string, std::vector<std::string>> array_elem_names;
    int next_local_cid = 1;

    auto allocate_var = [&](const std::string& name, uint32_t width, bool is_signed, bool is_rand,
                            bool is_randc) -> Result<VarInfo> {
      const uint32_t w = std::max<uint32_t>(1u, width);
      int vid = -1;
      if (is_randc) {
        if (w > crave::randc_max_bitsize) {
          return std::unexpected(Error::Make(
              ErrorCode::kRuntime,
              fmt::format("randc variable '{}' width {} exceeds CRAVE/IEEE limit ({} bits)", name,
                          w, crave::randc_max_bitsize)));
        }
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
      crave::NodePtr node = built->ctx->new_var(static_cast<unsigned>(vid), w, is_signed);
      VarInfo vi{
          .id = vid,
          .width = w,
          .is_signed = is_signed,
          .is_rand = is_rand,
          .is_randc = is_randc,
          .node = node,
      };
      vars.emplace(name, vi);
      return vi;
    };

    size_t arr_cursor = 0u;
    std::unordered_set<std::string> emitted_names;
    for (size_t fi = 0; fi < dedup_fields.size(); ++fi) {
      const ir::RandFieldDecl& f = *dedup_fields[fi];
      const bool effective_rand = key.field_rand_mask[fi];
      const bool is_randc = effective_rand && (f.qual == ir::RandQualifier::kRandc);
      const bool is_referenced = referenced_names.contains(f.name);
      if (f.is_array) {
        if (!effective_rand) {
          continue;
        }
        const size_t arr_len = key.array_sizes[arr_cursor++];
        if (!is_referenced) {
          built->unconstrained_rand_arrays.push_back(UnconstrainedRandArray{
              .name = f.name,
              .length = arr_len,
              .elem_width = std::max<uint32_t>(1u, f.elem_width),
              .elem_signed = f.elem_signed,
          });
          continue;
        }
        array_sizes[f.name] = arr_len;
        std::vector<VarInfo> elem_vars;
        std::vector<std::string> elem_names;
        elem_vars.reserve(arr_len);
        elem_names.reserve(arr_len);
        for (size_t idx = 0; idx < arr_len; ++idx) {
          const std::string ename = ArrayElemKey(f.name, idx);
          elem_names.push_back(ename);
          SVPP_ASSIGN_OR_RETURN(VarInfo evi,
                                allocate_var(ename, f.elem_width, f.elem_signed, true, false));
          crave::FixWidthVisitor fwv;
          crave::NodePtr taut(new crave::EqualOpr(evi.node, evi.node));
          const int cid = next_local_cid++;
          const std::string cname = fmt::format("$var_{}", ename);
          emitted_names.insert(cname);
          built->cm->makeConstraint(cname, cid, fwv.fixWidth(*taut), built->ctx.get(), false,
                                    false);
          elem_vars.push_back(std::move(evi));
        }
        array_elem_names.emplace(f.name, std::move(elem_names));
        built->active_rand_arrays.emplace_back(f.name, std::move(elem_vars));
      } else if (effective_rand) {
        if (!is_randc && !is_referenced) {
          built->unconstrained_rand_scalars.push_back(UnconstrainedRandScalar{
              .name = f.name,
              .width = std::max<uint32_t>(1u, f.width),
              .is_signed = f.is_signed,
          });
          continue;
        }
        SVPP_ASSIGN_OR_RETURN(VarInfo vi,
                              allocate_var(f.name, f.width, f.is_signed, true, is_randc));
        crave::FixWidthVisitor fwv;
        crave::NodePtr taut(new crave::EqualOpr(vi.node, vi.node));
        const int cid = next_local_cid++;
        const std::string cname = fmt::format("$var_{}", f.name);
        emitted_names.insert(cname);
        built->cm->makeConstraint(cname, cid, fwv.fixWidth(*taut), built->ctx.get(), false, false);
        built->active_rand_scalars.emplace_back(f.name, std::move(vi));
      }
    }

    const bool has_any_constraint_items = std::ranges::any_of(
        blocks,
        [](const ir::ConstraintBlockIR* blk) { return blk != nullptr && !blk->items.empty(); });
    if (built->active_rand_scalars.empty() && built->active_rand_arrays.empty() &&
        !has_any_constraint_items) {
      built->trivially_sat = true;
    } else {
      StateRefRegistry state_refs;
      LowerContext lc{
          .req = req,
          .vcon = *built->vcon,
          .ctx = *built->ctx,
          .cm = *built->cm,
          .solve_order = built->solve_order,
          .vars = vars,
          .array_sizes = array_sizes,
          .array_elem_names = array_elem_names,
          .array_size_vars = nullptr,
          .state_refs = &state_refs,
          .emitted_constraint_names = std::move(emitted_names),
          .next_local_cid = next_local_cid,
      };

      for (const ir::ConstraintBlockIR* blk : blocks) {
        lc.item_seq = 0;
        for (const ir::ConstraintItem& item : blk->items) {
          SVPP_RETURN_IF_ERROR(
              EmitConstraintItem(lc, blk->name, item, crave::NodePtr(), blk->is_soft));
          if (state_refs.unsupported) {
            uncacheable_keys_.insert(key);
            return std::optional<sim::SolveOutcome>{};
          }
        }
      }

      if (!built->solve_order.empty()) {
        // CRAVE's `VariableDefaultSolver::solveLevel(0)` caches `first_level_values_` across
        // calls on a reused `VariableGenerator`, which would diverge from fresh/restored RNG draws.
        uncacheable_keys_.insert(key);
        return std::optional<sim::SolveOutcome>{};
      }

      built->state_bindings = std::move(state_refs.bindings);
      built->partitioner = std::make_unique<crave::ConstraintPartitioner>();
      built->partitioner->mergeConstraints(*built->cm);
      built->partitioner->partition(built->vcon.get());

      std::unordered_map<int, VarInfo> active_by_id;
      active_by_id.reserve(built->active_rand_scalars.size() +
                           built->active_rand_arrays.size() * 4u);
      for (const auto& [fname, vi] : built->active_rand_scalars) {
        (void)fname;
        active_by_id.emplace(vi.id, vi);
      }
      for (const auto& [aname, elems] : built->active_rand_arrays) {
        (void)aname;
        for (const VarInfo& evi : elems) {
          active_by_id.emplace(evi.id, evi);
        }
      }

      std::vector<crave::ConstraintPartition> after_direct;
      ExtractDirectSamplePartitions(*built->vcon, built->partitioner->getPartitions(),
                                    built->solve_order, active_by_id, built->direct_partitions,
                                    after_direct);
      if (backend_ == CraveBackend::kZ3) {
        ExtractSingleSolverZ3Partitions(*built->vcon, after_direct, built->solve_order,
                                        active_by_id, built->single_z3_partitions,
                                        built->vargen_partitions);
      } else {
        built->vargen_partitions = std::move(after_direct);
      }

      if (!built->vargen_partitions.empty()) {
        built->var_gen = std::make_unique<crave::VariableGenerator>(*built->vcon);
        built->var_gen->reset(built->vargen_partitions);
        if (backend_ == CraveBackend::kZ3) {
          built->canonical_solvers.resize(built->vargen_partitions.size());
          if (crv_profile_enabled_) {
            crv_profile_.z3_solvers_built += built->vargen_partitions.size();
          }
        }
      }
    }

    if (crv_profile_enabled_) {
      crv_profile_.build_ns +=
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - build_t0)
                                    .count());
    }
    tmpl = built.get();
    template_cache_.emplace(std::move(key), std::move(built));
  }

  auto draw_unconstrained = [&](sim::SolveOutcome& out) {
    for (const UnconstrainedRandScalar& us : tmpl->unconstrained_rand_scalars) {
      out.assignments.emplace(us.name, DrawRandomLogic4(us.width, us.is_signed, active_rng));
    }
    for (const UnconstrainedRandArray& ua : tmpl->unconstrained_rand_arrays) {
      std::vector<Logic4> elems;
      elems.reserve(ua.length);
      for (size_t idx = 0u; idx < ua.length; ++idx) {
        elems.push_back(DrawRandomLogic4(ua.elem_width, ua.elem_signed, active_rng));
      }
      out.array_assignments.emplace(ua.name, std::move(elems));
    }
  };

  if (tmpl->trivially_sat) {
    sim::SolveOutcome outcome;
    outcome.sat = true;
    draw_unconstrained(outcome);
    return std::optional<sim::SolveOutcome>{std::move(outcome)};
  }

  // 3. Rebind fresh non-rand state variable values before EVERY solve.
  for (StateVarBinding& sb : tmpl->state_bindings) {
    if (const auto sit = req.state_values.find(sb.name); sit != req.state_values.end()) {
      sb.ref_expr->SetValue(sit->second);
    } else {
      sb.ref_expr->SetValue(Logic4::Zero(sb.width, sb.is_signed));
    }
  }

  // 4. Solve direct-sampled partitions -> single-solver Z3 partitions -> remaining
  // VariableGenerator.
  CrvProfileStats* prof_ptr = crv_profile_enabled_ ? &crv_profile_ : nullptr;
  auto finish_unsat = [&](sim::SolveOutcome& out) -> std::optional<sim::SolveOutcome> {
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
        auto r = SolveFixedSizes(req, fields, sub, {}, probe_rng, /*record_unsat=*/false,
                                 /*refine_unsat=*/false, /*consume_randc=*/false);
        return r.has_value() && r->sat;
      };
      RefineUnsatOutcome(out, backend_name_, fields, blocks, req, check_fixed_sat);
    } else {
      RefineUnsatOutcome(out, backend_name_, fields, blocks, req, {});
    }
    if (record_unsat) {
      unsat_history_.push_back(out);
    }
    return std::optional<sim::SolveOutcome>{std::move(out)};
  };

  sim::SolveOutcome outcome;
  DirectSampleOutcome direct_out =
      SolveDirectSamplePartitions(tmpl->direct_partitions, active_rng, prof_ptr);
  if (!direct_out.sat) {
    outcome.unsat_cores = std::move(direct_out.unsat_cores);
    return finish_unsat(outcome);
  }

  SingleSolverZ3Outcome single_z3_out =
      SolveSingleSolverZ3Partitions(*tmpl->vcon, tmpl->single_z3_partitions, active_rng, prof_ptr);
  if (!single_z3_out.sat) {
    outcome.unsat_cores = std::move(single_z3_out.unsat_cores);
    return finish_unsat(outcome);
  }

  std::unordered_map<int, Logic4> canonical_overrides;
  outcome.inactive_softs = std::move(direct_out.inactive_softs);
  if (tmpl->var_gen != nullptr) {
    const auto z3_t0 = crv_profile_enabled_ ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
    const bool ok = tmpl->var_gen->solve();
    if (crv_profile_enabled_) {
      crv_profile_.z3_partitions_solved += tmpl->vargen_partitions.size();
      crv_profile_.z3_solve_ns +=
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - z3_t0)
                                    .count());
    }
    if (!ok) {
      outcome.unsat_cores = tmpl->var_gen->analyseContradiction();
      return finish_unsat(outcome);
    }
    std::vector<std::string> vg_inactive = tmpl->var_gen->getInactiveSofts();
    outcome.inactive_softs.insert(outcome.inactive_softs.end(),
                                  std::make_move_iterator(vg_inactive.begin()),
                                  std::make_move_iterator(vg_inactive.end()));
    if (backend_ == CraveBackend::kZ3) {
      canonical_overrides = CanonicalizeMultiVarZ3Partitions(
          *tmpl->vcon, tmpl->vargen_partitions, tmpl->solve_order, outcome.inactive_softs,
          tmpl->active_rand_scalars, tmpl->active_rand_arrays, *tmpl->var_gen, active_rng,
          &tmpl->canonical_solvers, prof_ptr);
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
    if (tmpl->var_gen != nullptr) {
      std::string bits;
      if (tmpl->var_gen->read(vi.id, bits)) {
        return DecodeCraveBits(bits, vi.width, vi.is_signed, active_rng);
      }
    }
    return DrawRandomLogic4(vi.width, vi.is_signed, active_rng);
  };

  for (const auto& [fname, vi] : tmpl->active_rand_scalars) {
    outcome.assignments.emplace(fname, resolve_var(vi));
  }
  for (const auto& [aname, elem_vars] : tmpl->active_rand_arrays) {
    std::vector<Logic4> solved_elems;
    solved_elems.reserve(elem_vars.size());
    for (const VarInfo& evi : elem_vars) {
      solved_elems.push_back(resolve_var(evi));
    }
    outcome.array_assignments.emplace(aname, std::move(solved_elems));
  }
  draw_unconstrained(outcome);

  return std::optional<sim::SolveOutcome>{std::move(outcome)};
}

namespace {

[[nodiscard]] const crave::Constant* AsIntConst64(const crave::NodePtr& n) noexcept {
  if (!n) {
    return nullptr;
  }
  const auto* c = dynamic_cast<const crave::Constant*>(n.get());
  return (c != nullptr && !c->isBool() && c->bitsize() >= 1u && c->bitsize() <= 64u) ? c : nullptr;
}

[[nodiscard]] std::optional<bool> AsConstBoolTruth(const crave::NodePtr& n) noexcept {
  if (!n) {
    return std::nullopt;
  }
  const auto* c = dynamic_cast<const crave::Constant*>(n.get());
  if (c == nullptr || c->bitsize() > 64u) {
    return std::nullopt;
  }
  return c->isBool() ? (c->value() != 0u) : ((c->value() & MaskForWidth(c->bitsize())) != 0u);
}

[[nodiscard]] WideInt128 ConstSignedVal128(const crave::Constant& c) {
  const uint32_t w = c.bitsize();
  const uint64_t m = MaskForWidth(w);
  const uint64_t bits = c.value() & m;
  if (c.sign() && (bits & (uint64_t{1} << (w - 1u))) != 0u) {
    return static_cast<WideInt128>(static_cast<int64_t>(w >= 64u ? bits : (bits | ~m)));
  }
  return static_cast<WideInt128>(bits);
}

[[nodiscard]] bool FitsNonNegSigned(const WideInt128& v, uint32_t w) {
  if (w < 2u || w > 64u) {
    return false;
  }
  return v >= WideInt128{0} && v < (WideInt128{1} << (w - 1u));
}

[[nodiscard]] bool FitsUnsignedWidth(const WideUint128& v, uint32_t w) {
  return (w == 64u) ? (v <= static_cast<WideUint128>(~uint64_t{0}))
                    : (w >= 1u && w < 64u && v < (WideUint128{1} << w));
}

}  // namespace

crave::NodePtr TryFoldBinaryConst(ir::CBinaryOp op, const crave::NodePtr& lhs,
                                  const crave::NodePtr& rhs) {
  if (op == ir::CBinaryOp::kLogAnd || op == ir::CBinaryOp::kLogOr ||
      op == ir::CBinaryOp::kImplies || op == ir::CBinaryOp::kIff) {
    const auto lb = AsConstBoolTruth(lhs);
    const auto rb = AsConstBoolTruth(rhs);
    if (lb.has_value() && rb.has_value()) {
      const bool res = (op == ir::CBinaryOp::kLogAnd)    ? (*lb && *rb)
                       : (op == ir::CBinaryOp::kLogOr)   ? (*lb || *rb)
                       : (op == ir::CBinaryOp::kImplies) ? (!*lb || *rb)
                                                         : (*lb == *rb);
      return {new crave::Constant(res)};
    }
    if (op == ir::CBinaryOp::kLogAnd) {
      if (lb.has_value()) {
        return !*lb ? crave::NodePtr(new crave::Constant(false))
                    : (crave::is_boolean_ir_node(*rhs) ? rhs : crave::NodePtr());
      }
      if (rb.has_value()) {
        return !*rb ? crave::NodePtr(new crave::Constant(false))
                    : (crave::is_boolean_ir_node(*lhs) ? lhs : crave::NodePtr());
      }
    } else if (op == ir::CBinaryOp::kLogOr) {
      if (lb.has_value()) {
        return *lb ? crave::NodePtr(new crave::Constant(true))
                   : (crave::is_boolean_ir_node(*rhs) ? rhs : crave::NodePtr());
      }
      if (rb.has_value()) {
        return *rb ? crave::NodePtr(new crave::Constant(true))
                   : (crave::is_boolean_ir_node(*lhs) ? lhs : crave::NodePtr());
      }
    } else if (op == ir::CBinaryOp::kImplies) {
      if (lb.has_value()) {
        return !*lb ? crave::NodePtr(new crave::Constant(true))
                    : (crave::is_boolean_ir_node(*rhs) ? rhs : crave::NodePtr());
      }
      if (rb.has_value() && *rb) {
        return {new crave::Constant(true)};
      }
    }
    return {};
  }
  const crave::Constant* lc_c = AsIntConst64(lhs);
  const crave::Constant* rc_c = AsIntConst64(rhs);
  if (lc_c == nullptr || rc_c == nullptr) {
    if ((op == ir::CBinaryOp::kEq || op == ir::CBinaryOp::kNeq) &&
        crave::is_boolean_ir_node(*lhs) && crave::is_boolean_ir_node(*rhs)) {
      if (const auto lb = AsConstBoolTruth(lhs), rb = AsConstBoolTruth(rhs);
          lb.has_value() && rb.has_value()) {
        return {new crave::Constant(op == ir::CBinaryOp::kEq ? (*lb == *rb) : (*lb != *rb))};
      }
    }
    return {};
  }
  const uint32_t lw = lc_c->bitsize();
  const uint32_t rw = rc_c->bitsize();
  const uint32_t w = std::max(lw, rw);
  const uint64_t m = MaskForWidth(w);
  const bool bs = lc_c->sign() && rc_c->sign();
  const uint64_t lu = lc_c->value() & MaskForWidth(lw);
  const uint64_t ru = rc_c->value() & MaskForWidth(rw);
  const WideInt128 ls = ConstSignedVal128(*lc_c);
  const WideInt128 rs = ConstSignedVal128(*rc_c);
  switch (op) {
    case ir::CBinaryOp::kEq:
      return {new crave::Constant(bs ? (ls == rs) : (lu == ru))};
    case ir::CBinaryOp::kNeq:
      return {new crave::Constant(bs ? (ls != rs) : (lu != ru))};
    case ir::CBinaryOp::kLt:
      return {new crave::Constant(bs ? (ls < rs) : (lu < ru))};
    case ir::CBinaryOp::kLe:
      return {new crave::Constant(bs ? (ls <= rs) : (lu <= ru))};
    case ir::CBinaryOp::kGt:
      return {new crave::Constant(bs ? (ls > rs) : (lu > ru))};
    case ir::CBinaryOp::kGe:
      return {new crave::Constant(bs ? (ls >= rs) : (lu >= ru))};
    case ir::CBinaryOp::kAdd:
    case ir::CBinaryOp::kSub:
    case ir::CBinaryOp::kMul:
      if (bs) {
        // IEEE 1800-2023 §11.8.2: only fold signed context-determined ops when all operands and
        // results are non-negative (fitting in `w-1` bits) so zero- and sign-extension agree.
        if (ls >= WideInt128{0} && rs >= WideInt128{0}) {
          const WideInt128 r = (op == ir::CBinaryOp::kAdd)   ? (ls + rs)
                               : (op == ir::CBinaryOp::kSub) ? (ls - rs)
                                                             : (ls * rs);
          if (FitsNonNegSigned(r, w)) {
            return {new crave::Constant(WideSignedToU64(r) & m, w, true)};
          }
        }
      } else if (op == ir::CBinaryOp::kSub) {
        if (lu >= ru) {
          return {new crave::Constant(lu - ru, w, false)};
        }
      } else {
        const WideUint128 r = (op == ir::CBinaryOp::kAdd) ? (WideUint128{lu} + WideUint128{ru})
                                                          : (WideUint128{lu} * WideUint128{ru});
        if (FitsUnsignedWidth(r, w)) {
          return {new crave::Constant(static_cast<uint64_t>(r), w, false)};
        }
      }
      return {};
    case ir::CBinaryOp::kDiv:
    case ir::CBinaryOp::kMod:
      if (bs) {
        if (ls >= WideInt128{0} && rs > WideInt128{0}) {
          const WideInt128 r = (op == ir::CBinaryOp::kDiv) ? (ls / rs) : (ls % rs);
          if (FitsNonNegSigned(r, w)) {
            return {new crave::Constant(WideSignedToU64(r) & m, w, true)};
          }
        }
      } else if (ru != 0u) {
        const uint64_t r = (op == ir::CBinaryOp::kDiv) ? (lu / ru) : (lu % ru);
        return {new crave::Constant(r & m, w, false)};
      }
      return {};
    case ir::CBinaryOp::kBitAnd:
    case ir::CBinaryOp::kBitOr:
    case ir::CBinaryOp::kBitXor:
      if (bs) {
        if (w >= 2u && ls >= WideInt128{0} && rs >= WideInt128{0}) {
          const uint64_t r = (op == ir::CBinaryOp::kBitAnd)  ? (lu & ru)
                             : (op == ir::CBinaryOp::kBitOr) ? (lu | ru)
                                                             : (lu ^ ru);
          return {new crave::Constant(r & m, w, true)};
        }
        return {};
      }
      {
        const uint64_t r = (op == ir::CBinaryOp::kBitAnd)  ? (lu & ru)
                           : (op == ir::CBinaryOp::kBitOr) ? (lu | ru)
                                                           : (lu ^ ru);
        return {new crave::Constant(r & m, w, false)};
      }
    case ir::CBinaryOp::kBitXnor:
      // Context-width-sensitive (`~(0 ^ 0) == 1` in extended bits); always keep unfolded for Z3.
      return {};
    case ir::CBinaryOp::kShl:
    case ir::CBinaryOp::kAShl:
      if (ru == 0u) {
        return lhs;
      }
      if (ru < lw) {
        if (!lc_c->sign()) {
          const WideUint128 r = WideUint128{lu} << static_cast<unsigned>(ru);
          if (FitsUnsignedWidth(r, lw)) {
            return {new crave::Constant(static_cast<uint64_t>(r), lw, false)};
          }
        } else if (lw >= 2u && ls >= WideInt128{0}) {
          const WideInt128 r = ls * (WideInt128{1} << static_cast<unsigned>(ru));
          if (FitsNonNegSigned(r, lw)) {
            return {new crave::Constant(WideSignedToU64(r) & MaskForWidth(lw), lw, true)};
          }
        }
      }
      return {};
    case ir::CBinaryOp::kShr:
      return !lc_c->sign() ? crave::NodePtr(new crave::Constant(
                                 ru >= 64u ? 0u : (lu >> static_cast<unsigned>(ru)), lw, false))
                           : crave::NodePtr();
    case ir::CBinaryOp::kAShr:
      if (!lc_c->sign()) {
        return {new crave::Constant(ru >= 64u ? 0u : (lu >> static_cast<unsigned>(ru)), lw, false)};
      }
      if (lw >= 2u && ls >= WideInt128{0}) {
        const uint64_t r = (ru >= 64u) ? 0u : (lu >> static_cast<unsigned>(ru));
        return {new crave::Constant(r & MaskForWidth(lw), lw, true)};
      }
      return {};
    default:
      return {};
  }
}

namespace {

[[nodiscard]] bool ItemHasLargeUnique(
    const ir::ConstraintItem& item,
    const std::unordered_map<std::string, size_t>& rand_array_sizes) {
  auto any_sub = [&](const std::vector<ir::ConstraintItem>& subs) {
    return std::ranges::any_of(
        subs, [&](const ir::ConstraintItem& s) { return ItemHasLargeUnique(s, rand_array_sizes); });
  };
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (t != nullptr) {
              if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node); vr != nullptr) {
                if (const auto it = rand_array_sizes.find(vr->name);
                    it != rand_array_sizes.end() && it->second >= kFastUniqueArrayThreshold) {
                  return true;
                }
              }
            }
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem> ||
                             std::is_same_v<T, ir::ForeachConstraintItem>) {
          return any_sub(node.body);
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          return any_sub(node.then_body) || any_sub(node.else_body);
        }
        return false;
      },
      item.node);
}

}  // namespace

bool HasLargeUniqueArrayCandidate(const std::vector<const ir::ConstraintBlockIR*>& blocks,
                                  const std::unordered_map<std::string, size_t>& rand_array_sizes) {
  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk != nullptr && std::ranges::any_of(blk->items, [&](const ir::ConstraintItem& item) {
          return ItemHasLargeUnique(item, rand_array_sizes);
        })) {
      return true;
    }
  }
  return false;
}

}  // namespace svpp::crave_adapter::detail
