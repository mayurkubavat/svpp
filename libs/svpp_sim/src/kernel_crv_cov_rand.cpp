// =============================================================================
// kernel_crv_cov_rand.cpp — IEEE 1800-2023 §18.6–18.12 `randomize()` Driver
// =============================================================================

/// @file kernel_crv_cov_rand.cpp
/// @brief Implements `Kernel::Impl::EvalRandomizeExpr` for both
///        `std::randomize(...) [with {...}]` and OOP `obj.randomize() [with {...}]`:
///        `pre_randomize()`/`post_randomize()` hooks, cycle-guarded nested
///        `rand` sub-object and object-array flattening, solver invocation with
///        per-object RNG seeding, and field/array writeback.

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kernel_crv_cov_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::EvalVal Kernel::Impl::EvalRandomizeExpr(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::RandomizeIrExpr& re,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  if (owner_kernel_ == nullptr || owner_kernel_->solver_ == nullptr) {
    runtime_error = Error::Make(
        ErrorCode::kUnsupportedConstruct,
        "randomize() invoked without a ConstraintSolver attached (disabled in --sim-only mode "
        "or built with SVPP_ENABLE_CRAVE=OFF)",
        re.receiver != nullptr ? re.receiver->loc : SourceLoc::Unknown());
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  ConstraintSolver& solver = *owner_kernel_->solver_;

  SolveRequest req;
  if (re.inline_constraint.has_value()) {
    req.inline_constraints.push_back(*re.inline_constraint);
  }
  for (const auto& [cap_name, cap_expr] : re.captured_state) {
    if (cap_name.starts_with("__cap_arr_")) {
      std::vector<Logic4> elems;
      if (const auto* lr = std::get_if<ir::LocalReadExpr>(&cap_expr->node);
          lr != nullptr && active_ref_bindings_ != nullptr &&
          lr->slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[lr->slot].has_value() &&
          (*active_ref_bindings_)[lr->slot]->fixed_array.IsValid()) {
        const ArrayId aid = (*active_ref_bindings_)[lr->slot]->fixed_array;
        if (aid.Index() >= design.arrays.size()) {
          continue;
        }
        const ir::SimArray& sa = design.arrays[aid.Index()];
        const uint32_t ew = std::max<uint32_t>(1u, sa.elem_width);
        elems.reserve(sa.total_elems);
        for (uint32_t k = 0u; k < sa.total_elems; ++k) {
          elems.push_back(ReadArrayElemWithOverlay(state, aid, k)
                              .value_or(sa.elem_init)
                              .Resize(ew, sa.elem_signed));
        }
        req.array_values.insert_or_assign(cap_name, std::move(elems));
        continue;
      }
      const EvalVal cv = EvalExpr(design, state, *cap_expr, locals, now, rec_depth + 1);
      const uint32_t dh = static_cast<uint32_t>(cv.logic.ToU64().value_or(0));
      const ir::HvlKind kind =
          cap_name.starts_with("__cap_arr_q_")
              ? ir::HvlKind::kQueue
              : (cap_name.starts_with("__cap_arr_d_") || cap_name.starts_with("__cap_arr_f_")
                     ? ir::HvlKind::kDynArray
                     : (cap_name.starts_with("__cap_arr_a_")
                            ? ir::HvlKind::kAssocArray
                            : ResolveReceiverHvlKind(design, cv, *cap_expr)));
      auto copy_seq = [&](const auto* seq) {
        if (seq == nullptr)
          return false;
        const uint32_t ew = std::max<uint32_t>(1u, seq->elem_width);
        elems.reserve(seq->elems.size());
        for (const HvlValue& ev : seq->elems)
          elems.push_back(ev.bits.Resize(ew, seq->elem_signed));
        return true;
      };
      auto copy_assoc = [&]() {
        const auto* aa = hvl_heap.GetAssocArray(dh);
        if (aa == nullptr)
          return false;
        const uint32_t ew = std::max<uint32_t>(1u, aa->elem_width);
        auto add_map = [&](const auto& m) {
          elems.reserve(m.size());
          for (const auto& [k, ev] : m) {
            (void)k;
            elems.push_back(ev.bits.Resize(ew, aa->elem_signed));
          }
        };
        if (aa->key_is_string)
          add_map(aa->str_map);
        else
          add_map(aa->int_map);
        return true;
      };
      if (kind == ir::HvlKind::kQueue)
        (void)copy_seq(hvl_heap.GetQueue(dh));
      else if (kind == ir::HvlKind::kDynArray)
        (void)copy_seq(hvl_heap.GetDynArray(dh));
      else if (kind == ir::HvlKind::kAssocArray)
        (void)copy_assoc();
      else if (!copy_seq(hvl_heap.GetQueue(dh)) && !copy_seq(hvl_heap.GetDynArray(dh)))
        (void)copy_assoc();
      req.array_values.insert_or_assign(cap_name, std::move(elems));
      continue;
    }
    const EvalVal cv = EvalExpr(design, state, *cap_expr, locals, now, rec_depth + 1);
    req.state_values.insert_or_assign(cap_name, cv.logic);
  }

  // Scope-level `std::randomize(...)` (IEEE 1800-2023 §18.12).
  if (re.is_std_randomize) {
    req.class_id = ClassId::Invalid();
    req.object_id = ObjectId::Invalid();
    req.adhoc_fields = re.std_target_decls;
    req.rng_seed = NextProcessSolveSeed(current_proc_);
    SnapshotStdRandArrays(design, state, re, locals, now, rec_depth, req);
    const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    auto res = solver.Solve(req);
    if (profiler_enabled) {
      RecordConstraintProfile(
          "std::randomize", res.has_value() && res->sat,
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count()));
    }
    if (!res.has_value()) {
      runtime_error = std::move(res).error();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (!res->sat) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (mut_state_for_calls_ != nullptr) {
      std::vector<Logic4> tmp_locs = locals;
      std::vector<Logic4>& target_locs =
          (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
      WritebackStdRandTargets(design, *mut_state_for_calls_, re, *res, target_locs, now, rec_depth);
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
  }

  // Class object `obj.randomize() [with { ... }]` (IEEE 1800-2023 §18.6).
  const EvalVal rv = EvalExpr(design, state, *re.receiver, locals, now, rec_depth + 1);
  const auto raw_h = static_cast<uint32_t>(rv.logic.ToU64().value_or(0));
  const ObjectId oid(raw_h);
  auto* obj = hvl_heap.GetObject(oid);
  if (obj == nullptr || !obj->class_id.IsValid() ||
      obj->class_id.Index() >= design.classes.size()) {
    runtime_error = Error::Make(ErrorCode::kRuntime, "null object dereference in randomize()",
                                re.receiver->loc);
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  const ClassId cid = obj->class_id;
  const ir::SimClassDef& cdef = design.classes[cid.Index()];

  // 1. Invoke `pre_randomize()` hook if defined on class or base class (IEEE §18.6.1).
  if (const auto mit = cdef.vtable.find("pre_randomize"); mit != cdef.vtable.end()) {
    const ObjectId saved = current_this_;
    current_this_ = oid;
    ir::FuncCallIrExpr hook_call;
    hook_call.subprogram_id = mit->second;
    (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
    current_this_ = saved;
    obj = hvl_heap.GetObject(oid);
    if (obj == nullptr) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  // 2. Snapshot current field values, array values, and mode maps into SolveRequest.
  req.class_id = cid;
  req.object_id = oid;
  req.rng_seed = NextObjectSolveSeed(oid);
  req.field_rand_mode = obj->field_rand_mode;
  req.constraint_mode = obj->constraint_mode;
  std::unordered_set<std::string> only_set;
  if (re.check_only) {
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      req.field_rand_mode.insert_or_assign(fm.name, false);
    }
  } else if (!re.only_fields.empty()) {
    only_set.insert(re.only_fields.begin(), re.only_fields.end());
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      req.field_rand_mode.insert_or_assign(fm.name, only_set.contains(fm.name));
    }
  }

  // IEEE 1800-2023 §18.11: support inline `randomize(field_list)` on non-`rand` fields and
  // `randomize() with { ... }` on classes with no `rand` fields (unregistered in
  // `design.constraint_classes`) by synthesizing root `adhoc_fields` + active class constraints.
  const ir::ConstraintClassIR* root_ccir = nullptr;
  for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
    if (cc.class_id == cid) {
      root_ccir = &cc;
      break;
    }
  }
  bool promotes_non_rand = false;
  if (!only_set.empty()) {
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      if (only_set.contains(fm.name) && fm.rand_qual == ir::RandQualifier::kNone) {
        promotes_non_rand = true;
        break;
      }
    }
  }
  auto flat_fixed_size = [](const ir::ClassFieldMeta& fm) noexcept -> uint32_t {
    uint32_t sz = fm.fixed_array_size;
    if (fm.unpacked_dims.size() >= 2u && !fm.is_dynamic_array) {
      uint64_t prod = 1u;
      bool all_fixed = true;
      for (const auto& ud : fm.unpacked_dims) {
        all_fixed &= (ud.kind == ir::HvlKind::kDynArray && ud.fixed_size > 0u);
        prod = all_fixed ? std::min<uint64_t>(prod * ud.fixed_size, 65536u) : 0u;
      }
      if (all_fixed && prod > 0u)
        sz = static_cast<uint32_t>(prod);
    }
    return sz;
  };
  auto snapshot_array_field = [&](uint32_t dh,
                                  const ir::ClassFieldMeta& fm) -> std::vector<Logic4> {
    std::vector<Logic4> elems;
    const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
    const bool multi_fixed =
        fm.unpacked_dims.size() >= 2u && std::ranges::all_of(fm.unpacked_dims, [](const auto& d) {
          return d.kind == ir::HvlKind::kDynArray && d.fixed_size > 0u;
        });
    if (multi_fixed) {
      auto read_nested = [&](auto& self, uint32_t cur_h, size_t dim_idx) -> void {
        const auto* da = hvl_heap.GetDynArray(cur_h);
        if (da == nullptr)
          return;
        if (dim_idx + 1u == fm.unpacked_dims.size()) {
          for (const HvlValue& ev : da->elems)
            elems.push_back(ev.bits.Resize(ew, fm.elem_signed));
        } else {
          for (const HvlValue& ev : da->elems)
            self(self, ev.AsHandle(), dim_idx + 1u);
        }
      };
      read_nested(read_nested, dh, 0u);
    } else if (const auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
      elems.reserve(da->elems.size());
      for (const HvlValue& ev : da->elems)
        elems.push_back(ev.bits.Resize(ew, fm.elem_signed));
    } else if (const auto* q = hvl_heap.GetQueue(dh); q != nullptr) {
      elems.reserve(q->elems.size());
      for (const HvlValue& ev : q->elems)
        elems.push_back(ev.bits.Resize(ew, fm.elem_signed));
    }
    return elems;
  };

  const bool needs_adhoc_root =
      (root_ccir == nullptr && (!only_set.empty() || re.inline_constraint.has_value())) ||
      (root_ccir != nullptr && promotes_non_rand);
  auto is_shadowed_field = [](const ir::SimClassDef& def, const ir::ClassFieldMeta& fm,
                              size_t idx) noexcept {
    const auto fit = def.field_index.find(fm.name);
    return fit != def.field_index.end() && fit->second != idx;
  };
  if (needs_adhoc_root) {
    req.class_id = ClassId::Invalid();
    for (size_t fi = 0u; fi < cdef.fields.size(); ++fi) {
      const ir::ClassFieldMeta& fm = cdef.fields[fi];
      if (is_shadowed_field(cdef, fm, fi))
        continue;
      if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid()) {
        continue;
      }
      const bool is_arr_or_q = fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
                               fm.hvl_kind == ir::HvlKind::kDynArray;
      const uint32_t ew = is_arr_or_q ? std::max<uint32_t>(1u, fm.elem_width) : fm.width;
      const bool is_handle_elem = fm.class_id.IsValid();
      ir::RandQualifier eff_qual = ir::RandQualifier::kNone;
      if (!is_handle_elem && !re.check_only && only_set.contains(fm.name)) {
        eff_qual = (fm.rand_qual == ir::RandQualifier::kRandc) ? ir::RandQualifier::kRandc
                                                               : ir::RandQualifier::kRand;
      }
      req.adhoc_fields.push_back(ir::RandFieldDecl{
          .name = fm.name,
          .field_index = fm.field_index,
          .width = ew,
          .is_signed = is_arr_or_q ? fm.elem_signed : fm.is_signed,
          .qual = eff_qual,
          .is_array = is_arr_or_q,
          .is_dynamic_array =
              fm.is_dynamic_array || (fm.hvl_kind == ir::HvlKind::kQueue && !is_handle_elem &&
                                      eff_qual != ir::RandQualifier::kNone),
          .fixed_array_size = flat_fixed_size(fm),
          .elem_width = ew,
          .elem_signed = fm.elem_signed,
          .loc = SourceLoc::Unknown(),
      });
    }
    if (root_ccir != nullptr) {
      std::vector<ir::ConstraintBlockIR> enabled_class_blks;
      for (const ir::ConstraintBlockIR& blk : root_ccir->constraints) {
        bool enabled = blk.enabled_by_default;
        if (const auto mit = obj->constraint_mode.find(blk.name);
            mit != obj->constraint_mode.end()) {
          enabled = mit->second;
        }
        if (enabled) {
          enabled_class_blks.push_back(blk);
        }
      }
      req.inline_constraints.insert(req.inline_constraints.begin(),
                                    std::make_move_iterator(enabled_class_blks.begin()),
                                    std::make_move_iterator(enabled_class_blks.end()));
    }
  }

  // Fast path check: only walk nested class handles if at least one handle field is non-null.
  struct NestedRandObj {
    ObjectId oid = ObjectId::Invalid();
    ClassId cid = ClassId::Invalid();
    std::string prefix;
    bool active_rand = false;
  };
  auto is_obj_array_field = [](const ir::ClassFieldMeta& fm) noexcept {
    return fm.class_id.IsValid() && (fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
                                     fm.hvl_kind == ir::HvlKind::kQueue);
  };
  auto is_arr_or_q_field = [](const ir::ClassFieldMeta& fm) noexcept {
    return fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
           fm.hvl_kind == ir::HvlKind::kQueue;
  };
  std::vector<NestedRandObj> nested_objs;
  bool has_non_null_handle = false;
  for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (is_shadowed_field(cdef, fm, i))
      continue;
    if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid() &&
        obj->fields[i].AsHandle() != 0u) {
      has_non_null_handle = true;
      break;
    }
    if (is_obj_array_field(fm) && obj->fields[i].AsHandle() != 0u) {
      has_non_null_handle = true;
      break;
    }
  }

  if (has_non_null_handle) {
    std::unordered_set<uint32_t> visited;
    visited.insert(oid.raw);
    auto collect_nested = [&](auto& self, ObjectId parent_oid, const std::string& parent_prefix,
                              bool parent_active_rand, bool is_root) -> void {
      const auto* pobj = hvl_heap.GetObject(parent_oid);
      if (pobj == nullptr || !pobj->class_id.IsValid() ||
          pobj->class_id.Index() >= design.classes.size()) {
        return;
      }
      const ir::SimClassDef& pcdef = design.classes[pobj->class_id.Index()];
      struct ChildHandle {
        ObjectId sub_oid = ObjectId::Invalid();
        std::string sub_prefix;
        bool active_rand = false;
      };
      std::vector<ChildHandle> children;
      for (size_t i = 0; i < pcdef.fields.size() && i < pobj->fields.size(); ++i) {
        const ir::ClassFieldMeta& fm = pcdef.fields[i];
        if (is_shadowed_field(pcdef, fm, i))
          continue;
        const bool scalar_obj = (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid());
        const bool array_obj = is_obj_array_field(fm);
        if (!scalar_obj && !array_obj) {
          continue;
        }
        bool handle_active_rand = false;
        if (is_root && !only_set.empty()) {
          handle_active_rand = only_set.contains(fm.name);
        } else if (parent_active_rand && fm.rand_qual != ir::RandQualifier::kNone) {
          handle_active_rand = true;
          if (const auto mit = pobj->field_rand_mode.find(fm.name);
              mit != pobj->field_rand_mode.end() && !mit->second) {
            handle_active_rand = false;
          }
        }
        const std::string field_prefix =
            parent_prefix.empty() ? fm.name : fmt::format("{}.{}", parent_prefix, fm.name);
        if (scalar_obj) {
          const uint32_t sub_raw = pobj->fields[i].AsHandle();
          if (sub_raw == 0u) {
            continue;
          }
          children.push_back(ChildHandle{
              .sub_oid = ObjectId(sub_raw),
              .sub_prefix = field_prefix,
              .active_rand = handle_active_rand,
          });
        } else {
          const uint32_t ah = pobj->fields[i].AsHandle();
          const bool multi_fixed = fm.unpacked_dims.size() >= 2u &&
                                   std::ranges::all_of(fm.unpacked_dims, [](const auto& d) {
                                     return d.kind == ir::HvlKind::kDynArray && d.fixed_size > 0u;
                                   });
          if (multi_fixed) {
            auto walk_objs = [&](auto& self_w, uint32_t cur_h, size_t dim_idx,
                                 size_t base_idx) -> void {
              const auto* da = hvl_heap.GetDynArray(cur_h);
              if (da == nullptr || dim_idx >= fm.unpacked_dims.size()) {
                return;
              }
              const size_t dim_sz = fm.unpacked_dims[dim_idx].fixed_size;
              const size_t limit = std::min<size_t>(da->elems.size(), dim_sz);
              if (dim_idx + 1u == fm.unpacked_dims.size()) {
                for (size_t k = 0u; k < limit; ++k) {
                  const uint32_t sub_raw = da->elems[k].AsHandle();
                  if (sub_raw != 0u) {
                    children.push_back(ChildHandle{
                        .sub_oid = ObjectId(sub_raw),
                        .sub_prefix =
                            fmt::format("{}__elem_{}", field_prefix, base_idx * dim_sz + k),
                        .active_rand = handle_active_rand,
                    });
                  }
                }
              } else {
                for (size_t k = 0u; k < limit; ++k) {
                  self_w(self_w, da->elems[k].AsHandle(), dim_idx + 1u, base_idx * dim_sz + k);
                }
              }
            };
            walk_objs(walk_objs, ah, 0u, 0u);
          } else if (const auto* da = hvl_heap.GetDynArray(ah); da != nullptr) {
            for (size_t idx = 0; idx < da->elems.size(); ++idx) {
              const uint32_t sub_raw = da->elems[idx].AsHandle();
              if (sub_raw == 0u) {
                continue;
              }
              children.push_back(ChildHandle{
                  .sub_oid = ObjectId(sub_raw),
                  .sub_prefix = fmt::format("{}__elem_{}", field_prefix, idx),
                  .active_rand = handle_active_rand,
              });
            }
          } else if (const auto* q = hvl_heap.GetQueue(ah); q != nullptr) {
            for (size_t idx = 0; idx < q->elems.size(); ++idx) {
              const uint32_t sub_raw = q->elems[idx].AsHandle();
              if (sub_raw == 0u) {
                continue;
              }
              children.push_back(ChildHandle{
                  .sub_oid = ObjectId(sub_raw),
                  .sub_prefix = fmt::format("{}__elem_{}", field_prefix, idx),
                  .active_rand = handle_active_rand,
              });
            }
          }
        }
      }

      for (const ChildHandle& ch : children) {
        if (!visited.insert(ch.sub_oid.raw).second) {
          continue;  // Cycle guard
        }
        auto* sobj = hvl_heap.GetObject(ch.sub_oid);
        if (sobj == nullptr || !sobj->class_id.IsValid() ||
            sobj->class_id.Index() >= design.classes.size()) {
          continue;
        }
        const bool child_active_rand = ch.active_rand && !sobj->rand_mode_disabled;
        const ClassId sub_cid = sobj->class_id;
        const ir::SimClassDef& scdef = design.classes[sub_cid.Index()];

        // IEEE 1800-2023 §18.6.1: invoke `pre_randomize()` on active nested rand sub-objects.
        if (child_active_rand) {
          if (const auto mit = scdef.vtable.find("pre_randomize"); mit != scdef.vtable.end()) {
            const ObjectId saved = current_this_;
            current_this_ = ch.sub_oid;
            ir::FuncCallIrExpr hook_call;
            hook_call.subprogram_id = mit->second;
            (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
            current_this_ = saved;
            sobj = hvl_heap.GetObject(ch.sub_oid);
            if (sobj == nullptr) {
              continue;
            }
          }
        }

        nested_objs.push_back(NestedRandObj{
            .oid = ch.sub_oid,
            .cid = sub_cid,
            .prefix = ch.sub_prefix,
            .active_rand = child_active_rand,
        });

        for (size_t i = 0; i < scdef.fields.size() && i < sobj->fields.size(); ++i) {
          const ir::ClassFieldMeta& sfm = scdef.fields[i];
          if (is_shadowed_field(scdef, sfm, i))
            continue;
          if (sfm.class_id.IsValid() && sfm.hvl_kind == ir::HvlKind::kClassObject) {
            continue;
          }
          const bool sfm_arr = is_arr_or_q_field(sfm);
          const bool sfm_handle_elem = sfm.class_id.IsValid();
          const std::string pfx_name = fmt::format("{}.{}", ch.sub_prefix, sfm.name);
          bool sfm_rand = false;
          if (!sfm_handle_elem && child_active_rand && !re.check_only &&
              sfm.rand_qual != ir::RandQualifier::kNone) {
            sfm_rand = true;
            if (const auto mit = sobj->field_rand_mode.find(sfm.name);
                mit != sobj->field_rand_mode.end() && !mit->second) {
              sfm_rand = false;
            }
          }
          req.field_rand_mode.insert_or_assign(pfx_name, sfm_rand);
          const uint32_t ew = sfm_arr ? std::max<uint32_t>(1u, sfm.elem_width) : sfm.width;
          req.adhoc_fields.push_back(ir::RandFieldDecl{
              .name = pfx_name,
              .field_index = sfm.field_index,
              .width = ew,
              .is_signed = sfm_arr ? sfm.elem_signed : sfm.is_signed,
              .qual = (!sfm_handle_elem && child_active_rand && !re.check_only)
                          ? sfm.rand_qual
                          : ir::RandQualifier::kNone,
              .is_array = sfm_arr,
              .is_dynamic_array = sfm.is_dynamic_array ||
                                  (sfm.hvl_kind == ir::HvlKind::kQueue && !sfm_handle_elem &&
                                   sfm.rand_qual != ir::RandQualifier::kNone),
              .fixed_array_size = flat_fixed_size(sfm),
              .elem_width = ew,
              .elem_signed = sfm.elem_signed,
              .loc = SourceLoc::Unknown(),
          });
          if (sfm_arr) {
            req.array_values.insert_or_assign(
                pfx_name, snapshot_array_field(sobj->fields[i].AsHandle(), sfm));
          } else {
            req.state_values.insert_or_assign(
                pfx_name, sobj->fields[i].bits.Resize(sfm.width, sfm.is_signed));
          }
        }

        if (child_active_rand) {
          for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
            if (cc.class_id != sub_cid) {
              continue;
            }
            for (const ir::ConstraintBlockIR& blk : cc.constraints) {
              bool enabled = blk.enabled_by_default;
              if (const auto mit = sobj->constraint_mode.find(blk.name);
                  mit != sobj->constraint_mode.end()) {
                enabled = mit->second;
              }
              if (enabled) {
                req.inline_constraints.push_back(
                    CloneConstraintBlockWithPrefix(blk, ch.sub_prefix));
              }
            }
            break;
          }
        }

        self(self, ch.sub_oid, ch.sub_prefix, child_active_rand, /*is_root=*/false);
      }
    };
    collect_nested(collect_nested, oid, "", /*parent_active_rand=*/true, /*is_root=*/true);
    obj = hvl_heap.GetObject(oid);
    if (obj == nullptr) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (is_shadowed_field(cdef, fm, i) ||
        (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid())) {
      continue;
    }
    if (fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
        fm.hvl_kind == ir::HvlKind::kDynArray) {
      req.array_values.insert_or_assign(fm.name,
                                        snapshot_array_field(obj->fields[i].AsHandle(), fm));
    } else {
      req.state_values.insert_or_assign(fm.name,
                                        obj->fields[i].bits.Resize(fm.width, fm.is_signed));
    }
  }

  // 3. Call ConstraintSolver::Solve().
  const auto t0 =
      profiler_enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  auto res = solver.Solve(req);
  if (profiler_enabled) {
    RecordConstraintProfile(
        cdef.name, res.has_value() && res->sat,
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count()));
  }
  if (!res.has_value()) {
    runtime_error = std::move(res).error();
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (!res->sat) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  auto write_array_field = [&](ObjectId target_oid, size_t field_idx, const ir::ClassFieldMeta& fm,
                               const std::vector<Logic4>& vals) {
    auto* target_obj = hvl_heap.GetObject(target_oid);
    if (target_obj == nullptr || field_idx >= target_obj->fields.size()) {
      return;
    }
    const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
    uint32_t dh = target_obj->fields[field_idx].AsHandle();
    const bool multi_fixed =
        fm.unpacked_dims.size() >= 2u && std::ranges::all_of(fm.unpacked_dims, [](const auto& d) {
          return d.kind == ir::HvlKind::kDynArray && d.fixed_size > 0u;
        });
    if (multi_fixed) {
      size_t cursor = 0u;
      auto write_nested = [&](auto& self, uint32_t cur_h, size_t dim_idx) -> void {
        auto* da = hvl_heap.GetDynArray(cur_h);
        if (da == nullptr)
          return;
        if (dim_idx + 1u == fm.unpacked_dims.size()) {
          for (HvlValue& ev : da->elems) {
            if (cursor >= vals.size())
              return;
            ev = HvlValue::FromLogic(vals[cursor++].Resize(ew, fm.elem_signed).ToTwoState());
          }
        } else {
          for (const HvlValue& ev : da->elems) {
            self(self, ev.AsHandle(), dim_idx + 1u);
          }
        }
      };
      write_nested(write_nested, dh, 0u);
      return;
    }
    if (fm.hvl_kind == ir::HvlKind::kQueue) {
      if (dh == 0u) {
        dh = hvl_heap.AllocQueue(ew, fm.elem_signed, false, fm.queue_capacity);
        target_obj = hvl_heap.GetObject(target_oid);
        if (target_obj == nullptr) {
          return;
        }
        target_obj->fields[field_idx] = HvlValue::FromHandle(dh);
      }
      if (auto* q = hvl_heap.GetQueue(dh); q != nullptr) {
        q->elems.clear();
        for (const Logic4& ev : vals) {
          q->elems.push_back(HvlValue::FromLogic(ev.Resize(ew, fm.elem_signed).ToTwoState()));
        }
      }
    } else {
      if (dh == 0u) {
        dh = hvl_heap.AllocDynArray(ew, fm.elem_signed, false);
        target_obj = hvl_heap.GetObject(target_oid);
        if (target_obj == nullptr) {
          return;
        }
        target_obj->fields[field_idx] = HvlValue::FromHandle(dh);
      }
      if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
        da->elems.clear();
        da->elems.reserve(vals.size());
        for (const Logic4& ev : vals) {
          da->elems.push_back(HvlValue::FromLogic(ev.Resize(ew, fm.elem_signed).ToTwoState()));
        }
      }
    }
  };

  // 4. Write solved assignments back to object fields (respecting rand_mode / randomize(args)).
  obj = hvl_heap.GetObject(oid);
  if (obj != nullptr && !re.check_only) {
    for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
      const ir::ClassFieldMeta& fm = cdef.fields[i];
      if (is_shadowed_field(cdef, fm, i) || fm.class_id.IsValid()) {
        // IEEE 1800-2023 §18.4: Randomization shall never overwrite an object handle or shadowed
        // base field.
        continue;
      }
      if (!only_set.empty()) {
        if (!only_set.contains(fm.name)) {
          continue;
        }
      } else {
        if (fm.rand_qual == ir::RandQualifier::kNone) {
          continue;
        }
        if (const auto mit = obj->field_rand_mode.find(fm.name);
            mit != obj->field_rand_mode.end() && !mit->second) {
          continue;
        }
      }
      if (is_arr_or_q_field(fm)) {
        if (const auto ait = res->array_assignments.find(fm.name);
            ait != res->array_assignments.end()) {
          write_array_field(oid, i, fm, ait->second);
          obj = hvl_heap.GetObject(oid);
          if (obj == nullptr) {
            break;
          }
        }
      } else if (const auto ait = res->assignments.find(fm.name); ait != res->assignments.end()) {
        Logic4 v = ait->second.Resize(fm.width, fm.is_signed);
        if (!fm.four_state) {
          v = v.ToTwoState();
        }
        obj->fields[i] = HvlValue::FromLogic(std::move(v));
      }
    }

    // Write solved prefixed assignments back to each active nested sub-object.
    for (const NestedRandObj& nested : nested_objs) {
      if (!nested.active_rand) {
        continue;
      }
      auto* sobj = hvl_heap.GetObject(nested.oid);
      if (sobj == nullptr || !nested.cid.IsValid() || nested.cid.Index() >= design.classes.size()) {
        continue;
      }
      const ir::SimClassDef& scdef = design.classes[nested.cid.Index()];
      for (size_t i = 0; i < scdef.fields.size() && i < sobj->fields.size(); ++i) {
        const ir::ClassFieldMeta& sfm = scdef.fields[i];
        if (is_shadowed_field(scdef, sfm, i) || sfm.class_id.IsValid() ||
            sfm.rand_qual == ir::RandQualifier::kNone) {
          continue;
        }
        if (const auto mit = sobj->field_rand_mode.find(sfm.name);
            mit != sobj->field_rand_mode.end() && !mit->second) {
          continue;
        }
        const std::string pfx_name = fmt::format("{}.{}", nested.prefix, sfm.name);
        if (is_arr_or_q_field(sfm)) {
          if (const auto ait = res->array_assignments.find(pfx_name);
              ait != res->array_assignments.end()) {
            write_array_field(nested.oid, i, sfm, ait->second);
            sobj = hvl_heap.GetObject(nested.oid);
            if (sobj == nullptr) {
              break;
            }
          }
        } else if (const auto ait = res->assignments.find(pfx_name);
                   ait != res->assignments.end()) {
          Logic4 v = ait->second.Resize(sfm.width, sfm.is_signed);
          if (!sfm.four_state) {
            v = v.ToTwoState();
          }
          sobj->fields[i] = HvlValue::FromLogic(std::move(v));
        }
      }
    }
  }

  // 5. Invoke `post_randomize()` hook if defined on root and active nested sub-objects (§18.6.1).
  if (const auto mit = cdef.vtable.find("post_randomize"); mit != cdef.vtable.end()) {
    const ObjectId saved = current_this_;
    current_this_ = oid;
    ir::FuncCallIrExpr hook_call;
    hook_call.subprogram_id = mit->second;
    (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
    current_this_ = saved;
  }
  for (const NestedRandObj& nested : nested_objs) {
    if (!nested.active_rand || !nested.cid.IsValid() ||
        nested.cid.Index() >= design.classes.size()) {
      continue;
    }
    const ir::SimClassDef& scdef = design.classes[nested.cid.Index()];
    if (const auto mit = scdef.vtable.find("post_randomize"); mit != scdef.vtable.end()) {
      const ObjectId saved = current_this_;
      current_this_ = nested.oid;
      ir::FuncCallIrExpr hook_call;
      hook_call.subprogram_id = mit->second;
      (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
      current_this_ = saved;
    }
  }

  return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
}

}  // namespace svpp::sim
