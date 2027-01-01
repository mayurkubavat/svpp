// =============================================================================
// kernel_phase_profile.cpp — Live Scheduler Phase Profiler, Event-Cov Index &
//                            Checkpoint Restore Index Synchronization
// =============================================================================

/// @file kernel_phase_profile.cpp
/// @brief Implements live scheduler phase wall-time profiling (`InitPhaseProfiler`,
///        `MaybeEmitPhaseHeartbeat`, `ProfileReport::FormatSummary`), O(1)
///        signal-indexed event covergroup registration (`RegisterEventCovTrigger`,
///        `RebuildEventCovBySignal`), and post-restore runtime index rebuild
///        (`SyncRuntimeIndicesAfterRestore`).

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] std::optional<double> ParsePositiveDouble(std::string_view sv) noexcept {
  if (sv.empty()) return std::nullopt;
  const std::string buf(sv);
  char* end = nullptr;
  const double v = std::strtod(buf.c_str(), &end);
  if (end == buf.c_str() || *end != '\0' || !(v > 0.0)) return std::nullopt;
  return v;
}

[[nodiscard]] bool IsEnvTruthy(std::string_view sv) noexcept {
  return !sv.empty() && sv != "0" && sv != "false" && sv != "FALSE" && sv != "off" && sv != "OFF";
}

[[nodiscard]] double CurrentProcessRssMb() noexcept {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                &count) == KERN_SUCCESS) {
    return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
  }
#elif defined(__linux__)
  if (std::FILE* f = std::fopen("/proc/self/statm", "r"); f != nullptr) {
    unsigned long sz_p = 0u;
    unsigned long rss_p = 0u;
    const int n = std::fscanf(f, "%lu %lu", &sz_p, &rss_p);
    std::fclose(f);
    if (n == 2) {
      if (const long pg = ::sysconf(_SC_PAGESIZE); pg > 0) {
        return static_cast<double>(rss_p) * static_cast<double>(pg) / (1024.0 * 1024.0);
      }
    }
  }
#endif
  return 0.0;
}

std::string_view ShortProcKind(ir::SimProcessKind kind) noexcept {
  switch (kind) {
    case ir::SimProcessKind::kInitial: return "initial";
    case ir::SimProcessKind::kFinal: return "final";
    case ir::SimProcessKind::kAlways: return "always";
    case ir::SimProcessKind::kAlwaysComb: return "always_comb";
    case ir::SimProcessKind::kAlwaysFf: return "always_ff";
    case ir::SimProcessKind::kAlwaysLatch: return "always_latch";
    case ir::SimProcessKind::kContinuousAssign: return "assign";
    case ir::SimProcessKind::kGatePrimitive: return "gate";
  }
  return "proc";
}

}  // namespace

void Kernel::Impl::InitPhaseProfiler(const RunOptions& opts) {
  phase_profile_enabled_ = opts.profile.phase_profile;
  phase_heartbeat_sec_ =
      (opts.profile.phase_heartbeat_sec > 0.0) ? opts.profile.phase_heartbeat_sec : 0.0;
  cached_static_edge_waiter_entries_.reset();
  phase_stats_ = PhaseProfileStats{};
  trace_vacuous_asserts_ = MatchTestPlusarg(opts.plusargs, "svpp_trace_vacuous_asserts");

  mem_profile_enabled_ = false;
  serial_top_enabled_ = false;
  extra_heartbeat_interval_sec_ = 1.0;
  auto apply_extra_opt = [&](std::string_view val, bool& flag) {
    flag = true;
    if (const auto sec = ParsePositiveDouble(val); sec.has_value())
      extra_heartbeat_interval_sec_ = *sec;
  };
  for (const std::string& arg : opts.plusargs) {
    if (arg == "svpp_phase_profile") {
      phase_profile_enabled_ = true;
    } else if (arg.starts_with("svpp_phase_profile=")) {
      phase_profile_enabled_ = true;
      if (const auto sec = ParsePositiveDouble(std::string_view(arg).substr(19u)); sec.has_value())
        phase_heartbeat_sec_ = *sec;
    } else if (arg == "svpp+mem_profile" || arg == "svpp_mem_profile") {
      mem_profile_enabled_ = true;
    } else if (arg.starts_with("svpp+mem_profile=")) {
      apply_extra_opt(std::string_view(arg).substr(17u), mem_profile_enabled_);
    } else if (arg.starts_with("svpp_mem_profile=")) {
      apply_extra_opt(std::string_view(arg).substr(17u), mem_profile_enabled_);
    } else if (arg == "svpp+serial_top" || arg == "svpp_serial_top") {
      serial_top_enabled_ = true;
    } else if (arg.starts_with("svpp+serial_top=")) {
      apply_extra_opt(std::string_view(arg).substr(16u), serial_top_enabled_);
    } else if (arg.starts_with("svpp_serial_top=")) {
      apply_extra_opt(std::string_view(arg).substr(16u), serial_top_enabled_);
    }
  }

  if (const char* env = std::getenv("SVPP_PHASE_PROFILE"); env != nullptr && IsEnvTruthy(env)) {
    phase_profile_enabled_ = true;
    const std::string_view sv(env);
    if (sv != "1" && sv != "true" && sv != "TRUE" && sv != "on" && sv != "ON") {
      if (const auto sec = ParsePositiveDouble(sv); sec.has_value()) phase_heartbeat_sec_ = *sec;
    }
  }
  auto check_extra_env = [&](const char* name, bool& flag) {
    if (const char* env = std::getenv(name); env != nullptr && IsEnvTruthy(env)) {
      flag = true;
      const std::string_view sv(env);
      if (sv != "1" && sv != "true" && sv != "TRUE" && sv != "on" && sv != "ON") {
        if (const auto sec = ParsePositiveDouble(sv); sec.has_value())
          extra_heartbeat_interval_sec_ = *sec;
      }
    }
  };
  check_extra_env("SVPP_MEM_PROFILE", mem_profile_enabled_);
  check_extra_env("SVPP_SERIAL_TOP", serial_top_enabled_);

  if (mem_profile_enabled_ || serial_top_enabled_) {
    phase_profile_enabled_ = true;
    if (serial_top_enabled_) profiler_enabled = true;
  }

  phase_stats_.enabled = phase_profile_enabled_;
  if (phase_profile_enabled_) {
    const auto now_tp = std::chrono::steady_clock::now();
    phase_last_heartbeat_ = now_tp;
    extra_heartbeat_last_emit_ = now_tp;
  }
}

