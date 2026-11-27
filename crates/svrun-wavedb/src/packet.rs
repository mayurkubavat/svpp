//! Bounded `svrun.evidence/1` Evidence Packet schema, deterministic pure-`std`
//! JSON serialization, optional `serde_json::Value` export, and 4-stage compaction.

use std::fmt::Write as _;

use crate::model::WhatIfSummary;

/// Schema version tag emitted on every [`EvidencePacket`].
pub const EVIDENCE_SCHEMA_V1: &str = "svrun.evidence/1";

/// Machine-readable Evidence Packet seam kind.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum EvidenceKind {
    /// Seam 1: `inspect_state`.
    InspectState,
    /// Seam 2: `active_driver_cone`.
    ActiveDriverCone,
    /// Seam 3: `find_x_origin`.
    FindXOrigin,
    /// Seam 4: `query_wave_window`.
    QueryWaveWindow,
    /// Seam 5: `diff_traces`.
    DiffTraces,
}

impl EvidenceKind {
    /// Lowercase wire string used in `"kind"` of `svrun.evidence/1` JSON.
    #[must_use]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::InspectState => "inspect_state",
            Self::ActiveDriverCone => "active_driver_cone",
            Self::FindXOrigin => "find_x_origin",
            Self::QueryWaveWindow => "query_wave_window",
            Self::DiffTraces => "diff_traces",
        }
    }
}

/// Serialized branch outcome entry inside an Evidence Packet.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PacketBranchOutcome {
    /// Optional `"file:line"` source location.
    pub loc: Option<String>,
    /// Branch construct kind (`"if"`, `"case"`, `"ternary"`).
    pub kind: String,
    /// Source predicate condition expression.
    pub condition: String,
    /// Evaluated condition value string.
    pub evaluated: String,
    /// Whether this branch was taken.
    pub taken: bool,
}

/// Signal state entry produced by Seam 1 (`inspect_state`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InspectSignalEntry {
    /// Hierarchical signal path.
    pub path: String,
    /// Signal width in bits.
    pub width: u32,
    /// Compact SystemVerilog or typed value representation.
    pub value: String,
    /// Optional hexadecimal value string.
    pub hex: Option<String>,
    /// True if any bit is `X`.
    pub has_x: bool,
    /// True if any bit is `Z`.
    pub has_z: bool,
    /// Total count of `X`/`Z` bits.
    pub xz_bit_count: u32,
    /// Ascending indices of `X`/`Z` bits (bounded).
    pub xz_bits: Vec<u32>,
    /// True if overridden by procedural `force`.
    pub forced: bool,
    /// Timestamp of the settled sample (`0` if initial state).
    pub sample_time: u64,
}

/// Payload for Seam 1 (`inspect_state`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InspectStatePayload {
    /// Query timestamp.
    pub time: u64,
    /// Caller scope/glob query string.
    pub query: String,
    /// Total matching signals in the database.
    pub total_matched: usize,
    /// Number of signals included in `signals`.
    pub returned: usize,
    /// Count of matched signals containing `X`.
    pub x_count: usize,
    /// Count of matched signals containing `Z`.
    pub z_count: usize,
    /// Count of matched signals currently forced.
    pub forced_count: usize,
    /// Signal state records.
    pub signals: Vec<InspectSignalEntry>,
}

/// Driver cone node produced by Seam 2 (`active_driver_cone`) and embedded in Seam 5.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DriverConeNode {
    /// Hop depth from target signal (`0` = target).
    pub depth: usize,
    /// Signal hierarchical path.
    pub path: String,
    /// Sample timestamp observed for this node.
    pub time: u64,
    /// Sample delta cycle observed for this node.
    pub delta: u32,
    /// Formatted signal value.
    pub value: String,
    /// True if value has `X`.
    pub has_x: bool,
    /// True if value has `Z`.
    pub has_z: bool,
    /// True if value is forced.
    pub forced: bool,
    /// Attribution source (`"dynamic"`, `"static_fallback"`, `"primary_or_unattributed"`).
    pub source: String,
    /// Driving process name if attributed.
    pub process: Option<String>,
    /// Statement ID if dynamically attributed.
    pub stmt_id: Option<u32>,
    /// Source location (`"file:line"`) if available.
    pub loc: Option<String>,
    /// Evaluated branch predicates active at this write.
    pub branches: Vec<PacketBranchOutcome>,
    /// Upstream signal paths read by this driver.
    pub upstream: Vec<String>,
}

/// Payload for Seam 2 (`active_driver_cone`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ActiveDriverConePayload {
    /// Target signal hierarchical path.
    pub target: String,
    /// Query timestamp.
    pub query_time: u64,
    /// Maximum traversal depth requested.
    pub max_depth: usize,
    /// Deterministic FNV-1a 64-bit hash over the ordered cone.
    pub cone_hash: String,
    /// Leaf root-cause signal paths in deterministic order.
    pub root_causes: Vec<String>,
    /// Ordered backward causality chain.
    pub chain: Vec<DriverConeNode>,
    /// Optional counterfactual `what_if` comparison summary.
    pub what_if: Option<WhatIfSummary>,
}

/// Single step in the backward X-origin trace (Seam 3).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct XOriginStep {
    /// Hop depth from the queried target signal (`0` = target).
    pub depth: usize,
    /// Hierarchical signal path.
    pub signal: String,
    /// Exact X-birth timestamp for this signal.
    pub time: u64,
    /// Exact X-birth delta cycle for this signal.
    pub delta: u32,
    /// Formatted value at X-birth.
    pub value: String,
    /// True if value contains `X`.
    pub has_x: bool,
    /// True if value contains `Z`.
    pub has_z: bool,
    /// Driving process at X-birth if known.
    pub process: Option<String>,
    /// Statement ID at X-birth if known.
    pub stmt_id: Option<u32>,
    /// Source location (`"file:line"`) at X-birth if known.
    pub loc: Option<String>,
    /// Active evaluated branch predicates at X-birth.
    pub branches: Vec<PacketBranchOutcome>,
    /// Upstream read inputs that also carried `X`/`Z` at X-birth.
    pub x_inputs: Vec<String>,
}

/// Payload for Seam 3 (`find_x_origin`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FindXOriginPayload {
    /// Queried target signal path.
    pub target: String,
    /// Query timestamp.
    pub query_time: u64,
    /// True when an `X`/`Z` state was present at `query_time` and traced.
    pub found: bool,
    /// Target signal value at `query_time`.
    pub target_value: String,
    /// Root signal where the unknown originated.
    pub origin_signal: Option<String>,
    /// Exact timestamp of first `X`-birth at origin.
    pub origin_time: Option<u64>,
    /// Exact delta cycle of first `X`-birth at origin.
    pub origin_delta: Option<u32>,
    /// Formatted value at origin `X`-birth.
    pub origin_value: Option<String>,
    /// Machine-readable classification of the X injection mechanism.
    pub injection_kind: Option<String>,
    /// Process responsible for injecting `X` at origin.
    pub origin_process: Option<String>,
    /// Statement ID responsible for injecting `X` at origin.
    pub origin_stmt_id: Option<u32>,
    /// `"file:line"` source span of the statement injecting `X`.
    pub origin_loc: Option<String>,
    /// Active evaluated branch predicates at the origin injection.
    pub origin_branches: Vec<PacketBranchOutcome>,
    /// Backward propagation chain from `target` back to `origin_signal`.
    pub chain: Vec<XOriginStep>,
}

/// Per-signal transition summary over `[t_start, t_end]` (Seam 4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SignalWindowSummary {
    /// Hierarchical signal path.
    pub path: String,
    /// Signal bit width.
    pub width: u32,
    /// Number of value changes within `[t_start, t_end]`.
    pub transitions: usize,
    /// Number of transitions entering an `X`/`Z` state.
    pub x_transitions: usize,
    /// Value at `t_start`.
    pub first_value: String,
    /// Value at `t_end`.
    pub last_value: String,
    /// Distinct settled values observed in `[t_start, t_end]`.
    pub distinct_values: usize,
    /// True if any sample in the window had `X`.
    pub has_x: bool,
    /// True if any sample in the window had `Z`.
    pub has_z: bool,
}

