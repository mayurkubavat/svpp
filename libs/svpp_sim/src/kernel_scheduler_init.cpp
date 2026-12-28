// =============================================================================
// kernel_scheduler_init.cpp — Kernel Construction, Elaboration & Snapshots
// =============================================================================

/// @file kernel_scheduler_init.cpp
/// @brief Implements `svpp::sim::Kernel` construction, one-time initialization
///        (`EnsureInitialized`), end-of-simulation finalization
///        (`RunFinalBlocksIfNeeded`), `KernelSnapshot` capture/restore, and
///        direct subprogram invocation (`InvokeSubprogram`).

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
  impl_->capture_stdout = options_.capture_stdout;
  impl_->stdout_sink = options_.stdout_sink;
  impl_->stdout_flush_sink = options_.stdout_flush_sink;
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
  const uint64_t max_state_words = std::min<uint64_t>(
      StateBuffer::kMaxPlanarWords, std::numeric_limits<size_t>::max() / sizeof(uint32_t));
  uint64_t total_sig_words = 0u;
  for (const ir::SimSignal& s : design_.signals) {
    const uint64_t wc = WordCount(s.width == 0u ? 1u : s.width);
    if (wc <= max_state_words && wc <= max_state_words - total_sig_words) {
      total_sig_words += wc;
    }
  }
  state_.ReserveSignals(design_.signals.size(), static_cast<size_t>(total_sig_words));

  impl_->string_signals.resize(design_.signals.size());
  for (size_t i = 0; i < design_.signals.size(); ++i) {
    const ir::SimSignal& s = design_.signals[i];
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
    const SignalId sid = state_.AddSignal(s.width, s.is_signed, s.four_state, init);
    if (!sid.IsValid() || sid.Index() != i) {
      impl_->runtime_error =
          Error::Make(ErrorCode::kResourceLimit,
                      fmt::format("StateBuffer failed allocating signal '{}' (width {})",
                                  s.full_path, s.width));
      return;
    }
  }
  uint64_t total_arr_words = 0u;
  for (const ir::SimArray& a : design_.arrays) {
    const uint64_t ewc = WordCount(a.elem_width == 0u ? 1u : a.elem_width);
    if (ewc == 0u || ewc > max_state_words) {
      continue;
    }
    if (a.total_elems > 0u && ewc > max_state_words / a.total_elems) {
      continue;
    }
    const uint64_t words = ewc * static_cast<uint64_t>(a.total_elems);
    if (words <= max_state_words - total_arr_words) {
      total_arr_words += words;
    }
  }
  state_.ReserveArrays(design_.arrays.size(), static_cast<size_t>(total_arr_words));
  for (size_t i = 0; i < design_.arrays.size(); ++i) {
    const ir::SimArray& a = design_.arrays[i];
    const ArrayId aid =
        state_.AddArray(a.elem_width, a.total_elems, a.elem_signed, a.elem_four_state, a.elem_init);
    if (!aid.IsValid() || aid.Index() != i) {
      impl_->runtime_error =
          Error::Make(ErrorCode::kResourceLimit,
                      fmt::format("StateBuffer failed allocating unpacked array '{}' ({} x {}-bit)",
                                  a.full_path, a.total_elems, a.elem_width));
      return;
    }
  }
  if (state_.SignalCount() != design_.signals.size() ||
      state_.ArrayCount() != design_.arrays.size()) {
    impl_->runtime_error =
        Error::Make(ErrorCode::kResourceLimit,
                    fmt::format("StateBuffer layout count mismatch: signals {}/{}, arrays {}/{}",
                                state_.SignalCount(), design_.signals.size(), state_.ArrayCount(),
                                design_.arrays.size()));
    return;
  }
  if (auto cert = state_.BuildLayoutCertificate(); cert.has_value()) {
    impl_->layout_cert = *cert;
  } else {
    impl_->runtime_error = cert.error();
    return;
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
  impl_->static_edge_fanout_.resize(design_.signals.size());
  impl_->array_fanout.resize(design_.arrays.size());
  impl_->continuous_writers.resize(design_.signals.size());
  impl_->dynamic_waiters.resize(design_.signals.size());
  impl_->cond_waiters_by_sig_.resize(design_.signals.size());
  impl_->cond_waiters_by_arr_.resize(design_.arrays.size());
  impl_->event_cov_by_signal_.resize(design_.signals.size());
  impl_->procs.resize(design_.processes.size());
  impl_->sva_monitors.resize(design_.assertions.size());
  impl_->pending_sva_tick_queued_.assign(design_.assertions.size(), 0u);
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
  if (impl_->needs_preponed_signals || impl_->needs_preponed_arrays) {
    state_.EnableDirtyTracking(true);
  }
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
      if (proc.body != nullptr) {
        if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&proc.body->node);
            ew != nullptr && !ew->events.empty() && ew->dynamic_events.empty() &&
            !ew->sequence_monitor.has_value()) {
          pr.uses_static_edge_fanout = true;
          pr.static_event_wait_stmt = proc.body.get();
          for (const ir::Sensitivity& ev : ew->events) {
            if (ev.signal.IsValid() && ev.signal.Index() < impl_->static_edge_fanout_.size()) {
              impl_->static_edge_fanout_[ev.signal.Index()].push_back(Impl::StaticEdgeWaiter{
                  .proc = proc.id,
                  .edge = ev.edge,
                  .iff_expr = ev.iff_expr.get(),
              });
            }
          }
        }
      }
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kAlwaysLoop, .stmt = proc.body.get()});
      impl_->EnqueueActive(proc.id);
    }
  }
  for (auto& fan : impl_->static_edge_fanout_) {
    std::ranges::stable_partition(fan, [&](const Impl::StaticEdgeWaiter& w) {
      return w.proc.IsValid() && w.proc.Index() < impl_->plan.parallel_ff_eligible.size() &&
             impl_->plan.parallel_ff_eligible[w.proc.Index()];
    });
  }
  impl_->InitGcRoots(design_, options_);
  impl_->SeedTopLevelProcessRngs();
}

