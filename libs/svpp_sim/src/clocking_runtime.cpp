// =============================================================================
// clocking_runtime.cpp — IEEE 1800-2023 §14 Clocking Block & Interface Array Runtime
// =============================================================================

/// @file clocking_runtime.cpp
/// @brief IEEE 1800-2023 §14 clocking block sampling, skew history, and interface-array runtime.

#include <algorithm>
#include <bit>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::InitClockingRuntime(const ir::SimDesign& design) {
  track_clocking_history = false;
  tracked_clocking_history.clear();
  sig_to_clocking_history.clear();
  clockings_by_signal.assign(design.signals.size(), {});
  clocking_sampled_values.assign(design.clockings.size(), {});
  clocking_has_sampled.assign(design.clockings.size(), false);
  preponed_clocking_sampled_values.clear();
  preponed_clocking_has_sampled.clear();
  clocking_sampled_dirty = true;
  clocking_last_event_time.assign(design.clockings.size(), std::numeric_limits<uint64_t>::max());
  pending_clocking_zero_samples.clear();
  pending_clocking_event_waiters.clear();
  has_pending_cycle_drive.assign(design.signals.size(), 0u);
  pending_cycle_drives_by_clk.clear();
  scope_signal_by_name.assign(design.scopes.size(), {});
  scope_child_by_name.assign(design.scopes.size(), {});
  scope_clocking_by_name.assign(design.scopes.size(), {});
  sim_array_view_handles_.clear();
  sim_array_aux_view_handles_.clear();

  IndexScopeSignalsAndChildren(design);

  auto register_skew_sig = [&](SignalId sig, uint64_t skew) {
    sig = ResolveCanonicalSignalAlias(design, sig);
    if (!sig.IsValid() || skew == 0u || sig.Index() >= design.signals.size()) {
      return;
    }
    if (const auto it = sig_to_clocking_history.find(sig.raw);
        it != sig_to_clocking_history.end()) {
      auto& entry = tracked_clocking_history[it->second];
      entry.max_skew = std::max(entry.max_skew, skew);
    } else {
      const size_t idx = tracked_clocking_history.size();
      tracked_clocking_history.push_back(ClockingSigHistory{
          .sig = sig,
          .max_skew = skew,
          .entries = {},
      });
      sig_to_clocking_history.emplace(sig.raw, idx);
    }
  };

  for (uint32_t i = 0; i < design.clockings.size(); ++i) {
    const ir::SimClockingBlock& cb = design.clockings[i];
    if (cb.owner_scope.IsValid() && cb.owner_scope.Index() < scope_clocking_by_name.size()) {
      scope_clocking_by_name[cb.owner_scope.Index()].try_emplace(cb.name, i);
    }
    const SignalId clk_sig = ResolveCanonicalSignalAlias(design, cb.clock_sig);
    if (clk_sig.IsValid() && clk_sig.Index() < clockings_by_signal.size()) {
      clockings_by_signal[clk_sig.Index()].push_back(i);
    }
    for (const auto& [sn, sk] : cb.input_skews) {
      if (sk > 0u) {
        if (const auto sit = cb.signals.find(sn); sit != cb.signals.end()) {
          register_skew_sig(sit->second, sk);
        }
      }
    }
    if (cb.input_skew > 0u) {
      for (const auto& [sn, csig] : cb.signals) {
        if (cb.input_skews.contains(sn) || cb.output_skews.contains(sn)) {
          continue;
        }
        if (cb.input_is_zero_skew.contains(sn) && cb.input_is_zero_skew.at(sn)) {
          continue;
        }
        register_skew_sig(csig, cb.input_skew);
      }
    }
  }
  track_clocking_history = !tracked_clocking_history.empty();
  InitClockingArrayRuntime(design);
}

std::optional<Logic4> Kernel::Impl::LookupClockingHistory(SignalId sig, uint64_t now,
                                                          uint64_t skew) const {
  if (!track_clocking_history || skew == 0u || !sig.IsValid()) {
    return std::nullopt;
  }
  if (owner_kernel_ != nullptr) {
    sig = ResolveCanonicalSignalAlias(owner_kernel_->design_, sig);
  }
  const auto it = sig_to_clocking_history.find(sig.raw);
  if (it == sig_to_clocking_history.end()) {
    return std::nullopt;
  }
  const auto& entries = tracked_clocking_history[it->second].entries;
  if (entries.empty()) {
    return std::nullopt;
  }
  const uint64_t sample_t = (now >= skew) ? (now - skew) : 0u;
  const auto ub = std::upper_bound(
      entries.begin(), entries.end(), sample_t,
      [](uint64_t t, const std::pair<uint64_t, Logic4>& e) { return t < e.first; });
  if (ub == entries.begin()) {
    return entries.front().second;
  }
  return std::prev(ub)->second;
}

