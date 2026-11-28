//! The five deterministic `svrun.evidence/1` Evidence Packet seams.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::fmt::Write as _;

use crate::error::closest_matches;
use crate::model::{
    BranchOutcome, DriverAttribution, StaticDriver, WaveDb, WaveSignalId, WaveVarKind,
    WhatIfSummary, XInjectionKind,
};
use crate::packet::{
    ActiveDriverConePayload, DiffTracesPayload, DivergenceEntry, DriverConeNode, EvidenceKind,
    EvidencePacket, EvidencePayload, FindXOriginPayload, FsmDwell, FsmTimeline, FsmTransition,
    InspectSignalEntry, InspectStatePayload, PacketBranchOutcome, ProtocolBurst,
    QueryWaveWindowPayload, SignalWindowSummary, StallInterval, XGuardViolation,
    XOriginCompactSummary, XOriginStep, EVIDENCE_SCHEMA_V1,
};
use crate::value::{WaveBit4, WaveValue};

/// Condition-based stall specification for [`WaveDb::query_wave_window`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StallCondSpec {
    /// Human-readable label for this stall condition (e.g. `"axi_backpressure"`).
    pub label: String,
    /// Conjunction of `(signal_path, expected_sv_literal)` terms.
    pub terms: Vec<(String, String)>,
    /// Minimum contiguous cycles the conjunction must hold to emit a stall interval.
    pub min_cycles: u64,
}

/// FSM signal encoding specification for [`WaveDb::query_wave_window`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FsmSpec {
    /// Hierarchical path of the FSM state register.
    pub signal: String,
    /// Optional encoding map (`literal/hex/dec` string -> readable state name).
    pub state_names: BTreeMap<String, String>,
}

/// Valid/ready protocol burst specification for [`WaveDb::query_wave_window`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BurstSpec {
    /// Protocol burst label (e.g. `"axi_aw"`).
    pub name: String,
    /// Hierarchical path of the `valid` handshake signal.
    pub valid_signal: String,
    /// Optional hierarchical path of the `ready` handshake signal.
    pub ready_signal: Option<String>,
    /// Optional payload data signals captured for beat samples.
    pub data_signals: Vec<String>,
}

/// Options controlling Seam 4 ([`WaveDb::query_wave_window`]).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct WindowQueryOptions {
    /// Maximum token budget for the emitted [`EvidencePacket`] (default `1800`).
    pub max_tokens: usize,
    /// Maximum number of target signals summarized when `signals` expands broadly (default `32`).
    pub max_signals: usize,
    /// Optional clock signal path for cycle-accurate dwell/stall/burst counting on posedges.
    pub clock_signal: Option<String>,
    /// Fallback tick-to-cycle divisor when `clock_signal` is omitted (default `1`).
    pub cycle_period: Option<u64>,
    /// Minimum unchanged cycles to emit an automatic `stuck_at` interval (`0` disables).
    pub stall_min_cycles: u64,
    /// Explicit multi-signal condition stalls to detect.
    pub stall_conditions: Vec<StallCondSpec>,
    /// Explicit FSM signals and optional state encoding names.
    pub fsm_signals: Vec<FsmSpec>,
    /// Auto-detect `*state*`/`*fsm*` signals (`<= 16` bits, `>= 2` transitions) when `true`.
    pub auto_detect_fsm: bool,
    /// Protocol valid/ready burst definitions.
    pub protocol_bursts: Vec<BurstSpec>,
}

impl Default for WindowQueryOptions {
    fn default() -> Self {
        Self {
            max_tokens: WaveDb::DEFAULT_MAX_TOKENS,
            max_signals: 32,
            clock_signal: None,
            cycle_period: None,
            stall_min_cycles: 4,
            stall_conditions: Vec::new(),
            fsm_signals: Vec::new(),
            auto_detect_fsm: true,
            protocol_bursts: Vec::new(),
        }
    }
}

/// Port pair mapping between a reference trace (e.g. SystemC) and a DUT trace (e.g. SystemVerilog).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortMapping {
    /// Signal path inside `ref_trace`.
    pub ref_signal: String,
    /// Signal path inside `dut_trace`.
    pub dut_signal: String,
    /// True when the reference port is 2-state (trips SV->SC X-guard if DUT emits `X`/`Z`).
    pub is_two_state_ref: bool,
    /// Skip value-mismatch comparison when `ref_trace` itself carries `X`/`Z`.
    pub ignore_x_on_ref: bool,
}

/// Options and port mappings for Seam 5 ([`diff_traces`]).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TraceMapping {
    /// Explicit reference-to-DUT port mappings.
    pub ports: Vec<PortMapping>,
    /// When `ports` is empty, automatically pair identical hierarchical paths present in both DBs.
    pub auto_match_by_name: bool,
    /// Inclusive comparison start timestamp.
    pub t_start: u64,
    /// Optional inclusive comparison end timestamp (`None` uses `max(ref.end_time, dut.end_time)`).
    pub t_end: Option<u64>,
    /// Optional clock signal path for posedge-sampled comparison.
    pub clock_signal: Option<String>,
    /// Backward causal cone depth embedded at `T_div` (default `4`).
    pub cone_depth: usize,
    /// Maximum token budget for the emitted [`EvidencePacket`] (default `1800`).
    pub max_tokens: usize,
}

impl Default for TraceMapping {
    fn default() -> Self {
        Self {
            ports: Vec::new(),
            auto_match_by_name: true,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 4,
            max_tokens: WaveDb::DEFAULT_MAX_TOKENS,
        }
    }
}

impl WaveDb {
    /// Seam 1: Inspects settled signal values at `time` matching a scope prefix or `*`/`?` glob.
    #[must_use]
    pub fn inspect_state(
        &self,
        scope_or_glob: &str,
        time: u64,
        max_signals: usize,
    ) -> EvidencePacket {
        self.inspect_state_with_budget(scope_or_glob, time, max_signals, self.max_tokens())
    }

    /// Seam 1 with an explicit `max_tokens` compaction budget.
    #[must_use]
    pub fn inspect_state_with_budget(
        &self,
        scope_or_glob: &str,
        time: u64,
        max_signals: usize,
        max_tokens: usize,
    ) -> EvidencePacket {
        let matched = self.match_signals(scope_or_glob);
        let total_matched = matched.len();
        let mut x_count = 0usize;
        let mut z_count = 0usize;
        let mut forced_count = 0usize;
        let mut entries = Vec::with_capacity(total_matched.min(max_signals));
        let mut warnings = Vec::new();
        let mut compaction_notes = Vec::new();
        let mut truncated = false;

        for &id in &matched {
            let Some(meta) = self.signal_meta(id) else {
                continue;
            };
            let sample = self.sample_at(id, time);
            let val = sample.map_or_else(|| meta.init.clone(), |s| s.value.clone());
            let str_val = sample.and_then(|s| s.string_value.as_deref());
            let sample_time = sample.map_or(0, |s| s.time);
            let has_x = val.has_x();
            let has_z = val.has_z();
            let forced = val.is_forced();
            if has_x {
                x_count += 1;
            }
            if has_z {
                z_count += 1;
            }
            if forced {
                forced_count += 1;
            }
            if entries.len() < max_signals {
                let formatted = self.format_value_for_signal(id, &val, str_val);
                let hex = match meta.kind {
                    crate::model::WaveVarKind::Logic | crate::model::WaveVarKind::Event => {
                        Some(val.format_hex())
                    }
                    _ => None,
                };
                entries.push(InspectSignalEntry {
                    path: meta.full_path.clone(),
                    width: meta.width,
                    value: formatted,
                    hex,
                    has_x,
                    has_z,
                    xz_bit_count: val.xz_bit_count(),
                    xz_bits: val.xz_bits(16),
                    forced,
                    sample_time,
                });
            }
        }

        if total_matched > entries.len() {
            truncated = true;
            compaction_notes.push(format!(
                "capped inspect_state output to {} of {total_matched} matched signals",
                entries.len()
            ));
        }

        let status = if total_matched == 0 {
            let candidates: Vec<&str> = self.by_path().keys().map(String::as_str).collect();
            let hints = closest_matches(scope_or_glob, candidates, 3);
            let mut msg = format!("no signals matched '{scope_or_glob}'");
            if !hints.is_empty() {
                let _ = write!(msg, " (did you mean: {}?)", hints.join(", "));
            }
            warnings.push(msg);
            if self.signal_count() == 0 {
                "empty"
            } else {
                "not_found"
            }
        } else {
            "ok"
        };

        EvidencePacket {
            schema: EVIDENCE_SCHEMA_V1,
            kind: EvidenceKind::InspectState,
            status,
            token_estimate: 0,
            max_tokens: max_tokens.max(128),
            truncated,
            compaction_notes,
            warnings,
            payload: EvidencePayload::InspectState(InspectStatePayload {
                time,
                query: scope_or_glob.to_string(),
                total_matched,
                returned: entries.len(),
                x_count,
                z_count,
                forced_count,
                signals: entries,
            }),
        }
        .compact_and_finalize()
    }