/// Stuck-at or condition-stall interval detected in `[t_start, t_end]` (Seam 4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StallInterval {
    /// `"stuck_at"` or `"condition_stall"`.
    pub kind: String,
    /// Human-readable stall label.
    pub label: String,
    /// Primary signal path (or joined condition terms).
    pub signal: String,
    /// Held value or condition expression.
    pub value_or_cond: String,
    /// Interval start timestamp.
    pub t_start: u64,
    /// Interval end timestamp.
    pub t_end: u64,
    /// Number of cycles the stall persisted.
    pub cycles: u64,
}

/// Single FSM state transition event (Seam 4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FsmTransition {
    /// Timestamp of state change.
    pub time: u64,
    /// Previous state name or literal.
    pub from_state: String,
    /// Next state name or literal.
    pub to_state: String,
    /// Optional `"file:line"` source location from attribution.
    pub loc: Option<String>,
}

/// Aggregated dwell time per FSM state (Seam 4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FsmDwell {
    /// State name or formatted literal.
    pub state: String,
    /// Number of separate visits inside the window.
    pub visits: usize,
    /// Cumulative simulation ticks spent in this state.
    pub total_ticks: u64,
    /// Cumulative cycles spent in this state.
    pub total_cycles: u64,
    /// Longest single contiguous dwell in ticks.
    pub max_dwell_ticks: u64,
}

/// Timeline summary for one FSM register (Seam 4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FsmTimeline {
    /// FSM state signal path.
    pub signal: String,
    /// Ordered state transitions in the window.
    pub transitions: Vec<FsmTransition>,
    /// Per-state dwell statistics sorted deterministically.
    pub dwell: Vec<FsmDwell>,
}

/// Contiguous valid/ready protocol burst summary (Seam 4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ProtocolBurst {
    /// Protocol burst label.
    pub name: String,
    /// Burst start timestamp.
    pub t_start: u64,
    /// Burst end timestamp.
    pub t_end: u64,
    /// Accepted handshake beats (`valid && ready`, or `valid` cycles if `ready` omitted).
    pub beats: u64,
    /// Backpressured cycles (`valid && !ready`).
    pub stalled_beats: u64,
    /// Representative payload values captured during the burst.
    pub sample_values: Vec<String>,
}

/// Payload for Seam 4 (`query_wave_window`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct QueryWaveWindowPayload {
    /// Window start timestamp.
    pub t_start: u64,
    /// Window end timestamp.
    pub t_end: u64,
    /// Per-signal activity summaries.
    pub signals: Vec<SignalWindowSummary>,
    /// Stuck-at and condition-stall intervals.
    pub stall_intervals: Vec<StallInterval>,
    /// FSM transition timelines and dwell histograms.
    pub fsm_timelines: Vec<FsmTimeline>,
    /// Protocol valid/ready burst windows.
    pub protocol_bursts: Vec<ProtocolBurst>,
}

/// Signal mismatch entry at `T_div` (Seam 5).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DivergenceEntry {
    /// Divergence timestamp.
    pub time: u64,
    /// Reference signal path (e.g. SystemC port).
    pub ref_signal: String,
    /// DUT signal path (e.g. SystemVerilog RTL port).
    pub dut_signal: String,
    /// Formatted reference value.
    pub ref_value: String,
    /// Formatted DUT value.
    pub dut_value: String,
    /// True if DUT value contained `X`.
    pub dut_has_x: bool,
    /// True if DUT value contained `Z`.
    pub dut_has_z: bool,
    /// True if this port also tripped a 2-state SV->SC X-guard.
    pub x_guard_violated: bool,
}

/// SV->SC 2-state X-guard violation detected during trace diff (Seam 5).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct XGuardViolation {
    /// Timestamp where 4-state RTL drove `X`/`Z` onto a 2-state SC boundary.
    pub time: u64,
    /// Reference 2-state signal path.
    pub ref_signal: String,
    /// DUT 4-state signal path.
    pub dut_signal: String,
    /// Formatted DUT value.
    pub dut_value: String,
    /// True if DUT had `X`.
    pub has_x: bool,
    /// True if DUT had `Z`.
    pub has_z: bool,
    /// Count of unknown bits.
    pub xz_bit_count: u32,
    /// Ascending unknown bit indices (bounded).
    pub xz_bits: Vec<u32>,
}

/// Compact X-origin summary embedded in Seam 5 when `dut_has_x` at `T_div`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct XOriginCompactSummary {
    /// Diverging DUT signal.
    pub target: String,
    /// Origin signal where `X` was born.
    pub origin_signal: Option<String>,
    /// Origin timestamp.
    pub origin_time: Option<u64>,
    /// Origin delta cycle.
    pub origin_delta: Option<u32>,
    /// Injection kind string.
    pub injection_kind: Option<String>,
    /// Origin `"file:line"` span.
    pub origin_loc: Option<String>,
    /// Origin process name.
    pub origin_process: Option<String>,
}

/// Payload for Seam 5 (`diff_traces`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DiffTracesPayload {
    /// True when no divergence or X-guard violation occurred across mapped ports.
    pub equivalent: bool,
    /// Exact first divergence timestamp `T_div` (`None` when equivalent).
    pub t_div: Option<u64>,
    /// Number of mapped port pairs compared.
    pub compared_ports: usize,
    /// Diverging signal pairs at `T_div`.
    pub divergences: Vec<DivergenceEntry>,
    /// 2-state SV->SC X-guard violations at `T_div`.
    pub x_guard_violations: Vec<XGuardViolation>,
    /// Local causal driver cone for the first diverging DUT signal at `T_div`.
    pub local_causal_cone: Vec<DriverConeNode>,
    /// Optional X-origin summary when the first diverging DUT signal carries `X`/`Z`.
    pub x_origin_summary: Option<XOriginCompactSummary>,
}

/// Union of seam-specific typed Evidence Packet payloads.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum EvidencePayload {
    /// Seam 1 payload.
    InspectState(InspectStatePayload),
    /// Seam 2 payload.
    ActiveDriverCone(ActiveDriverConePayload),
    /// Seam 3 payload.
    FindXOrigin(FindXOriginPayload),
    /// Seam 4 payload.
    QueryWaveWindow(QueryWaveWindowPayload),
    /// Seam 5 payload.
    DiffTraces(DiffTracesPayload),
}

/// Bounded, schema-versioned Evidence Packet (`svrun.evidence/1`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct EvidencePacket {
    /// Schema identifier (`"svrun.evidence/1"`).
    pub schema: &'static str,
    /// Seam kind.
    pub kind: EvidenceKind,
    /// Status tag (`"ok"`, `"not_found"`, `"known_at_time"`, `"invalid_query"`, `"empty"`).
    pub status: &'static str,
    /// Exact `to_json().len().div_ceil(4)` token estimate.
    pub token_estimate: usize,
    /// Configured maximum token budget (default `1800`).
    pub max_tokens: usize,
    /// True if AST compaction or `max_signals` truncation dropped data.
    pub truncated: bool,
    /// Deterministic notes explaining compaction applied.
    pub compaction_notes: Vec<String>,
    /// Non-fatal diagnostics (e.g. `did_you_mean` hints, static fallback notice).
    pub warnings: Vec<String>,
    /// Seam-specific payload.
    pub payload: EvidencePayload,
}

impl EvidencePacket {
    /// Computes deterministic token estimate `json.len().div_ceil(4)`.
    #[must_use]
    pub const fn estimate_tokens_for_bytes(byte_len: usize) -> usize {
        byte_len.div_ceil(4)
    }