void Kernel::Impl::ResetClockingRuntimeOnRestore() {
  std::ranges::fill(clocking_has_sampled, false);
  std::ranges::fill(clocking_last_event_time, std::numeric_limits<uint64_t>::max());
  pending_clocking_zero_samples.clear();
  pending_clocking_event_waiters.clear();
  std::ranges::fill(has_pending_cycle_drive, 0u);
  pending_cycle_drives_by_clk.clear();
  sim_array_view_handles_.clear();
  sim_array_aux_view_handles_.clear();
  active_hdl_mirrors_.clear();
  hdl_mirror_by_src_sig_.clear();
  hdl_mirror_by_src_arr_.clear();
  active_hdl_mirror_eval_.clear();
  hdl_mirror_eval_depth_ = 0u;
  for (ClockingSigHistory& entry : tracked_clocking_history) {
    entry.entries.clear();
  }
  ResetClockingArrayRuntimeOnRestore();
}

bool Kernel::Impl::EvalEventIffGuard(const ir::SimDesign& design, const StateBuffer& state,
                                     const ir::IrExpr* iff_expr, uint64_t now,
                                     ProcessId waiter_proc) {
  if (iff_expr == nullptr) {
    return true;
  }
  static const std::vector<Logic4> kEmptyLocals;
  if (waiter_proc.IsValid() && waiter_proc.Index() < procs.size()) {
    const ObjectId saved_this = current_this_;
    const ProcessId saved_proc = current_proc_;
    const auto* saved_locals_base = current_locals_base_;
    auto* saved_caller_locals = caller_locals_for_calls_;
    auto* saved_shared_cells = current_shared_cells_;
    const auto* saved_local_metas = current_local_metas_;
    const auto* saved_ref_bindings = active_ref_bindings_;
    const std::string_view saved_sub_path = current_subprogram_full_path_;
    const std::optional<uint32_t> saved_sub_id = current_subprogram_id_;

    const bool saved_proc_valid = saved_proc.IsValid() && saved_proc.Index() < procs.size();
    const bool saved_locals_from_proc =
        saved_proc_valid && saved_locals_base == &procs[saved_proc.Index()].locals;
    const bool saved_caller_from_proc =
        saved_proc_valid && saved_caller_locals == &procs[saved_proc.Index()].locals;
    const bool saved_shared_from_proc =
        saved_proc_valid && saved_shared_cells == &procs[saved_proc.Index()].shared_local_cells;
    const bool saved_refs_from_proc =
        saved_proc_valid && saved_ref_bindings == ActiveRefBindingsForProc(saved_proc);

    // Copy waiter locals, shared-cell table, and ref-bindings onto the stack so `procs`
    // reallocation (e.g. from `fork..join_none` inside a function called in `iff_expr`)
    // cannot invalidate pointers held by `EvalExpr` or nested function calls.
    std::vector<Logic4> waiter_locals = procs[waiter_proc.Index()].locals;
    std::vector<uint32_t> waiter_shared = procs[waiter_proc.Index()].shared_local_cells;
    std::vector<std::optional<RefBinding>> waiter_refs;
    if (const auto* rb = ActiveRefBindingsForProc(waiter_proc); rb != nullptr) {
      waiter_refs = *rb;
    }
    const ObjectId waiter_this = procs[waiter_proc.Index()].current_this;

    current_proc_ = waiter_proc;
    current_this_ = waiter_this;
    current_locals_base_ = &waiter_locals;
    caller_locals_for_calls_ = &waiter_locals;
    current_shared_cells_ = &waiter_shared;
    current_local_metas_ = ActiveLocalMetasForProc(design, waiter_proc);
    active_ref_bindings_ = waiter_refs.empty() ? nullptr : &waiter_refs;
    current_subprogram_full_path_ = {};
    current_subprogram_id_.reset();
    for (const auto& fr : std::views::reverse(procs[waiter_proc.Index()].frames)) {
      if (fr.kind == ExecFrame::Kind::kTaskCall && fr.subprogram_id < design.subprograms.size()) {
        current_subprogram_full_path_ = design.subprograms[fr.subprogram_id].full_path;
        current_subprogram_id_ = fr.subprogram_id;
        break;
      }
    }

    const ScopedTemplateContext tmpl_guard(
        *this,
        (waiter_proc.Index() < design.processes.size())
            ? design.ProcessSigTable(design.processes[waiter_proc.Index()])
            : std::span<const SignalId>{},
        (waiter_proc.Index() < design.processes.size())
            ? design.ProcessArrTable(design.processes[waiter_proc.Index()])
            : std::span<const ArrayId>{});
    const EvalVal res = EvalExpr(design, state, *iff_expr, waiter_locals, now, 0u);

    // Sync any side-effecting local updates back to `procs[waiter_proc.Index()]` by index.
    if (waiter_proc.Index() < procs.size()) {
      procs[waiter_proc.Index()].locals = std::move(waiter_locals);
      procs[waiter_proc.Index()].shared_local_cells = std::move(waiter_shared);
    }

    // Re-derive caller pointers by index if they belonged to `saved_proc` so `procs`
    // reallocation never restores dangling addresses.
    current_proc_ = saved_proc;
    current_this_ = saved_this;
    current_locals_base_ =
        saved_locals_from_proc ? &procs[saved_proc.Index()].locals : saved_locals_base;
    caller_locals_for_calls_ =
        saved_caller_from_proc ? &procs[saved_proc.Index()].locals : saved_caller_locals;
    current_shared_cells_ =
        saved_shared_from_proc ? &procs[saved_proc.Index()].shared_local_cells : saved_shared_cells;
    current_local_metas_ = saved_local_metas;
    active_ref_bindings_ =
        saved_refs_from_proc ? ActiveRefBindingsForProc(saved_proc) : saved_ref_bindings;
    current_subprogram_full_path_ = saved_sub_path;
    current_subprogram_id_ = saved_sub_id;
    return res.logic.IsTrue();
  }
  const EvalVal res = EvalExpr(design, state, *iff_expr, kEmptyLocals, now, 0u);
  return res.logic.IsTrue();
}

