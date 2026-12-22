// =============================================================================
// kernel_scheduler.cpp — IEEE 1800-2023 §4.4 Event-Driven Scheduler Loop
// =============================================================================

/// @file kernel_scheduler.cpp
/// @brief Core IEEE 1800-2023 §4.4 stratified event-queue execution loop
///        (`Kernel::Run` / `Kernel::Impl::RunSlice`).
///
/// Region ordering per simulation timestamp `now`:
///   1. Preponed (`preponed_state` captured BEFORE GLS/gate/ext-callback writes)
///   2. Pre-Active (`cbAtStartOfSimTime`)
///   3. Active -> Inactive -> Pre-NBA (`cbNBASynch`) -> NBA -> Observed (SVA,
///      deferred `#0` assertions, clocking samples, event covergroups) ->
///      Reactive / Re-Inactive / Re-NBA -> ReadWriteSynch -> UPF `OnPostDelta`
///      -> quiescent UPF `OnPreTimestep` (re-entering Active if UPF wakes RTL)
///   4. Postponed (`assert final`, `$strobe`, `$monitor`, sampled clock history,
///      ReadOnlySynch, `cbAtEndOfSimTime`, auto-GC)
///   5. Time wheel advance (respecting time breakpoints and UPF `-ack_delay`
///      `NextWakeupTime()` wakeups)

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <limits>

#include "kernel_gate_switch_internal.hpp"
#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Result<RunResult> Kernel::Run() {
  return impl_->RunSlice(Impl::RunSliceOpts{
      .max_time = options_.max_time,
      .strict_time_limit = options_.strict_time_limit,
      .run_final_on_done = true,
      .stop_on_time_limit_pauses = false,
  });
}

