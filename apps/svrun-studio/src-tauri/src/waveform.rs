//! Structured 4-state waveform segment extraction and workspace summaries for the
//! React + Canvas/SVG `TraceView` and `DesignTree` panels.

use std::collections::{BTreeMap, BTreeSet};

use serde::{Deserialize, Serialize};
use svrun::UiBridge;
use svrun_wavedb::{WaveBit4, WaveDb, WaveSignalId, WaveValue};

use crate::controller::{ConsoleEntry, StudioController};

/// Single constant-value 4-state interval `[t_start, t_end]` for a waveform signal.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct WaveSegment {
    /// Segment start timestamp (clamped to the requested window).
    pub t_start: u64,
    /// Segment end timestamp (clamped to the requested window).
    pub t_end: u64,
    /// Compact SystemVerilog literal representation (e.g. `8'h5b`, `1'bx`, `4'bzzzz`).
    pub value: String,
    /// Hexadecimal string (`"5b"`, `"xx"`, `"z"`) when applicable.
    pub hex: String,
    /// Raw 4-state binary string (`"01011011"`).
    pub bin: String,
    /// Unsigned decimal representation when fully 2-state and `<= 64` bits.
    pub dec: Option<String>,
    /// Two's-complement signed decimal representation when fully 2-state and `<= 64` bits.
    pub signed_dec: Option<String>,
    /// For 1-bit signals: `"0"`, `"1"`, `"X"`, or `"Z"`.
    pub bit4: Option<String>,
    /// True if any bit in the vector is `X`.
    pub has_x: bool,
    /// True if any bit in the vector is `Z`.
    pub has_z: bool,
    /// True if overridden by procedural `force`.
    pub forced: bool,
}

/// Complete waveform row for one watched signal over a requested time window.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct SignalTraceRow {
    /// Full hierarchical signal path (e.g. `x_origin_pipe.data_out`).
    pub path: String,
    /// Enclosing scope path (e.g. `x_origin_pipe`).
    pub scope: String,
    /// Leaf signal name (e.g. `data_out`).
    pub name: String,
    /// Bit width (`1` for scalar, `> 1` for bus).
    pub width: u32,
    /// True if declared signed.
    pub signed: bool,
    /// True if this signal is in `UiState::highlighted_cone`.
    pub in_cone: bool,
    /// Value formatted at cursor `C1` (or `t_end` when `C1` is unset).
    pub value_at_c1: String,
    /// Hex formatted at cursor `C1`.
    pub hex_at_c1: String,
    /// Binary formatted at cursor `C1`.
    pub bin_at_c1: String,
    /// Decimal formatted at cursor `C1` (if known and `<= 64` bits).
    pub dec_at_c1: Option<String>,
    /// Signed decimal formatted at cursor `C1` (if known and `<= 64` bits).
    pub signed_dec_at_c1: Option<String>,
    /// True if the value at `C1` contains `X`.
    pub has_x_at_c1: bool,
    /// True if the value at `C1` contains `Z`.
    pub has_z_at_c1: bool,
    /// Number of value transitions visible in `[t_start, t_end]`.
    pub transitions: usize,
    /// Ordered contiguous segments spanning `[t_start, t_end]`.
    pub segments: Vec<WaveSegment>,
}

/// Structured waveform window returned by the `get_waveform_window` command.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct WaveformWindowPayload {
    /// Requested window start timestamp.
    pub t_start: u64,
    /// Requested window end timestamp.
    pub t_end: u64,
    /// Total database end timestamp.
    pub end_time: u64,
    /// Active primary cursor (`C1`).
    pub cursor_primary: Option<u64>,
    /// Active secondary delta cursor (`C2`).
    pub cursor_secondary: Option<u64>,
    /// Signal rows in display order.
    pub rows: Vec<SignalTraceRow>,
}

/// Active source file and 1-based line focused in `SourceView`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct SourceFocus {
    /// File path or virtual demo filename.
    pub file: String,
    /// 1-based line number.
    pub line: u32,
}

/// Single signal metadata entry shown in `DesignTree`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct SignalSummary {
    /// Full hierarchical signal path.
    pub path: String,
    /// Leaf signal name.
    pub name: String,
    /// Enclosing scope name.
    pub scope: String,
    /// Signal bit width.
    pub width: u32,
    /// True if declared signed.
    pub signed: bool,
    /// Compact formatted value at cursor `C1`.
    pub value_at_c1: String,
    /// True if value at `C1` contains `X`.
    pub has_x: bool,
    /// True if value at `C1` contains `Z`.
    pub has_z: bool,
    /// True if currently pinned in `watched_signals`.
    pub watched: bool,
    /// True if currently highlighted in `highlighted_cone`.
    pub in_cone: bool,
}

