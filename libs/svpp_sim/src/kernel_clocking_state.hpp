// =============================================================================
// kernel_clocking_state.hpp — Internal IEEE 1800-2023 §14 Clocking State
// =============================================================================

/// @file kernel_clocking_state.hpp
/// @brief Internal runtime state for IEEE 1800-2023 §14 clocking blocks:
///        positive input-skew signal history, sampled var caches, zero-skew
///        Observed-region refresh queues, and pending `##N` cycle drives.

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim::detail {

/// Clocking block sampling and cycle-delay drive state composed into `Kernel::Impl`.
struct ClockingRuntimeState {
  struct PendingCycleDrive {
    SignalId clk_sig = SignalId::Invalid();
    ir::IrEdge clk_edge = ir::IrEdge::kPosedge;
    uint64_t remaining_cycles = 0;
    SignalId target_sig = SignalId::Invalid();
    uint64_t output_skew = 0;
    Logic4 value = Logic4::Zero(1);
    ProcessId driver = ProcessId::Invalid();
  };

  bool track_clocking_history = false;
  std::vector<std::vector<std::pair<uint64_t, Logic4>>> sig_history;
  std::vector<std::vector<uint32_t>> clockings_by_signal;
  std::vector<std::unordered_map<std::string, Logic4>> clocking_sampled_values;
  std::vector<bool> clocking_has_sampled;
  std::vector<uint64_t> clocking_last_event_time;
  std::vector<uint32_t> pending_clocking_zero_samples;
  std::vector<PendingCycleDrive> pending_cycle_drives;
};

}  // namespace svpp::sim::detail
