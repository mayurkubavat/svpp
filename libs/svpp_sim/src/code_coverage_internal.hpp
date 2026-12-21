// =============================================================================
// code_coverage_internal.hpp — Shared Private Helpers for RTL Code Coverage
// =============================================================================

/// @file code_coverage_internal.hpp
/// @brief Internal key-packing, percentage, and scope-prefix helpers shared
///        across `code_coverage.cpp`, `code_coverage_fsm.cpp`,
///        `code_coverage_mcdc.cpp`, and `code_coverage_rollup.cpp`.
///
/// Invariants:
///   - Packed MC/DC truth-table row keys use 12 bits for `bits`, 12 bits for
///     `mask`, bit 24 for `decision`, and bit 63 as a non-zero occupancy
///     sentinel for the lock-free open-addressing hash table (`0` = empty slot).
///   - `kMaxMcdcAtoms` must remain `<= 12` so every tracked atom fits inside
///     the 12-bit packed truth-table key without truncation.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "svpp/sim/code_coverage.hpp"

namespace svpp::sim::detail {

static_assert(CodeCoverageCollector::kMaxMcdcAtoms <= 12u,
              "PackCondRowKey allocates 12 bits each for bits and mask");

/// Packs a `(file_id, line)` pair into a single 64-bit lookup key.
[[nodiscard]] inline uint64_t PackLineKey(uint32_t file_id, uint32_t line) noexcept {
  return (static_cast<uint64_t>(file_id) << 32u) | static_cast<uint64_t>(line);
}

/// Packs a 32-bit `(from_val, to_val)` FSM transition pair into a 64-bit key.
[[nodiscard]] inline uint64_t PackTransKey(uint64_t from_val, uint64_t to_val) noexcept {
  return ((from_val & 0xFFFF'FFFFULL) << 32u) | (to_val & 0xFFFF'FFFFULL);
}

/// Computes coverage percentage in `[0.0, 100.0]`, returning `0.0` when `total == 0`.
[[nodiscard]] inline double ComputeCovPct(uint64_t covered, uint64_t total) noexcept {
  if (total == 0u) {
    return 0.0;
  }
  return (100.0 * static_cast<double>(covered)) / static_cast<double>(total);
}

/// Packs `(bits, mask, decision)` into a non-zero 64-bit key for lock-free truth-table slots.
/// Bit layout: `[63]=1 (occupied), [24]=decision, [23:12]=mask[11:0], [11:0]=bits[11:0]`.
[[nodiscard]] inline uint64_t PackCondRowKey(uint32_t bits, uint32_t mask, bool decision) noexcept {
  return (uint64_t{1} << 63u) | (static_cast<uint64_t>(decision ? 1u : 0u) << 24u) |
         ((static_cast<uint64_t>(mask) & 0xFFFULL) << 12u) |
         (static_cast<uint64_t>(bits) & 0xFFFULL);
}

/// Strips a leading `<scope>.` prefix from `full_path` when present, yielding a module-local path.
[[nodiscard]] inline std::string StripScopePrefix(std::string_view full_path,
                                                  std::string_view scope) {
  if (!scope.empty() && full_path.size() > scope.size() && full_path.starts_with(scope) &&
      full_path[scope.size()] == '.') {
    return std::string(full_path.substr(scope.size() + 1u));
  }
  return std::string(full_path);
}

}  // namespace svpp::sim::detail
