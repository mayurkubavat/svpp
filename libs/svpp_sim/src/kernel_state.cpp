// =============================================================================
// kernel_state.cpp — Signal/Net/Array Commit, Fanout Wakeup & Container Cloning
// =============================================================================

/// @file kernel_state.cpp
/// @brief Implements signal/net/array state commits, fanout notification
///        (`OnSignalChanged`), clocking-skew scheduling, and value-semantic
///        container cloning (`CloneContainerIfNeeded`, `EvalQueueConcatToHandle`).

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <ranges>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::RecordClockingHistory(uint64_t t, const StateBuffer& st) {
  RecordClockingArrayHistory(t, st);
  if (!track_clocking_history) return;
  for (ClockingSigHistory& entry : tracked_clocking_history) {
    const auto v = st.ReadEffective(entry.sig);
    if (!v.has_value()) continue;
    auto& hist = entry.entries;
    if (!hist.empty() && hist.back().first == t) hist.back().second = *v;
    else if (hist.empty() || !EvalCaseEq(hist.back().second, *v, false).IsTrue())
      hist.emplace_back(t, *v);
    const uint64_t cutoff = (t >= entry.max_skew) ? (t - entry.max_skew) : 0u;
    while (hist.size() >= 2u && hist[1].first <= cutoff) hist.pop_front();
  }
}

