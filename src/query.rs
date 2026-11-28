//! Agentic temporal query, causality cone backtracing, counterfactual probing,
//! action journal, and `svrun-wavedb` Evidence Packet adapters.
//!
//! This module has **zero dependency on `svlang`** and zero dependency on `frontend`,
//! `session`, or `mcp`, operating solely on `svrun`'s own IR/trace/UI types and
//! `svrun_wavedb`.

use std::collections::{BTreeMap, BTreeSet};
use std::sync::atomic::{AtomicBool, Ordering as AtomicOrdering};
use std::sync::{Arc, Mutex};

use crate::error::SimError;
use crate::error::SimResult;
use crate::ir::{
    BranchKind, EdgeKind, LhsTarget, ProcessId, SignalId, SimDesign, SimExpr, SourceLoc, Stmt,
    StmtId,
};
use crate::scheduler::StopReason;
use crate::trace::{TraceEvent, TraceSink, WriteAttribution};
use crate::ui::{AnnotationSeverity, UiBridge, UiCommand, UiState};
use crate::value::{Bit4, Logic4, StateBuffer};

/// Bounded temporal query result over a [`TraceIndex`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WindowResult {
    /// Matching transitions within `[t_start, t_end]` (at most `limit`).
    pub events: Vec<TraceEvent>,
    /// `true` if additional transitions existed beyond `limit`.
    pub truncated: bool,
    /// Total transitions matched before truncation.
    pub total_matched: usize,
}

/// First observed occurrence of an `X` or `Z` bit on a signal within a time window.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FirstXHit {
    /// Timestamp where the unknown bit first appeared.
    pub time: u64,
    /// Affected signal ID.
    pub signal: SignalId,
    /// Full hierarchical path of the affected signal.
    pub full_path: String,
    /// Value containing the unknown bit(s).
    pub value: Logic4,
}

/// Indexed view over recorded [`TraceEvent`] transitions for O(log N) temporal exploration.
#[derive(Clone, Debug, Default)]
pub struct TraceIndex {
    events: Vec<TraceEvent>,
    by_signal: BTreeMap<SignalId, Vec<usize>>,
}

impl TraceIndex {
    /// Builds a [`TraceIndex`] from chronologically ordered [`TraceEvent`]s.
    #[must_use]
    pub fn from_events(events: Vec<TraceEvent>) -> Self {
        let mut by_signal: BTreeMap<SignalId, Vec<usize>> = BTreeMap::new();
        for (idx, ev) in events.iter().enumerate() {
            by_signal.entry(ev.signal).or_default().push(idx);
        }
        Self { events, by_signal }
    }

    /// Total number of indexed transition events.
    #[must_use]
    pub fn len(&self) -> usize {
        self.events.len()
    }

    /// Returns `true` if no transitions have been recorded.
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.events.is_empty()
    }

    /// Queries transitions on `signals` (empty = all signals) in `[t_start, t_end]`, capped at `limit`.
    #[must_use]
    pub fn query_window(
        &self,
        signals: &[SignalId],
        t_start: u64,
        t_end: u64,
        limit: usize,
    ) -> WindowResult {
        let filter: Option<BTreeSet<SignalId>> = if signals.is_empty() {
            None
        } else {
            Some(signals.iter().copied().collect())
        };
        let mut out = Vec::new();
        let mut total_matched = 0usize;
        for ev in &self.events {
            if ev.time < t_start || ev.time > t_end {
                continue;
            }
            if let Some(ref set) = filter {
                if !set.contains(&ev.signal) {
                    continue;
                }
            }
            total_matched += 1;
            if out.len() < limit {
                out.push(ev.clone());
            }
        }
        WindowResult {
            truncated: total_matched > out.len(),
            total_matched,
            events: out,
        }
    }

    /// Returns the last recorded value of `signal` at or before `time`.
    #[must_use]
    pub fn value_at(&self, signal: SignalId, time: u64) -> Option<&TraceEvent> {
        let indices = self.by_signal.get(&signal)?;
        let pos = indices.partition_point(|&i| self.events[i].time <= time);
        if pos == 0 {
            None
        } else {
            Some(&self.events[indices[pos - 1]])
        }
    }

    /// Searches forward or backward from `from_time` for the nearest matching edge on `signal`.
    #[must_use]
    pub fn find_edge(
        &self,
        signal: SignalId,
        edge: EdgeKind,
        from_time: u64,
        backward: bool,
    ) -> Option<TraceEvent> {
        let indices = self.by_signal.get(&signal)?;
        if indices.len() < 2 {
            return None;
        }
        let check_pair = |prev_idx: usize, curr_idx: usize| -> Option<TraceEvent> {
            let prev = &self.events[prev_idx];
            let curr = &self.events[curr_idx];
            let matched = match edge {
                EdgeKind::Any => prev.value != curr.value,
                EdgeKind::Posedge => Bit4::is_posedge(prev.value.bit(0), curr.value.bit(0)),
                EdgeKind::Negedge => Bit4::is_negedge(prev.value.bit(0), curr.value.bit(0)),
                EdgeKind::Edge => {
                    Bit4::is_posedge(prev.value.bit(0), curr.value.bit(0))
                        || Bit4::is_negedge(prev.value.bit(0), curr.value.bit(0))
                }
            };
            if matched {
                Some(curr.clone())
            } else {
                None
            }
        };

        if backward {
            for w in indices.windows(2).rev() {
                if self.events[w[1]].time <= from_time {
                    if let Some(hit) = check_pair(w[0], w[1]) {
                        return Some(hit);
                    }
                }
            }
        } else {
            for w in indices.windows(2) {
                if self.events[w[1]].time >= from_time {
                    if let Some(hit) = check_pair(w[0], w[1]) {
                        return Some(hit);
                    }
                }
            }
        }
        None
    }

    /// Finds the earliest transition with an unknown (`X` or `Z`) bit in `[t_start, t_end]`.
    #[must_use]
    pub fn find_first_x(
        &self,
        design: &SimDesign,
        scope_prefix: Option<&str>,
        t_start: u64,
        t_end: u64,
    ) -> Option<FirstXHit> {
        for ev in &self.events {
            if ev.time < t_start || ev.time > t_end {
                continue;
            }
            if ev.value.is_known() {
                continue;
            }
            let Some(decl) = design.signal(ev.signal) else {
                continue;
            };
            if let Some(prefix) = scope_prefix {
                if !decl.full_path.starts_with(prefix) {
                    continue;
                }
            }
            return Some(FirstXHit {
                time: ev.time,
                signal: ev.signal,
                full_path: decl.full_path.clone(),
                value: ev.value.clone(),
            });
        }
        None
    }
}

/// One step in a structural + temporal causal explanation returned by [`why_changed`] or [`why_x`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CausalNode {
    /// Distance in backward driver hops from the queried target (`0` = target itself).
    pub depth: u32,
    /// Signal ID at this step.
    pub signal: SignalId,
    /// Full hierarchical signal path.
    pub full_path: String,
    /// Timestamp of the relevant transition (or `0` if initial state).
    pub time: u64,
    /// Observed 4-state value at `time`.
    pub value: Logic4,
    /// Driver process that writes this signal (`None` for primary/undriven roots).
    pub driver_process: Option<ProcessId>,
    /// Human-readable driver process name.
    pub driver_name: Option<String>,
    /// Upstream input signals read by `driver_process` that were active at or before `time`.
    pub upstream: Vec<SignalId>,
}

/// Structured root-cause trace intersecting static driver cones with live trace transitions.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CausalReport {
    /// Target signal queried.
    pub target: SignalId,
    /// Full path of `target`.
    pub target_path: String,
    /// Query timestamp.
    pub query_time: u64,
    /// `true` for [`why_x`] mode (pruning known-only upstream inputs when an unknown upstream exists).
    pub x_only: bool,
    /// Ordered causal chain from target (`depth = 0`) back to root origins.
    pub chain: Vec<CausalNode>,
    /// Leaf signals at the root of the causal cone (likely root-cause origins).
    pub root_causes: Vec<String>,
}

/// Explains why `target` changed at or before `time` by walking static drivers filtered by [`TraceIndex`].
#[must_use]
pub fn why_changed(
    design: &SimDesign,
    index: &TraceIndex,
    target: SignalId,
    time: u64,
    max_depth: u32,
) -> CausalReport {
    trace_causality(design, index, target, time, max_depth, false)
}

/// Traces the origin of an unknown (`X`/`Z`) value on `target` at `time` back to its earliest `X` source.
#[must_use]
pub fn why_x(
    design: &SimDesign,
    index: &TraceIndex,
    target: SignalId,
    time: u64,
    max_depth: u32,
) -> CausalReport {
    trace_causality(design, index, target, time, max_depth, true)
}

