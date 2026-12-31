// =============================================================================
// svpp_sim/src/hvl_gc.cpp — Automatic Cycle-Safe Mark-and-Sweep HVL Heap GC
// =============================================================================

/// @file hvl_gc.cpp
/// @brief Automatic cycle-safe mark-and-sweep garbage collector for `HvlHeap`.
///
/// Traces all reachable HVL handles from deterministic roots (signals, static
/// fields, live process frames & locals, pending/delayed NBA queues, strobe &
/// file-strobe snapshots, deferred assertions, active SVA sequence/property
/// locals & match calls, mailboxes, covergroups, and pinned handles) and
/// reclaims unreachable objects, dynamic containers, and local string pool
/// entries. Runs only at safepoints (`sync_call_depth == 0`) and resets
/// recycled `ObjectId` state on any attached `ConstraintSolver`.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

enum class WorkItemKind : uint8_t {
  kObject,
  kQueue,
  kDynArray,
  kAssocArray,
};

struct WorkItem {
  WorkItemKind kind = WorkItemKind::kObject;
  uint32_t handle = 0;
  bool trace_elem_handles = false;
  bool trace_key_handles = false;
  ir::HvlKind elem_kind = ir::HvlKind::kNone;
  const std::vector<uint32_t>* elem_offs = nullptr;
};

}  // namespace