    /// Seam 2: Walks the backward active driver cone of `signal` at `time` up to `max_depth`,
    /// preserving `svlang` `file:line` spans, evaluated branch predicates, and optional `what_if`.
    #[must_use]
    pub fn active_driver_cone(
        &self,
        signal: &str,
        time: u64,
        max_depth: usize,
        what_if: Option<&WhatIfSummary>,
    ) -> EvidencePacket {
        self.active_driver_cone_with_budget(signal, time, max_depth, what_if, self.max_tokens())
    }

    /// Seam 2 with an explicit `max_tokens` compaction budget.
    #[must_use]
    pub fn active_driver_cone_with_budget(
        &self,
        signal: &str,
        time: u64,
        max_depth: usize,
        what_if: Option<&WhatIfSummary>,
        max_tokens: usize,
    ) -> EvidencePacket {
        let Some(root_id) = self.signal_id(signal) else {
            let hints = closest_matches(signal, self.by_path().keys().map(String::as_str), 3);
            let mut msg = format!("unknown signal '{signal}'");
            if !hints.is_empty() {
                let _ = write!(msg, " (did you mean: {}?)", hints.join(", "));
            }
            return EvidencePacket {
                schema: EVIDENCE_SCHEMA_V1,
                kind: EvidenceKind::ActiveDriverCone,
                status: "not_found",
                token_estimate: 0,
                max_tokens: max_tokens.max(128),
                truncated: false,
                compaction_notes: Vec::new(),
                warnings: vec![msg],
                payload: EvidencePayload::ActiveDriverCone(ActiveDriverConePayload {
                    target: signal.to_string(),
                    query_time: time,
                    max_depth,
                    cone_hash: "0x0000000000000000".to_string(),
                    root_causes: Vec::new(),
                    chain: Vec::new(),
                    what_if: what_if.cloned(),
                }),
            }
            .compact_and_finalize();
        };

        let mut warnings = Vec::new();
        let mut saw_static_fallback = false;
        let mut visited: BTreeSet<WaveSignalId> = BTreeSet::new();
        let mut queue: VecDeque<(WaveSignalId, u64, usize)> = VecDeque::new();
        let mut chain = Vec::new();
        let mut root_causes: BTreeSet<String> = BTreeSet::new();
        let mut cycle_terminals: BTreeSet<String> = BTreeSet::new();

        visited.insert(root_id);
        queue.push_back((root_id, time, 0));

        while let Some((sig, cur_t, depth)) = queue.pop_front() {
            let Some(meta) = self.signal_meta(sig) else {
                continue;
            };
            let sample = self.sample_at(sig, cur_t);
            let (obs_t, obs_delta, obs_val, str_val) = match sample {
                Some(s) => (s.time, s.delta, s.value.clone(), s.string_value.as_deref()),
                None => (0, 0, meta.init.clone(), None),
            };
            let formatted = self.format_value_for_signal(sig, &obs_val, str_val);

            let (source, process, stmt_id, loc, branches, reads) = if let Some(attr) = self
                .attribution_at(sig, obs_t, obs_delta)
                .filter(|a| a.time == obs_t && a.delta == obs_delta)
            {
                (
                    "dynamic".to_string(),
                    Some(attr.process.clone()),
                    attr.stmt_id,
                    attr.loc.and_then(|l| self.resolve_loc(l)),
                    self.format_branches(&attr.branches),
                    attr.reads.clone(),
                )
            } else {
                let static_list = self.static_drivers(sig);
                if let Some(first) = static_list.first() {
                    saw_static_fallback = true;
                    let mut merged_reads = Vec::new();
                    for d in static_list {
                        for &r in &d.reads {
                            if !merged_reads.contains(&r) {
                                merged_reads.push(r);
                            }
                        }
                    }
                    let mut branches = Vec::new();
                    if let Some(hint) = &first.condition_hint {
                        branches.push(PacketBranchOutcome {
                            loc: first.loc.and_then(|l| self.resolve_loc(l)),
                            kind: "static".to_string(),
                            condition: hint.clone(),
                            evaluated: "static".to_string(),
                            taken: true,
                        });
                    }
                    (
                        "static_fallback".to_string(),
                        Some(first.process.clone()),
                        None,
                        first.loc.and_then(|l| self.resolve_loc(l)),
                        branches,
                        merged_reads,
                    )
                } else {
                    (
                        "primary_or_unattributed".to_string(),
                        None,
                        None,
                        meta.decl_loc.and_then(|l| self.resolve_loc(l)),
                        Vec::new(),
                        Vec::new(),
                    )
                }
            };

            let mut upstream_paths = Vec::with_capacity(reads.len());
            for &up_id in &reads {
                if let Some(up_meta) = self.signal_meta(up_id) {
                    upstream_paths.push(up_meta.full_path.clone());
                }
            }

            let mut enqueued_any = false;
            if depth < max_depth {
                for &up_id in &reads {
                    if visited.insert(up_id) {
                        queue.push_back((up_id, obs_t, depth + 1));
                        enqueued_any = true;
                    }
                }
            }

            if upstream_paths.is_empty() || depth >= max_depth {
                root_causes.insert(meta.full_path.clone());
            } else if !enqueued_any {
                cycle_terminals.insert(meta.full_path.clone());
            }

            chain.push(DriverConeNode {
                depth,
                path: meta.full_path.clone(),
                time: obs_t,
                delta: obs_delta,
                value: formatted,
                has_x: obs_val.has_x(),
                has_z: obs_val.has_z(),
                forced: obs_val.is_forced(),
                source,
                process,
                stmt_id,
                loc,
                branches,
                upstream: upstream_paths,
            });
        }

        if root_causes.is_empty() && !chain.is_empty() {
            if !cycle_terminals.is_empty() {
                root_causes.extend(cycle_terminals);
            } else if let Some(last) = chain.last() {
                root_causes.insert(last.path.clone());
            }
        }

        if saw_static_fallback {
            warnings.push(
                "static_fallback: dynamic attribution unavailable for some nodes".to_string(),
            );
        }

        let cone_hash = compute_cone_hash(&chain);
        let target_path = self
            .signal_meta(root_id)
            .map_or_else(|| signal.to_string(), |m| m.full_path.clone());

        EvidencePacket {
            schema: EVIDENCE_SCHEMA_V1,
            kind: EvidenceKind::ActiveDriverCone,
            status: "ok",
            token_estimate: 0,
            max_tokens: max_tokens.max(128),
            truncated: false,
            compaction_notes: Vec::new(),
            warnings,
            payload: EvidencePayload::ActiveDriverCone(ActiveDriverConePayload {
                target: target_path,
                query_time: time,
                max_depth,
                cone_hash,
                root_causes: root_causes.into_iter().collect(),
                chain,
                what_if: what_if.cloned(),
            }),
        }
        .compact_and_finalize()
    }

    /// Seam 3: Walks backward over planar `xz_words != 0` to find the exact first cycle, delta,
    /// process, and `file:line` statement that injected `X` into `signal`.
    #[must_use]
    pub fn find_x_origin(&self, signal: &str, time: u64) -> EvidencePacket {
        self.find_x_origin_with_budget(signal, time, self.max_tokens())
    }

