// =============================================================================
// svpp_sim/src/kernel_parallel.cpp — Persistent Spin-Barrier Pool & Wave Dispatch
// =============================================================================

/// @file kernel_parallel.cpp
/// @brief Persistent epoch-indexed spin-barrier worker pool (`ParallelWavePool`)
///        and deterministic Phase-1/Phase-2 parallel RTL wave dispatch for
///        combinational waves, splittable combinational blocks, and `always_ff`
///        batches. Guarantees bit-identical commit order to scalar execution.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#if defined(__x86_64__) || defined(_M_X64) || defined(_M_ARM64)
#include <immintrin.h>
#endif

#include "kernel_fastpath_4s_wide.hpp"
#include "kernel_parallel_commit.hpp"
#include "kernel_parallel_internal.hpp"
#include "svpp/sim/parallel_wave_pool.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr uint32_t kParallelCostCutoff = 1024u;
constexpr uint32_t kSpinPauseIters = 12000u;

inline void CpuRelax() noexcept {
#if defined(__aarch64__) || defined(__arm64__)
  __builtin_arm_yield();
#elif defined(_M_ARM64)
  __yield();
#elif defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#else
  std::this_thread::yield();
#endif
}

void EvalPureWaveProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                         const DesignLayoutCertificate& cert, const ir::PartitionPlan& plan,
                         const TemplateBytecodeRuntime& bc_rt, bool ff_nba_mode) {
  if (TryEvalTemplateBytecodeProcess(pctx, proc, cert, bc_rt)) {
    return;
  }
  const size_t idx = proc.id.Index();
  const bool fp2_elig =
      idx < plan.two_state_cone_eligible.size() && plan.two_state_cone_eligible[idx];
  if (TryEvalTwoStateFastPathProcess(pctx, proc, cert, fp2_elig)) {
    return;
  }
  const bool fp4_elig = idx < plan.four_state_narrow_cone_eligible.size() &&
                        plan.four_state_narrow_cone_eligible[idx];
  if (TryEvalFourStateFastPathProcess(pctx, proc, cert, fp4_elig)) {
    return;
  }
  const bool fp4_wide_elig = idx < plan.four_state_wide256_cone_eligible.size() &&
                             plan.four_state_wide256_cone_eligible[idx];
  if (TryEvalFourStateWide256FastPathProcess(pctx, proc, cert, fp4_wide_elig)) {
    return;
  }
  if (pctx.narrow_log != nullptr) {
    if (ff_nba_mode) {
      FlushNarrowNbaToBoxed(*pctx.narrow_log, pctx.log);
    } else {
      FlushNarrowBlockingToDirect(*pctx.narrow_log, pctx.log);
    }
  }
  if (ff_nba_mode) {
    const auto& ew = std::get<ir::EventWaitIrStmt>(pctx.design.ProcessBody(proc)->node);
    EvalPureStmt(pctx, *ew.body);
  } else {
    EvalPureProcessIntoLog(pctx, proc);
  }
}

void BindWaveProcCtx(PureEvalCtx& pctx, const ir::SimDesign& design, const ir::SimProcess& proc,
                     std::vector<Logic4>* locals, XPropMode xprop_mode) noexcept {
  pctx.pid = proc.id;
  pctx.scope = proc.scope;
  pctx.locals = locals;
  pctx.local_metas = &design.ProcessLocals(proc);
  pctx.sig_map = design.ProcessSigTable(proc);
  pctx.arr_map = design.ProcessArrTable(proc);
  pctx.loop_iters = 0u;
  pctx.func_returned = false;
  pctx.loop_broke = false;
  pctx.loop_continued = false;
  pctx.xprop_mode = xprop_mode;
}

