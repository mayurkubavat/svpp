// =============================================================================
// kernel_sva_state.hpp — Internal IEEE 1800-2023 §16 SVA Runtime State
// =============================================================================

/// @file kernel_sva_state.hpp
/// @brief Internal runtime state structures for IEEE 1800-2023 §16 concurrent
///        and immediate assertions, sampled-value history rings, multi-clock
///        attempts, and `$assertcontrol` masks composed into `Kernel::Impl`.

#pragma once

#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/sim/kernel.hpp"

namespace svpp::sim::detail {

struct SvaSeqRuntimeState;
struct SvaSeqStateDeleter {
  void operator()(SvaSeqRuntimeState* p) const noexcept;
};
using SvaSeqRuntimePtr = std::unique_ptr<SvaSeqRuntimeState, SvaSeqStateDeleter>;

struct SvaSeqStepResult {
  std::vector<std::vector<Logic4>> matches;
  bool alive = false;
};

enum class SvaPropEvalStatus : uint8_t;

struct SvaPropRuntimeState;
struct SvaPropStateDeleter {
  void operator()(SvaPropRuntimeState* p) const noexcept;
};
using SvaPropRuntimePtr = std::unique_ptr<SvaPropRuntimeState, SvaPropStateDeleter>;

struct SvaMultiClkAttempt;
struct SvaMultiClkAttemptDeleter {
  void operator()(SvaMultiClkAttempt* p) const noexcept;
};
using SvaMultiClkAttemptPtr = std::unique_ptr<SvaMultiClkAttempt, SvaMultiClkAttemptDeleter>;

/// Collects all local `Logic4` vectors live inside an active SVA sequence,
/// property, or multi-clock attempt tree so mark-and-sweep GC traces handles
/// stored in SVA local variables.
void CollectSvaSeqLocalsForGc(const SvaSeqRuntimeState* seq,
                              std::vector<const std::vector<Logic4>*>& out);
void CollectSvaPropLocalsForGc(const SvaPropRuntimeState* prop,
                               std::vector<const std::vector<Logic4>*>& out);
void CollectSvaMultiClkLocalsForGc(const SvaMultiClkAttempt* att,
                                   std::vector<const std::vector<Logic4>*>& out);

struct GatedPastSite {
  const ir::SysFuncIrExpr* node = nullptr;
  uint64_t clock_key = 0;
  size_t max_depth = 64u;
  std::deque<Logic4> values;
};

/// Sparse historical snapshot captured at sampled clock ticks (and at `t = 0`)
/// for `$past`/`$rose`/`$fell`/`$stable`/`$changed` evaluation.
struct SvaSampledSnapshot {
  std::vector<Logic4> signal_vals;  ///< Flat values indexed by `sva_tracked_sig_to_slot_`.
  std::unordered_map<uint32_t, std::vector<Logic4>> arrays;
  std::shared_ptr<const StateBuffer> fallback_full;
};

using SvaHistoryRing = std::deque<std::shared_ptr<const SvaSampledSnapshot>>;

/// Static fast-path shape classification for a single-clock concurrent SVA monitor.
enum class SvaFastKind : uint8_t {
  kNone = 0,            ///< General SVA engine (multi-cycle, local vars, `$past`, etc.).
  kBoolProp,            ///< Single-cycle `kSequence(kBool)` property.
  kOverlapBoolImpl,     ///< Single-cycle `kBool |-> kSequence(kBool)` implication.
  kNonOverlapBoolImpl,  ///< 1-cycle-deferred `kBool |=> kSequence(kBool)` (weak RHS).
};

/// Precomputed static fast-path metadata for one `ir::SimConcurrentAssert`.
struct SvaFastMeta {
  SvaFastKind kind = SvaFastKind::kNone;
  bool disable_fast = false;         ///< `disable_iff` is non-null and `IsFast4PureExpr`.
  bool disable_sva_fast = false;     ///< `disable_iff` is non-null and certified by SVA fast expr.
  bool pass_action_mutates = false;  ///< `pass_stmt` may mutate live state or assertion control.
  bool fail_action_mutates = false;  ///< `fail_stmt` may mutate live state or assertion control.
  bool uses_sva_ext_expr = false;    ///< True when any expr uses the extended SVA fast evaluator.
  bool uses_history = false;         ///< True when any expr reads previous-cycle SVA history.
  uint8_t disable_pred_kind = 0u;    ///< Cached `DisablePredKind` for single-signal reset batching.
  SignalId disable_sig = SignalId::Invalid();  ///< Cached reset signal for `disable_pred_kind`.
  uint64_t clock_key = 0u;           ///< Packed `(clock_sig, clock_edge)` key for history lookup.
  const ir::IrExpr* disable_expr = nullptr;
  const ir::IrExpr* ante_expr = nullptr;    ///< Boolean expression (sole expr for `kBoolProp`).
  const ir::IrExpr* conseq_expr = nullptr;  ///< Consequent boolean expression (`|->`/`|=>`).