    /// Seam 3 with an explicit `max_tokens` compaction budget.
    #[must_use]
    pub fn find_x_origin_with_budget(
        &self,
        signal: &str,
        time: u64,
        max_tokens: usize,
    ) -> EvidencePacket {
        const MAX_X_HOPS: usize = 64;

        let Some(root_id) = self.signal_id(signal) else {
            let hints = closest_matches(signal, self.by_path().keys().map(String::as_str), 3);
            let mut msg = format!("unknown signal '{signal}'");
            if !hints.is_empty() {
                let _ = write!(msg, " (did you mean: {}?)", hints.join(", "));
            }
            return EvidencePacket {
                schema: EVIDENCE_SCHEMA_V1,
                kind: EvidenceKind::FindXOrigin,
                status: "not_found",
                token_estimate: 0,
                max_tokens: max_tokens.max(128),
                truncated: false,
                compaction_notes: Vec::new(),
                warnings: vec![msg],
                payload: EvidencePayload::FindXOrigin(FindXOriginPayload {
                    target: signal.to_string(),
                    query_time: time,
                    found: false,
                    target_value: String::new(),
                    origin_signal: None,
                    origin_time: None,
                    origin_delta: None,
                    origin_value: None,
                    injection_kind: None,
                    origin_process: None,
                    origin_stmt_id: None,
                    origin_loc: None,
                    origin_branches: Vec::new(),
                    chain: Vec::new(),
                }),
            }
            .compact_and_finalize();
        };

        let Some(root_meta) = self.signal_meta(root_id) else {
            return empty_x_origin_packet(signal, time, max_tokens, "not_found", String::new());
        };
        let target_sample = self.sample_at(root_id, time);
        let target_val = target_sample.map_or_else(|| root_meta.init.clone(), |s| s.value.clone());
        let target_formatted = self.format_value_for_signal(
            root_id,
            &target_val,
            target_sample.and_then(|s| s.string_value.as_deref()),
        );

        if target_val.is_known() {
            return empty_x_origin_packet(
                &root_meta.full_path,
                time,
                max_tokens,
                "known_at_time",
                target_formatted,
            );
        }

        let mut warnings = Vec::new();
        let mut saw_static_or_unattributed = false;
        let mut visited: BTreeSet<WaveSignalId> = BTreeSet::new();
        let mut cur_sig = root_id;
        let mut cur_up_to_t = time;
        let mut cur_up_to_d = u32::MAX;
        let mut chain = Vec::new();

        let mut origin_signal = None;
        let mut origin_time = None;
        let mut origin_delta = None;
        let mut origin_value = None;
        let mut injection_kind = None;
        let mut origin_process = None;
        let mut origin_stmt_id = None;
        let mut origin_loc = None;
        let mut origin_branches = Vec::new();

        for depth in 0..MAX_X_HOPS {
            visited.insert(cur_sig);
            let Some(meta) = self.signal_meta(cur_sig) else {
                break;
            };
            let (birth_t, birth_delta, birth_val) =
                self.find_x_birth(cur_sig, cur_up_to_t, cur_up_to_d);
            let birth_formatted = self.format_value_for_signal(cur_sig, &birth_val, None);

            // Only accept a dynamic attribution from the exact X-birth (time, delta) so an earlier
            // delta's attribution does not get blamed for a later unattributed X-birth.
            let dyn_attr: Option<&DriverAttribution> = self
                .attribution_at(cur_sig, birth_t, birth_delta)
                .filter(|a| a.time == birth_t && a.delta == birth_delta);
            let static_list: &[StaticDriver] = self.static_drivers(cur_sig);

            let (process, stmt_id, loc, branches, reads, explicit_kind) =
                if let Some(attr) = dyn_attr {
                    (
                        Some(attr.process.clone()),
                        attr.stmt_id,
                        attr.loc.and_then(|l| self.resolve_loc(l)),
                        self.format_branches(&attr.branches),
                        attr.reads.clone(),
                        attr.x_injection,
                    )
                } else if let Some(first) = static_list.first() {
                    saw_static_or_unattributed = true;
                    let mut merged_reads = Vec::new();
                    for d in static_list {
                        for &r in &d.reads {
                            if !merged_reads.contains(&r) {
                                merged_reads.push(r);
                            }
                        }
                    }
                    (
                        Some(first.process.clone()),
                        None,
                        first.loc.and_then(|l| self.resolve_loc(l)),
                        Vec::new(),
                        merged_reads,
                        None,
                    )
                } else {
                    saw_static_or_unattributed = true;
                    (
                        None,
                        None,
                        meta.decl_loc.and_then(|l| self.resolve_loc(l)),
                        Vec::new(),
                        Vec::new(),
                        None,
                    )
                };

            let mut x_input_ids = Vec::new();
            let mut x_input_paths = Vec::new();
            for &up_id in &reads {
                if let Some(up_val) = self.value_at_delta(up_id, birth_t, birth_delta) {
                    if !up_val.is_known() {
                        x_input_ids.push(up_id);
                        if let Some(up_meta) = self.signal_meta(up_id) {
                            x_input_paths.push(up_meta.full_path.clone());
                        }
                    }
                }
            }

            let next_hop = x_input_ids
                .iter()
                .copied()
                .filter(|id| !visited.contains(id))
                .max_by(|&a, &b| {
                    let (ta, da, _) = self.find_x_birth(a, birth_t, birth_delta);
                    let (tb, db, _) = self.find_x_birth(b, birth_t, birth_delta);
                    (ta, da).cmp(&(tb, db)).then_with(|| b.0.cmp(&a.0))
                });

            let local_override = explicit_kind.filter(|k| k.is_local_root());
            let is_root = local_override.is_some() || next_hop.is_none();

            chain.push(XOriginStep {
                depth,
                signal: meta.full_path.clone(),
                time: birth_t,
                delta: birth_delta,
                value: birth_formatted.clone(),
                has_x: birth_val.has_x(),
                has_z: birth_val.has_z(),
                process: process.clone(),
                stmt_id,
                loc: loc.clone(),
                branches: branches.clone(),
                x_inputs: x_input_paths,
            });

            if is_root {
                let kind = if let Some(k) = local_override {
                    k
                } else if birth_val.is_forced() {
                    XInjectionKind::ForceX
                } else if birth_val.has_z() && !birth_val.has_x() {
                    XInjectionKind::UndrivenZ
                } else if meta.is_net && birth_val.has_x() {
                    XInjectionKind::TristateContention
                } else if birth_t == 0 && birth_delta == 0 && dyn_attr.is_none() {
                    XInjectionKind::Uninit
                } else if dyn_attr.is_some() {
                    XInjectionKind::ExplicitXLiteral
                } else {
                    XInjectionKind::UnknownOrigin
                };

                origin_signal = Some(meta.full_path.clone());
                origin_time = Some(birth_t);
                origin_delta = Some(birth_delta);
                origin_value = Some(birth_formatted);
                injection_kind = Some(kind.as_str().to_string());
                origin_process = process;
                origin_stmt_id = stmt_id;
                origin_loc = loc;
                origin_branches = branches;
                break;
            }

            if let Some(up_sig) = next_hop {
                cur_sig = up_sig;
                cur_up_to_t = birth_t;
                cur_up_to_d = birth_delta;
            } else {
                break;
            }
        }

        if saw_static_or_unattributed {
            warnings.push(
                "static_or_unattributed: some nodes lacked dynamic write attribution".to_string(),
            );
        }

        EvidencePacket {
            schema: EVIDENCE_SCHEMA_V1,
            kind: EvidenceKind::FindXOrigin,
            status: "ok",
            token_estimate: 0,
            max_tokens: max_tokens.max(128),
            truncated: false,
            compaction_notes: Vec::new(),
            warnings,
            payload: EvidencePayload::FindXOrigin(FindXOriginPayload {
                target: root_meta.full_path.clone(),
                query_time: time,
                found: true,
                target_value: target_formatted,
                origin_signal,
                origin_time,
                origin_delta,
                origin_value,
                injection_kind,
                origin_process,
                origin_stmt_id,
                origin_loc,
                origin_branches,
                chain,
            }),
        }
        .compact_and_finalize()
    }