PureEvalCtx MakeWavePureCtx(const ir::SimDesign& design, const StateBuffer& state, uint64_t now,
                            uint32_t current_delta, const RunOptions& opts, bool record_branches,
                            bool record_cov, bool ff_nba_mode, const CodeCoverageCollector* cov,
                            SimWriteLog& log, NarrowWriteLog* nlog) noexcept {
  return PureEvalCtx{
      .design = design,
      .state = state,
      .locals = nullptr,
      .local_metas = nullptr,
      .sig_overlay = {},
      .now = now,
      .current_delta = current_delta,
      .pid = ProcessId::Invalid(),
      .loop_iters = 0,
      .max_loop_iters = opts.max_loop_iters,
      .max_rec_depth = opts.max_recursion_depth,
      .record_branches = record_branches,
      .record_cov = record_cov,
      .ff_nba_mode = ff_nba_mode,
      .warn_two_state = opts.xprop.warn_two_state,
      .code_cov = cov,
      .log = log,
      .narrow_log = opts.xprop.warn_two_state ? nullptr : nlog,
  };
}

}  // namespace

namespace detail {

ParallelWavePool::ParallelWavePool(uint32_t num_threads)
    : num_threads_(std::max<uint32_t>(1u, num_threads)) {
  for (uint32_t i = 0u; i < num_threads_; ++i) {
    worker_slots_.emplace_back();
  }
  workers_.reserve(num_threads_ > 1u ? num_threads_ - 1u : 0u);
  for (uint32_t w = 1u; w < num_threads_; ++w) {
    workers_.emplace_back([this, w]() { WorkerLoop(w); });
  }
}

ParallelWavePool::~ParallelWavePool() {
  shutdown_.store(true, std::memory_order_release);
  for (uint32_t w = 1u; w < num_threads_; ++w) {
    worker_slots_[w].epoch.fetch_add(1u, std::memory_order_release);
    worker_slots_[w].epoch.notify_one();
  }
  for (std::thread& t : workers_) {
    if (t.joinable()) {
      t.join();
    }
  }
}

void ParallelWavePool::Dispatch(WorkFn fn, void* ctx, uint32_t active_workers) noexcept {
  const uint32_t n = std::min(active_workers, num_threads_);
  if (n <= 1u) {
    fn(ctx, 0u);
    return;
  }
  fn_ = fn;
  ctx_ = ctx;
  remaining_.store(n - 1u, std::memory_order_release);
  for (uint32_t w = 1u; w < n; ++w) {
    worker_slots_[w].epoch.fetch_add(1u, std::memory_order_release);
    worker_slots_[w].epoch.notify_one();
  }

  // Coordinator participates directly as worker 0.
  fn(ctx, 0u);

  for (uint32_t spin = 0; spin < kSpinPauseIters; ++spin) {
    if (remaining_.load(std::memory_order_acquire) == 0u) {
      return;
    }
    CpuRelax();
  }
  uint32_t rem = remaining_.load(std::memory_order_acquire);
  while (rem != 0u) {
    remaining_.wait(rem, std::memory_order_acquire);
    rem = remaining_.load(std::memory_order_acquire);
  }
}

void ParallelWavePool::WorkerLoop(uint32_t worker_idx) noexcept {
#ifdef __APPLE__
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
  std::atomic<uint64_t>& my_epoch = worker_slots_[worker_idx].epoch;
  uint64_t seen_epoch = 0u;
  while (true) {
    uint64_t cur = my_epoch.load(std::memory_order_acquire);
    if (cur == seen_epoch) {
      for (uint32_t spin = 0; spin < kSpinPauseIters; ++spin) {
        cur = my_epoch.load(std::memory_order_acquire);
        if (cur != seen_epoch) {
          break;
        }
        CpuRelax();
      }
      while (cur == seen_epoch) {
        my_epoch.wait(seen_epoch, std::memory_order_acquire);
        cur = my_epoch.load(std::memory_order_acquire);
      }
    }
    seen_epoch = cur;
    if (shutdown_.load(std::memory_order_acquire)) {
      return;
    }
    fn_(ctx_, worker_idx);
    if (remaining_.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
      remaining_.notify_one();
    }
  }
}

void ParallelWavePoolDeleter::operator()(ParallelWavePool* p) const noexcept {
  delete p;
}

}  // namespace detail

void Kernel::Impl::EnsureWavePoolInitialized() {
#ifdef SVPP_HAS_PARALLEL
  if (wave_pool == nullptr) {
    uint32_t desired = plan.num_partitions;
    if (desired <= 1u && owner_kernel_ != nullptr &&
        owner_kernel_->options_.backend == BackendKind::kCpuParallel) {
      const uint32_t req = owner_kernel_->options_.threads;
      desired = (req > 0u) ? req : std::max<uint32_t>(1u, std::thread::hardware_concurrency());
      desired = std::min<uint32_t>(desired, 64u);
    }
    if (desired > 1u) {
      wave_pool = ParallelWavePoolPtr(new ParallelWavePool(desired));
    }
  }
#endif
}

