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
};

[[nodiscard]] bool LocalMetasMayHoldHvl(const std::vector<ir::LocalSlotMeta>& metas) noexcept {
  for (const ir::LocalSlotMeta& lm : metas) {
    if (lm.hvl_kind != ir::HvlKind::kNone || !lm.embedded_handle_offsets.empty() ||
        (lm.width == 64u && !lm.is_signed)) {
      return true;
    }
  }
  return false;
}

}  // namespace

void Kernel::Impl::InitGcRoots(const ir::SimDesign& design, const RunOptions& opts) {
  gc_known_embedded_offsets_.clear();
  std::unordered_set<uint32_t> off_set;
  auto add_offs = [&](const std::vector<uint32_t>& offs) {
    for (uint32_t off : offs) {
      if (off_set.insert(off).second) {
        gc_known_embedded_offsets_.push_back(off);
      }
    }
  };

  gc_root_hvl_signals_.clear();
  for (size_t i = 0; i < design.signals.size(); ++i) {
    const ir::SimSignal& s = design.signals[i];
    if (s.hvl_kind != ir::HvlKind::kNone) {
      gc_root_hvl_signals_.push_back(
          GcRootSignal{.sig_idx = static_cast<uint32_t>(i), .is_struct_str = false});
    } else if (!s.embedded_handle_offsets.empty()) {
      add_offs(s.embedded_handle_offsets);
      gc_root_hvl_signals_.push_back(
          GcRootSignal{.sig_idx = static_cast<uint32_t>(i), .is_struct_str = true});
    } else if (const auto sfields = s.StructFields(); !sfields.empty()) {
      bool has_str_field = false;
      for (const ir::StructFieldInfo& sf : sfields)
        if (sf.width == 64u && !sf.is_real) {
          has_str_field = true;
          if (off_set.insert(sf.lsb_offset).second)
            gc_known_embedded_offsets_.push_back(sf.lsb_offset);
        }
      if (has_str_field)
        gc_root_hvl_signals_.push_back(
            GcRootSignal{.sig_idx = static_cast<uint32_t>(i), .is_struct_str = true});
    }
  }

  for (const ir::SimProcess& p : design.processes) {
    for (const ir::LocalSlotMeta& lm : design.ProcessLocals(p)) {
      add_offs(lm.embedded_handle_offsets);
    }
  }
  for (const ir::SimSubprogram& sp : design.subprograms) {
    for (const ir::LocalSlotMeta& lm : sp.locals) {
      add_offs(lm.embedded_handle_offsets);
    }
  }
  for (const ir::SimClassDef& cd : design.classes) {
    for (const ir::ClassFieldMeta& fm : cd.fields) {
      add_offs(fm.embedded_handle_offsets);
    }
  }

  gc_sva_monitors_with_locals_.clear();
  for (size_t aid = 0; aid < design.assertions.size(); ++aid) {
    if (!design.assertions[aid].local_vars.empty()) {
      gc_sva_monitors_with_locals_.push_back(static_cast<uint32_t>(aid));
    }
  }

  gc_next_threshold_ = opts.hvl_gc_threshold;
  RebuildGcHvlProcs(design);
}

