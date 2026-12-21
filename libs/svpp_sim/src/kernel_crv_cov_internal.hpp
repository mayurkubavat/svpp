// =============================================================================
// kernel_crv_cov_internal.hpp — Private CRV Constraint Cloning Seam
// =============================================================================

/// @file kernel_crv_cov_internal.hpp
/// @brief Declares the internal nested-constraint prefix-cloning helper shared
///        between `kernel_crv_cov.cpp` and `kernel_crv_cov_rand.cpp`.

#pragma once

#include <string_view>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

/// Clones `blk`, qualifying free field references with `prefix.` for nested
/// `rand` sub-object constraint flattening while preserving bound iterators
/// and captured state variables (`__cap_*`).
[[nodiscard]] ir::ConstraintBlockIR CloneConstraintBlockWithPrefix(const ir::ConstraintBlockIR& blk,
                                                                   std::string_view prefix);

}  // namespace svpp::sim::detail
