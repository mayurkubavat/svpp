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

#include "initreg_config.hpp"
#include "kernel_gate_switch_internal.hpp"
#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::Impl() = default;
Kernel::Impl::~Impl() { AbortAllDpiFibers(); }

Kernel::Kernel(const ir::SimDesign& design, RunOptions options)
    : design_(design), options_(std::move(options)), impl_(std::make_unique<Impl>()) {
  impl_->owner_kernel_ = this;
  impl_->capture_stdout = options_.capture_stdout;
  impl_->stdout_sink = options_.stdout_sink;
  impl_->stdout_flush_sink = options_.stdout_flush_sink;
  impl_->max_nonfail_assertion_events_ = options_.max_nonfail_assertion_events;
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
  ResolvedInitRegPlan initreg_plan;
  if (auto irp = ResolveInitRegPlan(options_); irp.has_value()) {
    initreg_plan = std::move(*irp);
  } else {
    impl_->runtime_error = std::move(irp).error();
  }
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
    std::vector<uint32_t> elem_offs = s.embedded_handle_offsets;
    const std::vector<ir::HvlKind>& elem_kinds = s.embedded_handle_kinds;
    const bool elem_is_h = s.class_id.IsValid() || detail::IsGcTracedHvlKind(s.hvl_elem_kind);
    if (elem_offs.empty()) {
      if (const auto sfields = s.StructFields(); !sfields.empty()) {
        for (const ir::StructFieldInfo& sf : sfields) {
          if (sf.width == 64u && !sf.is_real) {
            elem_offs.push_back(sf.lsb_offset);
          }
        }
      }
    }
    if (s.hvl_kind == ir::HvlKind::kEvent) {
      init = Logic4::FromU64(64, impl_->hvl_heap.AllocEvent(), false);
    } else if (const auto sd = Impl::SignalUnpackedDims(design_, SignalId(static_cast<uint32_t>(i))); !sd.empty()) {
      init = Logic4::FromU64(64, impl_->AllocUnpackedDimsContainer(sd, s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_four_state, s.hvl_elem_is_string, s.class_id.IsValid() || s.covergroup_id.has_value(), s.hvl_elem_kind, s.elem_queue_capacity, elem_offs, elem_kinds), false);
    } else if (s.hvl_kind == ir::HvlKind::kQueue) {
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocQueue(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string,
                                     s.queue_capacity, elem_is_h, elem_offs, s.elem_queue_capacity,
                                     s.hvl_elem_kind, elem_kinds, s.hvl_elem_four_state),
          false);
    } else if (s.hvl_kind == ir::HvlKind::kDynArray) {
      const bool outer_4s = (s.hvl_elem_kind != ir::HvlKind::kNone) ? false : s.hvl_elem_four_state;
      const uint32_t dh = impl_->hvl_heap.AllocDynArray(
          s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string, s.fixed_array_size, outer_4s,
          s.fixed_array_lo, s.fixed_array_descending, elem_is_h, elem_offs, s.elem_queue_capacity,
          s.hvl_elem_kind, elem_kinds);
      if (s.fixed_array_size > 0u && s.hvl_elem_kind == ir::HvlKind::kEvent) {
        detail::InitFixedEventDynArray(impl_->hvl_heap, dh);
      }
      init = Logic4::FromU64(64, dh, false);
    } else if (s.hvl_kind == ir::HvlKind::kAssocArray) {
      const bool leaf_h = s.class_id.IsValid() || s.covergroup_id.has_value();
      init = Logic4::FromU64(
          64,
          impl_->hvl_heap.AllocAssocArray(
              s.hvl_elem_width, s.hvl_elem_signed, s.hvl_key_is_string, elem_is_h,
              s.hvl_key_class_id.IsValid(), elem_offs, s.hvl_elem_is_string, s.elem_queue_capacity,
              s.hvl_elem_kind, elem_kinds, s.hvl_key_width, s.hvl_key_signed,
              s.hvl_elem_four_state, std::nullopt, s.fixed_array_size, s.fixed_array_lo,
              s.fixed_array_descending, leaf_h),
          false);
    } else if (initreg_plan.active && s.hvl_kind == ir::HvlKind::kNone) {
      init = initreg_plan.InitSignalValue(design_, s, init);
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
    const InitRegMode arr_mode =
        initreg_plan.active ? initreg_plan.ModeForArray(design_, a) : InitRegMode::kNone;
    const Logic4 arr_init = (arr_mode == InitRegMode::kZero || arr_mode == InitRegMode::kOne)
                                ? initreg_plan.InitArrayUniformValue(a, arr_mode)
                                : a.elem_init;
    const ArrayId aid =
        state_.AddArray(a.elem_width, a.total_elems, a.elem_signed, a.elem_four_state, arr_init);
    if (!aid.IsValid() || aid.Index() != i) {
      impl_->runtime_error =
          Error::Make(ErrorCode::kResourceLimit,
                      fmt::format("StateBuffer failed allocating unpacked array '{}' ({} x {}-bit)",
                                  a.full_path, a.total_elems, a.elem_width));
      return;
    }
    if (a.hvl_elem_kind == ir::HvlKind::kEvent) {
      for (uint32_t ei = 0u; ei < a.total_elems; ++ei) {
        (void)state_.WriteArrayElem(aid, ei,
                                    Logic4::FromU64(64, impl_->hvl_heap.AllocEvent(), false));
      }
    } else if (arr_mode == InitRegMode::kRandom) {
      initreg_plan.PopulateRandomArray(state_, aid, a);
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
  impl_->ComputeSubprogramReadOnlyInputs(design_);
  impl_->static_fanout.resize(design_.signals.size());
  impl_->static_edge_fanout_.resize(design_.signals.size());
  impl_->array_fanout.resize(design_.arrays.size());
  impl_->static_array_event_fanout_.resize(design_.arrays.size());
  impl_->continuous_writers.resize(design_.signals.size());
  impl_->dynamic_waiters.resize(design_.signals.size());
  impl_->dynamic_array_waiters_.resize(design_.arrays.size());
  impl_->cond_waiters_by_sig_.resize(design_.signals.size());
  impl_->cond_waiters_by_arr_.resize(design_.arrays.size());
  impl_->event_cov_by_signal_.resize(design_.signals.size());
  impl_->procs.resize(design_.processes.size());
  impl_->sva_monitors.resize(design_.assertions.size());
  impl_->pending_sva_tick_queued_.assign(design_.assertions.size(), 0u);
  impl_->sva_by_clock.resize(design_.signals.size());

  impl_->InitProgramAndSvaRuntime(design_);
  if (impl_->needs_preponed_signals || impl_->needs_preponed_arrays) {
    state_.EnableDirtyTracking(true);
  }
  impl_->InitXPropRuntime(design_);
  impl_->InitGlsTiming(design_);
  impl_->InitNetFastPathsAndMemberTables(design_, state_);
  impl_->InitGateSwitch(design_);
  impl_->InitProfiler(design_, options_);

  const uint32_t parts = (options_.backend == BackendKind::kCpuParallel)
                             ? std::max<uint32_t>(1, options_.threads)
                             : 1u;
  impl_->plan = ir::BuildPartitionPlan(design_, parts);
  impl_->parallel_logs.resize(parts);
  impl_->parallel_narrow_logs.resize(parts);
  impl_->parallel_per_part.resize(parts);
  impl_->template_bc.Build(design_, state_, impl_->layout_cert, impl_->plan);

  for (size_t i = 0; i < design_.processes.size(); ++i) {
    const ir::SimProcess& proc = design_.processes[i];
    Impl::ProcRuntime& pr = impl_->procs[i];
    pr.owner_scope = proc.scope;
    for (const ir::LocalSlotMeta& lm : design_.ProcessLocals(proc)) {
      pr.locals.push_back(impl_->AllocInitialLocalValue(lm));
    }
    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive ||
        proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      for (const ir::Sensitivity& s : proc.sensitivity) {
        auto& fan = impl_->static_fanout[s.signal.Index()];
        if (fan.empty() || fan.back() != proc.id) fan.push_back(proc.id);
      }
      for (SignalId wsig : proc.write_signals) {
        if (wsig.IsValid() && wsig.Index() < impl_->continuous_writers.size()) {
          auto& cw = impl_->continuous_writers[wsig.Index()];
          if (cw.empty() || cw.back() != proc.id) cw.push_back(proc.id);
        }
      }
      for (ArrayId aid : proc.read_arrays) {
        if (aid.IsValid() && aid.Index() < impl_->array_fanout.size()) {
          auto& af = impl_->array_fanout[aid.Index()];
          if (af.empty() || af.back() != proc.id) af.push_back(proc.id);
        }
      }
    }
  }
  impl_->InitSvaClockAndStaticEdgeMaps(design_);
  // Enqueue non-static-edge, non-var-init processes in their original elaboration order;
  // §6.8 `is_var_init` processes execute in `EnsureInitialized()` BEFORE static-edge
  // `always`/`always_ff` pre-arming so non-constant static initializers never trigger spurious
  // t=0 edges and always initialize handles/variables before any `initial` or `always` starts.
  for (size_t i = 0; i < design_.processes.size(); ++i) {
    const ir::SimProcess& proc = design_.processes[i];
    if (impl_->procs[i].uses_static_edge_fanout || proc.is_var_init) {
      continue;
    }
    Impl::ProcRuntime& pr = impl_->procs[i];
    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive ||
        proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      impl_->EnqueueActive(proc.id);
    } else if (proc.kind == ir::SimProcessKind::kInitial) {
      pr.frames.push_back(
          Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kStmt, .stmt = design_.ProcessBody(proc)});
      impl_->EnqueueActive(proc.id);
    } else if (proc.kind == ir::SimProcessKind::kAlways ||
               proc.kind == ir::SimProcessKind::kAlwaysFf) {
      pr.frames.push_back(Impl::ExecFrame{.kind = Impl::ExecFrame::Kind::kAlwaysLoop,
                                          .stmt = design_.ProcessBody(proc)});
      impl_->EnqueueActive(proc.id);
    }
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

  // IEEE 1800-2023 §6.8: execute static variable declaration initializers BEFORE any `initial`,
  // `always`, or static-edge pre-arming, suppressing event generation while they run.
  bool ran_any_var_init = false;
  for (const ir::SimProcess& proc : design.processes) {
    if (proc.is_var_init && design.ProcessBody(proc) != nullptr) {
      ran_any_var_init = true;
      break;
    }
  }
  if (ran_any_var_init) {
    std::fill(signal_hook_flags_.begin(), signal_hook_flags_.end(), uint8_t{0u});
    Status init_st = OkStatus();
    for (size_t i = 0; i < design.processes.size(); ++i) {
      const ir::SimProcess& proc = design.processes[i];
      const ir::IrStmt* pbody = design.ProcessBody(proc);
      if (!proc.is_var_init || pbody == nullptr) {
        continue;
      }
      ProcRuntime& pr = procs[i];
      pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = pbody});
      init_st = RunProceduralProcess(design, state, proc.id, owner_kernel_->now_,
                                     owner_kernel_->options_.work_dir);
      if (!init_st.has_value() || runtime_error.has_value() || ShouldHaltExecution()) {
        break;
      }
    }
    RebuildSignalHookFlags(design);
    SVPP_RETURN_IF_ERROR(init_st);
    if (runtime_error.has_value()) {
      return std::unexpected(*runtime_error);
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
    SVPP_RETURN_IF_ERROR(vcd.Open(*owner_kernel_->options_.vcd_path, design, {},
                                  owner_kernel_->options_.wave_max_array_elems));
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

  // Pre-arm all static-edge `always`/`always_ff` processes before delta 1 so t=0 continuous
  // assigns (comb_wave) and `initial` resets trigger them immediately without a dummy serial step.
  for (size_t i = 0; i < design.processes.size(); ++i) {
    ProcRuntime& pr = procs[i];
    if (!pr.uses_static_edge_fanout) {
      continue;
    }
    const ir::SimProcess& proc = design.processes[i];
    const ir::IrStmt* pbody = design.ProcessBody(proc);
    const auto* ew = (pbody != nullptr) ? std::get_if<ir::EventWaitIrStmt>(&pbody->node) : nullptr;
    if (ew == nullptr) {
      continue;
    }
    pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kAlwaysLoop, .stmt = pbody});
    if (ew->body != nullptr) {
      pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = ew->body.get()});
    }
    for (const ir::Sensitivity& ev : ew->events) {
      if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
          ev.edge == ir::IrEdge::kEdge) {
        pr.last_clock_sig = design.ResolveProcessSignal(proc, ev.signal);
        pr.last_clock_edge = ev.edge;
      }
    }
    BlockProcess(proc.id, ProcWaitKind::kEvent);
    pr.pending_ambiguous_edge = false;
    pr.pending_definite_edge = false;
    pr.waiting_on_static_event = true;
  }
  ClearPendingFfBatches();
  static_edges_armed_ = true;
  RecomputeBatchFfPerturbed(design);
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
  std::vector<PendingFfBatch> wave_ff_batches =
      pending_ff_batches_.empty() ? std::vector<PendingFfBatch>{} : TakePendingFfBatches();
  std::vector<ProcessId> comb_wave;
  std::vector<ProcessId> fallback_comb_wave;
  std::vector<ProcessId> ff_wave;
  std::vector<ProcessId> serial_wave;
  const bool has_bp = debugger.HasActiveBreakpoints();
  const bool try_fast_pure = !has_bp && !options.xprop.warn_two_state && proc_assigns.empty();
  auto is_ready_event_wait = [&](ProcessId pid) -> bool {
    const ProcRuntime& pr = procs[pid.Index()];
    if (pr.suspended || !pr.IsReady() || pr.frames.size() != 2u ||
        pr.frames[0].kind != ExecFrame::Kind::kAlwaysLoop ||
        pr.frames[1].kind != ExecFrame::Kind::kStmt) {
      return false;
    }
    const ir::SimProcess& proc = design.processes[pid.Index()];
    const ir::IrStmt* pbody = design.ProcessBody(proc);
    const auto* ew = (pbody != nullptr) ? std::get_if<ir::EventWaitIrStmt>(&pbody->node) : nullptr;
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
      if (try_fast_pure && (now > 0u || current_delta > 1u) &&
          kind == ir::SimProcessKind::kAlwaysComb && !IsXPropEnabled(pid) &&
          pid.Index() < plan.parallel_comb_eligible.size() &&
          plan.parallel_comb_eligible[pid.Index()] && procs[pid.Index()].frames.empty() &&
          !procs[pid.Index()].suspended && !procs[pid.Index()].IsTerminal() &&
          !procs[pid.Index()].IsBlocked()) {
        comb_wave.push_back(pid);
        continue;
      }
      if (try_fast_pure && kind == ir::SimProcessKind::kAlways && !IsXPropEnabled(pid) &&
          pid.Index() < plan.parallel_level_comb.size() && plan.parallel_level_comb[pid.Index()] &&
          is_ready_event_wait(pid)) {
        comb_wave.push_back(pid);
        continue;
      }
      if (try_fast_pure && !IsXPropEnabled(pid) && pid.Index() < plan.parallel_ff_eligible.size() &&
          plan.parallel_ff_eligible[pid.Index()] && is_ready_event_wait(pid)) {
        ff_wave.push_back(pid);
        continue;
      }
    }
    serial_wave.push_back(pid);
  }

  const bool need_timing = profiler_enabled || phase_profile_enabled_;
  if (!comb_wave.empty()) {
    const bool solo_comb = fallback_comb_wave.empty() && ff_wave.empty() &&
                           wave_ff_batches.empty() && serial_wave.empty();
    const auto t0 = need_timing ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    if (Status st = RunParallelCombWave(design, state, comb_wave, now, solo_comb); !st.has_value()) {
      MaterializeFfBatches(wave_ff_batches);
      return st;
    }
    if (need_timing) {
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - t0).count());
      if (phase_profile_enabled_) [[unlikely]] {
        phase_stats_.active_comb_eval_ns += dt;
        ++phase_stats_.active_comb_eval_calls;
      }
      if (profiler_enabled) {
        const uint64_t per_p = dt / std::max<size_t>(1u, comb_wave.size());
        for (ProcessId cpid : comb_wave) RecordProcessProfile(cpid, per_p);
      }
    }
    if (runtime_error.has_value()) {
      MaterializeFfBatches(wave_ff_batches);
      return std::unexpected(*runtime_error);
    }
    if (ShouldHaltExecution() || pending_stop.has_value()) {
      for (ProcessId rem : fallback_comb_wave) EnqueueActive(rem);
      for (ProcessId rem : ff_wave) EnqueueActive(rem);
      MaterializeFfBatches(wave_ff_batches);
      for (ProcessId rem : serial_wave) EnqueueActive(rem);
      return OkStatus();
    }
  }

  // Evaluate any non-pure continuous assigns/gates serially without demoting `comb_wave`.
  if (!fallback_comb_wave.empty()) {
    SimWriteLog& log = parallel_logs[0];
    log.Clear();
    parallel_narrow_logs[0].Clear();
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
      MaterializeFfBatches(wave_ff_batches);
      return std::unexpected(*runtime_error);
    }
    CommitMergedCombLogs(design, state, 1u);
    if (runtime_error.has_value()) {
      MaterializeFfBatches(wave_ff_batches);
      return std::unexpected(*runtime_error);
    }
    if (ShouldHaltExecution() || pending_stop.has_value()) {
      for (ProcessId rem : ff_wave) {
        EnqueueActive(rem);
      }
      MaterializeFfBatches(wave_ff_batches);
      for (ProcessId rem : serial_wave) {
        EnqueueActive(rem);
      }
      return OkStatus();
    }
  }

  // Evaluate coalesced pure `always_ff` wave (zero-copy single-batch / mixed / serial fallback).
  if (!wave_ff_batches.empty() && !try_fast_pure) {
    std::vector<ProcessId> woken_batch;
    WakeStaticBatchProcsToVec(wave_ff_batches, woken_batch);
    wave_ff_batches.clear();
    if (!woken_batch.empty()) {
      woken_batch.insert(woken_batch.end(), serial_wave.begin(), serial_wave.end());
      serial_wave = std::move(woken_batch);
    }
  }
  const std::vector<ProcessId>* ff_slice = nullptr;
  size_t ff_rearm_begin = 0u;
  const bool zero_copy_batch = try_fast_pure && !batch_ff_perturbed_ && ff_wave.empty() &&
                               wave_ff_batches.size() == 1u && wave_ff_batches[0].sig.IsValid() &&
                               wave_ff_batches[0].sig.Index() < static_edge_fanout_.size();
  if (zero_copy_batch) {
    const PendingFfBatch& b = wave_ff_batches[0];
    const StaticEdgeFanoutBuckets& sb = static_edge_fanout_[b.sig.Index()];
    ff_slice = (b.edge == ir::IrEdge::kPosedge) ? &sb.batch_ff_posedge : &sb.batch_ff_negedge;
    ff_rearm_begin = ff_slice->size();
  } else {
    ff_rearm_begin = PrependBatchFfWaves(design, wave_ff_batches, ff_wave);
    ff_slice = &ff_wave;
  }
  if (ff_slice != nullptr && !ff_slice->empty()) {
    const auto t0 = need_timing ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    SVPP_RETURN_IF_ERROR(RunParallelFfWave(design, state, *ff_slice, now, ff_rearm_begin));
    if (need_timing) {
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - t0).count());
      if (phase_profile_enabled_) [[unlikely]] {
        phase_stats_.active_ff_eval_ns += dt;
        ++phase_stats_.active_ff_eval_calls;
      }
      if (profiler_enabled) {
        const uint64_t per_p = dt / std::max<size_t>(1u, ff_slice->size());
        for (ProcessId fpid : *ff_slice) RecordProcessProfile(fpid, per_p);
      }
    }
    if (runtime_error.has_value()) return std::unexpected(*runtime_error);
    if (ShouldHaltExecution() || pending_stop.has_value()) {
      for (ProcessId rem : serial_wave) EnqueueActive(rem);
      return OkStatus();
    }
  }

  // Execute remaining procedural processes in deterministic order.
  for (size_t si = 0; si < serial_wave.size(); ++si) {
    if (CheckExternalStop()) {
      break;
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
          pr.frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = design.ProcessBody(proc)});
        }
      }
    }
    const auto t0 = need_timing ? std::chrono::steady_clock::now()
                                : std::chrono::steady_clock::time_point{};
    SVPP_RETURN_IF_ERROR(RunProceduralProcess(design, state, pid, now, options.work_dir));
    if (need_timing) {
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - t0).count());
      if (phase_profile_enabled_) [[unlikely]] {
        phase_stats_.active_hvl_exec_ns += dt;
        ++phase_stats_.active_hvl_exec_calls;
      }
      if (profiler_enabled) RecordProcessProfile(pid, dt);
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
