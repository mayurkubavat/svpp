// =============================================================================
// svpp_sim/src/kernel_parallel_commit.hpp — Disjoint Parallel Commit & Levelized
//                                           Combinational Execution Helpers
// =============================================================================

/// @file kernel_parallel_commit.hpp
/// @brief Internal helpers for data-race-free disjoint-partition parallel
///        `StateBuffer` commits and topological combinational levelization
///        included by `kernel_parallel.cpp`.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kernel_parallel_internal.hpp"
#include "svpp/sim/parallel_wave_pool.hpp"

namespace svpp::sim::detail {

/// @brief Packs a narrow (`<= 64`-bit) `StateBuffer::WordPair64` into a `Logic4`.
[[nodiscard]] inline Logic4 PackWordPair64ToLogic4(const StateBuffer::WordPair64& wp,
                                                   uint32_t width, bool is_signed) {
  if (width <= 32u) {
    return Logic4::FromWordPair(width, is_signed, static_cast<uint32_t>(wp.val),
                                static_cast<uint32_t>(wp.xz));
  }
  const std::array<uint32_t, 2> vw{static_cast<uint32_t>(wp.val),
                                   static_cast<uint32_t>(wp.val >> 32u)};
  const std::array<uint32_t, 2> xw{static_cast<uint32_t>(wp.xz),
                                   static_cast<uint32_t>(wp.xz >> 32u)};
  return Logic4::FromPlanesSpan(width, is_signed, vw, xw);
}

/// @brief Cache-line-isolated per-worker commit result buffer for disjoint parallel commits.
struct alignas(128) DisjointWorkerCommitLog {
  struct FanoutOnlyChange {
    ProcessId driver = ProcessId::Invalid();
    SignalId sig = SignalId::Invalid();
    uint32_t seq = 0u;
  };
  struct FullChange {
    ProcessId driver = ProcessId::Invalid();
    SignalId sig = SignalId::Invalid();
    uint32_t seq = 0u;
    Logic4 prev;
    Logic4 cur;
  };
  struct DeferredRef {
    ProcessId proc = ProcessId::Invalid();
    uint32_t seq = 0u;
    uint32_t index = 0u;
  };

  std::vector<FanoutOnlyChange> changed_fanout_only;
  std::vector<FullChange> changed_full;
  std::vector<DeferredRef> deferred_direct;
  std::vector<DeferredRef> deferred_narrow;