void Kernel::Impl::OnClockingEventsForSignal(const ir::SimDesign& design, StateBuffer& state,
                                             SignalId sig, const Logic4& old_val,
                                             const Logic4& new_val, uint64_t now) {
  const Bit4 old_lsb = old_val.Bit(0);
  const Bit4 new_lsb = new_val.Bit(0);

  // 1. Sample clocking block inputs on matching clocking events (IEEE 1800-2023 §14.4 / §14.13).
  if (sig.Index() < clockings_by_signal.size() && !clockings_by_signal[sig.Index()].empty()) {
    const StateBuffer& prep =
        (preponed_state.SignalCount() == state.SignalCount()) ? preponed_state : state;
    for (uint32_t cb_idx : clockings_by_signal[sig.Index()]) {
      const ir::SimClockingBlock& cb = design.clockings[cb_idx];
      if (!MatchesEdge(cb.clock_edge, old_lsb, new_lsb) ||
          !EvalEventIffGuard(design, state, cb.iff_expr.get(), now)) {
        continue;
      }
      clocking_last_event_time[cb_idx] = now;
      clocking_has_sampled[cb_idx] = true;
      clocking_sampled_dirty = true;
      auto& sampled_map = clocking_sampled_values[cb_idx];
      bool needs_zero_sample = false;

      for (const auto& [sname, iskew] : cb.input_skews) {
        const auto sit = cb.signals.find(sname);
        if (sit == cb.signals.end()) {
          continue;
        }
        const SignalId csig = ResolveCanonicalSignalAlias(design, sit->second);
        const bool is_zero =
            cb.input_is_zero_skew.contains(sname) && cb.input_is_zero_skew.at(sname);
        if (is_zero) {
          needs_zero_sample = true;
          sampled_map.insert_or_assign(sname, state.ReadEffective(csig).value_or(Logic4::AllX(1)));
        } else if (auto sampled = LookupClockingHistory(csig, now, iskew); sampled.has_value()) {
          sampled_map.insert_or_assign(sname, std::move(*sampled));
        } else {
          // Default `#1step`: Preponed region sampled value captured at clocking event!
          sampled_map.insert_or_assign(sname, prep.ReadEffective(csig).value_or(Logic4::AllX(1)));
        }
      }

      SampleClockingBlockArrays(design, state, prep, cb_idx, now, needs_zero_sample);
      if (needs_zero_sample) {
        if (std::ranges::find(pending_clocking_zero_samples, cb_idx) ==
            pending_clocking_zero_samples.end()) {
          pending_clocking_zero_samples.push_back(cb_idx);
        }
      } else {
        CheckExprEventWaitersForClocking(cb_idx);
      }
    }
  }

  // 2. Advance pending non-blocking intra-assignment cycle drives (`cb.sig <= ##N val;`).
  if (sig.Index() < has_pending_cycle_drive.size() && has_pending_cycle_drive[sig.Index()] != 0u) {
    if (const auto bit = pending_cycle_drives_by_clk.find(sig.raw);
        bit != pending_cycle_drives_by_clk.end()) {
      auto& bucket = bit->second;
      size_t write_idx = 0u;
      for (size_t i = 0u; i < bucket.size(); ++i) {
        PendingCycleDrive& pd = bucket[i];
        if (MatchesEdge(pd.clk_edge, old_lsb, new_lsb) &&
            EvalEventIffGuard(design, state, pd.clk_iff, now)) {
          if (pd.remaining_cycles > 0u) {
            --pd.remaining_cycles;
          }
          if (pd.remaining_cycles == 0u) {
            if (pd.output_skew > 0u) {
              ScheduleClockingSkewWrite(design, state, pd.target_sig, std::move(pd.value),
                                        pd.output_skew, now, pd.driver, pd.slice, pd.net_id,
                                        pd.net_driver);
            } else {
              const bool is_re =
                  pd.is_cb_drive || (pd.driver.IsValid() && pd.driver.Index() < procs.size() &&
                                     procs[pd.driver.Index()].is_reactive);
              auto& q = is_re ? re_nba_signal_queue : nba_signal_queue;
              q.push_back(NbaSignalWrite{.sig = pd.target_sig,
                                         .slice_lsb = pd.slice.has_value()
                                                          ? std::optional<int64_t>(pd.slice->lsb)
                                                          : std::nullopt,
                                         .slice_width = pd.slice.has_value() ? pd.slice->width : 0u,
                                         .value = std::move(pd.value),
                                         .driver = pd.driver,
                                         .net_id = pd.net_id,
                                         .net_driver = pd.net_driver});
            }
            continue;
          }
        }
        if (write_idx != i) {
          bucket[write_idx] = std::move(pd);
        }
        ++write_idx;
      }
      bucket.resize(write_idx);
      if (bucket.empty()) {
        has_pending_cycle_drive[sig.Index()] = 0u;
      }
    } else {
      has_pending_cycle_drive[sig.Index()] = 0u;
    }
    AdvancePendingCycleArrayDrives(design, state, sig, old_lsb, new_lsb, now);
    if (const auto ait = pending_cycle_array_drives_by_clk_.find(sig.raw);
        ait != pending_cycle_array_drives_by_clk_.end() && !ait->second.empty()) {
      has_pending_cycle_drive[sig.Index()] = 1u;
    }
  }
}

