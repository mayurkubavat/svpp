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
  if (xprop_overlay_ != nullptr) {
    RecordXPropOverlaySigWrite(design, state, sig, new_val, std::nullopt, 0u, false);
    return;
  }
  if (!proc_assigns.empty() && !in_proc_assign_commit_ && proc_assigns.contains(sig.raw)) {
    return;
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  if (!meta.four_state && !new_val.IsKnown()) {
    WarnTwoStateXLoss(design, meta.full_path, sig, std::nullopt, new_val,
                      owner_kernel_ != nullptr ? owner_kernel_->now_ : 0u);
  }
  const bool exact = (new_val.Width() == meta.width && new_val.IsSigned() == meta.is_signed &&
                      (meta.four_state || new_val.IsKnown()));
  Logic4 sized_buf;
  const Logic4* val_ptr = &new_val;
  if (!exact) {
    sized_buf = ResizeForAssign(new_val, meta.width, meta.is_signed);
    if (!meta.four_state) sized_buf = sized_buf.ToTwoState();
    val_ptr = &sized_buf;
  }
  if (gate_switch != nullptr && !in_gate_switch_commit_ && driver.IsValid() &&
      (sig.Index() >= signal_hook_flags_.size() ||
       (signal_hook_flags_[sig.Index()] & kHookGlsOrGateSwitch) != 0u)) {
    const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
    if (InterceptGateSwitchDirectWrite(state, sig, *val_ptr, driver, cur_now)) return;
  }
  Logic4 prev, cur;
  const auto changed = CommitOrInterceptGls(design, state, sig, *val_ptr, prev, cur, driver);
  if (!changed.has_value() || !*changed) return;
  OnSignalChanged(sig, prev, cur, driver);
}

void Kernel::Impl::CommitNetDriverWrite(const ir::SimDesign& design, StateBuffer& state,
                                        NetId net_id, DriverId drv_id, const Logic4& slice_val,
                                        ProcessId driver) {
  const ir::SimNet& net = design.nets[net_id.Index()];
  if (drv_id.Index() >= net.drivers.size()) return;
  const ir::NetDriverSlot& slot = net.drivers[drv_id.Index()];
  net_drivers[net_id.Index()][drv_id.Index()] = ResizeForAssign(slice_val, slot.width, false);

  const auto nr_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
  auto finish_net_resolve = [&]() noexcept {
    if (phase_profile_enabled_) [[unlikely]] {
      phase_stats_.active_net_resolve_ns += static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - nr_t0)
              .count());
      ++phase_stats_.active_net_resolve_calls;
    }
  };
  if (net.resolution_fn.has_value()) {
    const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
    const Logic4 resolved =
        ResolveUserNettype(design, state, net, net_drivers[net_id.Index()], cur_now);
    finish_net_resolve();
    CommitSignalWrite(design, state, net.signal, resolved, driver);
    return;
  }
  if (net.is_real) {
    finish_net_resolve();
    CommitSignalWrite(design, state, net.signal, net_drivers[net_id.Index()][drv_id.Index()],
                      driver);
    return;
  }
  if (gate_switch != nullptr &&
      (net_id.Index() >= net_needs_gate_switch_.size() ||
       net_needs_gate_switch_[net_id.Index()] != 0u)) {
    const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
    OnGateSwitchNetDriverWrite(state, net_id, drv_id, slice_val, driver, cur_now);
    finish_net_resolve();
    return;
  }
  if (net.drivers.size() == 1u && slot.bit_lsb == 0u && slot.width == net.width &&
      net.kind == NetKind::kWire) {
    finish_net_resolve();
    CommitSignalWrite(design, state, net.signal, net_drivers[net_id.Index()][0], driver);
    return;
  }
  std::vector<Logic4> full_drivers;
  full_drivers.reserve(net.drivers.size());
  for (size_t i = 0; i < net.drivers.size(); ++i) {
    const ir::NetDriverSlot& ds = net.drivers[i];
    if (ds.bit_lsb == 0u && ds.width == net.width) {
      full_drivers.push_back(net_drivers[net_id.Index()][i]);
    } else {
      Logic4 padded = Logic4::AllZ(net.width, false);
      const Logic4& dv = net_drivers[net_id.Index()][i];
      for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
        padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
      }
      full_drivers.push_back(std::move(padded));
    }
  }
  const Logic4 resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
  finish_net_resolve();
  CommitSignalWrite(design, state, net.signal, resolved, driver);
}