  void Clear() noexcept {
    changed_fanout_only.clear();
    changed_full.clear();
    deferred_direct.clear();
    deferred_narrow.clear();
  }
};

static_assert(alignof(DisjointWorkerCommitLog) == 128,
              "DisjointWorkerCommitLog must be 128-byte aligned to avoid false sharing");

/// @brief Thread-safe Phase-2 worker commit over strictly disjoint `StateBuffer` signal slots.
///
/// Preconditions (enforced by caller):
/// - All Phase-1 evaluation reads have completed at a synchronization barrier.
/// - Every active worker owns a distinct `PartitionPlan` bucket `b`.
/// - `plan.signal_disjoint_commit_safe[sig]` holds only for plain non-net, non-forced,
///   non-HVL signals whose parallel writers all belong to the same bucket.
/// - `!state.HasDirtyTracking()` and `!state.HasAnyActiveForce()` hold so `StateBuffer`
///   deposits mutate strictly disjoint per-signal `val_words_`/`xz_words_` slices.
struct DisjointCommitCtx {
  const ir::SimDesign* design = nullptr;
  StateBuffer* state = nullptr;
  const std::vector<bool>* disjoint_safe = nullptr;
  std::span<const uint8_t> signal_hook_flags;
  std::vector<SimWriteLog>* parallel_logs = nullptr;
  std::vector<NarrowWriteLog>* parallel_narrow_logs = nullptr;
  std::vector<DisjointWorkerCommitLog>* commit_logs = nullptr;
  bool phase_profile_enabled = false;
  uint8_t static_fanout_flag = 0u;
};

inline void ExecuteWorkerDisjointCommit(void* raw, uint32_t w) {
  auto* c = static_cast<DisjointCommitCtx*>(raw);
  const ir::SimDesign& design = *c->design;
  StateBuffer& state = *c->state;
  const std::vector<bool>& disjoint_safe = *c->disjoint_safe;
  const SimWriteLog& slog = (*c->parallel_logs)[w];
  const NarrowWriteLog* nlog =
      (w < c->parallel_narrow_logs->size()) ? &(*c->parallel_narrow_logs)[w] : nullptr;
  DisjointWorkerCommitLog& out = (*c->commit_logs)[w];
  out.Clear();

  const uint8_t fanout_bit = c->static_fanout_flag;
  const uint8_t non_fanout_mask = static_cast<uint8_t>(~fanout_bit);
  uint32_t seq = 0u;

  // Per-worker WAW guard: once any write to signal `S` is deferred to Phase 3, every subsequent
  // write to `S` in this worker must also be deferred so writes to `S` never split across phases.
  std::vector<uint32_t> deferred_sigs_small;
  std::unordered_set<uint32_t> deferred_sigs_large;
  auto is_sig_deferred = [&](uint32_t sig_raw) noexcept -> bool {
    if (!deferred_sigs_large.empty()) {
      return deferred_sigs_large.contains(sig_raw);
    }
    for (uint32_t s : deferred_sigs_small) {
      if (s == sig_raw) return true;
    }
    return false;
  };
  auto mark_sig_deferred = [&](uint32_t sig_raw) {
    if (!deferred_sigs_large.empty()) {
      deferred_sigs_large.insert(sig_raw);
      return;
    }
    for (uint32_t s : deferred_sigs_small) {
      if (s == sig_raw) return;
    }
    if (deferred_sigs_small.size() < 16u) {
      deferred_sigs_small.push_back(sig_raw);
    } else {
      deferred_sigs_large.reserve(32u);
      deferred_sigs_large.insert(deferred_sigs_small.begin(), deferred_sigs_small.end());
      deferred_sigs_large.insert(sig_raw);
      deferred_sigs_small.clear();
    }
  };

  for (uint32_t i = 0u; i < static_cast<uint32_t>(slog.direct_writes.size()); ++i) {
    const SimWriteLog::DirectWrite& dw = slog.direct_writes[i];
    if (!dw.sig.IsValid() || dw.sig.Index() >= design.signals.size() ||
        dw.sig.Index() >= disjoint_safe.size() || !disjoint_safe[dw.sig.Index()] ||
        is_sig_deferred(dw.sig.raw)) {
      if (dw.sig.IsValid()) {
        mark_sig_deferred(dw.sig.raw);
      }
      out.deferred_direct.push_back(
          DisjointWorkerCommitLog::DeferredRef{.proc = dw.proc, .seq = seq++, .index = i});
      continue;
    }
    const size_t sidx = dw.sig.Index();
    const ir::SimSignal& meta = design.signals[sidx];
    if (dw.slice_lsb.has_value()) {
      if (*dw.slice_lsb < 0 || dw.slice_width == 0u ||
          static_cast<uint64_t>(*dw.slice_lsb) + static_cast<uint64_t>(dw.slice_width) >
              static_cast<uint64_t>(meta.width)) {
        mark_sig_deferred(dw.sig.raw);
        out.deferred_direct.push_back(
            DisjointWorkerCommitLog::DeferredRef{.proc = dw.proc, .seq = seq++, .index = i});
        continue;
      }
      Logic4 slice_buf;
      const Logic4* slice_ptr = &dw.value;
      if (dw.value.Width() != dw.slice_width || dw.value.IsSigned()) {
        slice_buf = dw.value.Resize(dw.slice_width, /*is_signed=*/false);
        slice_ptr = &slice_buf;
      }
      Logic4 prev;
      Logic4 cur;
      const auto changed = state.DepositSliceWithChange(
          dw.sig, static_cast<uint32_t>(*dw.slice_lsb), dw.slice_width, *slice_ptr, prev, cur);
      if (!changed.has_value() || !*changed) {
        continue;
      }
      const uint8_t hflags = (sidx < c->signal_hook_flags.size()) ? c->signal_hook_flags[sidx]
                                                                  : static_cast<uint8_t>(0xFFu);
      if (!c->phase_profile_enabled && hflags == 0u) {
        continue;
      }
      if (!c->phase_profile_enabled && (hflags & non_fanout_mask) == 0u) {
        out.changed_fanout_only.push_back(DisjointWorkerCommitLog::FanoutOnlyChange{
            .driver = dw.proc, .sig = dw.sig, .seq = seq++});
      } else {
        out.changed_full.push_back(DisjointWorkerCommitLog::FullChange{
            .driver = dw.proc,
            .sig = dw.sig,
            .seq = seq++,
            .prev = std::move(prev),
            .cur = std::move(cur),
        });
      }
      continue;
    }

    const bool exact = (dw.value.Width() == meta.width && dw.value.IsSigned() == meta.is_signed &&
                        (meta.four_state || dw.value.IsKnown()));
    Logic4 sized_buf;
    const Logic4* val_ptr = &dw.value;
    if (!exact) {
      sized_buf = ResizeForPureAssign(dw.value, meta.width, meta.is_signed);
      if (!meta.four_state) {
        sized_buf = sized_buf.ToTwoState();
      }
      val_ptr = &sized_buf;
    }
    const uint8_t hflags = (sidx < c->signal_hook_flags.size()) ? c->signal_hook_flags[sidx]
                                                                : static_cast<uint8_t>(0xFFu);
    if (!c->phase_profile_enabled && (hflags & non_fanout_mask) == 0u) {
      const auto changed = state.Deposit(dw.sig, *val_ptr);
      if (changed.has_value() && *changed && (hflags & fanout_bit) != 0u) {
        out.changed_fanout_only.push_back(DisjointWorkerCommitLog::FanoutOnlyChange{
            .driver = dw.proc, .sig = dw.sig, .seq = seq++});
      }
      continue;
    }
    Logic4 prev;
    Logic4 cur;
    const auto changed = state.DepositWithChange(dw.sig, *val_ptr, prev, cur);
    if (!changed.has_value() || !*changed) {
      continue;
    }
    out.changed_full.push_back(DisjointWorkerCommitLog::FullChange{
        .driver = dw.proc,
        .sig = dw.sig,
        .seq = seq++,
        .prev = std::move(prev),
        .cur = std::move(cur),
    });
  }

  if (nlog != nullptr) {
    for (uint32_t i = 0u; i < static_cast<uint32_t>(nlog->narrow_blocking_writes.size()); ++i) {
      const NarrowWrite64& nw = nlog->narrow_blocking_writes[i];
      if (!nw.sig.IsValid() || nw.sig.Index() >= design.signals.size() ||
          nw.sig.Index() >= disjoint_safe.size() || !disjoint_safe[nw.sig.Index()] ||
          is_sig_deferred(nw.sig.raw)) {
        if (nw.sig.IsValid()) {
          mark_sig_deferred(nw.sig.raw);
        }
        out.deferred_narrow.push_back(
            DisjointWorkerCommitLog::DeferredRef{.proc = nw.driver, .seq = seq++, .index = i});
        continue;
      }
      const size_t sidx = nw.sig.Index();
      StateBuffer::WordPair64 prev_eff{};
      StateBuffer::WordPair64 new_eff{};
      if (!state.DepositNarrow64WithChange(nw.sig, nw.val, nw.xz, nw.slice_lsb, nw.slice_width,
                                           prev_eff, new_eff)) {
        continue;
      }
      const uint8_t hflags = (sidx < c->signal_hook_flags.size()) ? c->signal_hook_flags[sidx]
                                                                  : static_cast<uint8_t>(0xFFu);
      if (!c->phase_profile_enabled && hflags == 0u) {
        continue;
      }
      if (!c->phase_profile_enabled && (hflags & non_fanout_mask) == 0u) {
        out.changed_fanout_only.push_back(DisjointWorkerCommitLog::FanoutOnlyChange{
            .driver = nw.driver, .sig = nw.sig, .seq = seq++});
      } else {
        const ir::SimSignal& meta = design.signals[sidx];
        out.changed_full.push_back(DisjointWorkerCommitLog::FullChange{
            .driver = nw.driver,
            .sig = nw.sig,
            .seq = seq++,
            .prev = PackWordPair64ToLogic4(prev_eff, meta.width, meta.is_signed),
            .cur = PackWordPair64ToLogic4(new_eff, meta.width, meta.is_signed),
        });
      }
    }
  }
}

/// @brief Compact key used to replay coordinator-side commit notifications in strict ascending
///        `(ProcessId, worker, seq)` order whenever buckets overlap in `ProcessId` range or mix
///        deferred and disjoint commits.
struct DisjointReplayItem {
  enum class Kind : uint8_t {
    kFanoutOnly = 0u,
    kFullNotify = 1u,
    kDeferredDirect = 2u,
    kDeferredNarrow = 3u,
  };
  uint32_t proc_raw = 0u;
  uint32_t worker = 0u;
  uint32_t seq = 0u;
  uint32_t idx = 0u;
  Kind kind = Kind::kFanoutOnly;
};

/// @brief Coordinator-side Phase-3 merge of disjoint-committed signal changes and any deferred
///        non-disjoint/net/array writes in strict ascending `ProcessId` order.
template <typename ImplT>
inline void MergeDisjointCommitLogs(ImplT& impl, const ir::SimDesign& design, StateBuffer& state,
                                    std::vector<DisjointWorkerCommitLog>& commit_logs,
                                    uint32_t active_workers, bool strictly_pid_ordered) {
  const bool prev_comb_commit = impl.in_comb_wave_commit_;
  impl.in_comb_wave_commit_ = true;

  bool needs_general_replay = !strictly_pid_ordered;
  if (!needs_general_replay) {
    for (uint32_t w = 0u; w < active_workers; ++w) {
      const DisjointWorkerCommitLog& cl = commit_logs[w];
      if (!cl.changed_full.empty() || !cl.deferred_direct.empty() || !cl.deferred_narrow.empty()) {
        needs_general_replay = true;
        break;
      }
    }
  }

  if (!needs_general_replay) {
    for (uint32_t w = 0u; w < active_workers; ++w) {
      for (const auto& ev : commit_logs[w].changed_fanout_only) {
        const size_t sidx = ev.sig.Index();
        for (ProcessId pid : impl.static_fanout[sidx]) {
          if (pid != ev.driver) {
            impl.EnqueueActive(pid);
          }
        }
      }
    }
  } else {
    std::vector<DisjointReplayItem> items;
    for (uint32_t w = 0u; w < active_workers; ++w) {
      const DisjointWorkerCommitLog& cl = commit_logs[w];
      for (uint32_t i = 0u; i < static_cast<uint32_t>(cl.changed_fanout_only.size()); ++i) {
        const auto& ev = cl.changed_fanout_only[i];
        items.push_back(DisjointReplayItem{.proc_raw = ev.driver.raw,
                                           .worker = w,
                                           .seq = ev.seq,
                                           .idx = i,
                                           .kind = DisjointReplayItem::Kind::kFanoutOnly});
      }
      for (uint32_t i = 0u; i < static_cast<uint32_t>(cl.changed_full.size()); ++i) {
        const auto& ev = cl.changed_full[i];
        items.push_back(DisjointReplayItem{.proc_raw = ev.driver.raw,
                                           .worker = w,
                                           .seq = ev.seq,
                                           .idx = i,
                                           .kind = DisjointReplayItem::Kind::kFullNotify});
      }
      for (uint32_t i = 0u; i < static_cast<uint32_t>(cl.deferred_direct.size()); ++i) {
        const auto& dr = cl.deferred_direct[i];
        items.push_back(DisjointReplayItem{.proc_raw = dr.proc.raw,
                                           .worker = w,
                                           .seq = dr.seq,
                                           .idx = dr.index,
                                           .kind = DisjointReplayItem::Kind::kDeferredDirect});
      }
      for (uint32_t i = 0u; i < static_cast<uint32_t>(cl.deferred_narrow.size()); ++i) {
        const auto& dr = cl.deferred_narrow[i];
        items.push_back(DisjointReplayItem{.proc_raw = dr.proc.raw,
                                           .worker = w,
                                           .seq = dr.seq,
                                           .idx = dr.index,
                                           .kind = DisjointReplayItem::Kind::kDeferredNarrow});
      }
    }
    std::ranges::sort(items, [](const DisjointReplayItem& a, const DisjointReplayItem& b) {
      if (a.proc_raw != b.proc_raw) return a.proc_raw < b.proc_raw;
      if (a.worker != b.worker) return a.worker < b.worker;
      return a.seq < b.seq;
    });
    for (const DisjointReplayItem& it : items) {
      switch (it.kind) {
        case DisjointReplayItem::Kind::kFanoutOnly: {
          const auto& ev = commit_logs[it.worker].changed_fanout_only[it.idx];
          for (ProcessId pid : impl.static_fanout[ev.sig.Index()]) {
            if (pid != ev.driver) {
              impl.EnqueueActive(pid);
            }
          }
          break;
        }
        case DisjointReplayItem::Kind::kFullNotify: {
          const auto& ev = commit_logs[it.worker].changed_full[it.idx];
          impl.OnSignalChanged(ev.sig, ev.prev, ev.cur, ev.driver);
          break;
        }
        case DisjointReplayItem::Kind::kDeferredDirect:
          impl.CommitDirectLogWrite(design, state,
                                    impl.parallel_logs[it.worker].direct_writes[it.idx]);
          break;
        case DisjointReplayItem::Kind::kDeferredNarrow:
          impl.CommitNarrow64Write(
              design, state, impl.parallel_narrow_logs[it.worker].narrow_blocking_writes[it.idx]);
          break;
      }
    }
  }

  if (strictly_pid_ordered) {
    for (uint32_t w = 0u; w < active_workers; ++w) {
      for (const auto& nw : impl.parallel_logs[w].net_writes) {
        impl.CommitNetDriverWrite(design, state, nw.net, nw.driver, nw.value, nw.proc);
      }
    }
    for (uint32_t w = 0u; w < active_workers; ++w) {
      for (const auto& aw : impl.parallel_logs[w].array_writes) {
        impl.CommitArrayWrite(state, aw.arr, aw.linear_idx, aw.value, aw.slice_lsb, aw.slice_width);
      }
    }
  } else {
    struct IndexedRef {
      uint32_t proc_raw = 0u;
      uint32_t worker = 0u;
      uint32_t idx = 0u;
    };
    std::vector<IndexedRef> net_refs;
    std::vector<IndexedRef> arr_refs;
    for (uint32_t w = 0u; w < active_workers; ++w) {
      const auto& nws = impl.parallel_logs[w].net_writes;
      for (uint32_t i = 0u; i < static_cast<uint32_t>(nws.size()); ++i) {
        net_refs.push_back(IndexedRef{.proc_raw = nws[i].proc.raw, .worker = w, .idx = i});
      }
      const auto& aws = impl.parallel_logs[w].array_writes;
      for (uint32_t i = 0u; i < static_cast<uint32_t>(aws.size()); ++i) {
        arr_refs.push_back(IndexedRef{.proc_raw = aws[i].proc.raw, .worker = w, .idx = i});
      }
    }
    auto by_pid = [](const IndexedRef& a, const IndexedRef& b) {
      if (a.proc_raw != b.proc_raw) return a.proc_raw < b.proc_raw;
      if (a.worker != b.worker) return a.worker < b.worker;
      return a.idx < b.idx;
    };
    if (!net_refs.empty()) {
      std::ranges::sort(net_refs, by_pid);
      for (const IndexedRef& r : net_refs) {
        const auto& nw = impl.parallel_logs[r.worker].net_writes[r.idx];
        impl.CommitNetDriverWrite(design, state, nw.net, nw.driver, nw.value, nw.proc);
      }
    }
    if (!arr_refs.empty()) {
      std::ranges::sort(arr_refs, by_pid);
      for (const IndexedRef& r : arr_refs) {
        const auto& aw = impl.parallel_logs[r.worker].array_writes[r.idx];
        impl.CommitArrayWrite(state, aw.arr, aw.linear_idx, aw.value, aw.slice_lsb, aw.slice_width);
      }
    }
  }

  impl.in_comb_wave_commit_ = prev_comb_commit;
}

/// @brief Returns true iff @p pid is currently ready and eligible to execute inside a levelized
///        pure combinational pass at level strictly greater than @p cur_level.
template <typename ImplT>
[[nodiscard]] inline bool IsEligibleDownstreamLevelComb(const ImplT& impl,
                                                        const ir::SimDesign& design, ProcessId pid,
                                                        uint32_t cur_level,
                                                        uint32_t& out_level) noexcept {
  if (!pid.IsValid() || pid.Index() >= design.processes.size() ||
      pid.Index() >= impl.plan.comb_level.size()) {
    return false;
  }
  const size_t idx = pid.Index();
  const uint32_t lvl = impl.plan.comb_level[idx];
  if (lvl == std::numeric_limits<uint32_t>::max() || lvl <= cur_level ||
      lvl > impl.plan.max_comb_level) {
    return false;
  }
  const ir::SimProcess& proc = design.processes[idx];
  const auto& pr = impl.procs[idx];
  if (pr.suspended || pr.IsTerminal() || pr.IsBlocked()) {
    return false;
  }
  if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
      proc.kind == ir::SimProcessKind::kGatePrimitive) {
    if (idx < impl.plan.parallel_eligible.size() && impl.plan.parallel_eligible[idx]) {
      out_level = lvl;
      return true;
    }
    return false;
  }
  if (proc.kind == ir::SimProcessKind::kAlwaysComb) {
    if (!impl.IsXPropEnabled(pid) && idx < impl.plan.parallel_comb_eligible.size() &&
        impl.plan.parallel_comb_eligible[idx] && pr.frames.empty()) {
      out_level = lvl;
      return true;
    }
    return false;
  }
  if (proc.kind == ir::SimProcessKind::kAlways) {
    using FrameKind = typename ImplT::ExecFrame::Kind;
    if (!impl.IsXPropEnabled(pid) && idx < impl.plan.parallel_level_comb.size() &&
        impl.plan.parallel_level_comb[idx] && pr.IsReady() && pr.frames.size() == 2u &&
        pr.frames[0].kind == FrameKind::kAlwaysLoop && pr.frames[1].kind == FrameKind::kStmt) {
      const ir::IrStmt* pbody = design.ProcessBody(proc);
      const auto* ew =
          (pbody != nullptr) ? std::get_if<ir::EventWaitIrStmt>(&pbody->node) : nullptr;
      if (ew != nullptr && pr.frames[1].stmt == ew->body.get()) {
        out_level = lvl;
        return true;
      }
    }
    return false;
  }
  return false;
}