void Kernel::Impl::CommitSignalWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                     const Logic4& new_val, ProcessId driver) {
  const bool from_net = in_net_commit_;
  in_net_commit_ = false;
  if (xprop_overlay_ != nullptr) {
    RecordXPropOverlaySigWrite(design, state, sig, new_val, std::nullopt, 0u, false);
    return;
  }
  if (!proc_assigns.empty() && !in_proc_assign_commit_ && proc_assigns.contains(sig.raw)) {
    return;
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  if (!from_net && meta.backing_net.IsValid()) InvalidateNetDirectWrite(design, sig);
  if (!meta.four_state && !new_val.IsKnown()) {
    WarnTwoStateXLoss(design, meta.full_path, sig, std::nullopt, new_val,
                      owner_kernel_ != nullptr ? owner_kernel_->now_ : 0u);
  }
  const bool exact = (new_val.Width() == meta.width && (meta.four_state || new_val.IsKnown()));
  Logic4 sized_buf;
  const Logic4* val_ptr = &new_val;
  if (!exact) {
    sized_buf = ResizeForAssign(new_val, meta.width, meta.is_signed);
    if (!meta.four_state) sized_buf = sized_buf.ToTwoState();
    val_ptr = &sized_buf;
  }
  const size_t sidx = sig.Index();
  const uint8_t hflags =
      (sidx < signal_hook_flags_.size()) ? signal_hook_flags_[sidx] : static_cast<uint8_t>(0xFFu);
  if (gate_switch != nullptr && !in_gate_switch_commit_ && driver.IsValid() &&
      (hflags & kHookGlsOrGateSwitch) != 0u) {
    const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
    if (InterceptGateSwitchDirectWrite(state, sig, *val_ptr, driver, cur_now)) return;
  }
  if (HasNoSignalObservers(sig) && (hflags & ~kHookStaticFanout) == 0u) [[likely]] {
    const auto changed = state.Deposit(sig, *val_ptr);
    if (changed.has_value() && *changed && (hflags & kHookStaticFanout) != 0u) {
      for (ProcessId pid : static_fanout[sidx]) {
        if (pid != driver) EnqueueActive(pid);
      }
    }
    return;
  }
  Logic4 prev, cur;
  const auto changed = CommitOrInterceptGls(design, state, sig, *val_ptr, prev, cur, driver);
  if (!changed.has_value() || !*changed) return;
  OnSignalChanged(sig, prev, cur, driver);
}

void Kernel::Impl::InitNetFastPathsAndMemberTables(const ir::SimDesign& design,
                                                   const StateBuffer& state) {
  const size_t n_nets = design.nets.size();
  net_disjoint_state_.assign(n_nets, 0u);
  net_resolved_clean_.assign(n_nets, 0u);
  std::vector<std::pair<uint32_t, uint32_t>> ranges;
  for (size_t ni = 0u; ni < n_nets; ++ni) {
    const ir::SimNet& net = design.nets[ni];
    if (net.kind != NetKind::kWire || net.resolution_fn.has_value() || net.is_real ||
        !net.signal.IsValid() || net.signal.Index() >= design.signals.size() ||
        (gls_timing != nullptr && gls_timing->IsTimedSignal(net.signal))) {
      continue;
    }
    const bool four_s = design.signals[net.signal.Index()].four_state;
    const Logic4 undriven = four_s ? Logic4::AllZ(net.width, false) : Logic4::Zero(net.width, false);
    const bool starts_undriven = state.DrivenEqualsUnchecked(net.signal, undriven);
    if (starts_undriven) net_resolved_clean_[ni] = 1u;
    if (net.drivers.size() <= 1u) continue;
    ranges.clear();
    ranges.reserve(net.drivers.size());
    bool valid = true;
    for (const ir::NetDriverSlot& ds : net.drivers) {
      if (ds.width == 0u || ds.bit_lsb > net.width || ds.width > net.width - ds.bit_lsb) {
        valid = false;
        break;
      }
      ranges.emplace_back(ds.bit_lsb, ds.bit_lsb + ds.width);
    }
    if (!valid) continue;
    std::ranges::sort(ranges);
    for (size_t k = 1u; k < ranges.size(); ++k) {
      if (ranges[k].first < ranges[k - 1u].second) {
        valid = false;
        break;
      }
    }
    if (valid) net_disjoint_state_[ni] = starts_undriven ? 2u : 1u;
  }
  scope_non_none_member_kind_.clear();
  for (const ir::SimScope& sc : design.scopes) {
    for (ScopeId cid : sc.children) {
      if (cid.IsValid() && cid.Index() < design.scopes.size())
        scope_non_none_member_kind_.try_emplace(design.scopes[cid.Index()].name,
                                                ir::HvlKind::kVirtualInterface);
    }
  }
  for (const ir::SimScope& sc : design.scopes) {
    for (SignalId sid : sc.signals) {
      if (!sid.IsValid() || sid.Index() >= design.signals.size()) continue;
      const ir::SimSignal& sig = design.signals[sid.Index()];
      if (sig.hvl_kind != ir::HvlKind::kNone && LookupScopeSignal(sc.id, sig.name) == sid)
        scope_non_none_member_kind_.try_emplace(sig.name, sig.hvl_kind);
    }
  }
  class_non_none_field_kind_.clear();
  for (const ir::SimClassDef& cdef : design.classes) {
    for (size_t fi = 0u; fi < cdef.fields.size(); ++fi) {
      const ir::ClassFieldMeta& fld = cdef.fields[fi];
      if (fld.hvl_kind == ir::HvlKind::kNone) continue;
      if (const auto fit = cdef.field_index.find(fld.name);
          fit != cdef.field_index.end() && fit->second == fi)
        class_non_none_field_kind_.try_emplace(fld.name, fld.hvl_kind);
    }
  }
}

void Kernel::Impl::OnSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                                   ProcessId driver) {
  const auto fan_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
  if (sig.Index() < lp_prev_state.size()) {
    lp_prev_state[sig.Index()] = new_val;
  }
  if (const bool want_vc = HookWantsSignalChanges();
      owner_kernel_ != nullptr && (want_vc || vcd.IsOpen())) {
    const auto wv_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    if (want_vc) {
      owner_kernel_->hook_->OnValueChange(owner_kernel_->now_, current_delta, sig, new_val, driver);
    }
    if (vcd.IsOpen()) {
      vcd.RecordChange(owner_kernel_->now_, sig, new_val);
    }
    if (phase_profile_enabled_) [[unlikely]] {
      phase_stats_.wave_dump_ns +=
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - wv_t0)
                                    .count());
      ++phase_stats_.wave_dump_calls;
    }
  }
  if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
    owner_kernel_->code_cov_->RecordSignalChange(sig, old_val, new_val);
  }

  const size_t sidx = sig.Index();
  const uint8_t hflags =
      (sidx < signal_hook_flags_.size()) ? signal_hook_flags_[sidx] : static_cast<uint8_t>(0xFFu);
  if (hflags != 0u) {
    // Wake static fanout (continuous assigns, gates, always_comb).
    // IEEE 1800-2023 §9.2.2.2: an `always_comb` process does not self-trigger on its own
    // intermediate blocking writes within the same activation.
    if ((hflags & kHookStaticFanout) != 0u) {
      for (ProcessId pid : static_fanout[sidx]) {
        if (pid == driver) {
          continue;
        }
        EnqueueActive(pid);
      }
    }
    if ((hflags & kHookCondWaiter) != 0u && sidx < cond_waiters_by_sig_.size() &&
        !cond_waiters_by_sig_[sidx].empty()) {
      MarkCondWaitersDirtyForSignal(sig);
    }

    // Record sampled-value clock edge for procedural `$past`/`$rose`/`$fell`/`$stable`/`$changed`.
    if ((hflags & kHookSampledClock) != 0u) {
      RecordSampledClockEdge(sig, old_val, new_val);
    }

    // Lazy edge classification computed once only when an edge-sensitive hook is present.
    const bool need_edge = (hflags & (kHookSva | kHookStaticEdge)) != 0u;
    const Bit4 old_lsb = need_edge ? old_val.Bit(0) : Bit4::kZero;
    const Bit4 new_lsb = need_edge ? new_val.Bit(0) : Bit4::kZero;
    const bool is_pos = need_edge && MatchesEdge(ir::IrEdge::kPosedge, old_lsb, new_lsb);
    const bool is_neg = need_edge && !is_pos && MatchesEdge(ir::IrEdge::kNegedge, old_lsb, new_lsb);

    // Evaluate true asynchronous `disable iff`/`accept_on`/`reject_on` aborts and edge-split SVAs.
    if ((hflags & kHookSva) != 0u && owner_kernel_ != nullptr) {
      CheckAsyncSvaAbortsForSignal(owner_kernel_->design_, owner_kernel_->state_, sig,
                                   owner_kernel_->now_);
      if (sidx < sva_by_clock.size() && !sva_by_clock[sidx].Empty()) {
        const SvaClockBuckets& sb = sva_by_clock[sidx];
        if (is_pos && !sb.posedge.empty()) {
          RecordFiredSvaClock(sig, ir::IrEdge::kPosedge);
          for (uint32_t aid : sb.posedge) {
            QueuePendingSvaTick(aid);
          }
        } else if (is_neg && !sb.negedge.empty()) {
          RecordFiredSvaClock(sig, ir::IrEdge::kNegedge);
          for (uint32_t aid : sb.negedge) {
            QueuePendingSvaTick(aid);
          }
        }
        if (!sb.other.empty()) {
          for (const auto& [aid, edge] : sb.other) {
            if (MatchesEdge(edge, old_lsb, new_lsb)) {
              RecordFiredSvaClock(sig, edge);
              QueuePendingSvaTick(aid);
            }
          }
        }
      }
    }

    // Schedule event-triggered `covergroup @(event)` and clocking block events.
    if ((hflags & kHookEventCovOrClocking) != 0u && owner_kernel_ != nullptr) {
      if (sidx < event_cov_by_signal_.size() && !event_cov_by_signal_[sidx].empty()) {
        const Bit4 cov_old = old_val.Bit(0);
        const Bit4 cov_new = new_val.Bit(0);
        const size_t initial_count = event_cov_by_signal_[sidx].size();
        for (size_t ti = 0; ti < initial_count && ti < event_cov_by_signal_[sidx].size(); ++ti) {
          const EventCovTrigger trig = event_cov_by_signal_[sidx][ti];
          if (trig.cg_id >= owner_kernel_->design_.covergroups.size()) {
            continue;
          }
          const ir::SimCovergroup& scg = owner_kernel_->design_.covergroups[trig.cg_id];
          for (const ir::Sensitivity& sens : scg.event_sensitivity) {
            if (sens.signal != sig || !MatchesEdge(sens.edge, cov_old, cov_new)) {
              continue;
            }
            const bool iff_ok = sens.iff_expr == nullptr ||
                                EvalEventIffGuard(owner_kernel_->design_, owner_kernel_->state_,
                                                  sens.iff_expr.get(), owner_kernel_->now_);
            if (iff_ok) {
              QueuePendingCovSample(trig.cg_handle);
              break;
            }
          }
        }
      }
      const auto cw_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                : std::chrono::steady_clock::time_point{};
      OnClockingEventsForSignal(owner_kernel_->design_, owner_kernel_->state_, sig, old_val,
                                new_val, owner_kernel_->now_);
      if (phase_profile_enabled_) [[unlikely]] {
        phase_stats_.active_clocking_wakeup_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - cw_t0)
                .count());
        ++phase_stats_.active_clocking_wakeup_calls;
      }
    }

    if ((hflags & kHookDynamicWaiterOrAssignForce) != 0u && owner_kernel_ != nullptr) {
      ReevalProcAssignsOnDepChange(owner_kernel_->design_, owner_kernel_->state_, sig, owner_kernel_->now_);
      ReevalDynamicForcesOnDepChange(owner_kernel_->design_, owner_kernel_->state_, sig, owner_kernel_->now_);
      if (!active_hdl_mirrors_.empty()) PropagateHdlMirrorsOnSignalChange(owner_kernel_->design_, owner_kernel_->state_, sig);
    }

    // Wake edge-split persistent static waiters (`always`/`always_ff` top-level event waits).
    if ((hflags & kHookStaticEdge) != 0u && sidx < static_edge_fanout_.size()) {
      const StaticEdgeFanoutBuckets& sb = static_edge_fanout_[sidx];
      const bool pre_ambig = (old_lsb == Bit4::kX || old_lsb == Bit4::kZ || new_lsb == Bit4::kX ||
                              new_lsb == Bit4::kZ);
      auto dispatch_static = [&](const std::vector<StaticEdgeWaiter>& list, bool check_edge) {
        for (const StaticEdgeWaiter& sw : list) {
          if (check_edge && !MatchesEdge(sw.edge, old_lsb, new_lsb)) {
            continue;
          }
          if (in_comb_wave_commit_ && sw.proc == driver) {
            continue;
          }
          if (!sw.proc.IsValid() || sw.proc.Index() >= procs.size()) {
            continue;
          }
          ProcRuntime& pr = procs[sw.proc.Index()];
          if (pr.IsTerminal() || !pr.waiting_on_static_event ||
              !pr.IsBlockedOn(ProcWaitKind::kEvent)) {
            continue;
          }
          const bool iff_ok = sw.iff_expr == nullptr || owner_kernel_ == nullptr ||
                              EvalEventIffGuard(owner_kernel_->design_, owner_kernel_->state_,
                                                sw.iff_expr, owner_kernel_->now_, sw.proc);
          if (!iff_ok) {
            continue;
          }
          ProcRuntime& pr_after = procs[sw.proc.Index()];
          if (pr_after.IsTerminal() || !pr_after.waiting_on_static_event ||
              !pr_after.IsBlockedOn(ProcWaitKind::kEvent)) {
            continue;
          }
          const bool is_ambig = check_edge ? IsAmbiguousEdge(sw.edge, old_lsb, new_lsb) : pre_ambig;
          if (is_ambig) {
            pr_after.pending_ambiguous_edge = true;
          } else {
            pr_after.pending_definite_edge = true;
          }
          if (owner_kernel_ != nullptr &&
              pr_after.last_deferred_assert_time == owner_kernel_->now_) {
            FlushDeferredAssertionsForProcess(sw.proc);
          }
          (void)WakeBlockedProcess(sw.proc);
        }
      };
      auto dispatch_batch_ff = [&](const std::vector<ProcessId>& list, ir::IrEdge edge) {
        if (!static_edges_armed_) {
          return;
        }
        if (debugger.HasActiveBreakpoints()) {
          for (ProcessId pid : list) {
            if (!pid.IsValid() || pid.Index() >= procs.size()) {
              continue;
            }
            ProcRuntime& pr = procs[pid.Index()];
            if (pr.IsTerminal() || !pr.waiting_on_static_event ||
                !pr.IsBlockedOn(ProcWaitKind::kEvent)) {
              continue;
            }
            if (pre_ambig) {
              pr.pending_ambiguous_edge = true;
            } else {
              pr.pending_definite_edge = true;
            }
            (void)WakeBlockedProcess(pid);
          }
          return;
        }
        QueuePendingFfBatch(sig, edge, pre_ambig);
      };
      if (is_pos) {
        if (!sb.batch_ff_posedge.empty()) {
          dispatch_batch_ff(sb.batch_ff_posedge, ir::IrEdge::kPosedge);
        }
        if (!sb.posedge.empty()) {
          dispatch_static(sb.posedge, false);
        }
      } else if (is_neg) {
        if (!sb.batch_ff_negedge.empty()) {
          dispatch_batch_ff(sb.batch_ff_negedge, ir::IrEdge::kNegedge);
        }
        if (!sb.negedge.empty()) {
          dispatch_static(sb.negedge, false);
        }
      }
      if (!sb.other.empty()) {
        dispatch_static(sb.other, true);
      }
    }

    // Wake dynamic event waiters (`@(posedge clk)`, `@(negedge rst)`, `@(*)`).
    // Snapshot waiters out of `dynamic_waiters[sig]` first so side effects inside
    // `EvalEventIffGuard` cannot invalidate iterators on vector reallocation.
    const uint8_t cur_hflags =
        (sidx < signal_hook_flags_.size()) ? signal_hook_flags_[sidx] : hflags;
    if ((cur_hflags & kHookDynamicWaiterOrAssignForce) != 0u && !dynamic_waiters[sidx].empty()) {
      const Bit4 dw_old = old_val.Bit(0);
      const Bit4 dw_new = new_val.Bit(0);
      std::vector<DynamicWaiter> snapshot = std::move(dynamic_waiters[sidx]);
      dynamic_waiters[sidx].clear();
      std::vector<DynamicWaiter> remaining;
      remaining.reserve(snapshot.size());
      for (const DynamicWaiter& w : snapshot) {
        if (!w.proc.IsValid() || w.proc.Index() >= procs.size()) {
          continue;
        }
        const auto is_waiting_dyn = [&](ProcessId p) noexcept {
          return procs[p.Index()].wait_gen == w.wait_gen &&
                 (procs[p.Index()].IsBlockedOn(ProcWaitKind::kEvent) ||
                  procs[p.Index()].IsBlockedOn(ProcWaitKind::kCycleDelay));
        };
        if (!is_waiting_dyn(w.proc)) {
          continue;
        }
        const bool edge_ok = MatchesEdge(w.edge, dw_old, dw_new);
        const bool cb_iff_ok = !edge_ok || w.cb_iff_expr == nullptr || owner_kernel_ == nullptr ||
                               EvalEventIffGuard(owner_kernel_->design_, owner_kernel_->state_,
                                                 w.cb_iff_expr, owner_kernel_->now_);
        const bool iff_ok = !edge_ok || !cb_iff_ok || w.iff_expr == nullptr ||
                            owner_kernel_ == nullptr ||
                            EvalEventIffGuard(owner_kernel_->design_, owner_kernel_->state_,
                                              w.iff_expr, owner_kernel_->now_, w.proc);
        if (edge_ok && cb_iff_ok && iff_ok) {
          if (w.wake_in_observed) {
            if (is_waiting_dyn(w.proc)) {
              pending_clocking_event_waiters.push_back(
                  PendingClockingWake{.proc = w.proc, .wait_gen = w.wait_gen});
            }
          } else {
            const bool is_ambig = IsAmbiguousEdge(w.edge, dw_old, dw_new);
            if (is_waiting_dyn(w.proc)) {
              if (is_ambig) {
                procs[w.proc.Index()].pending_ambiguous_edge = true;
              } else {
                procs[w.proc.Index()].pending_definite_edge = true;
              }
              if (owner_kernel_ != nullptr &&
                  procs[w.proc.Index()].last_deferred_assert_time == owner_kernel_->now_ &&
                  w.proc.Index() < owner_kernel_->design_.processes.size()) {
                const auto pk = owner_kernel_->design_.processes[w.proc.Index()].kind;
                if (pk == ir::SimProcessKind::kAlways || pk == ir::SimProcessKind::kAlwaysComb ||
                    pk == ir::SimProcessKind::kAlwaysFf || pk == ir::SimProcessKind::kAlwaysLatch) {
                  FlushDeferredAssertionsForProcess(w.proc);
                }
              }
              (void)WakeBlockedProcess(w.proc);
            }
          }
        } else if (is_waiting_dyn(w.proc)) {
          remaining.push_back(w);
        }
      }
      // Preserve any waiters registered reentrantly during `EvalEventIffGuard`.
      if (!dynamic_waiters[sidx].empty()) {
        for (const DynamicWaiter& added : dynamic_waiters[sidx]) {
          remaining.push_back(added);
        }
      }
      dynamic_waiters[sidx] = std::move(remaining);
    }
    if ((cur_hflags & kHookDynamicWaiterOrAssignForce) != 0u) {
      if (sidx < expr_waiters_by_sig_.size() && !expr_waiters_by_sig_[sidx].empty()) {
        CheckExprEventWaitersForSignal(sig);
      }
      if (dynamic_waiters[sidx].empty() && sidx < signal_hook_flags_.size() &&
          (sidx >= expr_waiters_by_sig_.size() || expr_waiters_by_sig_[sidx].empty()) &&
          (sidx >= proc_assign_fanout.size() || proc_assign_fanout[sidx].empty()) &&
          (sidx >= force_fanout.size() || force_fanout[sidx].empty()) &&
          (hdl_mirror_by_src_sig_.empty() || !hdl_mirror_by_src_sig_.contains(sig.raw))) {
        signal_hook_flags_[sidx] &= static_cast<uint8_t>(~kHookDynamicWaiterOrAssignForce);
      }
    }

    if ((hflags & kHookGlsOrGateSwitch) != 0u) {
      NotifyGlsSignalChanged(sig, old_val, new_val, driver);
      if (gate_switch != nullptr && owner_kernel_ != nullptr) {
        NotifyGateSwitchSignalChanged(owner_kernel_->state_, sig, owner_kernel_->now_);
      }
    }
  }

  // Check interactive watchpoints (after fanout/waiters are queued so resume is deterministic).
  if (owner_kernel_ != nullptr && debugger.HasActiveBreakpoints() && !pending_stop.has_value()) {
    if (auto hit = debugger.CheckWatchHit(sig, new_val, owner_kernel_->now_, current_delta,
                                          &owner_kernel_->state_);
        hit.has_value()) {
      pending_stop = std::move(*hit);
    }
  }
  if (phase_profile_enabled_) [[unlikely]] {
    phase_stats_.signal_fanout_ns +=
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - fan_t0)
                                  .count());
    ++phase_stats_.signal_fanout_calls;
  }
}

