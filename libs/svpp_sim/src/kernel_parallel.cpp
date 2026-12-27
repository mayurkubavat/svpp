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

#include "kernel_parallel_internal.hpp"
#include "svpp/sim/parallel_wave_pool.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr uint32_t kParallelCostCutoff = 1024u;
constexpr uint32_t kSpinPauseIters = 12000u;

template <typename GetVecFn, typename VisitFn>
void ForEachKWayMerged(const std::vector<SimWriteLog>& logs, uint32_t active_logs,
                       GetVecFn&& get_vec, VisitFn&& visit) {
  if (active_logs == 1u) {
    for (const auto& item : get_vec(logs[0])) {
      visit(item);
    }
    return;
  }
  bool any = false;
  for (uint32_t p = 0; p < active_logs; ++p) {
    if (!get_vec(logs[p]).empty()) {
      any = true;
      break;
    }
  }
  if (!any) {
    return;
  }
  constexpr uint32_t kStackMaxLogs = 64u;
  std::array<size_t, kStackMaxLogs> pos_buf{};
  std::vector<size_t> pos_heap;
  size_t* pos = pos_buf.data();
  if (active_logs > kStackMaxLogs) {
    pos_heap.assign(active_logs, 0u);
    pos = pos_heap.data();
  }
  while (true) {
    uint32_t best_p = active_logs;
    uint32_t best_raw = UINT32_MAX;
    for (uint32_t p = 0; p < active_logs; ++p) {
      const auto& vec = get_vec(logs[p]);
      if (pos[p] < vec.size()) {
        const uint32_t r = vec[pos[p]].proc.raw;
        if (r < best_raw) {
          best_raw = r;
          best_p = p;
        }
      }
    }
    if (best_p == active_logs) {
      break;
    }
    visit(get_vec(logs[best_p])[pos[best_p]++]);
  }
}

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
  if (wave_pool == nullptr && plan.num_partitions > 1u) {
    wave_pool = ParallelWavePoolPtr(new ParallelWavePool(plan.num_partitions));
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

void Kernel::Impl::FlushParallelCoverageAndBranches(uint32_t active_logs,
                                                    bool k_way_merge_branches) {
  for (uint32_t p = 0; p < active_logs; ++p) {
    xprop_merges += parallel_logs[p].xprop_merges;
    fastpath_eval_count += parallel_logs[p].fastpath_evals;
  }
  if (!k_way_merge_branches) {
    for (uint32_t p = 0; p < active_logs; ++p) {
      for (const auto& w : parallel_logs[p].qualifier_warnings) {
        EmitStdout(w.text);
      }
    }
  } else {
    ForEachKWayMerged(
        parallel_logs, active_logs,
        [](const SimWriteLog& l) -> const auto& { return l.qualifier_warnings; },
        [&](const SimWriteLog::StagedWarning& w) { EmitStdout(w.text); });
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
        owner_kernel_->code_cov_->RecordBranchHit(bh.ir_node, bh.arm_index);
      }
      for (const auto& ch : parallel_logs[p].cov_cond_hits) {
        owner_kernel_->code_cov_->RecordConditionEval(ch.expr, ch.bits, ch.mask, ch.decision);
      }
    }
  }
  if (WantsBranchDecisions()) {
    if (!k_way_merge_branches) {
      for (uint32_t p = 0; p < active_logs; ++p) {
        for (const auto& sb : parallel_logs[p].branch_decisions) {
          owner_kernel_->hook_->OnBranchDecision(sb.decision);
        }
      }
      return;
    }
    ForEachKWayMerged(
        parallel_logs, active_logs,
        [](const SimWriteLog& l) -> const auto& { return l.branch_decisions; },
        [&](const SimWriteLog::StagedBranch& sb) {
          owner_kernel_->hook_->OnBranchDecision(sb.decision);
        });
  }
}