void Kernel::Impl::FlushObservedClockingSamples(const ir::SimDesign& design,
                                                const StateBuffer& state) {
  if (pending_clocking_zero_samples.empty()) return;
  std::vector<uint32_t> ready = std::move(pending_clocking_zero_samples);
  pending_clocking_zero_samples.clear();
  for (uint32_t cb_idx : ready) {
    if (cb_idx >= design.clockings.size()) continue;
    const ir::SimClockingBlock& cb = design.clockings[cb_idx];
    auto& sampled_map = clocking_sampled_values[cb_idx];
    for (const auto& [sname, is_zero] : cb.input_is_zero_skew) {
      if (!is_zero) continue;
      if (const auto sit = cb.signals.find(sname); sit != cb.signals.end()) {
        sampled_map.insert_or_assign(sname,
                                     state.ReadEffective(sit->second).value_or(Logic4::AllX(1)));
        clocking_sampled_dirty = true;
      }
    }
    FlushObservedClockingArraySamples(design, state, cb_idx);
    CheckExprEventWaitersForClocking(cb_idx);
  }
}

Kernel::Impl::EvalVal Kernel::Impl::EvalScopeArrayIndex(const ir::SimDesign& design,
                                                        const StateBuffer& state,
                                                        const ir::ScopeArrayIndexIrExpr& arr,
                                                        const std::vector<Logic4>& locals,
                                                        uint64_t now, uint32_t rec_depth) {
  const EvalVal iv = EvalExpr(design, state, *arr.index_expr, locals, now, rec_depth + 1);
  if (!iv.logic.IsKnown()) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(64, false),
                   .runtime_hvl_kind = ir::HvlKind::kVirtualInterface};
  }
  const auto idx =
      static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
  std::optional<size_t> off;
  if (arr.left <= arr.right) {
    if (idx >= arr.left && idx <= arr.right) {
      off = static_cast<size_t>(idx - arr.left);
    }
  } else {
    if (idx <= arr.left && idx >= arr.right) {
      off = static_cast<size_t>(arr.left - idx);
    }
  }
  if (!off.has_value() || *off >= arr.elem_scopes.size()) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(64, false),
                   .runtime_hvl_kind = ir::HvlKind::kVirtualInterface};
  }
  return EvalVal{
      .is_string = false,
      .logic = Logic4::FromU64(64, static_cast<uint64_t>(arr.elem_scopes[*off].raw) + 1u, false),
      .runtime_hvl_kind = ir::HvlKind::kVirtualInterface,
  };
}