  [[nodiscard]] bool Eligible() const noexcept { return kind != SvaFastKind::kNone; }
};

/// Compact 16-byte staged outcome written by a read-only parallel SVA worker for
/// one tick slot and committed deterministically on the coordinator thread.
struct alignas(16) StagedSvaOutcome {
  enum class FreshOutcome : uint8_t {
    kNone = 0,
    kPass,
    kFail,
    kVacuousPass,
    kSpawnPendingNonOverlap,
  };

  uint32_t pending_start_cycle = 0;
  FreshOutcome fresh = FreshOutcome::kNone;
  bool evaluated = false;
  bool disabled = false;
  bool disabled_aborted_pending = false;
  bool resolved_pending = false;
  bool pending_passed = false;
};
static_assert(sizeof(StagedSvaOutcome) == 16,
              "StagedSvaOutcome must be 16 bytes so 8 slots align to a 128B cache line");

/// SVA monitor, attempt, sampled-history, and assertion statistics state
/// composed directly into `Kernel::Impl`.
struct SvaRuntimeState {
  struct SvaControlState {
    bool locked = false;
    bool enabled = true;
    bool pass_nonvacuous_enabled = true;
    bool pass_vacuous_enabled = true;
    bool fail_enabled = true;
  };

  struct SvaPropAttempt {
    uint32_t start_cycle = 0;
    uint64_t start_time = 0;
    ProcessId expect_waiter = ProcessId::Invalid();
    const ir::IrStmt* expect_stmt = nullptr;
    std::optional<uint64_t> skip_tick_time;
    SvaPropRuntimePtr root;
    bool is_fast_nonoverlap = false;
  };

  struct SvaMonitorState {
    SvaMonitorState() = default;
    SvaMonitorState(const SvaMonitorState&) = delete;
    SvaMonitorState& operator=(const SvaMonitorState&) = delete;
    SvaMonitorState(SvaMonitorState&&) = default;
    SvaMonitorState& operator=(SvaMonitorState&&) = default;

    uint32_t cycle = 0;
    size_t stats_idx = std::numeric_limits<size_t>::max();
    SvaControlState ctl;
    std::vector<SvaPropAttempt> prop_attempts;
    std::vector<SvaMultiClkAttemptPtr> multiclk_attempts;
    std::vector<SvaSeqRuntimePtr> event_attempts;
    std::vector<ProcessId> event_waiters;
    std::optional<uint64_t> last_event_match_time;
  };

  struct QueuedSvaMatchCall {
    const ir::IrStmt* stmt = nullptr;
    std::vector<Logic4> locals;
    ScopeId scope = ScopeId::Invalid();
    std::string_view scope_path;
  };

  std::vector<SvaMonitorState> sva_monitors;
  std::unordered_map<uint64_t, SvaControlState> imm_assert_ctl;
  std::unordered_map<std::string, SvaControlState> imm_assert_label_ctl;
  std::unordered_map<std::string, size_t> assertion_stats_index;
  std::vector<AssertionStats> assertion_stats;
  struct SvaClockBuckets {
    std::vector<uint32_t> posedge;
    std::vector<uint32_t> negedge;
    std::vector<std::pair<uint32_t, ir::IrEdge>> other;

    [[nodiscard]] bool Empty() const noexcept {
      return posedge.empty() && negedge.empty() && other.empty();
    }
  };