void Kernel::Impl::CommitMergedCombLogs(const ir::SimDesign& design, StateBuffer& state,
                                        uint32_t active_logs) {
  ForEachKWayMerged(
      parallel_logs, active_logs,
      [](const SimWriteLog& l) -> const auto& { return l.direct_writes; },
      [&](const SimWriteLog::DirectWrite& w) { CommitDirectLogWrite(design, state, w); });
  ForEachKWayMerged(
      parallel_logs, active_logs, [](const SimWriteLog& l) -> const auto& { return l.net_writes; },
      [&](const SimWriteLog::NetDriverWrite& w) {
        CommitNetDriverWrite(design, state, w.net, w.driver, w.value, w.proc);
      });
  ForEachKWayMerged(
      parallel_logs, active_logs,
      [](const SimWriteLog& l) -> const auto& { return l.array_writes; },
      [&](const SimWriteLog::ArrayWrite& w) {
        CommitArrayWrite(state, w.arr, w.linear_idx, w.value, w.slice_lsb, w.slice_width);
      });
}

Status Kernel::Impl::RunSplittableCombBlock(const ir::SimDesign& design, StateBuffer& state,
                                            ProcessId pid, uint64_t now) {
  const ir::SimProcess& proc = design.processes[pid.Index()];
  const ir::IrStmt* body_stmt = proc.body.get();
  if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&proc.body->node); ew != nullptr) {
    body_stmt = ew->body.get();
  }
  const auto& blk = std::get<ir::BlockIrStmt>(body_stmt->node);
  const size_t n_stmts = blk.stmts.size();
  const uint32_t nparts = std::min<uint32_t>(plan.num_partitions, static_cast<uint32_t>(n_stmts));
  EnsureWavePoolInitialized();

  for (uint32_t p = 0; p < nparts; ++p) {
    parallel_logs[p].Clear();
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
  };

  auto work = [](void* raw, uint32_t w) {
    auto* c = static_cast<SplitCtx*>(raw);
    const size_t total = c->blk->stmts.size();
    const size_t begin = (total * w) / c->nparts;
    const size_t end = (total * (w + 1u)) / c->nparts;
    PureEvalCtx pctx{
        .design = *c->design,
        .state = *c->state,
        .locals = nullptr,
        .local_metas = nullptr,
        .sig_overlay = {},
        .now = c->now,
        .current_delta = c->impl->current_delta,
        .pid = c->pid,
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
  FlushParallelCoverageAndBranches(nparts, /*k_way_merge_branches=*/false);
  // Chunk w holds statements [begin_w..end_w), so iterating p=0..nparts-1 commits in exact order
  // matching `CommitMergedCombLogs` (all direct writes, then net writes, then array writes).
  for (uint32_t p = 0; p < nparts; ++p) {
    for (const auto& w : parallel_logs[p].direct_writes) {
      CommitDirectLogWrite(design, state, w);
    }
  }
  for (uint32_t p = 0; p < nparts; ++p) {
    for (const auto& w : parallel_logs[p].net_writes) {
      CommitNetDriverWrite(design, state, w.net, w.driver, w.value, w.proc);
    }
  }
  for (uint32_t p = 0; p < nparts; ++p) {
    for (const auto& w : parallel_logs[p].array_writes) {
      CommitArrayWrite(state, w.arr, w.linear_idx, w.value, w.slice_lsb, w.slice_width);
    }
  }
  return OkStatus();
}

Status Kernel::Impl::RunParallelCombWave(const ir::SimDesign& design, StateBuffer& state,
                                         std::vector<ProcessId>& comb_wave, uint64_t now) {
  if (comb_wave.empty()) {
    return OkStatus();
  }
  const bool want_parallel =
      (owner_kernel_->options_.backend == BackendKind::kCpuParallel && plan.num_partitions > 1u);

  // Special fast path: single large independent `always_comb` block (e.g. wide CRC XOR matrix).
  if (want_parallel && comb_wave.size() == 1u && plan.parallel_block_split[comb_wave[0].Index()]) {
    return RunSplittableCombBlock(design, state, comb_wave[0], now);
  }

  uint64_t total_cost = 0u;
  for (ProcessId pid : comb_wave) {
    total_cost += plan.process_cost[pid.Index()];
  }

  const bool record_branches = WantsBranchDecisions();
  const bool record_cov = (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr);

  // Always sort `comb_wave` by ascending ProcessId so scalar and N-worker parallel runs evaluate
  // and commit combinational writes, fanout wakeups, and waveform edges in bit-identical order.
  if (comb_wave.size() > 1u) {
    std::ranges::sort(comb_wave, [](ProcessId a, ProcessId b) { return a.raw < b.raw; });
  }

  // Adaptive cutoff: keep tiny delta waves zero-overhead on the calling thread.
  if (!want_parallel || comb_wave.size() < 2u || total_cost < kParallelCostCutoff) {
    parallel_logs[0].Clear();
    PureEvalCtx pctx{
        .design = design,
        .state = state,
        .locals = nullptr,
        .local_metas = nullptr,
        .sig_overlay = {},
        .now = now,
        .current_delta = current_delta,
        .pid = ProcessId::Invalid(),
        .loop_iters = 0,
        .max_loop_iters = owner_kernel_->options_.max_loop_iters,
        .max_rec_depth = owner_kernel_->options_.max_recursion_depth,
        .record_branches = record_branches,
        .record_cov = record_cov,
        .ff_nba_mode = false,
        .code_cov = owner_kernel_ != nullptr ? owner_kernel_->code_cov_ : nullptr,
        .log = parallel_logs[0],
    };
    for (ProcessId pid : comb_wave) {
      const ir::SimProcess& proc = design.processes[pid.Index()];
      pctx.locals = &procs[pid.Index()].locals;
      pctx.local_metas = &proc.locals;
      pctx.loop_iters = 0;
      pctx.func_returned = false;
      pctx.loop_broke = false;
      pctx.loop_continued = false;
      pctx.xprop_mode = ActiveXPropMode(pid);
      const bool fp_elig = pid.Index() < plan.two_state_cone_eligible.size() &&
                           plan.two_state_cone_eligible[pid.Index()];
      if (!TryEvalTwoStateFastPathProcess(pctx, proc, layout_cert, fp_elig)) {
        EvalPureProcessIntoLog(pctx, proc);
      }
      if (const auto& werr = parallel_logs[0].worker_error; werr.has_value()) {
        return std::unexpected(werr->second);
      }
    }
    FlushParallelCoverageAndBranches(1u);
    CommitMergedCombLogs(design, state, 1u);
    return OkStatus();
  }

  // `comb_wave` is already sorted by ascending ProcessId above so every worker's write log is
  // naturally ascending by ProcessId.

  const uint32_t nparts = plan.num_partitions;
  if (parallel_per_part.size() < nparts) {
    parallel_per_part.resize(nparts);
  }
  for (uint32_t p = 0; p < nparts; ++p) {
    parallel_per_part[p].clear();
    parallel_logs[p].Clear();
  }
  // Dynamic greedy weight balancing across active processes in this wave (preserving ProcessId
  // order).
  std::array<uint64_t, 64u> load_buf{};
  std::vector<uint64_t> load_heap;
  uint64_t* wave_load = load_buf.data();
  if (nparts > 64u) {
    load_heap.assign(nparts, 0u);
    wave_load = load_heap.data();
  }
  for (ProcessId pid : comb_wave) {
    uint32_t best = 0u;
    for (uint32_t p = 1u; p < nparts; ++p) {
      if (wave_load[p] < wave_load[best]) {
        best = p;
      }
    }
    parallel_per_part[best].push_back(pid);
    wave_load[best] += plan.process_cost[pid.Index()];
  }
  uint32_t active_workers = 0u;
  for (uint32_t p = 0; p < nparts; ++p) {
    if (!parallel_per_part[p].empty()) {
      if (active_workers != p) {
        parallel_per_part[active_workers].swap(parallel_per_part[p]);
      }
      ++active_workers;
    }
  }

  EnsureWavePoolInitialized();

  struct WaveCtx {
    Kernel::Impl* impl;
    const ir::SimDesign* design;
    const StateBuffer* state;
    uint64_t now;
    bool record_branches;
    bool record_cov;
  };
  WaveCtx wctx{
      .impl = this,
      .design = &design,
      .state = &state,
      .now = now,
      .record_branches = record_branches,
      .record_cov = record_cov,
  };

  auto work = [](void* raw, uint32_t w) {
    auto* c = static_cast<WaveCtx*>(raw);
    PureEvalCtx pctx{
        .design = *c->design,
        .state = *c->state,
        .locals = nullptr,
        .local_metas = nullptr,
        .sig_overlay = {},
        .now = c->now,
        .current_delta = c->impl->current_delta,
        .pid = ProcessId::Invalid(),
        .loop_iters = 0,
        .max_loop_iters = c->impl->owner_kernel_->options_.max_loop_iters,
        .max_rec_depth = c->impl->owner_kernel_->options_.max_recursion_depth,
        .record_branches = c->record_branches,
        .record_cov = c->record_cov,
        .ff_nba_mode = false,
        .code_cov = c->impl->owner_kernel_ != nullptr ? c->impl->owner_kernel_->code_cov_ : nullptr,
        .log = c->impl->parallel_logs[w],
    };
    for (ProcessId pid : c->impl->parallel_per_part[w]) {
      const ir::SimProcess& proc = c->design->processes[pid.Index()];
      pctx.locals = &c->impl->procs[pid.Index()].locals;
      pctx.local_metas = &proc.locals;
      pctx.loop_iters = 0;
      pctx.func_returned = false;
      pctx.loop_broke = false;
      pctx.loop_continued = false;
      pctx.xprop_mode = c->impl->ActiveXPropMode(pid);
      const bool fp_elig = pid.Index() < c->impl->plan.two_state_cone_eligible.size() &&
                           c->impl->plan.two_state_cone_eligible[pid.Index()];
      if (!TryEvalTwoStateFastPathProcess(pctx, proc, c->impl->layout_cert, fp_elig)) {
        EvalPureProcessIntoLog(pctx, proc);
      }
      if (pctx.log.worker_error.has_value()) {
        break;
      }
    }
  };

  if (wave_pool != nullptr && active_workers > 1u) {
    wave_pool->Dispatch(work, &wctx, active_workers);
  } else {
    for (uint32_t w = 0; w < active_workers; ++w) {
      work(&wctx, w);
    }
  }

  // Deterministic error selection: pick lowest ProcessId error if any worker failed.
  std::optional<std::pair<ProcessId, Error>> first_err;
  for (uint32_t p = 0; p < active_workers; ++p) {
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
  CommitMergedCombLogs(design, state, active_workers);
  return OkStatus();
}

Status Kernel::Impl::RunParallelFfWave(const ir::SimDesign& design, StateBuffer& state,
                                       const std::vector<ProcessId>& ff_wave, uint64_t now) {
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

  uint32_t active_workers = 1u;
  if (!dispatch_parallel) {
    parallel_logs[0].Clear();
    PureEvalCtx pctx{
        .design = design,
        .state = state,
        .locals = nullptr,
        .local_metas = nullptr,
        .sig_overlay = {},
        .now = now,
        .current_delta = current_delta,
        .pid = ProcessId::Invalid(),
        .loop_iters = 0,
        .max_loop_iters = owner_kernel_->options_.max_loop_iters,
        .max_rec_depth = owner_kernel_->options_.max_recursion_depth,
        .record_branches = record_branches,
        .record_cov = record_cov,
        .ff_nba_mode = true,
        .code_cov = owner_kernel_ != nullptr ? owner_kernel_->code_cov_ : nullptr,
        .log = parallel_logs[0],
    };
    for (ProcessId pid : ff_wave) {
      const ir::SimProcess& proc = design.processes[pid.Index()];
      const auto& ew = std::get<ir::EventWaitIrStmt>(proc.body->node);
      pctx.pid = pid;
      pctx.locals = &procs[pid.Index()].locals;
      pctx.local_metas = &proc.locals;
      pctx.loop_iters = 0;
      pctx.func_returned = false;
      pctx.loop_broke = false;
      pctx.loop_continued = false;
      pctx.xprop_mode = ActiveXPropMode(pid);
      const bool fp_elig = pid.Index() < plan.two_state_cone_eligible.size() &&
                           plan.two_state_cone_eligible[pid.Index()];
      if (!TryEvalTwoStateFastPathProcess(pctx, proc, layout_cert, fp_elig)) {
        EvalPureStmt(pctx, *ew.body);
      }
      if (pctx.log.worker_error.has_value()) {
        break;
      }
    }
  } else {
    const uint32_t nparts = plan.num_partitions;
    if (parallel_per_part.size() < nparts) {
      parallel_per_part.resize(nparts);
    }
    for (uint32_t p = 0; p < nparts; ++p) {
      parallel_per_part[p].clear();
      parallel_logs[p].Clear();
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
    };
    FfCtx fctx{
        .impl = this,
        .design = &design,
        .state = &state,
        .now = now,
        .record_branches = record_branches,
        .record_cov = record_cov,
    };

    auto work = [](void* raw, uint32_t w) {
      auto* c = static_cast<FfCtx*>(raw);
      PureEvalCtx pctx{
          .design = *c->design,
          .state = *c->state,
          .locals = nullptr,
          .local_metas = nullptr,
          .sig_overlay = {},
          .now = c->now,
          .current_delta = c->impl->current_delta,
          .pid = ProcessId::Invalid(),
          .loop_iters = 0,
          .max_loop_iters = c->impl->owner_kernel_->options_.max_loop_iters,
          .max_rec_depth = c->impl->owner_kernel_->options_.max_recursion_depth,
          .record_branches = c->record_branches,
          .record_cov = c->record_cov,
          .ff_nba_mode = true,
          .code_cov =
              c->impl->owner_kernel_ != nullptr ? c->impl->owner_kernel_->code_cov_ : nullptr,
          .log = c->impl->parallel_logs[w],
      };
      for (ProcessId pid : c->impl->parallel_per_part[w]) {
        const ir::SimProcess& proc = c->design->processes[pid.Index()];
        const auto& ew = std::get<ir::EventWaitIrStmt>(proc.body->node);
        pctx.pid = pid;
        pctx.locals = &c->impl->procs[pid.Index()].locals;
        pctx.local_metas = &proc.locals;
        pctx.loop_iters = 0;
        pctx.func_returned = false;
        pctx.loop_broke = false;
        pctx.loop_continued = false;
        pctx.xprop_mode = c->impl->ActiveXPropMode(pid);
        const bool fp_elig = pid.Index() < c->impl->plan.two_state_cone_eligible.size() &&
                             c->impl->plan.two_state_cone_eligible[pid.Index()];
        if (!TryEvalTwoStateFastPathProcess(pctx, proc, c->impl->layout_cert, fp_elig)) {
          EvalPureStmt(pctx, *ew.body);
        }
        if (pctx.log.worker_error.has_value()) {
          break;
        }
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
  FlushParallelCoverageAndBranches(active_workers, /*k_way_merge_branches=*/false);

  // Workers processed contiguous chunks of `ff_wave`, so concatenating p=0..active-1
  // preserves the exact wave execution order of NBA writes!
  for (uint32_t p = 0; p < active_workers; ++p) {
    for (auto& w : parallel_logs[p].nba_sig_writes) {
      nba_signal_queue.push_back(NbaSignalWrite{
          .sig = w.sig,
          .slice_lsb = w.slice_lsb,
          .slice_width = w.slice_width,
          .value = std::move(w.value),
          .driver = w.proc,
      });
    }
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

  // Re-arm each pure `always_ff` process on its static `EventWaitIrStmt` sensitivity list.
  for (ProcessId pid : ff_wave) {
    const ir::SimProcess& proc = design.processes[pid.Index()];
    const auto& ew = std::get<ir::EventWaitIrStmt>(proc.body->node);
    ProcRuntime& pr = procs[pid.Index()];
    BlockProcess(pid, ProcWaitKind::kEvent);
    pr.pending_ambiguous_edge = false;
    pr.pending_definite_edge = false;
    if (pr.uses_static_edge_fanout) {
      pr.waiting_on_static_event = true;
    } else {
      for (const ir::Sensitivity& ev : ew.events) {
        RegisterDynamicWaiter(pid, ev.signal, ev.edge, ev.iff_expr.get());
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::sim