Result<RunResult> Kernel::Impl::RunSlice(const RunSliceOpts& slice) {
  const auto wall_start = std::chrono::steady_clock::now();
  const ir::SimDesign& design = owner_kernel_->design_;
  const RunOptions& options = owner_kernel_->options_;
  StateBuffer& state = owner_kernel_->state_;
  uint64_t& now = owner_kernel_->now_;

  SVPP_RETURN_IF_ERROR(EnsureInitialized());

  auto make_run_result = [&](uint64_t wall_us, bool finished_by_sys, bool hit_limit,
                             StopEvent stop_ev) -> RunResult {
    return RunResult{
        .end_time = now,
        .delta_count = delta_count,
        .wall_us = wall_us,
        .finished_by_system_task = finished_by_sys,
        .hit_time_limit = hit_limit,
        .stopped_externally = stopped_externally,
        .stdout_text = stdout_buf,
        .assertions_passed = assertions_passed,
        .assertions_failed = assertions_failed,
        .assertions_vacuous = assertions_vacuous,
        .assertions_covered = assertions_covered,
        .assertions_disabled = assertions_disabled,
        .assertions_killed = assertions_killed,
        .error_count = error_count,
        .fatal_count = fatal_count,
        .xprop_merges = xprop_merges,
        .xprop_2state_losses = xprop_2state_losses,
        .assertion_events = assertion_events,
        .assertion_stats = assertion_stats,
        .illegal_bin_hits = illegal_bin_hits,
        .power_events = power_events,
        .pst_transitions = pst_transitions,
        .stop_event = std::move(stop_ev),
    };
  };

  pending_stop.reset();
  active_slice_interactive = slice.stop_on_time_limit_pauses || options.interactive_stop;
  if (finished) {
    const StopReason done_reason =
        stopped_by_sv_stop ? StopReason::kStopped : StopReason::kFinished;
    return make_run_result(0u, stop_requested && !stopped_externally && !stopped_by_sv_stop, false,
                           StopEvent{.reason = done_reason, .time = now, .delta = current_delta});
  }

  auto drain_lp_events = [&]() {
    if (owner_kernel_->lp_ == nullptr) {
      return;
    }
    auto pevs = owner_kernel_->lp_->DrainPendingEvents();
    for (auto& ev : pevs) {
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnPowerDomainEvent(ev);
      }
      power_events.push_back(std::move(ev));
    }
    auto psts = owner_kernel_->lp_->DrainPendingPstTransitions();
    for (auto& tr : psts) {
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnPstTransitionEvent(tr);
      }
      pst_transitions.push_back(std::move(tr));
    }
  };

  auto notify_lp_changes = [&](const std::vector<SignalId>& changed) {
    for (SignalId sig : changed) {
      if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
        continue;
      }
      const auto cur = state.ReadEffective(sig);
      if (!cur.has_value()) {
        continue;
      }
      const Logic4 prev = (sig.Index() < lp_prev_state.size()) ? lp_prev_state[sig.Index()] : *cur;
      OnSignalChanged(sig, prev, *cur, ProcessId::Invalid());
    }
  };

  auto has_pending_work_at_now = [&]() noexcept {
    return !active_queue.empty() || !inactive_queue.empty() || !nba_synch_callbacks.empty() ||
           !nba_signal_queue.empty() || !nba_array_queue.empty() || !nba_event_triggers.empty() ||
           !pending_sva_ticks.empty() || !observed_deferred_asserts.empty() ||
           !reactive_queue.empty() || !re_inactive_queue.empty() || !re_nba_signal_queue.empty() ||
           !re_nba_array_queue.empty() || !re_nba_event_triggers.empty() ||
           !pending_cov_samples.empty() || !rw_synch_callbacks.empty();
  };

  auto next_lp_wakeup = [&]() noexcept -> std::optional<uint64_t> {
    if (owner_kernel_->lp_ == nullptr) {
      return std::nullopt;
    }
    auto t = owner_kernel_->lp_->NextWakeupTime();
    if (t.has_value() && *t <= now) {
      return std::nullopt;
    }
    return t;
  };

  bool hit_time_limit = false;
  bool paused_by_step = false;
  uint64_t deltas_this_slice = 0;
  uint64_t time_steps_this_slice = 0;

  while (!stop_requested && !CheckExternalStop() && !pending_stop.has_value()) {
    // Check time breakpoint at current timestamp before executing work at `now`.
    if (debugger.HasActiveBreakpoints()) {
      if (auto thit = debugger.CheckTimeHit(now, current_delta); thit.has_value()) {
        pending_stop = std::move(*thit);
        break;
      }
    }

    // If starting a fresh time slot, capture Preponed state (IEEE 1800-2023 §4.4.2.1)
    // only if not already captured before time-wheel-advance mutations, and execute
    // Pre-Active `cbAtStartOfSimTime` callbacks before Active processes.
    if (current_delta == 0u) {
      if (!preponed_captured) {
        preponed_state = state;
        preponed_captured = true;
      }
      while (!start_of_sim_time_callbacks.empty() && !stop_requested && !pending_stop.has_value()) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(start_of_sim_time_callbacks);
        start_of_sim_time_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (stop_requested || pending_stop.has_value()) {
            break;
          }
        }
      }
      if (stop_requested || pending_stop.has_value()) {
        break;
      }
    }

    // -------------------------------------------------------------------------
    // Delta-cycle convergence loop at current timestamp `now`
    // -------------------------------------------------------------------------
    while (!stop_requested && !CheckExternalStop() && !pending_stop.has_value()) {
      // 1. ACTIVE REGION
      if (!active_queue.empty()) {
        time_slot_settled = false;
        ++delta_count;
        ++current_delta;
        ++deltas_this_slice;
        if (options.max_deltas_per_time > 0u && current_delta > options.max_deltas_per_time) {
          return std::unexpected(Error::Make(
              ErrorCode::kWatchdogTimeout,
              fmt::format(
                  "delta-cycle limit ({}) exceeded at time {} (zero-delay combinational loop?)",
                  options.max_deltas_per_time, now)));
        }

        SVPP_RETURN_IF_ERROR(RunActiveRegionWave(design, state, now, options));
        if (pending_stop.has_value()) {
          break;
        }
        if (slice.max_deltas > 0u && deltas_this_slice >= slice.max_deltas) {
          paused_by_step = true;
          break;
        }
        continue;
      }

      // 1b. Re-evaluate level-sensitive `wait (expr)` waiters (IEEE 1800-2023 §9.4.3).
      if (PollCondWaiters(design, state, now)) {
        continue;
      }

      // 2. INACTIVE REGION (`#0` resumptions)
      if (!inactive_queue.empty()) {
        while (!inactive_queue.empty()) {
          EnqueueActive(inactive_queue.front());
          inactive_queue.pop_front();
        }
        continue;
      }

      // 2b. PRE-NBA REGION (IEEE 1800-2023 §4.4.2.4 / VPI `cbNBASynch`)
      if (!nba_synch_callbacks.empty()) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(nba_synch_callbacks);
        nba_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (stop_requested || pending_stop.has_value()) {
            break;
          }
        }
        if (stop_requested || pending_stop.has_value()) {
          break;
        }
        if (!active_queue.empty() || !inactive_queue.empty()) {
          continue;
        }
      }

      // 3. NBA REGION (non-blocking `<=` updates & `->>` non-blocking event triggers)
      if (!nba_signal_queue.empty() || !nba_array_queue.empty() || !nba_event_triggers.empty()) {
        std::vector<NbaSignalWrite> sig_writes = std::move(nba_signal_queue);
        std::vector<NbaArrayWrite> arr_writes = std::move(nba_array_queue);
        std::vector<uint32_t> ev_triggers = std::move(nba_event_triggers);
        nba_signal_queue.clear();
        nba_array_queue.clear();
        nba_event_triggers.clear();

        for (const auto& w : sig_writes) {
          if (!w.slice_lsb.has_value()) {
            CommitSignalWrite(design, state, w.sig, w.value, w.driver);
          } else {
            const auto cur = state.ReadDriven(w.sig);
            if (cur.has_value()) {
              const Logic4 updated = ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
              CommitSignalWrite(design, state, w.sig, updated, w.driver);
            }
          }
        }
        for (const auto& w : arr_writes) {
          CommitArrayWrite(state, w.arr, w.linear_idx, w.value, w.slice_lsb, w.slice_width);
        }
        for (uint32_t eh : ev_triggers) {
          TriggerEventHandle(eh, now);
        }
        if (pending_stop.has_value()) {
          break;
        }
        continue;
      }

      // 3a. OBSERVED REGION (IEEE 1800-2023 §4.4.2.5 — SVA, `#0` deferred asserts & clocking)
      FlushObservedClockingSamples(design, state);
      if (!observed_deferred_asserts.empty()) {
        FlushObservedDeferredAsserts(design, state, now);
      }
      if (!pending_sva_ticks.empty()) {
        EvaluatePendingSvaTicks(design, state, now);
        (void)PollCondWaiters(design, state, now);
      }
      if (!pending_cov_samples.empty()) {
        std::vector<uint32_t> cov_handles = std::move(pending_cov_samples);
        pending_cov_samples.clear();
        const std::vector<ir::IrExprPtr> empty_args;
        const std::vector<Logic4> empty_locals;
        for (uint32_t ch : cov_handles) {
          SampleCovergroupInstance(design, state, ch, empty_args, empty_locals, now, 0);
          if (stop_requested) {
            break;
          }
        }
      }
      if (!active_queue.empty() || !inactive_queue.empty() || !nba_signal_queue.empty() ||
          !nba_array_queue.empty() || !nba_event_triggers.empty() || !pending_sva_ticks.empty() ||
          !observed_deferred_asserts.empty()) {
        continue;
      }

      // 3b. REACTIVE / RE-INACTIVE / RE-NBA REGION SET (IEEE 1800-2023 §4.4.2.6–§4.4.2.8)
      SVPP_ASSIGN_OR_RETURN(const bool ran_reactive,
                            StepReactiveRegionSet(design, state, now, options.work_dir, slice,
                                                  deltas_this_slice, paused_by_step));
      if (pending_stop.has_value() || paused_by_step) {
        break;
      }
      if (ran_reactive) {
        (void)PollCondWaiters(design, state, now);
        continue;
      }

      // 3c. READ-WRITE SYNCH REGION (IEEE 1800 §38.4.2 / VPI `cbReadWriteSynch`)
      if (!rw_synch_callbacks.empty()) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(rw_synch_callbacks);
        rw_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (stop_requested || pending_stop.has_value()) {
            break;
          }
        }
        if (has_pending_work_at_now() && !pending_stop.has_value()) {
          continue;
        }
      }

      // 3d. IEEE 1801 UPF POWER NETWORK EVALUATION (post-delta convergence)
      if (owner_kernel_->lp_ != nullptr) {
        std::vector<SignalId> lp_changed;
        SVPP_RETURN_IF_ERROR(
            owner_kernel_->lp_->OnPostDelta(now, current_delta, state, lp_changed));
        drain_lp_events();
        if (!lp_changed.empty()) {
          notify_lp_changes(lp_changed);
          if (has_pending_work_at_now() && !pending_stop.has_value()) {
            continue;
          }
        }
      }

      // 3e. QUIESCENT UPF PRE-TIMESTEP CHECKS (once per time slot; re-enter Active if mutated)
      if (owner_kernel_->lp_ != nullptr && !stop_requested && !time_slot_settled &&
          !pre_timestep_ran_at_now) {
        pre_timestep_ran_at_now = true;
        std::vector<SignalId> lp_changed;
        SVPP_RETURN_IF_ERROR(owner_kernel_->lp_->OnPreTimestep(now, state, lp_changed));
        drain_lp_events();
        if (!lp_changed.empty()) {
          notify_lp_changes(lp_changed);
          if (has_pending_work_at_now() && !pending_stop.has_value()) {
            continue;
          }
        }
      }

      // All Active, Inactive, NBA, Reactive, ReadWriteSynch & UPF regions converged -> Postponed!
      break;
    }

    if (runtime_error.has_value()) {
      return std::unexpected(*runtime_error);
    }
    if (pending_stop.has_value() || paused_by_step) {
      break;
    }

    // 4. POSTPONED / READ-ONLY SYNCH REGION (`assert final`, `$strobe`, `$monitor`, VPI)
    bool settled_this_iter = false;
    if (!time_slot_settled) {
      FlushFinalDeferredAsserts(design, state, now);
      if (!strobe_queue.empty()) {
        std::vector<StrobeEntry> strobes = std::move(strobe_queue);
        strobe_queue.clear();
        for (const auto& entry : strobes) {
          stdout_buf += FormatDisplay(design, state, *entry.stmt, entry.locals_snapshot, now);
        }
      }
      if (!file_strobe_queue.empty()) {
        std::vector<FileStrobeEntry> fstrobes = std::move(file_strobe_queue);
        file_strobe_queue.clear();
        for (const auto& entry : fstrobes) {
          const std::string formatted =
              FormatDisplayArgs(design, state, entry.stmt->args, entry.locals_snapshot, now);
          ExecFileWrite(entry.fd, formatted, true);
        }
      }
      FlushMonitorPostponed(design, state, now);
      CommitPendingSampledClockHistory(design, now);
      while (!ro_synch_callbacks.empty() && !stop_requested) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(ro_synch_callbacks);
        ro_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (stop_requested) {
            break;
          }
        }
      }
      RecordClockingHistory(now, state);
      if (!stop_requested && owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnPostponed(now, state);
      }
      // 4b. END-OF-SIM-TIME REGION (IEEE 1800-2023 §38.4 / VPI `cbAtEndOfSimTime`)
      while (!end_of_sim_time_callbacks.empty() && !stop_requested) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(end_of_sim_time_callbacks);
        end_of_sim_time_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (stop_requested) {
            break;
          }
        }
      }
      MaybeRunAutoGc();
      time_slot_settled = true;
      settled_this_iter = true;
    }

    if (pending_implicit_finish) {
      stop_requested = true;
    }
    if (stop_requested) {
      break;
    }

    if (slice.max_time_steps > 0u && settled_this_iter) {
      ++time_steps_this_slice;
      if (time_steps_this_slice >= slice.max_time_steps) {
        paused_by_step = true;
        break;
      }
    }

    // 5. ADVANCE TIME WHEEL (including pending UPF `-ack_delay` wakeups)
    const std::optional<uint64_t> lp_wakeup = next_lp_wakeup();
    if (time_wheel.empty() && !lp_wakeup.has_value()) {
      break;
    }
    const bool use_time_wheel =
        !time_wheel.empty() && (!lp_wakeup.has_value() || time_wheel.begin()->first <= *lp_wakeup);
    const uint64_t next_time = use_time_wheel ? time_wheel.begin()->first : *lp_wakeup;

    // Respect enabled time breakpoints even if they fall between scheduled time-wheel slots.
    if (const auto bp_t = debugger.NextTimeBreakpoint(now); bp_t.has_value() && *bp_t < next_time) {
      if (!slice.max_time.has_value() || *bp_t <= *slice.max_time) {
        now = *bp_t;
        current_delta = 0;
        time_slot_settled = false;
        preponed_captured = false;
        pre_timestep_ran_at_now = false;
        if (auto thit = debugger.CheckTimeHit(now, 0); thit.has_value()) {
          pending_stop = std::move(*thit);
          break;
        }
      }
    }

    if (slice.max_time.has_value() && next_time > *slice.max_time) {
      hit_time_limit = true;
      now = *slice.max_time;
      current_delta = 0;
      preponed_captured = false;
      pre_timestep_ran_at_now = false;
      break;
    }
    now = next_time;
    current_delta = 0;
    time_slot_settled = false;
    pre_timestep_ran_at_now = false;

    // Capture Preponed state (IEEE 1800-2023 §4.4.2.1) BEFORE GLS, gate/switch,
    // or external callbacks mutate `state` at the start of the new time slot.
    preponed_state = state;
    preponed_captured = true;

    if (!use_time_wheel) {
      continue;
    }

    TimeSlot slot = std::move(time_wheel.begin()->second);
    time_wheel.erase(time_wheel.begin());
    FlushGlsEventsAtTime(design, state, now);
    FlushGateSwitchEventsAtTime(state, now);
    for (ProcessId pid : slot.wake_procs) {
      if (pid.Index() >= procs.size() || procs[pid.Index()].finished || procs[pid.Index()].killed) {
        continue;
      }
      procs[pid.Index()].waiting_delay = false;
      if (procs[pid.Index()].suspended) {
        procs[pid.Index()].resume_pending = true;
      } else {
        EnqueueActive(pid);
      }
    }
    for (const auto& [ev_h, is_re] : slot.delayed_event_triggers) {
      if (is_re) {
        re_nba_event_triggers.push_back(ev_h);
      } else {
        nba_event_triggers.push_back(ev_h);
      }
    }
    for (auto& nw : slot.delayed_nba_signals) {
      nba_signal_queue.push_back(std::move(nw));
    }
    for (auto& na : slot.delayed_nba_arrays) {
      nba_array_queue.push_back(std::move(na));
    }
    for (auto& nw : slot.delayed_re_nba_signals) {
      re_nba_signal_queue.push_back(std::move(nw));
    }
    for (auto& na : slot.delayed_re_nba_arrays) {
      re_nba_array_queue.push_back(std::move(na));
    }
    if (!next_start_of_sim_time_callbacks.empty()) {
      for (auto& cb : next_start_of_sim_time_callbacks) {
        start_of_sim_time_callbacks.push_back(std::move(cb));
      }
      next_start_of_sim_time_callbacks.clear();
    }
    for (auto& cb : slot.start_of_sim_time_callbacks) {
      start_of_sim_time_callbacks.push_back(std::move(cb));
    }
    for (auto& cb : slot.nba_synch_callbacks) {
      nba_synch_callbacks.push_back(std::move(cb));
    }
    for (auto& cb : slot.rw_synch_callbacks) {
      rw_synch_callbacks.push_back(std::move(cb));
    }
    for (auto& cb : slot.ro_synch_callbacks) {
      ro_synch_callbacks.push_back(std::move(cb));
    }
    for (auto& cb : slot.end_of_sim_time_callbacks) {
      end_of_sim_time_callbacks.push_back(std::move(cb));
    }
    if (!next_sim_time_callbacks.empty()) {
      std::vector<Kernel::ExternalCallback> cbs = std::move(next_sim_time_callbacks);
      next_sim_time_callbacks.clear();
      for (auto& cb : cbs) {
        if (cb) {
          cb();
        }
        if (stop_requested) {
          break;
        }
      }
    }
    for (auto& cb : slot.ext_callbacks) {
      if (cb) {
        cb();
      }
      if (stop_requested) {
        break;
      }
    }
  }

  const bool stopped_by_sys = stopped_by_sv_stop && !stopped_externally;
  const bool finished_by_sys = stop_requested && !stopped_externally && !stopped_by_sys;
  const bool paused_debug = pending_stop.has_value() || paused_by_step ||
                            (hit_time_limit && slice.stop_on_time_limit_pauses);
  if (!paused_debug && !stopped_externally) {
    if (finished_by_sys || stopped_by_sys ||
        (!hit_time_limit && time_wheel.empty() && !next_lp_wakeup().has_value() &&
         !has_pending_work_at_now())) {
      finished = true;
    }
  }

  if (slice.run_final_on_done && !paused_debug) {
    if (stopped_by_sys) {
      FlushAndCloseOutputs();
      FlushProfilerOutputIfConfigured();
    } else {
      SVPP_RETURN_IF_ERROR(RunFinalBlocksIfNeeded());
    }
  }

  if (hit_time_limit && slice.strict_time_limit) {
    return std::unexpected(Error::Make(
        ErrorCode::kTimeLimit, fmt::format("simulation reached --max-time {}", *slice.max_time)));
  }

  StopEvent stop_ev;
  if (pending_stop.has_value()) {
    stop_ev = *pending_stop;
  } else if (paused_by_step) {
    stop_ev = StopEvent{
        .reason = StopReason::kStepComplete,
        .time = now,
        .delta = current_delta,
        .detail = fmt::format("step complete at t={} delta={}", now, current_delta),
    };
  } else if (stopped_externally) {
    stop_ev = StopEvent{
        .reason = StopReason::kExternalStop,
        .time = now,
        .delta = current_delta,
        .detail = fmt::format("stopped externally at t={}", now),
    };
  } else if (stopped_by_sys) {
    stop_ev = StopEvent{
        .reason = StopReason::kStopped,
        .time = now,
        .delta = current_delta,
        .detail = fmt::format("simulation stopped by $stop at t={}", now),
    };
  } else if (finished_by_sys) {
    stop_ev = StopEvent{
        .reason = StopReason::kFinished,
        .time = now,
        .delta = current_delta,
        .detail = fmt::format("simulation finished at t={}", now),
    };
  } else if (hit_time_limit) {
    stop_ev = StopEvent{
        .reason = StopReason::kTimeLimit,
        .time = now,
        .delta = current_delta,
        .detail = fmt::format("reached time limit t={}", now),
    };
  } else {
    stop_ev = StopEvent{
        .reason = StopReason::kEventExhausted,
        .time = now,
        .delta = current_delta,
        .detail = fmt::format("event queue exhausted at t={}", now),
    };
  }

  const auto wall_end = std::chrono::steady_clock::now();
  const auto wall_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(wall_end - wall_start).count());

  return make_run_result(wall_us, finished_by_sys, hit_time_limit, std::move(stop_ev));
}

}  // namespace svpp::sim
