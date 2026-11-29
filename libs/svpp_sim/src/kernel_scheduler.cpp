#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <limits>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Kernel(const ir::SimDesign& design, RunOptions options)
    : design_(design), options_(std::move(options)), impl_(std::make_unique<Impl>()) {
  impl_->owner_kernel_ = this;
  if (options_.max_mem_bytes_override.has_value()) {
    impl_->hvl_heap.SetMemoryCapBytes(*options_.max_mem_bytes_override);
  } else if (options_.max_mem_mb > 0u) {
    constexpr uint64_t kBytesPerMiB = 1024ULL * 1024ULL;
    constexpr uint64_t kMaxMiB = std::numeric_limits<uint64_t>::max() / kBytesPerMiB;
    const uint64_t cap_bytes = (options_.max_mem_mb > kMaxMiB)
                                   ? std::numeric_limits<uint64_t>::max()
                                   : (options_.max_mem_mb * kBytesPerMiB);
    impl_->hvl_heap.SetMemoryCapBytes(cap_bytes);
  }

  // 1. Populate `StateBuffer` with all signals & unpacked arrays, and pre-allocate HVL handles.
  impl_->string_signals.resize(design_.signals.size());
  for (const ir::SimSignal& s : design_.signals) {
    Logic4 init = s.init_val;
    if (s.hvl_kind == ir::HvlKind::kEvent) {
      init = Logic4::FromU64(64, impl_->hvl_heap.AllocEvent(), false);
    } else if (s.hvl_kind == ir::HvlKind::kQueue) {
      init = Logic4::FromU64(
          64, impl_->hvl_heap.AllocQueue(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string),
          false);
    } else if (s.hvl_kind == ir::HvlKind::kDynArray) {
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocDynArray(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string),
          false);
    } else if (s.hvl_kind == ir::HvlKind::kAssocArray) {
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocAssocArray(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_key_is_string),
          false);
    }
    (void)state_.AddSignal(s.width, s.is_signed, s.four_state, init);
  }
  for (const ir::SimArray& a : design_.arrays) {
    (void)state_.AddArray(a.elem_width, a.total_elems, a.elem_signed, a.elem_four_state,
                          a.elem_init);
  }

  // 2. Initialize multi-driver net slots to AllZ.
  impl_->net_drivers.resize(design_.nets.size());
  for (size_t i = 0; i < design_.nets.size(); ++i) {
    const ir::SimNet& net = design_.nets[i];
    impl_->net_drivers[i].reserve(net.drivers.size());
    for (const ir::NetDriverSlot& ds : net.drivers) {
      impl_->net_drivers[i].push_back(Logic4::AllZ(ds.width, false));
    }
  }

  // 3. Build static fanout, concurrent SVA clock map, clocking skew tracking & partition plan.
  impl_->active_work_dir = options_.work_dir;
  for (const ir::SimClockingBlock& cb : design_.clockings) {
    if (cb.input_skew > 0) {
      impl_->track_clocking_history = true;
      break;
    }
    for (const auto& [sn, sk] : cb.input_skews) {
      (void)sn;
      if (sk > 0) {
        impl_->track_clocking_history = true;
        break;
      }
    }
  }
  impl_->static_fanout.resize(design_.signals.size());
  impl_->array_fanout.resize(design_.arrays.size());
  impl_->dynamic_waiters.resize(design_.signals.size());
  impl_->procs.resize(design_.processes.size());
  impl_->sva_monitors.resize(design_.assertions.size());
  impl_->sva_by_clock.resize(design_.signals.size());
  for (uint32_t i = 0; i < design_.assertions.size(); ++i) {
    const SignalId clk = design_.assertions[i].clock_sig;
    if (clk.IsValid() && clk.Index() < impl_->sva_by_clock.size()) {
      impl_->sva_by_clock[clk.Index()].push_back(i);
    }
  }

  const uint32_t parts = (options_.backend == BackendKind::kCpuParallel)
                             ? std::max<uint32_t>(1, options_.threads)
                             : 1u;
  impl_->plan = ir::BuildPartitionPlan(design_, parts);
  impl_->parallel_logs.resize(parts);