/// @brief Assigns `comb_batch` into `impl.parallel_per_part[0..active_workers-1]` grouped by
///        `PartitionPlan::process_partition` so every active worker owns a strictly disjoint
///        partition bucket. Returns `(active_workers, strictly_pid_ordered)`.
template <typename ImplT>
[[nodiscard]] inline std::pair<uint32_t, bool> PartitionCombBatchByDisjointBucket(
    ImplT& impl, const std::vector<ProcessId>& comb_batch) {
  const uint32_t nparts = impl.plan.num_partitions;
  if (impl.parallel_per_part.size() < nparts) {
    impl.parallel_per_part.resize(nparts);
  }
  for (uint32_t p = 0u; p < nparts; ++p) {
    impl.parallel_per_part[p].clear();
    impl.parallel_logs[p].Clear();
    impl.parallel_narrow_logs[p].Clear();
  }
  for (ProcessId pid : comb_batch) {
    const uint32_t b = (pid.Index() < impl.plan.process_partition.size())
                           ? impl.plan.process_partition[pid.Index()]
                           : 0u;
    impl.parallel_per_part[b < nparts ? b : 0u].push_back(pid);
  }
  uint32_t active = 0u;
  for (uint32_t p = 0u; p < nparts; ++p) {
    if (impl.parallel_per_part[p].empty()) {
      continue;
    }
    if (active != p) {
      impl.parallel_per_part[active] = std::move(impl.parallel_per_part[p]);
      impl.parallel_per_part[p].clear();
    }
    ++active;
  }
  // Order non-empty buckets by ascending minimum ProcessId for optimal contiguous merge.
  if (active > 1u) {
    std::array<uint32_t, 64> perm{};
    const uint32_t kCap = std::min<uint32_t>(active, 64u);
    if (active <= 64u) {
      for (uint32_t i = 0u; i < kCap; ++i) perm[i] = i;
      std::sort(perm.begin(), perm.begin() + kCap, [&](uint32_t a, uint32_t b) {
        return impl.parallel_per_part[a].front().raw < impl.parallel_per_part[b].front().raw;
      });
      bool already_sorted = true;
      for (uint32_t i = 0u; i < kCap; ++i) {
        if (perm[i] != i) {
          already_sorted = false;
          break;
        }
      }
      if (!already_sorted) {
        std::vector<std::vector<ProcessId>> reordered(active);
        for (uint32_t i = 0u; i < active; ++i) {
          reordered[i] = std::move(impl.parallel_per_part[perm[i]]);
        }
        for (uint32_t i = 0u; i < active; ++i) {
          impl.parallel_per_part[i] = std::move(reordered[i]);
        }
      }
    }
  }
  bool strictly_pid_ordered = true;
  for (uint32_t w = 0u; w + 1u < active; ++w) {
    if (impl.parallel_per_part[w].back().raw >= impl.parallel_per_part[w + 1u].front().raw) {
      strictly_pid_ordered = false;
      break;
    }
  }
  return {active, strictly_pid_ordered};
}