    /// Serializes this packet to deterministic pure-`std` JSON.
    #[must_use]
    pub fn to_json(&self) -> String {
        let mut out = String::with_capacity(1024);
        self.write_json(&mut out);
        out
    }

    /// Converts this packet into a [`serde_json::Value`] matching [`Self::to_json`]
    /// (`--features serde`).
    #[cfg(feature = "serde")]
    #[must_use]
    pub fn to_json_value(&self) -> serde_json::Value {
        packet_to_serde_value(self)
    }

    /// Runs the 4-stage AST compactor and 2-pass fixed-point `token_estimate` solver so that
    /// `self.token_estimate == self.to_json().len().div_ceil(4)` and `self.token_estimate <= max_tokens`.
    #[must_use]
    pub fn compact_and_finalize(mut self) -> Self {
        let budget = self.max_tokens.max(128);
        self = self.finalize_token_estimate();
        if self.token_estimate <= budget {
            return self;
        }

        // Stage 1: Trim verbose strings, cap bit-index lists, drop redundant wide hex.
        self.apply_stage1_trim();
        self = self.finalize_token_estimate();
        if self.token_estimate <= budget {
            return self;
        }

        // Stage 2: Iteratively halve collection sizes by priority.
        for _ in 0..16 {
            if !self.apply_stage2_halve() {
                break;
            }
            self = self.finalize_token_estimate();
            if self.token_estimate <= budget {
                return self;
            }
        }

        // Stage 3: Emergency minimal envelope so valid JSON stays within `budget`.
        self.apply_stage3_minimal(budget);
        self.finalize_token_estimate()
    }

    fn finalize_token_estimate(mut self) -> Self {
        for _ in 0..4 {
            let len = self.to_json().len();
            let est = Self::estimate_tokens_for_bytes(len);
            if self.token_estimate == est {
                break;
            }
            self.token_estimate = est;
        }
        self
    }

    fn note_compaction(&mut self, note: &str) {
        self.truncated = true;
        if !self.compaction_notes.iter().any(|n| n == note) {
            self.compaction_notes.push(note.to_string());
        }
    }

    fn apply_stage1_trim(&mut self) {
        self.note_compaction("stage1: trimmed verbose strings and wide bit indices");
        match &mut self.payload {
            EvidencePayload::InspectState(p) => {
                for s in &mut p.signals {
                    s.xz_bits.truncate(8);
                    if s.width > 64 || s.value.contains('\'').then_some(()).is_some() && s.width > 8
                    {
                        s.hex = None;
                    }
                }
            }
            EvidencePayload::ActiveDriverCone(p) => {
                for node in &mut p.chain {
                    trim_branches(&mut node.branches, 48);
                }
                if let Some(wi) = &mut p.what_if {
                    truncate_in_place(&mut wi.stdout_delta, 96);
                }
            }
            EvidencePayload::FindXOrigin(p) => {
                trim_branches(&mut p.origin_branches, 48);
                for step in &mut p.chain {
                    trim_branches(&mut step.branches, 48);
                }
            }
            EvidencePayload::QueryWaveWindow(p) => {
                for burst in &mut p.protocol_bursts {
                    if burst.sample_values.len() > 4 {
                        burst.sample_values.truncate(4);
                    }
                }
            }
            EvidencePayload::DiffTraces(p) => {
                for v in &mut p.x_guard_violations {
                    v.xz_bits.truncate(8);
                }
                for node in &mut p.local_causal_cone {
                    trim_branches(&mut node.branches, 48);
                }
            }
        }
    }

    fn apply_stage2_halve(&mut self) -> bool {
        let mut changed = false;
        match &mut self.payload {
            EvidencePayload::InspectState(p) => {
                if p.signals.len() > 2 {
                    // Prioritize X/Z/forced signals deterministically before truncating.
                    p.signals.sort_by(|a, b| {
                        let a_prio = !(a.has_x || a.has_z || a.forced);
                        let b_prio = !(b.has_x || b.has_z || b.forced);
                        a_prio.cmp(&b_prio).then_with(|| a.path.cmp(&b.path))
                    });
                    let next = (p.signals.len() / 2).max(2);
                    p.signals.truncate(next);
                    p.returned = p.signals.len();
                    changed = true;
                }
            }
            EvidencePayload::ActiveDriverCone(p) => {
                if p.chain.len() > 2 {
                    let next = (p.chain.len() / 2).max(2);
                    p.chain.truncate(next);
                    changed = true;
                } else if let Some(wi) = &mut p.what_if {
                    if wi.changed_signals.len() > 4 {
                        let next = (wi.changed_signals.len() / 2).max(4);
                        wi.changed_signals.truncate(next);
                        changed = true;
                    }
                }
            }
            EvidencePayload::FindXOrigin(p) => {
                if p.chain.len() > 2 {
                    let first = p.chain[0].clone();
                    let last = p.chain[p.chain.len() - 1].clone();
                    if p.chain.len() > 4 {
                        let mid = p.chain.len() / 2;
                        let mut kept = Vec::with_capacity(mid);
                        kept.push(first);
                        kept.extend(p.chain.iter().skip(1).take(mid.saturating_sub(2)).cloned());
                        kept.push(last);
                        p.chain = kept;
                    } else {
                        p.chain = vec![first, last];
                    }
                    changed = true;
                }
            }
            EvidencePayload::QueryWaveWindow(p) => {
                if p.stall_intervals.len() > 2 {
                    let next = (p.stall_intervals.len() / 2).max(2);
                    p.stall_intervals.truncate(next);
                    changed = true;
                } else if p.fsm_timelines.len() > 2 {
                    let next = (p.fsm_timelines.len() / 2).max(2);
                    p.fsm_timelines.truncate(next);
                    changed = true;
                } else if p.fsm_timelines.iter().any(|f| f.transitions.len() > 4) {
                    for f in &mut p.fsm_timelines {
                        if f.transitions.len() > 4 {
                            let next = (f.transitions.len() / 2).max(4);
                            f.transitions.truncate(next);
                            changed = true;
                        }
                    }
                } else if p.protocol_bursts.len() > 2 {
                    let next = (p.protocol_bursts.len() / 2).max(2);
                    p.protocol_bursts.truncate(next);
                    changed = true;
                } else if p.signals.len() > 2 {
                    p.signals.sort_by(|a, b| {
                        let a_prio = !(a.has_x || a.has_z);
                        let b_prio = !(b.has_x || b.has_z);
                        a_prio
                            .cmp(&b_prio)
                            .then_with(|| b.transitions.cmp(&a.transitions))
                            .then_with(|| a.path.cmp(&b.path))
                    });
                    let next = (p.signals.len() / 2).max(2);
                    p.signals.truncate(next);
                    changed = true;
                }
            }
            EvidencePayload::DiffTraces(p) => {
                if p.divergences.len() > 2 {
                    let next = (p.divergences.len() / 2).max(2);
                    p.divergences.truncate(next);
                    changed = true;
                } else if p.x_guard_violations.len() > 2 {
                    let next = (p.x_guard_violations.len() / 2).max(2);
                    p.x_guard_violations.truncate(next);
                    changed = true;
                } else if p.local_causal_cone.len() > 2 {
                    p.local_causal_cone.truncate(2);
                    changed = true;
                }
            }
        }
        if changed {
            self.note_compaction("stage2: halved lower-priority entries to fit token budget");
        }
        changed
    }