#ifdef SVPP_HAS_TASKFLOW
  if (options_.backend == BackendKind::kCpuParallel && parts > 1u) {
    impl_->executor = std::make_unique<tf::Executor>(parts);
  }
#endif

  for (size_t i = 0; i < design_.processes.size(); ++i) {
    const ir::SimProcess& proc = design_.processes[i];
    Impl::ProcRuntime& pr = impl_->procs[i];
    for (const ir::LocalSlotMeta& lm : proc.locals) {
      pr.locals.push_back(lm.init_val);
    }

    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive ||
        proc.kind == ir::SimProcessKind::kAlwaysComb) {
      for (const ir::Sensitivity& s : proc.sensitivity) {
        impl_->static_fanout[s.signal.Index()].push_back(proc.id);
      }
      for (ArrayId aid : proc.read_arrays) {
        if (aid.IsValid() && aid.Index() < impl_->array_fanout.size()) {
          impl_->array_fanout[aid.Index()].push_back(proc.id);
        }
      }
      impl_->EnqueueActive(proc.id);
    } else if (proc.kind == ir::SimProcessKind::kInitial) {
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
      impl_->EnqueueActive(proc.id);
    } else if (proc.kind == ir::SimProcessKind::kAlways ||
               proc.kind == ir::SimProcessKind::kAlwaysFf ||
               proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kAlwaysLoop, .stmt = proc.body.get()});
      impl_->EnqueueActive(proc.id);
    }
  }
}

Kernel::~Kernel() = default;