  std::vector<SvaClockBuckets> sva_by_clock;
  std::vector<std::vector<uint32_t>> sva_by_async_abort;
  std::vector<std::vector<uint32_t>> sva_by_async_abort_array;
  std::vector<uint32_t> pending_sva_ticks;
  std::vector<uint8_t> pending_sva_tick_queued_;
  std::vector<uint8_t> sva_fast_slot_eligible_;
  std::vector<StagedSvaOutcome> sva_staged_outcomes_;
  std::vector<ir::SvaClockEvent> fired_sva_clocks;
  std::vector<uint32_t> fired_sva_clock_gen_;
  std::vector<uint8_t> fired_sva_clock_mask_;
  uint32_t fired_sva_clock_cur_gen_ = 1u;
  std::vector<QueuedSvaMatchCall> pending_sva_match_calls;
  const SvaHistoryRing* active_sva_history_ = nullptr;
  const SvaSampledSnapshot* sva_read_overlay_ = nullptr;
  size_t sva_history_shift_ = 0;
  std::shared_ptr<const SvaSampledSnapshot> sva_initial_snapshot;
  std::unordered_map<uint64_t, SvaHistoryRing> clock_sva_history;
  std::unordered_map<uint64_t, size_t> clock_history_depth_;
  bool needs_sampled_history_ = false;
  bool in_sampled_func_ = false;
  bool sva_history_needs_full_signals_ = false;
  bool sva_history_needs_full_arrays_ = false;
  bool trace_vacuous_asserts_ = false;
  std::vector<SignalId> sva_history_signals_;
  std::unordered_map<uint32_t, uint32_t> sva_tracked_sig_to_slot_;
  std::vector<ArrayId> sva_history_arrays_;

  void QueuePendingSvaTick(uint32_t aid) {
    if (aid >= pending_sva_tick_queued_.size()) {
      pending_sva_tick_queued_.resize(static_cast<size_t>(aid) + 1u, 0u);
    }
    if (pending_sva_tick_queued_[aid] == 0u) {
      pending_sva_tick_queued_[aid] = 1u;
      pending_sva_ticks.push_back(aid);
    }
  }

  [[nodiscard]] bool IsSvaTickPending(uint32_t aid) const noexcept {
    return aid < pending_sva_tick_queued_.size() && pending_sva_tick_queued_[aid] != 0u;
  }

  void ClearPendingSvaTicks() noexcept {
    for (uint32_t aid : pending_sva_ticks) {
      if (aid < pending_sva_tick_queued_.size()) {
        pending_sva_tick_queued_[aid] = 0u;
      }
    }
    pending_sva_ticks.clear();
  }

  void ClearFiredSvaClocks() noexcept {
    fired_sva_clocks.clear();
    if (++fired_sva_clock_cur_gen_ == 0u) {
      std::fill(fired_sva_clock_gen_.begin(), fired_sva_clock_gen_.end(), 0u);
      fired_sva_clock_cur_gen_ = 1u;
    }
  }

  void RecordFiredSvaClock(SignalId sig, ir::IrEdge edge) {
    if (!sig.IsValid()) {
      return;
    }
    if (fired_sva_clocks.empty()) {
      if (++fired_sva_clock_cur_gen_ == 0u) {
        std::fill(fired_sva_clock_gen_.begin(), fired_sva_clock_gen_.end(), 0u);
        fired_sva_clock_cur_gen_ = 1u;
      }
    }
    const size_t sidx = sig.Index();
    if (sidx >= fired_sva_clock_gen_.size()) {
      fired_sva_clock_gen_.resize(sidx + 1u, 0u);
      fired_sva_clock_mask_.resize(sidx + 1u, 0u);
    }
    const auto bit = static_cast<uint8_t>(1u << (static_cast<uint8_t>(edge) & 7u));
    if (fired_sva_clock_gen_[sidx] != fired_sva_clock_cur_gen_) {
      fired_sva_clock_gen_[sidx] = fired_sva_clock_cur_gen_;
      fired_sva_clock_mask_[sidx] = bit;
      fired_sva_clocks.push_back(ir::SvaClockEvent{.sig = sig, .edge = edge});
    } else if ((fired_sva_clock_mask_[sidx] & bit) == 0u) {
      fired_sva_clock_mask_[sidx] |= bit;
      fired_sva_clocks.push_back(ir::SvaClockEvent{.sig = sig, .edge = edge});
    }
  }