fn trace_causality(
    design: &SimDesign,
    index: &TraceIndex,
    target: SignalId,
    time: u64,
    max_depth: u32,
    x_only: bool,
) -> CausalReport {
    let target_path = design
        .signal(target)
        .map(|s| s.full_path.clone())
        .unwrap_or_default();

    let mut visited = BTreeSet::new();
    let mut queue = std::collections::VecDeque::new();
    let mut chain = Vec::new();
    let mut root_causes = Vec::new();

    visited.insert(target);
    queue.push_back((target, time, 0u32));

    while let Some((sig, cur_t, depth)) = queue.pop_front() {
        let Some(decl) = design.signal(sig) else {
            continue;
        };
        let ev = index.value_at(sig, cur_t);
        let (obs_t, obs_val) = match ev {
            Some(e) => (e.time, e.value.clone()),
            None => (0, decl.init.clone()),
        };

        let drivers = design.drivers_of(sig);
        // Pick the first driver process (deterministic `ProcessId` order) and inspect its upstream reads.
        let mut chosen_driver: Option<(ProcessId, String)> = None;
        let mut upstream_all = Vec::new();

        for pid in drivers {
            if let Some(proc_decl) = design.process(pid) {
                if chosen_driver.is_none() {
                    chosen_driver = Some((pid, proc_decl.name.clone()));
                }
                for &r in &proc_decl.reads {
                    if r != sig {
                        upstream_all.push(r);
                    }
                }
            }
        }
        upstream_all.sort_unstable();
        upstream_all.dedup();

        // Filter upstream inputs: in `why_x` mode prefer upstream signals that actually carry X/Z.
        let mut selected_upstream: Vec<(SignalId, u64)> = Vec::new();
        for &up in &upstream_all {
            let up_ev = index.value_at(up, obs_t);
            let (up_t, up_unknown) = match up_ev {
                Some(e) => (e.time, !e.value.is_known()),
                None => (0, design.signal(up).is_some_and(|d| !d.init.is_known())),
            };
            if !x_only || up_unknown {
                selected_upstream.push((up, up_t));
            }
        }
        if x_only && selected_upstream.is_empty() && !obs_val.is_known() {
            // No unknown upstream found -> this signal/driver itself is the X origin.
            root_causes.push(decl.full_path.clone());
        } else if selected_upstream.is_empty() {
            root_causes.push(decl.full_path.clone());
        }

        let upstream_ids: Vec<SignalId> = selected_upstream.iter().map(|&(id, _)| id).collect();
        chain.push(CausalNode {
            depth,
            signal: sig,
            full_path: decl.full_path.clone(),
            time: obs_t,
            value: obs_val,
            driver_process: chosen_driver.as_ref().map(|(id, _)| *id),
            driver_name: chosen_driver.map(|(_, name)| name),
            upstream: upstream_ids,
        });

        if depth < max_depth {
            for (up, up_t) in selected_upstream {
                if visited.insert(up) {
                    queue.push_back((up, up_t, depth + 1));
                }
            }
        }
    }

    root_causes.sort();
    root_causes.dedup();
    CausalReport {
        target,
        target_path,
        query_time: time,
        x_only,
        chain,
        root_causes,
    }
}

/// One signal change observed during a counterfactual [`WhatIfReport`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SignalDiff {
    /// Signal ID.
    pub signal: SignalId,
    /// Full hierarchical path.
    pub full_path: String,
    /// Value right before the counterfactual run.
    pub before: Logic4,
    /// Value right after the counterfactual run.
    pub after: Logic4,
}

/// Result of a zero-side-effect counterfactual `what_if` probe (automatically rolled back).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WhatIfReport {
    /// Always `true` per D17 truthfulness: result was produced under temporary AI forces.
    pub under_ai: bool,
    /// Starting timestamp before the probe.
    pub start_time: u64,
    /// Ending timestamp reached during the probe.
    pub end_time: u64,
    /// Termination reason of the probe window.
    pub stop_reason: StopReason,
    /// Any `$display`/`$strobe` output emitted during the probe.
    pub stdout_delta: String,
    /// Signals whose observable value differed from the pre-probe snapshot.
    pub changed_signals: Vec<SignalDiff>,
}

/// One mutating or stepping action recorded in [`ActionJournal`] for deterministic replay.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ActionEntry {
    /// Stepped one delta cycle.
    StepDelta {
        /// Resulting timestamp.
        time: u64,
        /// Stop reason.
        stop_reason: StopReason,
    },
    /// Stepped one full timestamp.
    StepTime {
        /// Resulting timestamp.
        time: u64,
        /// Stop reason.
        stop_reason: StopReason,
    },
    /// Ran up to `max_time`.
    RunUntil {
        /// Target horizon.
        max_time: u64,
        /// Resulting timestamp.
        end_time: u64,
        /// Stop reason.
        stop_reason: StopReason,
    },
    /// Forced `path` to `value`.
    Force {
        /// Timestamp when forced.
        time: u64,
        /// Target hierarchical signal path.
        path: String,
        /// Forced literal string.
        value: String,
    },
    /// Released `path`.
    Release {
        /// Timestamp when released.
        time: u64,
        /// Target hierarchical signal path.
        path: String,
    },
    /// Deposited `value` onto `path`.
    Deposit {
        /// Timestamp when deposited.
        time: u64,
        /// Target hierarchical signal path.
        path: String,
        /// Deposited literal string.
        value: String,
    },
    /// Executed a zero-side-effect `what_if` probe.
    WhatIf {
        /// Timestamp at which the probe forked and rolled back.
        time: u64,
        /// Probe duration in ticks.
        ticks: u64,
        /// Number of temporary forces applied.
        force_count: usize,
    },
}

/// Immutable-append session journal enabling deterministic agent replay and audit.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ActionJournal {
    entries: Vec<ActionEntry>,
}

impl ActionJournal {
    /// Records a new [`ActionEntry`].
    pub fn push(&mut self, entry: ActionEntry) {
        self.entries.push(entry);
    }

    /// All recorded entries in execution order.
    #[must_use]
    pub fn entries(&self) -> &[ActionEntry] {
        &self.entries
    }

    /// Number of recorded actions.
    #[must_use]
    pub fn len(&self) -> usize {
        self.entries.len()
    }

    /// Returns `true` if no actions have been recorded.
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }
}

/// Runtime performance and structural telemetry emitted by `--stats-json` and `eval_harness.py`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SimStats {
    /// Wall-clock duration of the run in microseconds.
    pub wall_us: u64,
    /// Final simulation timestamp.
    pub end_time: u64,
    /// Total delta cycles executed.
    pub delta_count: u64,
    /// Total signals in [`SimDesign`].
    pub signal_count: usize,
    /// Total processes in [`SimDesign`].
    pub process_count: usize,
    /// Total static parallel dataflow partitions.
    pub partition_count: usize,
    /// Recorded transition events (when indexed trace is enabled).
    pub trace_events: usize,
    /// Active backend name (`"cpu-scalar"` or `"cpu-parallel"`).
    pub backend: &'static str,
    /// Whether any AI/interactive force or deposit tainted the run.
    pub under_ai: bool,
}

// ============================================================================
// `svrun-wavedb` Evidence Engine adapters, live sink, and `UiBridge` sync
// ============================================================================

/// Converts a 4-state [`Logic4`] value into a [`svrun_wavedb::WaveValue`].
#[must_use]
pub fn logic4_to_wave_value(val: &Logic4, forced: bool) -> svrun_wavedb::WaveValue {
    svrun_wavedb::WaveValue::from_planes(
        val.width(),
        val.is_signed(),
        val.val_words().to_vec(),
        val.xz_words().to_vec(),
        forced,
    )
}

/// Converts a [`SourceLoc`] into a [`svrun_wavedb::SourceLoc`].
#[must_use]
pub const fn to_wavedb_loc(loc: SourceLoc) -> svrun_wavedb::SourceLoc {
    svrun_wavedb::SourceLoc {
        file: loc.file,
        line: loc.line,
        column: loc.column,
        expansion: loc.expansion,
    }
}

/// Converts a [`SourceLoc`] into `Option<svrun_wavedb::SourceLoc>`, returning `None` when unknown.
#[must_use]
pub const fn to_wavedb_loc_opt(loc: SourceLoc) -> Option<svrun_wavedb::SourceLoc> {
    if loc.is_unknown() || loc.line == 0 {
        None
    } else {
        Some(to_wavedb_loc(loc))
    }
}