    /// Seam 4: Summarizes transitions, stuck-at/condition stalls, FSM dwell timelines, and
    /// valid/ready protocol bursts across `[t_start, t_end]`.
    #[must_use]
    pub fn query_wave_window(
        &self,
        signals: &[String],
        t_start: u64,
        t_end: u64,
        options: &WindowQueryOptions,
    ) -> EvidencePacket {
        let max_tokens = options.max_tokens.max(128);
        if t_end < t_start {
            return EvidencePacket {
                schema: EVIDENCE_SCHEMA_V1,
                kind: EvidenceKind::QueryWaveWindow,
                status: "invalid_query",
                token_estimate: 0,
                max_tokens,
                truncated: false,
                compaction_notes: Vec::new(),
                warnings: vec![format!(
                    "invalid window [{t_start}, {t_end}]: t_end < t_start"
                )],
                payload: EvidencePayload::QueryWaveWindow(QueryWaveWindowPayload {
                    t_start,
                    t_end,
                    signals: Vec::new(),
                    stall_intervals: Vec::new(),
                    fsm_timelines: Vec::new(),
                    protocol_bursts: Vec::new(),
                }),
            }
            .compact_and_finalize();
        }

        let mut warnings = Vec::new();
        let mut compaction_notes = Vec::new();
        let mut truncated = false;

        let mut target_ids: Vec<WaveSignalId> = Vec::new();
        let mut seen_ids: BTreeSet<WaveSignalId> = BTreeSet::new();
        if signals.is_empty() {
            for &id in self.by_path().values() {
                if seen_ids.insert(id) {
                    target_ids.push(id);
                }
            }
        } else {
            for pat in signals {
                let matched = self.match_signals(pat);
                if matched.is_empty() {
                    warnings.push(format!("no signals matched window pattern '{pat}'"));
                }
                for id in matched {
                    if seen_ids.insert(id) {
                        target_ids.push(id);
                    }
                }
            }
        }

        let max_sigs = options.max_signals.max(1);
        if target_ids.len() > max_sigs {
            truncated = true;
            compaction_notes.push(format!(
                "capped query_wave_window signals to {max_sigs} of {}",
                target_ids.len()
            ));
            target_ids.truncate(max_sigs);
        }

        let clock_posedges = self.extract_clock_posedges(
            options.clock_signal.as_deref(),
            t_start,
            t_end,
            &mut warnings,
        );
        let cycle_counter = CycleCounter {
            posedges: clock_posedges.as_deref(),
            period: options.cycle_period.filter(|&p| p > 0),
        };

        let mut summaries = Vec::with_capacity(target_ids.len());
        let mut stall_intervals = Vec::new();

        for &id in &target_ids {
            let Some(meta) = self.signal_meta(id) else {
                continue;
            };
            let is_event = meta.kind == WaveVarKind::Event;
            let is_string = meta.kind == WaveVarKind::String;
            let first_sample = self.sample_at(id, t_start);
            let last_sample = self.sample_at(id, t_end);
            let first_val = first_sample.map_or_else(|| meta.init.clone(), |s| s.value.clone());
            let first_str = first_sample.and_then(|s| s.string_value.as_deref());
            let last_str = last_sample.and_then(|s| s.string_value.as_deref());

            let all_samples = self.samples(id);
            let start_idx = if is_event {
                all_samples.partition_point(|s| s.time < t_start)
            } else {
                all_samples.partition_point(|s| s.time <= t_start)
            };
            let end_idx = all_samples.partition_point(|s| s.time <= t_end);

            let mut transitions = 0usize;
            let mut x_transitions = 0usize;
            let mut distinct: BTreeSet<String> = BTreeSet::new();
            let first_fmt = self.format_value_for_signal(id, &first_val, first_str);
            let last_val = last_sample.map_or_else(|| meta.init.clone(), |s| s.value.clone());
            let last_fmt = self.format_value_for_signal(id, &last_val, last_str);
            if !is_event || first_sample.is_some() {
                distinct.insert(first_fmt.clone());
            }
            let mut any_x = if is_string || is_event {
                false
            } else {
                first_val.has_x()
            };
            let mut any_z = if is_string || is_event {
                false
            } else {
                first_val.has_z()
            };

            let mut prev_val = first_val.clone();
            let mut prev_str = first_str.map(ToOwned::to_owned);
            let mut prev_fmt = first_fmt.clone();
            let mut hold_start = t_start;

            for s in &all_samples[start_idx..end_idx] {
                let changed = if is_event {
                    true
                } else if is_string {
                    s.value != prev_val || s.string_value != prev_str
                } else {
                    s.value != prev_val
                };
                if changed {
                    transitions += 1;
                    if !is_event && !is_string && !s.value.is_known() && prev_val.is_known() {
                        x_transitions += 1;
                    }
                    if !is_event && options.stall_min_cycles > 0 && s.time > hold_start {
                        let cycles = cycle_counter.count(hold_start, s.time);
                        if cycles >= options.stall_min_cycles {
                            stall_intervals.push(StallInterval {
                                kind: "stuck_at".to_string(),
                                label: format!("stuck_at:{}", meta.name),
                                signal: meta.full_path.clone(),
                                value_or_cond: prev_fmt.clone(),
                                t_start: hold_start,
                                t_end: s.time,
                                cycles,
                            });
                        }
                    }
                    hold_start = s.time;
                    prev_val = s.value.clone();
                    prev_str.clone_from(&s.string_value);
                    prev_fmt =
                        self.format_value_for_signal(id, &s.value, s.string_value.as_deref());
                }
                if !is_string && !is_event {
                    if s.value.has_x() {
                        any_x = true;
                    }
                    if s.value.has_z() {
                        any_z = true;
                    }
                }
                distinct.insert(self.format_value_for_signal(
                    id,
                    &s.value,
                    s.string_value.as_deref(),
                ));
            }
            if !is_event && options.stall_min_cycles > 0 && t_end > hold_start {
                let cycles = cycle_counter.count(hold_start, t_end);
                if cycles >= options.stall_min_cycles {
                    stall_intervals.push(StallInterval {
                        kind: "stuck_at".to_string(),
                        label: format!("stuck_at:{}", meta.name),
                        signal: meta.full_path.clone(),
                        value_or_cond: prev_fmt,
                        t_start: hold_start,
                        t_end,
                        cycles,
                    });
                }
            }

            summaries.push(SignalWindowSummary {
                path: meta.full_path.clone(),
                width: meta.width,
                transitions,
                x_transitions,
                first_value: first_fmt,
                last_value: last_fmt,
                distinct_values: distinct.len(),
                has_x: any_x,
                has_z: any_z,
            });
        }

        // Condition stalls
        for cond in &options.stall_conditions {
            if let Some(mut intervals) =
                self.compute_condition_stalls(cond, t_start, t_end, &cycle_counter, &mut warnings)
            {
                stall_intervals.append(&mut intervals);
            }
        }
        stall_intervals.sort_by(|a, b| {
            a.t_start
                .cmp(&b.t_start)
                .then_with(|| a.signal.cmp(&b.signal))
                .then_with(|| a.label.cmp(&b.label))
        });

        // FSM timelines (explicit + optional auto-detect)
        let mut fsm_timelines = Vec::new();
        let mut fsm_seen: BTreeSet<WaveSignalId> = BTreeSet::new();
        for spec in &options.fsm_signals {
            let Some(id) = self.signal_id(&spec.signal) else {
                warnings.push(format!("FSM signal '{}' not found", spec.signal));
                continue;
            };
            if fsm_seen.insert(id) {
                if let Some(tl) = self.build_fsm_timeline(
                    id,
                    Some(&spec.state_names),
                    t_start,
                    t_end,
                    &cycle_counter,
                ) {
                    fsm_timelines.push(tl);
                }
            }
        }
        if options.auto_detect_fsm {
            for (sum, &id) in summaries.iter().zip(&target_ids) {
                if fsm_seen.contains(&id) {
                    continue;
                }
                let lower = sum.path.to_ascii_lowercase();
                if (lower.contains("state") || lower.contains("fsm"))
                    && sum.width <= 16
                    && sum.transitions >= 2
                {
                    fsm_seen.insert(id);
                    if let Some(tl) =
                        self.build_fsm_timeline(id, None, t_start, t_end, &cycle_counter)
                    {
                        fsm_timelines.push(tl);
                    }
                }
            }
        }

        // Protocol bursts
        let mut protocol_bursts = Vec::new();
        for burst in &options.protocol_bursts {
            self.collect_protocol_bursts(
                burst,
                t_start,
                t_end,
                clock_posedges.as_deref(),
                &mut protocol_bursts,
                &mut warnings,
            );
        }

        let status =
            if summaries.is_empty() && stall_intervals.is_empty() && protocol_bursts.is_empty() {
                "empty"
            } else {
                "ok"
            };

        EvidencePacket {
            schema: EVIDENCE_SCHEMA_V1,
            kind: EvidenceKind::QueryWaveWindow,
            status,
            token_estimate: 0,
            max_tokens,
            truncated,
            compaction_notes,
            warnings,
            payload: EvidencePayload::QueryWaveWindow(QueryWaveWindowPayload {
                t_start,
                t_end,
                signals: summaries,
                stall_intervals,
                fsm_timelines,
                protocol_bursts,
            }),
        }
        .compact_and_finalize()
    }