Kernel::Impl::EvalVal Kernel::Impl::EvalClockingOrVifFieldRead(const ir::SimDesign& design,
                                                               const StateBuffer& state,
                                                               const ir::ObjFieldReadIrExpr& rd,
                                                               const std::vector<Logic4>& locals,
                                                               uint64_t now, uint32_t rec_depth) {
  const EvalVal base = EvalExpr(design, state, *rd.obj_expr, locals, now, rec_depth + 1);
  const auto raw_handle = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  if (raw_handle == 0u || (raw_handle - 1u) >= design.scopes.size()) {
    return EvalVal{
        .is_string = false, .logic = Logic4::AllX(1), .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  const ScopeId target_scope(raw_handle - 1u);

  // Clocking or virtual-interface unpacked array read (`vif.arr`, `vif.cb.arr`, `cb.arr`).
  if (auto arr_ev = TryEvalClockingOrVifArrayRead(design, state, target_scope, rd, now);
      arr_ev.has_value()) {
    return std::move(*arr_ev);
  }

  // Clocking block read (`cb.sig`, `bus.cb.sig`, `vif.cb.sig`, `ifs[i].cb.sig`).
  if (!rd.clocking_name.empty()) {
    if (const auto cb_opt = LookupScopeClocking(target_scope, rd.clocking_name);
        cb_opt.has_value()) {
      const uint32_t cb_idx = *cb_opt;
      const ir::SimClockingBlock& cb = design.clockings[cb_idx];
      const auto sig_hk = [&](SignalId sid) noexcept {
        return (sid.IsValid() && sid.Index() < design.signals.size())
                   ? design.signals[sid.Index()].hvl_kind
                   : ir::HvlKind::kNone;
      };
      const auto sit = cb.signals.find(rd.field_name);
      const ir::HvlKind fhk = (sit != cb.signals.end()) ? sig_hk(sit->second) : ir::HvlKind::kNone;
      auto read_sig = [&](const StateBuffer& buf) {
        return EvalVal{.is_string = false,
                       .logic = ReadEffectiveSignal(buf, sit->second).value_or(Logic4::AllX(1)),
                       .runtime_hvl_kind = fhk};
      };
      if (sva_read_overlay_ != nullptr && sit != cb.signals.end()) {
        return read_sig(state);
      }
      if (in_sampled_func_ && sva_read_overlay_ == nullptr && sva_history_shift_ == 0u) {
        if (cb_idx < preponed_clocking_has_sampled.size() &&
            preponed_clocking_has_sampled[cb_idx]) {
          const auto& pmap = preponed_clocking_sampled_values[cb_idx];
          if (const auto vit = pmap.find(rd.field_name); vit != pmap.end()) {
            return EvalVal{.is_string = false, .logic = vit->second, .runtime_hvl_kind = fhk};
          }
        }
        if (sit != cb.signals.end()) {
          return read_sig(state);
        }
      }
      const bool is_zero =
          cb.input_is_zero_skew.contains(rd.field_name) && cb.input_is_zero_skew.at(rd.field_name);
      if (is_zero && sva_history_shift_ == 0u && clocking_has_sampled[cb_idx] &&
          clocking_last_event_time[cb_idx] == now && sit != cb.signals.end() &&
          std::ranges::find(pending_clocking_zero_samples, cb_idx) !=
              pending_clocking_zero_samples.end()) {
        return read_sig(state);
      }
      if (sva_history_shift_ == 0u && cb_idx < clocking_has_sampled.size() &&
          clocking_has_sampled[cb_idx]) {
        const auto& smap = clocking_sampled_values[cb_idx];
        if (const auto vit = smap.find(rd.field_name); vit != smap.end()) {
          return EvalVal{.is_string = false, .logic = vit->second, .runtime_hvl_kind = fhk};
        }
      }
      if (sit != cb.signals.end()) {
        const StateBuffer& src_buf = (rd.preponed_sample && !is_zero && sva_history_shift_ == 0u &&
                                      preponed_state.SignalCount() == state.SignalCount())
                                         ? preponed_state
                                         : state;
        return read_sig(src_buf);
      }
    }
  }

  // Plain dynamic interface-array signal read (`ifs[i].sig`).
  if (const SignalId sid = LookupScopeSignal(target_scope, rd.field_name); sid.IsValid()) {
    const ir::SimSignal& smeta = design.signals[sid.Index()];
    if (smeta.hvl_kind == ir::HvlKind::kString) {
      return EvalVal{.is_string = true,
                     .logic = Logic4::Zero(1),
                     .str = ReadStringSignal(state, sid),
                     .runtime_hvl_kind = ir::HvlKind::kString};
    }
    Logic4 lv = ReadEffectiveSignal(state, sid).value_or(Logic4::AllX(1));
    if (smeta.is_real) {
      return EvalVal{.is_string = false,
                     .is_real = true,
                     .real_val = std::bit_cast<double>(lv.Resize(64, false).ToU64().value_or(0)),
                     .logic = std::move(lv),
                     .runtime_hvl_kind = smeta.hvl_kind};
    }
    return EvalVal{
        .is_string = false,
        .logic = std::move(lv),
        .runtime_hvl_kind = smeta.hvl_kind,
    };
  }
  if (const ScopeId cid = LookupScopeChild(target_scope, rd.field_name); cid.IsValid()) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(64, static_cast<uint64_t>(cid.raw) + 1u, false),
                   .runtime_hvl_kind = ir::HvlKind::kVirtualInterface};
  }
  return EvalVal{
      .is_string = false, .logic = Logic4::AllX(1), .runtime_hvl_kind = ir::HvlKind::kNone};
}