/// Converts a [`BranchKind`] into a [`svrun_wavedb::BranchKind`].
#[must_use]
pub const fn to_wavedb_branch_kind(kind: BranchKind) -> svrun_wavedb::BranchKind {
    match kind {
        BranchKind::If => svrun_wavedb::BranchKind::If,
        BranchKind::Case => svrun_wavedb::BranchKind::Case,
        BranchKind::Ternary => svrun_wavedb::BranchKind::Ternary,
    }
}

const fn stop_reason_to_wire(reason: StopReason) -> &'static str {
    match reason {
        StopReason::Finished => "finished",
        StopReason::Stopped => "stopped",
        StopReason::NoEvents => "no_events",
        StopReason::TimeLimit => "time_limit",
        StopReason::StepComplete => "step_complete",
    }
}

/// Converts a [`WhatIfReport`] into a bounded [`svrun_wavedb::WhatIfSummary`].
#[must_use]
pub fn what_if_to_summary(report: &WhatIfReport) -> svrun_wavedb::WhatIfSummary {
    let changed_signals = report
        .changed_signals
        .iter()
        .map(|diff| {
            let has_x = diff
                .after
                .val_words()
                .iter()
                .zip(diff.after.xz_words())
                .any(|(&v, &x)| (!v & x) != 0);
            let has_z = diff
                .after
                .val_words()
                .iter()
                .zip(diff.after.xz_words())
                .any(|(&v, &x)| (v & x) != 0);
            svrun_wavedb::WhatIfSignalDiff {
                path: diff.full_path.clone(),
                before: diff.before.to_string(),
                after: diff.after.to_string(),
                has_x,
                has_z,
            }
        })
        .collect();
    svrun_wavedb::WhatIfSummary {
        under_ai: report.under_ai,
        start_time: report.start_time,
        end_time: report.end_time,
        stop_reason: stop_reason_to_wire(report.stop_reason).to_string(),
        stdout_delta: report.stdout_delta.clone(),
        changed_signals,
    }
}

/// Maps a [`svrun_wavedb::WaveDbError`] onto the closest [`SimError`] code and exit semantics.
#[must_use]
pub fn map_wavedb_error(err: svrun_wavedb::WaveDbError) -> SimError {
    match err {
        svrun_wavedb::WaveDbError::Io(io_err) => SimError::Io(io_err),
        svrun_wavedb::WaveDbError::UnknownSignal {
            query,
            did_you_mean,
        } => SimError::UnknownSignal {
            path: query,
            did_you_mean,
        },
        svrun_wavedb::WaveDbError::InvalidQuery(msg)
        | svrun_wavedb::WaveDbError::InvalidWidth { message: msg, .. } => {
            SimError::InvalidOption(msg)
        }
        other => SimError::Runtime(other.to_string()),
    }
}

struct StmtAttributionIndex {
    stmt_reads: BTreeMap<StmtId, Vec<SignalId>>,
    index_stmts: BTreeSet<StmtId>,
    local_stmts: BTreeSet<StmtId>,
}

fn expr_flags_and_cond_reads(
    design: &SimDesign,
    expr: &SimExpr,
    enclosing_reads: &[SignalId],
    index_stmts: &mut BTreeSet<StmtId>,
    local_stmts: &mut BTreeSet<StmtId>,
    stmt_reads: &mut BTreeMap<StmtId, Vec<SignalId>>,
) -> (bool, bool) {
    match expr {
        SimExpr::Const(_) | SimExpr::Signal(_) | SimExpr::SysTime => (false, false),
        SimExpr::Unary { arg, .. }
        | SimExpr::Replicate { expr: arg, .. }
        | SimExpr::Slice { base: arg, .. }
        | SimExpr::Resize { arg, .. }
        | SimExpr::CastSign { arg, .. }
        | SimExpr::CastFourState { arg, .. } => expr_flags_and_cond_reads(
            design,
            arg,
            enclosing_reads,
            index_stmts,
            local_stmts,
            stmt_reads,
        ),
        SimExpr::Binary { lhs, rhs, .. }
        | SimExpr::TriBuf {
            data: lhs,
            enable: rhs,
            ..
        } => {
            let (i1, l1) = expr_flags_and_cond_reads(
                design,
                lhs,
                enclosing_reads,
                index_stmts,
                local_stmts,
                stmt_reads,
            );
            let (i2, l2) = expr_flags_and_cond_reads(
                design,
                rhs,
                enclosing_reads,
                index_stmts,
                local_stmts,
                stmt_reads,
            );
            (i1 || i2, l1 || l2)
        }
        SimExpr::DynSelect { base, index, .. } => {
            let (_, l1) = expr_flags_and_cond_reads(
                design,
                base,
                enclosing_reads,
                index_stmts,
                local_stmts,
                stmt_reads,
            );
            let (_, l2) = expr_flags_and_cond_reads(
                design,
                index,
                enclosing_reads,
                index_stmts,
                local_stmts,
                stmt_reads,
            );
            (true, l1 || l2)
        }
        SimExpr::ArrayRead { indices, .. } => {
            let mut uses_local = false;
            for idx in indices {
                let (_, l) = expr_flags_and_cond_reads(
                    design,
                    idx,
                    enclosing_reads,
                    index_stmts,
                    local_stmts,
                    stmt_reads,
                );
                uses_local |= l;
            }
            (true, uses_local)
        }
        SimExpr::Concat(parts) => {
            let mut has_idx = false;
            let mut uses_local = false;
            for p in parts {
                let (i, l) = expr_flags_and_cond_reads(
                    design,
                    p,
                    enclosing_reads,
                    index_stmts,
                    local_stmts,
                    stmt_reads,
                );
                has_idx |= i;
                uses_local |= l;
            }
            (has_idx, uses_local)
        }
        SimExpr::Cond {
            cond,
            then_val,
            else_val,
            meta,
        } => {
            let (i1, l1) = expr_flags_and_cond_reads(
                design,
                cond,
                enclosing_reads,
                index_stmts,
                local_stmts,
                stmt_reads,
            );
            let (i2, l2) = expr_flags_and_cond_reads(
                design,
                then_val,
                enclosing_reads,
                index_stmts,
                local_stmts,
                stmt_reads,
            );
            let (i3, l3) = expr_flags_and_cond_reads(
                design,
                else_val,
                enclosing_reads,
                index_stmts,
                local_stmts,
                stmt_reads,
            );
            let has_idx = i1 || i2 || i3;
            let uses_local = l1 || l2 || l3;
            if let Some(cond_id) = meta {
                let mut reads = enclosing_reads.to_vec();
                cond.collect_reads(&mut reads);
                then_val.collect_reads(&mut reads);
                else_val.collect_reads(&mut reads);
                reads.sort_unstable();
                reads.dedup();
                stmt_reads.insert(*cond_id, reads);
                if has_idx {
                    index_stmts.insert(*cond_id);
                }
                if uses_local {
                    local_stmts.insert(*cond_id);
                }
            }
            (has_idx, uses_local)
        }
        SimExpr::Call { args, .. } => {
            let mut has_idx = false;
            let mut uses_local = false;
            for a in args {
                if let Some(e) = &a.expr {
                    let (i, l) = expr_flags_and_cond_reads(
                        design,
                        e,
                        enclosing_reads,
                        index_stmts,
                        local_stmts,
                        stmt_reads,
                    );
                    has_idx |= i;
                    uses_local |= l;
                }
                if let Some(t) = &a.target {
                    let (i, l) = lhs_flags_and_cond_reads(
                        design,
                        t,
                        enclosing_reads,
                        index_stmts,
                        local_stmts,
                        stmt_reads,
                    );
                    has_idx |= i;
                    uses_local |= l;
                }
            }
            (has_idx, uses_local)
        }
        _ => (false, true),
    }
}

fn lhs_flags_and_cond_reads(
    design: &SimDesign,
    lhs: &LhsTarget,
    enclosing_reads: &[SignalId],
    index_stmts: &mut BTreeSet<StmtId>,
    local_stmts: &mut BTreeSet<StmtId>,
    stmt_reads: &mut BTreeMap<StmtId, Vec<SignalId>>,
) -> (bool, bool) {
    match lhs {
        LhsTarget::Signal(_) | LhsTarget::SignalSlice { .. } => (false, false),
        LhsTarget::ArrayElem { indices, .. } => {
            let mut uses_local = false;
            for idx in indices {
                let (_, l) = expr_flags_and_cond_reads(
                    design,
                    idx,
                    enclosing_reads,
                    index_stmts,
                    local_stmts,
                    stmt_reads,
                );
                uses_local |= l;
            }
            (true, uses_local)
        }
        LhsTarget::Concat(parts) => {
            let mut has_idx = false;
            let mut uses_local = false;
            for p in parts {
                let (i, l) = lhs_flags_and_cond_reads(
                    design,
                    p,
                    enclosing_reads,
                    index_stmts,
                    local_stmts,
                    stmt_reads,
                );
                has_idx |= i;
                uses_local |= l;
            }
            (has_idx, uses_local)
        }
        _ => (false, true),
    }
}