void Kernel::Impl::EnqueueActive(ProcessId pid) {
  ProcRuntime& pr = procs[pid.Index()];
  if (!pr.queued_active && !pr.IsTerminal() && !pr.IsBlocked() && !pr.suspended) {
    pr.queued_active = true;
    if (pr.is_reactive) {
      reactive_queue.push_back(pid);
    } else {
      active_queue.push_back(pid);
    }
  }
}

void Kernel::Impl::CommitArrayWrite(StateBuffer& state, ArrayId arr, uint32_t linear_idx,
                                    const Logic4& val, std::optional<int64_t> slice_lsb,
                                    uint32_t slice_width) {
  if (xprop_overlay_ != nullptr && owner_kernel_ != nullptr) {
    RecordXPropOverlayArrWrite(owner_kernel_->design_, state, arr, linear_idx, val, slice_lsb,
                               slice_width, false);
    return;
  }
  if (owner_kernel_ != nullptr && arr.Index() < owner_kernel_->design_.arrays.size() &&
      !owner_kernel_->design_.arrays[arr.Index()].elem_four_state && !val.IsKnown()) {
    WarnTwoStateXLoss(owner_kernel_->design_, owner_kernel_->design_.arrays[arr.Index()].full_path,
                      std::nullopt, arr, val, owner_kernel_->now_);
  }
  if (gate_switch != nullptr && !in_array_bridge_commit_ && owner_kernel_ != nullptr) {
    if (const auto bit = array_bridge_by_elem_.find(MakeArrayBridgeKey(arr, linear_idx));
        bit != array_bridge_by_elem_.end() &&
        bit->second < owner_kernel_->design_.gate_switch.array_bridges.size()) {
      const size_t bidx = bit->second;
      const ir::ArrayElemNetBridgeIR& b = owner_kernel_->design_.gate_switch.array_bridges[bidx];
      Logic4& local_drv = array_bridge_local_drive_[bidx];
      if (slice_lsb.has_value()) {
        local_drv = ApplySliceWrite(local_drv, val, *slice_lsb, slice_width);
      } else {
        local_drv = ResizeForAssign(val, local_drv.Width(), false);
      }
      OnGateSwitchNetDriverWrite(state, b.proxy_net, b.array_driver, local_drv,
                                 ProcessId::Invalid(), owner_kernel_->now_);
      const auto resolved = state.ReadEffective(b.proxy_signal);
      const auto cur = state.ReadArrayElem(arr, linear_idx);
      if (resolved.has_value() && cur.has_value() && *resolved != *cur) {
        const bool prev_arr = in_array_bridge_commit_;
        in_array_bridge_commit_ = true;
        CommitArrayWrite(state, arr, linear_idx, *resolved, std::nullopt, 0u);
        in_array_bridge_commit_ = prev_arr;
      }
      return;
    }
  }
  Result<bool> wr = false;
  if (!slice_lsb.has_value()) {
    wr = state.WriteArrayElem(arr, linear_idx, val);
  } else {
    const auto driven = state.ReadArrayElemDriven(arr, linear_idx);
    if (!driven.has_value()) {
      return;
    }
    const Logic4 updated = ApplySliceWrite(*driven, val, *slice_lsb, slice_width);
    wr = state.WriteArrayElem(arr, linear_idx, updated);
  }
  if (!wr.has_value() || !*wr) {
    return;
  }
  std::optional<Logic4> after_val;
  if (owner_kernel_ != nullptr && (vcd.IsOpen() || HookWantsSignalChanges())) {
    if (auto cur = state.ReadArrayElem(arr, linear_idx); cur.has_value()) {
      after_val = std::move(*cur);
    }
  }
  NotifyArrayElemChanged(arr, linear_idx, after_val ? &*after_val : nullptr);
  if (owner_kernel_ != nullptr && arr.Index() < sva_by_async_abort_array.size() &&
      !sva_by_async_abort_array[arr.Index()].empty()) {
    CheckAsyncSvaAbortsForArray(owner_kernel_->design_, state, arr, owner_kernel_->now_);
  }
}