void Kernel::Impl::MaybeEmitPhaseHeartbeat(uint64_t sim_now) {
  if (!phase_profile_enabled_) return;
  const bool step_tick = ((phase_stats_.total_timesteps & 255u) == 0u);
  if (phase_heartbeat_sec_ > 0.0 && step_tick) {
    const auto cur = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(cur - phase_last_heartbeat_).count() >=
        phase_heartbeat_sec_) {
      phase_last_heartbeat_ = cur;
      if (!cached_static_edge_waiter_entries_.has_value()) {
        size_t total = 0u;
        for (const auto& slist : static_edge_fanout_) total += slist.TotalSize();
        cached_static_edge_waiter_entries_ = total;
      }
      const double to_ms = 1e-6;
      const std::string line = fmt::format(
          "[svpp phase] t={} steps={} preponed={:.2f}ms(dirty={}) active={:.2f}ms nba={:.2f}ms "
          "fanout={:.2f}ms(calls={},static_edge={}) sva={:.2f}ms gc={:.2f}ms(runs={}) "
          "cov={:.2f}ms wave={:.2f}ms\n",
          sim_now, phase_stats_.total_timesteps,
          static_cast<double>(phase_stats_.preponed_sync_ns) * to_ms,
          phase_stats_.total_dirty_signals_synced,
          static_cast<double>(phase_stats_.active_eval_ns) * to_ms,
          static_cast<double>(phase_stats_.nba_commit_ns) * to_ms,
          static_cast<double>(phase_stats_.signal_fanout_ns) * to_ms,
          phase_stats_.signal_fanout_calls, *cached_static_edge_waiter_entries_,
          static_cast<double>(phase_stats_.sva_eval_ns) * to_ms,
          static_cast<double>(phase_stats_.hvl_gc_ns) * to_ms, phase_stats_.total_gc_runs,
          static_cast<double>(phase_stats_.event_cov_ns) * to_ms,
          static_cast<double>(phase_stats_.wave_dump_ns) * to_ms);
      std::fwrite(line.data(), 1u, line.size(), stderr);
      std::fflush(stderr);
    }
  }

  if (!mem_profile_enabled_ && !serial_top_enabled_) return;
  const bool at_end = ShouldHaltExecution() || pending_implicit_finish || time_wheel.empty();
  if (!at_end && !step_tick) return;

  const auto cur = std::chrono::steady_clock::now();
  if (!at_end &&
      std::chrono::duration<double>(cur - extra_heartbeat_last_emit_).count() <
          extra_heartbeat_interval_sec_) {
    return;
  }
  extra_heartbeat_last_emit_ = cur;
  const bool do_mem = mem_profile_enabled_;
  const bool do_serial = serial_top_enabled_;

  if (do_mem) {
    const HvlGcStats& gs = hvl_heap.GcStats();
    const size_t q_cnt = hvl_heap.Queues().empty() ? 0u : (hvl_heap.Queues().size() - 1u);
    const size_t da_cnt = hvl_heap.DynArrays().empty() ? 0u : (hvl_heap.DynArrays().size() - 1u);
    const size_t aa_cnt =
        hvl_heap.AssocArrays().empty() ? 0u : (hvl_heap.AssocArrays().size() - 1u);
    const std::string line = fmt::format(
        "[svpp mem] t={} steps={} rss_mb={:.2f} hvl_heap_bytes={} peak_heap_bytes={} "
        "live_objs={} queues={} dyn_arrays={} assoc_arrays={} gc_runs={}\n",
        sim_now, phase_stats_.total_timesteps, CurrentProcessRssMb(), hvl_heap.EstimatedBytes(),
        gs.peak_estimated_bytes, gs.live_objects, q_cnt, da_cnt, aa_cnt, gs.collections);
    std::fwrite(line.data(), 1u, line.size(), stderr);
    std::fflush(stderr);
  }
  if (do_serial) {
    std::vector<std::pair<uint64_t, size_t>> ranked;
    for (size_t i = 0u; i < proc_profile.size(); ++i) {
      if (proc_profile[i].call_count > 0u) ranked.emplace_back(proc_profile[i].total_ns, i);
    }
    const size_t n_show = std::min<size_t>(ranked.size(), 5u);
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<ptrdiff_t>(n_show), ranked.end(),
                      [](const auto& a, const auto& b) {
                        return (a.first != b.first) ? (a.first > b.first) : (a.second < b.second);
                      });
    std::string items;
    const ir::SimDesign* dptr = (owner_kernel_ != nullptr) ? &owner_kernel_->Design() : nullptr;
    for (size_t k = 0u; k < n_show; ++k) {
      const size_t pidx = ranked[k].second;
      const auto& ctr = proc_profile[pidx];
      std::string label = fmt::format("p{}", pidx);
      if (dptr != nullptr && pidx < dptr->processes.size()) {
        const ir::SimProcess& p = dptr->processes[pidx];
        const std::string_view sc =
            (p.scope.IsValid() && p.scope.Index() < dptr->scopes.size())
                ? std::string_view(dptr->scopes[p.scope.Index()].full_path)
                : std::string_view("<root>");
        label = fmt::format("{}({})", sc, ShortProcKind(p.kind));
      }
      if (!items.empty()) items += "; ";
      items += fmt::format("{}:calls={},total={:.3f}ms", label, ctr.call_count,
                           static_cast<double>(ctr.total_ns) * 1e-6);
    }
    if (items.empty()) items = "<none>";
    const std::string line =
        fmt::format("[svpp serial-top] t={} steps={} top_procs={}\n", sim_now,
                    phase_stats_.total_timesteps, items);
    std::fwrite(line.data(), 1u, line.size(), stderr);
    std::fflush(stderr);
  }
}

