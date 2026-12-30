// =============================================================================
// kernel_clocking_state.hpp — Internal IEEE 1800-2023 §14 Clocking State
// =============================================================================

/// @file kernel_clocking_state.hpp
/// @brief Internal runtime state for IEEE 1800-2023 §14 clocking blocks:
///        positive input-skew signal history, sampled var caches, zero-skew
///        Observed-region refresh queues, and pending `##N` cycle drives.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim::detail {

/// Clocking block sampling and cycle-delay drive state composed into `Kernel::Impl`.
struct ClockingRuntimeState {
  /// Pre-clipped bit slice for skewed or cycle-delayed clocking drives.
  struct ClockingSlice {
    int64_t lsb = 0;
    uint32_t width = 0;
  };

  struct PendingCycleDrive {
    SignalId clk_sig = SignalId::Invalid();
    ir::IrEdge clk_edge = ir::IrEdge::kPosedge;
    const ir::IrExpr* clk_iff = nullptr;
    uint64_t remaining_cycles = 0;
    SignalId target_sig = SignalId::Invalid();
    uint64_t output_skew = 0;
    std::optional<ClockingSlice> slice;
    Logic4 value = Logic4::Zero(1);
    ProcessId driver = ProcessId::Invalid();
    NetId net_id = NetId::Invalid();
    DriverId net_driver = DriverId::Invalid();
    bool is_cb_drive = false;
  };

  struct PendingClockingWake {
    ProcessId proc = ProcessId::Invalid();
    uint64_t wait_gen = 0;
  };

  struct ClockingSigHistory {
    SignalId sig = SignalId::Invalid();
    uint64_t max_skew = 0;
    std::deque<std::pair<uint64_t, Logic4>> entries;
  };

  bool track_clocking_history = false;
  std::vector<ClockingSigHistory> tracked_clocking_history;
  std::unordered_map<uint32_t, size_t> sig_to_clocking_history;
  std::vector<std::vector<uint32_t>> clockings_by_signal;
  std::vector<std::unordered_map<std::string, Logic4>> clocking_sampled_values;
  std::vector<bool> clocking_has_sampled;
  std::vector<std::unordered_map<std::string, Logic4>> preponed_clocking_sampled_values;
  std::vector<bool> preponed_clocking_has_sampled;
  bool clocking_sampled_dirty = false;
  std::vector<uint64_t> clocking_last_event_time;
  std::vector<uint32_t> pending_clocking_zero_samples;
  std::vector<PendingClockingWake> pending_clocking_event_waiters;
  std::vector<uint8_t> has_pending_cycle_drive;
  std::unordered_map<uint32_t, std::vector<PendingCycleDrive>> pending_cycle_drives_by_clk;
  std::vector<std::unordered_map<std::string_view, SignalId>> scope_signal_by_name;
  std::vector<std::unordered_map<std::string_view, ScopeId>> scope_child_by_name;
  std::vector<std::unordered_map<std::string_view, uint32_t>> scope_clocking_by_name;
};

}  // namespace svpp::sim::detail