Result<RunResult> Kernel::Run() {
  const auto wall_start = std::chrono::steady_clock::now();

  struct OutputFlushGuard {
    Kernel::Impl& impl;
    ~OutputFlushGuard() noexcept { impl.FlushAndCloseOutputs(); }
  } flush_guard{*impl_};

  impl_->ReportHeapLimitIfExceeded();
  if (impl_->runtime_error.has_value()) {
    return std::unexpected(*impl_->runtime_error);
  }

  if (solver_ != nullptr) {
    for (const ir::ConstraintClassIR& cc : design_.constraint_classes) {
      SVPP_RETURN_IF_ERROR(solver_->RegisterClass(cc));
    }
  }
  if (coverage_ != nullptr) {
    for (const ir::SimCovergroup& scg : design_.covergroups) {
      SVPP_RETURN_IF_ERROR(coverage_->RegisterCovergroup(scg.spec));
    }
  }
  if (code_cov_ != nullptr) {
    code_cov_->RecordInitialState(state_);
  }

  auto drain_lp_events = [&]() {
    if (lp_ == nullptr) {
      return;
    }
    auto pevs = lp_->DrainPendingEvents();
    for (auto& ev : pevs) {
      if (hook_ != nullptr) {
        hook_->OnPowerDomainEvent(ev);
      }
      impl_->power_events.push_back(std::move(ev));
    }
    auto psts = lp_->DrainPendingPstTransitions();
    for (auto& tr : psts) {
      if (hook_ != nullptr) {
        hook_->OnPstTransitionEvent(tr);
      }
      impl_->pst_transitions.push_back(std::move(tr));
    }
  };

  auto notify_lp_changes = [&](const std::vector<SignalId>& changed) {
    for (SignalId sig : changed) {
      if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
        continue;
      }
      const auto cur = state_.ReadEffective(sig);
      if (!cur.has_value()) {
        continue;
      }
      const Logic4 prev =
          (sig.Index() < impl_->lp_prev_state.size()) ? impl_->lp_prev_state[sig.Index()] : *cur;
      impl_->OnSignalChanged(sig, prev, *cur, ProcessId::Invalid());
    }
  };

  if (lp_ != nullptr) {
    impl_->lp_prev_state.clear();
    impl_->lp_prev_state.reserve(design_.signals.size());
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      impl_->lp_prev_state.push_back(
          state_.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    SVPP_RETURN_IF_ERROR(lp_->OnElaborate(design_, state_));
    drain_lp_events();
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      const SignalId sid(static_cast<uint32_t>(i));
      if (const auto cur = state_.ReadEffective(sid); cur.has_value()) {
        if (!EvalCaseEq(impl_->lp_prev_state[i], *cur, false).IsTrue()) {
          const Logic4 prev = impl_->lp_prev_state[i];
          impl_->OnSignalChanged(sid, prev, *cur, ProcessId::Invalid());
        }
      }
    }
  }

  if (options_.vcd_path.has_value()) {
    SVPP_RETURN_IF_ERROR(impl_->vcd.Open(*options_.vcd_path, design_));
    std::vector<Logic4> init_vals;
    init_vals.reserve(design_.signals.size());
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      init_vals.push_back(
          state_.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    impl_->vcd.WriteInitial(0, init_vals);
  }

  bool hit_time_limit = false;
  impl_->RecordClockingHistory(0, state_);

  while (!impl_->stop_requested && !impl_->CheckExternalStop()) {
    impl_->current_delta = 0;
    // IEEE 1800-2023 §4.4.2.1: capture Preponed-region state at entry of each time slot
    // so clocking-block `#1step` input reads see the exact pre-edge values!
    impl_->preponed_state = state_;

    // -------------------------------------------------------------------------
    // Delta-cycle convergence loop at current timestamp `now_`
    // -------------------------------------------------------------------------
    while (!impl_->stop_requested && !impl_->CheckExternalStop()) {
      // 1. ACTIVE REGION
      if (!impl_->active_queue.empty()) {
        ++impl_->delta_count;
        ++impl_->current_delta;
        if (options_.max_deltas_per_time > 0u &&
            impl_->current_delta > options_.max_deltas_per_time) {
          return std::unexpected(Error::Make(
              ErrorCode::kWatchdogTimeout,
              fmt::format(
                  "delta-cycle limit ({}) exceeded at time {} (zero-delay combinational loop?)",
                  options_.max_deltas_per_time, now_)));
        }

        // Drain current Active wave.
        std::vector<ProcessId> parallel_wave;
        std::vector<ProcessId> serial_wave;
        while (!impl_->active_queue.empty()) {
          const ProcessId pid = impl_->active_queue.front();
          impl_->active_queue.pop_front();
          impl_->procs[pid.Index()].queued_active = false;
          const bool is_par = pid.Index() < impl_->plan.parallel_eligible.size() &&
                              impl_->plan.parallel_eligible[pid.Index()];
          if (is_par) {
            parallel_wave.push_back(pid);
          } else {
            serial_wave.push_back(pid);
          }
        }

        // Evaluate pure combinational continuous assigns & gates (parallel or scalar).
        if (!parallel_wave.empty()) {
#ifdef SVPP_HAS_TASKFLOW
          if (options_.backend == BackendKind::kCpuParallel && impl_->executor != nullptr &&
              parallel_wave.size() >= 2u) {
            const uint32_t nparts = impl_->plan.num_partitions;
            std::vector<std::vector<ProcessId>> per_part(nparts);
            for (ProcessId pid : parallel_wave) {
              per_part[impl_->plan.process_partition[pid.Index()]].push_back(pid);
            }
            for (SimWriteLog& log : impl_->parallel_logs) {
              log.Clear();
            }

            tf::Taskflow flow;
            for (uint32_t p = 0; p < nparts; ++p) {
              if (per_part[p].empty()) {
                continue;
              }
              flow.emplace([this, p, &per_part]() {
#ifdef __APPLE__
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
                SimWriteLog& log = impl_->parallel_logs[p];
                for (ProcessId pid : per_part[p]) {
                  impl_->EvalCombinationalIntoLog(design_, state_, design_.processes[pid.Index()],
                                                  now_, log);
                }
              });
            }
            impl_->executor->run(flow).wait();
            if (impl_->runtime_error.has_value()) {
              return std::unexpected(*impl_->runtime_error);
            }

            // Deterministic merge in strict ascending ProcessId order!
            std::vector<SimWriteLog::DirectWrite> merged_direct;
            std::vector<SimWriteLog::NetDriverWrite> merged_net;
            std::vector<SimWriteLog::ArrayWrite> merged_array;
            for (SimWriteLog& log : impl_->parallel_logs) {
              for (auto& w : log.direct_writes)
                merged_direct.push_back(std::move(w));
              for (auto& w : log.net_writes)
                merged_net.push_back(std::move(w));
              for (auto& w : log.array_writes)
                merged_array.push_back(std::move(w));
            }
            std::ranges::sort(merged_direct,
                              [](const auto& a, const auto& b) { return a.proc.raw < b.proc.raw; });
            std::ranges::sort(merged_net,
                              [](const auto& a, const auto& b) { return a.proc.raw < b.proc.raw; });
            std::ranges::sort(merged_array,
                              [](const auto& a, const auto& b) { return a.proc.raw < b.proc.raw; });
            for (const auto& w : merged_direct) {
              if (!w.slice_lsb.has_value()) {
                impl_->CommitSignalWrite(design_, state_, w.sig, w.value, w.proc);
              } else {
                const auto cur = state_.ReadDriven(w.sig);
                if (cur.has_value()) {
                  const Logic4 updated =
                      ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
                  impl_->CommitSignalWrite(design_, state_, w.sig, updated, w.proc);
                }
              }
            }
            for (const auto& w : merged_net) {
              impl_->CommitNetDriverWrite(design_, state_, w.net, w.driver, w.value, w.proc);
            }
            for (const auto& w : merged_array) {
              impl_->CommitArrayWrite(state_, w.arr, w.linear_idx, w.value, w.slice_lsb,
                                      w.slice_width);
            }
          } else
#endif
          {
            SimWriteLog& log = impl_->parallel_logs[0];
            log.Clear();
            for (ProcessId pid : parallel_wave) {
              const ir::SimProcess& proc = design_.processes[pid.Index()];
              impl_->EvalCombinationalIntoLog(design_, state_, proc, now_, log);
              if (impl_->runtime_error.has_value() || impl_->stop_requested) {
                break;
              }
            }
            if (impl_->runtime_error.has_value()) {
              return std::unexpected(*impl_->runtime_error);
            }
            for (const auto& w : log.direct_writes) {
              if (!w.slice_lsb.has_value()) {
                impl_->CommitSignalWrite(design_, state_, w.sig, w.value, w.proc);
              } else {
                const auto cur = state_.ReadDriven(w.sig);
                if (cur.has_value()) {
                  const Logic4 updated =
                      ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
                  impl_->CommitSignalWrite(design_, state_, w.sig, updated, w.proc);
                }
              }
            }
            for (const auto& w : log.net_writes) {
              impl_->CommitNetDriverWrite(design_, state_, w.net, w.driver, w.value, w.proc);
            }
            for (const auto& w : log.array_writes) {
              impl_->CommitArrayWrite(state_, w.arr, w.linear_idx, w.value, w.slice_lsb,
                                      w.slice_width);
            }
          }
          if (impl_->runtime_error.has_value()) {
            return std::unexpected(*impl_->runtime_error);
          }
          if (impl_->stop_requested) {
            break;
          }
        }

        // Execute procedural processes in deterministic order.
        for (ProcessId pid : serial_wave) {
          if (impl_->CheckExternalStop()) {
            break;
          }
          if (pid.Index() < design_.processes.size()) {
            const ir::SimProcess& proc = design_.processes[pid.Index()];
            if (proc.kind == ir::SimProcessKind::kAlwaysComb) {
              Impl::ProcRuntime& pr = impl_->procs[pid.Index()];
              pr.frames.clear();
              pr.finished = false;
              pr.frames.push_back(
                  Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
            }
          }
          SVPP_RETURN_IF_ERROR(
              impl_->RunProceduralProcess(design_, state_, pid, now_, options_.work_dir));
          if (impl_->runtime_error.has_value()) {
            return std::unexpected(*impl_->runtime_error);
          }
          if (impl_->stop_requested) {
            break;
          }
        }
        continue;
      }

      // 2. INACTIVE REGION (`#0` resumptions)
      if (!impl_->inactive_queue.empty()) {
        while (!impl_->inactive_queue.empty()) {
          impl_->EnqueueActive(impl_->inactive_queue.front());
          impl_->inactive_queue.pop_front();
        }
        continue;
      }

      // 3. NBA REGION (non-blocking `<=` updates & `->>` non-blocking event triggers)
      if (!impl_->nba_signal_queue.empty() || !impl_->nba_array_queue.empty() ||
          !impl_->nba_event_triggers.empty()) {
        std::vector<Impl::NbaSignalWrite> sig_writes = std::move(impl_->nba_signal_queue);
        std::vector<Impl::NbaArrayWrite> arr_writes = std::move(impl_->nba_array_queue);
        std::vector<uint32_t> ev_triggers = std::move(impl_->nba_event_triggers);
        impl_->nba_signal_queue.clear();
        impl_->nba_array_queue.clear();
        impl_->nba_event_triggers.clear();

        for (const auto& w : sig_writes) {
          if (!w.slice_lsb.has_value()) {
            impl_->CommitSignalWrite(design_, state_, w.sig, w.value, w.driver);
          } else {
            const auto cur = state_.ReadDriven(w.sig);
            if (cur.has_value()) {
              const Logic4 updated = ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
              impl_->CommitSignalWrite(design_, state_, w.sig, updated, w.driver);
            }
          }
        }
        for (const auto& w : arr_writes) {
          impl_->CommitArrayWrite(state_, w.arr, w.linear_idx, w.value, w.slice_lsb, w.slice_width);
        }
        for (uint32_t eh : ev_triggers) {
          impl_->TriggerEventHandle(eh, now_);
        }
        continue;
      }

      // 3a. OBSERVED REGION (IEEE 1800-2023 §4.4.2.5 — Concurrent SVA & event covergroups)
      if (!impl_->pending_sva_ticks.empty()) {
        impl_->EvaluatePendingSvaTicks(design_, state_, now_);
        if (!impl_->active_queue.empty() || !impl_->inactive_queue.empty() ||
            !impl_->nba_signal_queue.empty()) {
          continue;
        }
      }
      if (!impl_->pending_cov_samples.empty()) {
        std::vector<uint32_t> cov_handles = std::move(impl_->pending_cov_samples);
        impl_->pending_cov_samples.clear();
        const std::vector<ir::IrExprPtr> empty_args;
        const std::vector<Logic4> empty_locals;
        for (uint32_t ch : cov_handles) {
          impl_->SampleCovergroupInstance(design_, state_, ch, empty_args, empty_locals, now_, 0);
          if (impl_->stop_requested) {
            break;
          }
        }
      }

      // 3b. READ-WRITE SYNCH REGION (IEEE 1800 §38.4.2 / VPI `cbReadWriteSynch`)
      if (!impl_->rw_synch_callbacks.empty()) {
        std::vector<ExternalCallback> cbs = std::move(impl_->rw_synch_callbacks);
        impl_->rw_synch_callbacks.clear();
        for (auto& cb : cbs) {
          if (cb) {
            cb();
          }
          if (impl_->stop_requested) {
            break;
          }
        }
        if (!impl_->active_queue.empty() || !impl_->inactive_queue.empty() ||
            !impl_->nba_signal_queue.empty() || !impl_->nba_array_queue.empty() ||
            !impl_->nba_event_triggers.empty() || !impl_->rw_synch_callbacks.empty()) {
          continue;
        }
      }

      // 3c. IEEE 1801 UPF POWER NETWORK EVALUATION (post-delta convergence)
      if (lp_ != nullptr) {
        std::vector<SignalId> lp_changed;
        SVPP_RETURN_IF_ERROR(lp_->OnPostDelta(now_, impl_->current_delta, state_, lp_changed));
        drain_lp_events();
        if (!lp_changed.empty()) {
          notify_lp_changes(lp_changed);
          if (!impl_->active_queue.empty() || !impl_->inactive_queue.empty() ||
              !impl_->nba_signal_queue.empty() || !impl_->nba_array_queue.empty() ||
              !impl_->nba_event_triggers.empty()) {
            continue;
          }
        }
      }

      // All Active, Inactive, NBA, and ReadWriteSynch regions empty -> converge to Postponed!
      break;
    }

    if (impl_->runtime_error.has_value()) {
      return std::unexpected(*impl_->runtime_error);
    }

    if (lp_ != nullptr && !impl_->stop_requested) {
      std::vector<SignalId> lp_changed;
      SVPP_RETURN_IF_ERROR(lp_->OnPreTimestep(now_, state_, lp_changed));
      drain_lp_events();
      if (!lp_changed.empty()) {
        notify_lp_changes(lp_changed);
      }
    }

    // 4. POSTPONED / READ-ONLY SYNCH REGION (`$strobe` + VPI `cbReadOnlySynch` + PhaseHook)
    if (!impl_->strobe_queue.empty()) {
      std::vector<Impl::StrobeEntry> strobes = std::move(impl_->strobe_queue);
      impl_->strobe_queue.clear();
      for (const auto& entry : strobes) {
        impl_->stdout_buf +=
            impl_->FormatDisplay(design_, state_, *entry.stmt, entry.locals_snapshot, now_);
      }
    }
    while (!impl_->ro_synch_callbacks.empty() && !impl_->stop_requested) {
      std::vector<ExternalCallback> cbs = std::move(impl_->ro_synch_callbacks);
      impl_->ro_synch_callbacks.clear();
      for (auto& cb : cbs) {
        if (cb) {
          cb();
        }
        if (impl_->stop_requested) {
          break;
        }
      }
    }
    impl_->RecordClockingHistory(now_, state_);
    if (!impl_->stop_requested && hook_ != nullptr) {
      hook_->OnPostponed(now_, state_);
    }

    if (impl_->stop_requested) {
      break;
    }

    // 5. ADVANCE TIME WHEEL
    if (impl_->time_wheel.empty()) {
      break;
    }
    const uint64_t next_time = impl_->time_wheel.begin()->first;
    if (options_.max_time.has_value() && next_time > *options_.max_time) {
      hit_time_limit = true;
      now_ = *options_.max_time;
      break;
    }
    now_ = next_time;
    Impl::TimeSlot slot = std::move(impl_->time_wheel.begin()->second);
    impl_->time_wheel.erase(impl_->time_wheel.begin());
    for (ProcessId pid : slot.wake_procs) {
      impl_->procs[pid.Index()].waiting_delay = false;
      impl_->EnqueueActive(pid);
    }
    if (!impl_->next_sim_time_callbacks.empty()) {
      std::vector<ExternalCallback> cbs = std::move(impl_->next_sim_time_callbacks);
      impl_->next_sim_time_callbacks.clear();
      for (auto& cb : cbs) {
        if (cb) {
          cb();
        }
        if (impl_->stop_requested) {
          break;
        }
      }
    }
    for (auto& cb : slot.ext_callbacks) {
      if (cb) {
        cb();
      }
      if (impl_->stop_requested) {
        break;
      }
    }
  }

  const bool finished_by_sys = impl_->stop_requested && !impl_->stopped_externally;

  // Execute `final` blocks before returning (skipped on external stop/signal).
  if (!impl_->stopped_externally) {
    for (const ir::SimProcess& proc : design_.processes) {
      if (proc.kind == ir::SimProcessKind::kFinal && proc.body != nullptr) {
        impl_->stop_requested = false;
        Impl::ProcRuntime& pr = impl_->procs[proc.id.Index()];
        pr.finished = false;
        pr.frames.push_back(
            Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
        SVPP_RETURN_IF_ERROR(
            impl_->RunProceduralProcess(design_, state_, proc.id, now_, options_.work_dir));
      }
    }
  }

  impl_->FlushAndCloseOutputs();

  if (lp_ != nullptr) {
    SVPP_RETURN_IF_ERROR(lp_->OnPostStop(state_));
    drain_lp_events();
  }

  if (hit_time_limit && options_.strict_time_limit) {
    return std::unexpected(
        Error::Make(ErrorCode::kTimeLimit,
                    fmt::format("simulation reached --max-time {}", *options_.max_time)));
  }

  const auto wall_end = std::chrono::steady_clock::now();
  const auto wall_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(wall_end - wall_start).count());

  return RunResult{
      .end_time = now_,
      .delta_count = impl_->delta_count,
      .wall_us = wall_us,
      .finished_by_system_task = finished_by_sys,
      .hit_time_limit = hit_time_limit,
      .stopped_externally = impl_->stopped_externally,
      .stdout_text = std::move(impl_->stdout_buf),
      .assertions_passed = impl_->assertions_passed,
      .assertions_failed = impl_->assertions_failed,
      .assertions_vacuous = impl_->assertions_vacuous,
      .assertions_covered = impl_->assertions_covered,
      .assertion_events = std::move(impl_->assertion_events),
      .illegal_bin_hits = std::move(impl_->illegal_bin_hits),
      .power_events = std::move(impl_->power_events),
      .pst_transitions = std::move(impl_->pst_transitions),
  };
}

const HvlHeap& Kernel::Heap() const noexcept {
  return impl_->hvl_heap;
}

KernelSnapshot Kernel::CaptureSnapshot() const {
  return KernelSnapshot{
      .time = now_,
      .state = state_,
      .hvl_heap = impl_->hvl_heap,
      .string_signals = impl_->string_signals,
      .net_drivers = impl_->net_drivers,
      .solver_snapshot = solver_ != nullptr ? solver_->CaptureSnapshot() : nullptr,
      .coverage_snapshot = coverage_ != nullptr ? coverage_->CaptureSnapshot() : nullptr,
  };
}

void Kernel::RestoreSnapshot(const KernelSnapshot& snap) {
  now_ = snap.time;
  state_ = snap.state;
  impl_->hvl_heap = snap.hvl_heap;
  impl_->string_signals = snap.string_signals;
  impl_->net_drivers = snap.net_drivers;
  impl_->preponed_state = snap.state;
  if (solver_ != nullptr && snap.solver_snapshot != nullptr) {
    solver_->RestoreSnapshot(snap.solver_snapshot);
  }
  if (coverage_ != nullptr && snap.coverage_snapshot != nullptr) {
    coverage_->RestoreSnapshot(snap.coverage_snapshot);
  }
}

Result<Logic4> Kernel::InvokeSubprogram(uint32_t subprogram_id, std::vector<Logic4> args) {
  if (subprogram_id >= design_.subprograms.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("invalid subprogram ID {} in InvokeSubprogram", subprogram_id)));
  }
  ir::FuncCallIrExpr call;
  call.subprogram_id = subprogram_id;
  for (Logic4& v : args) {
    call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = std::move(v)},
        .loc = SourceLoc::Unknown(),
    }));
  }
  StateBuffer* prev_mut = impl_->mut_state_for_calls_;
  impl_->mut_state_for_calls_ = &state_;
  const std::vector<Logic4> empty_locals;
  const Impl::EvalVal res =
      impl_->EvalPureOrMutatingFunc(design_, state_, call, empty_locals, now_, 0);
  impl_->mut_state_for_calls_ = prev_mut;
  if (impl_->runtime_error.has_value()) {
    Error err = std::move(*impl_->runtime_error);
    impl_->runtime_error.reset();
    return std::unexpected(std::move(err));
  }
  return res.logic;
}

