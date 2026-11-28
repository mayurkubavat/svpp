//! Model Context Protocol (JSON-RPC 2.0) server for autonomous GenAI & agent control.
//!
//! Enabled via `--features mcp` and launched with `svrun mcp`. Every tool reply carries
//! a versioned `"schema": "svrun.<kind>/1"` field and explicit `"under_ai"` tainting
//! (D17 truthfulness), operating directly over the same [`Simulator`] and [`DebugSession`]
//! API used by the CLI and future GUI.
//!
//! **Zero `svlang` dependency**: this module operates purely on `svrun`'s session/query API.

use std::collections::BTreeMap;
use std::io::{self, BufRead, Write};
use std::path::PathBuf;

use serde_json::{json, Value};
use svrun_wavedb::{
    BurstSpec, EvidencePacket, FsmSpec, PortMapping, StallCondSpec, TraceMapping, WaveDb,
    WindowQueryOptions,
};

use crate::backend::{BackendKind, ExecutionConfig};
use crate::debug::DebugSession;
use crate::error::{SimError, SimResult};
use crate::ir::EdgeKind;
use crate::query::{map_wavedb_error, sync_ui_from_evidence, what_if_to_summary, ActionEntry};
use crate::scheduler::StopReason;
use crate::session::{SimOptions, Simulator};
use crate::ui::{
    AnnotationSeverity, DecisionOption, DecisionStatus, HeadlessUiBridge, UiBridge, UiCommand,
    UiState,
};
use crate::value::Logic4;

const PROTOCOL_VERSION: &str = "2024-11-05";

/// Stateful multi-session MCP JSON-RPC 2.0 dispatcher with an attached [`UiBridge`].
pub struct McpServer {
    sessions: BTreeMap<String, Simulator>,
    ui: Box<dyn UiBridge>,
    next_id: u64,
}

impl Default for McpServer {
    fn default() -> Self {
        Self {
            sessions: BTreeMap::new(),
            ui: Box::new(HeadlessUiBridge::new(None)),
            next_id: 0,
        }
    }
}

impl McpServer {
    /// Creates an empty [`McpServer`] backed by a [`HeadlessUiBridge`].
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    /// Creates an [`McpServer`] attached to a custom live [`UiBridge`] (e.g. `apps/svrun-studio`).
    #[must_use]
    pub fn with_ui_bridge(ui: Box<dyn UiBridge>) -> Self {
        Self {
            sessions: BTreeMap::new(),
            ui,
            next_id: 0,
        }
    }

    /// Runs the line-delimited JSON-RPC 2.0 loop over `stdin` and `stdout`.
    pub fn serve_stdio(&mut self) -> SimResult<()> {
        let stdin = io::stdin();
        let stdout = io::stdout();
        self.serve(stdin.lock(), stdout.lock())
    }

    /// Runs the line-delimited JSON-RPC 2.0 loop over arbitrary byte streams (testable in-process).
    pub fn serve<R: BufRead, W: Write>(&mut self, reader: R, mut writer: W) -> SimResult<()> {
        for line in reader.lines() {
            let line = line?;
            let trimmed = line.trim();
            if trimmed.is_empty() {
                continue;
            }
            let msg: Value = match serde_json::from_str(trimmed) {
                Ok(v) => v,
                Err(err) => {
                    let resp = json!({
                        "jsonrpc": "2.0",
                        "id": Value::Null,
                        "error": { "code": -32700, "message": format!("parse error: {err}") }
                    });
                    writeln!(writer, "{resp}")?;
                    writer.flush()?;
                    continue;
                }
            };
            if let Some(resp) = self.handle_message(&msg) {
                writeln!(writer, "{resp}")?;
                writer.flush()?;
            }
        }
        Ok(())
    }

    /// Handles one parsed JSON-RPC 2.0 message, returning `None` for notifications.
    pub fn handle_message(&mut self, msg: &Value) -> Option<Value> {
        let id = msg.get("id").cloned();
        let method = msg.get("method").and_then(Value::as_str).unwrap_or("");
        let params = msg.get("params").cloned().unwrap_or_else(|| json!({}));

        // Notifications carry no `id` and expect no reply.
        if id.is_none() && method.starts_with("notifications/") {
            return None;
        }
        let id = id.unwrap_or(Value::Null);

        match method {
            "initialize" => Some(json!({
                "jsonrpc": "2.0",
                "id": id,
                "result": {
                    "protocolVersion": PROTOCOL_VERSION,
                    "capabilities": { "tools": {} },
                    "serverInfo": {
                        "name": "svrun",
                        "version": env!("CARGO_PKG_VERSION")
                    }
                }
            })),
            "ping" => Some(json!({ "jsonrpc": "2.0", "id": id, "result": {} })),
            "tools/list" => Some(json!({
                "jsonrpc": "2.0",
                "id": id,
                "result": { "tools": tool_definitions() }
            })),
            "tools/call" => {
                let name = params.get("name").and_then(Value::as_str).unwrap_or("");
                let args = params
                    .get("arguments")
                    .cloned()
                    .unwrap_or_else(|| json!({}));
                let (payload, is_error) = match self.dispatch_tool(name, &args) {
                    Ok(v) => (v, false),
                    Err(err) => (error_to_json(&err), true),
                };
                Some(json!({
                    "jsonrpc": "2.0",
                    "id": id,
                    "result": {
                        "content": [{ "type": "text", "text": payload.to_string() }],
                        "structuredContent": payload,
                        "isError": is_error
                    }
                }))
            }
            other => Some(json!({
                "jsonrpc": "2.0",
                "id": id,
                "error": { "code": -32601, "message": format!("unknown method '{other}'") }
            })),
        }
    }

    fn dispatch_tool(&mut self, name: &str, args: &Value) -> SimResult<Value> {
        match name {
            "session_open" => self.tool_session_open(args),
            "session_status" => self.tool_session_status(args),
            "session_close" => self.tool_session_close(args),
            "sim_run" => self.tool_sim_run(args),
            "sim_step" => self.tool_sim_step(args),
            "sim_script" => self.tool_sim_script(args),
            "design_hierarchy" => self.tool_design_hierarchy(args),
            "signal_read" => self.tool_signal_read(args),
            "signal_force" => self.tool_signal_force(args),
            "signal_release" => self.tool_signal_release(args),
            "trace_query" => self.tool_trace_query(args),
            "why_changed" => self.tool_why(args, false),
            "why_x" => self.tool_why(args, true),
            "what_if" => self.tool_what_if(args),
            "journal_export" => self.tool_journal_export(args),
            "inspect_state" => self.tool_inspect_state(args),
            "active_driver_cone" => self.tool_active_driver_cone(args),
            "find_x_origin" => self.tool_find_x_origin(args),
            "query_wave_window" => self.tool_query_wave_window(args),
            "diff_traces" => self.tool_diff_traces(args),
            "ui_snapshot" => Ok(self.tool_ui_snapshot(args)),
            "ui_wait_decision" => self.tool_ui_wait_decision(args),
            "ui_control" => self.tool_ui_control(args),
            "ui_propose_decision" => self.tool_ui_propose_decision(args),
            "ui_resolve_decision" => self.tool_ui_resolve_decision(args),
            other => Err(SimError::InvalidOption(format!(
                "unknown MCP tool '{other}'"
            ))),
        }
    }

    fn get_session(&self, args: &Value) -> SimResult<&Simulator> {
        let sid = required_str(args, "session_id")?;
        self.sessions
            .get(sid)
            .ok_or_else(|| SimError::InvalidOption(format!("unknown session_id '{sid}'")))
    }

    fn get_session_mut(&mut self, args: &Value) -> SimResult<&mut Simulator> {
        let sid = required_str(args, "session_id")?;
        self.sessions
            .get_mut(sid)
            .ok_or_else(|| SimError::InvalidOption(format!("unknown session_id '{sid}'")))
    }

