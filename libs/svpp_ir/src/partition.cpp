#include "svpp/ir/partition.hpp"

#include <algorithm>

namespace svpp::ir {

PartitionPlan BuildPartitionPlan(const SimDesign& design, uint32_t num_partitions) {
  const uint32_t kParts = std::max<uint32_t>(1, num_partitions);
  PartitionPlan plan;
  plan.num_partitions = kParts;
  plan.process_partition.resize(design.processes.size(), 0u);
  plan.buckets.resize(kParts);
  plan.parallel_eligible.resize(design.processes.size(), false);

  // Processes eligible for parallel wave evaluation: pure combinational continuous assigns
  // and gate primitives that do not execute side-effecting system tasks or blocking timing.
  for (size_t i = 0; i < design.processes.size(); ++i) {
    const SimProcess& proc = design.processes[i];
    const bool eligible = (proc.kind == SimProcessKind::kContinuousAssign ||
                           proc.kind == SimProcessKind::kGatePrimitive);
    plan.parallel_eligible[i] = eligible;
    const auto bucket = static_cast<uint32_t>(i % kParts);
    plan.process_partition[i] = bucket;
    plan.buckets[bucket].push_back(proc.id);
  }
  return plan;
}

}  // namespace svpp::ir
