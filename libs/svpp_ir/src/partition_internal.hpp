/// @file partition_internal.hpp
/// @brief Private helper declarations shared between `partition.cpp` and `partition_fastpath.cpp`.

#pragma once

#include <vector>

#include "svpp/ir/design.hpp"

namespace svpp::ir::detail {

/// @brief Recursively records all signals targeted by procedural `force`/`release`/`assign`/
///        `deassign` statements inside @p stmt.
void ScanStmtForceTargets(const IrStmt* stmt, std::vector<bool>& forced_sigs,
                          bool& any_force) noexcept;

/// @brief Returns true iff every local variable slot in @p proc qualifies for the 2-state <=32b
///        check-free fast path.
[[nodiscard]] bool AllLocalsTwoStateFast(const SimProcess& proc) noexcept;

/// @brief Returns true iff @p stmt operates exclusively on 2-state <=32b unforced scalar signals
///        and locals.
[[nodiscard]] bool IsTwoStateFastStmt(const SimDesign& design, const std::vector<bool>& forced_sigs,
                                      const IrStmt& stmt) noexcept;

/// @brief Classifies pure combinational helper functions in `SimDesign::subprograms` via
///        cycle-rejecting 3-state DFS and estimates per-subprogram AST cost.
void BuildPureSubprogramMask(const SimDesign& design, std::vector<bool>& pure_subs,
                             std::vector<uint32_t>& sub_costs);

}  // namespace svpp::ir::detail
