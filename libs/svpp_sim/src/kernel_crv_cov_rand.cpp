// =============================================================================
// kernel_crv_cov_rand.cpp — IEEE 1800-2023 §18.6–18.12 `randomize()` Driver
// =============================================================================

/// @file kernel_crv_cov_rand.cpp
/// @brief Implements `Kernel::Impl::EvalRandomizeExpr` for both
///        `std::randomize(...) [with {...}]` and OOP `obj.randomize() [with {...}]`:
///        `pre_randomize()`/`post_randomize()` hooks (with halt respect and
///        post-hook captured-state evaluation), cycle-guarded nested `rand`
///        sub-object and object-array flattening, associative-array sorted-key
///        snapshot/writeback, solver invocation with per-object RNG seeding,
///        and field/array writeback.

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
#include "kernel_crv_rand_fields.hpp"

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
  // Only bypass the built-in CRAVE solver; custom injected `ConstraintSolver` ports must always
  // observe every `randomize()` invocation.
  const bool allow_fast_bypass = solver.BackendName().starts_with("crave:");
  auto is_halted = [&]() noexcept -> bool {
    return ShouldHaltExecution() || pending_stop.has_value();
  };

  auto eval_captured_state = [&](SolveRequest& dst_req) -> bool {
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
          dst_req.array_values.insert_or_assign(cap_name, std::move(elems));
          continue;
        }
        const EvalVal cv = EvalExpr(design, state, *cap_expr, locals, now, rec_depth + 1);
        if (is_halted()) {
          return false;
        }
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
          const size_t sn = seq->Size();
          elems.reserve(sn);
          for (size_t k = 0u; k < sn; ++k)
            elems.push_back(seq->Get(k).bits.Resize(ew, seq->elem_signed));
          return true;
        };
        auto copy_assoc = [&]() {
          if (const auto* aa = hvl_heap.GetAssocArray(dh); aa != nullptr) {
            elems = SnapshotAssocArrayValues(hvl_heap, dh, aa->elem_width, aa->elem_signed,
                                             cap_name, nullptr);
            return true;
          }
          return false;
        };
        if (kind == ir::HvlKind::kQueue)
          (void)copy_seq(hvl_heap.GetQueue(dh));
        else if (kind == ir::HvlKind::kDynArray)
          (void)copy_seq(hvl_heap.GetDynArray(dh));
        else if (kind == ir::HvlKind::kAssocArray)
          (void)copy_assoc();
        else if (!copy_seq(hvl_heap.GetQueue(dh)) && !copy_seq(hvl_heap.GetDynArray(dh)))
          (void)copy_assoc();
        dst_req.array_values.insert_or_assign(cap_name, std::move(elems));
      } else {
        const EvalVal cv = EvalExpr(design, state, *cap_expr, locals, now, rec_depth + 1);
        if (is_halted()) {
          return false;
        }
        dst_req.state_values.insert_or_assign(cap_name, cv.logic);
      }
    }
    return true;
  };

  SolveRequest req;
  if (re.inline_constraint.has_value()) {
    req.inline_constraints.push_back(*re.inline_constraint);
  }

  // Scope-level `std::randomize(...)` (IEEE 1800-2023 §18.12).
  if (re.is_std_randomize) {
    if (allow_fast_bypass &&
        (!re.inline_constraint.has_value() || re.inline_constraint->items.empty())) {
      const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
      const uint32_t seed = NextProcessSolveSeed(current_proc_);
      FastCrvRng rng(static_cast<uint64_t>(seed) ^ 0xD6E8FEB86659FD93ULL);
      const size_t n =
          std::min({re.std_targets.size(), re.std_target_names.size(), re.std_target_decls.size()});
      const bool has_arr = std::ranges::any_of(
          re.std_target_decls, [](const ir::RandFieldDecl& d) { return d.is_array; });
      if (mut_state_for_calls_ != nullptr) {
        std::vector<Logic4> tmp_locs = locals;
        std::vector<Logic4>& target_locs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
        if (!has_arr) {
          for (size_t i = 0u; i < n; ++i) {
            const ir::IrLvalue& lv = re.std_targets[i];
            const auto* whole_al = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
            if (lv.hvl_kind != ir::HvlKind::kNone || lv.is_real ||
                (whole_al != nullptr && whole_al->indices.empty())) {
              continue;
            }
            const ir::RandFieldDecl& decl = re.std_target_decls[i];
            Logic4 v = (lv.enum_id.has_value() && *lv.enum_id < design.enums.size() &&
                        !design.enums[*lv.enum_id].members.empty())
                           ? DrawFastRandomEnum(design.enums[*lv.enum_id], decl.width,
                                                decl.is_signed, rng)
                           : DrawFastRandomLogic4(decl.width, decl.is_signed, rng);
            CommitBlockingLvalue(design, *mut_state_for_calls_, lv, v, target_locs, now,
                                 current_proc_);
            if (is_halted()) {
              return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
            }
          }
        } else {
          SnapshotStdRandArrays(design, state, re, locals, now, rec_depth, req);
          if (is_halted()) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
          }
          const SolveOutcome fast_out = BuildFastStdRandOutcome(design, re, req, rng);
          WritebackStdRandTargets(design, *mut_state_for_calls_, re, fast_out, target_locs, now,
                                  rec_depth);
          if (is_halted()) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
          }
        }
      }
      if (profiler_enabled) {
        RecordConstraintProfile(
            "std::randomize", true,
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - t0)
                                      .count()));
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
    }
    if (!eval_captured_state(req)) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    req.class_id = ClassId::Invalid();
    req.object_id = ObjectId::Invalid();
    req.adhoc_fields = re.std_target_decls;
    req.rng_seed = NextProcessSolveSeed(current_proc_);
    SnapshotStdRandArrays(design, state, re, locals, now, rec_depth, req);
    AssocKeyMap std_sparse_assoc;
    const size_t nt =
        std::min({re.std_targets.size(), re.std_target_names.size(), re.std_target_decls.size()});
    for (size_t i = 0u; i < nt; ++i) {
      if (!re.std_target_decls[i].is_array ||
          re.std_targets[i].hvl_kind != ir::HvlKind::kAssocArray) {
        continue;
      }
      uint32_t dh = 0u;
      const ir::IrLvalue& lv = re.std_targets[i];
      if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target); ll != nullptr) {
        if (active_ref_bindings_ != nullptr && ll->slot < active_ref_bindings_->size() &&
            (*active_ref_bindings_)[ll->slot].has_value()) {
          const EvalVal rv =
              ReadRefBinding(design, state, *(*active_ref_bindings_)[ll->slot], now, rec_depth + 1);
          dh = static_cast<uint32_t>(rv.logic.ToU64().value_or(0));
        } else if (ll->slot < locals.size()) {
          dh = static_cast<uint32_t>(locals[ll->slot].ToU64().value_or(0));
        }
      } else if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target);
                 sl != nullptr && sl->signal.IsValid()) {
        if (const auto sv = ReadEffectiveSignal(state, sl->signal); sv.has_value()) {
          dh = static_cast<uint32_t>(sv->ToU64().value_or(0));
        }
      } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
                 ofl != nullptr && ofl->obj_expr != nullptr) {
        const EvalVal ov = EvalExpr(design, state, *ofl->obj_expr, locals, now, rec_depth + 1);
        if (is_halted()) {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
        const ObjectId oid(static_cast<uint32_t>(ov.logic.ToU64().value_or(0)));
        if (const auto* obj = hvl_heap.GetObject(oid);
            obj != nullptr && obj->class_id.IsValid() &&
            obj->class_id.Index() < design.classes.size()) {
          const auto& cdef = design.classes[obj->class_id.Index()];
          if (const auto fit = cdef.field_index.find(ofl->field_name);
              fit != cdef.field_index.end() && fit->second < obj->fields.size()) {
            dh = obj->fields[fit->second].AsHandle();
          }
        }
      }
      RecordAssocHandleSparseKeys(hvl_heap, dh, re.std_target_names[i], std_sparse_assoc);
    }
    if (!std_sparse_assoc.empty()) {
      for (ir::ConstraintBlockIR& blk : req.inline_constraints) {
        blk = RewriteSparseAssocConstraintBlock(blk, std_sparse_assoc);
      }
    }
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
  if (is_halted()) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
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
  auto invoke_hook = [&](ObjectId target_oid, const ir::SimClassDef& def,
                         std::string_view hook_name) -> bool {
    const auto mit = def.vtable.find(std::string(hook_name));
    if (mit == def.vtable.end()) {
      return true;
    }
    const ObjectId saved = current_this_;
    current_this_ = target_oid;
    ir::FuncCallIrExpr hook_call;
    hook_call.subprogram_id = mit->second;
    (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
    current_this_ = saved;
    return !is_halted();
  };

  // 1. Invoke `pre_randomize()` hook BEFORE captured-state evaluation & domain snapshotting
  //    (IEEE 1800-2023 §18.6.1). Respect `$finish` / `$stop` / `$fatal` / runtime errors.
  if (!invoke_hook(oid, cdef, "pre_randomize")) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  obj = hvl_heap.GetObject(oid);
  if (obj == nullptr) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // 2. Collect nested `rand` sub-objects & invoke nested `pre_randomize()` hooks.
  std::unordered_set<std::string> only_set;
  if (!re.check_only && !re.only_fields.empty()) {
    only_set.insert(re.only_fields.begin(), re.only_fields.end());
  }
  auto is_shadowed_field = [](const ir::SimClassDef& def, const ir::ClassFieldMeta& fm,
                              size_t idx) noexcept {
    return IsCrvShadowedField(def, fm, idx);
  };

  std::vector<NestedRandObj> nested_objs;
  AssocKeyMap sparse_assoc_keys;
  CrvSubObjRefSet sub_refs;
  CollectClassEnabledConstraintSubObjRefs(design, cid, *obj, "", sub_refs);
  if (re.inline_constraint.has_value()) CollectCrvConstraintSubObjRefs(*re.inline_constraint, "", sub_refs);
  bool has_non_null_handle = false;
  for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (is_shadowed_field(cdef, fm, i)) {
      continue;
    }
    if (((fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid()) ||
         IsCrvObjArrayField(fm)) &&
        obj->fields[i].AsHandle() != 0u) {
      has_non_null_handle = true;
      break;
    }
  }

  if (has_non_null_handle) {
    std::unordered_set<uint32_t> visited;
    visited.insert(oid.raw);
    auto collect_nested = [&](auto& self, ObjectId parent_oid, const std::string& parent_prefix,
                              bool parent_active_rand, bool is_root) -> void {
      if (is_halted()) {
        return;
      }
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
        if (is_shadowed_field(pcdef, fm, i)) {
          continue;
        }
        const bool scalar_obj = (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid());
        const bool array_obj = IsCrvObjArrayField(fm);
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
          if (const uint32_t sub_raw = pobj->fields[i].AsHandle(); sub_raw != 0u) {
            children.push_back(ChildHandle{ObjectId(sub_raw), field_prefix, handle_active_rand});
          }
        } else {
          const uint32_t ah = pobj->fields[i].AsHandle();
          const bool multi_fixed = IsCrvMultiFixedDims(fm);
          if (fm.hvl_kind == ir::HvlKind::kAssocArray) {
            if (const auto* aa = hvl_heap.GetAssocArray(ah); aa != nullptr) {
              RecordAssocHandleSparseKeys(hvl_heap, ah, field_prefix, sparse_assoc_keys);
              size_t idx = 0u;
              auto add_map = [&](const auto& m) {
                for (const auto& [k, ev] : m) {
                  (void)k;
                  if (const uint32_t sub_raw = ev.AsHandle(); sub_raw != 0u) {
                    children.push_back(ChildHandle{
                        ObjectId(sub_raw), fmt::format("{}__elem_{}", field_prefix, idx),
                        handle_active_rand});
                  }
                  ++idx;
                }
              };
              if (aa->key_is_string) {
                add_map(aa->str_map);
              } else {
                add_map(aa->int_map);
              }
            }
          } else if (multi_fixed) {
            auto walk_objs = [&](auto& self_w, uint32_t cur_h, size_t dim_idx,
                                 size_t base_idx) -> void {
              const auto* da = hvl_heap.GetDynArray(cur_h);
              if (da == nullptr || dim_idx >= fm.unpacked_dims.size()) {
                return;
              }
              const size_t dim_sz = fm.unpacked_dims[dim_idx].fixed_size;
              const size_t limit = std::min<size_t>(da->Size(), dim_sz);
              if (dim_idx + 1u == fm.unpacked_dims.size()) {
                for (size_t k = 0u; k < limit; ++k) {
                  if (const uint32_t sub_raw = da->GetHandle(k); sub_raw != 0u) {
                    children.push_back(ChildHandle{
                        ObjectId(sub_raw),
                        fmt::format("{}__elem_{}", field_prefix, base_idx * dim_sz + k),
                        handle_active_rand});
                  }
                }
              } else {
                for (size_t k = 0u; k < limit; ++k) {
                  self_w(self_w, da->GetHandle(k), dim_idx + 1u, base_idx * dim_sz + k);
                }
              }
            };
            walk_objs(walk_objs, ah, 0u, 0u);
          } else if (fm.hvl_kind == ir::HvlKind::kQueue) {
            if (const auto* q = hvl_heap.GetQueue(ah); q != nullptr) {
              for (size_t idx = 0; idx < q->Size(); ++idx) {
                if (const uint32_t sub_raw = q->GetHandle(idx); sub_raw != 0u) {
                  children.push_back(ChildHandle{
                      ObjectId(sub_raw), fmt::format("{}__elem_{}", field_prefix, idx),
                      handle_active_rand});
                }
              }
            }
          } else if (const auto* da = hvl_heap.GetDynArray(ah); da != nullptr) {
            for (size_t idx = 0; idx < da->Size(); ++idx) {
              if (const uint32_t sub_raw = da->GetHandle(idx); sub_raw != 0u) {
                children.push_back(ChildHandle{
                    ObjectId(sub_raw), fmt::format("{}__elem_{}", field_prefix, idx),
                    handle_active_rand});
              }
            }
          }
        }
      }

      for (const ChildHandle& ch : children) {
        if (is_halted()) continue;
        auto* sobj = hvl_heap.GetObject(ch.sub_oid);
        if (sobj == nullptr || !sobj->class_id.IsValid() ||
            sobj->class_id.Index() >= design.classes.size()) {
          continue;
        }
        const bool child_active_rand = ch.active_rand && !sobj->rand_mode_disabled;
        if (!child_active_rand && !sub_refs.IsReferenced(ch.sub_prefix)) continue;
        if (!visited.insert(ch.sub_oid.raw).second) continue;
        const ClassId sub_cid = sobj->class_id;
        const ir::SimClassDef& scdef = design.classes[sub_cid.Index()];
        if (child_active_rand) {
          if (!invoke_hook(ch.sub_oid, scdef, "pre_randomize")) return;
          if ((sobj = hvl_heap.GetObject(ch.sub_oid)) == nullptr) continue;
          CollectClassEnabledConstraintSubObjRefs(design, sub_cid, *sobj, ch.sub_prefix, sub_refs);
        }
        nested_objs.push_back(NestedRandObj{ch.sub_oid, sub_cid, ch.sub_prefix, child_active_rand});
        self(self, ch.sub_oid, ch.sub_prefix, child_active_rand, /*is_root=*/false);
      }
    };
    collect_nested(collect_nested, oid, "", /*parent_active_rand=*/true, /*is_root=*/true);
    if (is_halted()) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  // Fast bypass: zero active constraints (and no active `randc` fields) across root & all active
  // nested `rand` sub-objects -> draw directly from deterministic object PRNG without CRAVE/Z3.
  const bool no_inline = !re.inline_constraint.has_value() || re.inline_constraint->items.empty();
  if (allow_fast_bypass && !re.check_only && no_inline &&
      CanFastBypassClassRandomize(design, hvl_heap, oid, cid, only_set, nested_objs)) {
    const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    const uint32_t seed = NextObjectSolveSeed(oid);
    FastRandomizeClassObject(design, hvl_heap, oid, cid, only_set, nested_objs, seed);
    if (!expr_waiters_by_obj_field_.empty()) {
      NotifyObjFieldsChangedAll(oid);
      for (const auto& n : nested_objs) if (n.active_rand) NotifyObjFieldsChangedAll(n.oid);
    }
    if (profiler_enabled)
      RecordConstraintProfile(cdef.name, true,
                              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                        std::chrono::steady_clock::now() - t0)
                                                        .count()));
    if (!invoke_hook(oid, cdef, "post_randomize")) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    for (const NestedRandObj& nested : nested_objs) {
      if (nested.active_rand && nested.cid.IsValid() &&
          nested.cid.Index() < design.classes.size() &&
          !invoke_hook(nested.oid, design.classes[nested.cid.Index()], "post_randomize")) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
  }

  // Constrained fallback: populate solver request for nested sub-objects and root object.
  auto read_sig = [&](SignalId sid) { return ReadEffectiveSignal(state, sid); };
  req.class_id = cid;
  req.object_id = oid;
  req.rng_seed = NextObjectSolveSeed(oid);
  for (const NestedRandObj& nested : nested_objs) {
    const auto* sobj = hvl_heap.GetObject(nested.oid);
    if (sobj == nullptr || !nested.cid.IsValid() || nested.cid.Index() >= design.classes.size() ||
        (!sub_refs.IsReferenced(nested.prefix) &&
         (!nested.active_rand || !ClassHasActiveRandOrConstraint(design, *sobj, nested.cid)))) {
      continue;
    }
    const ir::SimClassDef& scdef = design.classes[nested.cid.Index()];
    for (size_t i = 0; i < scdef.fields.size() && i < sobj->fields.size(); ++i) {
      const ir::ClassFieldMeta& sfm = scdef.fields[i];
      if (is_shadowed_field(scdef, sfm, i) ||
          (sfm.class_id.IsValid() && sfm.hvl_kind == ir::HvlKind::kClassObject)) {
        continue;
      }
      const bool sfm_arr = IsCrvArrayLikeField(sfm);
      const bool sfm_handle_elem = sfm.class_id.IsValid();
      const std::string pfx_name = fmt::format("{}.{}", nested.prefix, sfm.name);
      bool sfm_rand = false;
      if (!sfm_handle_elem && nested.active_rand && !re.check_only &&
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
          .qual = (!sfm_handle_elem && nested.active_rand && !re.check_only)
                      ? sfm.rand_qual
                      : ir::RandQualifier::kNone,
          .is_array = sfm_arr,
          .is_dynamic_array = (sfm.hvl_kind != ir::HvlKind::kAssocArray) &&
                              (sfm.is_dynamic_array ||
                               (sfm.hvl_kind == ir::HvlKind::kQueue && !sfm_handle_elem &&
                                sfm.rand_qual != ir::RandQualifier::kNone)),
          .fixed_array_size = ComputeCrvFlatFixedSize(sfm),
          .elem_width = ew,
          .elem_signed = sfm.elem_signed,
          .loc = SourceLoc::Unknown(),
      });
      if (sfm_arr) {
        req.array_values.insert_or_assign(
            pfx_name, SnapshotCrvArrayField(hvl_heap, sobj->fields[i].AsHandle(), sfm, pfx_name,
                                            &sparse_assoc_keys));
      } else {
        req.state_values.insert_or_assign(
            pfx_name, sobj->fields[i].bits.Resize(sfm.width, sfm.is_signed));
      }
    }
    SnapshotCrvClassStaticFields(design, hvl_heap, nested.cid, nested.prefix, read_sig, req,
                                 &sparse_assoc_keys);
    if (nested.active_rand) {
      for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
        if (cc.class_id != nested.cid) {
          continue;
        }
        for (const ir::ConstraintBlockIR& blk : cc.constraints) {
          bool enabled = blk.enabled_by_default;
          if (const auto mit = sobj->constraint_mode.find(blk.name);
              mit != sobj->constraint_mode.end()) {
            enabled = mit->second;
          }
          if (enabled) {
            req.inline_constraints.push_back(CloneConstraintBlockWithPrefix(blk, nested.prefix));
          }
        }
        break;
      }
    }
  }

  // 3. Evaluate captured state expressions AFTER all `pre_randomize()` hooks have run.
  if (!eval_captured_state(req)) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  obj = hvl_heap.GetObject(oid);
  if (obj == nullptr) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // 4. Snapshot post-`pre_randomize()` root modes, scalar fields, and array/queue/assoc fields.
  for (const auto& [fname, mode] : obj->field_rand_mode) {
    req.field_rand_mode.insert_or_assign(fname, mode);
  }
  req.constraint_mode = obj->constraint_mode;
  if (re.check_only) {
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      req.field_rand_mode.insert_or_assign(fm.name, false);
    }
  } else if (!only_set.empty()) {
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      req.field_rand_mode.insert_or_assign(fm.name, only_set.contains(fm.name));
    }
  }
  for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (is_shadowed_field(cdef, fm, i) ||
        (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid())) {
      continue;
    }
    if (IsCrvArrayLikeField(fm)) {
      req.array_values.insert_or_assign(
          fm.name, SnapshotCrvArrayField(hvl_heap, obj->fields[i].AsHandle(), fm, fm.name,
                                         &sparse_assoc_keys));
    } else {
      req.state_values.insert_or_assign(fm.name,
                                        obj->fields[i].bits.Resize(fm.width, fm.is_signed));
    }
  }
  SnapshotCrvClassStaticFields(design, hvl_heap, cid, "", read_sig, req, &sparse_assoc_keys);

  const ir::ConstraintClassIR* root_ccir = nullptr;
  for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
    if (cc.class_id == cid) {
      root_ccir = &cc;
      break;
    }
  }
  SnapshotReferencedCrvStaticSignals(design, hvl_heap, root_ccir, *obj, read_sig, req,
                                     &sparse_assoc_keys);
  bool promotes_non_rand = false;
  if (!only_set.empty()) {
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      if (only_set.contains(fm.name) && fm.rand_qual == ir::RandQualifier::kNone) {
        promotes_non_rand = true;
        break;
      }
    }
  }
  const bool needs_adhoc_root =
      (root_ccir == nullptr && (!only_set.empty() || re.inline_constraint.has_value())) ||
      (root_ccir != nullptr && (promotes_non_rand || !sparse_assoc_keys.empty()));
  if (needs_adhoc_root) {
    req.class_id = ClassId::Invalid();
    for (size_t fi = 0u; fi < cdef.fields.size(); ++fi) {
      const ir::ClassFieldMeta& fm = cdef.fields[fi];
      if (is_shadowed_field(cdef, fm, fi) ||
          (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid())) {
        continue;
      }
      const bool is_arr_or_q = IsCrvArrayLikeField(fm);
      const uint32_t ew = is_arr_or_q ? std::max<uint32_t>(1u, fm.elem_width) : fm.width;
      const bool is_handle_elem = fm.class_id.IsValid();
      ir::RandQualifier eff_qual = ir::RandQualifier::kNone;
      if (!is_handle_elem && !re.check_only) {
        if (!only_set.empty()) {
          if (only_set.contains(fm.name)) {
            eff_qual = (fm.rand_qual == ir::RandQualifier::kRandc) ? ir::RandQualifier::kRandc
                                                                   : ir::RandQualifier::kRand;
          }
        } else {
          eff_qual = fm.rand_qual;
        }
      }
      req.adhoc_fields.push_back(ir::RandFieldDecl{
          .name = fm.name,
          .field_index = fm.field_index,
          .width = ew,
          .is_signed = is_arr_or_q ? fm.elem_signed : fm.is_signed,
          .qual = eff_qual,
          .is_array = is_arr_or_q,
          .is_dynamic_array = (fm.hvl_kind != ir::HvlKind::kAssocArray) &&
                              (fm.is_dynamic_array ||
                               (fm.hvl_kind == ir::HvlKind::kQueue && !is_handle_elem &&
                                eff_qual != ir::RandQualifier::kNone)),
          .fixed_array_size = ComputeCrvFlatFixedSize(fm),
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
  if (!sparse_assoc_keys.empty()) {
    for (ir::ConstraintBlockIR& blk : req.inline_constraints) {
      blk = RewriteSparseAssocConstraintBlock(blk, sparse_assoc_keys);
    }
  }

  // 5. Call ConstraintSolver::Solve().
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

  // 6. Write solved assignments back to root & active nested sub-objects.
  if (!re.check_only) {
    auto writeback_obj = [&](ObjectId target_oid, ClassId target_cid, std::string_view prefix,
                             const std::unordered_set<std::string>* only_ptr) {
      auto* tobj = hvl_heap.GetObject(target_oid);
      if (tobj == nullptr || !target_cid.IsValid() || target_cid.Index() >= design.classes.size()) {
        return;
      }
      const ir::SimClassDef& tdef = design.classes[target_cid.Index()];
      for (size_t i = 0; i < tdef.fields.size() && i < tobj->fields.size(); ++i) {
        const ir::ClassFieldMeta& fm = tdef.fields[i];
        if (is_shadowed_field(tdef, fm, i) || fm.class_id.IsValid() ||
            !IsFieldActiveForFastBypass(fm, *tobj, only_ptr)) {
          continue;
        }
        const std::string key = prefix.empty() ? fm.name : fmt::format("{}.{}", prefix, fm.name);
        if (IsCrvArrayLikeField(fm)) {
          if (const auto ait = res->array_assignments.find(key);
              ait != res->array_assignments.end()) {
            if (WriteCrvArrayField(hvl_heap, target_oid, i, fm, ait->second))
              NotifyObjFieldChanged(target_oid.raw, static_cast<uint32_t>(i));
            tobj = hvl_heap.GetObject(target_oid);
            if (tobj == nullptr) {
              break;
            }
          }
        } else if (const auto ait = res->assignments.find(key); ait != res->assignments.end()) {
          Logic4 v = ait->second.Resize(fm.width, fm.is_signed);
          if (!fm.four_state) v = v.ToTwoState();
          SetObjFieldAndNotify(target_oid.raw, static_cast<uint32_t>(i),
                               HvlValue::FromLogic(std::move(v)));
        }
      }
    };
    writeback_obj(oid, cid, "", &only_set);
    for (const NestedRandObj& nested : nested_objs) {
      if (nested.active_rand) {
        writeback_obj(nested.oid, nested.cid, nested.prefix, nullptr);
      }
    }
  }

  // 7. Invoke `post_randomize()` hook on root and active nested sub-objects (§18.6.1).
  if (!invoke_hook(oid, cdef, "post_randomize")) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  for (const NestedRandObj& nested : nested_objs) {
    if (nested.active_rand && nested.cid.IsValid() &&
        nested.cid.Index() < design.classes.size() &&
        !invoke_hook(nested.oid, design.classes[nested.cid.Index()], "post_randomize")) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
}

}  // namespace svpp::sim