void Kernel::ScheduleAfterDelay(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[now_ + delay].ext_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadWriteSynch(ExternalCallback cb) {
  if (cb) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadOnlySynch(ExternalCallback cb) {
  if (cb) {
    impl_->ro_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleNextSimTime(ExternalCallback cb) {
  if (cb) {
    impl_->next_sim_time_callbacks.push_back(std::move(cb));
  }
}

void Kernel::RequestFinish() {
  impl_->stop_requested = true;
}

Status Kernel::ExternalDeposit(SignalId sig, const Logic4& val) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  impl_->CommitSignalWrite(design_, state_, sig, val, ProcessId::Invalid());
  return OkStatus();
}

Status Kernel::ExternalForce(SignalId sig, const Logic4& val) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state_.ReadEffective(sig);
  const ir::SimSignal& meta = design_.signals[sig.Index()];
  Logic4 sized = val.Resize(meta.width, meta.is_signed);
  if (!meta.four_state) {
    sized = sized.ToTwoState();
  }
  SVPP_ASSIGN_OR_RETURN(const bool changed, state_.Force(sig, sized));
  if (changed && prev.has_value()) {
    if (const auto cur = state_.ReadEffective(sig); cur.has_value()) {
      impl_->OnSignalChanged(sig, *prev, *cur, ProcessId::Invalid());
    }
  }
  return OkStatus();
}

Status Kernel::ExternalRelease(SignalId sig) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state_.ReadEffective(sig);
  SVPP_ASSIGN_OR_RETURN(const bool changed, state_.Release(sig));
  if (changed && prev.has_value()) {
    if (const auto cur = state_.ReadEffective(sig); cur.has_value()) {
      impl_->OnSignalChanged(sig, *prev, *cur, ProcessId::Invalid());
    }
  }
  return OkStatus();
}

}  // namespace svpp::sim