    fn apply_stage3_minimal(&mut self, budget: usize) {
        self.truncated = true;
        self.compaction_notes = vec!["compacted to fit budget".to_string()];
        if self.warnings.len() > 1 {
            self.warnings.truncate(1);
        }
        match &mut self.payload {
            EvidencePayload::InspectState(p) => {
                p.signals.truncate(1);
                if let Some(s) = p.signals.first_mut() {
                    s.xz_bits.clear();
                    s.hex = None;
                }
                p.returned = p.signals.len();
            }
            EvidencePayload::ActiveDriverCone(p) => {
                p.chain.truncate(1);
                if let Some(n) = p.chain.first_mut() {
                    n.branches.clear();
                    n.upstream.truncate(2);
                }
                p.root_causes.truncate(2);
                if let Some(wi) = &mut p.what_if {
                    wi.changed_signals.truncate(1);
                    truncate_in_place(&mut wi.stdout_delta, 32);
                }
            }
            EvidencePayload::FindXOrigin(p) => {
                p.origin_branches.truncate(1);
                p.chain.truncate(1);
                if let Some(s) = p.chain.first_mut() {
                    s.branches.clear();
                    s.x_inputs.truncate(2);
                }
            }
            EvidencePayload::QueryWaveWindow(p) => {
                p.signals.truncate(1);
                p.stall_intervals.truncate(1);
                p.fsm_timelines.truncate(1);
                if let Some(f) = p.fsm_timelines.first_mut() {
                    f.transitions.truncate(2);
                    f.dwell.truncate(2);
                }
                p.protocol_bursts.truncate(1);
            }
            EvidencePayload::DiffTraces(p) => {
                p.divergences.truncate(1);
                p.x_guard_violations.truncate(1);
                p.local_causal_cone.truncate(1);
                if let Some(n) = p.local_causal_cone.first_mut() {
                    n.branches.clear();
                    n.upstream.clear();
                }
            }
        }
        self.token_estimate = budget;
        let mut est = Self::estimate_tokens_for_bytes(self.to_json().len());
        if est > budget {
            self.warnings.clear();
            match &mut self.payload {
                EvidencePayload::InspectState(p) => {
                    p.signals.clear();
                    p.returned = 0;
                }
                EvidencePayload::ActiveDriverCone(p) => {
                    p.chain.clear();
                    p.root_causes.clear();
                    p.what_if = None;
                }
                EvidencePayload::FindXOrigin(p) => {
                    p.origin_branches.clear();
                    p.chain.clear();
                }
                EvidencePayload::QueryWaveWindow(p) => {
                    p.signals.clear();
                    p.stall_intervals.clear();
                    p.fsm_timelines.clear();
                    p.protocol_bursts.clear();
                }
                EvidencePayload::DiffTraces(p) => {
                    p.divergences.truncate(1);
                    p.x_guard_violations.clear();
                    p.local_causal_cone.clear();
                    p.x_origin_summary = None;
                }
            }
            est = Self::estimate_tokens_for_bytes(self.to_json().len());
            if est > budget {
                for cap in [128usize, 64, 32, 16, 8, 3, 0] {
                    match &mut self.payload {
                        EvidencePayload::InspectState(p) => {
                            truncate_in_place(&mut p.query, cap);
                        }
                        EvidencePayload::ActiveDriverCone(p) => {
                            truncate_in_place(&mut p.target, cap);
                        }
                        EvidencePayload::FindXOrigin(p) => {
                            truncate_in_place(&mut p.target, cap);
                            truncate_in_place(&mut p.target_value, cap);
                            if let Some(s) = &mut p.origin_signal {
                                truncate_in_place(s, cap);
                            }
                            if let Some(s) = &mut p.origin_value {
                                truncate_in_place(s, cap);
                            }
                            if let Some(s) = &mut p.origin_loc {
                                truncate_in_place(s, cap);
                            }
                            if let Some(s) = &mut p.origin_process {
                                truncate_in_place(s, cap);
                            }
                        }
                        EvidencePayload::QueryWaveWindow(_) => {}
                        EvidencePayload::DiffTraces(p) => {
                            if let Some(d) = p.divergences.first_mut() {
                                truncate_in_place(&mut d.ref_signal, cap);
                                truncate_in_place(&mut d.dut_signal, cap);
                                truncate_in_place(&mut d.ref_value, cap);
                                truncate_in_place(&mut d.dut_value, cap);
                            }
                            if let Some(v) = p.x_guard_violations.first_mut() {
                                truncate_in_place(&mut v.ref_signal, cap);
                                truncate_in_place(&mut v.dut_signal, cap);
                                truncate_in_place(&mut v.dut_value, cap);
                            }
                        }
                    }
                    est = Self::estimate_tokens_for_bytes(self.to_json().len());
                    if est <= budget {
                        break;
                    }
                }
                if est > budget {
                    if let EvidencePayload::DiffTraces(p) = &mut self.payload {
                        p.divergences.clear();
                    }
                }
            }
        }
    }

    fn write_json(&self, out: &mut String) {
        out.push('{');
        write_kv_str(out, "schema", self.schema, true);
        write_kv_str(out, "kind", self.kind.as_str(), false);
        write_kv_str(out, "status", self.status, false);
        write_kv_usize(out, "token_estimate", self.token_estimate, false);
        write_kv_usize(out, "max_tokens", self.max_tokens, false);
        write_kv_bool(out, "truncated", self.truncated, false);
        write_kv_str_list(out, "compaction_notes", &self.compaction_notes, false);
        write_kv_str_list(out, "warnings", &self.warnings, false);
        out.push_str(",\"payload\":");
        write_payload_json(&self.payload, out);
        out.push('}');
    }
}

fn trim_branches(branches: &mut [PacketBranchOutcome], max_len: usize) {
    for b in branches {
        truncate_in_place(&mut b.condition, max_len);
        truncate_in_place(&mut b.evaluated, max_len);
    }
}

fn truncate_in_place(s: &mut String, max_chars: usize) {
    if s.chars().count() <= max_chars {
        return;
    }
    if max_chars < 3 {
        let mut end = s.len();
        for (idx, (byte_idx, _)) in s.char_indices().enumerate() {
            if idx == max_chars {
                end = byte_idx;
                break;
            }
        }
        s.truncate(end);
        return;
    }
    let keep = max_chars.saturating_sub(3);
    let mut end = s.len();
    for (idx, (byte_idx, _)) in s.char_indices().enumerate() {
        if idx == keep {
            end = byte_idx;
            break;
        }
    }
    s.truncate(end);
    s.push_str("...");
}