void Kernel::Impl::CommitDirectLogWrite(const ir::SimDesign& design, StateBuffer& state,
                                        const SimWriteLog::DirectWrite& w) {
  if (!w.slice_lsb.has_value()) {
    CommitSignalWrite(design, state, w.sig, w.value, w.proc);
  } else {
    const auto cur = state.ReadDriven(w.sig);
    if (cur.has_value()) {
      const Logic4 updated = ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
      CommitSignalWrite(design, state, w.sig, updated, w.proc);
    }
  }
}

void Kernel::Impl::FlushParallelCoverageAndBranches(uint32_t active_logs) {
  for (uint32_t p = 0; p < active_logs; ++p) {
    xprop_merges += parallel_logs[p].xprop_merges;
    fastpath_eval_count += parallel_logs[p].fastpath_evals;
    for (const auto& w : parallel_logs[p].qualifier_warnings) {
      EmitStdout(w.text);
    }
  }
  if (owner_kernel_ == nullptr) {
    return;
  }
  if (owner_kernel_->code_cov_ != nullptr) {
    for (uint32_t p = 0; p < active_logs; ++p) {
      for (const auto& lh : parallel_logs[p].cov_line_hits) {
        owner_kernel_->code_cov_->RecordLineHit(lh.scope, lh.loc);
      }
      for (const auto& bh : parallel_logs[p].cov_branch_hits) {
        owner_kernel_->code_cov_->RecordBranchHit(bh.scope, bh.ir_node, bh.arm_index);
      }
      for (const auto& ch : parallel_logs[p].cov_cond_hits) {
        owner_kernel_->code_cov_->RecordConditionEval(ch.scope, ch.expr, ch.bits, ch.mask,
                                                      ch.decision);
      }
    }
  }
  if (WantsBranchDecisions()) {
    for (uint32_t p = 0; p < active_logs; ++p) {
      for (const auto& sb : parallel_logs[p].branch_decisions) {
        owner_kernel_->hook_->OnBranchDecision(sb.decision);
      }
    }
  }
}

void Kernel::Impl::RearmEventWaitProcesses(const ir::SimDesign& design,
                                           const std::vector<ProcessId>& wave, size_t start_idx) {
  for (size_t i = start_idx; i < wave.size(); ++i) {
    const ProcessId pid = wave[i];
    if (!pid.IsValid() || pid.Index() >= design.processes.size()) {
      continue;
    }
    const ir::SimProcess& proc = design.processes[pid.Index()];
    if (proc.kind != ir::SimProcessKind::kAlways && proc.kind != ir::SimProcessKind::kAlwaysFf) {
      continue;
    }
    const ir::IrStmt* body = design.ProcessBody(proc);
    const auto* ew = (body != nullptr) ? std::get_if<ir::EventWaitIrStmt>(&body->node) : nullptr;
    if (ew == nullptr) {
      continue;
    }
    ProcRuntime& pr = procs[pid.Index()];
    BlockProcess(pid, ProcWaitKind::kEvent);
    pr.pending_ambiguous_edge = false;
    pr.pending_definite_edge = false;
    if (pr.uses_static_edge_fanout) {
      pr.waiting_on_static_event = true;
    } else {
      for (const ir::Sensitivity& ev : ew->events) {
        const bool is_cb = ev.clocking_block_id.has_value();
        const ir::IrExpr* cb_iff = (is_cb && *ev.clocking_block_id < design.clockings.size())
                                       ? design.clockings[*ev.clocking_block_id].iff_expr.get()
                                       : nullptr;
        RegisterDynamicWaiter(pid, design.ResolveProcessSignal(proc, ev.signal), ev.edge,
                              ev.iff_expr.get(), cb_iff, is_cb);
      }
      for (ArrayId aid : ew->array_events) {
        RegisterDynamicArrayWaiter(pid, design.ResolveProcessArray(proc, aid));
      }
    }
  }
}

