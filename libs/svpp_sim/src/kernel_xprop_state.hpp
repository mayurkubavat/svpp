// =============================================================================
// kernel_xprop_state.hpp — Internal X-Propagation Engine State
// =============================================================================

/// @file kernel_xprop_state.hpp
/// @brief Internal X-optimism/X-propagation counters, per-process enable masks,
///        2-state warning deduplication bitmaps, and active speculative overlay
///        pointer composed into `Kernel::Impl`.

#pragma once

#include <cstdint>
#include <vector>

namespace svpp::sim::detail {

struct XPropOverlay;

/// X-propagation runtime telemetry and overlay state composed into `Kernel::Impl`.
struct XPropRuntimeState {
  using XPropOverlay = detail::XPropOverlay;

  uint64_t xprop_merges = 0;
  uint64_t xprop_2state_losses = 0;
  std::vector<uint8_t> proc_xprop_enabled;
  std::vector<uint8_t> xprop_warned_2state_sigs;
  std::vector<uint8_t> xprop_warned_2state_arrs;
  XPropOverlay* xprop_overlay_ = nullptr;
};

}  // namespace svpp::sim::detail