fn write_payload_json(payload: &EvidencePayload, out: &mut String) {
    match payload {
        EvidencePayload::InspectState(p) => {
            out.push('{');
            write_kv_u64(out, "time", p.time, true);
            write_kv_str(out, "query", &p.query, false);
            write_kv_usize(out, "total_matched", p.total_matched, false);
            write_kv_usize(out, "returned", p.returned, false);
            write_kv_usize(out, "x_count", p.x_count, false);
            write_kv_usize(out, "z_count", p.z_count, false);
            write_kv_usize(out, "forced_count", p.forced_count, false);
            out.push_str(",\"signals\":[");
            for (i, s) in p.signals.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_str(out, "path", &s.path, true);
                write_kv_u64(out, "width", u64::from(s.width), false);
                write_kv_str(out, "value", &s.value, false);
                write_kv_opt_str(out, "hex", s.hex.as_deref(), false);
                write_kv_bool(out, "has_x", s.has_x, false);
                write_kv_bool(out, "has_z", s.has_z, false);
                write_kv_u64(out, "xz_bit_count", u64::from(s.xz_bit_count), false);
                write_kv_u32_list(out, "xz_bits", &s.xz_bits, false);
                write_kv_bool(out, "forced", s.forced, false);
                write_kv_u64(out, "sample_time", s.sample_time, false);
                out.push('}');
            }
            out.push_str("]}");
        }
        EvidencePayload::ActiveDriverCone(p) => {
            out.push('{');
            write_kv_str(out, "target", &p.target, true);
            write_kv_u64(out, "query_time", p.query_time, false);
            write_kv_usize(out, "max_depth", p.max_depth, false);
            write_kv_str(out, "cone_hash", &p.cone_hash, false);
            write_kv_str_list(out, "root_causes", &p.root_causes, false);
            out.push_str(",\"chain\":[");
            for (i, node) in p.chain.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                write_driver_cone_node(node, out);
            }
            out.push_str("],\"what_if\":");
            match &p.what_if {
                None => out.push_str("null"),
                Some(wi) => {
                    out.push('{');
                    write_kv_bool(out, "under_ai", wi.under_ai, true);
                    write_kv_u64(out, "start_time", wi.start_time, false);
                    write_kv_u64(out, "end_time", wi.end_time, false);
                    write_kv_str(out, "stop_reason", &wi.stop_reason, false);
                    write_kv_str(out, "stdout_delta", &wi.stdout_delta, false);
                    out.push_str(",\"changed_signals\":[");
                    for (i, d) in wi.changed_signals.iter().enumerate() {
                        if i > 0 {
                            out.push(',');
                        }
                        out.push('{');
                        write_kv_str(out, "path", &d.path, true);
                        write_kv_str(out, "before", &d.before, false);
                        write_kv_str(out, "after", &d.after, false);
                        write_kv_bool(out, "has_x", d.has_x, false);
                        write_kv_bool(out, "has_z", d.has_z, false);
                        out.push('}');
                    }
                    out.push_str("]}");
                }
            }
            out.push('}');
        }
        EvidencePayload::FindXOrigin(p) => {
            out.push('{');
            write_kv_str(out, "target", &p.target, true);
            write_kv_u64(out, "query_time", p.query_time, false);
            write_kv_bool(out, "found", p.found, false);
            write_kv_str(out, "target_value", &p.target_value, false);
            write_kv_opt_str(out, "origin_signal", p.origin_signal.as_deref(), false);
            write_kv_opt_u64(out, "origin_time", p.origin_time, false);
            write_kv_opt_u64(out, "origin_delta", p.origin_delta.map(u64::from), false);
            write_kv_opt_str(out, "origin_value", p.origin_value.as_deref(), false);
            write_kv_opt_str(out, "injection_kind", p.injection_kind.as_deref(), false);
            write_kv_opt_str(out, "origin_process", p.origin_process.as_deref(), false);
            write_kv_opt_u64(
                out,
                "origin_stmt_id",
                p.origin_stmt_id.map(u64::from),
                false,
            );
            write_kv_opt_str(out, "origin_loc", p.origin_loc.as_deref(), false);
            write_branches_field("origin_branches", &p.origin_branches, out);
            out.push_str(",\"chain\":[");
            for (i, s) in p.chain.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_usize(out, "depth", s.depth, true);
                write_kv_str(out, "signal", &s.signal, false);
                write_kv_u64(out, "time", s.time, false);
                write_kv_u64(out, "delta", u64::from(s.delta), false);
                write_kv_str(out, "value", &s.value, false);
                write_kv_bool(out, "has_x", s.has_x, false);
                write_kv_bool(out, "has_z", s.has_z, false);
                write_kv_opt_str(out, "process", s.process.as_deref(), false);
                write_kv_opt_u64(out, "stmt_id", s.stmt_id.map(u64::from), false);
                write_kv_opt_str(out, "loc", s.loc.as_deref(), false);
                write_branches_field("branches", &s.branches, out);
                write_kv_str_list(out, "x_inputs", &s.x_inputs, false);
                out.push('}');
            }
            out.push_str("]}");
        }
        EvidencePayload::QueryWaveWindow(p) => {
            out.push('{');
            write_kv_u64(out, "t_start", p.t_start, true);
            write_kv_u64(out, "t_end", p.t_end, false);
            out.push_str(",\"signals\":[");
            for (i, s) in p.signals.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_str(out, "path", &s.path, true);
                write_kv_u64(out, "width", u64::from(s.width), false);
                write_kv_usize(out, "transitions", s.transitions, false);
                write_kv_usize(out, "x_transitions", s.x_transitions, false);
                write_kv_str(out, "first_value", &s.first_value, false);
                write_kv_str(out, "last_value", &s.last_value, false);
                write_kv_usize(out, "distinct_values", s.distinct_values, false);
                write_kv_bool(out, "has_x", s.has_x, false);
                write_kv_bool(out, "has_z", s.has_z, false);
                out.push('}');
            }
            out.push_str("],\"stall_intervals\":[");
            for (i, st) in p.stall_intervals.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_str(out, "kind", &st.kind, true);
                write_kv_str(out, "label", &st.label, false);
                write_kv_str(out, "signal", &st.signal, false);
                write_kv_str(out, "value_or_cond", &st.value_or_cond, false);
                write_kv_u64(out, "t_start", st.t_start, false);
                write_kv_u64(out, "t_end", st.t_end, false);
                write_kv_u64(out, "cycles", st.cycles, false);
                out.push('}');
            }
            out.push_str("],\"fsm_timelines\":[");
            for (i, fsm) in p.fsm_timelines.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_str(out, "signal", &fsm.signal, true);
                out.push_str(",\"transitions\":[");
                for (j, tr) in fsm.transitions.iter().enumerate() {
                    if j > 0 {
                        out.push(',');
                    }
                    out.push('{');
                    write_kv_u64(out, "time", tr.time, true);
                    write_kv_str(out, "from_state", &tr.from_state, false);
                    write_kv_str(out, "to_state", &tr.to_state, false);
                    write_kv_opt_str(out, "loc", tr.loc.as_deref(), false);
                    out.push('}');
                }
                out.push_str("],\"dwell\":[");
                for (j, dw) in fsm.dwell.iter().enumerate() {
                    if j > 0 {
                        out.push(',');
                    }
                    out.push('{');
                    write_kv_str(out, "state", &dw.state, true);
                    write_kv_usize(out, "visits", dw.visits, false);
                    write_kv_u64(out, "total_ticks", dw.total_ticks, false);
                    write_kv_u64(out, "total_cycles", dw.total_cycles, false);
                    write_kv_u64(out, "max_dwell_ticks", dw.max_dwell_ticks, false);
                    out.push('}');
                }
                out.push_str("]}");
            }
            out.push_str("],\"protocol_bursts\":[");
            for (i, b) in p.protocol_bursts.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_str(out, "name", &b.name, true);
                write_kv_u64(out, "t_start", b.t_start, false);
                write_kv_u64(out, "t_end", b.t_end, false);
                write_kv_u64(out, "beats", b.beats, false);
                write_kv_u64(out, "stalled_beats", b.stalled_beats, false);
                write_kv_str_list(out, "sample_values", &b.sample_values, false);
                out.push('}');
            }
            out.push_str("]}");
        }
        EvidencePayload::DiffTraces(p) => {
            out.push('{');
            write_kv_bool(out, "equivalent", p.equivalent, true);
            write_kv_opt_u64(out, "t_div", p.t_div, false);
            write_kv_usize(out, "compared_ports", p.compared_ports, false);
            out.push_str(",\"divergences\":[");
            for (i, d) in p.divergences.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_u64(out, "time", d.time, true);
                write_kv_str(out, "ref_signal", &d.ref_signal, false);
                write_kv_str(out, "dut_signal", &d.dut_signal, false);
                write_kv_str(out, "ref_value", &d.ref_value, false);
                write_kv_str(out, "dut_value", &d.dut_value, false);
                write_kv_bool(out, "dut_has_x", d.dut_has_x, false);
                write_kv_bool(out, "dut_has_z", d.dut_has_z, false);
                write_kv_bool(out, "x_guard_violated", d.x_guard_violated, false);
                out.push('}');
            }
            out.push_str("],\"x_guard_violations\":[");
            for (i, v) in p.x_guard_violations.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                out.push('{');
                write_kv_u64(out, "time", v.time, true);
                write_kv_str(out, "ref_signal", &v.ref_signal, false);
                write_kv_str(out, "dut_signal", &v.dut_signal, false);
                write_kv_str(out, "dut_value", &v.dut_value, false);
                write_kv_bool(out, "has_x", v.has_x, false);
                write_kv_bool(out, "has_z", v.has_z, false);
                write_kv_u64(out, "xz_bit_count", u64::from(v.xz_bit_count), false);
                write_kv_u32_list(out, "xz_bits", &v.xz_bits, false);
                out.push('}');
            }
            out.push_str("],\"local_causal_cone\":[");
            for (i, node) in p.local_causal_cone.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                write_driver_cone_node(node, out);
            }
            out.push_str("],\"x_origin_summary\":");
            match &p.x_origin_summary {
                None => out.push_str("null"),
                Some(x) => {
                    out.push('{');
                    write_kv_str(out, "target", &x.target, true);
                    write_kv_opt_str(out, "origin_signal", x.origin_signal.as_deref(), false);
                    write_kv_opt_u64(out, "origin_time", x.origin_time, false);
                    write_kv_opt_u64(out, "origin_delta", x.origin_delta.map(u64::from), false);
                    write_kv_opt_str(out, "injection_kind", x.injection_kind.as_deref(), false);
                    write_kv_opt_str(out, "origin_loc", x.origin_loc.as_deref(), false);
                    write_kv_opt_str(out, "origin_process", x.origin_process.as_deref(), false);
                    out.push('}');
                }
            }
            out.push('}');
        }
    }
}