void Kernel::Impl::CommitMergedCombLogs(const ir::SimDesign& design, StateBuffer& state,
                                        uint32_t active_logs) {
  // Workers always receive contiguous slices in deterministic order, so concatenating
  // logs `0..active_logs-1` commits in exact O(N) order without k-way merge overhead.
  const bool prev_comb_commit = in_comb_wave_commit_;
  in_comb_wave_commit_ = true;
  for (uint32_t p = 0; p < active_logs; ++p) {
    for (const auto& w : parallel_logs[p].direct_writes) {
      CommitDirectLogWrite(design, state, w);
    }
    if (p < parallel_narrow_logs.size()) {
      for (const auto& nw : parallel_narrow_logs[p].narrow_blocking_writes) {
        CommitNarrow64Write(design, state, nw);
      }
    }
  }
  for (uint32_t p = 0; p < active_logs; ++p) {
    for (const auto& w : parallel_logs[p].net_writes) {
      CommitNetDriverWrite(design, state, w.net, w.driver, w.value, w.proc);
    }
  }
  for (uint32_t p = 0; p < active_logs; ++p) {
    for (const auto& w : parallel_logs[p].array_writes) {
      CommitArrayWrite(state, w.arr, w.linear_idx, w.value, w.slice_lsb, w.slice_width);
    }
  }
  in_comb_wave_commit_ = prev_comb_commit;
}

Status Kernel::Impl::RunSplittableCombBlock(const ir::SimDesign& design, StateBuffer& state,
                                            ProcessId pid, uint64_t now) {
  const ir::SimProcess& proc = design.processes[pid.Index()];
  const ir::IrStmt* body_stmt = design.ProcessBody(proc);
  if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&body_stmt->node); ew != nullptr) {
    body_stmt = ew->body.get();
  }
  const auto& blk = std::get<ir::BlockIrStmt>(body_stmt->node);
  const size_t n_stmts = blk.stmts.size();
  const uint32_t nparts = std::min<uint32_t>(plan.num_partitions, static_cast<uint32_t>(n_stmts));
  EnsureWavePoolInitialized();

  for (uint32_t p = 0; p < nparts; ++p) {
    parallel_logs[p].Clear();
    parallel_narrow_logs[p].Clear();
  }

  struct SplitCtx {
    Kernel::Impl* impl;
    const ir::SimDesign* design;
    const StateBuffer* state;
    const ir::BlockIrStmt* blk;
    ProcessId pid;
    uint64_t now;
    uint32_t nparts;
    bool record_branches;
    bool record_cov;
    bool filter_unchanged;
  };
  SplitCtx sctx{
      .impl = this,
      .design = &design,
      .state = &state,
      .blk = &blk,
      .pid = pid,
      .now = now,
      .nparts = nparts,
      .record_branches = WantsBranchDecisions(),
      .record_cov = (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr),
      .filter_unchanged = CanFilterParallelUnchangedWrites(/*for_ff_nba=*/false),
  };

  auto work = [](void* raw, uint32_t w) {
    auto* c = static_cast<SplitCtx*>(raw);
    const size_t total = c->blk->stmts.size();
    const size_t begin = (total * w) / c->nparts;
    const size_t end = (total * (w + 1u)) / c->nparts;
    const ir::SimProcess& cproc = c->design->processes[c->pid.Index()];
    PureEvalCtx pctx{
        .design = *c->design,
        .state = *c->state,
        .locals = nullptr,
        .local_metas = nullptr,
        .sig_map = c->design->ProcessSigTable(cproc),
        .arr_map = c->design->ProcessArrTable(cproc),
        .sig_overlay = {},
        .now = c->now,
        .current_delta = c->impl->current_delta,
        .pid = c->pid,
        .scope = cproc.scope,
        .loop_iters = 0,
        .max_loop_iters = c->impl->owner_kernel_->options_.max_loop_iters,
        .max_rec_depth = c->impl->owner_kernel_->options_.max_recursion_depth,
        .record_branches = c->record_branches,
        .record_cov = c->record_cov,
        .ff_nba_mode = false,
        .code_cov = c->impl->owner_kernel_ != nullptr ? c->impl->owner_kernel_->code_cov_ : nullptr,
        .xprop_mode = c->impl->ActiveXPropMode(c->pid),
        .log = c->impl->parallel_logs[w],
    };
    for (size_t i = begin; i < end; ++i) {
      if (c->blk->stmts[i] != nullptr) {
        EvalPureStmt(pctx, *c->blk->stmts[i]);
      }
    }
    if (c->filter_unchanged)
      c->impl->FilterUnchangedSigWrites(*c->state, pctx.log.direct_writes, 0u,
                                        Kernel::Impl::kUniqueCombWriter);
  };

  if (wave_pool != nullptr && nparts > 1u) {
    wave_pool->Dispatch(work, &sctx, nparts);
  } else {
    work(&sctx, 0u);
  }

  for (uint32_t p = 0; p < nparts; ++p) {
    if (const auto& werr = parallel_logs[p].worker_error; werr.has_value()) {
      return std::unexpected(werr->second);
    }
  }
  FlushParallelCoverageAndBranches(nparts);
  if (proc.kind == ir::SimProcessKind::kAlways) {
    RearmEventWaitProcesses(design, std::vector<ProcessId>{pid});
  }
  CommitMergedCombLogs(design, state, nparts);
  return OkStatus();
}