void Kernel::Impl::RegisterDynamicWaiter(ProcessId pid, SignalId sig, ir::IrEdge edge,
                                         const ir::IrExpr* iff_expr, const ir::IrExpr* cb_iff_expr,
                                         bool wake_in_observed) {
  if (!pid.IsValid() || pid.Index() >= procs.size() || !sig.IsValid() ||
      sig.Index() >= dynamic_waiters.size()) return;
  ProcRuntime& pr = procs[pid.Index()];
  if (std::ranges::find(pr.waiting_signals, sig) == pr.waiting_signals.end())
    pr.waiting_signals.push_back(sig);
  auto& wlist = dynamic_waiters[sig.Index()];
  if (wlist.size() >= 8u && wlist.size() == wlist.capacity()) {
    std::erase_if(wlist, [&](const DynamicWaiter& dw) {
      return !dw.proc.IsValid() || dw.proc.Index() >= procs.size() ||
             procs[dw.proc.Index()].wait_gen != dw.wait_gen ||
             (!procs[dw.proc.Index()].IsBlockedOn(ProcWaitKind::kEvent) &&
              !procs[dw.proc.Index()].IsBlockedOn(ProcWaitKind::kCycleDelay));
    });
  }
  wlist.push_back(DynamicWaiter{.proc = pid, .wait_gen = pr.wait_gen, .edge = edge,
                                .iff_expr = iff_expr, .cb_iff_expr = cb_iff_expr,
                                .wake_in_observed = wake_in_observed});
  SetSignalHookFlag(sig, kHookDynamicWaiterOrAssignForce);
}

void Kernel::Impl::ClearProcessDynamicWaitsAfterWake(ProcessId pid) {
  if (!pid.IsValid() || pid.Index() >= procs.size()) return;
  ProcRuntime& pr = procs[pid.Index()];
  if (pr.waiting_signals.size() > 1u) {
    for (SignalId sig : pr.waiting_signals) {
      if (sig.IsValid() && sig.Index() < dynamic_waiters.size()) {
        auto& wlist = dynamic_waiters[sig.Index()];
        if (!wlist.empty() && wlist.size() <= 16u)
          std::erase_if(wlist, [pid](const DynamicWaiter& dw) { return dw.proc == pid; });
      }
    }
  }
  pr.waiting_signals.clear();
}