fn walk_stmt_reads(
    design: &SimDesign,
    stmt: &Stmt,
    enclosing_reads: &[SignalId],
    active_stmt_id: Option<StmtId>,
    out: &mut StmtAttributionIndex,
) {
    match stmt {
        Stmt::Meta { id, inner } => {
            walk_stmt_reads(design, inner, enclosing_reads, Some(*id), out);
        }
        Stmt::Noop
        | Stmt::Finish
        | Stmt::Stop
        | Stmt::DumpFile(_)
        | Stmt::DumpVars
        | Stmt::HvlLocalDecl { .. }
        | Stmt::WaitFork
        | Stmt::DisableFork
        | Stmt::EventTrigger { .. }
        | Stmt::MethodCall { .. }
        | Stmt::VifMethodCall { .. }
        | Stmt::BuiltinStmt { .. }
        | Stmt::CastStmt { .. }
        | Stmt::Sformat { .. }
        | Stmt::Break
        | Stmt::Continue => {}
        Stmt::Block(stmts) => {
            for s in stmts {
                walk_stmt_reads(design, s, enclosing_reads, None, out);
            }
        }
        Stmt::LocalDecl { init, .. } => {
            if let Some(e) = init {
                let _ = expr_flags_and_cond_reads(
                    design,
                    e,
                    enclosing_reads,
                    &mut out.index_stmts,
                    &mut out.local_stmts,
                    &mut out.stmt_reads,
                );
            }
        }
        Stmt::Assign { lhs, rhs, .. } => {
            let (i_lhs, l_lhs) = lhs_flags_and_cond_reads(
                design,
                lhs,
                enclosing_reads,
                &mut out.index_stmts,
                &mut out.local_stmts,
                &mut out.stmt_reads,
            );
            let (i_rhs, l_rhs) = expr_flags_and_cond_reads(
                design,
                rhs,
                enclosing_reads,
                &mut out.index_stmts,
                &mut out.local_stmts,
                &mut out.stmt_reads,
            );
            if let Some(id) = active_stmt_id {
                let mut reads = enclosing_reads.to_vec();
                let mut writes_out = Vec::new();
                let mut arr_reads = Vec::new();
                let mut arr_writes = Vec::new();
                design.collect_io_transitive(
                    stmt,
                    &mut reads,
                    &mut writes_out,
                    &mut arr_reads,
                    &mut arr_writes,
                );
                reads.sort_unstable();
                reads.dedup();
                out.stmt_reads.insert(id, reads);
                if i_lhs || i_rhs {
                    out.index_stmts.insert(id);
                }
                if l_lhs || l_rhs {
                    out.local_stmts.insert(id);
                }
            }
        }
        Stmt::Delay { ticks, body } => {
            let _ = expr_flags_and_cond_reads(
                design,
                ticks,
                enclosing_reads,
                &mut out.index_stmts,
                &mut out.local_stmts,
                &mut out.stmt_reads,
            );
            walk_stmt_reads(design, body, enclosing_reads, None, out);
        }
        Stmt::EventWait { events, body } => {
            let mut next_reads = enclosing_reads.to_vec();
            for ev in events {
                next_reads.push(ev.signal);
            }
            walk_stmt_reads(design, body, &next_reads, None, out);
        }
        Stmt::If {
            cond,
            then_branch,
            else_branch,
        } => {
            let _ = expr_flags_and_cond_reads(
                design,
                cond,
                enclosing_reads,
                &mut out.index_stmts,
                &mut out.local_stmts,
                &mut out.stmt_reads,
            );
            let mut next_reads = enclosing_reads.to_vec();
            let mut writes_out = Vec::new();
            let mut arr_reads = Vec::new();
            let mut arr_writes = Vec::new();
            let cond_stmt = Stmt::Return(Some(cond.clone()));
            design.collect_io_transitive(
                &cond_stmt,
                &mut next_reads,
                &mut writes_out,
                &mut arr_reads,
                &mut arr_writes,
            );
            walk_stmt_reads(design, then_branch, &next_reads, None, out);
            if let Some(eb) = else_branch {
                walk_stmt_reads(design, eb, &next_reads, None, out);
            }
        }
        Stmt::Case {
            expr,
            arms,
            default,
            ..
        } => {
            let _ = expr_flags_and_cond_reads(
                design,
                expr,
                enclosing_reads,
                &mut out.index_stmts,
                &mut out.local_stmts,
                &mut out.stmt_reads,
            );
            let mut next_reads = enclosing_reads.to_vec();
            expr.collect_reads(&mut next_reads);
            for (pats, body) in arms {
                let mut arm_reads = next_reads.clone();
                for p in pats {
                    let _ = expr_flags_and_cond_reads(
                        design,
                        p,
                        enclosing_reads,
                        &mut out.index_stmts,
                        &mut out.local_stmts,
                        &mut out.stmt_reads,
                    );
                    p.collect_reads(&mut arm_reads);
                }
                walk_stmt_reads(design, body, &arm_reads, None, out);
            }
            if let Some(def) = default {
                walk_stmt_reads(design, def, &next_reads, None, out);
            }
        }
        Stmt::Repeat { count, body } => {
            let _ = expr_flags_and_cond_reads(
                design,
                count,
                enclosing_reads,
                &mut out.index_stmts,
                &mut out.local_stmts,
                &mut out.stmt_reads,
            );
            let mut next_reads = enclosing_reads.to_vec();
            count.collect_reads(&mut next_reads);
            walk_stmt_reads(design, body, &next_reads, None, out);
        }
        Stmt::While { cond, body } => {
            let _ = expr_flags_and_cond_reads(
                design,
                cond,
                enclosing_reads,
                &mut out.index_stmts,
                &mut out.local_stmts,
                &mut out.stmt_reads,
            );
            let mut next_reads = enclosing_reads.to_vec();
            cond.collect_reads(&mut next_reads);
            walk_stmt_reads(design, body, &next_reads, None, out);
        }
        Stmt::For {
            init,
            cond,
            step,
            body,
        } => {
            let mut next_reads = enclosing_reads.to_vec();
            if let Some(c) = cond {
                let _ = expr_flags_and_cond_reads(
                    design,
                    c,
                    enclosing_reads,
                    &mut out.index_stmts,
                    &mut out.local_stmts,
                    &mut out.stmt_reads,
                );
                c.collect_reads(&mut next_reads);
            }
            if let Some(i) = init {
                walk_stmt_reads(design, i, enclosing_reads, None, out);
            }
            if let Some(st) = step {
                walk_stmt_reads(design, st, &next_reads, None, out);
            }
            walk_stmt_reads(design, body, &next_reads, None, out);
        }
        Stmt::Display { args, .. } => {
            for a in args {
                if let crate::ir::FormatArg::Expr(e) = a {
                    let _ = expr_flags_and_cond_reads(
                        design,
                        e,
                        enclosing_reads,
                        &mut out.index_stmts,
                        &mut out.local_stmts,
                        &mut out.stmt_reads,
                    );
                }
            }
        }
        Stmt::Call { args, .. } => {
            let mut has_idx = false;
            let mut uses_local = false;
            for a in args {
                if let Some(e) = &a.expr {
                    let (i, l) = expr_flags_and_cond_reads(
                        design,
                        e,
                        enclosing_reads,
                        &mut out.index_stmts,
                        &mut out.local_stmts,
                        &mut out.stmt_reads,
                    );
                    has_idx |= i;
                    uses_local |= l;
                }
                if let Some(t) = &a.target {
                    let (i, l) = lhs_flags_and_cond_reads(
                        design,
                        t,
                        enclosing_reads,
                        &mut out.index_stmts,
                        &mut out.local_stmts,
                        &mut out.stmt_reads,
                    );
                    has_idx |= i;
                    uses_local |= l;
                }
            }
            if let Some(id) = active_stmt_id {
                let mut reads = enclosing_reads.to_vec();
                let mut writes_out = Vec::new();
                let mut arr_reads = Vec::new();
                let mut arr_writes = Vec::new();
                design.collect_io_transitive(
                    stmt,
                    &mut reads,
                    &mut writes_out,
                    &mut arr_reads,
                    &mut arr_writes,
                );
                reads.sort_unstable();
                reads.dedup();
                out.stmt_reads.insert(id, reads);
                if has_idx {
                    out.index_stmts.insert(id);
                }
                if uses_local {
                    out.local_stmts.insert(id);
                }
            }
        }
        Stmt::Return(expr) => {
            if let Some(e) = expr {
                let (has_idx, uses_local) = expr_flags_and_cond_reads(
                    design,
                    e,
                    enclosing_reads,
                    &mut out.index_stmts,
                    &mut out.local_stmts,
                    &mut out.stmt_reads,
                );
                if let Some(id) = active_stmt_id {
                    let mut reads = enclosing_reads.to_vec();
                    e.collect_reads(&mut reads);
                    reads.sort_unstable();
                    reads.dedup();
                    out.stmt_reads.insert(id, reads);
                    if has_idx {
                        out.index_stmts.insert(id);
                    }
                    if uses_local {
                        out.local_stmts.insert(id);
                    }
                }
            }
        }
        Stmt::ReadMem { start, finish, .. } => {
            if let Some(s) = start {
                let _ = expr_flags_and_cond_reads(
                    design,
                    s,
                    enclosing_reads,
                    &mut out.index_stmts,
                    &mut out.local_stmts,
                    &mut out.stmt_reads,
                );
            }
            if let Some(f) = finish {
                let _ = expr_flags_and_cond_reads(
                    design,
                    f,
                    enclosing_reads,
                    &mut out.index_stmts,
                    &mut out.local_stmts,
                    &mut out.stmt_reads,
                );
            }
        }
        Stmt::Fork { branches, .. } => {
            for b in branches {
                walk_stmt_reads(design, b, enclosing_reads, None, out);
            }
        }
        Stmt::WaitCond { body, .. }
        | Stmt::DynamicEventWait { body, .. }
        | Stmt::Foreach { body, .. }
        | Stmt::DoWhile { body, .. }
        | Stmt::CycleDelay { body, .. } => {
            walk_stmt_reads(design, body, enclosing_reads, None, out);
        }
        Stmt::DpiCall { args, .. } => {
            for a in args {
                if let Some(e) = &a.expr {
                    let _ = expr_flags_and_cond_reads(
                        design,
                        e,
                        enclosing_reads,
                        &mut out.index_stmts,
                        &mut out.local_stmts,
                        &mut out.stmt_reads,
                    );
                }
                if let Some(t) = &a.target {
                    let _ = lhs_flags_and_cond_reads(
                        design,
                        t,
                        enclosing_reads,
                        &mut out.index_stmts,
                        &mut out.local_stmts,
                        &mut out.stmt_reads,
                    );
                }
            }
        }
    }
}