    fn tool_session_open(&mut self, args: &Value) -> SimResult<Value> {
        let mut opts = SimOptions::default().with_trace_index(true);
        if let Some(src) = args.get("source").and_then(Value::as_str) {
            let name = args
                .get("source_name")
                .and_then(Value::as_str)
                .unwrap_or("<mcp>.sv");
            opts.frontend
                .sources
                .push((name.to_string(), src.to_string()));
        }
        if let Some(files) = args.get("files").and_then(Value::as_array) {
            for f in files {
                if let Some(p) = f.as_str() {
                    opts.frontend.files.push(PathBuf::from(p));
                }
            }
        }
        if let Some(top) = args.get("top").and_then(Value::as_str) {
            opts.frontend.tops.push(top.to_string());
        }
        if let Some(mt) = args.get("max_time").and_then(Value::as_u64) {
            opts.max_time = mt;
        }
        if let Some(vcd) = args.get("vcd_path").and_then(Value::as_str) {
            opts.vcd_path = Some(PathBuf::from(vcd));
        }
        if let Some(fst) = args.get("fst_path").and_then(Value::as_str) {
            opts.fst_path = Some(PathBuf::from(fst));
        }
        if let Some(backend) = args.get("backend").and_then(Value::as_str) {
            let threads = args
                .get("threads")
                .and_then(Value::as_u64)
                .map(|n| n as usize);
            opts.execution = ExecutionConfig {
                backend: match backend {
                    "scalar" => BackendKind::CpuScalar,
                    "parallel" => BackendKind::CpuParallel { threads },
                    "gpu" => BackendKind::Gpu {
                        device_index: None,
                        batch_size: 1,
                    },
                    other => {
                        return Err(SimError::InvalidOption(format!(
                            "unknown backend '{other}'"
                        )))
                    }
                },
                ..ExecutionConfig::default()
            };
        }
        if opts.frontend.files.is_empty() && opts.frontend.sources.is_empty() {
            return Err(SimError::InvalidOption(
                "session_open requires `source` or `files`".to_string(),
            ));
        }

        let sim = Simulator::from_options(&opts)?;
        let st = sim.status();
        let top = sim.design().top.clone();
        self.next_id += 1;
        let sid = format!("s{}", self.next_id);
        self.sessions.insert(sid.clone(), sim);

        Ok(json!({
            "schema": "svrun.session/1",
            "session_id": sid,
            "top": top,
            "status": status_to_json(&st)
        }))
    }

    fn tool_session_status(&self, args: &Value) -> SimResult<Value> {
        let sim = self.get_session(args)?;
        let st = sim.status();
        Ok(json!({
            "schema": "svrun.status/1",
            "status": status_to_json(&st),
            "stdout": sim.stdout()
        }))
    }

    fn tool_session_close(&mut self, args: &Value) -> SimResult<Value> {
        let sid = required_str(args, "session_id")?;
        let removed = self.sessions.remove(sid).is_some();
        Ok(json!({
            "schema": "svrun.closed/1",
            "session_id": sid,
            "closed": removed
        }))
    }

    fn tool_sim_run(&mut self, args: &Value) -> SimResult<Value> {
        let max_time = args
            .get("max_time")
            .and_then(Value::as_u64)
            .unwrap_or(1_000_000);
        let sim = self.get_session_mut(args)?;
        let out = sim.run(max_time)?;
        Ok(json!({
            "schema": "svrun.run/1",
            "end_time": out.end_time,
            "delta_count": out.delta_count,
            "stop_reason": stop_reason_str(out.stop_reason),
            "backend": out.backend,
            "under_ai": out.stats.under_ai,
            "wall_us": out.stats.wall_us,
            "stdout": out.stdout
        }))
    }

    fn tool_sim_step(&mut self, args: &Value) -> SimResult<Value> {
        let mode = args.get("mode").and_then(Value::as_str).unwrap_or("time");
        let count = args
            .get("count")
            .and_then(Value::as_u64)
            .unwrap_or(1)
            .max(1);
        let sim = self.get_session_mut(args)?;
        let mut last_reason = StopReason::StepComplete;
        for _ in 0..count {
            last_reason = match mode {
                "delta" => sim.step_delta()?,
                "time" => sim.step_time()?,
                other => {
                    return Err(SimError::InvalidOption(format!(
                        "invalid step mode '{other}' (expected 'delta' or 'time')"
                    )))
                }
            };
            if matches!(
                last_reason,
                StopReason::Finished | StopReason::Stopped | StopReason::NoEvents
            ) {
                break;
            }
        }
        let st = sim.status();
        Ok(json!({
            "schema": "svrun.step/1",
            "stop_reason": stop_reason_str(last_reason),
            "status": status_to_json(&st)
        }))
    }

    /// Code-Mode batch execution: executes a list of actions in one tool call.
    fn tool_sim_script(&mut self, args: &Value) -> SimResult<Value> {
        let actions = args
            .get("actions")
            .and_then(Value::as_array)
            .ok_or_else(|| {
                SimError::InvalidOption("sim_script requires `actions` array".to_string())
            })?;
        let sim = self.get_session_mut(args)?;
        let mut results = Vec::with_capacity(actions.len());
        for step in actions {
            let op = required_str(step, "op")?;
            match op {
                "force" => {
                    let path = required_str(step, "path")?;
                    let lit = required_str(step, "value")?;
                    let sig = sim.resolve_signal(path)?;
                    let val = parse_lit(lit)?;
                    sim.force_signal(sig, &val)?;
                    results.push(json!({ "op": "force", "path": path, "ok": true }));
                }
                "deposit" => {
                    let path = required_str(step, "path")?;
                    let lit = required_str(step, "value")?;
                    let sig = sim.resolve_signal(path)?;
                    let val = parse_lit(lit)?;
                    sim.deposit_signal(sig, &val)?;
                    results.push(json!({ "op": "deposit", "path": path, "ok": true }));
                }
                "release" => {
                    let path = required_str(step, "path")?;
                    let sig = sim.resolve_signal(path)?;
                    sim.release_signal(sig)?;
                    results.push(json!({ "op": "release", "path": path, "ok": true }));
                }
                "step_time" => {
                    let reason = sim.step_time()?;
                    results.push(json!({
                        "op": "step_time",
                        "time": sim.status().time,
                        "stop_reason": stop_reason_str(reason)
                    }));
                }
                "step_delta" => {
                    let reason = sim.step_delta()?;
                    results.push(json!({
                        "op": "step_delta",
                        "time": sim.status().time,
                        "stop_reason": stop_reason_str(reason)
                    }));
                }
                "run_until" => {
                    let mt = step
                        .get("max_time")
                        .and_then(Value::as_u64)
                        .ok_or_else(|| {
                            SimError::InvalidOption(
                                "run_until action requires `max_time`".to_string(),
                            )
                        })?;
                    let reason = sim.run_until(mt)?;
                    results.push(json!({
                        "op": "run_until",
                        "time": sim.status().time,
                        "stop_reason": stop_reason_str(reason)
                    }));
                }
                "read" => {
                    let path = required_str(step, "path")?;
                    let sig = sim.resolve_signal(path)?;
                    let val = sim
                        .read_signal(sig)
                        .ok_or_else(|| SimError::Runtime(format!("signal '{path}' unreadable")))?;
                    results.push(json!({
                        "op": "read",
                        "path": path,
                        "value": val.to_string(),
                        "hex": val.format_hex(),
                        "dec": val.format_dec(),
                        "forced": sim.is_forced(sig)
                    }));
                }
                other => {
                    return Err(SimError::InvalidOption(format!(
                        "unknown sim_script op '{other}'"
                    )))
                }
            }
        }
        let st = sim.status();
        Ok(json!({
            "schema": "svrun.script/1",
            "results": results,
            "status": status_to_json(&st)
        }))
    }