void Kernel::Impl::RegisterEventCovTrigger(const ir::SimDesign& design, uint32_t cg_handle,
                                           uint32_t cg_id) {
  const EventCovTrigger trig{.cg_handle = cg_handle, .cg_id = cg_id};
  event_cov_triggers.push_back(trig);
  if (cg_id >= design.covergroups.size()) return;
  if (event_cov_by_signal_.size() < design.signals.size())
    event_cov_by_signal_.resize(design.signals.size());
  for (const ir::Sensitivity& sens : design.covergroups[cg_id].event_sensitivity) {
    if (!sens.signal.IsValid() || sens.signal.Index() >= event_cov_by_signal_.size()) continue;
    auto& bucket = event_cov_by_signal_[sens.signal.Index()];
    if (!std::ranges::any_of(bucket, [&](const EventCovTrigger& e) { return e.cg_handle == cg_handle; }))
      bucket.push_back(trig);
    SetSignalHookFlag(sens.signal, kHookEventCovOrClocking);
  }
}

void Kernel::Impl::RebuildEventCovBySignal(const ir::SimDesign& design) {
  event_cov_triggers.clear();
  event_cov_by_signal_.assign(design.signals.size(), {});
  const auto& cgs = hvl_heap.Covergroups();
  for (uint32_t h = 1u; h < cgs.size(); ++h) {
    const uint32_t cg_id = cgs[h].covergroup_id;
    if (cg_id < design.covergroups.size() && !design.covergroups[cg_id].event_sensitivity.empty())
      RegisterEventCovTrigger(design, h, cg_id);
  }
}

void Kernel::Impl::SyncRuntimeIndicesAfterRestore(const ir::SimDesign& design, StateBuffer& state) {
  state.EnableDirtyTracking(NeedsDirtyTrackingForPreponed(state));
  preponed_synced_once_ = false;
  ResetNetFastPathSyncOnRestore();
  pending_sva_tick_queued_.assign(design.assertions.size(), 0u);
  for (uint32_t aid : pending_sva_ticks)
    if (aid < pending_sva_tick_queued_.size()) pending_sva_tick_queued_[aid] = 1u;
  for (SvaMonitorState& mon : sva_monitors) mon.stats_idx = std::numeric_limits<size_t>::max();
  RebuildEventCovBySignal(design);
  for (size_t i = 0; i < procs.size(); ++i) {
    ProcRuntime& pr = procs[i];
    pr.waiting_signals.clear();
    pr.waiting_arrays.clear();
    pr.waiting_delay_time = UINT64_MAX;
    pr.waiting_sva_mon = UINT32_MAX;
    pr.await_target = ProcessId::Invalid();
    pr.uses_static_edge_fanout = false;
    pr.static_event_wait_stmt = nullptr;
    pr.waiting_on_static_event = false;
    if (i < design.processes.size()) {
      const ir::SimProcess& proc = design.processes[i];
      const ir::IrStmt* pbody = design.ProcessBody(proc);
      if ((proc.kind == ir::SimProcessKind::kAlways ||
           proc.kind == ir::SimProcessKind::kAlwaysFf) && pbody != nullptr) {
        if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&pbody->node);
            ew != nullptr && (!ew->events.empty() || !ew->array_events.empty()) &&
            ew->dynamic_events.empty() && !ew->sequence_monitor.has_value() &&
            std::ranges::none_of(ew->events, [](const ir::Sensitivity& ev) {
              return ev.clocking_block_id.has_value();
            })) {
          pr.uses_static_edge_fanout = true;
          pr.static_event_wait_stmt = pbody;
          const bool at_top_wait = pr.IsBlockedOn(ProcWaitKind::kEvent) &&
                                   ((ew->body != nullptr && pr.frames.size() == 2u &&
                                     pr.frames[0].kind == ExecFrame::Kind::kAlwaysLoop &&
                                     pr.frames[1].kind == ExecFrame::Kind::kStmt &&
                                     pr.frames[1].stmt == ew->body.get()) ||
                                    (ew->body == nullptr && pr.frames.size() == 1u &&
                                     pr.frames[0].kind == ExecFrame::Kind::kAlwaysLoop));
          if (at_top_wait) pr.waiting_on_static_event = true;
        }
      }
    }
  }
  for (size_t si = 0; si < dynamic_waiters.size(); ++si) {
    auto& wlist = dynamic_waiters[si];
    std::erase_if(wlist, [&](const DynamicWaiter& dw) {
      return !dw.proc.IsValid() || dw.proc.Index() >= procs.size() ||
             procs[dw.proc.Index()].waiting_on_static_event;
    });
    for (DynamicWaiter& dw : wlist) {
      ProcRuntime& pr = procs[dw.proc.Index()];
      dw.wait_gen = pr.wait_gen;
      const SignalId sid(static_cast<uint32_t>(si));
      if (std::ranges::find(pr.waiting_signals, sid) == pr.waiting_signals.end())
        pr.waiting_signals.push_back(sid);
    }
  }
  SyncDynamicArrayWaitersAfterRestore();
  for (const auto& [ts, slot] : time_wheel)
    for (ProcessId pid : slot.wake_procs)
      if (pid.IsValid() && pid.Index() < procs.size()) procs[pid.Index()].waiting_delay_time = ts;
  for (size_t ti = 0; ti < procs.size(); ++ti) {
    const ProcessId target(static_cast<uint32_t>(ti));
    for (ProcessId waiter : procs[ti].await_waiters)
      if (waiter.IsValid() && waiter.Index() < procs.size())
        procs[waiter.Index()].await_target = target;
  }
  cached_static_edge_waiter_entries_.reset();
  ClearPendingFfBatches();
  ClearFiredSvaClocks();
  (void)TakePendingCovSamples();
  RebuildActiveNamedBlocks();
  retained_nonfail_assertion_events_ = 0u;
  for (const AssertionEvent& ev : assertion_events)
    if (ev.outcome != AssertionOutcome::kFail) ++retained_nonfail_assertion_events_;
  static_edges_armed_ = initialized;
  RecomputeBatchFfPerturbed(design);
  RebuildGcHvlProcs(design);
  RebuildCondWaiterSubscriptions(design);
  RebuildSignalHookFlags(design);
  InitParallelUniqueWriterMask(design);
}