    /// Seam 5: Compares `ref_trace` and `dut_trace` across mapped ports to pinpoint the exact
    /// first divergence timestamp `T_div`, SV->SC 2-state X-guard violations, and local causal cone.
    #[must_use]
    pub fn diff_traces(
        ref_trace: &Self,
        dut_trace: &Self,
        mapping: &TraceMapping,
    ) -> EvidencePacket {
        diff_traces(ref_trace, dut_trace, mapping)
    }

    fn format_branches(&self, branches: &[BranchOutcome]) -> Vec<PacketBranchOutcome> {
        branches
            .iter()
            .map(|b| PacketBranchOutcome {
                loc: self.resolve_loc(b.loc),
                kind: b.kind.as_str().to_string(),
                condition: b.condition.clone(),
                evaluated: b.evaluated.clone(),
                taken: b.taken,
            })
            .collect()
    }

    fn find_x_birth(
        &self,
        sig: WaveSignalId,
        up_to_time: u64,
        up_to_delta: u32,
    ) -> (u64, u32, WaveValue) {
        let Some(meta) = self.signal_meta(sig) else {
            return (0, 0, WaveValue::all_x(1, false));
        };
        let samples = self.samples(sig);
        let idx = samples.partition_point(|s| (s.time, s.delta) <= (up_to_time, up_to_delta));
        if idx == 0 {
            return (0, 0, meta.init.clone());
        }
        let mut j = idx - 1;
        let target_has_x = samples[j].value.has_x();
        loop {
            if j == 0 {
                let init_matches = if target_has_x {
                    meta.init.has_x()
                } else {
                    !meta.init.has_x() && meta.init.has_z()
                };
                if !init_matches || (samples[0].time == 0 && samples[0].delta == 0) {
                    return (samples[0].time, samples[0].delta, samples[0].value.clone());
                }
                return (0, 0, meta.init.clone());
            }
            let prev_matches = if target_has_x {
                samples[j - 1].value.has_x()
            } else {
                !samples[j - 1].value.has_x() && samples[j - 1].value.has_z()
            };
            if !prev_matches {
                return (samples[j].time, samples[j].delta, samples[j].value.clone());
            }
            j -= 1;
        }
    }

    fn extract_clock_posedges(
        &self,
        clock_signal: Option<&str>,
        t_start: u64,
        t_end: u64,
        warnings: &mut Vec<String>,
    ) -> Option<Vec<u64>> {
        let clk_path = clock_signal?;
        let Some(clk_id) = self.signal_id(clk_path) else {
            warnings.push(format!(
                "clock signal '{clk_path}' not found; falling back to tick intervals"
            ));
            return None;
        };
        let samples = self.samples(clk_id);
        let mut posedges = Vec::new();
        let mut prev_bit = self
            .signal_meta(clk_id)
            .map_or(WaveBit4::Zero, |m| m.init.bit(0));
        let mut i = 0usize;
        while i < samples.len() {
            let t = samples[i].time;
            if t > t_end {
                break;
            }
            // Evaluate the settled (last-delta) clock value at timestamp `t` so
            // intra-timestep 0-delay glitches (`0 -> 1 -> 0`) do not create false
            // sampling edges, matching Postponed lockstep sampling.
            let mut j = i + 1;
            while j < samples.len() && samples[j].time == t {
                j += 1;
            }
            let settled_bit = samples[j - 1].value.bit(0);
            if t >= t_start && prev_bit != WaveBit4::One && settled_bit == WaveBit4::One {
                posedge_push_unique(&mut posedges, t);
            }
            prev_bit = settled_bit;
            i = j;
        }
        Some(posedges)
    }

    fn compute_condition_stalls(
        &self,
        cond: &StallCondSpec,
        t_start: u64,
        t_end: u64,
        cycles: &CycleCounter<'_>,
        warnings: &mut Vec<String>,
    ) -> Option<Vec<StallInterval>> {
        if cond.terms.is_empty() {
            return None;
        }
        let mut parsed_terms = Vec::with_capacity(cond.terms.len());
        let mut sig_names = Vec::with_capacity(cond.terms.len());
        let mut timestamps: BTreeSet<u64> = BTreeSet::new();
        timestamps.insert(t_start);
        timestamps.insert(t_end);

        for (sig_pat, lit_str) in &cond.terms {
            let Some(sig_id) = self.signal_id(sig_pat) else {
                warnings.push(format!(
                    "stall condition '{}' signal '{sig_pat}' not found",
                    cond.label
                ));
                return None;
            };
            let Some(expected) = WaveValue::parse_sv_literal(lit_str) else {
                warnings.push(format!(
                    "stall condition '{}' invalid literal '{lit_str}'",
                    cond.label
                ));
                return None;
            };
            let meta = self.signal_meta(sig_id)?;
            let aligned_expected = expected.resize(meta.width, meta.signed);
            for s in self.samples(sig_id) {
                if s.time >= t_start && s.time <= t_end {
                    timestamps.insert(s.time);
                }
            }
            sig_names.push(meta.full_path.clone());
            parsed_terms.push((sig_id, aligned_expected));
        }

        let eval_all = |t: u64| -> bool {
            parsed_terms.iter().all(|(id, expected)| {
                self.value_at(*id, t).is_some_and(|v| {
                    v.val_words() == expected.val_words() && v.xz_words() == expected.xz_words()
                })
            })
        };

        let mut out = Vec::new();
        let times: Vec<u64> = timestamps.into_iter().collect();
        let mut active_start: Option<u64> = None;

        for &t in &times {
            let holds = eval_all(t);
            match (active_start, holds) {
                (None, true) => active_start = Some(t),
                (Some(start), false) => {
                    let cyc = cycles.count(start, t);
                    if cyc >= cond.min_cycles {
                        out.push(StallInterval {
                            kind: "condition_stall".to_string(),
                            label: cond.label.clone(),
                            signal: sig_names.join(" & "),
                            value_or_cond: cond
                                .terms
                                .iter()
                                .map(|(s, v)| format!("{s}=={v}"))
                                .collect::<Vec<_>>()
                                .join(" && "),
                            t_start: start,
                            t_end: t,
                            cycles: cyc,
                        });
                    }
                    active_start = None;
                }
                _ => {}
            }
        }
        if let Some(start) = active_start {
            let cyc = cycles.count(start, t_end);
            if cyc >= cond.min_cycles {
                out.push(StallInterval {
                    kind: "condition_stall".to_string(),
                    label: cond.label.clone(),
                    signal: sig_names.join(" & "),
                    value_or_cond: cond
                        .terms
                        .iter()
                        .map(|(s, v)| format!("{s}=={v}"))
                        .collect::<Vec<_>>()
                        .join(" && "),
                    t_start: start,
                    t_end,
                    cycles: cyc,
                });
            }
        }

        Some(out)
    }