    fn tool_design_hierarchy(&self, args: &Value) -> SimResult<Value> {
        let sim = self.get_session(args)?;
        let prefix = args.get("scope_prefix").and_then(Value::as_str);
        let limit = args
            .get("limit")
            .and_then(Value::as_u64)
            .map_or(200, |v| v as usize);

        let scopes: Vec<Value> = sim
            .design()
            .scopes
            .iter()
            .filter(|s| prefix.is_none_or(|p| s.full_path.starts_with(p)))
            .map(|s| {
                json!({
                    "id": s.id.0,
                    "name": s.name,
                    "full_path": s.full_path,
                    "module": s.module,
                    "signal_count": s.signals.len()
                })
            })
            .collect();

        let signals: Vec<Value> = sim
            .design()
            .signals
            .iter()
            .filter(|s| prefix.is_none_or(|p| s.full_path.starts_with(p)))
            .take(limit)
            .map(|s| {
                json!({
                    "id": s.id.0,
                    "full_path": s.full_path,
                    "width": s.width,
                    "signed": s.signed,
                    "four_state": s.four_state,
                    "is_net": s.is_net,
                    "drivers": sim.drivers_of(s.id).iter().map(|p| p.0).collect::<Vec<_>>(),
                    "loads": sim.loads_of(s.id).iter().map(|p| p.0).collect::<Vec<_>>()
                })
            })
            .collect();

        Ok(json!({
            "schema": "svrun.hierarchy/1",
            "top": sim.design().top,
            "scopes": scopes,
            "signals": signals,
            "truncated": sim.design().signals.len() > signals.len()
        }))
    }

    fn tool_signal_read(&self, args: &Value) -> SimResult<Value> {
        let paths = args.get("paths").and_then(Value::as_array).ok_or_else(|| {
            SimError::InvalidOption("signal_read requires `paths` array".to_string())
        })?;
        let sim = self.get_session(args)?;
        let mut out = Vec::with_capacity(paths.len());
        for p in paths {
            let path = p.as_str().ok_or_else(|| {
                SimError::InvalidOption("paths entries must be strings".to_string())
            })?;
            let sig = sim.resolve_signal(path)?;
            let val = sim
                .read_signal(sig)
                .ok_or_else(|| SimError::Runtime(format!("signal '{path}' unreadable")))?;
            out.push(json!({
                "path": path,
                "width": val.width(),
                "value": val.to_string(),
                "bin": val.format_bin(),
                "hex": val.format_hex(),
                "dec": val.format_dec(),
                "known": val.is_known(),
                "forced": sim.is_forced(sig)
            }));
        }
        Ok(json!({
            "schema": "svrun.signals/1",
            "time": sim.status().time,
            "under_ai": sim.status().under_ai,
            "signals": out
        }))
    }

    fn tool_signal_force(&mut self, args: &Value) -> SimResult<Value> {
        let path = required_str(args, "path")?;
        let lit = required_str(args, "value")?;
        let val = parse_lit(lit)?;
        let sim = self.get_session_mut(args)?;
        let sig = sim.resolve_signal(path)?;
        sim.force_signal(sig, &val)?;
        let eff = sim
            .read_signal(sig)
            .map(|v| v.to_string())
            .unwrap_or_default();
        Ok(json!({
            "schema": "svrun.force/1",
            "path": path,
            "effective_value": eff,
            "under_ai": true
        }))
    }

    fn tool_signal_release(&mut self, args: &Value) -> SimResult<Value> {
        let path = required_str(args, "path")?;
        let sim = self.get_session_mut(args)?;
        let sig = sim.resolve_signal(path)?;
        sim.release_signal(sig)?;
        let eff = sim
            .read_signal(sig)
            .map(|v| v.to_string())
            .unwrap_or_default();
        Ok(json!({
            "schema": "svrun.release/1",
            "path": path,
            "effective_value": eff,
            "under_ai": sim.status().under_ai
        }))
    }

    fn tool_trace_query(&self, args: &Value) -> SimResult<Value> {
        let mode = args.get("mode").and_then(Value::as_str).unwrap_or("window");
        let sim = self.get_session(args)?;
        let index = sim.trace_index();
        match mode {
            "window" => {
                let t_start = args.get("t_start").and_then(Value::as_u64).unwrap_or(0);
                let t_end = args
                    .get("t_end")
                    .and_then(Value::as_u64)
                    .unwrap_or(u64::MAX);
                let limit = args
                    .get("limit")
                    .and_then(Value::as_u64)
                    .map_or(100, |v| v as usize);
                let mut sigs = Vec::new();
                if let Some(arr) = args.get("paths").and_then(Value::as_array) {
                    for p in arr {
                        if let Some(path) = p.as_str() {
                            sigs.push(sim.resolve_signal(path)?);
                        }
                    }
                }
                let res = index.query_window(&sigs, t_start, t_end, limit);
                let events: Vec<Value> = res
                    .events
                    .iter()
                    .map(|ev| {
                        let path = sim
                            .design()
                            .signal(ev.signal)
                            .map_or("", |d| d.full_path.as_str());
                        json!({
                            "time": ev.time,
                            "path": path,
                            "value": ev.value.to_string(),
                            "hex": ev.value.format_hex(),
                            "known": ev.value.is_known()
                        })
                    })
                    .collect();
                Ok(json!({
                    "schema": "svrun.trace/1",
                    "mode": "window",
                    "total_matched": res.total_matched,
                    "truncated": res.truncated,
                    "events": events
                }))
            }
            "find_edge" => {
                let path = required_str(args, "path")?;
                let sig = sim.resolve_signal(path)?;
                let edge_str = args.get("edge").and_then(Value::as_str).unwrap_or("any");
                let edge = match edge_str {
                    "posedge" => EdgeKind::Posedge,
                    "negedge" => EdgeKind::Negedge,
                    "edge" => EdgeKind::Edge,
                    _ => EdgeKind::Any,
                };
                let from_time = args.get("from_time").and_then(Value::as_u64).unwrap_or(0);
                let backward = args
                    .get("backward")
                    .and_then(Value::as_bool)
                    .unwrap_or(false);
                let hit = index.find_edge(sig, edge, from_time, backward).map(|ev| {
                    json!({
                        "time": ev.time,
                        "path": path,
                        "value": ev.value.to_string()
                    })
                });
                Ok(json!({
                    "schema": "svrun.trace/1",
                    "mode": "find_edge",
                    "hit": hit
                }))
            }
            "find_first_x" => {
                let scope = args.get("scope_prefix").and_then(Value::as_str);
                let t_start = args.get("t_start").and_then(Value::as_u64).unwrap_or(0);
                let t_end = args
                    .get("t_end")
                    .and_then(Value::as_u64)
                    .unwrap_or(u64::MAX);
                let hit = index
                    .find_first_x(sim.design(), scope, t_start, t_end)
                    .map(|h| {
                        json!({
                            "time": h.time,
                            "path": h.full_path,
                            "value": h.value.to_string()
                        })
                    });
                Ok(json!({
                    "schema": "svrun.trace/1",
                    "mode": "find_first_x",
                    "hit": hit
                }))
            }
            other => Err(SimError::InvalidOption(format!(
                "unknown trace_query mode '{other}' (expected window|find_edge|find_first_x)"
            ))),
        }
    }