bool Kernel::Impl::IsCanonicalBatchFf(const ir::SimDesign& design, ProcessId pid) const noexcept {
  if (!pid.IsValid() || pid.Index() >= procs.size() || pid.Index() >= design.processes.size())
    return false;
  const ProcRuntime& pr = procs[pid.Index()];
  if (pr.suspended || !pr.waiting_on_static_event || !pr.IsBlockedOn(ProcWaitKind::kEvent) ||
      pr.frames.size() != 2u || pr.frames[0].kind != ExecFrame::Kind::kAlwaysLoop ||
      pr.frames[1].kind != ExecFrame::Kind::kStmt)
    return false;
  const ir::IrStmt* pbody = design.ProcessBody(design.processes[pid.Index()]);
  if (pbody == nullptr) return false;
  const auto* ew = std::get_if<ir::EventWaitIrStmt>(&pbody->node);
  return ew != nullptr && ew->body != nullptr && pr.frames[1].stmt == ew->body.get();
}

void Kernel::Impl::RecomputeBatchFfPerturbed(const ir::SimDesign& design) noexcept {
  batch_ff_perturbed_ = false;
  for (size_t i = 0; i < is_batch_ff_proc_.size(); ++i) {
    if (is_batch_ff_proc_[i] != 0u &&
        !IsCanonicalBatchFf(design, ProcessId(static_cast<uint32_t>(i)))) {
      batch_ff_perturbed_ = true;
      return;
    }
  }
}

void Kernel::Impl::MaterializeFfBatches(std::vector<PendingFfBatch>& batches) {
  if (batches.empty()) return;
  std::vector<PendingFfBatch> local = std::move(batches);
  batches.clear();
  for (const PendingFfBatch& b : local) {
    if (!b.sig.IsValid() || b.sig.Index() >= static_edge_fanout_.size()) continue;
    const StaticEdgeFanoutBuckets& sb = static_edge_fanout_[b.sig.Index()];
    const auto& list = (b.edge == ir::IrEdge::kPosedge) ? sb.batch_ff_posedge : sb.batch_ff_negedge;
    for (ProcessId pid : list) {
      if (!pid.IsValid() || pid.Index() >= procs.size()) continue;
      ProcRuntime& pr = procs[pid.Index()];
      if (pr.IsTerminal() || !pr.waiting_on_static_event || !pr.IsBlockedOn(ProcWaitKind::kEvent))
        continue;
      if (b.is_ambiguous) pr.pending_ambiguous_edge = true;
      else pr.pending_definite_edge = true;
      (void)WakeBlockedProcess(pid);
    }
  }
}

void Kernel::Impl::MaterializePendingFfBatches() {
  std::vector<PendingFfBatch> local = TakePendingFfBatches();
  MaterializeFfBatches(local);
}

void Kernel::Impl::WakeStaticBatchProcsToVec(const std::vector<PendingFfBatch>& batches,
                                             std::vector<ProcessId>& out_ready) {
  for (const PendingFfBatch& b : batches) {
    if (!b.sig.IsValid() || b.sig.Index() >= static_edge_fanout_.size()) continue;
    const StaticEdgeFanoutBuckets& sb = static_edge_fanout_[b.sig.Index()];
    const auto& list = (b.edge == ir::IrEdge::kPosedge) ? sb.batch_ff_posedge : sb.batch_ff_negedge;
    for (ProcessId pid : list) {
      if (!pid.IsValid() || pid.Index() >= procs.size()) continue;
      ProcRuntime& pr = procs[pid.Index()];
      if (pr.IsTerminal() || !pr.waiting_on_static_event || !pr.IsBlockedOn(ProcWaitKind::kEvent))
        continue;
      if (b.is_ambiguous) pr.pending_ambiguous_edge = true;
      else pr.pending_definite_edge = true;
      batch_ff_perturbed_ = true;
      ++pr.wait_gen;
      pr.waiting_on_static_event = false;
      pr.waiting_delay_time = UINT64_MAX;
      pr.waiting_sva_mon = UINT32_MAX;
      pr.await_target = ProcessId::Invalid();
      if (!pr.waiting_signals.empty()) ClearProcessDynamicWaitsAfterWake(pid);
      pr.lifecycle = ProcLifecycle::kReady;
      pr.wait_kind = ProcWaitKind::kNone;
      assert(pr.CheckInvariant());
      if (pr.suspended) pr.resume_pending = true;
      else out_ready.push_back(pid);
    }
  }
}