/// Scope group inside `DesignTree`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct ScopeNode {
    /// Hierarchical scope path (or `"<root>"`).
    pub scope: String,
    /// Signals declared directly under this scope.
    pub signals: Vec<SignalSummary>,
}

/// Live interactive simulation transport status exposed in [`WorkspaceSummary`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct SimControlStatus {
    /// True when a live [`svrun::Simulator`] is attached (`.sv`/`.v` or built-in demo).
    pub available: bool,
    /// Current live simulator timestamp in ticks.
    pub time: u64,
    /// Total delta cycles executed by the live simulator.
    pub delta_count: u64,
    /// Most recent stop reason (`"ready"`, `"step_complete"`, `"time_limit"`, `"finished"`, etc.).
    pub stop_reason: String,
    /// True if the simulation reached `$finish` or drained all events.
    pub finished: bool,
    /// Default max simulation time for `Run to End`.
    pub max_time: u64,
    /// Active execution backend name.
    pub backend: String,
    /// D17 truthfulness flag (`true` if interactive force/deposit modified live state).
    pub under_ai: bool,
    /// Number of signals currently forced.
    pub forced_count: usize,
}

/// Live atomic filesystem MCP mailbox bridge status exposed in [`WorkspaceSummary`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct McpBridgeStatus {
    /// True when [`crate::bridge::MailboxBridge`] is actively watching the mailbox directory.
    pub enabled: bool,
    /// Mailbox directory path (e.g. `~/.svrun/live-bridge`).
    pub dir: Option<String>,
    /// Total commands applied from external `svrun mcp` clients.
    pub commands_processed: u64,
    /// Summary of the most recent MCP command received.
    pub last_command: Option<String>,
}

/// Single force input `(signal path, 4-state SystemVerilog literal)` for `run_what_if`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct WhatIfForceInput {
    /// Hierarchical signal path (e.g. `"x_origin_pipe.stage1_q"`).
    pub path: String,
    /// SystemVerilog 4-state literal (e.g. `"8'h00"`, `"1'b1"`, `"'x"`).
    pub value: String,
}

/// One changed signal entry returned by `run_what_if`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct WhatIfSignalDiffPayload {
    /// Full hierarchical signal path.
    pub path: String,
    /// Baseline value before the counterfactual force window.
    pub before: String,
    /// Counterfactual value after advancing `ticks` with forces active.
    pub after: String,
    /// True if `before` contains `X` or `Z`.
    pub before_has_x: bool,
    /// True if `after` contains `X` or `Z`.
    pub after_has_x: bool,
}

/// Structured counterfactual probe report returned by `run_what_if`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct WhatIfResponsePayload {
    /// Simulation timestamp where the counterfactual probe started.
    pub start_time: u64,
    /// Simulation timestamp reached at the end of the counterfactual probe.
    pub end_time: u64,
    /// Requested tick window.
    pub ticks: u64,
    /// Stop reason observed during the probe.
    pub stop_reason: String,
    /// D17 truthfulness flag (always `true` for counterfactual probes).
    pub under_ai: bool,
    /// Always `true`: baseline simulator state and `WaveDb` remain untouched.
    pub rolled_back: bool,
    /// Probe start time if executed via scratch replay from `SimOrigin`, else `None` (live rollback).
    pub used_probe_time: Option<u64>,
    /// Any `$display` / `$strobe` text emitted during the counterfactual probe.
    pub stdout_delta: String,
    /// Applied force specifications.
    pub forces: Vec<WhatIfForceInput>,
    /// Signals whose values differed after the counterfactual window.
    pub changed_signals: Vec<WhatIfSignalDiffPayload>,
}

/// Complete workspace summary snapshot sent to the React frontend.
#[derive(Clone, Debug, Serialize)]
pub struct WorkspaceSummary {
    /// Active design or trace title.
    pub title: String,
    /// Active built-in demo key (if a demo is loaded).
    pub demo_key: Option<String>,
    /// Optional disk path when loaded from a file.
    pub source_path: Option<String>,
    /// Total waveform end time in simulation ticks.
    pub end_time: u64,
    /// Total signal count in `WaveDb`.
    pub signal_count: usize,
    /// Bound live loopback `--driver` TCP port (if enabled).
    pub driver_port: Option<u16>,
    /// Live atomic filesystem MCP mailbox bridge status.
    pub mcp_bridge: McpBridgeStatus,
    /// Live interactive simulation transport status.
    pub sim_control: SimControlStatus,
    /// Decision IDs proposed by external MCP / `--driver` agents.
    pub mcp_decision_ids: Vec<u64>,
    /// Configured local Ollama base URL.
    pub ollama_url: String,
    /// True while a background Ollama request is executing.
    pub ai_busy: bool,
    /// Captured simulation `$display` / `$strobe` stdout.
    pub sim_stdout: String,
    /// Focused `(file, line)` source span if resolved.
    pub focused_source: Option<SourceFocus>,
    /// Known RTL source file keys available for viewing.
    pub source_files: Vec<String>,
    /// Grouped scopes and signals for `DesignTree`.
    pub scopes: Vec<ScopeNode>,
    /// Activity & AI copilot console entries.
    pub console: Vec<ConsoleEntry>,
    /// Authoritative `svrun.ui_state/1` JSON object.
    pub ui_state: serde_json::Value,
    /// Latest `svrun.evidence/1` packet JSON object, if any.
    pub last_evidence: Option<serde_json::Value>,
}