    fn build_fsm_timeline(
        &self,
        id: WaveSignalId,
        state_names: Option<&BTreeMap<String, String>>,
        t_start: u64,
        t_end: u64,
        cycles: &CycleCounter<'_>,
    ) -> Option<FsmTimeline> {
        let meta = self.signal_meta(id)?;
        let label_for = |val: &WaveValue| -> String {
            let sv = val.format_compact_sv();
            if let Some(map) = state_names {
                if let Some(name) = map.get(&sv) {
                    return name.clone();
                }
                let hex = val.format_hex();
                if let Some(name) = map.get(&hex) {
                    return name.clone();
                }
                if let Some(u) = val.to_u64() {
                    let dec = u.to_string();
                    if let Some(name) = map.get(&dec) {
                        return name.clone();
                    }
                }
            }
            sv
        };

        let samples = self.samples(id);
        let start_idx = samples.partition_point(|s| s.time <= t_start);
        let end_idx = samples.partition_point(|s| s.time <= t_end);

        let mut cur_val = self
            .value_at(id, t_start)
            .unwrap_or_else(|| meta.init.clone());
        let mut cur_state = label_for(&cur_val);
        let mut seg_start = t_start;

        let mut transitions = Vec::new();
        let mut dwell_acc: BTreeMap<String, (usize, u64, u64, u64)> = BTreeMap::new();

        let mut record_dwell = |state: &str, a: u64, b: u64| {
            let ticks = b.saturating_sub(a);
            let cyc = cycles.count(a, b);
            let entry = dwell_acc.entry(state.to_string()).or_insert((0, 0, 0, 0));
            entry.0 += 1;
            entry.1 += ticks;
            entry.2 += cyc;
            entry.3 = entry.3.max(ticks);
        };

        for s in &samples[start_idx..end_idx] {
            if s.value != cur_val {
                let next_state = label_for(&s.value);
                record_dwell(&cur_state, seg_start, s.time);
                let loc = self
                    .attribution_at(id, s.time, s.delta)
                    .filter(|a| a.time == s.time && a.delta == s.delta)
                    .and_then(|a| a.loc)
                    .and_then(|l| self.resolve_loc(l));
                transitions.push(FsmTransition {
                    time: s.time,
                    from_state: cur_state,
                    to_state: next_state.clone(),
                    loc,
                });
                cur_val = s.value.clone();
                cur_state = next_state;
                seg_start = s.time;
            }
        }
        record_dwell(&cur_state, seg_start, t_end);

        let dwell = dwell_acc
            .into_iter()
            .map(
                |(state, (visits, total_ticks, total_cycles, max_dwell_ticks))| FsmDwell {
                    state,
                    visits,
                    total_ticks,
                    total_cycles,
                    max_dwell_ticks,
                },
            )
            .collect();

        Some(FsmTimeline {
            signal: meta.full_path.clone(),
            transitions,
            dwell,
        })
    }

    fn collect_protocol_bursts(
        &self,
        burst: &BurstSpec,
        t_start: u64,
        t_end: u64,
        clock_posedges: Option<&[u64]>,
        out: &mut Vec<ProtocolBurst>,
        warnings: &mut Vec<String>,
    ) {
        let Some(valid_id) = self.signal_id(&burst.valid_signal) else {
            warnings.push(format!(
                "burst '{}' valid signal '{}' not found",
                burst.name, burst.valid_signal
            ));
            return;
        };
        let ready_id = match &burst.ready_signal {
            Some(path) => {
                if let Some(id) = self.signal_id(path) {
                    Some(id)
                } else {
                    warnings.push(format!(
                        "burst '{}' ready signal '{path}' not found",
                        burst.name
                    ));
                    return;
                }
            }
            None => None,
        };
        let mut data_ids = Vec::new();
        for dp in &burst.data_signals {
            if let Some(id) = self.signal_id(dp) {
                data_ids.push(id);
            }
        }

        let eval_times: Vec<u64> = if let Some(edges) = clock_posedges {
            edges.to_vec()
        } else {
            let mut ts = BTreeSet::new();
            ts.insert(t_start);
            for s in self.samples(valid_id) {
                if s.time >= t_start && s.time <= t_end {
                    ts.insert(s.time);
                }
            }
            if let Some(rid) = ready_id {
                for s in self.samples(rid) {
                    if s.time >= t_start && s.time <= t_end {
                        ts.insert(s.time);
                    }
                }
            }
            ts.into_iter().collect()
        };

        let mut active: Option<(u64, u64, u64, u64, Vec<String>)> = None;

        for &t in &eval_times {
            let valid_high = self
                .value_at(valid_id, t)
                .is_some_and(|v| v.bit(0) == WaveBit4::One);
            if valid_high {
                let ready_high = ready_id.is_none_or(|rid| {
                    self.value_at(rid, t)
                        .is_some_and(|v| v.bit(0) == WaveBit4::One)
                });
                let state = active.get_or_insert_with(|| (t, t, 0, 0, Vec::new()));
                state.1 = t;
                if ready_high {
                    state.2 += 1;
                    if let Some(&d_id) = data_ids.first() {
                        if let Some(dv) = self.value_at(d_id, t) {
                            let fmt = self.format_value_for_signal(d_id, &dv, None);
                            state.4.push(fmt);
                        }
                    }
                } else {
                    state.3 += 1;
                }
            } else if let Some((b_start, b_end, beats, stalled, samples)) = active.take() {
                out.push(ProtocolBurst {
                    name: burst.name.clone(),
                    t_start: b_start,
                    t_end: b_end,
                    beats,
                    stalled_beats: stalled,
                    sample_values: cap_burst_samples(samples),
                });
            }
        }
        if let Some((b_start, b_end, beats, stalled, samples)) = active.take() {
            out.push(ProtocolBurst {
                name: burst.name.clone(),
                t_start: b_start,
                t_end: b_end,
                beats,
                stalled_beats: stalled,
                sample_values: cap_burst_samples(samples),
            });
        }
    }
}