void Kernel::Impl::NotifyArrayElemChanged(ArrayId arr, uint32_t linear_idx,
                                          const Logic4* after_val) {
  InvalidateSimArrayViews(arr);
  if (const bool want_vc = HookWantsSignalChanges();
      after_val != nullptr && owner_kernel_ != nullptr && (vcd.IsOpen() || want_vc)) {
    const auto wv_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    if (vcd.IsOpen()) {
      vcd.RecordArrayChange(owner_kernel_->now_, arr, linear_idx, *after_val);
    }
    if (want_vc) {
      owner_kernel_->hook_->OnArrayValueChange(owner_kernel_->now_, current_delta, arr, linear_idx,
                                               *after_val, ProcessId::Invalid());
    }
    if (phase_profile_enabled_) [[unlikely]] {
      phase_stats_.wave_dump_ns +=
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - wv_t0)
                                    .count());
      ++phase_stats_.wave_dump_calls;
    }
  }
  if (arr.Index() < array_fanout.size()) {
    for (ProcessId pid : array_fanout[arr.Index()]) EnqueueActive(pid);
  }
  WakeArrayEventWaiters(arr);
  if (arr.Index() < cond_waiters_by_arr_.size() && !cond_waiters_by_arr_[arr.Index()].empty())
    MarkCondWaitersDirtyForArray(arr);
  if (arr.Index() < expr_waiters_by_arr_.size() && !expr_waiters_by_arr_[arr.Index()].empty())
    CheckExprEventWaitersForArray(arr);
  if (!active_hdl_mirrors_.empty() && owner_kernel_ != nullptr)
    PropagateHdlMirrorsOnArrayChange(owner_kernel_->design_, owner_kernel_->state_, arr, linear_idx);
}