size_t Kernel::Impl::PrependBatchFfWaves(const ir::SimDesign& design,
                                         const std::vector<PendingFfBatch>& batches,
                                         std::vector<ProcessId>& ff_wave) {
  if (batches.empty()) return 0u;
  if (batch_ff_seen_gen_.size() < procs.size()) batch_ff_seen_gen_.resize(procs.size(), 0u);
  if (++batch_ff_cur_gen_ == 0u) {
    std::fill(batch_ff_seen_gen_.begin(), batch_ff_seen_gen_.end(), 0u);
    batch_ff_cur_gen_ = 1u;
  }
  for (ProcessId pid : ff_wave)
    if (pid.IsValid() && pid.Index() < batch_ff_seen_gen_.size())
      batch_ff_seen_gen_[pid.Index()] = batch_ff_cur_gen_;
  std::vector<ProcessId> batch_prefix;
  for (const PendingFfBatch& b : batches) {
    if (!b.sig.IsValid() || b.sig.Index() >= static_edge_fanout_.size()) continue;
    const StaticEdgeFanoutBuckets& sb = static_edge_fanout_[b.sig.Index()];
    const auto& batch = (b.edge == ir::IrEdge::kPosedge) ? sb.batch_ff_posedge : sb.batch_ff_negedge;
    batch_prefix.reserve(batch_prefix.size() + batch.size());
    for (ProcessId pid : batch) {
      if (!pid.IsValid() || pid.Index() >= batch_ff_seen_gen_.size() ||
          batch_ff_seen_gen_[pid.Index()] == batch_ff_cur_gen_) continue;
      if (batch_ff_perturbed_ && !IsCanonicalBatchFf(design, pid)) {
        if (pid.Index() < procs.size() && procs[pid.Index()].suspended &&
            procs[pid.Index()].waiting_on_static_event &&
            procs[pid.Index()].IsBlockedOn(ProcWaitKind::kEvent)) {
          batch_ff_seen_gen_[pid.Index()] = batch_ff_cur_gen_;
          if (b.is_ambiguous) procs[pid.Index()].pending_ambiguous_edge = true;
          else procs[pid.Index()].pending_definite_edge = true;
          (void)WakeBlockedProcess(pid);
        }
        continue;
      }
      batch_ff_seen_gen_[pid.Index()] = batch_ff_cur_gen_;
      batch_prefix.push_back(pid);
    }
  }
  const size_t prefix_count = batch_prefix.size();
  if (prefix_count > 0u) {
    if (!ff_wave.empty()) batch_prefix.insert(batch_prefix.end(), ff_wave.begin(), ff_wave.end());
    ff_wave = std::move(batch_prefix);
  }
  return prefix_count;
}

