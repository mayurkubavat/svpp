//! Static dependency analysis and parallel-safe partitioning of [`SimDesign`].
//!
//! This module depends **only** on [`crate::ir`]. It inspects each process's static
//! read/write sets to group [`ExecDomain::Dataflow`] processes into levelized,
//! write-disjoint parallel batches. Both the multi-core CPU (`rayon`) backend and
//! future GPU compute backends consume the exact same [`PartitionPlan`], guaranteeing
//! bit-exact determinism regardless of core count.

use std::collections::{BTreeMap, BTreeSet};

use crate::ir::{ExecDomain, PartitionId, ProcessId, SignalId, SimDesign};

/// One parallel-safe execution partition of dataflow processes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Partition {
    /// Deterministic partition identifier.
    pub id: PartitionId,
    /// Processes assigned to this partition (in canonical [`ProcessId`] order).
    pub processes: Vec<ProcessId>,
    /// Union of signals read by processes in this partition.
    pub reads: Vec<SignalId>,
    /// Union of signals written by processes in this partition.
    pub writes: Vec<SignalId>,
}

/// One combinational/dataflow evaluation level whose partitions are mutually independent.
///
/// Every [`Partition`] inside a single [`DataflowLevel`] is guaranteed to be
/// free of read-after-write and write-after-write hazards against every other
/// partition in the same level, so all partitions in a level may evaluate in
/// parallel against an immutable `&StateBuffer`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DataflowLevel {
    /// Zero-based topological depth (`0` = primary/flop-fed combinational cone).
    pub depth: u32,
    /// Independent partitions that may run concurrently at this level.
    pub partitions: Vec<Partition>,
}

/// Complete static partitioning plan for a [`SimDesign`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct PartitionPlan {
    /// Levelized dataflow partitions (safe for multi-core CPU and future GPU offload).
    pub dataflow_levels: Vec<DataflowLevel>,
    /// Processes classified as [`ExecDomain::Behavioral`] (executed on CPU scheduler).
    pub behavioral_procs: Vec<ProcessId>,
    /// Mapping from [`ProcessId`] to its owning [`PartitionId`] for dataflow processes.
    pub process_to_partition: BTreeMap<ProcessId, PartitionId>,
}

