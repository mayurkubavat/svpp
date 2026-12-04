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

#pragma once

#include <cstdint>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::ir {

/// Static partitioning of `SimDesign::processes` into worker buckets.
struct PartitionPlan {
  uint32_t num_partitions = 1;
  /// `process_partition[pid.Index()]` gives the partition index `0..num_partitions-1`.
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
  /// Static estimated AST operation cost per process (used for load balancing & adaptive cutoff).
  std::vector<uint32_t> process_cost;
};

/// Precomputes O(1) self-determined `(width, signed)` hints on immutable `IrExpr` nodes.
void PrecomputeExprTypes(SimDesign& design);

/// Builds a balanced, deterministic `PartitionPlan` for `design`.
[[nodiscard]] PartitionPlan BuildPartitionPlan(const SimDesign& design, uint32_t num_partitions);

}  // namespace svpp::ir
