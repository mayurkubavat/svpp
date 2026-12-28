/// @file partition_internal.hpp
/// @brief Private helper declarations shared between `partition.cpp` and `partition_fastpath.cpp`.

#pragma once

#include <cstddef>
#include <vector>

#include "svpp/ir/design.hpp"
#include "svpp/ir/partition.hpp"

namespace svpp::ir::detail {

/// @brief Recursively records all signals targeted by procedural `force`/`release`/`assign`/
///        `deassign` statements inside @p stmt.
void ScanStmtForceTargets(const IrStmt* stmt, std::vector<bool>& forced_sigs,
                          bool& any_force) noexcept;

/// @brief Classifies process @p proc_idx for the 2-state <=32b or 4-state narrow <=64b
///        check-free planar fast paths, updating `plan.two_state_cone_eligible` and
///        `plan.four_state_narrow_cone_eligible`.
void ClassifyProcessFastPath(const SimDesign& design, PartitionPlan& plan,
                             size_t proc_idx) noexcept;

/// @brief Classifies pure combinational helper functions in `SimDesign::subprograms` via
///        cycle-rejecting 3-state DFS and estimates per-subprogram AST cost.
void BuildPureSubprogramMask(const SimDesign& design, std::vector<bool>& pure_subs,
                             std::vector<uint32_t>& sub_costs);

}  // namespace svpp::ir::detail