void Kernel::Impl::OnSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                                   ProcessId driver) {
  const auto fan_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
  if (sig.Index() < lp_prev_state.size()) {
    lp_prev_state[sig.Index()] = new_val;
  }
  if (owner_kernel_ != nullptr && (owner_kernel_->hook_ != nullptr || vcd.IsOpen())) {
    const auto wv_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    if (owner_kernel_->hook_ != nullptr) {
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
  const auto old_val = state.ReadArrayElem(arr, linear_idx);
  if (!old_val.has_value()) {
    return;
  }
  const Logic4 updated =
      slice_lsb.has_value()
          ? ApplySliceWrite(state.ReadArrayElemDriven(arr, linear_idx).value_or(*old_val), val,
                            *slice_lsb, slice_width)
          : val;
  const auto wr = state.WriteArrayElem(arr, linear_idx, updated);
  if (!wr.has_value()) {
    return;
  }
  const auto after_val = state.ReadArrayElem(arr, linear_idx);
  if (after_val.has_value() && *after_val != *old_val) {
    NotifyArrayElemChanged(arr, linear_idx, *after_val);
    if (owner_kernel_ != nullptr && arr.Index() < sva_by_async_abort_array.size() &&
        !sva_by_async_abort_array[arr.Index()].empty()) {
      CheckAsyncSvaAbortsForArray(owner_kernel_->design_, state, arr, owner_kernel_->now_);
    }
  }
}

void Kernel::Impl::NotifyArrayElemChanged(ArrayId arr, uint32_t linear_idx,
                                          const Logic4& after_val) {
  InvalidateSimArrayViews(arr);
  if (owner_kernel_ != nullptr && (vcd.IsOpen() || owner_kernel_->hook_ != nullptr)) {
    const auto wv_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    if (vcd.IsOpen()) {
      vcd.RecordArrayChange(owner_kernel_->now_, arr, linear_idx, after_val);
    }
    if (owner_kernel_->hook_ != nullptr) {
      owner_kernel_->hook_->OnArrayValueChange(owner_kernel_->now_, current_delta, arr, linear_idx,
                                               after_val, ProcessId::Invalid());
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
    for (const ir::SimClassDef& cdef : design.classes) {
      if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
        if (cdef.fields[fit->second].hvl_kind != ir::HvlKind::kNone) {
          return cdef.fields[fit->second].hvl_kind;
        }
      }
    }
  }
  return ir::HvlKind::kNone;
}

Logic4 Kernel::Impl::EvalQueueConcatToHandle(const ir::SimDesign& design, const StateBuffer& state,
                                             const ir::ConcatIrExpr& cat,
                                             const std::vector<Logic4>& locals, uint64_t now,
                                             uint32_t rec_depth) {
  std::deque<HvlValue> out_elems;
  uint32_t elem_w = 64u;
  bool elem_sg = false, elem_4s = false, elem_str = false, elem_is_handle = false;
  ir::HvlKind elem_kind = ir::HvlKind::kNone;
  std::vector<uint32_t> elem_handle_offsets;
  std::vector<ir::HvlKind> elem_handle_kinds;
  uint32_t elem_max_bound = 0u;
  for (const ir::IrExprPtr& part : cat.parts) {
    if (part == nullptr) {
      continue;
    }
    const EvalVal pv = EvalExpr(design, state, *part, locals, now, rec_depth + 1);
    const ir::HvlKind pk = ResolveReceiverHvlKind(design, pv, *part);
    const auto ph = static_cast<uint32_t>(pv.logic.ToU64().value_or(0));
    auto append_seq = [&](const auto* seq) {
      elem_w = seq->elem_width;
      elem_sg = seq->elem_signed;
      elem_4s = elem_4s || seq->elem_four_state;
      elem_str = seq->elem_string;
      elem_is_handle = elem_is_handle || seq->elem_is_handle;
      if (elem_kind == ir::HvlKind::kNone && seq->elem_kind != ir::HvlKind::kNone) {
        elem_kind = seq->elem_kind;
      }
      if (elem_handle_offsets.empty() && !seq->elem_handle_offsets.empty()) {
        elem_handle_offsets = seq->elem_handle_offsets;
        elem_handle_kinds = seq->elem_handle_kinds;
      }
      if (elem_max_bound == 0u && seq->elem_max_bound != 0u) {
        elem_max_bound = seq->elem_max_bound;
      }
      const ir::HvlKind sek = seq->elem_kind;
      const uint32_t smax = seq->elem_max_bound;
      const auto soffs = seq->elem_handle_offsets;
      const auto skinds = seq->elem_handle_kinds;
      const bool clone_el = (sek == ir::HvlKind::kQueue || sek == ir::HvlKind::kDynArray ||
                             sek == ir::HvlKind::kAssocArray || !skinds.empty());
      std::vector<HvlValue> snap = seq->SnapshotBoxed();
      for (HvlValue& ev : snap) {
        if (clone_el && !ev.is_string) {
          if (sek == ir::HvlKind::kQueue || sek == ir::HvlKind::kDynArray ||
              sek == ir::HvlKind::kAssocArray) {
            ev = HvlValue::FromLogic(CloneContainerIfNeeded(sek, sek, ev.bits, smax));
          } else if (!soffs.empty()) {
            ev = HvlValue::FromLogic(CloneEmbeddedStructContainers(ev.bits, soffs, skinds));
          }
        }
        out_elems.push_back(std::move(ev));
      }
    };
    if (pk == ir::HvlKind::kQueue) {
      if (const auto* sq = hvl_heap.GetQueue(ph); sq != nullptr) append_seq(sq);
    } else if (pk == ir::HvlKind::kDynArray) {
      if (const auto* sda = hvl_heap.GetDynArray(ph); sda != nullptr) append_seq(sda);
    } else {
      if (pk == ir::HvlKind::kClassObject || pk == ir::HvlKind::kEvent ||
          pk == ir::HvlKind::kSemaphore || pk == ir::HvlKind::kMailbox ||
          pk == ir::HvlKind::kAssocArray) {
        elem_is_handle = true;
      }
      if (!pv.is_string && pv.logic.HasUnknown()) elem_4s = true;
      const Logic4 el = (pk == ir::HvlKind::kAssocArray)
                            ? CloneContainerIfNeeded(pk, pk, pv.logic)
                            : pv.logic;
      out_elems.push_back(pv.is_string ? HvlValue::FromString(pv.str) : HvlValue::FromLogic(el));
    }
  }
  const uint32_t qh =
      hvl_heap.AllocQueue(elem_w, elem_sg, elem_str, 0u, elem_is_handle, elem_handle_offsets,
                          elem_max_bound, elem_kind, elem_handle_kinds, elem_4s);
  auto* dq = hvl_heap.GetQueue(qh);
  if (qh == 0u || dq == nullptr) {
    ReportHeapLimitIfExceeded();
    return Logic4::Zero(64u, false);
  }
  for (HvlValue& elem : out_elems) {
    if (!CheckHeapBudget(dq->PushDeltaBytes(elem))) return Logic4::Zero(64u, false);
    dq->PushBack(std::move(elem));
  }
  return Logic4::FromU64(64u, qh, false);
}

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlNewDynArray(const ir::SimDesign& design,
                                                       const StateBuffer& state,
                                                       const ir::HvlNewIrExpr& ne,
                                                       const std::vector<Logic4>& locals,
                                                       uint64_t now, uint32_t rec_depth) {
  const auto mk_handle = [&](uint64_t h) {
    return EvalVal{.is_fresh_temp_container = (h != 0u),
                   .logic = Logic4::FromU64(64, h, false),
                   .runtime_hvl_kind = ne.kind};
  };
  uint32_t sz = 0;
  if (ne.size_or_bound != nullptr) {
    const EvalVal sv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
    sz = static_cast<uint32_t>(sv.logic.ToU64().value_or(0));
  }
  std::vector<HvlValue> init_elems;
  uint32_t elem_w = ne.elem_width;
  bool elem_sg = ne.elem_signed, elem_str = ne.elem_is_string, elem_is_h = ne.elem_is_handle;
  bool elem_4s = ne.elem_default_val.has_value();
  ir::HvlKind elem_k = ne.elem_kind;
  uint32_t elem_max_b = ne.elem_max_bound;
  std::vector<uint32_t> elem_hoffs = ne.elem_handle_offsets;
  std::vector<ir::HvlKind> elem_hkinds = ne.elem_handle_kinds;
  if (!ne.args.empty() && ne.args[0] != nullptr) {
    const EvalVal src_v = EvalExpr(design, state, *ne.args[0], locals, now, rec_depth + 1);
    const auto src_h = static_cast<uint32_t>(src_v.logic.ToU64().value_or(0));
    auto copy_meta = [&](const auto* s) {
      init_elems = s->SnapshotBoxed();
      elem_w = s->elem_width, elem_sg = s->elem_signed, elem_str = s->elem_string;
      elem_4s = elem_4s || s->elem_four_state, elem_is_h = s->elem_is_handle;
      if (elem_k == ir::HvlKind::kNone) elem_k = s->elem_kind;
      if (elem_hoffs.empty()) elem_hoffs = s->elem_handle_offsets, elem_hkinds = s->elem_handle_kinds;
      if (elem_max_b == 0u) elem_max_b = s->elem_max_bound;
    };
    if (const auto* src_da = hvl_heap.GetDynArray(src_h); src_da != nullptr) copy_meta(src_da);
    else if (const auto* src_q = hvl_heap.GetQueue(src_h); src_q != nullptr) copy_meta(src_q);
  }
  const PackedElemKind pkind = ComputePackedElemKind(elem_w, elem_4s, elem_str, elem_is_h, elem_k,
                                                     !elem_hoffs.empty());
  const uint64_t elem_bytes = static_cast<uint64_t>(sz) * PackedElemStrideBytes(pkind);
  if (!CheckHeapBudget(elem_bytes)) return mk_handle(0u);
  const uint32_t h = hvl_heap.AllocDynArray(elem_w, elem_sg, elem_str, 0u, elem_4s, 0, false,
                                            elem_is_h, elem_hoffs, elem_max_b, elem_k, elem_hkinds);
  if (h == 0u) {
    hvl_heap.ReleaseBytes(elem_bytes);
    ReportHeapLimitIfExceeded();
    return mk_handle(0u);
  }
  const size_t copy_n = std::min<size_t>(sz, init_elems.size());
  const bool cont_k = (elem_k == ir::HvlKind::kQueue || elem_k == ir::HvlKind::kDynArray ||
                       elem_k == ir::HvlKind::kAssocArray);
  const bool clone_el = cont_k || !elem_hkinds.empty();
  for (size_t ci = 0; clone_el && ci < copy_n; ++ci) {
    if (!init_elems[ci].is_string)
      init_elems[ci] =
          cont_k ? HvlValue::FromLogic(CloneContainerIfNeeded(
                       elem_k, elem_k, init_elems[ci].bits, elem_max_b, std::nullopt, 0u,
                       elem_4s ? std::optional<bool>(true) : std::nullopt))
                 : PrepareContainerElemWrite(elem_k, elem_max_b, elem_hoffs, elem_hkinds, elem_k,
                                             init_elems[ci].bits, elem_w, elem_sg, false);
  }
  if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
    if (da->IsPacked() && !ne.elem_default_val.has_value()) da->ResizeZero(sz);
    else {
      const HvlValue def_fill =
          elem_is_h ? HvlValue::FromHandle(0)
                    : (elem_str ? HvlValue::FromString({})
                                : HvlValue::FromLogic(ne.elem_default_val.value_or(
                                      elem_4s ? Logic4::AllX(elem_w, elem_sg)
                                              : Logic4::Zero(elem_w, elem_sg))));
      da->Resize(sz, def_fill);
    }
    for (size_t ci = 0; ci < copy_n; ++ci) da->Set(ci, std::move(init_elems[ci]));
    if (elem_k == ir::HvlKind::kEvent) {
      for (size_t ei = copy_n; ei < sz; ++ei) {
        const uint32_t eh = hvl_heap.AllocEvent();
        if (eh == 0u) { ReportHeapLimitIfExceeded(); da->Clear(); hvl_heap.ReleaseBytes(elem_bytes); return mk_handle(0u); }
        da->Set(ei, HvlValue::FromHandle(eh));
      }
    }
    if (!hvl_heap.AdjustSlotBytes(elem_bytes, da->ElemBytes())) {
      ReportHeapLimitIfExceeded();
      da->Clear();
      hvl_heap.ReleaseBytes(elem_bytes);
      return mk_handle(0u);
    }
  }
  return mk_handle(h);
}

}  // namespace svpp::sim