ir::HvlKind Kernel::Impl::ResolveLvalHvlKind(const ir::SimDesign& design,
                                             const ir::IrLvalue& lv) const noexcept {
  if (lv.hvl_kind != ir::HvlKind::kNone) {
    return lv.hvl_kind;
  }
  if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target); sl != nullptr) {
    const SignalId rs = ResolveActiveSignal(sl->signal);
    if (rs.IsValid() && rs.Index() < design.signals.size()) {
      return design.signals[rs.Index()].hvl_kind;
    }
  }
  if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target);
      ll != nullptr && current_local_metas_ != nullptr && ll->slot < current_local_metas_->size()) {
    return (*current_local_metas_)[ll->slot].hvl_kind;
  }
  if (const auto* of = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target); of != nullptr) {
    if (std::holds_alternative<ir::ThisIrExpr>(of->obj_expr->node) && current_this_.IsValid()) {
      if (const auto* obj = hvl_heap.GetObject(current_this_);
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].hvl_kind;
        }
      }
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&of->obj_expr->node);
        lr != nullptr && current_local_metas_ != nullptr &&
        lr->slot < current_local_metas_->size()) {
      const ClassId cid = (*current_local_metas_)[lr->slot].class_id;
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].hvl_kind;
        }
      }
    }
    if (const auto it = class_non_none_field_kind_.find(of->field_name);
        it != class_non_none_field_kind_.end()) {
      return it->second;
    }
  }
  return ir::HvlKind::kNone;
}

}  // namespace svpp::sim