/// Extracts a structured 4-state [`WaveformWindowPayload`] for `signals` over `[t_start, t_end]`.
#[must_use]
pub fn extract_waveform_window(
    ctrl: &StudioController,
    signals: Option<&[String]>,
    t_start: Option<u64>,
    t_end: Option<u64>,
) -> WaveformWindowPayload {
    let ui = ctrl.snapshot();
    let db = &ctrl.workspace.db;
    let end_time = db.end_time().max(20);
    let win_start = t_start.unwrap_or(ui.viewport.t_start);
    let win_end = t_end.unwrap_or(ui.viewport.t_end).max(win_start + 1);
    let c1 = ui.viewport.cursor_primary.unwrap_or(end_time);

    let cone_set: BTreeSet<&str> = ui.highlighted_cone.iter().map(String::as_str).collect();
    let target_paths: Vec<String> = match signals {
        Some(list) if !list.is_empty() => list.to_vec(),
        _ => ui.watched_signals.clone(),
    };

    let mut rows = Vec::with_capacity(target_paths.len());
    for path in &target_paths {
        let Some(sig_id) = db.signal_id(path) else {
            continue;
        };
        let Some(meta) = db.signal_meta(sig_id) else {
            continue;
        };
        let row = build_signal_row(
            db,
            sig_id,
            &meta.full_path,
            &meta.scope,
            &meta.name,
            meta.width,
            meta.signed,
            cone_set.contains(meta.full_path.as_str()),
            win_start,
            win_end,
            c1,
        );
        rows.push(row);
    }

    WaveformWindowPayload {
        t_start: win_start,
        t_end: win_end,
        end_time,
        cursor_primary: ui.viewport.cursor_primary,
        cursor_secondary: ui.viewport.cursor_secondary,
        rows,
    }
}

/// Builds a complete [`WorkspaceSummary`] snapshot from `ctrl`.
#[must_use]
pub fn build_workspace_summary(ctrl: &StudioController) -> WorkspaceSummary {
    let ui = ctrl.snapshot();
    let db = &ctrl.workspace.db;
    let c1 = ui.viewport.cursor_primary.unwrap_or_else(|| db.end_time());
    let watched_set: BTreeSet<&str> = ui.watched_signals.iter().map(String::as_str).collect();
    let cone_set: BTreeSet<&str> = ui.highlighted_cone.iter().map(String::as_str).collect();

    let mut by_scope: BTreeMap<String, Vec<SignalSummary>> = BTreeMap::new();
    for meta in db.signals() {
        let scope_key = if meta.scope.is_empty() {
            "<root>".to_string()
        } else {
            meta.scope.clone()
        };
        let val = db.value_at(meta.id, c1);
        let (value_at_c1, has_x, has_z) = match val {
            Some(v) => (v.format_compact_sv(), v.has_x(), v.has_z()),
            None => ("—".to_string(), false, false),
        };
        by_scope.entry(scope_key).or_default().push(SignalSummary {
            path: meta.full_path.clone(),
            name: meta.name.clone(),
            scope: meta.scope.clone(),
            width: meta.width,
            signed: meta.signed,
            value_at_c1,
            has_x,
            has_z,
            watched: watched_set.contains(meta.full_path.as_str()),
            in_cone: cone_set.contains(meta.full_path.as_str()),
        });
    }

    let scopes = by_scope
        .into_iter()
        .map(|(scope, signals)| ScopeNode { scope, signals })
        .collect();

    let mut source_files: Vec<String> = ctrl.workspace.source_texts.keys().cloned().collect();
    for f in db.files() {
        if !f.is_empty() && !source_files.contains(f) {
            source_files.push(f.clone());
        }
    }

    let ui_state = serde_json::from_str(&ui.to_json()).unwrap_or(serde_json::Value::Null);
    let last_evidence = ctrl
        .last_evidence
        .as_ref()
        .map(svrun_wavedb::EvidencePacket::to_json_value);

    WorkspaceSummary {
        title: ctrl.workspace.title.clone(),
        demo_key: ctrl.workspace.demo_key.clone(),
        source_path: ctrl
            .workspace
            .source_path
            .as_ref()
            .map(|p| p.display().to_string()),
        end_time: db.end_time(),
        signal_count: db.signal_count(),
        driver_port: ctrl.driver_port,
        mcp_bridge: ctrl.mcp_bridge_status(),
        sim_control: ctrl.sim_control_status(),
        mcp_decision_ids: ctrl.mcp_decision_ids().to_vec(),
        ollama_url: ctrl.ollama_url.clone(),
        ai_busy: ctrl.ai_busy,
        sim_stdout: ctrl.workspace.sim_stdout.clone(),
        focused_source: ctrl
            .focused_source
            .as_ref()
            .map(|(file, line)| SourceFocus {
                file: file.clone(),
                line: *line,
            }),
        source_files,
        scopes,
        console: ctrl.console.clone(),
        ui_state,
        last_evidence,
    }
}