fn build_stmt_attribution_index(design: &SimDesign) -> StmtAttributionIndex {
    let mut out = StmtAttributionIndex {
        stmt_reads: BTreeMap::new(),
        index_stmts: BTreeSet::new(),
        local_stmts: BTreeSet::new(),
    };
    for proc_decl in &design.processes {
        walk_stmt_reads(design, &proc_decl.body, &[], None, &mut out);
    }
    for sub in &design.subroutines {
        walk_stmt_reads(design, &sub.body, &[], None, &mut out);
    }
    out
}

/// Registers [`SimDesign`] files, signals, declaration spans, and static drivers into a [`svrun_wavedb::WaveDb`].
pub fn register_design_into_wavedb(
    design: &SimDesign,
    db: &mut svrun_wavedb::WaveDb,
) -> svrun_wavedb::WaveDbResult<()> {
    db.set_version(format!("svrun {}", env!("CARGO_PKG_VERSION")));
    db.set_files_with_unknown_slot(design.files.clone());

    for sig in &design.signals {
        let spec = svrun_wavedb::WaveSignalSpec::new(&sig.full_path, sig.width)
            .with_signed(sig.signed)
            .with_four_state(sig.four_state)
            .with_is_net(sig.is_net)
            .with_decl_loc(to_wavedb_loc_opt(design.signal_loc(sig.id)))
            .with_init(logic4_to_wave_value(&sig.init, false));
        let _ = db.add_signal(spec)?;
    }

    for sig in &design.signals {
        let wave_sig = svrun_wavedb::WaveSignalId(sig.id.0);
        for pid in design.drivers_of(sig.id) {
            if let Some(proc_decl) = design.process(pid) {
                let reads = proc_decl
                    .reads
                    .iter()
                    .copied()
                    .filter(|&r| r != sig.id)
                    .map(|r| svrun_wavedb::WaveSignalId(r.0))
                    .collect();
                let driver = svrun_wavedb::StaticDriver {
                    process: proc_decl.name.clone(),
                    loc: to_wavedb_loc_opt(design.process_loc(pid)),
                    reads,
                    condition_hint: None,
                };
                db.add_static_driver(wave_sig, driver)?;
            }
        }
    }
    Ok(())
}

fn convert_write_attribution(
    db: &svrun_wavedb::WaveDb,
    proc_names: &[String],
    proc_reads: &[Vec<SignalId>],
    stmt_index: &StmtAttributionIndex,
    signal_is_net: &[bool],
    attr: &WriteAttribution,
    value_at_write: Option<&svrun_wavedb::WaveValue>,
) -> svrun_wavedb::DriverAttribution {
    let is_external = attr.process.0 == u32::MAX;
    let process = if is_external {
        "<external>".to_string()
    } else {
        proc_names
            .get(attr.process.0 as usize)
            .cloned()
            .unwrap_or_else(|| format!("proc#{}", attr.process.0))
    };

    let mut read_ids: Vec<SignalId> = Vec::new();
    if !is_external {
        if let Some(sid) = attr.stmt_id {
            if let Some(s_reads) = stmt_index.stmt_reads.get(&sid) {
                read_ids.extend(s_reads.iter().copied());
            }
            if stmt_index.local_stmts.contains(&sid) || !stmt_index.stmt_reads.contains_key(&sid) {
                if let Some(p_reads) = proc_reads.get(attr.process.0 as usize) {
                    read_ids.extend(p_reads.iter().copied());
                }
            }
        } else if let Some(p_reads) = proc_reads.get(attr.process.0 as usize) {
            read_ids.extend(p_reads.iter().copied());
        }
    }
    read_ids.retain(|&r| r != attr.signal);
    read_ids.sort_unstable();
    read_ids.dedup();
    let reads: Vec<svrun_wavedb::WaveSignalId> = read_ids
        .into_iter()
        .map(|r| svrun_wavedb::WaveSignalId(r.0))
        .collect();

    let branches = attr
        .branches
        .iter()
        .map(|b| svrun_wavedb::BranchOutcome {
            loc: to_wavedb_loc(b.loc),
            kind: to_wavedb_branch_kind(b.kind),
            condition: b.condition.clone(),
            evaluated: b.evaluated.clone(),
            taken: b.taken,
        })
        .collect();

    let sig_id = svrun_wavedb::WaveSignalId(attr.signal.0);
    let wave_val = value_at_write
        .cloned()
        .or_else(|| db.value_at_delta(sig_id, attr.time, attr.delta));
    let x_injection = wave_val.and_then(|val| {
        if val.is_known() {
            return None;
        }
        if is_external {
            return Some(svrun_wavedb::XInjectionKind::ForceX);
        }
        if val.has_z() && !val.has_x() {
            return Some(svrun_wavedb::XInjectionKind::UndrivenZ);
        }
        if let Some(sid) = attr.stmt_id {
            if stmt_index.index_stmts.contains(&sid) {
                let all_reads_known = reads.iter().all(|&up_id| {
                    db.value_at_delta(up_id, attr.time, attr.delta)
                        .is_none_or(|v| v.is_known())
                });
                if all_reads_known {
                    return Some(svrun_wavedb::XInjectionKind::XIndex);
                }
            }
        }
        let is_net = signal_is_net
            .get(attr.signal.0 as usize)
            .copied()
            .unwrap_or(false);
        if is_net && val.has_x() {
            let all_reads_known = reads.iter().all(|&up_id| {
                db.value_at_delta(up_id, attr.time, attr.delta)
                    .is_none_or(|v| v.is_known())
            });
            if all_reads_known {
                return Some(svrun_wavedb::XInjectionKind::TristateContention);
            }
        }
        None
    });

    svrun_wavedb::DriverAttribution {
        time: attr.time,
        delta: attr.delta,
        signal: sig_id,
        process,
        stmt_id: attr.stmt_id.map(|s| s.0),
        loc: attr.loc.and_then(to_wavedb_loc_opt),
        branches,
        reads,
        x_injection,
    }
}