/// Seam 5: Compares `ref_trace` and `dut_trace` across mapped ports to find exact `T_div`,
/// diverging signals, SV->SC 2-state X-guard violations, and local causal cone at `T_div`.
#[must_use]
pub fn diff_traces(
    ref_trace: &WaveDb,
    dut_trace: &WaveDb,
    mapping: &TraceMapping,
) -> EvidencePacket {
    let max_tokens = mapping.max_tokens.max(128);
    let t_end = mapping
        .t_end
        .unwrap_or_else(|| ref_trace.end_time().max(dut_trace.end_time()));
    if t_end < mapping.t_start {
        return EvidencePacket {
            schema: EVIDENCE_SCHEMA_V1,
            kind: EvidenceKind::DiffTraces,
            status: "invalid_query",
            token_estimate: 0,
            max_tokens,
            truncated: false,
            compaction_notes: Vec::new(),
            warnings: vec![format!(
                "invalid trace diff window [{}, {t_end}]",
                mapping.t_start
            )],
            payload: EvidencePayload::DiffTraces(DiffTracesPayload {
                equivalent: false,
                t_div: None,
                compared_ports: 0,
                divergences: Vec::new(),
                x_guard_violations: Vec::new(),
                local_causal_cone: Vec::new(),
                x_origin_summary: None,
            }),
        }
        .compact_and_finalize();
    }

    let mut warnings = Vec::new();
    let ref_exp = ref_trace.timescale_exponent();
    let dut_exp = dut_trace.timescale_exponent();
    if ref_exp != dut_exp {
        warnings.push(format!(
            "timescale mismatch: ref_trace has 10^({ref_exp})s while dut_trace has 10^({dut_exp})s; comparing raw tick timestamps without rescaling"
        ));
    }
    let mut resolved_ports: Vec<(WaveSignalId, WaveSignalId, &str, &str, bool, bool)> = Vec::new();
    let mut auto_ports_owned: Vec<PortMapping> = Vec::new();

    if mapping.ports.is_empty() && mapping.auto_match_by_name {
        for (path, &ref_id) in ref_trace.by_path() {
            if let Some(dut_id) = dut_trace.signal_id(path) {
                let ref_meta = ref_trace.signal_meta(ref_id);
                let dut_meta = dut_trace.signal_meta(dut_id);
                let ref_four = ref_meta.is_none_or(|m| m.four_state);
                let dut_four = dut_meta.is_none_or(|m| m.four_state);
                let is_logic_kind = ref_meta.is_some_and(|m| m.kind == WaveVarKind::Logic)
                    && dut_meta.is_some_and(|m| m.kind == WaveVarKind::Logic);
                auto_ports_owned.push(PortMapping {
                    ref_signal: path.clone(),
                    dut_signal: path.clone(),
                    is_two_state_ref: is_logic_kind && !ref_four && dut_four,
                    ignore_x_on_ref: false,
                });
            }
        }
    }

    let port_slice: &[PortMapping] = if mapping.ports.is_empty() {
        &auto_ports_owned
    } else {
        &mapping.ports
    };

    for p in port_slice {
        let Some(ref_id) = ref_trace.signal_id(&p.ref_signal) else {
            warnings.push(format!("ref signal '{}' not found", p.ref_signal));
            continue;
        };
        let Some(dut_id) = dut_trace.signal_id(&p.dut_signal) else {
            warnings.push(format!("dut signal '{}' not found", p.dut_signal));
            continue;
        };
        resolved_ports.push((
            ref_id,
            dut_id,
            &p.ref_signal,
            &p.dut_signal,
            p.is_two_state_ref,
            p.ignore_x_on_ref,
        ));
    }

    if resolved_ports.is_empty() {
        return EvidencePacket {
            schema: EVIDENCE_SCHEMA_V1,
            kind: EvidenceKind::DiffTraces,
            status: "empty",
            token_estimate: 0,
            max_tokens,
            truncated: false,
            compaction_notes: Vec::new(),
            warnings,
            payload: EvidencePayload::DiffTraces(DiffTracesPayload {
                equivalent: true,
                t_div: None,
                compared_ports: 0,
                divergences: Vec::new(),
                x_guard_violations: Vec::new(),
                local_causal_cone: Vec::new(),
                x_origin_summary: None,
            }),
        }
        .compact_and_finalize();
    }

    // Determine evaluation timestamps in [t_start, t_end].
    let eval_times: Vec<u64> = if let Some(clk_path) = &mapping.clock_signal {
        let resolved_edges = if dut_trace.signal_id(clk_path).is_some() {
            dut_trace.extract_clock_posedges(Some(clk_path), mapping.t_start, t_end, &mut warnings)
        } else {
            ref_trace.extract_clock_posedges(Some(clk_path), mapping.t_start, t_end, &mut warnings)
        };
        if let Some(edges) = resolved_edges {
            if edges.is_empty() {
                warnings.push(format!(
                    "clock signal '{clk_path}' resolved with 0 posedges in [{}, {t_end}]; 0 clock samples compared",
                    mapping.t_start
                ));
            }
            edges
        } else {
            collect_union_timestamps(
                ref_trace,
                dut_trace,
                &resolved_ports,
                mapping.t_start,
                t_end,
            )
        }
    } else {
        collect_union_timestamps(
            ref_trace,
            dut_trace,
            &resolved_ports,
            mapping.t_start,
            t_end,
        )
    };

    let mut t_div: Option<u64> = None;
    let mut divergences = Vec::new();
    let mut x_guard_violations = Vec::new();

    for &t in &eval_times {
        for &(ref_id, dut_id, ref_name, dut_name, is_two_state_ref, ignore_x_on_ref) in
            &resolved_ports
        {
            let ref_meta = ref_trace.signal_meta(ref_id);
            let dut_meta = dut_trace.signal_meta(dut_id);
            let ref_is_event = ref_meta.is_some_and(|m| m.kind == WaveVarKind::Event);
            let dut_is_event = dut_meta.is_some_and(|m| m.kind == WaveVarKind::Event);

            if ref_is_event || dut_is_event {
                let ref_count = count_samples_at_time(ref_trace, ref_id, t);
                let dut_count = count_samples_at_time(dut_trace, dut_id, t);
                if ref_is_event && dut_is_event {
                    if ref_count != dut_count {
                        divergences.push(DivergenceEntry {
                            time: t,
                            ref_signal: ref_name.to_string(),
                            dut_signal: dut_name.to_string(),
                            ref_value: format!("event(count={ref_count})"),
                            dut_value: format!("event(count={dut_count})"),
                            dut_has_x: false,
                            dut_has_z: false,
                            x_guard_violated: false,
                        });
                    }
                } else {
                    let (ref_fmt, ref_compat) = if ref_is_event {
                        (format!("event(count={ref_count})"), true)
                    } else {
                        let s = ref_trace.sample_at(ref_id, t);
                        let Some(val) = s
                            .map(|sample| sample.value.clone())
                            .or_else(|| ref_meta.map(|m| m.init.clone()))
                        else {
                            continue;
                        };
                        let str_v = s.and_then(|sample| sample.string_value.as_deref());
                        let is_str_or_real = ref_meta.is_some_and(|m| {
                            matches!(m.kind, WaveVarKind::String | WaveVarKind::Real)
                        });
                        let fmt = format!(
                            "{} (count={ref_count})",
                            ref_trace.format_value_for_signal(ref_id, &val, str_v)
                        );
                        let compat = !is_str_or_real
                            && val.is_known()
                            && ((dut_count == 0) == (val.to_u64() == Some(0)));
                        (fmt, compat)
                    };

                    let (dut_fmt, dut_has_x, dut_has_z, x_guard_violated, dut_compat) =
                        if dut_is_event {
                            (
                                format!("event(count={dut_count})"),
                                false,
                                false,
                                false,
                                true,
                            )
                        } else {
                            let s = dut_trace.sample_at(dut_id, t);
                            let Some(val) = s
                                .map(|sample| sample.value.clone())
                                .or_else(|| dut_meta.map(|m| m.init.clone()))
                            else {
                                continue;
                            };
                            let str_v = s.and_then(|sample| sample.string_value.as_deref());
                            let dut_is_str =
                                dut_meta.is_some_and(|m| m.kind == WaveVarKind::String);
                            let is_str_or_real = dut_meta.is_some_and(|m| {
                                matches!(m.kind, WaveVarKind::String | WaveVarKind::Real)
                            });
                            let raw_fmt = dut_trace.format_value_for_signal(dut_id, &val, str_v);
                            let x_guard = is_two_state_ref && !dut_is_str && !val.is_known();
                            if x_guard {
                                x_guard_violations.push(XGuardViolation {
                                    time: t,
                                    ref_signal: ref_name.to_string(),
                                    dut_signal: dut_name.to_string(),
                                    dut_value: raw_fmt.clone(),
                                    has_x: val.has_x(),
                                    has_z: val.has_z(),
                                    xz_bit_count: val.xz_bit_count(),
                                    xz_bits: val.xz_bits(16),
                                });
                            }
                            let fmt = format!("{raw_fmt} (count={dut_count})");
                            let compat = !is_str_or_real
                                && val.is_known()
                                && ((ref_count == 0) == (val.to_u64() == Some(0)));
                            (
                                fmt,
                                !dut_is_str && val.has_x(),
                                !dut_is_str && val.has_z(),
                                x_guard,
                                compat,
                            )
                        };

                    if ref_count != dut_count || !ref_compat || !dut_compat || x_guard_violated {
                        divergences.push(DivergenceEntry {
                            time: t,
                            ref_signal: ref_name.to_string(),
                            dut_signal: dut_name.to_string(),
                            ref_value: ref_fmt,
                            dut_value: dut_fmt,
                            dut_has_x,
                            dut_has_z,
                            x_guard_violated,
                        });
                    }
                }
                continue;
            }

            let ref_sample = ref_trace.sample_at(ref_id, t);
            let dut_sample = dut_trace.sample_at(dut_id, t);
            let Some(ref_val) = ref_sample
                .map(|s| s.value.clone())
                .or_else(|| ref_meta.map(|m| m.init.clone()))
            else {
                continue;
            };
            let Some(dut_val) = dut_sample
                .map(|s| s.value.clone())
                .or_else(|| dut_meta.map(|m| m.init.clone()))
            else {
                continue;
            };
            let ref_str = ref_sample.and_then(|s| s.string_value.as_deref());
            let dut_str = dut_sample.and_then(|s| s.string_value.as_deref());
            let ref_is_str = ref_meta.is_some_and(|m| m.kind == WaveVarKind::String);
            let dut_is_str = dut_meta.is_some_and(|m| m.kind == WaveVarKind::String);

            let x_guard_violated = is_two_state_ref && !dut_is_str && !dut_val.is_known();
            if x_guard_violated {
                x_guard_violations.push(XGuardViolation {
                    time: t,
                    ref_signal: ref_name.to_string(),
                    dut_signal: dut_name.to_string(),
                    dut_value: dut_trace.format_value_for_signal(dut_id, &dut_val, dut_str),
                    has_x: dut_val.has_x(),
                    has_z: dut_val.has_z(),
                    xz_bit_count: dut_val.xz_bit_count(),
                    xz_bits: dut_val.xz_bits(16),
                });
            }

            let aligned_w = ref_val.width().max(dut_val.width());
            let aligned_s = ref_val.is_signed() && dut_val.is_signed();
            let ref_aligned = ref_val.resize(aligned_w, aligned_s);
            let dut_aligned = dut_val.resize(aligned_w, aligned_s);

            let skip_value_cmp = ignore_x_on_ref && !ref_aligned.is_known();
            let value_differs = if ref_is_str || dut_is_str {
                if ref_is_str && dut_is_str {
                    ref_str.unwrap_or("") != dut_str.unwrap_or("")
                } else {
                    let ref_fmt = ref_trace.format_value_for_signal(ref_id, &ref_val, ref_str);
                    let dut_fmt = dut_trace.format_value_for_signal(dut_id, &dut_val, dut_str);
                    ref_fmt != dut_fmt
                }
            } else {
                !skip_value_cmp
                    && (ref_aligned.val_words() != dut_aligned.val_words()
                        || ref_aligned.xz_words() != dut_aligned.xz_words())
            };

            if value_differs || x_guard_violated {
                divergences.push(DivergenceEntry {
                    time: t,
                    ref_signal: ref_name.to_string(),
                    dut_signal: dut_name.to_string(),
                    ref_value: ref_trace.format_value_for_signal(ref_id, &ref_val, ref_str),
                    dut_value: dut_trace.format_value_for_signal(dut_id, &dut_val, dut_str),
                    dut_has_x: !dut_is_str && dut_val.has_x(),
                    dut_has_z: !dut_is_str && dut_val.has_z(),
                    x_guard_violated,
                });
            }
        }
        if !divergences.is_empty() || !x_guard_violations.is_empty() {
            t_div = Some(t);
            break;
        }
    }

    let mut local_causal_cone = Vec::new();
    let mut x_origin_summary = None;

    if let Some(td) = t_div {
        if let Some(first_div) = divergences.first() {
            let cone_pkt = dut_trace.active_driver_cone_with_budget(
                &first_div.dut_signal,
                td,
                mapping.cone_depth,
                None,
                max_tokens,
            );
            if let EvidencePayload::ActiveDriverCone(cone) = cone_pkt.payload {
                local_causal_cone = cone.chain;
            }
            if first_div.dut_has_x || first_div.dut_has_z {
                let xo_pkt =
                    dut_trace.find_x_origin_with_budget(&first_div.dut_signal, td, max_tokens);
                if let EvidencePayload::FindXOrigin(xo) = xo_pkt.payload {
                    x_origin_summary = Some(XOriginCompactSummary {
                        target: xo.target,
                        origin_signal: xo.origin_signal,
                        origin_time: xo.origin_time,
                        origin_delta: xo.origin_delta,
                        injection_kind: xo.injection_kind,
                        origin_loc: xo.origin_loc,
                        origin_process: xo.origin_process,
                    });
                }
            }
        }
    }

    EvidencePacket {
        schema: EVIDENCE_SCHEMA_V1,
        kind: EvidenceKind::DiffTraces,
        status: "ok",
        token_estimate: 0,
        max_tokens,
        truncated: false,
        compaction_notes: Vec::new(),
        warnings,
        payload: EvidencePayload::DiffTraces(DiffTracesPayload {
            equivalent: t_div.is_none(),
            t_div,
            compared_ports: resolved_ports.len(),
            divergences,
            x_guard_violations,
            local_causal_cone,
            x_origin_summary,
        }),
    }
    .compact_and_finalize()
}