HvlGcStats Kernel::Impl::CollectGarbageNow() {
  if (owner_kernel_ == nullptr || sync_call_depth > 0u) {
    return hvl_heap.GcStats();
  }
  const auto gc_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
  const ir::SimDesign& design = owner_kernel_->design_;
  const StateBuffer& state = owner_kernel_->state_;

  const size_t n_obj = hvl_heap.Objects().size();
  const size_t n_q = hvl_heap.Queues().size();
  const size_t n_da = hvl_heap.DynArrays().size();
  const size_t n_aa = hvl_heap.AssocArrays().size();

  std::vector<uint8_t> marked_objects(n_obj, 0u);
  std::vector<uint8_t> marked_queues(n_q, 0u);
  std::vector<uint8_t> marked_dyn_arrays(n_da, 0u);
  std::vector<uint8_t> marked_assoc_arrays(n_aa, 0u);
  std::vector<uint8_t> queue_traced_handles(n_q, 0u);
  std::vector<uint8_t> dyn_traced_handles(n_da, 0u);
  std::vector<uint8_t> assoc_traced_handles(n_aa, 0u);
  std::vector<uint8_t> assoc_traced_keys(n_aa, 0u);
  std::vector<const std::vector<uint32_t>*> queue_traced_offs(n_q, nullptr);
  std::vector<const std::vector<uint32_t>*> dyn_traced_offs(n_da, nullptr);
  std::vector<const std::vector<uint32_t>*> assoc_traced_offs(n_aa, nullptr);
  std::vector<std::tuple<WorkItemKind, uint32_t, const std::vector<uint32_t>*>> extra_traced_offs;
  std::unordered_set<uint64_t> marked_strings;

  std::vector<WorkItem> worklist;
  worklist.reserve(64u);

  auto record_traced_offs = [&](WorkItemKind kind, uint32_t handle,
                                std::vector<const std::vector<uint32_t>*>& primary,
                                const std::vector<uint32_t>* offs) -> bool {
    if (offs == nullptr || offs->empty()) {
      return false;
    }
    if (primary[handle] == nullptr) {
      primary[handle] = offs;
      return true;
    }
    if (primary[handle] == offs) {
      return false;
    }
    const auto key = std::make_tuple(kind, handle, offs);
    if (std::ranges::find(extra_traced_offs, key) != extra_traced_offs.end()) {
      return false;
    }
    extra_traced_offs.push_back(key);
    return true;
  };

  auto mark_string_id = [&](uint64_t sid) {
    if (sid > 0u && local_string_pool.contains(sid)) {
      marked_strings.insert(sid);
    }
  };

  auto mark_object = [&](uint32_t raw_id) {
    if (raw_id > 0u && raw_id < n_obj && hvl_heap.IsObjectAlive(raw_id) &&
        marked_objects[raw_id] == 0u) {
      marked_objects[raw_id] = 1u;
      worklist.push_back(WorkItem{.kind = WorkItemKind::kObject, .handle = raw_id});
    }
  };

  auto mark_seq = [&](WorkItemKind kind, uint32_t handle, bool elem_handles,
                      std::vector<uint8_t>& marked, std::vector<uint8_t>& traced,
                      std::vector<const std::vector<uint32_t>*>& traced_offs,
                      const std::vector<uint32_t>* elem_offs, ir::HvlKind elem_kind) {
    const bool already = marked[handle] != 0u;
    const bool upgraded = elem_handles && traced[handle] == 0u;
    const bool up_offs = record_traced_offs(kind, handle, traced_offs, elem_offs);
    if (!already || upgraded || up_offs) {
      marked[handle] = 1u;
      if (elem_handles) {
        traced[handle] = 1u;
      }
      worklist.push_back(WorkItem{
          .kind = kind,
          .handle = handle,
          .trace_elem_handles = elem_handles,
          .elem_kind = elem_kind,
          .elem_offs = (elem_offs != nullptr && !elem_offs->empty()) ? elem_offs : nullptr,
      });
    }
  };
  auto mark_queue = [&](uint32_t handle, bool elem_handles,
                        const std::vector<uint32_t>* elem_offs = nullptr,
                        ir::HvlKind elem_kind = ir::HvlKind::kNone) {
    if (handle > 0u && handle < n_q && hvl_heap.IsQueueAlive(handle)) {
      mark_seq(WorkItemKind::kQueue, handle, elem_handles, marked_queues, queue_traced_handles,
               queue_traced_offs, elem_offs, elem_kind);
    }
  };
  auto mark_dyn_array = [&](uint32_t handle, bool elem_handles,
                            const std::vector<uint32_t>* elem_offs = nullptr,
                            ir::HvlKind elem_kind = ir::HvlKind::kNone) {
    if (handle > 0u && handle < n_da && hvl_heap.IsDynArrayAlive(handle)) {
      mark_seq(WorkItemKind::kDynArray, handle, elem_handles, marked_dyn_arrays, dyn_traced_handles,
               dyn_traced_offs, elem_offs, elem_kind);
    }
  };

  auto mark_assoc_array = [&](uint32_t handle, bool elem_handles, bool key_handles,
                              const std::vector<uint32_t>* elem_offs = nullptr,
                              ir::HvlKind elem_kind = ir::HvlKind::kNone) {
    if (handle == 0u || handle >= n_aa || !hvl_heap.IsAssocArrayAlive(handle)) {
      return;
    }
    const bool already = marked_assoc_arrays[handle] != 0u;
    const bool up_e = elem_handles && assoc_traced_handles[handle] == 0u;
    const bool up_k = key_handles && assoc_traced_keys[handle] == 0u;
    const bool up_o =
        record_traced_offs(WorkItemKind::kAssocArray, handle, assoc_traced_offs, elem_offs);
    if (!already || up_e || up_k || up_o) {
      marked_assoc_arrays[handle] = 1u;
      if (elem_handles) {
        assoc_traced_handles[handle] = 1u;
      }
      if (key_handles) {
        assoc_traced_keys[handle] = 1u;
      }
      worklist.push_back(WorkItem{
          .kind = WorkItemKind::kAssocArray,
          .handle = handle,
          .trace_elem_handles = elem_handles,
          .trace_key_handles = key_handles,
          .elem_kind = elem_kind,
          .elem_offs = (elem_offs != nullptr && !elem_offs->empty()) ? elem_offs : nullptr,
      });
    }
  };

  auto mark_typed_handle = [&](ir::HvlKind hk, const Logic4& val, bool elem_handles,
                               bool key_handles, const std::vector<uint32_t>* elem_offs = nullptr,
                               ir::HvlKind elem_kind = ir::HvlKind::kNone) {
    if (!val.IsKnown()) {
      return;
    }
    const uint64_t raw = val.ToU64().value_or(0u);
    if (raw == 0u) {
      return;
    }
    const auto h = static_cast<uint32_t>(raw);
    switch (hk) {
      case ir::HvlKind::kClassObject:
        mark_object(h);
        break;
      case ir::HvlKind::kQueue:
        mark_queue(h, elem_handles, elem_offs, elem_kind);
        break;
      case ir::HvlKind::kDynArray:
        mark_dyn_array(h, elem_handles, elem_offs, elem_kind);
        break;
      case ir::HvlKind::kAssocArray:
        mark_assoc_array(h, elem_handles, key_handles, elem_offs, elem_kind);
        break;
      case ir::HvlKind::kCovergroup:
        if (const auto* cg = hvl_heap.GetCovergroup(h); cg != nullptr && cg->owner_obj.IsValid()) {
          mark_object(cg->owner_obj.raw);
        }
        break;
      case ir::HvlKind::kString:
        mark_string_id(raw);
        break;
      default:
        break;
    }
  };

  // Conservative helper for untyped 64-bit slots (saved_locals, mailboxes, handle containers).
  auto mark_conservative_val = [&](const Logic4& val,
                                   const std::vector<uint32_t>* child_offs = nullptr) {
    if (!val.IsKnown() || val.Width() != 64u || val.IsSigned()) {
      return;
    }
    const uint64_t raw = val.ToU64().value_or(0u);
    if (raw == 0u) {
      return;
    }
    mark_string_id(raw);
    if (raw <= UINT32_MAX) {
      const auto h = static_cast<uint32_t>(raw);
      mark_object(h);
      mark_queue(h, false, child_offs);
      mark_dyn_array(h, false, child_offs);
      mark_assoc_array(h, false, false, child_offs);
    }
  };

  auto mark_hvl_value_as_handle = [&](const HvlValue& hv, bool allow_any_width_obj,
                                      const std::vector<uint32_t>* child_offs = nullptr,
                                      ir::HvlKind elem_kind = ir::HvlKind::kNone) {
    if (hv.is_string || !hv.bits.IsKnown() || elem_kind == ir::HvlKind::kVirtualInterface ||
        elem_kind == ir::HvlKind::kFixedArrayRef) {
      return;
    }
    const uint64_t raw = hv.bits.ToU64().value_or(0u);
    if (raw == 0u) {
      return;
    }
    if (hv.bits.Width() == 64u && !hv.bits.IsSigned()) {
      if (raw > UINT32_MAX) {
        mark_string_id(raw);
      } else if (elem_kind == ir::HvlKind::kQueue || elem_kind == ir::HvlKind::kDynArray ||
                 elem_kind == ir::HvlKind::kAssocArray || elem_kind == ir::HvlKind::kClassObject) {
        mark_typed_handle(elem_kind, hv.bits, false, false, child_offs);
      } else {
        mark_conservative_val(hv.bits, child_offs);
      }
    } else if (allow_any_width_obj && raw <= UINT32_MAX) {
      mark_object(static_cast<uint32_t>(raw));
    }
  };

  auto mark_embedded_handles = [&](const Logic4& val, const std::vector<uint32_t>& offsets,
                                   const std::vector<ir::HvlKind>* kinds = nullptr) {
    for (size_t i = 0u; i < offsets.size(); ++i) {
      const uint32_t off = offsets[i];
      if (static_cast<uint64_t>(off) + 64u <= val.Width()) {
        const Logic4 sl = detail::ExtractSlice(val, off, 64u, false);
        const ir::HvlKind ek =
            (kinds != nullptr && i < kinds->size()) ? (*kinds)[i] : ir::HvlKind::kNone;
        if (ek == ir::HvlKind::kQueue || ek == ir::HvlKind::kDynArray ||
            ek == ir::HvlKind::kAssocArray) {
          mark_typed_handle(ek, sl, false, false);
        } else {
          mark_conservative_val(sl);
        }
      }
    }
  };

  auto trace_container_val = [&](const HvlValue& ev, bool trace_h,
                                 const std::vector<uint32_t>* eff_offs, ir::HvlKind elem_kind) {
    if (trace_h) {
      mark_hvl_value_as_handle(ev, trace_h, eff_offs, elem_kind);
    }
    if (eff_offs != nullptr && !eff_offs->empty()) {
      mark_embedded_handles(ev.bits, *eff_offs);
    }
  };

  const std::vector<uint32_t>& known_embedded_offsets = gc_known_embedded_offsets_;

  auto mark_wide_or_conservative = [&](const Logic4& val) {
    if (val.Width() == 64u && !val.IsSigned()) {
      mark_conservative_val(val);
    } else if (val.Width() > 64u && !known_embedded_offsets.empty()) {
      mark_embedded_handles(val, known_embedded_offsets);
    }
  };

  // 1. Roots: precomputed HVL / embedded-handle design signals & fixed unpacked `SimArray`s.
  const bool trace_preponed =
      preponed_captured && preponed_state.SignalCount() == state.SignalCount();
  for (const GcRootSignal& rs : gc_root_hvl_signals_) {
    const ir::SimSignal& s = design.signals[rs.sig_idx];
    const SignalId sid(rs.sig_idx);
    const auto* eoffs = s.embedded_handle_offsets.empty() ? nullptr : &s.embedded_handle_offsets;
    const bool trace_elems = s.class_id.IsValid() || detail::IsGcTracedHvlKind(s.hvl_elem_kind);
    auto trace_sig_val = [&](const Logic4& val) {
      if (!rs.is_struct_str) {
        mark_typed_handle(s.hvl_kind, val, trace_elems, s.hvl_key_class_id.IsValid(), eoffs,
                          s.hvl_elem_kind);
      } else if (!s.embedded_handle_offsets.empty()) {
        mark_embedded_handles(val, s.embedded_handle_offsets, &s.embedded_handle_kinds);
      }
    };
    if (const auto eff = state.ReadEffective(sid); eff.has_value()) {
      trace_sig_val(*eff);
    }
    if (state.IsForced(sid)) {
      if (const auto drv = state.ReadDriven(sid); drv.has_value()) {
        trace_sig_val(*drv);
      }
    }
    if (trace_preponed) {
      if (const auto peff = preponed_state.ReadEffective(sid); peff.has_value()) {
        trace_sig_val(*peff);
      }
    }
  }
  const bool trace_preponed_arr =
      preponed_captured && preponed_state.ArrayCount() == state.ArrayCount();
  for (const GcRootArray& ra : gc_root_hvl_arrays_) {
    const ir::SimArray& arr = design.arrays[ra.arr_idx];
    const ArrayId aid(ra.arr_idx);
    const auto* aoffs =
        arr.embedded_handle_offsets.empty() ? nullptr : &arr.embedded_handle_offsets;
    auto trace_arr_elem = [&](const Logic4& ev) {
      if (ra.is_struct_embedded) {
        mark_embedded_handles(ev, arr.embedded_handle_offsets);
      } else {
        mark_typed_handle(arr.hvl_elem_kind, ev, true, true, aoffs);
      }
    };
    for (uint32_t ei = 0u; ei < arr.total_elems; ++ei) {
      if (const auto ev = state.ReadArrayElem(aid, ei); ev.has_value()) trace_arr_elem(*ev);
      if (trace_preponed_arr)
        if (const auto pev = preponed_state.ReadArrayElem(aid, ei); pev.has_value())
          trace_arr_elem(*pev);
    }
  }
  for (const auto* views : {&sim_array_view_handles_, &sim_array_aux_view_handles_})
    for (const auto& m : *views)
      for (const auto& kv : m) mark_dyn_array(kv.second, false);
  if (trace_preponed && needs_preponed_hvl_containers) {
    for (const auto& [qid, q] : preponed_queues_) {
      const auto* qoffs = q.elem_handle_offsets.empty() ? nullptr : &q.elem_handle_offsets;
      mark_queue(qid, q.elem_is_handle || detail::IsGcTracedHvlKind(q.elem_kind), qoffs,
                 q.elem_kind);
      if (const auto* boxed = q.TryBoxedElems(); boxed != nullptr)
        for (const HvlValue& e : *boxed) trace_container_val(e, true, qoffs, q.elem_kind);
    }
    for (const auto& [did, da] : preponed_dyn_arrays_) {
      const auto* doffs = da.elem_handle_offsets.empty() ? nullptr : &da.elem_handle_offsets;
      mark_dyn_array(did, da.elem_is_handle || detail::IsGcTracedHvlKind(da.elem_kind), doffs,
                     da.elem_kind);
      if (const auto* boxed = da.TryBoxedElems(); boxed != nullptr)
        for (const HvlValue& e : *boxed) trace_container_val(e, true, doffs, da.elem_kind);
    }
    for (const auto& [aid, aa] : preponed_assoc_arrays_) {
      const auto* aoffs = aa.elem_handle_offsets.empty() ? nullptr : &aa.elem_handle_offsets;
      mark_assoc_array(aid, aa.elem_is_handle || detail::IsGcTracedHvlKind(aa.elem_kind),
                       aa.key_is_handle, aoffs, aa.elem_kind);
      for (const auto& [k, v] : aa.str_map) {
        (void)k;
        trace_container_val(v, true, aoffs, aa.elem_kind);
      }
      for (const auto& [k, v] : aa.int_map) {
        if (aa.key_is_handle && k > 0 && static_cast<uint64_t>(k) <= UINT32_MAX) {
          mark_object(static_cast<uint32_t>(k));
        }
        trace_container_val(v, true, aoffs, aa.elem_kind);
      }
      if (aa.default_value.has_value()) {
        trace_container_val(*aa.default_value, true, aoffs, aa.elem_kind);
      }
    }
  }

  // 2. Roots: all live (non-finished, non-killed) process runtimes & call frames.
  auto trace_locals_with_metas = [&](const std::vector<Logic4>& locs,
                                     const std::vector<uint32_t>& shared_cells,
                                     const std::vector<ir::LocalSlotMeta>* metas) {
    for (size_t si = 0; si < locs.size(); ++si) {
      const Logic4* lv = &locs[si];
      if (si < shared_cells.size() && shared_cells[si] > 0u)
        if (const Logic4* cell = hvl_heap.GetLocalCell(shared_cells[si]); cell != nullptr)
          lv = cell;
      if (metas != nullptr && si < metas->size()) {
        const ir::LocalSlotMeta& lm = (*metas)[si];
        const auto* eoffs =
            lm.embedded_handle_offsets.empty() ? nullptr : &lm.embedded_handle_offsets;
        if (detail::IsGcTracedHvlKind(lm.hvl_kind)) {
          mark_typed_handle(lm.hvl_kind, *lv,
                            lm.class_id.IsValid() || detail::IsGcTracedHvlKind(lm.hvl_elem_kind),
                            lm.hvl_key_class_id.IsValid(), eoffs, lm.hvl_elem_kind);
        } else if (!lm.embedded_handle_offsets.empty()) {
          mark_embedded_handles(*lv, lm.embedded_handle_offsets);
        } else if (lm.hvl_kind == ir::HvlKind::kNone && lv->Width() == 64u && !lv->IsSigned() &&
                   lv->IsKnown()) {
          mark_string_id(lv->ToU64().value_or(0u));
        }
      } else {
        mark_wide_or_conservative(*lv);
      }
    }
  };

  size_t live_write = 0u;
  for (size_t idx = 0u; idx < gc_hvl_procs_.size(); ++idx) {
    const uint32_t pi = gc_hvl_procs_[idx];
    if (pi >= procs.size())
      continue;
    ProcRuntime& pr = procs[pi];
    if (pr.IsTerminal()) {
      pr.gc_registered = false;
      continue;
    }
    gc_hvl_procs_[live_write++] = pi;
    if (pr.current_this.IsValid())
      mark_object(pr.current_this.raw);
    const ProcessId pid(pi);
    trace_locals_with_metas(pr.locals, pr.shared_local_cells, ActiveLocalMetasForProc(design, pid));

    const std::vector<ir::LocalSlotMeta>* prev_frame_metas = RootLocalMetasForProc(design, pi);
    for (const ExecFrame& fr : pr.frames) {
      if (fr.payload != nullptr) {
        const TaskCallPayload& tp = *fr.payload;
        if (tp.saved_this.IsValid())
          mark_object(tp.saved_this.raw);
        if (!tp.saved_locals.empty())
          trace_locals_with_metas(tp.saved_locals, tp.saved_shared_local_cells, prev_frame_metas);
        for (const auto& rb_opt : tp.ref_bindings)
          if (rb_opt.has_value() && rb_opt->queue_handle > 0u)
            mark_queue(rb_opt->queue_handle, true);
        auto trace_cap = [&](auto&& self, const CapturedOutTarget& cap) -> void {
          if (cap.kind == CapturedOutTarget::Kind::kConcat) {
            for (const CapturedOutTarget& p : cap.parts) self(self, p);
          } else if (cap.kind == CapturedOutTarget::Kind::kObjField) {
            const auto* ofl =
                cap.orig ? ir::GetBoxedIf<ir::ObjFieldLval>(cap.orig->target) : nullptr;
            const bool is_scope =
                (ofl && ofl->obj_expr &&
                 std::holds_alternative<ir::ScopeHandleIrExpr>(ofl->obj_expr->node)) ||
                cap.hvl_kind == ir::HvlKind::kVirtualInterface;
            if (cap.handle > 0u && !is_scope) mark_object(cap.handle);
          } else if (cap.kind == CapturedOutTarget::Kind::kStringChar) {
            if (cap.handle > 0u) mark_object(cap.handle);
          } else if (cap.kind == CapturedOutTarget::Kind::kHvlContainerElem && cap.handle > 0u) {
            if (cap.hvl_kind == ir::HvlKind::kQueue)
              mark_queue(cap.handle, true);
            else if (cap.hvl_kind == ir::HvlKind::kDynArray ||
                     cap.hvl_kind == ir::HvlKind::kFixedArrayRef)
              mark_dyn_array(cap.handle, true);
            else if (cap.hvl_kind == ir::HvlKind::kAssocArray) {
              mark_assoc_array(cap.handle, true, true);
              if (!cap.key_is_str && cap.key_valid && cap.int_key > 0 &&
                  std::cmp_less_equal(cap.int_key, UINT32_MAX))
                mark_object(static_cast<uint32_t>(cap.int_key));
            }
          }
        };
        for (const auto& cap_opt : tp.captured_out_targets)
          if (cap_opt.has_value()) trace_cap(trace_cap, *cap_opt);
        if (tp.blocking_intra_delay != nullptr) {
          const PendingBlockingIntraDelay& bd = *tp.blocking_intra_delay;
          if (bd.kind == PendingBlockingIntraDelay::Kind::kWholeArray) {
            if (bd.whole_arr.IsValid() && bd.whole_arr.Index() < design.arrays.size()) {
              const ir::SimArray& arr = design.arrays[bd.whole_arr.Index()];
              const auto* aoffs =
                  arr.embedded_handle_offsets.empty() ? nullptr : &arr.embedded_handle_offsets;
              for (const Logic4& ev : bd.array_snap) {
                if (detail::IsGcTracedHvlKind(arr.hvl_elem_kind))
                  mark_typed_handle(arr.hvl_elem_kind, ev, true, true, aoffs);
                else if (aoffs != nullptr)
                  mark_embedded_handles(ev, *aoffs);
              }
            } else {
              for (const Logic4& ev : bd.array_snap) mark_wide_or_conservative(ev);
            }
          } else {
            trace_cap(trace_cap, bd.target);
            const ir::HvlKind eff_hk =
                detail::IsGcTracedHvlKind(bd.rhs_hvl_kind)
                    ? bd.rhs_hvl_kind
                    : (bd.target.orig ? bd.target.orig->hvl_kind : ir::HvlKind::kNone);
            if (detail::IsGcTracedHvlKind(eff_hk))
              mark_typed_handle(eff_hk, bd.rhs_val, true, true,
                                known_embedded_offsets.empty() ? nullptr : &known_embedded_offsets);
            else
              mark_wide_or_conservative(bd.rhs_val);
          }
        }
      }
      if (fr.kind == ExecFrame::Kind::kTaskCall && fr.subprogram_id < design.subprograms.size())
        prev_frame_metas = &design.subprograms[fr.subprogram_id].locals;
    }
  }
  gc_hvl_procs_.resize(live_write);

  // 3. Roots: pending NBA signal/array writes, deferred asserts, strobes, monitors, proc assigns.
  auto trace_nba_embedded = [&](const Logic4& val, const std::optional<int64_t>& slice_lsb,
                                uint32_t slice_width, const std::vector<uint32_t>& offsets) {
    if (!slice_lsb.has_value()) {
      mark_embedded_handles(val, offsets);
      return;
    }
    if (*slice_lsb < 0 || slice_width < 64u) {
      return;
    }
    const auto sl_lo = static_cast<uint64_t>(*slice_lsb);
    const uint64_t sl_hi = sl_lo + static_cast<uint64_t>(slice_width);
    for (uint32_t off : offsets) {
      const uint64_t off64 = off;
      if (off64 >= sl_lo && off64 + 64u <= sl_hi) {
        const auto rel = static_cast<uint32_t>(off64 - sl_lo);
        if (static_cast<uint64_t>(rel) + 64u <= val.Width()) {
          mark_conservative_val(detail::ExtractSlice(val, rel, 64u, false));
        }
      }
    }
  };
  auto trace_nba_queue = [&](const std::vector<NbaSignalWrite>& q) {
    for (const NbaSignalWrite& nw : q) {
      if (nw.sig.IsValid() && nw.sig.Index() < design.signals.size()) {
        const ir::SimSignal& s = design.signals[nw.sig.Index()];
        const auto* eoffs =
            s.embedded_handle_offsets.empty() ? nullptr : &s.embedded_handle_offsets;
        if (detail::IsGcTracedHvlKind(s.hvl_kind)) {
          mark_typed_handle(s.hvl_kind, nw.value,
                            s.class_id.IsValid() || detail::IsGcTracedHvlKind(s.hvl_elem_kind),
                            s.hvl_key_class_id.IsValid(), eoffs, s.hvl_elem_kind);
        } else if (!s.embedded_handle_offsets.empty()) {
          trace_nba_embedded(nw.value, nw.slice_lsb, nw.slice_width, s.embedded_handle_offsets);
        }
      }
    }
  };
  auto trace_nba_array_queue = [&](const std::vector<NbaArrayWrite>& q) {
    for (const NbaArrayWrite& aw : q) {
      if (aw.arr.IsValid() && aw.arr.Index() < design.arrays.size()) {
        const ir::SimArray& arr = design.arrays[aw.arr.Index()];
        if (detail::IsGcTracedHvlKind(arr.hvl_elem_kind)) {
          const auto* aoffs =
              arr.embedded_handle_offsets.empty() ? nullptr : &arr.embedded_handle_offsets;
          mark_typed_handle(arr.hvl_elem_kind, aw.value, true, true, aoffs);
        } else if (!arr.embedded_handle_offsets.empty()) {
          trace_nba_embedded(aw.value, aw.slice_lsb, aw.slice_width, arr.embedded_handle_offsets);
        }
      }
    }
  };
  trace_nba_queue(nba_signal_queue);
  trace_nba_queue(re_nba_signal_queue);
  trace_nba_array_queue(nba_array_queue);
  trace_nba_array_queue(re_nba_array_queue);
  for (const auto& [ts, slot] : time_wheel) {
    (void)ts;
    if (slot.extras != nullptr) {
      trace_nba_queue(slot.extras->delayed_nba_signals);
      trace_nba_queue(slot.extras->delayed_re_nba_signals);
      trace_nba_array_queue(slot.extras->delayed_nba_arrays);
      trace_nba_array_queue(slot.extras->delayed_re_nba_arrays);
    }
  }

  auto trace_snapshot_locals = [&](const std::vector<Logic4>& snap) {
    for (const Logic4& lv : snap) {
      mark_wide_or_conservative(lv);
    }
  };
  for (const StrobeEntry& se : strobe_queue) {
    trace_snapshot_locals(se.locals_snapshot);
  }
  for (const FileStrobeEntry& fse : file_strobe_queue) {
    trace_snapshot_locals(fse.locals_snapshot);
  }
  for (const QueuedSvaMatchCall& mc : pending_sva_match_calls) {
    trace_snapshot_locals(mc.locals);
  }
  if (!gc_sva_monitors_with_locals_.empty()) {
    std::vector<const std::vector<Logic4>*> sva_locals;
    for (uint32_t aid : gc_sva_monitors_with_locals_) {
      if (aid >= sva_monitors.size()) {
        continue;
      }
      const SvaMonitorState& mon = sva_monitors[aid];
      for (const SvaPropAttempt& pa : mon.prop_attempts) {
        detail::CollectSvaPropLocalsForGc(pa.root.get(), sva_locals);
      }
      for (const detail::SvaMultiClkAttemptPtr& mc : mon.multiclk_attempts) {
        detail::CollectSvaMultiClkLocalsForGc(mc.get(), sva_locals);
      }
      for (const detail::SvaSeqRuntimePtr& ev : mon.event_attempts) {
        detail::CollectSvaSeqLocalsForGc(ev.get(), sva_locals);
      }
    }
    for (const std::vector<Logic4>* lvec : sva_locals) {
      if (lvec != nullptr) {
        trace_snapshot_locals(*lvec);
      }
    }
  }
  for (const DeferredAssertEntry& da : observed_deferred_asserts) {
    trace_snapshot_locals(da.locals_snapshot);
  }
  for (const DeferredAssertEntry& da : final_deferred_asserts) {
    trace_snapshot_locals(da.locals_snapshot);
  }
  if (active_monitor.stmt != nullptr) {
    trace_snapshot_locals(active_monitor.locals_snapshot);
  }
  for (const auto& [sig_raw, pa] : proc_assigns) {
    (void)sig_raw;
    trace_snapshot_locals(pa.locals_snapshot);
  }
  for (const auto& [sig_raw, flist] : active_dynamic_forces) {
    (void)sig_raw;
    for (const ActiveForceEntry& fe : flist) {
      trace_snapshot_locals(fe.locals_snapshot);
    }
  }

  // 4. Roots: covergroups, mailboxes (in-flight messages), and DPI/VPI pinned objects.
  for (size_t i = 1u; i < hvl_heap.Covergroups().size(); ++i) {
    const CovergroupInstSlot& cg = hvl_heap.Covergroups()[i];
    if (cg.owner_obj.IsValid()) {
      mark_object(cg.owner_obj.raw);
    }
  }
  for (size_t i = 1u; i < hvl_heap.Mailboxes().size(); ++i) {
    const MailboxSlot& mb = hvl_heap.Mailboxes()[i];
    for (const HvlValue& hv : mb.queue) {
      mark_hvl_value_as_handle(hv, false);
      if (!hv.is_string && hv.bits.Width() > 64u && !known_embedded_offsets.empty()) {
        mark_embedded_handles(hv.bits, known_embedded_offsets);
      }
    }
  }
  for (ObjectId pin : pinned_objects) {
    if (pin.IsValid()) {
      mark_object(pin.raw);
    }
  }

  // 5. Cycle-safe iterative worklist closure across OOP fields and dynamic containers.
  while (!worklist.empty()) {
    const WorkItem item = worklist.back();
    worklist.pop_back();

    if (item.kind == WorkItemKind::kObject) {
      const auto* obj = hvl_heap.GetObject(ObjectId(item.handle));
      if (obj == nullptr || !obj->class_id.IsValid() ||
          obj->class_id.Index() >= design.classes.size()) {
        continue;
      }
      const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
      const size_t nf = std::min(obj->fields.size(), cdef.fields.size());
      for (size_t fi = 0; fi < nf; ++fi) {
        const ir::ClassFieldMeta& fm = cdef.fields[fi];
        const HvlValue& fv = obj->fields[fi];
        const auto* eoffs =
            fm.embedded_handle_offsets.empty() ? nullptr : &fm.embedded_handle_offsets;
        if (fm.is_array) {
          mark_dyn_array(fv.AsHandle(),
                         fm.class_id.IsValid() || fm.hvl_elem_is_handle ||
                             detail::IsGcTracedHvlKind(fm.hvl_elem_kind),
                         eoffs, fm.hvl_elem_kind);
        } else if (detail::IsGcTracedHvlKind(fm.hvl_kind)) {
          if (!fv.is_string) {
            mark_typed_handle(fm.hvl_kind, fv.bits,
                              fm.class_id.IsValid() || fm.hvl_elem_is_handle ||
                                  detail::IsGcTracedHvlKind(fm.hvl_elem_kind),
                              fm.hvl_key_class_id.IsValid(), eoffs, fm.hvl_elem_kind);
          }
        } else if (!fm.embedded_handle_offsets.empty()) {
          mark_embedded_handles(fv.bits, fm.embedded_handle_offsets);
        }
      }
    } else if (item.kind == WorkItemKind::kQueue) {
      const auto* q = hvl_heap.GetQueue(item.handle);
      if (q == nullptr) {
        continue;
      }
      const std::vector<uint32_t>* eff_offs =
          !q->elem_handle_offsets.empty() ? &q->elem_handle_offsets : item.elem_offs;
      const ir::HvlKind ek = (item.elem_kind != ir::HvlKind::kNone) ? item.elem_kind : q->elem_kind;
      const bool trace_h = item.trace_elem_handles || q->elem_is_handle;
      if (!q->IsPacked() && (trace_h || (eff_offs != nullptr && !eff_offs->empty()))) {
        if (const auto* boxed = q->TryBoxedElems(); boxed != nullptr)
          for (const HvlValue& ev : *boxed) trace_container_val(ev, trace_h, eff_offs, ek);
        for (const QueueSlot::Reference& ref : q->references) {
          if (!ref.token.expired() && !ref.index.has_value()) {
            trace_container_val(ref.detached, trace_h, eff_offs, ek);
          }
        }
      }
    } else if (item.kind == WorkItemKind::kDynArray) {
      const auto* da = hvl_heap.GetDynArray(item.handle);
      if (da == nullptr) {
        continue;
      }
      const std::vector<uint32_t>* eff_offs =
          !da->elem_handle_offsets.empty() ? &da->elem_handle_offsets : item.elem_offs;
      const ir::HvlKind ek =
          (item.elem_kind != ir::HvlKind::kNone) ? item.elem_kind : da->elem_kind;
      const bool trace_h = item.trace_elem_handles || da->elem_is_handle;
      if (!da->IsPacked() && (trace_h || (eff_offs != nullptr && !eff_offs->empty()))) {
        if (const auto* boxed = da->TryBoxedElems(); boxed != nullptr)
          for (const HvlValue& ev : *boxed) trace_container_val(ev, trace_h, eff_offs, ek);
      }
    } else if (item.kind == WorkItemKind::kAssocArray) {
      const auto* aa = hvl_heap.GetAssocArray(item.handle);
      if (aa == nullptr) {
        continue;
      }
      const std::vector<uint32_t>* eff_offs =
          !aa->elem_handle_offsets.empty() ? &aa->elem_handle_offsets : item.elem_offs;
      const ir::HvlKind ek =
          (item.elem_kind != ir::HvlKind::kNone) ? item.elem_kind : aa->elem_kind;
      const bool trace_h = item.trace_elem_handles || aa->elem_is_handle;
      if (trace_h || (eff_offs != nullptr && !eff_offs->empty())) {
        for (const auto& [k, v] : aa->str_map) {
          (void)k;
          trace_container_val(v, trace_h, eff_offs, ek);
        }
        for (const auto& [k, v] : aa->int_map) {
          (void)k;
          trace_container_val(v, trace_h, eff_offs, ek);
        }
        if (aa->default_value.has_value()) {
          trace_container_val(*aa->default_value, trace_h, eff_offs, ek);
        }
      }
      if (item.trace_key_handles || aa->key_is_handle) {
        for (const auto& [k, v] : aa->int_map) {
          (void)v;
          if (k > 0 && std::cmp_less_equal(k, UINT32_MAX)) {
            mark_object(static_cast<uint32_t>(k));
          }
        }
      }
    }
  }

  // 6. Reset solver state for recycled objects, then sweep unmarked heap slots & strings.
  if (owner_kernel_->solver_ != nullptr) {
    for (size_t i = 1u; i < n_obj; ++i)
      if (hvl_heap.IsObjectAlive(static_cast<uint32_t>(i)) && marked_objects[i] == 0u)
        owner_kernel_->solver_->ResetObjectState(ObjectId(static_cast<uint32_t>(i)));
  }
  hvl_heap.SweepUnmarked(marked_objects, marked_queues, marked_dyn_arrays, marked_assoc_arrays);

  uint64_t reclaimed_strs = 0u;
  for (auto it = local_string_pool.begin(); it != local_string_pool.end();) {
    if (!marked_strings.contains(it->first)) {
      hvl_heap.ReleaseBytes(it->second.size() + 64u);
      it = local_string_pool.erase(it);
      ++reclaimed_strs;
    } else {
      ++it;
    }
  }
  if (reclaimed_strs > 0u)
    hvl_heap.RecordReclaimedStrings(reclaimed_strs);
  const HvlGcStats stats = hvl_heap.GcStats();
  const RunOptions& opts = owner_kernel_->options_;
  if (opts.hvl_gc_threshold == kDefaultHvlGcThreshold) {
    const uint64_t live_slots = stats.live_objects + stats.live_containers;
    const uint64_t cap = hvl_heap.MemoryCapBytes();
    const bool near_cap = (cap > 0u && hvl_heap.EstimatedBytes() * 2u >= cap);
    gc_next_threshold_ = near_cap ? static_cast<uint64_t>(opts.hvl_gc_threshold)
                                  : std::max<uint64_t>(opts.hvl_gc_threshold, live_slots * 2u);
  } else {
    gc_next_threshold_ = opts.hvl_gc_threshold;
  }
  if (phase_profile_enabled_) [[unlikely]] {
    const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - gc_t0)
                                              .count());
    phase_stats_.hvl_gc_ns += dt;
    ++phase_stats_.hvl_gc_calls;
    ++phase_stats_.total_gc_runs;
  }
  return stats;
}

}  // namespace svpp::sim