    fn tool_why(&self, args: &Value, x_only: bool) -> SimResult<Value> {
        let path = required_str(args, "path")?;
        let sim = self.get_session(args)?;
        let sig = sim.resolve_signal(path)?;
        let time = args
            .get("time")
            .and_then(Value::as_u64)
            .unwrap_or_else(|| sim.status().time);
        let max_depth = args
            .get("max_depth")
            .and_then(Value::as_u64)
            .map_or(8, |v| v as u32);
        let report = if x_only {
            sim.why_x(sig, time, max_depth)
        } else {
            sim.why_changed(sig, time, max_depth)
        };
        let chain: Vec<Value> = report
            .chain
            .iter()
            .map(|n| {
                json!({
                    "depth": n.depth,
                    "path": n.full_path,
                    "time": n.time,
                    "value": n.value.to_string(),
                    "known": n.value.is_known(),
                    "driver": n.driver_name,
                    "upstream": n.upstream.iter().filter_map(|&u| sim.design().signal(u).map(|d| d.full_path.as_str())).collect::<Vec<_>>()
                })
            })
            .collect();
        Ok(json!({
            "schema": "svrun.causal/1",
            "target": report.target_path,
            "query_time": report.query_time,
            "x_only": report.x_only,
            "root_causes": report.root_causes,
            "chain": chain
        }))
    }

    fn tool_what_if(&mut self, args: &Value) -> SimResult<Value> {
        let ticks = args.get("ticks").and_then(Value::as_u64).unwrap_or(10);
        let forces_val = args
            .get("forces")
            .and_then(Value::as_array)
            .ok_or_else(|| {
                SimError::InvalidOption("what_if requires `forces` array".to_string())
            })?;
        let sim = self.get_session_mut(args)?;
        let mut forces = Vec::with_capacity(forces_val.len());
        for entry in forces_val {
            let path = required_str(entry, "path")?;
            let lit = required_str(entry, "value")?;
            forces.push((sim.resolve_signal(path)?, parse_lit(lit)?));
        }
        let report = sim.what_if(&forces, ticks)?;
        let diffs: Vec<Value> = report
            .changed_signals
            .iter()
            .map(|d| {
                json!({
                    "path": d.full_path,
                    "before": d.before.to_string(),
                    "after": d.after.to_string()
                })
            })
            .collect();
        Ok(json!({
            "schema": "svrun.what_if/1",
            "under_ai": report.under_ai,
            "rolled_back": true,
            "start_time": report.start_time,
            "end_time": report.end_time,
            "stop_reason": stop_reason_str(report.stop_reason),
            "stdout_delta": report.stdout_delta,
            "changed_signals": diffs
        }))
    }

    fn tool_journal_export(&self, args: &Value) -> SimResult<Value> {
        let sim = self.get_session(args)?;
        let entries: Vec<Value> = sim
            .journal()
            .entries()
            .iter()
            .map(|e| match e {
                ActionEntry::StepDelta { time, stop_reason } => {
                    json!({ "op": "step_delta", "time": time, "stop_reason": stop_reason_str(*stop_reason) })
                }
                ActionEntry::StepTime { time, stop_reason } => {
                    json!({ "op": "step_time", "time": time, "stop_reason": stop_reason_str(*stop_reason) })
                }
                ActionEntry::RunUntil { max_time, end_time, stop_reason } => {
                    json!({ "op": "run_until", "max_time": max_time, "end_time": end_time, "stop_reason": stop_reason_str(*stop_reason) })
                }
                ActionEntry::Force { time, path, value } => {
                    json!({ "op": "force", "time": time, "path": path, "value": value })
                }
                ActionEntry::Release { time, path } => {
                    json!({ "op": "release", "time": time, "path": path })
                }
                ActionEntry::Deposit { time, path, value } => {
                    json!({ "op": "deposit", "time": time, "path": path, "value": value })
                }
                ActionEntry::WhatIf { time, ticks, force_count } => {
                    json!({ "op": "what_if", "time": time, "ticks": ticks, "force_count": force_count })
                }
            })
            .collect();
        Ok(json!({
            "schema": "svrun.journal/1",
            "under_ai": sim.status().under_ai,
            "entries": entries
        }))
    }

    fn tool_ui_snapshot(&self, args: &Value) -> Value {
        let wait_decision_id = args
            .get("wait_decision_id")
            .or_else(|| args.get("decision_id"))
            .and_then(Value::as_u64);
        let wait_revision_gt = args.get("wait_revision_gt").and_then(Value::as_u64);

        if wait_decision_id.is_none() && wait_revision_gt.is_none() {
            return ui_state_to_json(&self.ui.snapshot());
        }

        let timeout_ms = args
            .get("timeout_ms")
            .and_then(Value::as_u64)
            .unwrap_or(30_000)
            .min(300_000);
        let poll_ms = args
            .get("poll_ms")
            .and_then(Value::as_u64)
            .unwrap_or(40)
            .clamp(10, 1_000);

        let started = std::time::Instant::now();
        let deadline = started + std::time::Duration::from_millis(timeout_ms);
        let mut timed_out = false;
        let state = loop {
            let snap = self.ui.snapshot();
            let decision_done = wait_decision_id.is_some_and(|target_id| {
                snap.decisions
                    .iter()
                    .find(|d| d.id == target_id)
                    .is_some_and(|d| !matches!(d.status, DecisionStatus::Pending))
            });
            let revision_advanced = wait_revision_gt.is_some_and(|rev| snap.revision > rev);
            if decision_done || revision_advanced {
                break snap;
            }
            if std::time::Instant::now() >= deadline {
                timed_out = true;
                break snap;
            }
            std::thread::sleep(std::time::Duration::from_millis(poll_ms));
        };

        let mut payload = ui_state_to_json(&state);
        if let Some(obj) = payload.as_object_mut() {
            obj.insert(
                "waited_ms".to_string(),
                json!(started.elapsed().as_millis() as u64),
            );
            obj.insert("timed_out".to_string(), json!(timed_out));
            if let Some(target_id) = wait_decision_id {
                let matched = obj
                    .get("decisions")
                    .and_then(Value::as_array)
                    .and_then(|arr| {
                        arr.iter()
                            .find(|d| d.get("id").and_then(Value::as_u64) == Some(target_id))
                            .cloned()
                    });
                obj.insert("decision".to_string(), matched.unwrap_or(Value::Null));
            }
        }
        payload
    }

    fn tool_ui_wait_decision(&self, args: &Value) -> SimResult<Value> {
        let decision_id = args
            .get("decision_id")
            .or_else(|| args.get("wait_decision_id"))
            .and_then(Value::as_u64)
            .ok_or_else(|| {
                SimError::InvalidOption("ui_wait_decision requires `decision_id`".to_string())
            })?;
        let mut forwarded = args.clone();
        if let Some(obj) = forwarded.as_object_mut() {
            obj.insert("wait_decision_id".to_string(), json!(decision_id));
        }
        Ok(self.tool_ui_snapshot(&forwarded))
    }

    fn tool_ui_control(&mut self, args: &Value) -> SimResult<Value> {
        let action = required_str(args, "action")?;
        let cmd = match action {
            "set_panel" => UiCommand::SetPanel(required_str(args, "panel")?.to_string()),
            "focus_time" => UiCommand::FocusTime {
                t_start: args.get("t_start").and_then(Value::as_u64).unwrap_or(0),
                t_end: args.get("t_end").and_then(Value::as_u64).unwrap_or(100),
                cursor_primary: args.get("cursor_primary").and_then(Value::as_u64),
                cursor_secondary: args.get("cursor_secondary").and_then(Value::as_u64),
            },
            "add_signals" => UiCommand::AddSignals(string_array(args, "paths")?),
            "set_watched_signals" => UiCommand::SetWatchedSignals(string_array(args, "paths")?),
            "remove_signals" => UiCommand::RemoveSignals(string_array(args, "paths")?),
            "highlight_cone" => UiCommand::HighlightCone(string_array(args, "paths")?),
            "select_scope" => UiCommand::SelectScope(required_str(args, "scope")?.to_string()),
            "clear_annotations" => UiCommand::ClearAnnotations,
            "dismiss_decision" => {
                let decision_id =
                    args.get("decision_id")
                        .and_then(Value::as_u64)
                        .ok_or_else(|| {
                            SimError::InvalidOption(
                                "dismiss_decision requires `decision_id`".to_string(),
                            )
                        })?;
                UiCommand::DismissDecision { decision_id }
            }
            "annotate" => {
                let sev = match args
                    .get("severity")
                    .and_then(Value::as_str)
                    .unwrap_or("info")
                {
                    "warning" => AnnotationSeverity::Warning,
                    "error" => AnnotationSeverity::Error,
                    _ => AnnotationSeverity::Info,
                };
                UiCommand::AddAnnotation {
                    time: args.get("time").and_then(Value::as_u64).unwrap_or(0),
                    signal_path: args
                        .get("signal_path")
                        .and_then(Value::as_str)
                        .map(String::from),
                    label: required_str(args, "label")?.to_string(),
                    severity: sev,
                }
            }
            other => {
                return Err(SimError::InvalidOption(format!(
                    "unknown ui_control action '{other}'"
                )))
            }
        };
        let state = self.ui.apply(cmd);
        Ok(ui_state_to_json(&state))
    }