void Kernel::Impl::InitSvaClockAndStaticEdgeMaps(const ir::SimDesign& design) {
  sva_by_clock.assign(design.signals.size(), {});
  fired_sva_clock_gen_.assign(design.signals.size(), 0u);
  fired_sva_clock_mask_.assign(design.signals.size(), 0u);
  ClearFiredSvaClocks();
  auto reg_sva_clk = [&](uint32_t aid, SignalId c, ir::IrEdge edge) {
    if (!c.IsValid() || c.Index() >= sva_by_clock.size()) return;
    SvaClockBuckets& sb = sva_by_clock[c.Index()];
    if (edge == ir::IrEdge::kPosedge) {
      if (sb.posedge.empty() || sb.posedge.back() != aid) sb.posedge.push_back(aid);
    } else if (edge == ir::IrEdge::kNegedge) {
      if (sb.negedge.empty() || sb.negedge.back() != aid) sb.negedge.push_back(aid);
    } else {
      bool dup = false;
      for (size_t k = sb.other.size(); k-- > 0 && sb.other[k].first == aid;)
        if (sb.other[k].second == edge) { dup = true; break; }
      if (!dup) sb.other.emplace_back(aid, edge);
    }
  };
  for (uint32_t i = 0; i < design.assertions.size(); ++i) {
    const ir::SimConcurrentAssert& a = design.assertions[i];
    reg_sva_clk(i, a.clock_sig, a.clock_edge);
    for (const ir::SvaClockEvent& ec : a.extra_clocks) reg_sva_clk(i, ec.sig, ec.edge);
  }
  std::vector<uint8_t> gls_hooked;
  if (gls_timing != nullptr) {
    gls_hooked.assign(design.signals.size(), 0u);
    std::vector<SignalId> hooked;
    gls_timing->CollectHookedSignals(hooked);
    for (SignalId sid : hooked)
      if (sid.IsValid() && sid.Index() < gls_hooked.size()) gls_hooked[sid.Index()] = 1u;
  }
  static_edge_fanout_.assign(design.signals.size(), {});
  static_array_event_fanout_.assign(design.arrays.size(), {});
  pending_ff_batch_gen_.assign(design.signals.size() * 2u, 0u);
  pending_ff_batch_idx_.assign(design.signals.size() * 2u, 0u);
  is_batch_ff_proc_.assign(design.processes.size(), 0u);
  batch_ff_seen_gen_.assign(design.processes.size(), 0u);
  batch_ff_cur_gen_ = 0u;
  batch_ff_perturbed_ = false;
  static_edges_armed_ = false;
  ClearPendingFfBatches();
  const bool warn_2s = owner_kernel_ != nullptr && owner_kernel_->options_.xprop.warn_two_state;
  for (size_t i = 0; i < design.processes.size(); ++i) {
    const ir::SimProcess& proc = design.processes[i];
    const ir::IrStmt* pbody = design.ProcessBody(proc);
    if ((proc.kind != ir::SimProcessKind::kAlways && proc.kind != ir::SimProcessKind::kAlwaysFf) ||
        pbody == nullptr) continue;
    const auto* ew = std::get_if<ir::EventWaitIrStmt>(&pbody->node);
    if (ew == nullptr || (ew->events.empty() && ew->array_events.empty()) ||
        !ew->dynamic_events.empty() || ew->sequence_monitor.has_value() ||
        std::ranges::any_of(ew->events, [](const ir::Sensitivity& ev) {
          return ev.clocking_block_id.has_value();
        })) continue;
    ProcRuntime& pr = procs[i];
    pr.uses_static_edge_fanout = true;
    pr.static_event_wait_stmt = pbody;
    const bool can_batch =
        ew->body != nullptr && ew->array_events.empty() && i < plan.parallel_ff_eligible.size() &&
        plan.parallel_ff_eligible[i] && !IsXPropEnabled(proc.id) && !warn_2s &&
        !IsProcTouchedByGls(design, proc, *ew, gls_hooked) &&
        std::ranges::all_of(ew->events, [](const ir::Sensitivity& ev) {
          return (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge) &&
                 ev.iff_expr == nullptr;
        });
    if (can_batch) {
      is_batch_ff_proc_[i] = 1u;
      for (const ir::Sensitivity& ev : ew->events) {
        const SignalId esig = design.ResolveProcessSignal(proc, ev.signal);
        if (!esig.IsValid() || esig.Index() >= static_edge_fanout_.size()) continue;
        StaticEdgeFanoutBuckets& b = static_edge_fanout_[esig.Index()];
        auto& dst = (ev.edge == ir::IrEdge::kPosedge) ? b.batch_ff_posedge : b.batch_ff_negedge;
        if (dst.empty() || dst.back() != proc.id) dst.push_back(proc.id);
      }
      continue;
    }
    for (const ir::Sensitivity& ev : ew->events) {
      const SignalId esig = design.ResolveProcessSignal(proc, ev.signal);
      if (!esig.IsValid() || esig.Index() >= static_edge_fanout_.size()) continue;
      StaticEdgeFanoutBuckets& b = static_edge_fanout_[esig.Index()];
      const StaticEdgeWaiter sw{.proc = proc.id, .edge = ev.edge, .iff_expr = ev.iff_expr.get()};
      if (ev.edge == ir::IrEdge::kPosedge) b.posedge.push_back(sw);
      else if (ev.edge == ir::IrEdge::kNegedge) b.negedge.push_back(sw);
      else b.other.push_back(sw);
    }
    for (ArrayId aid : ew->array_events) {
      const ArrayId raid = design.ResolveProcessArray(proc, aid);
      if (!raid.IsValid() || raid.Index() >= static_array_event_fanout_.size()) continue;
      auto& bucket = static_array_event_fanout_[raid.Index()];
      if (bucket.empty() || bucket.back() != proc.id) bucket.push_back(proc.id);
    }
  }
  auto is_par_ff = [&](const StaticEdgeWaiter& w) noexcept {
    return w.proc.IsValid() && w.proc.Index() < plan.parallel_ff_eligible.size() &&
           plan.parallel_ff_eligible[w.proc.Index()];
  };
  for (StaticEdgeFanoutBuckets& b : static_edge_fanout_) {
    std::ranges::stable_partition(b.posedge, is_par_ff);
    std::ranges::stable_partition(b.negedge, is_par_ff);
    std::ranges::stable_partition(b.other, is_par_ff);
  }
  RebuildSignalHookFlags(design);
  InitParallelUniqueWriterMask(design);
}