bool Kernel::Impl::ResolveClockingSliceWrite(const ir::SimDesign& design, const StateBuffer& state,
                                             SignalId sig,
                                             const ir::OptionalBox<ir::BitSliceTarget>& slice_box,
                                             const Logic4& rhs, const std::vector<Logic4>& locals,
                                             uint64_t now, std::optional<ClockingSlice>& out_slice,
                                             Logic4& out_val) {
  out_slice = std::nullopt;
  out_val = rhs;
  if (!slice_box.has_value()) return true;
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) return false;
  const uint32_t sig_w = design.signals[sig.Index()].width;
  const ResolvedBitSlice r = ResolveBitSliceChain(*slice_box, sig_w, [&](const ir::IrExpr& e) {
    return EvalExpr(design, state, e, locals, now, 0).logic;
  });
  if (r.unknown) return false;
  const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo,
                                 std::min<int64_t>(r.clip_hi, static_cast<int64_t>(sig_w)));
  if (!cl.has_value()) return false;
  if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
    out_val = ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset, cl->write_width, false);
  }
  out_slice = ClockingSlice{.lsb = static_cast<int64_t>(cl->dst_bit_offset), .width = cl->write_width};
  return true;
}

void Kernel::Impl::ScheduleClockingSkewWrite(const ir::SimDesign& design, StateBuffer& state,
                                             SignalId sig, Logic4 val, uint64_t delay, uint64_t now,
                                             ProcessId driver, std::optional<ClockingSlice> slice,
                                             NetId net_id, DriverId net_driver) {
  (void)design;
  (void)state;
  const uint64_t target_time = (delay > std::numeric_limits<uint64_t>::max() - now)
                                   ? std::numeric_limits<uint64_t>::max()
                                   : (now + delay);
  // IEEE 1800-2023 §14.16.2: skewed clocking output drives commit in Re-NBA at `t + skew`.
  time_wheel[target_time].EnsureExtras().delayed_re_nba_signals.push_back(NbaSignalWrite{
      .sig = sig,
      .slice_lsb = slice.has_value() ? std::optional<int64_t>(slice->lsb) : std::nullopt,
      .slice_width = slice.has_value() ? slice->width : 0u,
      .value = std::move(val),
      .driver = driver,
      .net_id = net_id,
      .net_driver = net_driver,
  });
}