    fn tool_ui_propose_decision(&mut self, args: &Value) -> SimResult<Value> {
        let title = required_str(args, "title")?.to_string();
        let summary = required_str(args, "summary")?.to_string();
        let raw_opts = args
            .get("options")
            .and_then(Value::as_array)
            .ok_or_else(|| {
                SimError::InvalidOption("ui_propose_decision requires `options` array".to_string())
            })?;
        let mut options = Vec::with_capacity(raw_opts.len());
        for o in raw_opts {
            options.push(DecisionOption {
                id: required_str(o, "id")?.to_string(),
                label: required_str(o, "label")?.to_string(),
                description: o
                    .get("description")
                    .and_then(Value::as_str)
                    .unwrap_or("")
                    .to_string(),
            });
        }
        let state = self.ui.apply(UiCommand::ProposeDecision {
            title,
            summary,
            options,
        });
        Ok(ui_state_to_json(&state))
    }

    fn tool_ui_resolve_decision(&mut self, args: &Value) -> SimResult<Value> {
        let decision_id = args
            .get("decision_id")
            .and_then(Value::as_u64)
            .ok_or_else(|| {
                SimError::InvalidOption("ui_resolve_decision requires `decision_id`".to_string())
            })?;
        let option_id = required_str(args, "option_id")?.to_string();
        let note = args.get("note").and_then(Value::as_str).map(String::from);
        let state = self.ui.apply(UiCommand::ResolveDecision {
            decision_id,
            option_id,
            note,
        });
        Ok(ui_state_to_json(&state))
    }

    fn resolve_wave_source(&self, args: &Value) -> SimResult<WaveDb> {
        resolve_named_wave_source(
            &self.sessions,
            args,
            "session_id",
            "vcd_path",
            "fst_path",
            None,
            "waveform",
        )
    }

    fn finish_evidence(&mut self, args: &Value, pkt: &EvidencePacket) -> Value {
        if args
            .get("sync_ui")
            .and_then(Value::as_bool)
            .unwrap_or(false)
        {
            let _ = sync_ui_from_evidence(self.ui.as_mut(), pkt);
        }
        pkt.to_json_value()
    }

    fn tool_inspect_state(&mut self, args: &Value) -> SimResult<Value> {
        let db = self.resolve_wave_source(args)?;
        let scope_or_glob = args
            .get("scope_or_glob")
            .or_else(|| args.get("scope"))
            .or_else(|| args.get("glob"))
            .and_then(Value::as_str)
            .unwrap_or("");
        let time = args
            .get("time")
            .and_then(Value::as_u64)
            .unwrap_or_else(|| db.end_time());
        let max_signals = args
            .get("max_signals")
            .and_then(Value::as_u64)
            .map_or(64, |v| v as usize);
        let max_tokens = args
            .get("max_tokens")
            .and_then(Value::as_u64)
            .map_or(WaveDb::DEFAULT_MAX_TOKENS, |v| v as usize);
        let pkt = db.inspect_state_with_budget(scope_or_glob, time, max_signals, max_tokens);
        Ok(self.finish_evidence(args, &pkt))
    }

    fn tool_active_driver_cone(&mut self, args: &Value) -> SimResult<Value> {
        let signal = args
            .get("signal")
            .or_else(|| args.get("path"))
            .and_then(Value::as_str)
            .ok_or_else(|| {
                SimError::InvalidOption(
                    "active_driver_cone requires `signal` (or `path`) string".to_string(),
                )
            })?
            .to_string();
        let max_depth = args
            .get("max_depth")
            .and_then(Value::as_u64)
            .map_or(8, |v| v as usize);
        let max_tokens = args
            .get("max_tokens")
            .and_then(Value::as_u64)
            .map_or(WaveDb::DEFAULT_MAX_TOKENS, |v| v as usize);

        let what_if_summary = if let Some(wi) = args.get("what_if").filter(|v| !v.is_null()) {
            let sid = args.get("session_id").and_then(Value::as_str).ok_or_else(|| {
                SimError::InvalidOption(
                    "`what_if` requires a live `session_id` (cannot run counterfactuals on static VCD/FST files)"
                        .to_string(),
                )
            })?;
            if args.get("vcd_path").is_some() || args.get("fst_path").is_some() {
                return Err(SimError::InvalidOption(
                    "specify exactly one of `session_id`, `vcd_path`, or `fst_path`".to_string(),
                ));
            }
            let ticks = wi.get("ticks").and_then(Value::as_u64).unwrap_or(10);
            let forces_val = wi.get("forces").and_then(Value::as_array).ok_or_else(|| {
                SimError::InvalidOption("`what_if` requires `forces` array".to_string())
            })?;
            let sim = self
                .sessions
                .get_mut(sid)
                .ok_or_else(|| SimError::InvalidOption(format!("unknown session_id '{sid}'")))?;
            let mut forces = Vec::with_capacity(forces_val.len());
            for entry in forces_val {
                let path = required_str(entry, "path")?;
                let lit = required_str(entry, "value")?;
                forces.push((sim.resolve_signal(path)?, parse_lit(lit)?));
            }
            let report = sim.what_if(&forces, ticks)?;
            Some(what_if_to_summary(&report))
        } else {
            None
        };

        let db = self.resolve_wave_source(args)?;
        let time = args
            .get("time")
            .and_then(Value::as_u64)
            .unwrap_or_else(|| db.end_time());
        let pkt = db.active_driver_cone_with_budget(
            &signal,
            time,
            max_depth,
            what_if_summary.as_ref(),
            max_tokens,
        );
        Ok(self.finish_evidence(args, &pkt))
    }

    fn tool_find_x_origin(&mut self, args: &Value) -> SimResult<Value> {
        let signal = args
            .get("signal")
            .or_else(|| args.get("path"))
            .and_then(Value::as_str)
            .ok_or_else(|| {
                SimError::InvalidOption(
                    "find_x_origin requires `signal` (or `path`) string".to_string(),
                )
            })?;
        let db = self.resolve_wave_source(args)?;
        let time = args
            .get("time")
            .and_then(Value::as_u64)
            .unwrap_or_else(|| db.end_time());
        let max_tokens = args
            .get("max_tokens")
            .and_then(Value::as_u64)
            .map_or(WaveDb::DEFAULT_MAX_TOKENS, |v| v as usize);
        let pkt = db.find_x_origin_with_budget(signal, time, max_tokens);
        Ok(self.finish_evidence(args, &pkt))
    }

    fn tool_query_wave_window(&mut self, args: &Value) -> SimResult<Value> {
        let db = self.resolve_wave_source(args)?;
        let signals = optional_string_array(args, "signals")
            .or_else(|| optional_string_array(args, "paths"))
            .unwrap_or_default();
        let t_start = args.get("t_start").and_then(Value::as_u64).unwrap_or(0);
        let t_end = args
            .get("t_end")
            .and_then(Value::as_u64)
            .unwrap_or_else(|| db.end_time());
        let opts = parse_window_query_options(args)?;
        let pkt = db.query_wave_window(&signals, t_start, t_end, &opts);
        Ok(self.finish_evidence(args, &pkt))
    }