fn count_samples_at_time(db: &WaveDb, id: WaveSignalId, t: u64) -> usize {
    let list = db.samples(id);
    let start = list.partition_point(|s| s.time < t);
    let end = list.partition_point(|s| s.time <= t);
    end.saturating_sub(start)
}

fn collect_union_timestamps(
    ref_trace: &WaveDb,
    dut_trace: &WaveDb,
    ports: &[(WaveSignalId, WaveSignalId, &str, &str, bool, bool)],
    t_start: u64,
    t_end: u64,
) -> Vec<u64> {
    let mut ts = BTreeSet::new();
    ts.insert(t_start);
    for &(ref_id, dut_id, _, _, _, _) in ports {
        for s in ref_trace.samples(ref_id) {
            if s.time >= t_start && s.time <= t_end {
                ts.insert(s.time);
            }
        }
        for s in dut_trace.samples(dut_id) {
            if s.time >= t_start && s.time <= t_end {
                ts.insert(s.time);
            }
        }
    }
    ts.into_iter().collect()
}

fn empty_x_origin_packet(
    target: &str,
    query_time: u64,
    max_tokens: usize,
    status: &'static str,
    target_value: String,
) -> EvidencePacket {
    EvidencePacket {
        schema: EVIDENCE_SCHEMA_V1,
        kind: EvidenceKind::FindXOrigin,
        status,
        token_estimate: 0,
        max_tokens: max_tokens.max(128),
        truncated: false,
        compaction_notes: Vec::new(),
        warnings: Vec::new(),
        payload: EvidencePayload::FindXOrigin(FindXOriginPayload {
            target: target.to_string(),
            query_time,
            found: false,
            target_value,
            origin_signal: None,
            origin_time: None,
            origin_delta: None,
            origin_value: None,
            injection_kind: None,
            origin_process: None,
            origin_stmt_id: None,
            origin_loc: None,
            origin_branches: Vec::new(),
            chain: Vec::new(),
        }),
    }
    .compact_and_finalize()
}

fn compute_cone_hash(chain: &[DriverConeNode]) -> String {
    let mut hash: u64 = 0xcbf2_9ce4_8422_2325;
    let fnv_prime: u64 = 0x0100_0000_01b3;
    for node in chain {
        for b in node.path.as_bytes() {
            hash ^= u64::from(*b);
            hash = hash.wrapping_mul(fnv_prime);
        }
        hash ^= 0xff;
        hash = hash.wrapping_mul(fnv_prime);
        if let Some(loc) = &node.loc {
            for b in loc.as_bytes() {
                hash ^= u64::from(*b);
                hash = hash.wrapping_mul(fnv_prime);
            }
        }
        if let Some(proc_name) = &node.process {
            for b in proc_name.as_bytes() {
                hash ^= u64::from(*b);
                hash = hash.wrapping_mul(fnv_prime);
            }
        }
    }
    format!("0x{hash:016x}")
}

fn posedge_push_unique(out: &mut Vec<u64>, time: u64) {
    if out.last().copied() != Some(time) {
        out.push(time);
    }
}

fn cap_burst_samples(samples: Vec<String>) -> Vec<String> {
    if samples.len() <= 5 {
        return samples;
    }
    let mut capped = Vec::with_capacity(5);
    capped.extend(samples.iter().take(4).cloned());
    if let Some(last) = samples.last() {
        capped.push(last.clone());
    }
    capped
}

struct CycleCounter<'a> {
    posedges: Option<&'a [u64]>,
    period: Option<u64>,
}

impl CycleCounter<'_> {
    fn count(&self, a: u64, b: u64) -> u64 {
        if b <= a {
            return 0;
        }
        if let Some(edges) = self.posedges {
            let start = edges.partition_point(|&t| t <= a);
            let end = edges.partition_point(|&t| t <= b);
            (end.saturating_sub(start)) as u64
        } else if let Some(p) = self.period {
            (b - a) / p
        } else {
            b - a
        }
    }
}
