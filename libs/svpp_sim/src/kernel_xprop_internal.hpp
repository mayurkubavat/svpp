// =============================================================================
// kernel_xprop_internal.hpp — Internal X-Propagation Overlay & Mask Helpers
// =============================================================================

/// @file kernel_xprop_internal.hpp
/// @brief Defines `svpp::sim::detail::XPropOverlay` (speculative branch
///        overlay for X-merge/T-merge evaluation) and shared mask/mergeability
///        helpers used across `kernel_xprop*.cpp`.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace detail {

struct XPropOverlay {
  struct Entry {
    Logic4 value = Logic4::Zero(1);
    Logic4 written_mask = Logic4::Zero(1);
  };
  XPropOverlay* parent = nullptr;
  std::unordered_map<uint32_t, Entry> sig_blocking;
  std::unordered_map<uint32_t, Entry> sig_nba;
  std::unordered_map<uint64_t, Entry> arr_blocking;
  std::unordered_map<uint64_t, Entry> arr_nba;
  std::unordered_map<uint32_t, Logic4> local_written_mask;
  std::vector<uint32_t> sig_blocking_order;
  std::vector<uint32_t> sig_nba_order;
  std::vector<uint64_t> arr_blocking_order;
  std::vector<uint64_t> arr_nba_order;
};

}  // namespace detail

namespace xprop_detail {

[[nodiscard]] bool IsUnknownCond(const Logic4& v) noexcept;
[[nodiscard]] Logic4 MakeSliceMask(uint32_t total_width, std::optional<int64_t> slice_lsb,
                                   uint32_t slice_width);
[[nodiscard]] Logic4 OrMask(const Logic4& a, const Logic4& b);
[[nodiscard]] bool IsStmtXPropMergeable(const ir::IrStmt* stmt, uint32_t depth = 0) noexcept;

}  // namespace xprop_detail

}  // namespace svpp::sim