/// @brief Partitions sorted `comb_batch` into contiguous cost-weighted prefix-sum slices across
///        `impl.parallel_per_part[0..active_workers-1]` for the sequential-merge fallback path.
template <typename ImplT>
[[nodiscard]] inline uint32_t PartitionCombBatchContiguous(
    ImplT& impl, const std::vector<ProcessId>& comb_batch, uint64_t total_cost) {
  const uint32_t nparts = impl.plan.num_partitions;
  if (impl.parallel_per_part.size() < nparts) {
    impl.parallel_per_part.resize(nparts);
  }
  for (uint32_t p = 0u; p < nparts; ++p) {
    impl.parallel_per_part[p].clear();
    impl.parallel_logs[p].Clear();
    impl.parallel_narrow_logs[p].Clear();
  }
  const uint32_t max_workers = std::min<uint32_t>(nparts, static_cast<uint32_t>(comb_batch.size()));
  uint32_t active_workers = 0u;
  size_t cursor = 0u;
  uint64_t prefix_cost = 0u;
  for (uint32_t w = 0u; w < max_workers && cursor < comb_batch.size(); ++w) {
    if (w + 1u == max_workers) {
      impl.parallel_per_part[active_workers].assign(
          comb_batch.begin() + static_cast<ptrdiff_t>(cursor), comb_batch.end());
      ++active_workers;
      break;
    }
    const uint64_t target_prefix =
        (total_cost * static_cast<uint64_t>(w + 1u)) / static_cast<uint64_t>(max_workers);
    const size_t start = cursor;
    while (cursor < comb_batch.size()) {
      const uint64_t next_cost = impl.plan.process_cost[comb_batch[cursor].Index()];
      if (cursor > start && prefix_cost + next_cost > target_prefix &&
          (prefix_cost + next_cost - target_prefix) > (target_prefix - prefix_cost)) {
        break;
      }
      prefix_cost += next_cost;
      ++cursor;
      if (prefix_cost >= target_prefix) {
        break;
      }
    }
    impl.parallel_per_part[active_workers].assign(
        comb_batch.begin() + static_cast<ptrdiff_t>(start),
        comb_batch.begin() + static_cast<ptrdiff_t>(cursor));
    ++active_workers;
  }
  return active_workers;
}