void Kernel::Impl::RebuildGcHvlProcs(const ir::SimDesign& design) {
  if (owner_kernel_ != nullptr) {
    gc_next_threshold_ = owner_kernel_->options_.hvl_gc_threshold;
  }
  gc_hvl_procs_.clear();
  for (size_t pi = 0; pi < procs.size(); ++pi) {
    ProcRuntime& pr = procs[pi];
    pr.gc_registered = false;
    if (pr.IsTerminal()) {
      continue;
    }
    bool has_hvl = (pi >= design.processes.size()) || pr.current_this.IsValid() ||
                   !pr.shared_local_cells.empty() || pr.active_task_frame_idx >= 0;
    if (!has_hvl && pi < design.processes.size()) {
      has_hvl = LocalMetasMayHoldHvl(design.ProcessLocals(design.processes[pi]));
    }
    if (!has_hvl) {
      for (const ExecFrame& fr : pr.frames) {
        if (fr.kind == ExecFrame::Kind::kTaskCall || fr.payload != nullptr) {
          has_hvl = true;
          break;
        }
      }
    }
    if (has_hvl) {
      pr.gc_registered = true;
      gc_hvl_procs_.push_back(static_cast<uint32_t>(pi));
    }
  }
}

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
  std::unordered_set<uint64_t> marked_strings;

  std::vector<WorkItem> worklist;
  worklist.reserve(64u);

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

  auto mark_queue = [&](uint32_t handle, bool elem_handles) {
    if (handle == 0u || handle >= n_q || !hvl_heap.IsQueueAlive(handle)) {
      return;
    }
    const bool already = marked_queues[handle] != 0u;
    const bool upgraded = elem_handles && queue_traced_handles[handle] == 0u;
    if (!already || upgraded) {
      marked_queues[handle] = 1u;
      if (elem_handles) {
        queue_traced_handles[handle] = 1u;
      }
      worklist.push_back(WorkItem{
          .kind = WorkItemKind::kQueue,
          .handle = handle,
          .trace_elem_handles = elem_handles,
      });
    }
  };

  auto mark_dyn_array = [&](uint32_t handle, bool elem_handles) {
    if (handle == 0u || handle >= n_da || !hvl_heap.IsDynArrayAlive(handle)) {
      return;
    }
    const bool already = marked_dyn_arrays[handle] != 0u;
    const bool upgraded = elem_handles && dyn_traced_handles[handle] == 0u;
    if (!already || upgraded) {
      marked_dyn_arrays[handle] = 1u;
      if (elem_handles) {
        dyn_traced_handles[handle] = 1u;
      }
      worklist.push_back(WorkItem{
          .kind = WorkItemKind::kDynArray,
          .handle = handle,
          .trace_elem_handles = elem_handles,
      });
    }
  };

  auto mark_assoc_array = [&](uint32_t handle, bool elem_handles, bool key_handles) {
    if (handle == 0u || handle >= n_aa || !hvl_heap.IsAssocArrayAlive(handle)) {
      return;
    }
    const bool already = marked_assoc_arrays[handle] != 0u;
    const bool up_e = elem_handles && assoc_traced_handles[handle] == 0u;
    const bool up_k = key_handles && assoc_traced_keys[handle] == 0u;
    if (!already || up_e || up_k) {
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
      });
    }
  };

  auto mark_typed_handle = [&](ir::HvlKind hk, const Logic4& val, bool elem_handles,
                               bool key_handles) {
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
        mark_queue(h, elem_handles);
        break;
      case ir::HvlKind::kDynArray:
        mark_dyn_array(h, elem_handles);
        break;
      case ir::HvlKind::kAssocArray:
        mark_assoc_array(h, elem_handles, key_handles);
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
  auto mark_conservative_val = [&](const Logic4& val) {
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
      mark_queue(h, true);
      mark_dyn_array(h, true);
      mark_assoc_array(h, true, true);
    }
  };

  auto mark_hvl_value_as_handle = [&](const HvlValue& hv, bool allow_any_width_obj) {
    if (hv.is_string || !hv.bits.IsKnown()) {
      return;
    }
    const uint64_t raw = hv.bits.ToU64().value_or(0u);
    if (raw == 0u) {
      return;
    }
    if (hv.bits.Width() == 64u && !hv.bits.IsSigned()) {
      mark_string_id(raw);
      if (raw <= UINT32_MAX) {
        const auto h = static_cast<uint32_t>(raw);
        mark_object(h);
        mark_queue(h, true);
        mark_dyn_array(h, true);
        mark_assoc_array(h, true, true);
      }
    } else if (allow_any_width_obj && raw <= UINT32_MAX) {
      mark_object(static_cast<uint32_t>(raw));
    }
  };

  auto mark_embedded_handles = [&](const Logic4& val, const std::vector<uint32_t>& offsets) {
    for (uint32_t off : offsets) {
      if (off + 64u <= val.Width()) {
        const Logic4 sl = detail::ExtractSlice(val, off, 64u, false);
        mark_conservative_val(sl);
      }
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

  // 1. Roots: precomputed HVL / string-struct design signals (O(HVL signals), not O(all signals)).
  const bool trace_preponed =
      preponed_captured && preponed_state.SignalCount() == state.SignalCount();
  for (const GcRootSignal& rs : gc_root_hvl_signals_) {
    const ir::SimSignal& s = design.signals[rs.sig_idx];
    const SignalId sid(rs.sig_idx);
    if (!rs.is_struct_str) {
      const bool trace_elems = s.class_id.IsValid() || s.hvl_elem_kind != ir::HvlKind::kNone;
      if (const auto eff = state.ReadEffective(sid); eff.has_value()) {
        mark_typed_handle(s.hvl_kind, *eff, trace_elems, s.hvl_key_class_id.IsValid());
      }
      if (state.IsForced(sid)) {
        if (const auto drv = state.ReadDriven(sid); drv.has_value()) {
          mark_typed_handle(s.hvl_kind, *drv, trace_elems, s.hvl_key_class_id.IsValid());
        }
      }
      if (trace_preponed) {
        if (const auto peff = preponed_state.ReadEffective(sid); peff.has_value()) {
          mark_typed_handle(s.hvl_kind, *peff, trace_elems, s.hvl_key_class_id.IsValid());
        }
      }
    } else {
      auto trace_struct_str = [&](const Logic4& val) {
        if (!s.embedded_handle_offsets.empty()) {
          mark_embedded_handles(val, s.embedded_handle_offsets);
          return;
        }
        for (const ir::StructFieldInfo& sf : s.StructFields())
          if (sf.width == 64u && !sf.is_real)
            mark_conservative_val(detail::ExtractSlice(val, sf.lsb_offset, sf.width, false));
      };
      if (const auto eff = state.ReadEffective(sid); eff.has_value())
        trace_struct_str(*eff);
      if (trace_preponed)
        if (const auto peff = preponed_state.ReadEffective(sid); peff.has_value())
          trace_struct_str(*peff);
    }
  }
  if (trace_preponed && needs_preponed_hvl_containers) {
    auto trace_hv = [&](const HvlValue& e, const std::vector<uint32_t>& offs, bool allow_obj) {
      mark_hvl_value_as_handle(e, allow_obj);
      if (!offs.empty())
        mark_embedded_handles(e.bits, offs);
    };
    for (const auto& [qid, q] : preponed_queues_) {
      mark_queue(qid, q.elem_is_handle || q.elem_kind != ir::HvlKind::kNone);
      for (const HvlValue& e : q.elems)
        trace_hv(e, q.elem_handle_offsets, true);
    }
    for (const auto& [did, da] : preponed_dyn_arrays_) {
      mark_dyn_array(did, da.elem_is_handle || da.elem_kind != ir::HvlKind::kNone);
      for (const HvlValue& e : da.elems)
        trace_hv(e, da.elem_handle_offsets, true);
    }
    for (const auto& [aid, aa] : preponed_assoc_arrays_) {
      mark_assoc_array(aid, aa.elem_is_handle || aa.elem_kind != ir::HvlKind::kNone,
                       aa.key_is_handle);
      for (const auto& [k, v] : aa.str_map) {
        (void)k;
        trace_hv(v, aa.elem_handle_offsets, true);
      }
      for (const auto& [k, v] : aa.int_map) {
        if (aa.key_is_handle && k > 0 && static_cast<uint64_t>(k) <= UINT32_MAX)
          mark_object(static_cast<uint32_t>(k));
        trace_hv(v, aa.elem_handle_offsets, true);
      }
      if (aa.default_value.has_value())
        trace_hv(*aa.default_value, aa.elem_handle_offsets, true);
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
        if (lm.hvl_kind != ir::HvlKind::kNone) {
          mark_typed_handle(lm.hvl_kind, *lv,
                            lm.class_id.IsValid() || lm.hvl_elem_kind != ir::HvlKind::kNone,
                            lm.hvl_key_class_id.IsValid());
        } else if (!lm.embedded_handle_offsets.empty()) {
          mark_embedded_handles(*lv, lm.embedded_handle_offsets);
        } else if (lv->Width() == 64u && !lv->IsSigned() && lv->IsKnown()) {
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

    const std::vector<ir::LocalSlotMeta>* prev_frame_metas = nullptr;
    if (pi < design.processes.size()) {
      prev_frame_metas = &design.ProcessLocals(design.processes[pi]);
    } else if (pr.origin_subprogram_id.has_value() &&
               *pr.origin_subprogram_id < design.subprograms.size()) {
      prev_frame_metas = &design.subprograms[*pr.origin_subprogram_id].locals;
    } else {
      ProcessId anc = pr.parent_proc;
      for (size_t hops = 0u; anc.IsValid() && anc.Index() < procs.size() && hops < procs.size();
           ++hops, anc = procs[anc.Index()].parent_proc) {
        if (anc.Index() < design.processes.size()) {
          prev_frame_metas = &design.ProcessLocals(design.processes[anc.Index()]);
          break;
        }
        if (procs[anc.Index()].origin_subprogram_id.has_value() &&
            *procs[anc.Index()].origin_subprogram_id < design.subprograms.size()) {
          prev_frame_metas = &design.subprograms[*procs[anc.Index()].origin_subprogram_id].locals;
          break;
        }
      }
    }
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
            for (const CapturedOutTarget& p : cap.parts)
              self(self, p);
          } else if (cap.kind == CapturedOutTarget::Kind::kObjField) {
            const auto* ofl =
                cap.orig ? ir::GetBoxedIf<ir::ObjFieldLval>(cap.orig->target) : nullptr;
            const bool is_scope =
                (ofl && ofl->obj_expr &&
                 std::holds_alternative<ir::ScopeHandleIrExpr>(ofl->obj_expr->node)) ||
                cap.hvl_kind == ir::HvlKind::kVirtualInterface;
            if (cap.handle > 0u && !is_scope)
              mark_object(cap.handle);
          } else if (cap.kind == CapturedOutTarget::Kind::kStringChar) {
            if (cap.handle > 0u)
              mark_object(cap.handle);
          } else if (cap.kind == CapturedOutTarget::Kind::kHvlContainerElem && cap.handle > 0u) {
            if (cap.hvl_kind == ir::HvlKind::kQueue) {
              mark_queue(cap.handle, true);
            } else if (cap.hvl_kind == ir::HvlKind::kDynArray ||
                       cap.hvl_kind == ir::HvlKind::kFixedArrayRef) {
              mark_dyn_array(cap.handle, true);
            } else if (cap.hvl_kind == ir::HvlKind::kAssocArray) {
              mark_assoc_array(cap.handle, true, true);
              if (!cap.key_is_str && cap.key_valid && cap.int_key > 0 &&
                  std::cmp_less_equal(cap.int_key, UINT32_MAX))
                mark_object(static_cast<uint32_t>(cap.int_key));
            }
          }
        };
        for (const auto& cap_opt : tp.captured_out_targets)
          if (cap_opt.has_value())
            trace_cap(trace_cap, *cap_opt);
      }
      if (fr.kind == ExecFrame::Kind::kTaskCall && fr.subprogram_id < design.subprograms.size())
        prev_frame_metas = &design.subprograms[fr.subprogram_id].locals;
    }
  }
  gc_hvl_procs_.resize(live_write);

  // 3. Roots: pending NBA signal writes, deferred asserts, strobes, monitors, proc assigns, forces.
  auto trace_nba_queue = [&](const std::vector<NbaSignalWrite>& q) {
    for (const NbaSignalWrite& nw : q) {
      if (nw.sig.IsValid() && nw.sig.Index() < design.signals.size()) {
        const ir::SimSignal& s = design.signals[nw.sig.Index()];
        if (s.hvl_kind != ir::HvlKind::kNone) {
          mark_typed_handle(s.hvl_kind, nw.value,
                            s.class_id.IsValid() || s.hvl_elem_kind != ir::HvlKind::kNone,
                            s.hvl_key_class_id.IsValid());
        }
      }
    }
  };
  trace_nba_queue(nba_signal_queue);
  trace_nba_queue(re_nba_signal_queue);
  for (const auto& [ts, slot] : time_wheel) {
    (void)ts;
    if (slot.extras != nullptr) {
      trace_nba_queue(slot.extras->delayed_nba_signals);
      trace_nba_queue(slot.extras->delayed_re_nba_signals);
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
        if (fm.is_array) {
          mark_dyn_array(fv.AsHandle(),
                         fm.class_id.IsValid() || fm.hvl_elem_kind != ir::HvlKind::kNone);
        } else if (fm.hvl_kind != ir::HvlKind::kNone) {
          if (!fv.is_string) {
            mark_typed_handle(fm.hvl_kind, fv.bits,
                              fm.class_id.IsValid() || fm.hvl_elem_kind != ir::HvlKind::kNone,
                              fm.hvl_key_class_id.IsValid());
          }
        } else if (!fm.embedded_handle_offsets.empty()) {
          mark_embedded_handles(fv.bits, fm.embedded_handle_offsets);
        }
      }
    } else if (item.kind == WorkItemKind::kQueue) {
      const auto* q = hvl_heap.GetQueue(item.handle);
      if (q == nullptr)
        continue;
      const bool allow_obj = item.trace_elem_handles || q->elem_is_handle;
      const bool trace_h =
          allow_obj || (!q->elem_string && q->elem_width == 64u && !q->elem_signed);
      const bool has_offs = !q->elem_handle_offsets.empty();
      if (trace_h || has_offs) {
        auto visit = [&](const HvlValue& ev) {
          if (trace_h)
            mark_hvl_value_as_handle(ev, allow_obj);
          if (has_offs)
            mark_embedded_handles(ev.bits, q->elem_handle_offsets);
        };
        for (const HvlValue& ev : q->elems)
          visit(ev);
        for (const QueueSlot::Reference& ref : q->references) {
          if (!ref.token.expired() && !ref.index.has_value())
            visit(ref.detached);
        }
      }
    } else if (item.kind == WorkItemKind::kDynArray) {
      const auto* da = hvl_heap.GetDynArray(item.handle);
      if (da == nullptr)
        continue;
      const bool allow_obj = item.trace_elem_handles || da->elem_is_handle;
      const bool trace_h =
          allow_obj || (!da->elem_string && da->elem_width == 64u && !da->elem_signed);
      const bool has_offs = !da->elem_handle_offsets.empty();
      if (trace_h || has_offs) {
        for (const HvlValue& ev : da->elems) {
          if (trace_h)
            mark_hvl_value_as_handle(ev, allow_obj);
          if (has_offs)
            mark_embedded_handles(ev.bits, da->elem_handle_offsets);
        }
      }
    } else if (item.kind == WorkItemKind::kAssocArray) {
      const auto* aa = hvl_heap.GetAssocArray(item.handle);
      if (aa == nullptr)
        continue;
      const bool allow_obj = item.trace_elem_handles || aa->elem_is_handle;
      const bool trace_h = allow_obj || (aa->elem_width == 64u && !aa->elem_signed);
      const bool has_offs = !aa->elem_handle_offsets.empty();
      const bool trace_k = item.trace_key_handles || aa->key_is_handle;
      if (trace_h || has_offs) {
        auto visit = [&](const HvlValue& v) {
          if (trace_h)
            mark_hvl_value_as_handle(v, allow_obj);
          if (has_offs)
            mark_embedded_handles(v.bits, aa->elem_handle_offsets);
        };
        for (const auto& [k, v] : aa->str_map) {
          (void)k;
          visit(v);
        }
        for (const auto& [k, v] : aa->int_map) {
          (void)k;
          visit(v);
        }
        if (aa->default_value.has_value())
          visit(*aa->default_value);
      }
      if (trace_k) {
        for (const auto& [k, v] : aa->int_map) {
          (void)v;
          if (k > 0 && std::cmp_less_equal(k, UINT32_MAX))
            mark_object(static_cast<uint32_t>(k));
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

HvlGcStats Kernel::CollectGarbage() {
  return (impl_->sync_call_depth > 0u) ? impl_->hvl_heap.GcStats() : impl_->CollectGarbageNow();
}

HvlGcStats Kernel::GcStats() const noexcept {
  return impl_->hvl_heap.GcStats();
}

void Kernel::PinObject(ObjectId id) {
  if (id.IsValid() && std::ranges::find(impl_->pinned_objects, id) == impl_->pinned_objects.end())
    impl_->pinned_objects.push_back(id);
}

void Kernel::UnpinObject(ObjectId id) {
  std::erase(impl_->pinned_objects, id);
}

}  // namespace svpp::sim