fn record_or_merge_attribution(
    db: &mut svrun_wavedb::WaveDb,
    mut attr: svrun_wavedb::DriverAttribution,
    is_net: bool,
    val_has_x: bool,
    overwrite_var: bool,
) -> svrun_wavedb::WaveDbResult<()> {
    if !is_net && overwrite_var {
        return db.record_attribution(attr);
    }
    let existing = db
        .attribution_at(attr.signal, attr.time, attr.delta)
        .filter(|a| a.time == attr.time && a.delta == attr.delta)
        .cloned();
    if let Some(mut prev) = existing {
        if !prev
            .process
            .split(", ")
            .any(|existing_proc| existing_proc == attr.process)
        {
            if !prev.process.is_empty() && !attr.process.is_empty() {
                prev.process.push_str(", ");
            }
            prev.process.push_str(&attr.process);
        }
        if prev.stmt_id.is_none() {
            prev.stmt_id = attr.stmt_id;
        }
        if prev.loc.is_none() {
            prev.loc = attr.loc;
        }
        for b in attr.branches.drain(..) {
            if !prev.branches.contains(&b) {
                prev.branches.push(b);
            }
        }
        for r in attr.reads {
            if !prev.reads.contains(&r) {
                prev.reads.push(r);
            }
        }
        prev.reads.sort_unstable();
        prev.reads.dedup();
        if is_net && val_has_x {
            prev.x_injection = Some(svrun_wavedb::XInjectionKind::TristateContention);
        } else if prev.x_injection.is_none() {
            prev.x_injection = attr.x_injection;
        }
        db.record_attribution(prev)
    } else {
        db.record_attribution(attr)
    }
}

struct PendingSample {
    time: u64,
    signal: SignalId,
    value: svrun_wavedb::WaveValue,
    committed_delta: Option<u32>,
}

struct WaveDbSinkInner {
    db: svrun_wavedb::WaveDb,
    initialized: bool,
    current_time: u64,
    collect_attribution: bool,
    proc_names: Vec<String>,
    proc_reads: Vec<Vec<SignalId>>,
    signal_init: Vec<Logic4>,
    signal_is_net: Vec<bool>,
    stmt_index: StmtAttributionIndex,
    pending: Option<PendingSample>,
    next_fallback_delta: BTreeMap<(SignalId, u64), u32>,
    fallback_floor: BTreeMap<(SignalId, u64), u32>,
}

impl Default for WaveDbSinkInner {
    fn default() -> Self {
        Self {
            db: svrun_wavedb::WaveDb::new(),
            initialized: false,
            current_time: 0,
            collect_attribution: false,
            proc_names: Vec::new(),
            proc_reads: Vec::new(),
            signal_init: Vec::new(),
            signal_is_net: Vec::new(),
            stmt_index: StmtAttributionIndex {
                stmt_reads: BTreeMap::new(),
                index_stmts: BTreeSet::new(),
                local_stmts: BTreeSet::new(),
            },
            pending: None,
            next_fallback_delta: BTreeMap::new(),
            fallback_floor: BTreeMap::new(),
        }
    }
}

impl WaveDbSinkInner {
    fn alloc_fallback_delta(&mut self, sig: SignalId, time: u64) -> u32 {
        let entry = self.next_fallback_delta.entry((sig, time)).or_insert(0);
        let d = *entry;
        let next = d.saturating_add(1);
        *entry = next;
        let floor = self.fallback_floor.entry((sig, time)).or_insert(0);
        if next > *floor {
            *floor = next;
        }
        d
    }

    fn note_delta(&mut self, sig: SignalId, time: u64, delta: u32) {
        let entry = self.next_fallback_delta.entry((sig, time)).or_insert(0);
        let next = delta.saturating_add(1);
        if next > *entry {
            *entry = next;
        }
    }

    fn flush_pending(&mut self) -> svrun_wavedb::WaveDbResult<()> {
        if let Some(p) = self.pending.take() {
            if p.committed_delta.is_none() {
                let delta = self.alloc_fallback_delta(p.signal, p.time);
                self.db.record_sample(
                    svrun_wavedb::WaveSignalId(p.signal.0),
                    p.time,
                    delta,
                    p.value,
                )?;
            }
        }
        Ok(())
    }
}

/// Thread-safe live [`TraceSink`] populating a [`svrun_wavedb::WaveDb`] with exact `(time, delta)`
/// samples and dynamic write/branch attributions.
#[derive(Clone, Default)]
pub struct SharedWaveDbSink {
    inner: Arc<Mutex<WaveDbSinkInner>>,
    attr_enabled: Arc<AtomicBool>,
}

impl std::fmt::Debug for SharedWaveDbSink {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("SharedWaveDbSink")
            .field(
                "attr_enabled",
                &self.attr_enabled.load(AtomicOrdering::Relaxed),
            )
            .finish_non_exhaustive()
    }
}

impl SharedWaveDbSink {
    /// Creates a new [`SharedWaveDbSink`] with attribution disabled by default.
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    /// Creates a new [`SharedWaveDbSink`] with explicit attribution collection setting.
    #[must_use]
    pub fn with_attribution(enabled: bool) -> Self {
        let inner = WaveDbSinkInner {
            collect_attribution: enabled,
            ..WaveDbSinkInner::default()
        };
        Self {
            inner: Arc::new(Mutex::new(inner)),
            attr_enabled: Arc::new(AtomicBool::new(enabled)),
        }
    }

    /// Returns a consistent [`svrun_wavedb::WaveDb`] snapshot overlaid with live `force` flags from `state`.
    #[must_use]
    pub fn snapshot_with_live_state(
        &self,
        current_time: u64,
        state: &StateBuffer,
    ) -> svrun_wavedb::WaveDb {
        let mut db = match self.inner.lock() {
            Ok(mut guard) => {
                let _ = guard.flush_pending();
                guard.db.clone()
            }
            Err(_) => return svrun_wavedb::WaveDb::new(),
        };
        db.set_end_time(current_time);
        for sig_idx in 0..db.signal_count() {
            if state.is_forced(sig_idx) {
                let wave_id = svrun_wavedb::WaveSignalId(sig_idx as u32);
                let live_val = state
                    .read(sig_idx)
                    .map(|v| logic4_to_wave_value(&v, true))
                    .or_else(|| {
                        db.value_at(wave_id, current_time)
                            .map(|v| v.with_forced(true))
                    });
                if let Some(val) = live_val {
                    if let Some(sample) = db.sample_at(wave_id, current_time).cloned() {
                        if sample.time == current_time {
                            let _ = db.record_sample(wave_id, sample.time, sample.delta, val);
                        } else {
                            let _ = db.record_sample(wave_id, current_time, 0, val);
                        }
                    } else {
                        let _ = db.record_sample(wave_id, current_time, 0, val);
                    }
                }
            }
        }
        db
    }
}

impl TraceSink for SharedWaveDbSink {
    fn on_header(&mut self, design: &SimDesign) -> SimResult<()> {
        let Ok(mut g) = self.inner.lock() else {
            return Ok(());
        };
        if g.initialized {
            return Ok(());
        }
        register_design_into_wavedb(design, &mut g.db).map_err(map_wavedb_error)?;
        g.proc_names = design.processes.iter().map(|p| p.name.clone()).collect();
        g.proc_reads = design.processes.iter().map(|p| p.reads.clone()).collect();
        g.signal_init = design.signals.iter().map(|s| s.init.clone()).collect();
        g.signal_is_net = design.signals.iter().map(|s| s.is_net).collect();
        g.stmt_index = build_stmt_attribution_index(design);
        g.initialized = true;
        Ok(())
    }

    fn on_initial(&mut self, values: &[(SignalId, Logic4)]) -> SimResult<()> {
        let Ok(mut g) = self.inner.lock() else {
            return Ok(());
        };
        for (sig, val) in values {
            let differs = g
                .signal_init
                .get(sig.0 as usize)
                .is_none_or(|init| init != val);
            if differs {
                g.note_delta(*sig, 0, 0);
                g.db.record_sample(
                    svrun_wavedb::WaveSignalId(sig.0),
                    0,
                    0,
                    logic4_to_wave_value(val, false),
                )
                .map_err(map_wavedb_error)?;
            }
        }
        Ok(())
    }

    fn on_time(&mut self, time: u64) -> SimResult<()> {
        let Ok(mut g) = self.inner.lock() else {
            return Ok(());
        };
        g.flush_pending().map_err(map_wavedb_error)?;
        g.current_time = time;
        g.db.set_end_time(time);
        Ok(())
    }

    fn on_change(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        let Ok(mut g) = self.inner.lock() else {
            return Ok(());
        };
        g.flush_pending().map_err(map_wavedb_error)?;
        let time = g.current_time;
        g.pending = Some(PendingSample {
            time,
            signal,
            value: logic4_to_wave_value(value, false),
            committed_delta: None,
        });
        Ok(())
    }

    fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
        let Ok(mut g) = self.inner.lock() else {
            return Ok(());
        };
        g.flush_pending().map_err(map_wavedb_error)?;
        g.db.set_end_time(end_time);
        Ok(())
    }

    fn wants_attribution(&self) -> bool {
        self.attr_enabled.load(AtomicOrdering::Relaxed)
    }

    fn on_write_attribution(&mut self, attr: &WriteAttribution) {
        if !self.wants_attribution() {
            return;
        }
        let Ok(mut g) = self.inner.lock() else {
            return;
        };
        if !g.collect_attribution {
            return;
        }

        let mut val_for_attr: Option<svrun_wavedb::WaveValue> = None;
        let mut overwrite_var = true;
        let floor = g
            .fallback_floor
            .get(&(attr.signal, attr.time))
            .copied()
            .unwrap_or(0);
        let mut effective_delta = attr.delta.max(floor);
        let matches_pending = g
            .pending
            .as_ref()
            .is_some_and(|p| p.signal == attr.signal && p.time == attr.time);
        if matches_pending {
            if let Some(mut p) = g.pending.take() {
                let first_for_change = p.committed_delta.is_none();
                if first_for_change {
                    let _ = g.db.record_sample(
                        svrun_wavedb::WaveSignalId(p.signal.0),
                        p.time,
                        effective_delta,
                        p.value.clone(),
                    );
                    g.note_delta(p.signal, p.time, effective_delta);
                    p.committed_delta = Some(effective_delta);
                } else if let Some(d) = p.committed_delta {
                    effective_delta = d;
                }
                val_for_attr = Some(p.value.clone());
                g.pending = Some(p);
                overwrite_var = first_for_change;
            }
        } else {
            let _ = g.flush_pending();
        }

        let is_net = g
            .signal_is_net
            .get(attr.signal.0 as usize)
            .copied()
            .unwrap_or(false);
        let mut converted = convert_write_attribution(
            &g.db,
            &g.proc_names,
            &g.proc_reads,
            &g.stmt_index,
            &g.signal_is_net,
            attr,
            val_for_attr.as_ref(),
        );
        converted.delta = effective_delta;
        let val_has_x = val_for_attr
            .as_ref()
            .is_some_and(svrun_wavedb::WaveValue::has_x)
            || g.db
                .value_at_delta(converted.signal, attr.time, effective_delta)
                .is_some_and(|v| v.has_x());
        let _ = record_or_merge_attribution(&mut g.db, converted, is_net, val_has_x, overwrite_var);
    }
}

/// Stateless converter building a [`svrun_wavedb::WaveDb`] from recorded [`TraceEvent`]s and
/// [`WriteAttribution`]s alongside [`SimDesign`] metadata.
#[must_use]
pub fn build_wavedb(
    design: &SimDesign,
    events: &[TraceEvent],
    attributions: &[WriteAttribution],
    end_time: u64,
) -> svrun_wavedb::WaveDb {
    build_wavedb_impl(design, events, attributions, None, end_time)
}

/// Stateless converter building a [`svrun_wavedb::WaveDb`] using exact per-event attribution
/// counts recorded by [`crate::trace::MemoryTraceSink::event_attr_counts`].
#[must_use]
pub fn build_wavedb_with_event_counts(
    design: &SimDesign,
    events: &[TraceEvent],
    attributions: &[WriteAttribution],
    event_attr_counts: &[usize],
    end_time: u64,
) -> svrun_wavedb::WaveDb {
    build_wavedb_impl(
        design,
        events,
        attributions,
        Some(event_attr_counts),
        end_time,
    )
}

fn build_wavedb_impl(
    design: &SimDesign,
    events: &[TraceEvent],
    attributions: &[WriteAttribution],
    event_attr_counts: Option<&[usize]>,
    end_time: u64,
) -> svrun_wavedb::WaveDb {
    let mut db = svrun_wavedb::WaveDb::new();
    let _ = register_design_into_wavedb(design, &mut db);
    db.set_end_time(end_time);

    let proc_names: Vec<String> = design.processes.iter().map(|p| p.name.clone()).collect();
    let proc_reads: Vec<Vec<SignalId>> = design.processes.iter().map(|p| p.reads.clone()).collect();
    let signal_is_net: Vec<bool> = design.signals.iter().map(|s| s.is_net).collect();
    let stmt_index = build_stmt_attribution_index(design);

    // Leading `time == 0` events in `SignalId(0..N)` order represent `on_initial`.
    let sig_count = design.signals.len();
    let mut init_prefix = 0usize;
    while init_prefix < events.len()
        && init_prefix < sig_count
        && events[init_prefix].time == 0
        && events[init_prefix].signal.0 as usize == init_prefix
    {
        let ev = &events[init_prefix];
        if ev.value != design.signals[init_prefix].init {
            let _ = db.record_sample(
                svrun_wavedb::WaveSignalId(ev.signal.0),
                0,
                0,
                logic4_to_wave_value(&ev.value, false),
            );
        }
        init_prefix += 1;
    }

    let mut attr_idx = 0usize;
    let mut next_delta: BTreeMap<(SignalId, u64), u32> = BTreeMap::new();
    let mut fallback_floor: BTreeMap<(SignalId, u64), u32> = BTreeMap::new();
    let tail_events = &events[init_prefix..];
    let tail_counts = event_attr_counts
        .filter(|c| c.len() == events.len())
        .map(|c| &c[init_prefix..]);

    for (ev_pos, ev) in tail_events.iter().enumerate() {
        let exact_count = tail_counts.map(|c| c[ev_pos]);
        let (delta, max_attrs_for_event, raw_delta) = match exact_count {
            Some(0) => {
                let entry = next_delta.entry((ev.signal, ev.time)).or_insert(0);
                let d = *entry;
                let next = d.saturating_add(1);
                *entry = next;
                let floor = fallback_floor.entry((ev.signal, ev.time)).or_insert(0);
                if next > *floor {
                    *floor = next;
                }
                (d, 0usize, 0u32)
            }
            Some(count) => {
                while attr_idx < attributions.len() && attributions[attr_idx].time < ev.time {
                    attr_idx += 1;
                }
                let has_matching = attr_idx < attributions.len()
                    && attributions[attr_idx].time == ev.time
                    && attributions[attr_idx].signal == ev.signal;
                if has_matching {
                    let raw_d = attributions[attr_idx].delta;
                    let floor = fallback_floor
                        .get(&(ev.signal, ev.time))
                        .copied()
                        .unwrap_or(0);
                    let d = raw_d.max(floor);
                    let entry = next_delta.entry((ev.signal, ev.time)).or_insert(0);
                    let next = d.saturating_add(1);
                    if next > *entry {
                        *entry = next;
                    }
                    (d, count, raw_d)
                } else {
                    let entry = next_delta.entry((ev.signal, ev.time)).or_insert(0);
                    let d = *entry;
                    let next = d.saturating_add(1);
                    *entry = next;
                    let floor = fallback_floor.entry((ev.signal, ev.time)).or_insert(0);
                    if next > *floor {
                        *floor = next;
                    }
                    (d, 0usize, 0u32)
                }
            }
            None => {
                while attr_idx < attributions.len() && attributions[attr_idx].time < ev.time {
                    attr_idx += 1;
                }
                let has_matching_attr = attr_idx < attributions.len()
                    && attributions[attr_idx].time == ev.time
                    && attributions[attr_idx].signal == ev.signal;
                if has_matching_attr {
                    let raw_d = attributions[attr_idx].delta;
                    let floor = fallback_floor
                        .get(&(ev.signal, ev.time))
                        .copied()
                        .unwrap_or(0);
                    let d = raw_d.max(floor);
                    let entry = next_delta.entry((ev.signal, ev.time)).or_insert(0);
                    let next = d.saturating_add(1);
                    if next > *entry {
                        *entry = next;
                    }
                    let cur_delta_attrs = attributions[attr_idx..]
                        .iter()
                        .take_while(|a| {
                            a.time == ev.time && a.signal == ev.signal && a.delta == raw_d
                        })
                        .count();
                    let remaining_same_sig_events = tail_events[ev_pos + 1..]
                        .iter()
                        .take_while(|e| e.time == ev.time)
                        .filter(|e| e.signal == ev.signal)
                        .count();
                    let later_delta_attrs = attributions[attr_idx..]
                        .iter()
                        .take_while(|a| a.time == ev.time)
                        .filter(|a| a.signal == ev.signal && a.delta > raw_d)
                        .count();
                    let reserve_for_later_same_delta =
                        remaining_same_sig_events.saturating_sub(later_delta_attrs);
                    let max_attrs = cur_delta_attrs
                        .saturating_sub(reserve_for_later_same_delta)
                        .max(1);
                    (d, max_attrs, raw_d)
                } else {
                    let entry = next_delta.entry((ev.signal, ev.time)).or_insert(0);
                    let d = *entry;
                    let next = d.saturating_add(1);
                    *entry = next;
                    let floor = fallback_floor.entry((ev.signal, ev.time)).or_insert(0);
                    if next > *floor {
                        *floor = next;
                    }
                    (d, 0usize, 0u32)
                }
            }
        };

        let wval = logic4_to_wave_value(&ev.value, false);
        let _ = db.record_sample(
            svrun_wavedb::WaveSignalId(ev.signal.0),
            ev.time,
            delta,
            wval.clone(),
        );

        let mut consumed = 0usize;
        let mut first_for_event = true;
        while consumed < max_attrs_for_event
            && attr_idx < attributions.len()
            && attributions[attr_idx].time == ev.time
            && attributions[attr_idx].signal == ev.signal
            && (exact_count.is_some() || attributions[attr_idx].delta == raw_delta)
        {
            let a = &attributions[attr_idx];
            let is_net = signal_is_net
                .get(a.signal.0 as usize)
                .copied()
                .unwrap_or(false);
            let mut converted = convert_write_attribution(
                &db,
                &proc_names,
                &proc_reads,
                &stmt_index,
                &signal_is_net,
                a,
                Some(&wval),
            );
            converted.delta = delta;
            let _ = record_or_merge_attribution(
                &mut db,
                converted,
                is_net,
                wval.has_x(),
                first_for_event,
            );
            first_for_event = false;
            consumed += 1;
            attr_idx += 1;
        }
    }
    db
}

