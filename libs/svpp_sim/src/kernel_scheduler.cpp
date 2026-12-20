#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <limits>

#include "kernel_gate_switch_internal.hpp"
#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::Impl() = default;
Kernel::Impl::~Impl() {
  AbortAllDpiFibers();
}

Kernel::Kernel(const ir::SimDesign& design, RunOptions options)
    : design_(design), options_(std::move(options)), impl_(std::make_unique<Impl>()) {
  impl_->owner_kernel_ = this;
  impl_->prng_state = (options_.prng_seed != 0u) ? options_.prng_seed : 0x9E3779B97F4A7C15ULL;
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
    std::vector<uint32_t> elem_offs;
    if (!s.struct_fields.empty()) {
      for (const ir::StructFieldInfo& sf : s.struct_fields) {
        if (sf.width == 64u && !sf.is_real) {
          elem_offs.push_back(sf.lsb_offset);
        }
      }
    }
    if (s.hvl_kind == ir::HvlKind::kEvent) {
      init = Logic4::FromU64(64, impl_->hvl_heap.AllocEvent(), false);
    } else if (s.hvl_kind == ir::HvlKind::kQueue) {
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocQueue(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string,
                                     s.queue_capacity,
                                     s.class_id.IsValid() || s.hvl_elem_kind != ir::HvlKind::kNone,
                                     elem_offs, s.elem_queue_capacity),
          false);
    } else if (s.hvl_kind == ir::HvlKind::kDynArray) {
      const bool outer_4s = (s.hvl_elem_kind != ir::HvlKind::kNone) ? false : s.hvl_elem_four_state;
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocDynArray(
              s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string, s.fixed_array_size,
              outer_4s, s.fixed_array_lo, s.fixed_array_descending,
              s.class_id.IsValid() || s.hvl_elem_kind != ir::HvlKind::kNone, elem_offs,
              s.elem_queue_capacity),
          false);
    } else if (s.hvl_kind == ir::HvlKind::kAssocArray) {
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocAssocArray(
              s.hvl_elem_width, s.hvl_elem_signed, s.hvl_key_is_string,
              s.class_id.IsValid() || s.hvl_elem_kind != ir::HvlKind::kNone,
              s.hvl_key_class_id.IsValid(), elem_offs, s.hvl_elem_is_string, s.elem_queue_capacity),
          false);
    }
    (void)state_.AddSignal(s.width, s.is_signed, s.four_state, init);
  }
  for (const ir::SimArray& a : design_.arrays) {
    (void)state_.AddArray(a.elem_width, a.total_elems, a.elem_signed, a.elem_four_state,
                          a.elem_init);
  }
  if (auto cert = state_.BuildLayoutCertificate(); cert.has_value()) {
    impl_->layout_cert = *cert;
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
  impl_->InitClockingRuntime(design_);
  impl_->static_fanout.resize(design_.signals.size());
  impl_->array_fanout.resize(design_.arrays.size());
  impl_->continuous_writers.resize(design_.signals.size());
  impl_->dynamic_waiters.resize(design_.signals.size());
  impl_->procs.resize(design_.processes.size());
  impl_->sva_monitors.resize(design_.assertions.size());
  impl_->sva_by_clock.resize(design_.signals.size());
  for (uint32_t i = 0; i < design_.assertions.size(); ++i) {
    const auto reg_sva_clk = [&](SignalId c) {
      if (c.IsValid() && c.Index() < impl_->sva_by_clock.size()) {
        auto& vec = impl_->sva_by_clock[c.Index()];
        if (std::ranges::find(vec, i) == vec.end()) {
          vec.push_back(i);
        }
      }
    };
    reg_sva_clk(design_.assertions[i].clock_sig);
    for (const ir::SvaClockEvent& ec : design_.assertions[i].extra_clocks) {
      reg_sva_clk(ec.sig);
    }
  }

  impl_->InitProgramAndSvaRuntime(design_);
  impl_->InitXPropRuntime(design_);
  impl_->InitGlsTiming(design_);
  impl_->InitGateSwitch(design_);
  impl_->InitProfiler(design_, options_);

  const uint32_t parts = (options_.backend == BackendKind::kCpuParallel)
                             ? std::max<uint32_t>(1, options_.threads)
                             : 1u;
  impl_->plan = ir::BuildPartitionPlan(design_, parts);
  impl_->parallel_logs.resize(parts);
  impl_->parallel_per_part.resize(parts);

  for (size_t i = 0; i < design_.processes.size(); ++i) {
    const ir::SimProcess& proc = design_.processes[i];
    Impl::ProcRuntime& pr = impl_->procs[i];
    pr.owner_scope = proc.scope;
    for (const ir::LocalSlotMeta& lm : proc.locals) {
      pr.locals.push_back(impl_->AllocInitialLocalValue(lm));
    }

    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive ||
        proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      for (const ir::Sensitivity& s : proc.sensitivity) {
        impl_->static_fanout[s.signal.Index()].push_back(proc.id);
      }
      for (SignalId wsig : proc.write_signals) {
        if (wsig.IsValid() && wsig.Index() < impl_->continuous_writers.size()) {
          impl_->continuous_writers[wsig.Index()].push_back(proc.id);
        }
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
               proc.kind == ir::SimProcessKind::kAlwaysFf) {
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kAlwaysLoop, .stmt = proc.body.get()});
      impl_->EnqueueActive(proc.id);
    }
  }
  impl_->SeedTopLevelProcessRngs();
}