/// @brief Evaluates levelized combinational cones in strict topological order `0..max_comb_level`
///        within a single Active-phase pass whenever downstream fanout stays strictly within
///        higher acyclic combinational levels with zero side-effect wakeups.
template <typename ImplT, typename RunPassFn>
[[nodiscard]] inline Status RunLevelizedCombPasses(ImplT& impl, const ir::SimDesign& design,
                                                   const StateBuffer& state,
                                                   std::vector<ProcessId>& initial_batch,
                                                   RunPassFn&& run_pass) {
  constexpr uint32_t kUnlevelized = std::numeric_limits<uint32_t>::max();
  const uint32_t max_plan_lvl = impl.plan.max_comb_level;
  uint32_t min_lvl = kUnlevelized;
  uint32_t max_lvl = 0u;
  for (ProcessId pid : initial_batch) {
    const uint32_t lvl = (pid.Index() < impl.plan.comb_level.size())
                             ? impl.plan.comb_level[pid.Index()]
                             : kUnlevelized;
    if (lvl != kUnlevelized && lvl <= max_plan_lvl) {
      min_lvl = std::min(min_lvl, lvl);
      max_lvl = std::max(max_lvl, lvl);
    }
  }
  if (min_lvl == kUnlevelized) {
    return run_pass(initial_batch);
  }

  std::vector<std::vector<ProcessId>> level_buckets(static_cast<size_t>(max_plan_lvl) + 1u);
  std::vector<ProcessId> unlevelized;
  struct QueuedActiveGuard {
    ImplT& impl_ref;
    std::vector<std::vector<ProcessId>>& buckets;
    std::vector<ProcessId>& tail;
    ~QueuedActiveGuard() noexcept {
      for (auto& b : buckets) {
        for (ProcessId p : b) {
          if (p.Index() < impl_ref.procs.size()) {
            impl_ref.procs[p.Index()].queued_active = false;
          }
        }
      }
      for (ProcessId p : tail) {
        if (p.Index() < impl_ref.procs.size()) {
          impl_ref.procs[p.Index()].queued_active = false;
        }
      }
    }
  } guard{impl, level_buckets, unlevelized};

  for (ProcessId pid : initial_batch) {
    const uint32_t lvl = (pid.Index() < impl.plan.comb_level.size())
                             ? impl.plan.comb_level[pid.Index()]
                             : kUnlevelized;
    if (lvl != kUnlevelized && lvl <= max_plan_lvl) {
      level_buckets[lvl].push_back(pid);
    } else {
      unlevelized.push_back(pid);
    }
    impl.procs[pid.Index()].queued_active = true;
  }

  auto requeue_remaining = [&](uint32_t start_lvl) {
    for (uint32_t k = start_lvl; k <= max_lvl; ++k) {
      for (ProcessId p : level_buckets[k]) {
        impl.procs[p.Index()].queued_active = false;
        impl.EnqueueActive(p);
      }
      level_buckets[k].clear();
    }
    for (ProcessId p : unlevelized) {
      impl.procs[p.Index()].queued_active = false;
      impl.EnqueueActive(p);
    }
    unlevelized.clear();
  };

  for (uint32_t lvl = min_lvl; lvl <= max_lvl; ++lvl) {
    if (level_buckets[lvl].empty()) {
      continue;
    }
    std::vector<ProcessId> cur_batch = std::move(level_buckets[lvl]);
    level_buckets[lvl].clear();
    for (ProcessId pid : cur_batch) {
      impl.procs[pid.Index()].queued_active = false;
    }
    SVPP_RETURN_IF_ERROR(run_pass(cur_batch));
    if (impl.runtime_error.has_value() || impl.ShouldHaltExecution()) {
      return OkStatus();
    }
    if (impl.pending_stop.has_value()) {
      requeue_remaining(lvl + 1u);
      return OkStatus();
    }
    const bool side_effect_woken =
        !impl.pending_ff_batches_.empty() || !impl.reactive_queue.empty() ||
        !impl.dirty_cond_waiters_.empty() || !impl.pending_sva_ticks.empty() ||
        !impl.pending_cov_samples.empty() || !impl.pending_clocking_event_waiters.empty() ||
        !impl.pending_clocking_zero_samples.empty() || state.HasAnyActiveForce() ||
        !impl.proc_assigns.empty();
    if (side_effect_woken) {
      requeue_remaining(lvl + 1u);
      return OkStatus();
    }
    if (!impl.active_queue.empty()) {
      bool all_eligible = true;
      for (ProcessId q : impl.active_queue) {
        uint32_t qlvl = 0u;
        if (!IsEligibleDownstreamLevelComb(impl, design, q, lvl, qlvl)) {
          all_eligible = false;
          break;
        }
      }
      if (all_eligible) {
        while (!impl.active_queue.empty()) {
          const ProcessId q = impl.active_queue.front();
          impl.active_queue.pop_front();
          const uint32_t qlvl = impl.plan.comb_level[q.Index()];
          level_buckets[qlvl].push_back(q);
          max_lvl = std::max(max_lvl, qlvl);
        }
      } else {
        requeue_remaining(lvl + 1u);
        return OkStatus();
      }
    }
  }

  if (!unlevelized.empty()) {
    std::vector<ProcessId> tail = std::move(unlevelized);
    unlevelized.clear();
    for (ProcessId pid : tail) {
      impl.procs[pid.Index()].queued_active = false;
    }
    SVPP_RETURN_IF_ERROR(run_pass(tail));
  }
  return OkStatus();
}