Status Kernel::Impl::RunParallelCombWave(const ir::SimDesign& design, StateBuffer& state,
                                         std::vector<ProcessId>& comb_wave, uint64_t now,
                                         bool allow_levelized_absorb) {
  if (comb_wave.empty()) {
    return OkStatus();
  }
  const bool want_parallel =
      (owner_kernel_->options_.backend == BackendKind::kCpuParallel && plan.num_partitions > 1u);
  const bool record_branches = WantsBranchDecisions();
  const bool record_cov = (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr);
  const bool can_filter_comb = CanFilterParallelUnchangedWrites(/*for_ff_nba=*/false);
  const bool no_observer_fast_env =
      owner_kernel_ != nullptr && !HookWantsSignalChanges() && !record_branches &&
      owner_kernel_->code_cov_ == nullptr && owner_kernel_->lp_ == nullptr &&
      lp_prev_state.empty() && !vcd.IsOpen() && !debugger.HasActiveBreakpoints() &&
      gls_timing == nullptr && gate_switch == nullptr && proc_assigns.empty() &&
      xprop_overlay_ == nullptr && active_hdl_mirrors_.empty() &&
      !owner_kernel_->options_.xprop.warn_two_state && !state.HasAnyActiveForce();
  const bool can_disjoint_commit =
      no_observer_fast_env && plan.has_disjoint_parallel_commit &&
      plan.signal_disjoint_commit_safe.size() == design.signals.size() && !state.HasDirtyTracking();
  const bool can_levelize =
      allow_levelized_absorb && no_observer_fast_env && !HookWantsDeltaEvents() &&
      plan.max_comb_level > 0u && plan.comb_level.size() == design.processes.size() &&
      (now > 0u || current_delta > 1u) && active_queue.empty() && pending_ff_batches_.empty();

  auto run_single_pass = [&](std::vector<ProcessId>& batch) -> Status {
    if (batch.empty()) {
      return OkStatus();
    }
    if (want_parallel && batch.size() == 1u && plan.parallel_block_split[batch[0].Index()]) {
      return RunSplittableCombBlock(design, state, batch[0], now);
    }
    uint64_t total_cost = 0u;
    for (ProcessId pid : batch) {
      total_cost += plan.process_cost[pid.Index()];
    }
    if (batch.size() > 1u) {
      std::ranges::sort(batch, [](ProcessId a, ProcessId b) { return a.raw < b.raw; });
    }

    // Adaptive cutoff: keep tiny combinational batches zero-overhead on the calling thread.
    if (!want_parallel || batch.size() < 2u || total_cost < kParallelCostCutoff) {
      parallel_logs[0].Clear();
      parallel_narrow_logs[0].Clear();
      PureEvalCtx pctx = MakeWavePureCtx(
          design, state, now, current_delta, owner_kernel_->options_, record_branches, record_cov,
          /*ff_nba_mode=*/false, owner_kernel_ != nullptr ? owner_kernel_->code_cov_ : nullptr,
          parallel_logs[0], &parallel_narrow_logs[0]);
      for (ProcessId pid : batch) {
        const ir::SimProcess& proc = design.processes[pid.Index()];
        BindWaveProcCtx(pctx, design, proc, &procs[pid.Index()].locals, ActiveXPropMode(pid));
        const size_t dw_mark = pctx.log.direct_writes.size();
        const size_t nw_mark =
            (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_blocking_writes.size() : 0u;
        EvalPureWaveProcess(pctx, proc, layout_cert, plan, template_bc, /*ff_nba_mode=*/false);
        if (can_filter_comb) {
          FilterUnchangedSigWrites(state, pctx.log.direct_writes, dw_mark, kUniqueCombWriter);
          if (pctx.narrow_log != nullptr) {
            FilterUnchangedNarrowWrites(state, signal_unique_writer_flags_,
                                        pctx.narrow_log->narrow_blocking_writes, nw_mark,
                                        kUniqueCombWriter);
          }
        }
        if (const auto& werr = parallel_logs[0].worker_error; werr.has_value()) {
          return std::unexpected(werr->second);
        }
      }
      FlushParallelCoverageAndBranches(1u);
      RearmEventWaitProcesses(design, batch);
      CommitMergedCombLogs(design, state, 1u);
      return OkStatus();
    }

    const bool use_disjoint =
        can_disjoint_commit && !state.HasAnyActiveForce() && !state.HasDirtyTracking();
    uint32_t active_workers = 0u;
    bool strictly_pid_ordered = true;
    if (use_disjoint) {
      std::tie(active_workers, strictly_pid_ordered) =
          PartitionCombBatchByDisjointBucket(*this, batch);
    } else {
      active_workers = PartitionCombBatchContiguous(*this, batch, total_cost);
    }

    EnsureWavePoolInitialized();

    struct EvalBatchCtx {
      Kernel::Impl* impl;
      const ir::SimDesign* design;
      const StateBuffer* state;
      uint64_t now;
      bool record_branches;
      bool record_cov;
      bool filter_unchanged;
    };
    EvalBatchCtx ectx{
        .impl = this,
        .design = &design,
        .state = &state,
        .now = now,
        .record_branches = record_branches,
        .record_cov = record_cov,
        .filter_unchanged = can_filter_comb,
    };

    auto eval_work = [](void* raw, uint32_t w) {
      auto* c = static_cast<EvalBatchCtx*>(raw);
      PureEvalCtx pctx = MakeWavePureCtx(
          *c->design, *c->state, c->now, c->impl->current_delta, c->impl->owner_kernel_->options_,
          c->record_branches, c->record_cov, /*ff_nba_mode=*/false,
          c->impl->owner_kernel_ != nullptr ? c->impl->owner_kernel_->code_cov_ : nullptr,
          c->impl->parallel_logs[w], &c->impl->parallel_narrow_logs[w]);
      for (ProcessId pid : c->impl->parallel_per_part[w]) {
        const ir::SimProcess& proc = c->design->processes[pid.Index()];
        BindWaveProcCtx(pctx, *c->design, proc, &c->impl->procs[pid.Index()].locals,
                        c->impl->ActiveXPropMode(pid));
        const size_t dw_mark = pctx.log.direct_writes.size();
        const size_t nw_mark =
            (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_blocking_writes.size() : 0u;
        EvalPureWaveProcess(pctx, proc, c->impl->layout_cert, c->impl->plan, c->impl->template_bc,
                            /*ff_nba_mode=*/false);
        if (c->filter_unchanged) {
          c->impl->FilterUnchangedSigWrites(*c->state, pctx.log.direct_writes, dw_mark,
                                            Kernel::Impl::kUniqueCombWriter);
          if (pctx.narrow_log != nullptr) {
            FilterUnchangedNarrowWrites(*c->state, c->impl->signal_unique_writer_flags_,
                                        pctx.narrow_log->narrow_blocking_writes, nw_mark,
                                        Kernel::Impl::kUniqueCombWriter);
          }
        }
        if (pctx.log.worker_error.has_value()) break;
      }
    };

    if (wave_pool != nullptr && active_workers > 1u) {
      wave_pool->Dispatch(eval_work, &ectx, active_workers);
    } else {
      for (uint32_t w = 0u; w < active_workers; ++w) {
        eval_work(&ectx, w);
      }
    }

    // Deterministic error selection: pick lowest ProcessId error if any worker failed.
    std::optional<std::pair<ProcessId, Error>> first_err;
    for (uint32_t p = 0u; p < active_workers; ++p) {
      if (const auto& werr = parallel_logs[p].worker_error; werr.has_value()) {
        if (!first_err.has_value() || werr->first.raw < first_err->first.raw) {
          first_err = werr;
        }
      }
    }
    if (first_err.has_value()) {
      return std::unexpected(std::move(first_err->second));
    }

    FlushParallelCoverageAndBranches(active_workers);
    RearmEventWaitProcesses(design, batch);

    if (use_disjoint && active_workers > 1u) {
      RunDisjointParallelCommit(*this, design, state, active_workers, strictly_pid_ordered);
      return OkStatus();
    }

    CommitMergedCombLogs(design, state, active_workers);
    return OkStatus();
  };

  if (can_levelize) {
    return RunLevelizedCombPasses(*this, design, state, comb_wave, run_single_pass);
  }
  return run_single_pass(comb_wave);
}

Status Kernel::Impl::RunParallelFfWave(const ir::SimDesign& design, StateBuffer& state,
                                       const std::vector<ProcessId>& ff_wave, uint64_t now,
                                       size_t rearm_begin) {
  if (ff_wave.empty()) {
    return OkStatus();
  }
  const bool want_parallel =
      (owner_kernel_->options_.backend == BackendKind::kCpuParallel && plan.num_partitions > 1u);
  uint64_t total_cost = 0u;
  if (want_parallel && ff_wave.size() >= 2u) {
    for (ProcessId pid : ff_wave) {
      total_cost += plan.process_cost[pid.Index()];
    }
  }
  const bool dispatch_parallel =
      want_parallel && ff_wave.size() >= 2u && total_cost >= kParallelCostCutoff;
  const bool record_branches = WantsBranchDecisions();
  const bool record_cov = (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr);
  const bool can_filter_nba = narrow_nba_queue.empty() && nba_signal_queue.empty() &&
                              nba_synch_callbacks.empty() &&
                              CanFilterParallelUnchangedWrites(/*for_ff_nba=*/true);

  uint32_t active_workers = 1u;
  if (!dispatch_parallel) {
    parallel_logs[0].Clear();
    parallel_narrow_logs[0].Clear();
    PureEvalCtx pctx = MakeWavePureCtx(
        design, state, now, current_delta, owner_kernel_->options_, record_branches, record_cov,
        /*ff_nba_mode=*/true, owner_kernel_ != nullptr ? owner_kernel_->code_cov_ : nullptr,
        parallel_logs[0], &parallel_narrow_logs[0]);
    for (ProcessId pid : ff_wave) {
      const ir::SimProcess& proc = design.processes[pid.Index()];
      BindWaveProcCtx(pctx, design, proc, &procs[pid.Index()].locals, ActiveXPropMode(pid));
      const size_t nba_mark = pctx.log.nba_sig_writes.size();
      const size_t nnba_mark =
          (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_nba_writes.size() : 0u;
      EvalPureWaveProcess(pctx, proc, layout_cert, plan, template_bc, /*ff_nba_mode=*/true);
      if (can_filter_nba) {
        FilterUnchangedSigWrites(state, pctx.log.nba_sig_writes, nba_mark, kUniqueFfWriter);
        if (pctx.narrow_log != nullptr) {
          FilterUnchangedNarrowWrites(state, signal_unique_writer_flags_,
                                      pctx.narrow_log->narrow_nba_writes, nnba_mark,
                                      kUniqueFfWriter);
        }
      }
      if (pctx.log.worker_error.has_value()) break;
    }
  } else {
    const uint32_t nparts = plan.num_partitions;
    if (parallel_per_part.size() < nparts) {
      parallel_per_part.resize(nparts);
    }
    for (uint32_t p = 0; p < nparts; ++p) {
      parallel_per_part[p].clear();
      parallel_logs[p].Clear();
      parallel_narrow_logs[p].Clear();
    }

    // Preserve exact wave arrival order by assigning contiguous slices to workers 0..active-1.
    active_workers = std::min<uint32_t>(nparts, static_cast<uint32_t>(ff_wave.size()));
    for (uint32_t w = 0; w < active_workers; ++w) {
      const size_t begin = (ff_wave.size() * w) / active_workers;
      const size_t end = (ff_wave.size() * (w + 1u)) / active_workers;
      for (size_t i = begin; i < end; ++i) {
        parallel_per_part[w].push_back(ff_wave[i]);
      }
    }

    EnsureWavePoolInitialized();

    struct FfCtx {
      Kernel::Impl* impl;
      const ir::SimDesign* design;
      const StateBuffer* state;
      uint64_t now;
      bool record_branches;
      bool record_cov;
      bool filter_unchanged;
    };
    FfCtx fctx{
        .impl = this,
        .design = &design,
        .state = &state,
        .now = now,
        .record_branches = record_branches,
        .record_cov = record_cov,
        .filter_unchanged = can_filter_nba,
    };

    auto work = [](void* raw, uint32_t w) {
      auto* c = static_cast<FfCtx*>(raw);
      PureEvalCtx pctx = MakeWavePureCtx(
          *c->design, *c->state, c->now, c->impl->current_delta, c->impl->owner_kernel_->options_,
          c->record_branches, c->record_cov, /*ff_nba_mode=*/true,
          c->impl->owner_kernel_ != nullptr ? c->impl->owner_kernel_->code_cov_ : nullptr,
          c->impl->parallel_logs[w], &c->impl->parallel_narrow_logs[w]);
      for (ProcessId pid : c->impl->parallel_per_part[w]) {
        const ir::SimProcess& proc = c->design->processes[pid.Index()];
        BindWaveProcCtx(pctx, *c->design, proc, &c->impl->procs[pid.Index()].locals,
                        c->impl->ActiveXPropMode(pid));
        const size_t nba_mark = pctx.log.nba_sig_writes.size();
        const size_t nnba_mark =
            (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_nba_writes.size() : 0u;
        EvalPureWaveProcess(pctx, proc, c->impl->layout_cert, c->impl->plan, c->impl->template_bc,
                            /*ff_nba_mode=*/true);
        if (c->filter_unchanged) {
          c->impl->FilterUnchangedSigWrites(*c->state, pctx.log.nba_sig_writes, nba_mark,
                                            Kernel::Impl::kUniqueFfWriter);
          if (pctx.narrow_log != nullptr) {
            FilterUnchangedNarrowWrites(*c->state, c->impl->signal_unique_writer_flags_,
                                        pctx.narrow_log->narrow_nba_writes, nnba_mark,
                                        Kernel::Impl::kUniqueFfWriter);
          }
        }
        if (pctx.log.worker_error.has_value()) break;
      }
    };

    if (wave_pool != nullptr && active_workers > 1u) {
      wave_pool->Dispatch(work, &fctx, active_workers);
    } else {
      for (uint32_t w = 0; w < active_workers; ++w) {
        work(&fctx, w);
      }
    }
  }

  for (uint32_t p = 0; p < active_workers; ++p) {
    if (const auto& werr = parallel_logs[p].worker_error; werr.has_value()) {
      return std::unexpected(werr->second);
    }
  }

  // Flush coverage and staged branch decisions in exact `ff_wave` arrival order (matching scalar).
  FlushParallelCoverageAndBranches(active_workers);

  // Workers processed contiguous chunks of `ff_wave`, so concatenating p=0..active-1
  // preserves the exact wave execution order of NBA writes!
  FlushWorkerNarrowNbaLogs(active_workers);
  for (uint32_t p = 0; p < active_workers; ++p) {
    for (auto& w : parallel_logs[p].nba_arr_writes) {
      nba_array_queue.push_back(NbaArrayWrite{
          .arr = w.arr,
          .linear_idx = w.linear_idx,
          .slice_lsb = w.slice_lsb,
          .slice_width = w.slice_width,
          .value = std::move(w.value),
      });
    }
  }

  // Re-arm each non-batch pure `always_ff` / level-NBA latch process on its static event wait.
  if (rearm_begin < ff_wave.size()) {
    RearmEventWaitProcesses(design, ff_wave, rearm_begin);
  }
  return OkStatus();
}

}  // namespace svpp::sim