/// Builds a [`svrun_wavedb::WaveDb`] purely from live [`StateBuffer`] values and [`SimDesign`]
/// static metadata (used when trace recording was disabled).
#[must_use]
pub fn build_live_wavedb(
    design: &SimDesign,
    state: &StateBuffer,
    current_time: u64,
) -> svrun_wavedb::WaveDb {
    let mut db = svrun_wavedb::WaveDb::new();
    let _ = register_design_into_wavedb(design, &mut db);
    db.set_end_time(current_time);
    for (idx, sig) in design.signals.iter().enumerate() {
        let forced = state.is_forced(idx);
        if let Some(val) = state.read(idx) {
            if forced || val != sig.init {
                let _ = db.record_sample(
                    svrun_wavedb::WaveSignalId(sig.id.0),
                    current_time,
                    0,
                    logic4_to_wave_value(&val, forced),
                );
            }
        }
    }
    db
}

/// Synchronizes a [`UiBridge`] viewport, watched signals, cone highlight, and annotations
/// from any [`svrun_wavedb::EvidencePacket`].
pub fn sync_ui_from_evidence(
    ui: &mut dyn UiBridge,
    packet: &svrun_wavedb::EvidencePacket,
) -> UiState {
    match &packet.payload {
        svrun_wavedb::EvidencePayload::InspectState(p) => {
            let paths: Vec<String> = p.signals.iter().map(|s| s.path.clone()).collect();
            let ann = p.signals.iter().find(|s| s.has_x || s.has_z).map(|s| {
                (
                    p.time,
                    Some(s.path.clone()),
                    format!("{} = {}", s.path, s.value),
                    AnnotationSeverity::Warning,
                )
            });
            ui.focus_causal_evidence(
                Some("waveform"),
                p.time.saturating_sub(20),
                p.time.saturating_add(20),
                Some(p.time),
                None,
                paths,
                Vec::new(),
                ann,
            )
        }
        svrun_wavedb::EvidencePayload::ActiveDriverCone(p) => {
            let chain_paths: Vec<String> = p.chain.iter().map(|n| n.path.clone()).collect();
            let min_t = p
                .chain
                .iter()
                .map(|n| n.time)
                .min()
                .unwrap_or(p.query_time)
                .min(p.query_time);
            let max_t = p
                .chain
                .iter()
                .map(|n| n.time)
                .max()
                .unwrap_or(p.query_time)
                .max(p.query_time);
            let label = if p.root_causes.is_empty() {
                format!("Driver cone for {}", p.target)
            } else {
                format!(
                    "Driver cone for {} (roots: {})",
                    p.target,
                    p.root_causes.join(", ")
                )
            };
            ui.focus_causal_evidence(
                Some("cone"),
                min_t,
                max_t.max(min_t.saturating_add(1)),
                Some(p.query_time),
                None,
                chain_paths.clone(),
                chain_paths,
                Some((
                    p.query_time,
                    Some(p.target.clone()),
                    label,
                    AnnotationSeverity::Info,
                )),
            )
        }
        svrun_wavedb::EvidencePayload::FindXOrigin(p) => {
            if !p.found {
                return ui.focus_causal_evidence(
                    Some("cone"),
                    p.query_time.saturating_sub(20),
                    p.query_time.saturating_add(20),
                    Some(p.query_time),
                    None,
                    vec![p.target.clone()],
                    Vec::new(),
                    None,
                );
            }
            let chain_paths: Vec<String> = p.chain.iter().map(|s| s.signal.clone()).collect();
            let origin_t = p.origin_time.unwrap_or(p.query_time);
            let origin_sig = p.origin_signal.clone().unwrap_or_else(|| p.target.clone());
            let mut label = format!(
                "X origin ({}) on {}",
                p.injection_kind.as_deref().unwrap_or("unknown_origin"),
                origin_sig
            );
            if let Some(loc) = &p.origin_loc {
                label.push_str(" @ ");
                label.push_str(loc);
            }
            ui.focus_causal_evidence(
                Some("cone"),
                origin_t.min(p.query_time),
                origin_t
                    .max(p.query_time)
                    .max(origin_t.min(p.query_time).saturating_add(1)),
                Some(origin_t),
                Some(p.query_time),
                chain_paths.clone(),
                chain_paths,
                Some((origin_t, Some(origin_sig), label, AnnotationSeverity::Error)),
            )
        }
        svrun_wavedb::EvidencePayload::QueryWaveWindow(p) => {
            let sig_paths: Vec<String> = p.signals.iter().map(|s| s.path.clone()).collect();
            let first_stall = p.stall_intervals.first();
            let mut state = ui.focus_causal_evidence(
                Some("waveform"),
                p.t_start,
                p.t_end.max(p.t_start),
                first_stall.map(|s| s.t_start),
                first_stall.map(|s| s.t_end),
                sig_paths,
                Vec::new(),
                None,
            );
            for stall in p.stall_intervals.iter().take(8) {
                state = ui.apply(UiCommand::AddAnnotation {
                    time: stall.t_start,
                    signal_path: Some(stall.signal.clone()),
                    label: format!(
                        "{}: {} ({} cycles)",
                        stall.label, stall.value_or_cond, stall.cycles
                    ),
                    severity: AnnotationSeverity::Warning,
                });
            }
            state
        }
        svrun_wavedb::EvidencePayload::DiffTraces(p) => {
            let Some(td) = p.t_div else {
                return ui.apply(UiCommand::SetPanel("waveform".to_string()));
            };
            let mut signals: Vec<String> =
                p.divergences.iter().map(|d| d.dut_signal.clone()).collect();
            let cone_paths: Vec<String> =
                p.local_causal_cone.iter().map(|n| n.path.clone()).collect();
            for c in &cone_paths {
                if !signals.contains(c) {
                    signals.push(c.clone());
                }
            }
            let secondary = p.x_origin_summary.as_ref().and_then(|x| x.origin_time);
            let ann = if let Some(xg) = p.x_guard_violations.first() {
                Some((
                    xg.time,
                    Some(xg.dut_signal.clone()),
                    format!(
                        "2-state X-guard violation: {} -> {} ({})",
                        xg.dut_signal, xg.ref_signal, xg.dut_value
                    ),
                    AnnotationSeverity::Error,
                ))
            } else {
                p.divergences.first().map(|d| {
                    (
                        d.time,
                        Some(d.dut_signal.clone()),
                        format!(
                            "Divergence at t={}: ref={} dut={}",
                            d.time, d.ref_value, d.dut_value
                        ),
                        AnnotationSeverity::Error,
                    )
                })
            };
            ui.focus_causal_evidence(
                Some("waveform"),
                td.saturating_sub(20),
                td.saturating_add(20),
                Some(td),
                secondary,
                signals,
                cone_paths,
                ann,
            )
        }
    }
}