void Kernel::Impl::RebuildSignalHookFlags(const ir::SimDesign& design) {
  const size_t n = design.signals.size();
  signal_hook_flags_.assign(n, 0u);
  for (size_t i = 0; i < n; ++i) {
    uint8_t f = 0u;
    if (i < static_fanout.size() && !static_fanout[i].empty()) f |= kHookStaticFanout;
    if (i < static_edge_fanout_.size() && !static_edge_fanout_[i].Empty()) f |= kHookStaticEdge;
    if (i < cond_waiters_by_sig_.size() && !cond_waiters_by_sig_[i].empty()) f |= kHookCondWaiter;
    if (i < tracked_sample_clocks.size() && !tracked_sample_clocks[i].empty())
      f |= kHookSampledClock;
    if ((i < sva_by_clock.size() && !sva_by_clock[i].Empty()) ||
        (i < sva_by_async_abort.size() && !sva_by_async_abort[i].empty())) f |= kHookSva;
    if ((i < event_cov_by_signal_.size() && !event_cov_by_signal_[i].empty()) ||
        (i < clockings_by_signal.size() && !clockings_by_signal[i].empty()) ||
        (i < has_pending_cycle_drive.size() && has_pending_cycle_drive[i] != 0u))
      f |= kHookEventCovOrClocking;
    if ((i < dynamic_waiters.size() && !dynamic_waiters[i].empty()) ||
        (i < expr_waiters_by_sig_.size() && !expr_waiters_by_sig_[i].empty()) ||
        (i < proc_assign_fanout.size() && !proc_assign_fanout[i].empty()) ||
        (i < force_fanout.size() && !force_fanout[i].empty()))
      f |= kHookDynamicWaiterOrAssignForce;
    signal_hook_flags_[i] = f;
  }
  for (const auto& [sig_raw, ids] : hdl_mirror_by_src_sig_)
    if (!ids.empty() && sig_raw < signal_hook_flags_.size())
      signal_hook_flags_[sig_raw] |= kHookDynamicWaiterOrAssignForce;
  ApplyGlsHookFlags();
  ApplyGateSwitchHookFlags();
}

std::string ProfileReport::FormatSummary() const { return ToText(); }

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
        if (snap->fallback_full != nullptr) st.sva_history_any_full_fallback = true;
      }
    }
  }
  for (const auto& wlist : impl_->dynamic_waiters) st.dynamic_waiter_entries += wlist.size();
  for (const auto& slist : impl_->static_edge_fanout_)
    st.static_edge_waiter_entries += slist.TotalSize();
  st.expr_event_always_poll_entries = impl_->expr_event_waiters_always_poll_.size();
  for (const auto& [k, wlist] : impl_->expr_waiters_by_obj_field_) {
    (void)k;
    st.obj_field_event_waiter_entries += wlist.size();
  }
  return st;
}

KernelSnapshot Kernel::CaptureSnapshot() const {
  return KernelSnapshot{
      .time = now_, .state = state_, .hvl_heap = impl_->hvl_heap,
      .string_signals = impl_->string_signals, .local_string_pool = impl_->local_string_pool,
      .next_local_str_id = impl_->next_local_str_id, .net_drivers = impl_->net_drivers,
      .solver_snapshot = solver_ != nullptr ? solver_->CaptureSnapshot() : nullptr,
      .coverage_snapshot = coverage_ != nullptr ? coverage_->CaptureSnapshot() : nullptr,
      .preponed_state = impl_->preponed_state, .preponed_captured = impl_->preponed_captured,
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
  impl_->ResetNetFastPathSyncOnRestore();
  impl_->ClearPreponedAuxState();
  if (snap.preponed_captured) {
    impl_->preponed_state = (snap.preponed_state.SignalCount() == snap.state.SignalCount())
                                ? snap.preponed_state : snap.state;
    impl_->preponed_captured = true;
    impl_->CapturePreponedAuxState();
  } else {
    impl_->preponed_state = StateBuffer{};
    impl_->preponed_captured = false;
  }
  impl_->pre_timestep_ran_at_now = false;
  impl_->preponed_synced_once_ = false;
  state_.EnableDirtyTracking(impl_->NeedsDirtyTrackingForPreponed(state_));
  impl_->pending_sample_clock_ticks.clear();
  impl_->ClearPendingFfBatches();
  impl_->ClearFiredSvaClocks();
  (void)impl_->TakePendingCovSamples();
  impl_->static_edges_armed_ = impl_->initialized;
  impl_->RecomputeBatchFfPerturbed(design_);
  impl_->clock_sva_history.clear();
  for (auto& site : impl_->gated_past_sites) site.values.clear();
  impl_->RebuildEventCovBySignal(design_);
  impl_->RebuildGcHvlProcs(design_);
  impl_->RebuildCondWaiterSubscriptions(design_);
  impl_->ResetClockingRuntimeOnRestore();
  impl_->RebuildSignalHookFlags(design_);
  impl_->RecordClockingHistory(now_, state_);
  if (solver_ != nullptr && snap.solver_snapshot != nullptr)
    solver_->RestoreSnapshot(snap.solver_snapshot);
  if (coverage_ != nullptr && snap.coverage_snapshot != nullptr)
    coverage_->RestoreSnapshot(snap.coverage_snapshot);
}

}  // namespace svpp::sim
