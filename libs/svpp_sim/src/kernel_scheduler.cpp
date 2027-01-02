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
  struct StdoutFlushGuard {
    Kernel::Impl* self;
    ~StdoutFlushGuard() { self->FlushStdout(); }
  };
  const StdoutFlushGuard stdout_flush_guard{this};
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
        .stopped_externally = (term_state == SimTermState::kStoppedExternally),
        .stdout_text = stdout_buf,
        .assertions_passed = assertions_passed,
        .assertions_failed = assertions_failed,
        .assertions_failed_unhandled = assertions_failed_unhandled,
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
  active_slice_delta_bounded = (slice.max_deltas > 0u);
  if (term_state == SimTermState::kFinishedBySysTask ||
      term_state == SimTermState::kStoppedBySvStop || term_state == SimTermState::kEventExhausted) {
    if (slice.run_final_on_done && term_state != SimTermState::kStoppedBySvStop &&
        !final_blocks_ran) {
      SVPP_RETURN_IF_ERROR(RunFinalBlocksIfNeeded());
    }
    StopReason done_reason = StopReason::kFinished;
    if (term_state == SimTermState::kStoppedBySvStop) {
      done_reason = StopReason::kStopped;
    } else if (term_state == SimTermState::kEventExhausted) {
      done_reason = StopReason::kEventExhausted;
    }
    return make_run_result(0u, term_state == SimTermState::kFinishedBySysTask, false,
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
    return HasActiveWork() || !inactive_queue.empty() || !nba_synch_callbacks.empty() ||
           !narrow_nba_queue.empty() || !nba_signal_queue.empty() || !nba_array_queue.empty() ||
           !nba_event_triggers.empty() || !pending_clocking_zero_samples.empty() ||
           !pending_clocking_event_waiters.empty() || !pending_sva_ticks.empty() ||
           !observed_deferred_asserts.empty() || !reactive_queue.empty() ||
           !re_inactive_queue.empty() || !re_nba_signal_queue.empty() ||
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

  while (!ShouldHaltExecution() && !CheckExternalStop() && !pending_stop.has_value()) {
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
      current_region = SimRegion::kPreponed;
      if (!preponed_captured) {
        CapturePreponedState(state);
      }
      while (!start_of_sim_time_callbacks.empty() && !ShouldHaltExecution() &&
             !pending_stop.has_value()) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(start_of_sim_time_callbacks);
        start_of_sim_time_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (ShouldHaltExecution() || pending_stop.has_value()) {
            break;
          }
        }
      }
      if (ShouldHaltExecution() || pending_stop.has_value()) {
        break;
      }
    }

    // -------------------------------------------------------------------------
    // Delta-cycle convergence loop at current timestamp `now`
    // -------------------------------------------------------------------------
    while (!ShouldHaltExecution() && !CheckExternalStop() && !pending_stop.has_value()) {
      // 1. ACTIVE REGION
      if (HasActiveWork()) {
        current_region = SimRegion::kActive;
        time_slot_settled = false;
        ++delta_count;
        ++current_delta;
        ++deltas_this_slice;
        if (options.max_deltas_per_time > 0u && current_delta > options.max_deltas_per_time) {
          MaterializePendingFfBatches();
          MaterializeNarrowNbaQueue();
          return std::unexpected(Error::Make(
              ErrorCode::kWatchdogTimeout,
              fmt::format(
                  "delta-cycle limit ({}) exceeded at time {} (zero-delay combinational loop?)",
                  options.max_deltas_per_time, now)));
        }

        const auto act_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
        SVPP_RETURN_IF_ERROR(RunActiveRegionWave(design, state, now, options));
        if (phase_profile_enabled_) [[unlikely]] {
          phase_stats_.active_eval_ns +=
              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - act_t0)
                                        .count());
          ++phase_stats_.active_eval_calls;
        }
        if (pending_stop.has_value()) {
          break;
        }
        if (slice.max_deltas > 0u && deltas_this_slice >= slice.max_deltas) {
          paused_by_step = true;
          break;
        }
        continue;
      }

      // 1b. Re-evaluate level-sensitive `wait (expr)` & always-polled expression event waiters.
      if (!cond_waiters.empty() || !expr_event_waiters_always_poll_.empty()) {
        const auto cw_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
        bool woke = PollCondWaiters(design, state, now);
        if (PollAlwaysExprEventWaiters(design, state, now)) {
          woke = true;
        }
        if (phase_profile_enabled_) [[unlikely]] {
          phase_stats_.active_clocking_wakeup_ns += static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - cw_t0)
                  .count());
          ++phase_stats_.active_clocking_wakeup_calls;
        }
        if (woke) {
          continue;
        }
      }

      // 2. INACTIVE REGION (`#0` resumptions)
      if (!inactive_queue.empty()) {
        current_region = SimRegion::kInactive;
        while (!inactive_queue.empty()) {
          const ProcessId ipid = inactive_queue.front();
          inactive_queue.pop_front();
          (void)WakeBlockedProcess(ipid, ProcWaitKind::kInactiveZero);
        }
        continue;
      }

      // 2b. PRE-NBA REGION (IEEE 1800-2023 §4.4.2.4 / VPI `cbNBASynch`)
      if (!nba_synch_callbacks.empty()) {
        current_region = SimRegion::kNba;
        std::vector<Kernel::ExternalCallback> cbs = std::move(nba_synch_callbacks);
        nba_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (ShouldHaltExecution() || pending_stop.has_value()) {
            break;
          }
        }
        if (ShouldHaltExecution() || pending_stop.has_value()) {
          break;
        }
        if (HasActiveWork() || !inactive_queue.empty()) {
          continue;
        }
      }

      // 3. NBA REGION (non-blocking `<=` updates & `->>` non-blocking event triggers)
      if (!narrow_nba_queue.empty() || !nba_signal_queue.empty() || !nba_array_queue.empty() ||
          !nba_event_triggers.empty()) {
        current_region = SimRegion::kNba;
        const auto nba_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
        std::vector<detail::NarrowWrite64> narrow_writes = std::move(narrow_nba_queue);
        std::vector<NbaSignalWrite> sig_writes = std::move(nba_signal_queue);
        std::vector<NbaArrayWrite> arr_writes = std::move(nba_array_queue);
        std::vector<uint32_t> ev_triggers = std::move(nba_event_triggers);
        narrow_nba_queue.clear();
        nba_signal_queue.clear();
        nba_array_queue.clear();
        nba_event_triggers.clear();

        for (const auto& nw : narrow_writes) {
          CommitNarrow64Write(design, state, nw);
        }
        for (const auto& w : sig_writes) {
          CommitNbaSignalWrite(design, state, w);
        }
        for (const auto& w : arr_writes) {
          CommitArrayWrite(state, w.arr, w.linear_idx, w.value, w.slice_lsb, w.slice_width);
        }
        for (uint32_t eh : ev_triggers) {
          TriggerEventHandle(eh, now);
        }
        if (phase_profile_enabled_) [[unlikely]] {
          phase_stats_.nba_commit_ns +=
              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - nba_t0)
                                        .count());
          ++phase_stats_.nba_commit_calls;
        }
        if (pending_stop.has_value()) {
          break;
        }
        continue;
      }

      // 3a. OBSERVED REGION (IEEE 1800-2023 §4.4.2.5 — SVA, `#0` deferred asserts & clocking)
      current_region = SimRegion::kObserved;
      FlushObservedClockingSamples(design, state);
      if (!observed_deferred_asserts.empty()) {
        FlushObservedDeferredAsserts(design, state, now);
      }
      if (!pending_sva_ticks.empty()) {
        const auto sva_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
        EvaluatePendingSvaTicks(design, state, now);
        if (phase_profile_enabled_) [[unlikely]] {
          phase_stats_.sva_eval_ns +=
              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - sva_t0)
                                        .count());
          ++phase_stats_.sva_eval_calls;
        }
        (void)PollCondWaiters(design, state, now);
      }
      if (!pending_cov_samples.empty()) {
        const auto cov_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
        std::vector<uint32_t> cov_handles = TakePendingCovSamples();
        const std::vector<ir::IrExprPtr> empty_args;
        const std::vector<Logic4> empty_locals;
        for (uint32_t ch : cov_handles) {
          SampleCovergroupInstance(design, state, ch, empty_args, empty_locals, now, 0);
          if (ShouldHaltExecution()) {
            break;
          }
        }
        if (phase_profile_enabled_) [[unlikely]] {
          phase_stats_.event_cov_ns +=
              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - cov_t0)
                                        .count());
          ++phase_stats_.event_cov_calls;
        }
      }
      FlushObservedClockingSamples(design, state);
      if (!pending_clocking_event_waiters.empty()) {
        const auto cw_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
        FlushObservedClockingWaiters();
        if (phase_profile_enabled_) [[unlikely]] {
          phase_stats_.active_clocking_wakeup_ns += static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - cw_t0)
                  .count());
          ++phase_stats_.active_clocking_wakeup_calls;
        }
      }
      if (HasActiveWork() || !inactive_queue.empty() || !narrow_nba_queue.empty() ||
          !nba_signal_queue.empty() || !nba_array_queue.empty() || !nba_event_triggers.empty() ||
          !pending_sva_ticks.empty() || !observed_deferred_asserts.empty() ||
          !pending_clocking_zero_samples.empty()) {
        continue;
      }

      // 3b. REACTIVE / RE-INACTIVE / RE-NBA REGION SET (IEEE 1800-2023 §4.4.2.6–§4.4.2.8)
      const auto hvl_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                 : std::chrono::steady_clock::time_point{};
      SVPP_ASSIGN_OR_RETURN(const bool ran_reactive,
                            StepReactiveRegionSet(design, state, now, options.work_dir, slice,
                                                  deltas_this_slice, paused_by_step));
      if (ran_reactive && phase_profile_enabled_) [[unlikely]] {
        phase_stats_.active_hvl_exec_ns += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - hvl_t0)
                .count());
        ++phase_stats_.active_hvl_exec_calls;
      }
      if (pending_stop.has_value() || paused_by_step) {
        break;
      }
      if (ran_reactive) {
        (void)PollCondWaiters(design, state, now);
        (void)PollAlwaysExprEventWaiters(design, state, now);
        continue;
      }

      // 3c. READ-WRITE SYNCH REGION (IEEE 1800 §38.4.2 / VPI `cbReadWriteSynch`)
      if (!rw_synch_callbacks.empty()) {
        current_region = SimRegion::kReNba;
        std::vector<Kernel::ExternalCallback> cbs = std::move(rw_synch_callbacks);
        rw_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (ShouldHaltExecution() || pending_stop.has_value()) {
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
      if (owner_kernel_->lp_ != nullptr && !ShouldHaltExecution() && !time_slot_settled &&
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
      MaterializePendingFfBatches();
      MaterializeNarrowNbaQueue();
      return std::unexpected(*runtime_error);
    }
    if (pending_stop.has_value() || paused_by_step) {
      MaterializePendingFfBatches();
      MaterializeNarrowNbaQueue();
      break;
    }

    // 4. POSTPONED / READ-ONLY SYNCH REGION (`assert final`, `$strobe`, `$monitor`, VPI)
    bool settled_this_iter = false;
    if (!time_slot_settled) {
      current_region = SimRegion::kPostponed;
      FlushFinalDeferredAsserts(design, state, now);
      if (!strobe_queue.empty()) {
        std::vector<StrobeEntry> strobes = std::move(strobe_queue);
        strobe_queue.clear();
        for (const auto& entry : strobes) {
          std::vector<Logic4> scratch_locals = entry.locals_snapshot;
          const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &scratch_locals);
          EmitStdout(FormatDisplay(design, state, *entry.stmt, scratch_locals, now));
        }
      }
      if (!file_strobe_queue.empty()) {
        std::vector<FileStrobeEntry> fstrobes = std::move(file_strobe_queue);
        file_strobe_queue.clear();
        for (const auto& entry : fstrobes) {
          std::vector<Logic4> scratch_locals = entry.locals_snapshot;
          const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &scratch_locals);
          const std::string formatted =
              FormatDisplayArgs(design, state, entry.stmt->args, scratch_locals, now);
          ExecFileWrite(entry.fd, formatted, true);
        }
      }
      FlushMonitorPostponed(design, state, now);
      CommitPendingSampledClockHistory(design, now);
      while (!ro_synch_callbacks.empty() && !ShouldHaltExecution()) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(ro_synch_callbacks);
        ro_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (ShouldHaltExecution()) {
            break;
          }
        }
      }
      RecordClockingHistory(now, state);
      if (!ShouldHaltExecution() && owner_kernel_->hook_ != nullptr) {
        const auto wv_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
        owner_kernel_->hook_->OnPostponed(now, state);
        if (phase_profile_enabled_) [[unlikely]] {
          phase_stats_.wave_dump_ns +=
              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - wv_t0)
                                        .count());
          ++phase_stats_.wave_dump_calls;
        }
      }
      // 4b. END-OF-SIM-TIME REGION (IEEE 1800-2023 §38.4 / VPI `cbAtEndOfSimTime`)
      while (!end_of_sim_time_callbacks.empty() && !ShouldHaltExecution()) {
        std::vector<Kernel::ExternalCallback> cbs = std::move(end_of_sim_time_callbacks);
        end_of_sim_time_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (ShouldHaltExecution()) {
            break;
          }
        }
      }
      MaybeRunAutoGc();
      time_slot_settled = true;
      settled_this_iter = true;
      if (phase_profile_enabled_) [[unlikely]] {
        ++phase_stats_.total_timesteps;
        MaybeEmitPhaseHeartbeat(now);
      }
    }

    if (pending_implicit_finish) {
      RequestSystemFinish();
    }
    if (ShouldHaltExecution()) {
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
        AdvanceNowTo(*bp_t);
        if (auto thit = debugger.CheckTimeHit(now, 0); thit.has_value()) {
          pending_stop = std::move(*thit);
          break;
        }
      }
    }

    if (slice.max_time.has_value() && next_time > *slice.max_time) {
      hit_time_limit = true;
      if (*slice.max_time > now) {
        // No scheduled events exist at `*slice.max_time`; mark the idle target slot settled so
        // a subsequent `StepTime(1)` advances to the next active event rather than burning a
        // step on an empty slot. Any subsequent `ExternalDeposit`/`ExternalForce`/callback
        // injection at `now` clears `time_slot_settled` so Postponed runs when settled.
        AdvanceNowTo(*slice.max_time, /*settled=*/true);
      }
      break;
    }
    AdvanceNowTo(next_time);

    // Capture Preponed state (IEEE 1800-2023 §4.4.2.1) BEFORE GLS, gate/switch,
    // or external callbacks mutate `state` at the start of the new time slot.
    CapturePreponedState(state);

    if (!use_time_wheel) {
      continue;
    }

    TimeSlot slot = std::move(time_wheel.begin()->second);
    time_wheel.erase(time_wheel.begin());
    FlushGlsEventsAtTime(design, state, now);
    FlushGateSwitchEventsAtTime(state, now);
    for (ProcessId pid : slot.wake_procs) {
      (void)WakeBlockedProcess(pid, ProcWaitKind::kDelay);
    }
    if (!next_start_of_sim_time_callbacks.empty()) {
      for (auto& cb : next_start_of_sim_time_callbacks) {
        start_of_sim_time_callbacks.push_back(std::move(cb));
      }
      next_start_of_sim_time_callbacks.clear();
    }
    if (slot.extras != nullptr) {
      TimeSlotExtras& ex = *slot.extras;
      for (const auto& [ev_h, is_re] : ex.delayed_event_triggers) {
        if (is_re) {
          re_nba_event_triggers.push_back(ev_h);
        } else {
          nba_event_triggers.push_back(ev_h);
        }
      }
      for (auto& nw : ex.delayed_nba_signals) {
        nba_signal_queue.push_back(std::move(nw));
      }
      for (auto& na : ex.delayed_nba_arrays) {
        nba_array_queue.push_back(std::move(na));
      }
      for (auto& nw : ex.delayed_re_nba_signals) {
        re_nba_signal_queue.push_back(std::move(nw));
      }
      for (auto& na : ex.delayed_re_nba_arrays) {
        re_nba_array_queue.push_back(std::move(na));
      }
      for (auto& cb : ex.start_of_sim_time_callbacks) {
        start_of_sim_time_callbacks.push_back(std::move(cb));
      }
      for (auto& cb : ex.nba_synch_callbacks) {
        nba_synch_callbacks.push_back(std::move(cb));
      }
      for (auto& cb : ex.rw_synch_callbacks) {
        rw_synch_callbacks.push_back(std::move(cb));
      }
      for (auto& cb : ex.ro_synch_callbacks) {
        ro_synch_callbacks.push_back(std::move(cb));
      }
      for (auto& cb : ex.end_of_sim_time_callbacks) {
        end_of_sim_time_callbacks.push_back(std::move(cb));
      }
    }
    if (!next_sim_time_callbacks.empty()) {
      std::vector<Kernel::ExternalCallback> cbs = std::move(next_sim_time_callbacks);
      next_sim_time_callbacks.clear();
      for (auto& cb : cbs) {
        if (cb) {
          cb();
        }
        if (ShouldHaltExecution()) {
          break;
        }
      }
    }
    if (slot.extras != nullptr) {
      for (auto& cb : slot.extras->ext_callbacks) {
        if (cb) {
          cb();
        }
        if (ShouldHaltExecution()) {
          break;
        }
      }
    }
  }

  if (!pending_ff_batches_.empty()) {
    MaterializePendingFfBatches();
  }
  if (!narrow_nba_queue.empty()) {
    MaterializeNarrowNbaQueue();
  }

  const bool paused_debug = pending_stop.has_value() || paused_by_step ||
                            (hit_time_limit && slice.stop_on_time_limit_pauses);
  if (!paused_debug && term_state == SimTermState::kRunning && !hit_time_limit &&
      time_wheel.empty() && !next_lp_wakeup().has_value() && !has_pending_work_at_now()) {
    term_state = SimTermState::kEventExhausted;
  }

  const bool stopped_ext = (term_state == SimTermState::kStoppedExternally);
  const bool stopped_by_sys = (term_state == SimTermState::kStoppedBySvStop);
  const bool finished_by_sys = (term_state == SimTermState::kFinishedBySysTask);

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
  } else if (stopped_ext) {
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