    fn tool_diff_traces(&mut self, args: &Value) -> SimResult<Value> {
        let ref_db = resolve_named_wave_source(
            &self.sessions,
            args,
            "ref_session_id",
            "ref_vcd_path",
            "ref_fst_path",
            None,
            "ref",
        )?;
        let dut_db = resolve_named_wave_source(
            &self.sessions,
            args,
            "dut_session_id",
            "dut_vcd_path",
            "dut_fst_path",
            Some("session_id"),
            "dut",
        )?;
        let mapping = parse_trace_mapping(args)?;
        let pkt = svrun_wavedb::diff_traces(&ref_db, &dut_db, &mapping);
        Ok(self.finish_evidence(args, &pkt))
    }
}

fn resolve_named_wave_source(
    sessions: &BTreeMap<String, Simulator>,
    args: &Value,
    sid_key: &str,
    vcd_key: &str,
    fst_key: &str,
    fallback_sid_key: Option<&str>,
    role: &str,
) -> SimResult<WaveDb> {
    let sid = args
        .get(sid_key)
        .and_then(Value::as_str)
        .or_else(|| fallback_sid_key.and_then(|k| args.get(k).and_then(Value::as_str)));
    let vcd = args.get(vcd_key).and_then(Value::as_str);
    let fst = args.get(fst_key).and_then(Value::as_str);

    let count =
        usize::from(sid.is_some()) + usize::from(vcd.is_some()) + usize::from(fst.is_some());
    if count != 1 {
        return Err(SimError::InvalidOption(format!(
            "specify exactly one {role} source (`{sid_key}`, `{vcd_key}`, or `{fst_key}`)"
        )));
    }
    if let Some(id) = sid {
        let sim = sessions
            .get(id)
            .ok_or_else(|| SimError::InvalidOption(format!("unknown session_id '{id}'")))?;
        return Ok(sim.wavedb());
    }
    if let Some(path) = vcd {
        return WaveDb::from_vcd_file(path).map_err(map_wavedb_error);
    }
    if let Some(path) = fst {
        #[cfg(feature = "fst")]
        {
            return WaveDb::from_fst_file(path).map_err(map_wavedb_error);
        }
        #[cfg(not(feature = "fst"))]
        {
            let _ = path;
            return Err(SimError::InvalidOption(
                "FST waveform input (`fst_path`) requires building svrun with `--features fst`"
                    .to_string(),
            ));
        }
    }
    Err(SimError::InvalidOption(format!("missing {role} source")))
}

fn optional_string_array(obj: &Value, key: &str) -> Option<Vec<String>> {
    let arr = obj.get(key)?.as_array()?;
    Some(
        arr.iter()
            .filter_map(|v| v.as_str().map(String::from))
            .collect(),
    )
}

fn parse_window_query_options(args: &Value) -> SimResult<WindowQueryOptions> {
    let mut opts = WindowQueryOptions::default();
    let nested = args.get("options").filter(|v| v.is_object());
    let sources = [nested, Some(args)];
    for src in sources.into_iter().flatten() {
        if let Some(v) = src.get("max_tokens").and_then(Value::as_u64) {
            opts.max_tokens = v as usize;
        }
        if let Some(v) = src.get("max_signals").and_then(Value::as_u64) {
            opts.max_signals = v as usize;
        }
        if let Some(v) = src.get("clock_signal").and_then(Value::as_str) {
            opts.clock_signal = Some(v.to_string());
        }
        if let Some(v) = src.get("cycle_period").and_then(Value::as_u64) {
            opts.cycle_period = Some(v);
        }
        if let Some(v) = src.get("stall_min_cycles").and_then(Value::as_u64) {
            opts.stall_min_cycles = v;
        }
        if let Some(v) = src.get("auto_detect_fsm").and_then(Value::as_bool) {
            opts.auto_detect_fsm = v;
        }
        if let Some(arr) = src.get("stall_conditions").and_then(Value::as_array) {
            opts.stall_conditions.clear();
            for item in arr {
                let label = required_str(item, "label")?.to_string();
                let min_cycles = item.get("min_cycles").and_then(Value::as_u64).unwrap_or(4);
                let terms_arr = item.get("terms").and_then(Value::as_array).ok_or_else(|| {
                    SimError::InvalidOption(
                        "stall_conditions entry requires `terms` array".to_string(),
                    )
                })?;
                let mut terms = Vec::with_capacity(terms_arr.len());
                for t in terms_arr {
                    if let Some(pair) = t.as_array() {
                        if pair.len() == 2 {
                            if let (Some(sig), Some(val)) = (pair[0].as_str(), pair[1].as_str()) {
                                terms.push((sig.to_string(), val.to_string()));
                                continue;
                            }
                        }
                    }
                    let sig = required_str(t, "signal")?;
                    let val = required_str(t, "value")?;
                    terms.push((sig.to_string(), val.to_string()));
                }
                opts.stall_conditions.push(StallCondSpec {
                    label,
                    terms,
                    min_cycles,
                });
            }
        }
        if let Some(arr) = src.get("fsm_signals").and_then(Value::as_array) {
            opts.fsm_signals.clear();
            for item in arr {
                let signal = required_str(item, "signal")?.to_string();
                let mut state_names = BTreeMap::new();
                if let Some(map_obj) = item.get("state_names").and_then(Value::as_object) {
                    for (k, v) in map_obj {
                        if let Some(vs) = v.as_str() {
                            state_names.insert(k.clone(), vs.to_string());
                        }
                    }
                }
                opts.fsm_signals.push(FsmSpec {
                    signal,
                    state_names,
                });
            }
        }
        if let Some(arr) = src.get("protocol_bursts").and_then(Value::as_array) {
            opts.protocol_bursts.clear();
            for item in arr {
                let name = required_str(item, "name")?.to_string();
                let valid_signal = required_str(item, "valid_signal")?.to_string();
                let ready_signal = item
                    .get("ready_signal")
                    .and_then(Value::as_str)
                    .map(String::from);
                let data_signals = optional_string_array(item, "data_signals").unwrap_or_default();
                opts.protocol_bursts.push(BurstSpec {
                    name,
                    valid_signal,
                    ready_signal,
                    data_signals,
                });
            }
        }
    }
    Ok(opts)
}

fn parse_trace_mapping(args: &Value) -> SimResult<TraceMapping> {
    let mut mapping = TraceMapping::default();
    let nested = args.get("mapping").filter(|v| v.is_object());
    let sources = [nested, Some(args)];
    for src in sources.into_iter().flatten() {
        if let Some(v) = src.get("auto_match_by_name").and_then(Value::as_bool) {
            mapping.auto_match_by_name = v;
        }
        if let Some(v) = src.get("t_start").and_then(Value::as_u64) {
            mapping.t_start = v;
        }
        if let Some(v) = src.get("t_end").and_then(Value::as_u64) {
            mapping.t_end = Some(v);
        }
        if let Some(v) = src.get("clock_signal").and_then(Value::as_str) {
            mapping.clock_signal = Some(v.to_string());
        }
        if let Some(v) = src.get("cone_depth").and_then(Value::as_u64) {
            mapping.cone_depth = v as usize;
        }
        if let Some(v) = src.get("max_tokens").and_then(Value::as_u64) {
            mapping.max_tokens = v as usize;
        }
        if let Some(arr) = src.get("ports").and_then(Value::as_array) {
            mapping.ports.clear();
            for item in arr {
                let ref_signal = required_str(item, "ref_signal")?.to_string();
                let dut_signal = required_str(item, "dut_signal")?.to_string();
                let is_two_state_ref = item
                    .get("is_two_state_ref")
                    .and_then(Value::as_bool)
                    .unwrap_or(false);
                let ignore_x_on_ref = item
                    .get("ignore_x_on_ref")
                    .and_then(Value::as_bool)
                    .unwrap_or(false);
                mapping.ports.push(PortMapping {
                    ref_signal,
                    dut_signal,
                    is_two_state_ref,
                    ignore_x_on_ref,
                });
            }
        }
    }
    Ok(mapping)
}