#[allow(clippy::too_many_arguments)]
fn build_signal_row(
    db: &WaveDb,
    sig_id: WaveSignalId,
    path: &str,
    scope: &str,
    name: &str,
    width: u32,
    signed: bool,
    in_cone: bool,
    win_start: u64,
    win_end: u64,
    c1: u64,
) -> SignalTraceRow {
    let mut segments = Vec::new();
    let samples = db.samples(sig_id);

    // Determine settled value at `win_start`.
    let mut cur_val = db
        .value_at(sig_id, win_start)
        .unwrap_or_else(|| WaveValue::all_x(width.max(1), signed));
    let mut cur_t = win_start;

    // Group delta-cycle updates at the same timestamp so we render settled values cleanly.
    let mut idx = samples.partition_point(|s| s.time <= win_start);
    while idx < samples.len() {
        let t = samples[idx].time;
        if t > win_end {
            break;
        }
        // Advance past multiple delta cycles at identical timestamp `t`.
        let mut last_at_t = idx;
        while last_at_t + 1 < samples.len() && samples[last_at_t + 1].time == t {
            last_at_t += 1;
        }
        let next_val = samples[last_at_t].value.clone();
        if t > cur_t {
            if next_val != cur_val {
                segments.push(make_segment(cur_t, t, &cur_val, width));
                cur_t = t;
                cur_val = next_val;
            }
        } else {
            cur_val = next_val;
        }
        idx = last_at_t + 1;
    }

    if cur_t < win_end || segments.is_empty() {
        segments.push(make_segment(cur_t, win_end, &cur_val, width));
    }

    let transitions = segments.len().saturating_sub(1);
    let c1_val = db
        .value_at(sig_id, c1)
        .unwrap_or_else(|| WaveValue::all_x(width.max(1), signed));
    let (dec_c1, signed_dec_c1) = format_decimals(&c1_val, width);

    SignalTraceRow {
        path: path.to_string(),
        scope: scope.to_string(),
        name: name.to_string(),
        width,
        signed,
        in_cone,
        value_at_c1: c1_val.format_compact_sv(),
        hex_at_c1: c1_val.format_hex(),
        bin_at_c1: c1_val.format_bin(),
        dec_at_c1: dec_c1,
        signed_dec_at_c1: signed_dec_c1,
        has_x_at_c1: c1_val.has_x(),
        has_z_at_c1: c1_val.has_z(),
        transitions,
        segments,
    }
}

fn make_segment(t_start: u64, t_end: u64, val: &WaveValue, width: u32) -> WaveSegment {
    let bit4 = if width <= 1 {
        let ch = match val.bit(0) {
            WaveBit4::Zero => "0",
            WaveBit4::One => "1",
            WaveBit4::X => "X",
            WaveBit4::Z => "Z",
        };
        Some(ch.to_string())
    } else {
        None
    };
    let (dec, signed_dec) = format_decimals(val, width);

    WaveSegment {
        t_start,
        t_end,
        value: val.format_compact_sv(),
        hex: val.format_hex(),
        bin: val.format_bin(),
        dec,
        signed_dec,
        bit4,
        has_x: val.has_x(),
        has_z: val.has_z(),
        forced: val.is_forced(),
    }
}

fn format_decimals(val: &WaveValue, width: u32) -> (Option<String>, Option<String>) {
    if width == 0 || width > 64 {
        return (None, None);
    }
    let Some(u) = val.to_u64() else {
        return (None, None);
    };
    let dec = u.to_string();
    let signed = if width == 64 {
        (u as i64).to_string()
    } else {
        let sign_bit = 1u64 << (width - 1);
        if (u & sign_bit) != 0 {
            let ext = u | (!0u64 << width);
            (ext as i64).to_string()
        } else {
            u.to_string()
        }
    };
    (Some(dec), Some(signed))
}
