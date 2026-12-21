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
  };

  struct SvaMonitorState {
    SvaMonitorState() = default;
    SvaMonitorState(const SvaMonitorState&) = delete;
    SvaMonitorState& operator=(const SvaMonitorState&) = delete;
    SvaMonitorState(SvaMonitorState&&) = default;
    SvaMonitorState& operator=(SvaMonitorState&&) = default;

    uint32_t cycle = 0;
    SvaControlState ctl;
    std::deque<StateBuffer>
        history;  ///< Preponed state snapshots at prior clock ticks (back = prev).
    std::vector<SvaPropAttempt> prop_attempts;
    std::vector<SvaMultiClkAttemptPtr> multiclk_attempts;
    std::vector<SvaSeqRuntimePtr> event_attempts;
    std::vector<ProcessId> event_waiters;
    std::optional<uint64_t> last_event_match_time;
  };

  struct QueuedSvaMatchCall {
    const ir::IrStmt* stmt = nullptr;
    std::vector<Logic4> locals;
  };

  std::vector<SvaMonitorState> sva_monitors;
  std::unordered_map<uint64_t, SvaControlState> imm_assert_ctl;
  std::unordered_map<std::string, SvaControlState> imm_assert_label_ctl;
  std::unordered_map<std::string, size_t> assertion_stats_index;
  std::vector<AssertionStats> assertion_stats;
  std::vector<std::vector<uint32_t>> sva_by_clock;
  std::vector<std::vector<uint32_t>> sva_by_async_abort;
  std::vector<uint32_t> pending_sva_ticks;
  std::vector<ir::SvaClockEvent> fired_sva_clocks;
  std::vector<QueuedSvaMatchCall> pending_sva_match_calls;
  const std::deque<StateBuffer>* active_sva_history_ = nullptr;
  std::unordered_map<uint64_t, std::deque<StateBuffer>> clock_sva_history;
  size_t sva_history_limit_ = 64u;
  std::vector<GatedPastSite> gated_past_sites;
  std::unordered_map<uint64_t, std::vector<size_t>> gated_past_by_clock;
  std::unordered_map<const ir::SysFuncIrExpr*, size_t> gated_past_by_node;
  std::vector<std::vector<ir::IrEdge>> tracked_sample_clocks;
  std::vector<uint64_t> pending_sample_clock_ticks;
  uint64_t assertions_passed = 0;
  uint64_t assertions_failed = 0;
  uint64_t assertions_vacuous = 0;
  uint64_t assertions_covered = 0;
  uint64_t assertions_disabled = 0;
  uint64_t assertions_killed = 0;
  std::vector<AssertionEvent> assertion_events;
};

}  // namespace svpp::sim::detail