Kernel::~Kernel() {
  if (impl_ != nullptr) {
    impl_->AbortAllDpiFibers();
  }
  if (dpi_ != nullptr) {
    dpi_->OnKernelDestroyed();
    dpi_ = nullptr;
  }
}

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
    if (runtime_error.has_value()) {
      return std::unexpected(*runtime_error);
    }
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

  if (needs_sampled_history_) {
    sva_initial_snapshot = CaptureSvaSampledSnapshot(design, state);
  }
  RecordClockingHistory(0, state);
  return OkStatus();
}

Status Kernel::Impl::RunFinalBlocksIfNeeded() {
  if (final_blocks_ran) {
    return OkStatus();
  }
  final_blocks_ran = true;
  const ir::SimDesign& design = owner_kernel_->design_;
  StateBuffer& state = owner_kernel_->state_;

  if (term_state != SimTermState::kStoppedExternally) {
    struct FinalBlockGuard {
      bool& running;
      bool& stop_flag;
      ~FinalBlockGuard() {
        running = false;
        stop_flag = false;
      }
    };
    running_final_blocks = true;
    final_stop_requested = false;
    const FinalBlockGuard guard{running_final_blocks, final_stop_requested};

    FinalizePendingSvaAtEndOfSim(design, state, owner_kernel_->now_);
    for (const ir::SimProcess& proc : design.processes) {
      if (proc.kind == ir::SimProcessKind::kFinal && proc.body != nullptr) {
        final_stop_requested = false;
        pending_stop.reset();
        ProcRuntime& pr = procs[proc.id.Index()];
        pr.lifecycle = ProcLifecycle::kReady;
        pr.wait_kind = ProcWaitKind::kNone;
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

const HvlHeap& Kernel::Heap() const noexcept {
  return impl_->hvl_heap;
}

RuntimeHistoryStats Kernel::HistoryStats() const noexcept {
  RuntimeHistoryStats st;
  st.track_clocking_history = impl_->track_clocking_history;
  st.tracked_clocking_signals = impl_->tracked_clocking_history.size();
  for (const auto& entry : impl_->tracked_clocking_history) {
    st.total_clocking_history_entries += entry.entries.size();
    st.max_clocking_history_entries =
        std::max(st.max_clocking_history_entries, entry.entries.size());
  }
  st.needs_preponed_signals = impl_->needs_preponed_signals;
  st.needs_preponed_arrays = impl_->needs_preponed_arrays;
  st.preponed_array_count = impl_->preponed_state.ArrayCount();
  st.needs_sampled_history = impl_->needs_sampled_history_;
  if (impl_->sva_initial_snapshot != nullptr) {
    st.sva_initial_snapshot_allocated = true;
    st.sva_initial_snapshot_signals = impl_->sva_initial_snapshot->signal_vals.size();
    st.sva_initial_snapshot_arrays = impl_->sva_initial_snapshot->arrays.size();
    st.sva_initial_snapshot_full_fallback = (impl_->sva_initial_snapshot->fallback_full != nullptr);
  }
  st.sva_tracked_history_clocks = impl_->clock_history_depth_.size();
  for (const auto& [key, ring] : impl_->clock_sva_history) {
    (void)key;
    st.sva_history_total_snapshots += ring.size();
    for (const auto& snap : ring) {
      if (snap != nullptr) {
        st.sva_history_max_signals = std::max(st.sva_history_max_signals, snap->signal_vals.size());
        st.sva_history_max_arrays = std::max(st.sva_history_max_arrays, snap->arrays.size());
        if (snap->fallback_full != nullptr) {
          st.sva_history_any_full_fallback = true;
        }
      }
    }
  }
  for (const auto& wlist : impl_->dynamic_waiters) {
    st.dynamic_waiter_entries += wlist.size();
  }
  for (const auto& slist : impl_->static_edge_fanout_) {
    st.static_edge_waiter_entries += slist.size();
  }
  return st;
}

KernelSnapshot Kernel::CaptureSnapshot() const {
  return KernelSnapshot{
      .time = now_,
      .state = state_,
      .hvl_heap = impl_->hvl_heap,
      .string_signals = impl_->string_signals,
      .local_string_pool = impl_->local_string_pool,
      .next_local_str_id = impl_->next_local_str_id,
      .net_drivers = impl_->net_drivers,
      .solver_snapshot = solver_ != nullptr ? solver_->CaptureSnapshot() : nullptr,
      .coverage_snapshot = coverage_ != nullptr ? coverage_->CaptureSnapshot() : nullptr,
      .preponed_state = impl_->preponed_state,
      .preponed_captured = impl_->preponed_captured,
  };
}

void Kernel::RestoreSnapshot(const KernelSnapshot& snap) {
  now_ = snap.time;
  state_ = snap.state;
  impl_->hvl_heap = snap.hvl_heap;
  impl_->string_signals = snap.string_signals;
  impl_->local_string_pool = snap.local_string_pool;
  impl_->next_local_str_id = snap.next_local_str_id;
  impl_->net_drivers = snap.net_drivers;
  if (snap.preponed_captured && snap.preponed_state.SignalCount() == snap.state.SignalCount()) {
    impl_->preponed_state = snap.preponed_state;
    impl_->preponed_captured = true;
  } else if (snap.preponed_captured) {
    impl_->preponed_state = snap.state;
    impl_->preponed_captured = true;
  } else {
    impl_->preponed_state = StateBuffer{};
    impl_->preponed_captured = false;
  }
  impl_->pre_timestep_ran_at_now = false;
  impl_->preponed_synced_once_ = false;
  state_.EnableDirtyTracking(impl_->needs_preponed_signals || impl_->needs_preponed_arrays);
  impl_->pending_sample_clock_ticks.clear();
  impl_->clock_sva_history.clear();
  for (auto& site : impl_->gated_past_sites) {
    site.values.clear();
  }
  impl_->RebuildEventCovBySignal(design_);
  impl_->RebuildGcHvlProcs(design_);
  impl_->RebuildCondWaiterSubscriptions(design_);
  impl_->ResetClockingRuntimeOnRestore();
  impl_->RecordClockingHistory(now_, state_);
  if (solver_ != nullptr && snap.solver_snapshot != nullptr) {
    solver_->RestoreSnapshot(snap.solver_snapshot);
  }
  if (coverage_ != nullptr && snap.coverage_snapshot != nullptr) {
    coverage_->RestoreSnapshot(snap.coverage_snapshot);
  }
}

Result<Logic4> Kernel::InvokeSubprogram(uint32_t subprogram_id, std::vector<Logic4> args) {
  if (impl_->runtime_error.has_value()) {
    return std::unexpected(*impl_->runtime_error);
  }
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

Status Kernel::Impl::RunActiveRegionWave(const ir::SimDesign& design, StateBuffer& state,
                                         uint64_t now, const RunOptions& options) {
  std::vector<ProcessId> comb_wave;
  std::vector<ProcessId> fallback_comb_wave;
  std::vector<ProcessId> ff_wave;
  std::vector<ProcessId> serial_wave;
  const bool has_bp = debugger.HasActiveBreakpoints();
  const bool try_fast_ff = !has_bp && !options.xprop.warn_two_state;
  auto is_ready_par_ff = [&](ProcessId pid) -> bool {
    if (!try_fast_ff || pid.Index() >= design.processes.size() || IsXPropEnabled(pid) ||
        pid.Index() >= plan.parallel_ff_eligible.size() ||
        !plan.parallel_ff_eligible[pid.Index()]) {
      return false;
    }
    const ProcRuntime& pr = procs[pid.Index()];
    if (pr.suspended || !pr.IsReady() || pr.frames.size() != 2u) {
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

  while (!active_queue.empty()) {
    const ProcessId pid = active_queue.front();
    active_queue.pop_front();
    procs[pid.Index()].queued_active = false;
    if (pid.Index() < design.processes.size()) {
      const ir::SimProcessKind kind = design.processes[pid.Index()].kind;
      if (kind == ir::SimProcessKind::kContinuousAssign ||
          kind == ir::SimProcessKind::kGatePrimitive) {
        if (pid.Index() < plan.parallel_eligible.size() && plan.parallel_eligible[pid.Index()]) {
          comb_wave.push_back(pid);
        } else {
          fallback_comb_wave.push_back(pid);
        }
        continue;
      }
      if (!has_bp && (now > 0u || current_delta > 1u) && kind == ir::SimProcessKind::kAlwaysComb &&
          !IsXPropEnabled(pid) && pid.Index() < plan.parallel_comb_eligible.size() &&
          plan.parallel_comb_eligible[pid.Index()] && procs[pid.Index()].frames.empty() &&
          !procs[pid.Index()].suspended && !procs[pid.Index()].IsTerminal() &&
          !procs[pid.Index()].IsBlocked()) {
        comb_wave.push_back(pid);
        continue;
      }
      if (is_ready_par_ff(pid)) {
        ff_wave.push_back(pid);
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
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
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
    if (ShouldHaltExecution() || pending_stop.has_value()) {
      for (ProcessId rem : fallback_comb_wave) {
        EnqueueActive(rem);
      }
      for (ProcessId rem : ff_wave) {
        EnqueueActive(rem);
      }
      for (ProcessId rem : serial_wave) {
        EnqueueActive(rem);
      }
      return OkStatus();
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
      if (ShouldHaltExecution()) {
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
    if (ShouldHaltExecution() || pending_stop.has_value()) {
      for (ProcessId rem : ff_wave) {
        EnqueueActive(rem);
      }
      for (ProcessId rem : serial_wave) {
        EnqueueActive(rem);
      }
      return OkStatus();
    }
  }

  // Evaluate coalesced pure `always_ff` wave (adaptive scalar fast path / parallel NBA wave).
  if (!ff_wave.empty()) {
    const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    SVPP_RETURN_IF_ERROR(RunParallelFfWave(design, state, ff_wave, now));
    if (profiler_enabled) {
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - t0)
                                                .count());
      const uint64_t per_p = dt / std::max<size_t>(1u, ff_wave.size());
      for (ProcessId fpid : ff_wave) {
        RecordProcessProfile(fpid, per_p);
      }
    }
    if (runtime_error.has_value()) {
      return std::unexpected(*runtime_error);
    }
    if (ShouldHaltExecution() || pending_stop.has_value()) {
      for (ProcessId rem : serial_wave) {
        EnqueueActive(rem);
      }
      return OkStatus();
    }
  }

  // Execute remaining procedural processes in deterministic order.
  const bool try_par_level_split =
      (options.backend == BackendKind::kCpuParallel && plan.num_partitions > 1u && !has_bp);

  for (size_t si = 0; si < serial_wave.size(); ++si) {
    if (CheckExternalStop()) {
      break;
    }
    if (try_par_level_split && !IsXPropEnabled(serial_wave[si]) &&
        serial_wave[si].Index() < plan.parallel_level_comb.size() &&
        plan.parallel_level_comb[serial_wave[si].Index()] &&
        plan.parallel_block_split[serial_wave[si].Index()]) {
      const ProcessId lpid = serial_wave[si];
      ProcRuntime& lpr = procs[lpid.Index()];
      const ir::SimProcess& lproc = design.processes[lpid.Index()];
      const auto* ew = std::get_if<ir::EventWaitIrStmt>(&lproc.body->node);
      if (ew != nullptr && !lpr.suspended && lpr.IsReady() && lpr.frames.size() == 2u &&
          lpr.frames[0].kind == ExecFrame::Kind::kAlwaysLoop &&
          lpr.frames[1].kind == ExecFrame::Kind::kStmt && lpr.frames[1].stmt == ew->body.get()) {
        SVPP_RETURN_IF_ERROR(RunSplittableCombBlock(design, state, lpid, now));
        BlockProcess(lpid, ProcWaitKind::kEvent);
        if (lpr.uses_static_edge_fanout) {
          lpr.waiting_on_static_event = true;
        } else {
          for (const ir::Sensitivity& ev : ew->events) {
            RegisterDynamicWaiter(lpid, ev.signal, ev.edge, ev.iff_expr.get());
          }
        }
        continue;
      }
    }
    const ProcessId pid = serial_wave[si];
    if (pid.Index() < design.processes.size()) {
      const ir::SimProcess& proc = design.processes[pid.Index()];
      if (proc.kind == ir::SimProcessKind::kAlwaysComb ||
          proc.kind == ir::SimProcessKind::kAlwaysLatch) {
        ProcRuntime& pr = procs[pid.Index()];
        if (pr.frames.empty() && !pr.IsKilled()) {
          FlushDeferredAssertionsForProcess(pid);
          pr.lifecycle = ProcLifecycle::kReady;
          pr.wait_kind = ProcWaitKind::kNone;
          pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = proc.body.get()});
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
      return OkStatus();
    }
    if (ShouldHaltExecution()) {
      return OkStatus();
    }
  }
  return OkStatus();
}

}  // namespace svpp::sim