fn write_driver_cone_node(node: &DriverConeNode, out: &mut String) {
    out.push('{');
    write_kv_usize(out, "depth", node.depth, true);
    write_kv_str(out, "path", &node.path, false);
    write_kv_u64(out, "time", node.time, false);
    write_kv_u64(out, "delta", u64::from(node.delta), false);
    write_kv_str(out, "value", &node.value, false);
    write_kv_bool(out, "has_x", node.has_x, false);
    write_kv_bool(out, "has_z", node.has_z, false);
    write_kv_bool(out, "forced", node.forced, false);
    write_kv_str(out, "source", &node.source, false);
    write_kv_opt_str(out, "process", node.process.as_deref(), false);
    write_kv_opt_u64(out, "stmt_id", node.stmt_id.map(u64::from), false);
    write_kv_opt_str(out, "loc", node.loc.as_deref(), false);
    write_branches_field("branches", &node.branches, out);
    write_kv_str_list(out, "upstream", &node.upstream, false);
    out.push('}');
}

fn write_branches_field(key: &str, branches: &[PacketBranchOutcome], out: &mut String) {
    out.push_str(",\"");
    out.push_str(key);
    out.push_str("\":[");
    for (i, b) in branches.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push('{');
        write_kv_opt_str(out, "loc", b.loc.as_deref(), true);
        write_kv_str(out, "kind", &b.kind, false);
        write_kv_str(out, "condition", &b.condition, false);
        write_kv_str(out, "evaluated", &b.evaluated, false);
        write_kv_bool(out, "taken", b.taken, false);
        out.push('}');
    }
    out.push(']');
}

fn write_key(out: &mut String, key: &str, first: bool) {
    if !first {
        out.push(',');
    }
    write_json_str(out, key);
    out.push(':');
}

fn write_kv_str(out: &mut String, key: &str, val: &str, first: bool) {
    write_key(out, key, first);
    write_json_str(out, val);
}

fn write_kv_opt_str(out: &mut String, key: &str, val: Option<&str>, first: bool) {
    write_key(out, key, first);
    match val {
        Some(v) => write_json_str(out, v),
        None => out.push_str("null"),
    }
}

fn write_kv_u64(out: &mut String, key: &str, val: u64, first: bool) {
    write_key(out, key, first);
    let _ = write!(out, "{val}");
}

fn write_kv_opt_u64(out: &mut String, key: &str, val: Option<u64>, first: bool) {
    write_key(out, key, first);
    match val {
        Some(v) => {
            let _ = write!(out, "{v}");
        }
        None => out.push_str("null"),
    }
}

fn write_kv_usize(out: &mut String, key: &str, val: usize, first: bool) {
    write_key(out, key, first);
    let _ = write!(out, "{val}");
}

fn write_kv_bool(out: &mut String, key: &str, val: bool, first: bool) {
    write_key(out, key, first);
    out.push_str(if val { "true" } else { "false" });
}

fn write_kv_str_list(out: &mut String, key: &str, items: &[String], first: bool) {
    write_key(out, key, first);
    out.push('[');
    for (i, item) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        write_json_str(out, item);
    }
    out.push(']');
}

fn write_kv_u32_list(out: &mut String, key: &str, items: &[u32], first: bool) {
    write_key(out, key, first);
    out.push('[');
    for (i, &item) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        let _ = write!(out, "{item}");
    }
    out.push(']');
}

