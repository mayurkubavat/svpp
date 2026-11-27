//! Agentic temporal query, causality cone backtracing, counterfactual probing, and action journal.
//!
//! This module has **zero dependency on `svlang`** and operates solely on `svrun`'s
//! own [`SimDesign`], [`TraceEvent`], and [`Logic4`] types. It powers both the
//! optional MCP server (`svrun mcp`) and future interactive GUI (`apps/svrun-studio`).

use std::collections::{BTreeMap, BTreeSet};

use crate::ir::{EdgeKind, ProcessId, SignalId, SimDesign};
use crate::scheduler::StopReason;
use crate::trace::TraceEvent;
use crate::value::{Bit4, Logic4};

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
