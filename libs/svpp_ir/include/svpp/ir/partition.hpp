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
  /// Processes grouped by partition bucket.
  std::vector<std::vector<ProcessId>> buckets;
  /// True when a process is safe for read-only-snapshot parallel evaluation (pure comb/cont/gate).
  std::vector<bool> parallel_eligible;
};

/// Builds a balanced, deterministic `PartitionPlan` for `design`.
[[nodiscard]] PartitionPlan BuildPartitionPlan(const SimDesign& design, uint32_t num_partitions);

}  // namespace svpp::ir
