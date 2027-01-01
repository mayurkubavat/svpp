// =============================================================================
// svpp/ir/partition.hpp — Disjoint Write-Set Partitioner for Parallel Execution
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// When `svpp_sim` runs with `--backend parallel`, combinational / continuous-assign
// / gate processes scheduled in the same Active delta are evaluated concurrently
// across Taskflow worker threads.
//
// To guarantee bit-exact determinism with `--backend scalar` and zero data races
// (verified under ThreadSanitizer):
//   1. `BuildPartitionPlan` groups processes into `num_partitions` buckets.
//   2. During a parallel delta wave, every worker reads the frozen pre-wave
//      `StateBuffer` (read-only!) and appends its resulting writes into its own
//      cache-line-padded (`alignas(128)`) `PartitionWriteLog`.
//   3. After the Taskflow wave barrier, the coordinator merges write logs in
//      strict ascending `ProcessId` order so the resulting state is 100%
//      identical to single-threaded scalar execution regardless of OS scheduling.
// =============================================================================

/// @file partition.hpp
/// @brief Expression type precomputation and deterministic parallel-wave process
///        partitioning (`PartitionPlan`).

#pragma once

#include <cstdint>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::ir {

/// @brief Static partitioning and fast-path eligibility flags for `SimDesign::processes`.
struct PartitionPlan {
  uint32_t num_partitions = 1;  ///< Number of parallel worker buckets (`>= 1`).
  /// `process_partition[pid.Index()]` gives the assigned partition bucket `0..num_partitions-1`.
  std::vector<uint32_t> process_partition;
  /// Processes grouped by partition bucket (each bucket sorted in ascending `ProcessId` order).
  std::vector<std::vector<ProcessId>> buckets;
  /// True when a continuous-assign or gate primitive is safe for parallel wave evaluation.
  std::vector<bool> parallel_eligible;
  /// True when a pure `always_comb` process is safe for read-only-snapshot parallel evaluation.
  std::vector<bool> parallel_comb_eligible;
  /// True when a pure `always_comb` or Verilog-2001 `always @(*)` block has independent assigns.
  std::vector<bool> parallel_block_split;
  /// True when a Verilog-2001 `always @(*)` (level EventWait) is pure blocking combinational.
  std::vector<bool> parallel_level_comb;
  /// True when a pure clock-edge `always_ff`/`always` process emits only NBA writes & is
  /// parallel-safe.
  std::vector<bool> parallel_ff_eligible;
  /// True when `SimDesign::subprograms[id]` is a pure combinational helper function safe to
  /// invoke from parallel and pure RTL workers without touching shared `Kernel::Impl` state.
  std::vector<bool> pure_subprogram_eligible;
  /// True when a pure 1-word (<=32b) RTL process operates exclusively on 2-state, force-free,
  /// single-driver signals and locals, enabling the check-free planar 2-state fast path.
  std::vector<bool> two_state_cone_eligible;
  /// True when a pure narrow (<=64b) RTL process operates on 4-state or 33..64-bit signals and
  /// locals without procedural force targets, enabling the check-free planar 4-state fast path.
  std::vector<bool> four_state_narrow_cone_eligible;
  /// True when a pure wide (65..256b) RTL process operates on 4-state or wide signals and locals
  /// without procedural force targets, enabling the stack-resident 4-word 4-state fast path.
  std::vector<bool> four_state_wide256_cone_eligible;
  /// True when a signal is targeted by any procedural `force`/`release`/`assign`/`deassign`.
  std::vector<bool> signal_is_forced_target;
  /// True when any process or subprogram in the design contains a procedural `force`/`release`.
  bool design_has_procedural_force = false;
  /// Static estimated AST operation cost per process (used for load balancing & adaptive cutoff).
  std::vector<uint32_t> process_cost;
  /// Topological combinational level per process (`0..max_comb_level` for acyclic eligible comb
  /// cones; `UINT32_MAX` for non-comb or cyclic processes).
  std::vector<uint32_t> comb_level;
  /// Maximum acyclic combinational cone level in `comb_level` (`0` when single-level or none).
  uint32_t max_comb_level = 0;
  /// Per-signal direct-commit eligibility: true when a signal is plain non-net, non-forced,
  /// non-HVL, and written by at most one parallel partition bucket across the design.
  std::vector<bool> signal_disjoint_commit_safe;
  /// True when every parallel partition bucket's direct-commit signal writes are pairwise disjoint
  /// with at least one disjoint-commit-safe signal in the design.
  bool has_disjoint_parallel_commit = false;
};

/// @brief Precomputes O(1) self-determined `(width, signed)` hints on immutable `IrExpr` nodes.
/// @param design Elaborated design whose process and subprogram expressions are annotated in place.
void PrecomputeExprTypes(SimDesign& design);

/// @brief Builds a balanced, deterministic `PartitionPlan` for @p design.
/// @param design Immutable elaborated simulation design.
/// @param num_partitions Requested worker partition count (clamped to `>= 1`).
/// @return Deterministic `PartitionPlan` with LPT-balanced buckets and fast-path eligibility masks.
[[nodiscard]] PartitionPlan BuildPartitionPlan(const SimDesign& design, uint32_t num_partitions);

}  // namespace svpp::ir