impl PartitionPlan {
    /// Builds a deterministic [`PartitionPlan`] from `design`.
    ///
    /// Processes in [`ExecDomain::Dataflow`] are topologically levelized by
    /// signal writer → reader edges (breaking any combinational cycle cleanly into
    /// a dedicated fallback level). Within each level, processes with disjoint
    /// write sets are placed into independent partitions.
    #[must_use]
    pub fn build(design: &SimDesign) -> Self {
        let mut dataflow_ids = Vec::new();
        let mut behavioral_procs = Vec::new();

        for proc_decl in &design.processes {
            match proc_decl.domain {
                ExecDomain::Dataflow => dataflow_ids.push(proc_decl.id),
                ExecDomain::Behavioral => behavioral_procs.push(proc_decl.id),
            }
        }

        if dataflow_ids.is_empty() {
            return Self {
                dataflow_levels: Vec::new(),
                behavioral_procs,
                process_to_partition: BTreeMap::new(),
            };
        }

        // Map signal -> dataflow writers.
        let mut writers_of: BTreeMap<SignalId, Vec<ProcessId>> = BTreeMap::new();
        for &pid in &dataflow_ids {
            if let Some(p) = design.process(pid) {
                for &sig in &p.writes {
                    writers_of.entry(sig).or_default().push(pid);
                }
            }
        }

        // Build DAG adjacency and in-degree counts among dataflow processes.
        let mut deps: BTreeMap<ProcessId, BTreeSet<ProcessId>> = BTreeMap::new();
        let mut dependents: BTreeMap<ProcessId, Vec<ProcessId>> = BTreeMap::new();
        for &pid in &dataflow_ids {
            deps.entry(pid).or_default();
            if let Some(p) = design.process(pid) {
                for &sig in &p.reads {
                    if let Some(ws) = writers_of.get(&sig) {
                        for &w in ws {
                            if w != pid && deps.entry(pid).or_default().insert(w) {
                                dependents.entry(w).or_default().push(pid);
                            }
                        }
                    }
                }
            }
        }

        let mut in_deg: BTreeMap<ProcessId, usize> =
            deps.iter().map(|(&pid, set)| (pid, set.len())).collect();
        let mut remaining: BTreeSet<ProcessId> = dataflow_ids.iter().copied().collect();
        let mut levels_raw: Vec<Vec<ProcessId>> = Vec::new();

        while !remaining.is_empty() {
            let ready: Vec<ProcessId> = remaining
                .iter()
                .copied()
                .filter(|pid| in_deg.get(pid).copied().unwrap_or(0) == 0)
                .collect();

            if ready.is_empty() {
                // Combinational cycle fallback: place remaining cyclic processes into one serial partition level.
                levels_raw.push(remaining.iter().copied().collect());
                break;
            }

            for &pid in &ready {
                remaining.remove(&pid);
                if let Some(children) = dependents.get(&pid) {
                    for &ch in children {
                        if let Some(deg) = in_deg.get_mut(&ch) {
                            *deg = deg.saturating_sub(1);
                        }
                    }
                }
            }
            levels_raw.push(ready);
        }

        // Within each level, coalesce processes that share a write target into the same partition;
        // disjoint-write processes become separate parallel partitions.
        let mut next_part_id = 0u32;
        let mut dataflow_levels = Vec::with_capacity(levels_raw.len());
        let mut process_to_partition = BTreeMap::new();

        for (depth_idx, level_procs) in levels_raw.into_iter().enumerate() {
            let mut partitions: Vec<Partition> = Vec::new();
            let mut sig_owner: BTreeMap<SignalId, usize> = BTreeMap::new();

            for pid in level_procs {
                let Some(p) = design.process(pid) else {
                    continue;
                };
                let existing = p.writes.iter().find_map(|s| sig_owner.get(s).copied());
                let part_idx = if let Some(idx) = existing {
                    idx
                } else {
                    let idx = partitions.len();
                    let part_id = PartitionId(next_part_id);
                    next_part_id += 1;
                    partitions.push(Partition {
                        id: part_id,
                        processes: Vec::new(),
                        reads: Vec::new(),
                        writes: Vec::new(),
                    });
                    idx
                };

                let part = &mut partitions[part_idx];
                part.processes.push(pid);
                part.reads.extend_from_slice(&p.reads);
                part.writes.extend_from_slice(&p.writes);
                process_to_partition.insert(pid, part.id);
                for &w in &p.writes {
                    sig_owner.insert(w, part_idx);
                }
            }

            for part in &mut partitions {
                part.processes.sort_unstable();
                part.reads.sort_unstable();
                part.reads.dedup();
                part.writes.sort_unstable();
                part.writes.dedup();
            }

            dataflow_levels.push(DataflowLevel {
                depth: depth_idx as u32,
                partitions,
            });
        }

        Self {
            dataflow_levels,
            behavioral_procs,
            process_to_partition,
        }
    }

    /// Total number of static dataflow partitions across all levels.
    #[must_use]
    pub fn partition_count(&self) -> usize {
        self.dataflow_levels
            .iter()
            .map(|l| l.partitions.len())
            .sum()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ir::{ProcessDecl, ProcessKind, ScopeId, Stmt};

    fn dummy_dataflow(id: u32, reads: &[u32], writes: &[u32]) -> ProcessDecl {
        let mut r: Vec<SignalId> = reads.iter().copied().map(SignalId).collect();
        let mut w: Vec<SignalId> = writes.iter().copied().map(SignalId).collect();
        r.sort_unstable();
        w.sort_unstable();
        ProcessDecl {
            id: ProcessId(id),
            name: format!("p{id}"),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: r,
            writes: w,
            body: Stmt::Noop,
        }
    }

    #[test]
    fn levelizes_independent_and_dependent_cones() {
        // s0 -> p0 -> s1, s0 -> p1 -> s2 (independent level 0), (s1, s2) -> p2 -> s3 (level 1).
        let design = SimDesign {
            top: "t".to_string(),
            scopes: Vec::new(),
            signals: Vec::new(),
            processes: vec![
                dummy_dataflow(0, &[0], &[1]),
                dummy_dataflow(1, &[0], &[2]),
                dummy_dataflow(2, &[1, 2], &[3]),
            ],
            signal_by_path: BTreeMap::new(),
        };
        let plan = PartitionPlan::build(&design);
        assert_eq!(plan.dataflow_levels.len(), 2);
        assert_eq!(plan.dataflow_levels[0].partitions.len(), 2);
        assert_eq!(plan.dataflow_levels[1].partitions.len(), 1);
    }
}