fn string_array(obj: &Value, key: &str) -> SimResult<Vec<String>> {
    let arr = obj
        .get(key)
        .and_then(Value::as_array)
        .ok_or_else(|| SimError::InvalidOption(format!("missing required array '{key}'")))?;
    let mut out = Vec::with_capacity(arr.len());
    for item in arr {
        let s = item
            .as_str()
            .ok_or_else(|| SimError::InvalidOption(format!("'{key}' entries must be strings")))?;
        out.push(s.to_string());
    }
    Ok(out)
}

fn ui_state_to_json(st: &UiState) -> Value {
    let annotations: Vec<Value> = st
        .annotations
        .iter()
        .map(|a| {
            json!({
                "id": a.id,
                "time": a.time,
                "signal_path": a.signal_path,
                "label": a.label,
                "severity": a.severity.as_str()
            })
        })
        .collect();
    let decisions: Vec<Value> = st
        .decisions
        .iter()
        .map(|d| {
            let status = match &d.status {
                DecisionStatus::Pending => json!({ "state": "pending" }),
                DecisionStatus::Resolved { option_id, note } => {
                    json!({ "state": "resolved", "option_id": option_id, "note": note })
                }
                DecisionStatus::Dismissed => json!({ "state": "dismissed" }),
            };
            let opts: Vec<Value> = d
                .options
                .iter()
                .map(|o| {
                    json!({
                        "id": o.id,
                        "label": o.label,
                        "description": o.description
                    })
                })
                .collect();
            json!({
                "id": d.id,
                "title": d.title,
                "summary": d.summary,
                "options": opts,
                "status": status
            })
        })
        .collect();
    json!({
        "schema": "svrun.ui_state/1",
        "revision": st.revision,
        "active_panel": st.active_panel,
        "session_id": st.session_id,
        "viewport": {
            "t_start": st.viewport.t_start,
            "t_end": st.viewport.t_end,
            "cursor_primary": st.viewport.cursor_primary,
            "cursor_secondary": st.viewport.cursor_secondary
        },
        "watched_signals": st.watched_signals,
        "highlighted_cone": st.highlighted_cone,
        "selected_scope": st.selected_scope,
        "annotations": annotations,
        "decisions": decisions
    })
}

fn required_str<'a>(obj: &'a Value, key: &str) -> SimResult<&'a str> {
    obj.get(key)
        .and_then(Value::as_str)
        .ok_or_else(|| SimError::InvalidOption(format!("missing required string argument '{key}'")))
}

fn parse_lit(raw: &str) -> SimResult<Logic4> {
    Logic4::parse_sv_literal(raw).ok_or_else(|| {
        SimError::InvalidOption(format!(
            "invalid SystemVerilog literal '{raw}' (examples: 4'b101x, 8'ha5, 42, 'x)"
        ))
    })
}

fn stop_reason_str(r: StopReason) -> &'static str {
    match r {
        StopReason::Finished => "finished",
        StopReason::Stopped => "stopped",
        StopReason::NoEvents => "no_events",
        StopReason::TimeLimit => "time_limit",
        StopReason::StepComplete => "step_complete",
    }
}

fn status_to_json(st: &crate::debug::SessionStatus) -> Value {
    json!({
        "time": st.time,
        "delta_count": st.delta_count,
        "backend": st.backend,
        "signal_count": st.signal_count,
        "process_count": st.process_count,
        "partition_count": st.partition_count,
        "under_ai": st.under_ai,
        "forced_count": st.forced_count
    })
}

fn error_to_json(err: &SimError) -> Value {
    json!({
        "schema": "svrun.error/1",
        "code": err.code(),
        "exit_code": err.cli_exit_code(),
        "message": err.to_string(),
        "did_you_mean": err.did_you_mean(),
        "suggested_action": err.suggested_action()
    })
}