bool Kernel::Impl::CommitClockingObjFieldWrite(const ir::SimDesign& design, StateBuffer& state,
                                               const ir::ObjFieldLval& target, const Logic4& rhs,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               ProcessId driver, bool is_nba,
                                               std::optional<std::string_view> rhs_str,
                                               uint64_t delay_ticks, ir::HvlKind rhs_hvl_kind) {
  const bool is_vif_arr = (target.clocking_name == "$vif_arr");
  const bool is_cb = !target.clocking_name.empty() && !is_vif_arr;
  const bool is_arr = std::holds_alternative<ir::ScopeArrayIndexIrExpr>(target.obj_expr->node);
  if (!is_cb && !is_arr && !is_vif_arr) {
    return false;
  }
  const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
  const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) {
    return true;
  }
  const ScopeId target_scope(raw_h - 1u);
  if (!target.slice.has_value() &&
      CommitClockingOrVifWholeArrayWrite(design, state, target_scope, target, rhs, rhs_hvl_kind,
                                         locals, now, driver, is_nba, delay_ticks)) {
    return true;
  }

  auto commit_sliced = [&](SignalId sig, uint64_t oskew, bool force_re_nba, NetId nid,
                           DriverId ndrv) {
    std::optional<ClockingSlice> slice;
    Logic4 write_val = rhs;
    if (!ResolveClockingSliceWrite(design, state, sig, target.slice, rhs, locals, now, slice,
                                   write_val)) {
      return;
    }
    const uint64_t total_delay = (delay_ticks > std::numeric_limits<uint64_t>::max() - oskew)
                                     ? std::numeric_limits<uint64_t>::max()
                                     : (delay_ticks + oskew);
    if (total_delay > 0u) {
      ScheduleClockingSkewWrite(design, state, sig, std::move(write_val), total_delay, now, driver,
                                slice, nid, ndrv);
    } else {
      NbaSignalWrite nw{.sig = sig,
                        .slice_lsb = slice ? std::optional<int64_t>(slice->lsb) : std::nullopt,
                        .slice_width = slice ? slice->width : 0u,
                        .value = std::move(write_val),
                        .driver = driver,
                        .net_id = nid,
                        .net_driver = ndrv};
      if (is_nba) {
        const bool is_re = force_re_nba || (driver.IsValid() && driver.Index() < procs.size() &&
                                            procs[driver.Index()].is_reactive);
        (is_re ? re_nba_signal_queue : nba_signal_queue).push_back(std::move(nw));
      } else {
        CommitNbaSignalWrite(design, state, nw);
      }
    }
  };

  if (is_cb) {
    if (const auto cb_opt = LookupScopeClocking(target_scope, target.clocking_name);
        cb_opt.has_value()) {
      const uint32_t cb_idx = *cb_opt;
      const ir::SimClockingBlock& cb = design.clockings[cb_idx];
      const auto sit = cb.signals.find(target.field_name);
      if (sit == cb.signals.end()) return true;
      uint64_t oskew = cb.output_skew;
      if (const auto oit = cb.output_skews.find(target.field_name); oit != cb.output_skews.end())
        oskew = oit->second;
      NetId nid = NetId::Invalid();
      DriverId ndrv = DriverId::Invalid();
      if (const auto nit = cb.output_net_drivers.find(target.field_name);
          nit != cb.output_net_drivers.end()) {
        nid = nit->second.first;
        ndrv = nit->second.second;
      }
      // IEEE 1800-2023 §14.16.2: off-edge clocking drives defer to the next clocking event.
      const SignalId cb_clk = ResolveCanonicalSignalAlias(design, cb.clock_sig);
      const SignalId cb_tgt = ResolveCanonicalSignalAlias(design, sit->second);
      if (is_nba && delay_ticks == 0u && !IsAtClockingEvent(cb_idx, now) && cb_clk.IsValid()) {
        std::optional<ClockingSlice> slice;
        Logic4 write_val = rhs;
        if (ResolveClockingSliceWrite(design, state, cb_tgt, target.slice, rhs, locals, now, slice,
                                      write_val)) {
          EnqueuePendingCycleSignalDrive(cb_clk, cb.clock_edge, cb.iff_expr.get(), 1u, cb_tgt,
                                         oskew, slice, std::move(write_val), driver, nid, ndrv,
                                         /*is_cb_drive=*/true);
        }
        return true;
      }
      commit_sliced(cb_tgt, oskew, /*force_re_nba=*/true, nid, ndrv);
      return true;
    }
    return true;
  }

  // Dynamic interface-array direct signal write (`ifs[i].sig = val;` / `ifs[i].sig <= val;`).
  if (const SignalId sid = LookupScopeSignal(target_scope, target.field_name); sid.IsValid()) {
    if (!target.slice.has_value() && !is_nba && rhs_str.has_value() &&
        design.signals[sid.Index()].hvl_kind == ir::HvlKind::kString) {
      if (sid.Index() >= string_signals.size()) {
        string_signals.resize(sid.Index() + 1u);
      }
      string_signals[sid.Index()] = std::string(*rhs_str);
    } else {
      commit_sliced(sid, 0u, /*force_re_nba=*/false, NetId::Invalid(), DriverId::Invalid());
    }
  }
  return true;
}