/// @brief Executes Phase-2 disjoint parallel `StateBuffer` commits across @p active_workers and
///        replays coordinator-side notifications and deferred writes in deterministic `ProcessId`
///        order. Falls back cleanly to sequential ascending-`ProcessId` commit whenever any
///        written signal in this batch has a non-fanout hook (e.g. `iff`-guarded edge waiter,
///        async SVA abort, clocking, or dynamic waiter) that could read live `StateBuffer`.
template <typename ImplT>
inline void RunDisjointParallelCommit(ImplT& impl, const ir::SimDesign& design, StateBuffer& state,
                                      uint32_t active_workers, bool strictly_pid_ordered) {
  const uint8_t non_fanout_mask = static_cast<uint8_t>(~ImplT::kHookStaticFanout);
  const auto& hflags = impl.signal_hook_flags_;
  size_t total_sig_writes = 0u;
  bool any_non_fanout_hook = false;
  for (uint32_t w = 0u; w < active_workers; ++w) {
    const SimWriteLog& slog = impl.parallel_logs[w];
    total_sig_writes += slog.direct_writes.size();
    for (const auto& dw : slog.direct_writes) {
      if (dw.sig.IsValid() &&
          (dw.sig.Index() >= hflags.size() || (hflags[dw.sig.Index()] & non_fanout_mask) != 0u)) {
        any_non_fanout_hook = true;
        break;
      }
    }
    if (!any_non_fanout_hook && w < impl.parallel_narrow_logs.size()) {
      const auto& nws = impl.parallel_narrow_logs[w].narrow_blocking_writes;
      total_sig_writes += nws.size();
      for (const auto& nw : nws) {
        if (nw.sig.IsValid() &&
            (nw.sig.Index() >= hflags.size() || (hflags[nw.sig.Index()] & non_fanout_mask) != 0u)) {
          any_non_fanout_hook = true;
          break;
        }
      }
    } else if (w < impl.parallel_narrow_logs.size()) {
      total_sig_writes += impl.parallel_narrow_logs[w].narrow_blocking_writes.size();
    }
    if (!any_non_fanout_hook) {
      for (const auto& nw : slog.net_writes) {
        if (nw.net.IsValid() && nw.net.Index() < design.nets.size()) {
          const SignalId nsig = design.nets[nw.net.Index()].signal;
          if (nsig.IsValid() &&
              (nsig.Index() >= hflags.size() || (hflags[nsig.Index()] & non_fanout_mask) != 0u)) {
            any_non_fanout_hook = true;
            break;
          }
        }
      }
      if (!slog.array_writes.empty() && !impl.expr_waiters_by_arr_.empty()) {
        any_non_fanout_hook = true;
      }
    }
  }

  if (any_non_fanout_hook) {
    if (strictly_pid_ordered) {
      impl.CommitMergedCombLogs(design, state, active_workers);
      return;
    }
    thread_local std::vector<DisjointWorkerCommitLog> seq_logs;
    if (seq_logs.size() < active_workers) {
      seq_logs.resize(active_workers);
    }
    for (uint32_t w = 0u; w < active_workers; ++w) {
      seq_logs[w].Clear();
      uint32_t seq = 0u;
      const auto& dws = impl.parallel_logs[w].direct_writes;
      for (uint32_t i = 0u; i < static_cast<uint32_t>(dws.size()); ++i) {
        seq_logs[w].deferred_direct.push_back(
            DisjointWorkerCommitLog::DeferredRef{.proc = dws[i].proc, .seq = seq++, .index = i});
      }
      if (w < impl.parallel_narrow_logs.size()) {
        const auto& nws = impl.parallel_narrow_logs[w].narrow_blocking_writes;
        for (uint32_t i = 0u; i < static_cast<uint32_t>(nws.size()); ++i) {
          seq_logs[w].deferred_narrow.push_back(DisjointWorkerCommitLog::DeferredRef{
              .proc = nws[i].driver, .seq = seq++, .index = i});
        }
      }
    }
    MergeDisjointCommitLogs(impl, design, state, seq_logs, active_workers, false);
    return;
  }

  thread_local std::vector<DisjointWorkerCommitLog> commit_logs;
  if (commit_logs.size() < active_workers) {
    commit_logs.resize(active_workers);
  }
  if (total_sig_writes > 0u) {
    DisjointCommitCtx cctx{
        .design = &design,
        .state = &state,
        .disjoint_safe = &impl.plan.signal_disjoint_commit_safe,
        .signal_hook_flags = impl.signal_hook_flags_,
        .parallel_logs = &impl.parallel_logs,
        .parallel_narrow_logs = &impl.parallel_narrow_logs,
        .commit_logs = &commit_logs,
        .phase_profile_enabled = impl.phase_profile_enabled_,
        .static_fanout_flag = ImplT::kHookStaticFanout,
    };
    if (impl.wave_pool != nullptr &&
        total_sig_writes >= static_cast<size_t>(active_workers) * 2u) {
      impl.wave_pool->Dispatch(ExecuteWorkerDisjointCommit, &cctx, active_workers);
    } else {
      for (uint32_t w = 0u; w < active_workers; ++w) {
        ExecuteWorkerDisjointCommit(&cctx, w);
      }
    }
  } else {
    for (uint32_t w = 0u; w < active_workers; ++w) {
      commit_logs[w].Clear();
    }
  }
  MergeDisjointCommitLogs(impl, design, state, commit_logs, active_workers, strictly_pid_ordered);
}

}  // namespace svpp::sim::detail