fn tool_definitions() -> Value {
    json!([
        {
            "name": "session_open",
            "description": "Compile and open a deterministic svrun simulation session with indexed tracing enabled.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "source": { "type": "string" },
                    "source_name": { "type": "string" },
                    "files": { "type": "array", "items": { "type": "string" } },
                    "top": { "type": "string" },
                    "max_time": { "type": "integer" },
                    "backend": { "type": "string", "enum": ["scalar", "parallel", "gpu"] },
                    "threads": { "type": "integer" },
                    "vcd_path": { "type": "string" },
                    "fst_path": { "type": "string" }
                }
            }
        },
        {
            "name": "session_status",
            "description": "Return current timestamp, delta count, backend, under_ai taint flag, and stdout.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id"],
                "properties": { "session_id": { "type": "string" } }
            }
        },
        {
            "name": "session_close",
            "description": "Close and free an open simulation session.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id"],
                "properties": { "session_id": { "type": "string" } }
            }
        },
        {
            "name": "sim_run",
            "description": "Advance simulation until $finish, $stop, empty queue, or max_time.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id"],
                "properties": {
                    "session_id": { "type": "string" },
                    "max_time": { "type": "integer" }
                }
            }
        },
        {
            "name": "sim_step",
            "description": "Step simulation by one or more delta cycles or timestamps.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id"],
                "properties": {
                    "session_id": { "type": "string" },
                    "mode": { "type": "string", "enum": ["delta", "time"] },
                    "count": { "type": "integer" }
                }
            }
        },
        {
            "name": "sim_script",
            "description": "Execute a batch of force/release/deposit/step/run_until/read actions in one round trip.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id", "actions"],
                "properties": {
                    "session_id": { "type": "string" },
                    "actions": { "type": "array", "items": { "type": "object" } }
                }
            }
        },
        {
            "name": "design_hierarchy",
            "description": "Return structured scopes, signals, widths, and static driver/load links.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id"],
                "properties": {
                    "session_id": { "type": "string" },
                    "scope_prefix": { "type": "string" },
                    "limit": { "type": "integer" }
                }
            }
        },
        {
            "name": "signal_read",
            "description": "Batch read live 4-state signal values by full hierarchical path.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id", "paths"],
                "properties": {
                    "session_id": { "type": "string" },
                    "paths": { "type": "array", "items": { "type": "string" } }
                }
            }
        },
        {
            "name": "signal_force",
            "description": "Force a signal to a 4-state literal (marks session under_ai=true until released).",
            "inputSchema": {
                "type": "object",
                "required": ["session_id", "path", "value"],
                "properties": {
                    "session_id": { "type": "string" },
                    "path": { "type": "string" },
                    "value": { "type": "string" }
                }
            }
        },
        {
            "name": "signal_release",
            "description": "Release an active force on a signal, restoring its underlying driven value.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id", "path"],
                "properties": {
                    "session_id": { "type": "string" },
                    "path": { "type": "string" }
                }
            }
        },
        {
            "name": "trace_query",
            "description": "Bounded temporal query over indexed transitions: window, find_edge, or find_first_x.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id"],
                "properties": {
                    "session_id": { "type": "string" },
                    "mode": { "type": "string", "enum": ["window", "find_edge", "find_first_x"] },
                    "paths": { "type": "array", "items": { "type": "string" } },
                    "path": { "type": "string" },
                    "scope_prefix": { "type": "string" },
                    "edge": { "type": "string", "enum": ["any", "posedge", "negedge", "edge"] },
                    "t_start": { "type": "integer" },
                    "t_end": { "type": "integer" },
                    "from_time": { "type": "integer" },
                    "backward": { "type": "boolean" },
                    "limit": { "type": "integer" }
                }
            }
        },
        {
            "name": "why_changed",
            "description": "Single-call structural + temporal causal driver trace explaining why a signal changed.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id", "path"],
                "properties": {
                    "session_id": { "type": "string" },
                    "path": { "type": "string" },
                    "time": { "type": "integer" },
                    "max_depth": { "type": "integer" }
                }
            }
        },
        {
            "name": "why_x",
            "description": "Single-call X-origin backtrace intersecting driver cones with unknown transitions.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id", "path"],
                "properties": {
                    "session_id": { "type": "string" },
                    "path": { "type": "string" },
                    "time": { "type": "integer" },
                    "max_depth": { "type": "integer" }
                }
            }
        },
        {
            "name": "what_if",
            "description": "Zero-side-effect counterfactual probe: snapshot, apply temporary forces, run ticks, return diff, and roll back.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id", "forces"],
                "properties": {
                    "session_id": { "type": "string" },
                    "ticks": { "type": "integer" },
                    "forces": {
                        "type": "array",
                        "items": {
                            "type": "object",
                            "required": ["path", "value"],
                            "properties": {
                                "path": { "type": "string" },
                                "value": { "type": "string" }
                            }
                        }
                    }
                }
            }
        },
        {
            "name": "journal_export",
            "description": "Export the replayable action journal recorded during this session.",
            "inputSchema": {
                "type": "object",
                "required": ["session_id"],
                "properties": { "session_id": { "type": "string" } }
            }
        },
        {
            "name": "ui_snapshot",
            "description": "Return the structured semantic state of the live svrun UI (panel, viewport, cursors, watched signals, cone highlights, annotations, and decisions). Optionally waits until a HITL decision card is resolved (`wait_decision_id`) or UI revision advances (`wait_revision_gt`).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "wait_decision_id": { "type": "integer", "description": "Wait/poll until this HITL decision ID is resolved or dismissed in SVRun Studio." },
                    "wait_revision_gt": { "type": "integer", "description": "Wait/poll until UiState.revision exceeds this value." },
                    "timeout_ms": { "type": "integer", "description": "Maximum wait time in milliseconds (default 30000 when waiting, max 300000)." },
                    "poll_ms": { "type": "integer", "description": "Polling interval in milliseconds (default 40, range 10..1000)." }
                }
            }
        },
        {
            "name": "ui_control",
            "description": "Programmatically control the live UI (set_panel, focus_time, add_signals, remove_signals, highlight_cone, select_scope, annotate) so the user can observe AI debug operations in real time.",
            "inputSchema": {
                "type": "object",
                "required": ["action"],
                "properties": {
                    "action": {
                        "type": "string",
                        "enum": [
                            "set_panel",
                            "focus_time",
                            "add_signals",
                            "set_watched_signals",
                            "remove_signals",
                            "highlight_cone",
                            "select_scope",
                            "annotate",
                            "clear_annotations",
                            "dismiss_decision"
                        ]
                    },
                    "panel": { "type": "string" },
                    "t_start": { "type": "integer" },
                    "t_end": { "type": "integer" },
                    "cursor_primary": { "type": "integer" },
                    "cursor_secondary": { "type": "integer" },
                    "paths": { "type": "array", "items": { "type": "string" } },
                    "scope": { "type": "string" },
                    "time": { "type": "integer" },
                    "signal_path": { "type": "string" },
                    "label": { "type": "string" },
                    "severity": { "type": "string", "enum": ["info", "warning", "error"] },
                    "decision_id": { "type": "integer" }
                }
            }
        },
        {
            "name": "ui_propose_decision",
            "description": "Present an interactive decision card in the UI so the human observer can review evidence and choose next steps via click or prompt.",
            "inputSchema": {
                "type": "object",
                "required": ["title", "summary", "options"],
                "properties": {
                    "title": { "type": "string" },
                    "summary": { "type": "string" },
                    "options": {
                        "type": "array",
                        "items": {
                            "type": "object",
                            "required": ["id", "label"],
                            "properties": {
                                "id": { "type": "string" },
                                "label": { "type": "string" },
                                "description": { "type": "string" }
                            }
                        }
                    }
                }
            }
        },
        {
            "name": "ui_resolve_decision",
            "description": "Record a human user's chosen option and optional prompt note on a pending UI decision card.",
            "inputSchema": {
                "type": "object",
                "required": ["decision_id", "option_id"],
                "properties": {
                    "decision_id": { "type": "integer" },
                    "option_id": { "type": "string" },
                    "note": { "type": "string" }
                }
            }
        },
        {
            "name": "inspect_state",
            "description": "Inspect historical or live 4-state signal values with explicit X/Z/forced flags (`svrun.evidence/1`).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "session_id": { "type": "string" },
                    "vcd_path": { "type": "string" },
                    "fst_path": { "type": "string" },
                    "scope_or_glob": { "type": "string" },
                    "time": { "type": "integer" },
                    "max_signals": { "type": "integer" },
                    "max_tokens": { "type": "integer" },
                    "sync_ui": { "type": "boolean" }
                }
            }
        },
        {
            "name": "active_driver_cone",
            "description": "Walk the backward active driver cone with file:line spans, evaluated branch conditions, and optional counterfactual what_if (`svrun.evidence/1`).",
            "inputSchema": {
                "type": "object",
                "required": ["signal"],
                "properties": {
                    "session_id": { "type": "string" },
                    "vcd_path": { "type": "string" },
                    "fst_path": { "type": "string" },
                    "signal": { "type": "string" },
                    "time": { "type": "integer" },
                    "max_depth": { "type": "integer" },
                    "max_tokens": { "type": "integer" },
                    "what_if": { "type": "object" },
                    "sync_ui": { "type": "boolean" }
                }
            }
        },
        {
            "name": "find_x_origin",
            "description": "Walk backward over planar xz_words != 0 to pinpoint the exact cycle, delta, process, and file:line statement injecting X (`svrun.evidence/1`).",
            "inputSchema": {
                "type": "object",
                "required": ["signal"],
                "properties": {
                    "session_id": { "type": "string" },
                    "vcd_path": { "type": "string" },
                    "fst_path": { "type": "string" },
                    "signal": { "type": "string" },
                    "time": { "type": "integer" },
                    "max_tokens": { "type": "integer" },
                    "sync_ui": { "type": "boolean" }
                }
            }
        },
        {
            "name": "query_wave_window",
            "description": "Summarize transition counts, stuck-at/condition stalls, FSM timelines, and protocol bursts over a time window (`svrun.evidence/1`).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "session_id": { "type": "string" },
                    "vcd_path": { "type": "string" },
                    "fst_path": { "type": "string" },
                    "signals": { "type": "array", "items": { "type": "string" } },
                    "t_start": { "type": "integer" },
                    "t_end": { "type": "integer" },
                    "max_signals": { "type": "integer" },
                    "max_tokens": { "type": "integer" },
                    "options": { "type": "object" },
                    "sync_ui": { "type": "boolean" }
                }
            }
        },
        {
            "name": "diff_traces",
            "description": "Diff a reference trace against a DUT trace to pinpoint T_div, diverging signals, SV->SC 2-state X-guard violations, and local causal cone (`svrun.evidence/1`).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "ref_session_id": { "type": "string" },
                    "ref_vcd_path": { "type": "string" },
                    "ref_fst_path": { "type": "string" },
                    "dut_session_id": { "type": "string" },
                    "session_id": { "type": "string" },
                    "dut_vcd_path": { "type": "string" },
                    "dut_fst_path": { "type": "string" },
                    "mapping": { "type": "object" },
                    "sync_ui": { "type": "boolean" }
                }
            }
        }
    ])
}