void Kernel::Impl::ScheduleIntraCycleDrive(const ir::SimDesign& design, StateBuffer& state,
                                           const ir::AssignIrStmt& stmt, const Logic4& rhs,
                                           const std::vector<Logic4>& locals, uint64_t now,
                                           ProcessId driver) {
  const EvalVal cv = EvalExpr(design, state, *stmt.intra->cycle_delay, locals, now, 0);
  const uint64_t cycles = cv.logic.ToU64().value_or(0);
  const ir::HvlKind rhs_hk =
      (stmt.rhs != nullptr) ? InferReceiverHvlKind(design, *stmt.rhs) : ir::HvlKind::kNone;
  if (TryScheduleIntraCycleVifArrayDrive(design, state, stmt, rhs, rhs_hk, locals, now, cycles))
    return;
  SignalId target_sig = SignalId::Invalid();
  uint64_t oskew = 0;
  SignalId clk_sig = stmt.intra->cycle_clk;
  ir::IrEdge clk_edge = stmt.intra->cycle_edge;
  const ir::IrExpr* clk_iff = nullptr;
  NetId nid = NetId::Invalid();
  DriverId ndrv = DriverId::Invalid();
  bool is_cb_drive = false;
  std::optional<uint32_t> cb_idx;
  const ir::OptionalBox<ir::BitSliceTarget>* slice_box = nullptr;

  if (const auto* sl = std::get_if<ir::SignalLval>(&stmt.lhs.target); sl != nullptr) {
    target_sig = sl->signal;
    oskew = sl->ClockingSkew();
    slice_box = &sl->slice;
    if (sl->clocking != nullptr) {
      is_cb_drive = true;
      nid = sl->clocking->net_id;
      ndrv = sl->clocking->net_driver;
      if (const auto cbid = sl->clocking->block_id;
          cbid.has_value() && *cbid < design.clockings.size()) {
        cb_idx = *cbid;
        clk_sig = design.clockings[*cbid].clock_sig;
        clk_edge = design.clockings[*cbid].clock_edge;
        clk_iff = design.clockings[*cbid].iff_expr.get();
      }
    }
  } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(stmt.lhs.target); ofl != nullptr) {
    slice_box = &ofl->slice;
    const EvalVal base = EvalExpr(design, state, *ofl->obj_expr, locals, now, 0);
    const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
    if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
      const ScopeId sc_id(raw_h - 1u);
      if (!ofl->clocking_name.empty()) {
        if (const auto cb_opt = LookupScopeClocking(sc_id, ofl->clocking_name);
            cb_opt.has_value()) {
          cb_idx = *cb_opt;
          const ir::SimClockingBlock& cb = design.clockings[*cb_opt];
          is_cb_drive = true;
          clk_sig = cb.clock_sig;
          clk_edge = cb.clock_edge;
          clk_iff = cb.iff_expr.get();
          if (const auto sit = cb.signals.find(ofl->field_name); sit != cb.signals.end()) {
            target_sig = sit->second;
          }
          oskew = cb.output_skews.contains(ofl->field_name) ? cb.output_skews.at(ofl->field_name)
                                                            : cb.output_skew;
          if (const auto nit = cb.output_net_drivers.find(ofl->field_name);
              nit != cb.output_net_drivers.end()) {
            nid = nit->second.first;
            ndrv = nit->second.second;
          }
        }
      } else if (const SignalId sid = LookupScopeSignal(sc_id, ofl->field_name); sid.IsValid()) {
        target_sig = sid;
        oskew = ofl->clocking_skew;
      }
    }
  }

  target_sig = ResolveCanonicalSignalAlias(design, target_sig);
  clk_sig = ResolveCanonicalSignalAlias(design, clk_sig);
  if (!target_sig.IsValid()) return;
  std::optional<ClockingSlice> slice;
  Logic4 write_val = rhs;
  if (slice_box != nullptr && !ResolveClockingSliceWrite(design, state, target_sig, *slice_box, rhs,
                                                         locals, now, slice, write_val)) {
    return;
  }
  uint64_t eff_cycles = cycles;
  if (eff_cycles == 0u && is_cb_drive && cb_idx.has_value() && !IsAtClockingEvent(*cb_idx, now)) {
    eff_cycles = 1u;
  }
  if (eff_cycles == 0u || !clk_sig.IsValid()) {
    if (oskew > 0u) {
      ScheduleClockingSkewWrite(design, state, target_sig, std::move(write_val), oskew, now, driver,
                                slice, nid, ndrv);
    } else {
      const bool is_re = is_cb_drive || (driver.IsValid() && driver.Index() < procs.size() &&
                                         procs[driver.Index()].is_reactive);
      auto& q = is_re ? re_nba_signal_queue : nba_signal_queue;
      q.push_back(NbaSignalWrite{
          .sig = target_sig,
          .slice_lsb = slice.has_value() ? std::optional<int64_t>(slice->lsb) : std::nullopt,
          .slice_width = slice.has_value() ? slice->width : 0u,
          .value = std::move(write_val),
          .driver = driver,
          .net_id = nid,
          .net_driver = ndrv});
    }
    return;
  }
  EnqueuePendingCycleSignalDrive(clk_sig, clk_edge, clk_iff, eff_cycles, target_sig, oskew, slice,
                                 std::move(write_val), driver, nid, ndrv, is_cb_drive);
}

bool Kernel::Impl::RegisterDynamicClockingWaiter(const ir::SimDesign& design,
                                                 const StateBuffer& state, ProcessId pid,
                                                 const ir::DynamicSensitivity& dev,
                                                 const std::vector<Logic4>& locals, uint64_t now) {
  if (dev.clocking_name.empty() || dev.target_expr == nullptr) {
    return false;
  }
  const EvalVal base = EvalExpr(design, state, *dev.target_expr, locals, now, 0);
  const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) {
    return true;
  }
  const ScopeId target_scope(raw_h - 1u);
  if (const auto cb_opt = LookupScopeClocking(target_scope, dev.clocking_name);
      cb_opt.has_value()) {
    const ir::SimClockingBlock& cb = design.clockings[*cb_opt];
    const SignalId cb_clk = ResolveCanonicalSignalAlias(design, cb.clock_sig);
    RegisterDynamicWaiter(pid, cb_clk, cb.clock_edge, dev.iff_expr.get(), cb.iff_expr.get(),
                          /*wake_in_observed=*/true);
  }
  return true;
}

}  // namespace svpp::sim