  [[nodiscard]] bool HasFiredSvaClock(const ir::SvaClockEvent& clk) const noexcept {
    if (!clk.IsValid() || fired_sva_clocks.empty()) {
      return false;
    }
    const size_t sidx = clk.sig.Index();
    if (sidx >= fired_sva_clock_gen_.size() ||
        fired_sva_clock_gen_[sidx] != fired_sva_clock_cur_gen_) {
      return false;
    }
    const auto bit = static_cast<uint8_t>(1u << (static_cast<uint8_t>(clk.edge) & 7u));
    return (fired_sva_clock_mask_[sidx] & bit) != 0u;
  }
  std::vector<GatedPastSite> gated_past_sites;
  std::unordered_map<uint64_t, std::vector<size_t>> gated_past_by_clock;
  std::unordered_map<const ir::SysFuncIrExpr*, size_t> gated_past_by_node;
  std::vector<std::vector<ir::IrEdge>> tracked_sample_clocks;
  std::vector<uint64_t> pending_sample_clock_ticks;
  std::vector<uint32_t> pending_sample_clock_gen_;
  std::vector<uint8_t> pending_sample_clock_mask_;
  uint32_t pending_sample_clock_cur_gen_ = 1u;

  void ClearPendingSampleClockTicks() noexcept {
    pending_sample_clock_ticks.clear();
    if (++pending_sample_clock_cur_gen_ == 0u) {
      std::fill(pending_sample_clock_gen_.begin(), pending_sample_clock_gen_.end(), 0u);
      pending_sample_clock_cur_gen_ = 1u;
    }
  }

  void RecordPendingSampleClockTick(SignalId sig, ir::IrEdge edge, uint64_t key) {
    if (!sig.IsValid()) {
      return;
    }
    if (pending_sample_clock_ticks.empty()) {
      if (++pending_sample_clock_cur_gen_ == 0u) {
        std::fill(pending_sample_clock_gen_.begin(), pending_sample_clock_gen_.end(), 0u);
        pending_sample_clock_cur_gen_ = 1u;
      }
    }
    const size_t sidx = sig.Index();
    if (sidx >= pending_sample_clock_gen_.size()) {
      pending_sample_clock_gen_.resize(sidx + 1u, 0u);
      pending_sample_clock_mask_.resize(sidx + 1u, 0u);
    }
    const auto bit = static_cast<uint8_t>(1u << (static_cast<uint8_t>(edge) & 7u));
    if (pending_sample_clock_gen_[sidx] != pending_sample_clock_cur_gen_) {
      pending_sample_clock_gen_[sidx] = pending_sample_clock_cur_gen_;
      pending_sample_clock_mask_[sidx] = bit;
      pending_sample_clock_ticks.push_back(key);
    } else if ((pending_sample_clock_mask_[sidx] & bit) == 0u) {
      pending_sample_clock_mask_[sidx] |= bit;
      pending_sample_clock_ticks.push_back(key);
    }
  }

  uint64_t assertions_passed = 0;
  uint64_t assertions_failed = 0;
  uint64_t assertions_failed_unhandled = 0;
  uint64_t assertions_vacuous = 0;
  uint64_t assertions_covered = 0;
  uint64_t assertions_disabled = 0;
  uint64_t assertions_killed = 0;
  uint64_t max_nonfail_assertion_events_ = 65536u;
  size_t retained_nonfail_assertion_events_ = 0u;
  uint64_t dropped_nonfail_assertion_events_ = 0u;
  std::vector<AssertionEvent> assertion_events;

  [[nodiscard]] bool CanRetainNonFailAssertionEvent() const noexcept {
    return max_nonfail_assertion_events_ == 0u ||
           static_cast<uint64_t>(retained_nonfail_assertion_events_) <
               max_nonfail_assertion_events_;
  }

  void PushAssertionEventBounded(AssertionEvent ev) {
    if (ev.outcome != AssertionOutcome::kFail) {
      if (!CanRetainNonFailAssertionEvent()) {
        ++dropped_nonfail_assertion_events_;
        return;
      }
      ++retained_nonfail_assertion_events_;
    }
    assertion_events.push_back(std::move(ev));
  }
};

}  // namespace svpp::sim::detail