Kernel::~Kernel() = default;

const DesignLayoutCertificate& Kernel::LayoutCertificate() const noexcept {
  return impl_->layout_cert;
}

uint64_t Kernel::FastPathEvalCount() const noexcept {
  return impl_->fastpath_eval_count;
}

void Kernel::SetConstraintSolver(ConstraintSolver* solver) noexcept {
  solver_ = solver;
  if (solver_ != nullptr && options_.prng_seed == 0u && !impl_->initialized) {
    if (const uint32_t s = solver_->Seed(); s != 0u) {
      impl_->prng_state = static_cast<uint64_t>(s);
      impl_->SeedTopLevelProcessRngs();
    }
  }
}

Status Kernel::Impl::EnsureInitialized() {
  if (initialized) {
    return OkStatus();
  }
  initialized = true;

  ReportHeapLimitIfExceeded();
  if (runtime_error.has_value()) {
    return std::unexpected(*runtime_error);
  }

  const ir::SimDesign& design = owner_kernel_->design_;
  StateBuffer& state = owner_kernel_->state_;

  if (owner_kernel_->solver_ != nullptr) {
    for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
      SVPP_RETURN_IF_ERROR(owner_kernel_->solver_->RegisterClass(cc));
    }
  }
  if (owner_kernel_->coverage_ != nullptr) {
    for (const ir::SimCovergroup& scg : design.covergroups) {
      SVPP_RETURN_IF_ERROR(owner_kernel_->coverage_->RegisterCovergroup(scg.spec));
    }
  }
  if (owner_kernel_->code_cov_ != nullptr) {
    owner_kernel_->code_cov_->RecordInitialState(state);
  }

  if (owner_kernel_->lp_ != nullptr) {
    lp_prev_state.clear();
    lp_prev_state.reserve(design.signals.size());
    for (size_t i = 0; i < design.signals.size(); ++i) {
      lp_prev_state.push_back(
          state.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    SVPP_RETURN_IF_ERROR(owner_kernel_->lp_->OnElaborate(design, state));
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
    for (size_t i = 0; i < design.signals.size(); ++i) {
      const SignalId sid(static_cast<uint32_t>(i));
      if (const auto cur = state.ReadEffective(sid); cur.has_value()) {
        if (!EvalCaseEq(lp_prev_state[i], *cur, false).IsTrue()) {
          const Logic4 prev = lp_prev_state[i];
          OnSignalChanged(sid, prev, *cur, ProcessId::Invalid());
        }
      }
    }
  }

  if (owner_kernel_->options_.vcd_path.has_value()) {
    SVPP_RETURN_IF_ERROR(vcd.Open(*owner_kernel_->options_.vcd_path, design));
    std::vector<Logic4> init_vals;
    init_vals.reserve(design.signals.size());
    for (size_t i = 0; i < design.signals.size(); ++i) {
      init_vals.push_back(
          state.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    vcd.WriteInitial(0, init_vals);
    vcd.WriteInitialArrays(design, state);
  }

  if (gls_timing != nullptr) {
    gls_timing->InitializeAtZero(state);
  }
  InitGateSwitchAtZero(state);

  initial_state = state;
  RecordClockingHistory(0, state);
  return OkStatus();
}

Status Kernel::Impl::RunFinalBlocksIfNeeded() {
  if (finalized) {
    return OkStatus();
  }
  finalized = true;
  const ir::SimDesign& design = owner_kernel_->design_;
  StateBuffer& state = owner_kernel_->state_;

  if (!stopped_externally) {
    FinalizePendingSvaAtEndOfSim(design, state, owner_kernel_->now_);
    for (const ir::SimProcess& proc : design.processes) {
      if (proc.kind == ir::SimProcessKind::kFinal && proc.body != nullptr) {
        stop_requested = false;
        pending_stop.reset();
        ProcRuntime& pr = procs[proc.id.Index()];
        pr.finished = false;
        pr.killed = false;
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
        SVPP_RETURN_IF_ERROR(RunProceduralProcess(design, state, proc.id, owner_kernel_->now_,
                                                  owner_kernel_->options_.work_dir));
      }
    }
  }

  FlushAndCloseOutputs();
  FlushProfilerOutputIfConfigured();

  if (owner_kernel_->lp_ != nullptr) {
    SVPP_RETURN_IF_ERROR(owner_kernel_->lp_->OnPostStop(state));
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
  }
  return OkStatus();
}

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

  pending_stop.reset();
  if (finished) {
    return RunResult{
        .end_time = now,
        .delta_count = delta_count,
        .wall_us = 0,
        .finished_by_system_task = stop_requested && !stopped_externally,
        .hit_time_limit = false,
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
        .stop_event =
            StopEvent{.reason = StopReason::kFinished, .time = now, .delta = current_delta},
    };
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
    // and execute Pre-Active `cbAtStartOfSimTime` callbacks before Active processes.
    if (current_delta == 0u) {
      preponed_state = state;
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

        // Drain current Active wave into:
        //  - `comb_wave`: parallel-safe continuous assigns, gates & pure `always_comb`
        //  - `fallback_comb_wave`: non-pure continuous assigns/gates (calls/HVL/sysfuncs)
        //  - `serial_wave`: procedural processes (pure `always_ff` batches run in parallel below)
        std::vector<ProcessId> comb_wave;
        std::vector<ProcessId> fallback_comb_wave;
        std::vector<ProcessId> serial_wave;
        const bool has_bp = debugger.HasActiveBreakpoints();
        while (!active_queue.empty()) {
          const ProcessId pid = active_queue.front();
          active_queue.pop_front();
          procs[pid.Index()].queued_active = false;
          if (pid.Index() < design.processes.size()) {
            const ir::SimProcessKind kind = design.processes[pid.Index()].kind;
            if (kind == ir::SimProcessKind::kContinuousAssign ||
                kind == ir::SimProcessKind::kGatePrimitive) {
              if (pid.Index() < plan.parallel_eligible.size() &&
                  plan.parallel_eligible[pid.Index()]) {
                comb_wave.push_back(pid);
              } else {
                fallback_comb_wave.push_back(pid);
              }
              continue;
            }
            if (!has_bp && (now > 0u || current_delta > 1u) &&
                kind == ir::SimProcessKind::kAlwaysComb && !IsXPropEnabled(pid) &&
                pid.Index() < plan.parallel_comb_eligible.size() &&
                plan.parallel_comb_eligible[pid.Index()] && procs[pid.Index()].frames.empty() &&
                !procs[pid.Index()].suspended && !procs[pid.Index()].killed) {
              comb_wave.push_back(pid);
              continue;
            }
          }
          serial_wave.push_back(pid);
        }

        // Evaluate pure combinational wave (adaptive scalar / persistent spin-barrier parallel).
        if (!comb_wave.empty()) {
          const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
          SVPP_RETURN_IF_ERROR(RunParallelCombWave(design, state, comb_wave, now));
          if (profiler_enabled) {
            const auto dt =
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - t0)
                                          .count());
            const uint64_t per_p = dt / std::max<size_t>(1u, comb_wave.size());
            for (ProcessId cpid : comb_wave) {
              RecordProcessProfile(cpid, per_p);
            }
          }
          if (runtime_error.has_value()) {
            return std::unexpected(*runtime_error);
          }
          if (stop_requested || pending_stop.has_value()) {
            for (ProcessId rem : fallback_comb_wave) {
              EnqueueActive(rem);
            }
            for (ProcessId rem : serial_wave) {
              EnqueueActive(rem);
            }
            break;
          }
        }

        // Evaluate any non-pure continuous assigns/gates serially without demoting `comb_wave`.
        if (!fallback_comb_wave.empty()) {
          SimWriteLog& log = parallel_logs[0];
          log.Clear();
          for (ProcessId pid : fallback_comb_wave) {
            const ir::SimProcess& proc = design.processes[pid.Index()];
            const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
            EvalCombinationalIntoLog(design, state, proc, now, log);
            if (profiler_enabled) {
              RecordProcessProfile(
                  pid, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - t0)
                                                 .count()));
            }
            if (runtime_error.has_value() || stop_requested) {
              break;
            }
          }
          if (runtime_error.has_value()) {
            return std::unexpected(*runtime_error);
          }
          CommitMergedCombLogs(design, state, 1u);
          if (runtime_error.has_value()) {
            return std::unexpected(*runtime_error);
          }
          if (stop_requested || pending_stop.has_value()) {
            for (ProcessId rem : serial_wave) {
              EnqueueActive(rem);
            }
            break;
          }
        }

        // Execute procedural processes in deterministic order, batching consecutive pure
        // clock-edge `always_ff` activations into parallel NBA waves when cost justifies it.
        const bool try_par_ff =
            (options.backend == BackendKind::kCpuParallel && plan.num_partitions > 1u && !has_bp);
        auto is_ready_par_ff = [&](ProcessId pid) -> bool {
          if (!try_par_ff || pid.Index() >= design.processes.size() || IsXPropEnabled(pid) ||
              pid.Index() >= plan.parallel_ff_eligible.size() ||
              !plan.parallel_ff_eligible[pid.Index()]) {
            return false;
          }
          const ProcRuntime& pr = procs[pid.Index()];
          if (pr.suspended || pr.killed || pr.finished || pr.frames.size() != 2u) {
            return false;
          }
          if (pr.frames[0].kind != ExecFrame::Kind::kAlwaysLoop ||
              pr.frames[1].kind != ExecFrame::Kind::kStmt) {
            return false;
          }
          const ir::SimProcess& proc = design.processes[pid.Index()];
          const auto* ew = std::get_if<ir::EventWaitIrStmt>(&proc.body->node);
          return ew != nullptr && pr.frames[1].stmt == ew->body.get();
        };

        for (size_t si = 0; si < serial_wave.size(); ++si) {
          if (CheckExternalStop()) {
            break;
          }
          // Fast path for monolithic Verilog-2001 `always @(*)` independent blocks (e.g. CRC XOR).
          if (try_par_ff && !IsXPropEnabled(serial_wave[si]) &&
              serial_wave[si].Index() < plan.parallel_level_comb.size() &&
              plan.parallel_level_comb[serial_wave[si].Index()] &&
              plan.parallel_block_split[serial_wave[si].Index()]) {
            const ProcessId lpid = serial_wave[si];
            ProcRuntime& lpr = procs[lpid.Index()];
            const ir::SimProcess& lproc = design.processes[lpid.Index()];
            const auto* ew = std::get_if<ir::EventWaitIrStmt>(&lproc.body->node);
            if (ew != nullptr && !lpr.suspended && !lpr.killed && !lpr.finished &&
                lpr.frames.size() == 2u && lpr.frames[0].kind == ExecFrame::Kind::kAlwaysLoop &&
                lpr.frames[1].kind == ExecFrame::Kind::kStmt &&
                lpr.frames[1].stmt == ew->body.get()) {
              SVPP_RETURN_IF_ERROR(RunSplittableCombBlock(design, state, lpid, now));
              lpr.waiting_event = true;
              for (const ir::Sensitivity& ev : ew->events) {
                if (ev.signal.IsValid() && ev.signal.Index() < dynamic_waiters.size()) {
                  dynamic_waiters[ev.signal.Index()].push_back(
                      DynamicWaiter{.proc = lpid, .edge = ev.edge, .iff_expr = ev.iff_expr.get()});
                }
              }
              continue;
            }
          }
          if (is_ready_par_ff(serial_wave[si])) {
            size_t run_end = si + 1u;
            uint64_t ff_cost = plan.process_cost[serial_wave[si].Index()];
            while (run_end < serial_wave.size() && is_ready_par_ff(serial_wave[run_end])) {
              ff_cost += plan.process_cost[serial_wave[run_end].Index()];
              ++run_end;
            }
            if ((run_end - si) >= 2u && ff_cost >= 1024u) {
              std::vector<ProcessId> ff_batch(
                  serial_wave.begin() + static_cast<ptrdiff_t>(si),
                  serial_wave.begin() + static_cast<ptrdiff_t>(run_end));
              SVPP_RETURN_IF_ERROR(RunParallelFfWave(design, state, ff_batch, now));
              si = run_end - 1u;
              continue;
            }
          }
          const ProcessId pid = serial_wave[si];
          if (pid.Index() < design.processes.size()) {
            const ir::SimProcess& proc = design.processes[pid.Index()];
            if (proc.kind == ir::SimProcessKind::kAlwaysComb ||
                proc.kind == ir::SimProcessKind::kAlwaysLatch) {
              ProcRuntime& pr = procs[pid.Index()];
              if (pr.frames.empty()) {
                FlushDeferredAssertionsForProcess(pid);
                pr.finished = false;
                pr.frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
              }
            }
          }
          const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
          SVPP_RETURN_IF_ERROR(RunProceduralProcess(design, state, pid, now, options.work_dir));
          if (profiler_enabled) {
            RecordProcessProfile(
                pid, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count()));
          }
          if (runtime_error.has_value()) {
            return std::unexpected(*runtime_error);
          }
          if (pending_stop.has_value()) {
            for (size_t rk = si + 1u; rk < serial_wave.size(); ++rk) {
              EnqueueActive(serial_wave[rk]);
            }
            break;
          }
          if (stop_requested) {
            break;
          }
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

      // 3c. IEEE 1801 UPF POWER NETWORK EVALUATION (post-delta convergence)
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

      // All Active, Inactive, NBA, and ReadWriteSynch regions empty -> converge to Postponed!
      break;
    }

    if (runtime_error.has_value()) {
      return std::unexpected(*runtime_error);
    }
    if (pending_stop.has_value() || paused_by_step) {
      break;
    }

    if (owner_kernel_->lp_ != nullptr && !stop_requested && !time_slot_settled) {
      std::vector<SignalId> lp_changed;
      SVPP_RETURN_IF_ERROR(owner_kernel_->lp_->OnPreTimestep(now, state, lp_changed));
      drain_lp_events();
      if (!lp_changed.empty()) {
        notify_lp_changes(lp_changed);
      }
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

    // 5. ADVANCE TIME WHEEL
    if (time_wheel.empty()) {
      break;
    }
    const uint64_t next_time = time_wheel.begin()->first;

    // Respect enabled time breakpoints even if they fall between scheduled time-wheel slots.
    if (const auto bp_t = debugger.NextTimeBreakpoint(now); bp_t.has_value() && *bp_t < next_time) {
      if (!slice.max_time.has_value() || *bp_t <= *slice.max_time) {
        now = *bp_t;
        current_delta = 0;
        time_slot_settled = false;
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
      break;
    }
    now = next_time;
    current_delta = 0;
    time_slot_settled = false;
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

  const bool finished_by_sys = stop_requested && !stopped_externally;
  const bool paused_debug = pending_stop.has_value() || paused_by_step ||
                            (hit_time_limit && slice.stop_on_time_limit_pauses);
  if (!paused_debug && !stopped_externally) {
    if (finished_by_sys || (!hit_time_limit && time_wheel.empty() && !has_pending_work_at_now())) {
      finished = true;
    }
  }

  if (slice.run_final_on_done && !paused_debug) {
    SVPP_RETURN_IF_ERROR(RunFinalBlocksIfNeeded());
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

  return RunResult{
      .end_time = now,
      .delta_count = delta_count,
      .wall_us = wall_us,
      .finished_by_system_task = finished_by_sys,
      .hit_time_limit = hit_time_limit,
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
  impl_->ResetClockingRuntimeOnRestore();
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

}  // namespace svpp::sim