fn write_json_str(out: &mut String, s: &str) {
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\x08' => out.push_str("\\b"),
            '\x0c' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

#[cfg(feature = "serde")]
fn packet_to_serde_value(pkt: &EvidencePacket) -> serde_json::Value {
    use serde_json::{Map, Value};

    let mut root = Map::new();
    root.insert("schema".to_string(), Value::String(pkt.schema.to_string()));
    root.insert(
        "kind".to_string(),
        Value::String(pkt.kind.as_str().to_string()),
    );
    root.insert("status".to_string(), Value::String(pkt.status.to_string()));
    root.insert(
        "token_estimate".to_string(),
        Value::from(pkt.token_estimate as u64),
    );
    root.insert("max_tokens".to_string(), Value::from(pkt.max_tokens as u64));
    root.insert("truncated".to_string(), Value::Bool(pkt.truncated));
    root.insert(
        "compaction_notes".to_string(),
        Value::Array(
            pkt.compaction_notes
                .iter()
                .map(|s| Value::String(s.clone()))
                .collect(),
        ),
    );
    root.insert(
        "warnings".to_string(),
        Value::Array(
            pkt.warnings
                .iter()
                .map(|s| Value::String(s.clone()))
                .collect(),
        ),
    );
    root.insert("payload".to_string(), payload_to_serde_value(&pkt.payload));
    Value::Object(root)
}

#[cfg(feature = "serde")]
fn opt_str_val(s: Option<&str>) -> serde_json::Value {
    s.map_or(serde_json::Value::Null, |v| {
        serde_json::Value::String(v.to_string())
    })
}

#[cfg(feature = "serde")]
fn opt_u64_val(v: Option<u64>) -> serde_json::Value {
    v.map_or(serde_json::Value::Null, serde_json::Value::from)
}

#[cfg(feature = "serde")]
fn branches_to_serde_value(branches: &[PacketBranchOutcome]) -> serde_json::Value {
    use serde_json::{Map, Value};
    Value::Array(
        branches
            .iter()
            .map(|b| {
                let mut m = Map::new();
                m.insert("loc".to_string(), opt_str_val(b.loc.as_deref()));
                m.insert("kind".to_string(), Value::String(b.kind.clone()));
                m.insert("condition".to_string(), Value::String(b.condition.clone()));
                m.insert("evaluated".to_string(), Value::String(b.evaluated.clone()));
                m.insert("taken".to_string(), Value::Bool(b.taken));
                Value::Object(m)
            })
            .collect(),
    )
}

#[cfg(feature = "serde")]
fn cone_node_to_serde_value(node: &DriverConeNode) -> serde_json::Value {
    use serde_json::{Map, Value};
    let mut m = Map::new();
    m.insert("depth".to_string(), Value::from(node.depth as u64));
    m.insert("path".to_string(), Value::String(node.path.clone()));
    m.insert("time".to_string(), Value::from(node.time));
    m.insert("delta".to_string(), Value::from(u64::from(node.delta)));
    m.insert("value".to_string(), Value::String(node.value.clone()));
    m.insert("has_x".to_string(), Value::Bool(node.has_x));
    m.insert("has_z".to_string(), Value::Bool(node.has_z));
    m.insert("forced".to_string(), Value::Bool(node.forced));
    m.insert("source".to_string(), Value::String(node.source.clone()));
    m.insert("process".to_string(), opt_str_val(node.process.as_deref()));
    m.insert(
        "stmt_id".to_string(),
        opt_u64_val(node.stmt_id.map(u64::from)),
    );
    m.insert("loc".to_string(), opt_str_val(node.loc.as_deref()));
    m.insert(
        "branches".to_string(),
        branches_to_serde_value(&node.branches),
    );
    m.insert(
        "upstream".to_string(),
        Value::Array(
            node.upstream
                .iter()
                .map(|u| Value::String(u.clone()))
                .collect(),
        ),
    );
    Value::Object(m)
}

#[cfg(feature = "serde")]
fn payload_to_serde_value(payload: &EvidencePayload) -> serde_json::Value {
    use serde_json::{Map, Value};
    let mut m = Map::new();
    match payload {
        EvidencePayload::InspectState(p) => {
            m.insert("time".to_string(), Value::from(p.time));
            m.insert("query".to_string(), Value::String(p.query.clone()));
            m.insert(
                "total_matched".to_string(),
                Value::from(p.total_matched as u64),
            );
            m.insert("returned".to_string(), Value::from(p.returned as u64));
            m.insert("x_count".to_string(), Value::from(p.x_count as u64));
            m.insert("z_count".to_string(), Value::from(p.z_count as u64));
            m.insert(
                "forced_count".to_string(),
                Value::from(p.forced_count as u64),
            );
            let sigs = p
                .signals
                .iter()
                .map(|s| {
                    let mut sm = Map::new();
                    sm.insert("path".to_string(), Value::String(s.path.clone()));
                    sm.insert("width".to_string(), Value::from(u64::from(s.width)));
                    sm.insert("value".to_string(), Value::String(s.value.clone()));
                    sm.insert("hex".to_string(), opt_str_val(s.hex.as_deref()));
                    sm.insert("has_x".to_string(), Value::Bool(s.has_x));
                    sm.insert("has_z".to_string(), Value::Bool(s.has_z));
                    sm.insert(
                        "xz_bit_count".to_string(),
                        Value::from(u64::from(s.xz_bit_count)),
                    );
                    sm.insert(
                        "xz_bits".to_string(),
                        Value::Array(
                            s.xz_bits
                                .iter()
                                .map(|&b| Value::from(u64::from(b)))
                                .collect(),
                        ),
                    );
                    sm.insert("forced".to_string(), Value::Bool(s.forced));
                    sm.insert("sample_time".to_string(), Value::from(s.sample_time));
                    Value::Object(sm)
                })
                .collect();
            m.insert("signals".to_string(), Value::Array(sigs));
        }
        EvidencePayload::ActiveDriverCone(p) => {
            m.insert("target".to_string(), Value::String(p.target.clone()));
            m.insert("query_time".to_string(), Value::from(p.query_time));
            m.insert("max_depth".to_string(), Value::from(p.max_depth as u64));
            m.insert("cone_hash".to_string(), Value::String(p.cone_hash.clone()));
            m.insert(
                "root_causes".to_string(),
                Value::Array(
                    p.root_causes
                        .iter()
                        .map(|s| Value::String(s.clone()))
                        .collect(),
                ),
            );
            m.insert(
                "chain".to_string(),
                Value::Array(p.chain.iter().map(cone_node_to_serde_value).collect()),
            );
            let wi_val = match &p.what_if {
                None => Value::Null,
                Some(wi) => {
                    let mut wm = Map::new();
                    wm.insert("under_ai".to_string(), Value::Bool(wi.under_ai));
                    wm.insert("start_time".to_string(), Value::from(wi.start_time));
                    wm.insert("end_time".to_string(), Value::from(wi.end_time));
                    wm.insert(
                        "stop_reason".to_string(),
                        Value::String(wi.stop_reason.clone()),
                    );
                    wm.insert(
                        "stdout_delta".to_string(),
                        Value::String(wi.stdout_delta.clone()),
                    );
                    wm.insert(
                        "changed_signals".to_string(),
                        Value::Array(
                            wi.changed_signals
                                .iter()
                                .map(|d| {
                                    let mut dm = Map::new();
                                    dm.insert("path".to_string(), Value::String(d.path.clone()));
                                    dm.insert(
                                        "before".to_string(),
                                        Value::String(d.before.clone()),
                                    );
                                    dm.insert("after".to_string(), Value::String(d.after.clone()));
                                    dm.insert("has_x".to_string(), Value::Bool(d.has_x));
                                    dm.insert("has_z".to_string(), Value::Bool(d.has_z));
                                    Value::Object(dm)
                                })
                                .collect(),
                        ),
                    );
                    Value::Object(wm)
                }
            };
            m.insert("what_if".to_string(), wi_val);
        }
        EvidencePayload::FindXOrigin(p) => {
            m.insert("target".to_string(), Value::String(p.target.clone()));
            m.insert("query_time".to_string(), Value::from(p.query_time));
            m.insert("found".to_string(), Value::Bool(p.found));
            m.insert(
                "target_value".to_string(),
                Value::String(p.target_value.clone()),
            );
            m.insert(
                "origin_signal".to_string(),
                opt_str_val(p.origin_signal.as_deref()),
            );
            m.insert("origin_time".to_string(), opt_u64_val(p.origin_time));
            m.insert(
                "origin_delta".to_string(),
                opt_u64_val(p.origin_delta.map(u64::from)),
            );
            m.insert(
                "origin_value".to_string(),
                opt_str_val(p.origin_value.as_deref()),
            );
            m.insert(
                "injection_kind".to_string(),
                opt_str_val(p.injection_kind.as_deref()),
            );
            m.insert(
                "origin_process".to_string(),
                opt_str_val(p.origin_process.as_deref()),
            );
            m.insert(
                "origin_stmt_id".to_string(),
                opt_u64_val(p.origin_stmt_id.map(u64::from)),
            );
            m.insert(
                "origin_loc".to_string(),
                opt_str_val(p.origin_loc.as_deref()),
            );
            m.insert(
                "origin_branches".to_string(),
                branches_to_serde_value(&p.origin_branches),
            );
            m.insert(
                "chain".to_string(),
                Value::Array(
                    p.chain
                        .iter()
                        .map(|s| {
                            let mut sm = Map::new();
                            sm.insert("depth".to_string(), Value::from(s.depth as u64));
                            sm.insert("signal".to_string(), Value::String(s.signal.clone()));
                            sm.insert("time".to_string(), Value::from(s.time));
                            sm.insert("delta".to_string(), Value::from(u64::from(s.delta)));
                            sm.insert("value".to_string(), Value::String(s.value.clone()));
                            sm.insert("has_x".to_string(), Value::Bool(s.has_x));
                            sm.insert("has_z".to_string(), Value::Bool(s.has_z));
                            sm.insert("process".to_string(), opt_str_val(s.process.as_deref()));
                            sm.insert("stmt_id".to_string(), opt_u64_val(s.stmt_id.map(u64::from)));
                            sm.insert("loc".to_string(), opt_str_val(s.loc.as_deref()));
                            sm.insert("branches".to_string(), branches_to_serde_value(&s.branches));
                            sm.insert(
                                "x_inputs".to_string(),
                                Value::Array(
                                    s.x_inputs
                                        .iter()
                                        .map(|i| Value::String(i.clone()))
                                        .collect(),
                                ),
                            );
                            Value::Object(sm)
                        })
                        .collect(),
                ),
            );
        }
        EvidencePayload::QueryWaveWindow(p) => {
            m.insert("t_start".to_string(), Value::from(p.t_start));
            m.insert("t_end".to_string(), Value::from(p.t_end));
            m.insert(
                "signals".to_string(),
                Value::Array(
                    p.signals
                        .iter()
                        .map(|s| {
                            let mut sm = Map::new();
                            sm.insert("path".to_string(), Value::String(s.path.clone()));
                            sm.insert("width".to_string(), Value::from(u64::from(s.width)));
                            sm.insert("transitions".to_string(), Value::from(s.transitions as u64));
                            sm.insert(
                                "x_transitions".to_string(),
                                Value::from(s.x_transitions as u64),
                            );
                            sm.insert(
                                "first_value".to_string(),
                                Value::String(s.first_value.clone()),
                            );
                            sm.insert(
                                "last_value".to_string(),
                                Value::String(s.last_value.clone()),
                            );
                            sm.insert(
                                "distinct_values".to_string(),
                                Value::from(s.distinct_values as u64),
                            );
                            sm.insert("has_x".to_string(), Value::Bool(s.has_x));
                            sm.insert("has_z".to_string(), Value::Bool(s.has_z));
                            Value::Object(sm)
                        })
                        .collect(),
                ),
            );
            m.insert(
                "stall_intervals".to_string(),
                Value::Array(
                    p.stall_intervals
                        .iter()
                        .map(|st| {
                            let mut stm = Map::new();
                            stm.insert("kind".to_string(), Value::String(st.kind.clone()));
                            stm.insert("label".to_string(), Value::String(st.label.clone()));
                            stm.insert("signal".to_string(), Value::String(st.signal.clone()));
                            stm.insert(
                                "value_or_cond".to_string(),
                                Value::String(st.value_or_cond.clone()),
                            );
                            stm.insert("t_start".to_string(), Value::from(st.t_start));
                            stm.insert("t_end".to_string(), Value::from(st.t_end));
                            stm.insert("cycles".to_string(), Value::from(st.cycles));
                            Value::Object(stm)
                        })
                        .collect(),
                ),
            );
            m.insert(
                "fsm_timelines".to_string(),
                Value::Array(
                    p.fsm_timelines
                        .iter()
                        .map(|fsm| {
                            let mut fm = Map::new();
                            fm.insert("signal".to_string(), Value::String(fsm.signal.clone()));
                            fm.insert(
                                "transitions".to_string(),
                                Value::Array(
                                    fsm.transitions
                                        .iter()
                                        .map(|tr| {
                                            let mut tm = Map::new();
                                            tm.insert("time".to_string(), Value::from(tr.time));
                                            tm.insert(
                                                "from_state".to_string(),
                                                Value::String(tr.from_state.clone()),
                                            );
                                            tm.insert(
                                                "to_state".to_string(),
                                                Value::String(tr.to_state.clone()),
                                            );
                                            tm.insert(
                                                "loc".to_string(),
                                                opt_str_val(tr.loc.as_deref()),
                                            );
                                            Value::Object(tm)
                                        })
                                        .collect(),
                                ),
                            );
                            fm.insert(
                                "dwell".to_string(),
                                Value::Array(
                                    fsm.dwell
                                        .iter()
                                        .map(|dw| {
                                            let mut dm = Map::new();
                                            dm.insert(
                                                "state".to_string(),
                                                Value::String(dw.state.clone()),
                                            );
                                            dm.insert(
                                                "visits".to_string(),
                                                Value::from(dw.visits as u64),
                                            );
                                            dm.insert(
                                                "total_ticks".to_string(),
                                                Value::from(dw.total_ticks),
                                            );
                                            dm.insert(
                                                "total_cycles".to_string(),
                                                Value::from(dw.total_cycles),
                                            );
                                            dm.insert(
                                                "max_dwell_ticks".to_string(),
                                                Value::from(dw.max_dwell_ticks),
                                            );
                                            Value::Object(dm)
                                        })
                                        .collect(),
                                ),
                            );
                            Value::Object(fm)
                        })
                        .collect(),
                ),
            );
            m.insert(
                "protocol_bursts".to_string(),
                Value::Array(
                    p.protocol_bursts
                        .iter()
                        .map(|b| {
                            let mut bm = Map::new();
                            bm.insert("name".to_string(), Value::String(b.name.clone()));
                            bm.insert("t_start".to_string(), Value::from(b.t_start));
                            bm.insert("t_end".to_string(), Value::from(b.t_end));
                            bm.insert("beats".to_string(), Value::from(b.beats));
                            bm.insert("stalled_beats".to_string(), Value::from(b.stalled_beats));
                            bm.insert(
                                "sample_values".to_string(),
                                Value::Array(
                                    b.sample_values
                                        .iter()
                                        .map(|s| Value::String(s.clone()))
                                        .collect(),
                                ),
                            );
                            Value::Object(bm)
                        })
                        .collect(),
                ),
            );
        }
        EvidencePayload::DiffTraces(p) => {
            m.insert("equivalent".to_string(), Value::Bool(p.equivalent));
            m.insert("t_div".to_string(), opt_u64_val(p.t_div));
            m.insert(
                "compared_ports".to_string(),
                Value::from(p.compared_ports as u64),
            );
            m.insert(
                "divergences".to_string(),
                Value::Array(
                    p.divergences
                        .iter()
                        .map(|d| {
                            let mut dm = Map::new();
                            dm.insert("time".to_string(), Value::from(d.time));
                            dm.insert(
                                "ref_signal".to_string(),
                                Value::String(d.ref_signal.clone()),
                            );
                            dm.insert(
                                "dut_signal".to_string(),
                                Value::String(d.dut_signal.clone()),
                            );
                            dm.insert("ref_value".to_string(), Value::String(d.ref_value.clone()));
                            dm.insert("dut_value".to_string(), Value::String(d.dut_value.clone()));
                            dm.insert("dut_has_x".to_string(), Value::Bool(d.dut_has_x));
                            dm.insert("dut_has_z".to_string(), Value::Bool(d.dut_has_z));
                            dm.insert(
                                "x_guard_violated".to_string(),
                                Value::Bool(d.x_guard_violated),
                            );
                            Value::Object(dm)
                        })
                        .collect(),
                ),
            );
            m.insert(
                "x_guard_violations".to_string(),
                Value::Array(
                    p.x_guard_violations
                        .iter()
                        .map(|v| {
                            let mut vm = Map::new();
                            vm.insert("time".to_string(), Value::from(v.time));
                            vm.insert(
                                "ref_signal".to_string(),
                                Value::String(v.ref_signal.clone()),
                            );
                            vm.insert(
                                "dut_signal".to_string(),
                                Value::String(v.dut_signal.clone()),
                            );
                            vm.insert("dut_value".to_string(), Value::String(v.dut_value.clone()));
                            vm.insert("has_x".to_string(), Value::Bool(v.has_x));
                            vm.insert("has_z".to_string(), Value::Bool(v.has_z));
                            vm.insert(
                                "xz_bit_count".to_string(),
                                Value::from(u64::from(v.xz_bit_count)),
                            );
                            vm.insert(
                                "xz_bits".to_string(),
                                Value::Array(
                                    v.xz_bits
                                        .iter()
                                        .map(|&b| Value::from(u64::from(b)))
                                        .collect(),
                                ),
                            );
                            Value::Object(vm)
                        })
                        .collect(),
                ),
            );
            m.insert(
                "local_causal_cone".to_string(),
                Value::Array(
                    p.local_causal_cone
                        .iter()
                        .map(cone_node_to_serde_value)
                        .collect(),
                ),
            );
            let xo = match &p.x_origin_summary {
                None => Value::Null,
                Some(x) => {
                    let mut xm = Map::new();
                    xm.insert("target".to_string(), Value::String(x.target.clone()));
                    xm.insert(
                        "origin_signal".to_string(),
                        opt_str_val(x.origin_signal.as_deref()),
                    );
                    xm.insert("origin_time".to_string(), opt_u64_val(x.origin_time));
                    xm.insert(
                        "origin_delta".to_string(),
                        opt_u64_val(x.origin_delta.map(u64::from)),
                    );
                    xm.insert(
                        "injection_kind".to_string(),
                        opt_str_val(x.injection_kind.as_deref()),
                    );
                    xm.insert(
                        "origin_loc".to_string(),
                        opt_str_val(x.origin_loc.as_deref()),
                    );
                    xm.insert(
                        "origin_process".to_string(),
                        opt_str_val(x.origin_process.as_deref()),
                    );
                    Value::Object(xm)
                }
            };
            m.insert("x_origin_summary".to_string(), xo);
        }
    }
    Value::Object(m)
}
