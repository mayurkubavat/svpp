//! Chrome-DevTools-style live `--driver <port>` HTTP/JSON control server.
//!
//! Runs on a pure-`std` [`std::net::TcpListener`] bound strictly to `127.0.0.1` so AI agents
//! (`svrun mcp`, `svrun-ai`, or external scripts) can inspect live `svrun.ui_state/1` snapshots,
//! drive [`svrun::UiCommand`] actions, trigger deterministic `svrun.evidence/1` queries, and
//! observe human decision-card resolutions in real time while the Tauri 2 React workbench
//! receives instant `svrun://ui-state` event pushes.

use std::io::{BufRead, BufReader, Read, Write};
use std::net::{SocketAddr, TcpListener, TcpStream};
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread::{self, JoinHandle};
use std::time::Duration;

use serde_json::{json, Value};
use svrun::{AnnotationSeverity, DecisionOption, UiBridge, UiCommand};

use crate::controller::SharedController;
use crate::waveform::{build_workspace_summary, WhatIfForceInput};

/// Default loopback TCP port for the live `svrun-studio --driver` control endpoint.
pub const DEFAULT_DRIVER_PORT: u16 = 7474;

const MAX_REQ_BODY_BYTES: usize = 256 * 1024;

/// Running background HTTP driver server handle.
#[derive(Debug)]
pub struct DriverServer {
    addr: SocketAddr,
    shutdown: Arc<AtomicBool>,
    handle: Option<JoinHandle<()>>,
}

impl DriverServer {
    /// Starts the loopback driver server on `127.0.0.1:<port>` (`port == 0` picks an ephemeral port).
    pub fn start(port: u16, controller: SharedController) -> Result<Self, String> {
        let listener = TcpListener::bind(("127.0.0.1", port))
            .map_err(|e| format!("failed to bind --driver on 127.0.0.1:{port}: {e}"))?;
        let addr = listener
            .local_addr()
            .map_err(|e| format!("failed to inspect --driver address: {e}"))?;
        listener
            .set_nonblocking(true)
            .map_err(|e| format!("failed to configure nonblocking listener: {e}"))?;

        if let Ok(mut guard) = controller.lock() {
            guard.driver_port = Some(addr.port());
            guard.push_console(
                "driver",
                format!("Live AI UI driver listening on http://{addr}"),
                "Endpoints: GET /health, GET /workspace, GET /ui/state, POST /ui/command, POST /evidence/{inspect,cone,x-origin,window,diff}".to_string(),
            );
        }

        let shutdown = Arc::new(AtomicBool::new(false));
        let stop_flag = Arc::clone(&shutdown);

        let handle = thread::Builder::new()
            .name("svrun-studio-driver".to_string())
            .spawn(move || {
                while !stop_flag.load(Ordering::Relaxed) {
                    match listener.accept() {
                        Ok((stream, _peer)) => {
                            let _ = stream.set_nonblocking(false);
                            let _ = stream.set_read_timeout(Some(Duration::from_secs(5)));
                            let _ = stream.set_write_timeout(Some(Duration::from_secs(5)));
                            handle_connection(stream, &controller);
                        }
                        Err(err) if err.kind() == std::io::ErrorKind::WouldBlock => {
                            thread::sleep(Duration::from_millis(15));
                        }
                        Err(_) => {
                            thread::sleep(Duration::from_millis(50));
                        }
                    }
                }
            })
            .map_err(|e| format!("failed to spawn --driver thread: {e}"))?;

        Ok(Self {
            addr,
            shutdown,
            handle: Some(handle),
        })
    }

    /// Returns the bound loopback socket address (`127.0.0.1:<port>`).
    #[must_use]
    pub const fn addr(&self) -> SocketAddr {
        self.addr
    }

    /// Gracefully stops the background listener thread.
    pub fn stop(&mut self) {
        self.shutdown.store(true, Ordering::Relaxed);
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

impl Drop for DriverServer {
    fn drop(&mut self) {
        self.stop();
    }
}

fn handle_connection(mut stream: TcpStream, controller: &SharedController) {
    let Ok(cloned) = stream.try_clone() else {
        return;
    };
    let mut reader = BufReader::new(cloned);
    let mut request_line = String::new();
    if reader.read_line(&mut request_line).unwrap_or(0) == 0 {
        return;
    }
    let mut parts = request_line.split_whitespace();
    let method = parts.next().unwrap_or("");
    let target = parts.next().unwrap_or("/");

    let mut content_length = 0usize;
    let mut header_line = String::new();
    loop {
        header_line.clear();
        let n = reader.read_line(&mut header_line).unwrap_or(0);
        if n == 0 || header_line == "\r\n" || header_line == "\n" {
            break;
        }
        if let Some((k, v)) = header_line.split_once(':') {
            if k.trim().eq_ignore_ascii_case("content-length") {
                content_length = v.trim().parse::<usize>().unwrap_or(0);
            }
        }
    }

    if content_length > MAX_REQ_BODY_BYTES {
        write_http_json(
            &mut stream,
            413,
            "Payload Too Large",
            &json!({"error": "request body exceeds 256 KiB limit"}).to_string(),
        );
        return;
    }

    let mut body = vec![0u8; content_length];
    if content_length > 0 && reader.read_exact(&mut body).is_err() {
        write_http_json(
            &mut stream,
            400,
            "Bad Request",
            &json!({"error": "incomplete request body"}).to_string(),
        );
        return;
    }
    let body_str = String::from_utf8_lossy(&body);
    let path = target.split('?').next().unwrap_or(target);

    let (status_code, status_text, resp_json) = dispatch(method, path, &body_str, controller);
    write_http_json(&mut stream, status_code, status_text, &resp_json);
}

fn dispatch(
    method: &str,
    path: &str,
    body: &str,
    controller: &SharedController,
) -> (u16, &'static str, String) {
    match (method, path) {
        ("GET", "/health") => (
            200,
            "OK",
            json!({
                "status": "ok",
                "app": "svrun-studio",
                "version": env!("CARGO_PKG_VERSION"),
            })
            .to_string(),
        ),
        ("GET", "/workspace") => {
            let Ok(guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            let summary = build_workspace_summary(&guard);
            let serialized = serde_json::to_string(&summary).unwrap_or_else(|_| "{}".to_string());
            (200, "OK", serialized)
        }
        ("GET", "/ui/state") => {
            let Ok(guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            (200, "OK", guard.snapshot().to_json())
        }
        ("POST", "/ui/command") => {
            let parsed: Value = match serde_json::from_str(body) {
                Ok(v) => v,
                Err(e) => {
                    return (
                        400,
                        "Bad Request",
                        json!({"error": format!("invalid JSON: {e}")}).to_string(),
                    );
                }
            };
            let cmd = match parse_ui_command(&parsed) {
                Ok(c) => c,
                Err(msg) => {
                    return (400, "Bad Request", json!({"error": msg}).to_string());
                }
            };
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            let state = guard.apply(cmd);
            (200, "OK", state.to_json())
        }
        ("POST", "/evidence/inspect") => {
            let v: Value = serde_json::from_str(body).unwrap_or(Value::Null);
            let query = v.get("query").and_then(Value::as_str).unwrap_or("*");
            let time = v.get("time").and_then(Value::as_u64).unwrap_or(0);
            let max_signals = v
                .get("max_signals")
                .and_then(Value::as_u64)
                .map_or(32, |n| n as usize);
            let sync = v.get("sync_ui").and_then(Value::as_bool).unwrap_or(true);
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            let pkt = guard.run_inspect_state(query, time, max_signals, sync);
            (200, "OK", pkt.to_json())
        }
        ("POST", "/evidence/cone") => {
            let v: Value = serde_json::from_str(body).unwrap_or(Value::Null);
            let Some(signal) = v.get("signal").and_then(Value::as_str) else {
                return (
                    400,
                    "Bad Request",
                    json!({"error": "missing required field 'signal'"}).to_string(),
                );
            };
            let time = v.get("time").and_then(Value::as_u64).unwrap_or(0);
            let max_depth = v
                .get("max_depth")
                .and_then(Value::as_u64)
                .map_or(6, |n| n as usize);
            let sync = v.get("sync_ui").and_then(Value::as_bool).unwrap_or(true);
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            let pkt = guard.run_active_driver_cone(signal, time, max_depth, sync);
            (200, "OK", pkt.to_json())
        }
        ("POST", "/evidence/x-origin") => {
            let v: Value = serde_json::from_str(body).unwrap_or(Value::Null);
            let Some(signal) = v.get("signal").and_then(Value::as_str) else {
                return (
                    400,
                    "Bad Request",
                    json!({"error": "missing required field 'signal'"}).to_string(),
                );
            };
            let time = v.get("time").and_then(Value::as_u64).unwrap_or(0);
            let sync = v.get("sync_ui").and_then(Value::as_bool).unwrap_or(true);
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            let pkt = guard.run_find_x_origin(signal, time, sync);
            (200, "OK", pkt.to_json())
        }
        ("POST", "/evidence/window") => {
            let v: Value = serde_json::from_str(body).unwrap_or(Value::Null);
            let signals = extract_string_array(&v, "signals").unwrap_or_default();
            let t_start = v.get("t_start").and_then(Value::as_u64).unwrap_or(0);
            let t_end = v.get("t_end").and_then(Value::as_u64).unwrap_or(100);
            let sync = v.get("sync_ui").and_then(Value::as_bool).unwrap_or(true);
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            let pkt = guard.run_wave_window(&signals, t_start, t_end, sync);
            (200, "OK", pkt.to_json())
        }
        ("POST", "/evidence/diff") => {
            let v: Value = serde_json::from_str(body).unwrap_or(Value::Null);
            let Some(ref_path) = v.get("ref_path").and_then(Value::as_str) else {
                return (
                    400,
                    "Bad Request",
                    json!({"error": "missing required field 'ref_path'"}).to_string(),
                );
            };
            let dut_path = v.get("dut_path").and_then(Value::as_str).map(Path::new);
            let max_time = v.get("max_time").and_then(Value::as_u64).unwrap_or(200);
            let clock = v
                .get("clock_signal")
                .and_then(Value::as_str)
                .map(ToString::to_string);
            let sync = v.get("sync_ui").and_then(Value::as_bool).unwrap_or(true);
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            match guard.run_diff_traces(Path::new(ref_path), dut_path, max_time, clock, sync) {
                Ok(pkt) => (200, "OK", pkt.to_json()),
                Err(err) => (400, "Bad Request", json!({"error": err}).to_string()),
            }
        }
        ("POST", "/sim/control") => {
            let v: Value = serde_json::from_str(body).unwrap_or(Value::Null);
            let Some(action) = v.get("action").and_then(Value::as_str) else {
                return (
                    400,
                    "Bad Request",
                    json!({"error": "missing required field 'action'"}).to_string(),
                );
            };
            let ticks = v.get("ticks").and_then(Value::as_u64).unwrap_or(50);
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            let res = match action {
                "reset" => guard.sim_reset(),
                "step_delta" => guard.sim_step_delta().map(|_| ()),
                "step_time" => guard.sim_step_time().map(|_| ()),
                "run_ticks" => guard.sim_run_ticks(ticks).map(|_| ()),
                "run_to_end" => guard.sim_run_to_end().map(|_| ()),
                other => Err(format!(
                    "unknown sim action '{other}' (expected reset|step_delta|step_time|run_ticks|run_to_end)"
                )),
            };
            match res {
                Ok(()) => {
                    let summary = build_workspace_summary(&guard);
                    let serialized =
                        serde_json::to_string(&summary).unwrap_or_else(|_| "{}".to_string());
                    (200, "OK", serialized)
                }
                Err(err) => (400, "Bad Request", json!({"error": err}).to_string()),
            }
        }
        ("POST", "/sim/what-if") => {
            let v: Value = serde_json::from_str(body).unwrap_or(Value::Null);
            let forces: Vec<WhatIfForceInput> = v
                .get("forces")
                .and_then(|f| serde_json::from_value(f.clone()).ok())
                .unwrap_or_default();
            let ticks = v.get("ticks").and_then(Value::as_u64).unwrap_or(20);
            let at_time = v.get("at_time").and_then(Value::as_u64);
            let Ok(mut guard) = controller.lock() else {
                return (
                    500,
                    "Internal Server Error",
                    json!({"error": "studio state lock poisoned"}).to_string(),
                );
            };
            match guard.run_what_if(&forces, ticks, at_time) {
                Ok(report) => {
                    let serialized =
                        serde_json::to_string(&report).unwrap_or_else(|_| "{}".to_string());
                    (200, "OK", serialized)
                }
                Err(err) => (400, "Bad Request", json!({"error": err}).to_string()),
            }
        }
        _ => (
            404,
            "Not Found",
            json!({"error": format!("unknown endpoint {method} {path}")}).to_string(),
        ),
    }
}

/// Parses a JSON command object into a [`UiCommand`] matching `svrun mcp`'s `ui_control` schema.
pub fn parse_ui_command(v: &Value) -> Result<UiCommand, String> {
    let action = v
        .get("action")
        .or_else(|| v.get("command"))
        .and_then(Value::as_str)
        .ok_or_else(|| "missing string field 'action'".to_string())?;

    match action {
        "set_panel" => {
            let panel = v
                .get("panel")
                .and_then(Value::as_str)
                .ok_or_else(|| "set_panel requires 'panel'".to_string())?;
            Ok(UiCommand::SetPanel(panel.to_string()))
        }
        "focus_time" => {
            let t_start = v
                .get("t_start")
                .and_then(Value::as_u64)
                .ok_or_else(|| "focus_time requires 't_start'".to_string())?;
            let t_end = v
                .get("t_end")
                .and_then(Value::as_u64)
                .ok_or_else(|| "focus_time requires 't_end'".to_string())?;
            let cursor_primary = v.get("cursor_primary").and_then(Value::as_u64);
            let cursor_secondary = v.get("cursor_secondary").and_then(Value::as_u64);
            Ok(UiCommand::FocusTime {
                t_start,
                t_end,
                cursor_primary,
                cursor_secondary,
            })
        }
        "add_signals" => Ok(UiCommand::AddSignals(extract_signal_list(v)?)),
        "set_watched_signals" => Ok(UiCommand::SetWatchedSignals(extract_signal_list(v)?)),
        "remove_signals" => Ok(UiCommand::RemoveSignals(extract_signal_list(v)?)),
        "highlight_cone" => Ok(UiCommand::HighlightCone(extract_signal_list(v)?)),
        "select_scope" => {
            let scope = v
                .get("scope")
                .and_then(Value::as_str)
                .ok_or_else(|| "select_scope requires 'scope'".to_string())?;
            Ok(UiCommand::SelectScope(scope.to_string()))
        }
        "add_annotation" | "annotate" => {
            let time = v
                .get("time")
                .and_then(Value::as_u64)
                .ok_or_else(|| "add_annotation requires 'time'".to_string())?;
            let label = v
                .get("label")
                .and_then(Value::as_str)
                .ok_or_else(|| "add_annotation requires 'label'".to_string())?;
            let signal_path = v
                .get("signal_path")
                .and_then(Value::as_str)
                .map(ToString::to_string);
            let severity = match v.get("severity").and_then(Value::as_str).unwrap_or("info") {
                "warning" => AnnotationSeverity::Warning,
                "error" => AnnotationSeverity::Error,
                _ => AnnotationSeverity::Info,
            };
            Ok(UiCommand::AddAnnotation {
                time,
                signal_path,
                label: label.to_string(),
                severity,
            })
        }
        "clear_annotations" => Ok(UiCommand::ClearAnnotations),
        "propose_decision" => {
            let title = v
                .get("title")
                .and_then(Value::as_str)
                .ok_or_else(|| "propose_decision requires 'title'".to_string())?;
            let summary = v
                .get("summary")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let options = v
                .get("options")
                .and_then(Value::as_array)
                .map(|arr| {
                    arr.iter()
                        .filter_map(|o| {
                            Some(DecisionOption {
                                id: o.get("id")?.as_str()?.to_string(),
                                label: o.get("label")?.as_str()?.to_string(),
                                description: o
                                    .get("description")
                                    .and_then(Value::as_str)
                                    .unwrap_or("")
                                    .to_string(),
                            })
                        })
                        .collect()
                })
                .unwrap_or_default();
            Ok(UiCommand::ProposeDecision {
                title: title.to_string(),
                summary,
                options,
            })
        }
        "resolve_decision" => {
            let decision_id = v
                .get("decision_id")
                .and_then(Value::as_u64)
                .ok_or_else(|| "resolve_decision requires 'decision_id'".to_string())?;
            let option_id = v
                .get("option_id")
                .and_then(Value::as_str)
                .ok_or_else(|| "resolve_decision requires 'option_id'".to_string())?;
            let note = v
                .get("note")
                .and_then(Value::as_str)
                .map(ToString::to_string);
            Ok(UiCommand::ResolveDecision {
                decision_id,
                option_id: option_id.to_string(),
                note,
            })
        }
        "dismiss_decision" => {
            let decision_id = v
                .get("decision_id")
                .and_then(Value::as_u64)
                .ok_or_else(|| "dismiss_decision requires 'decision_id'".to_string())?;
            Ok(UiCommand::DismissDecision { decision_id })
        }
        other => Err(format!("unknown UI action '{other}'")),
    }
}

fn extract_signal_list(v: &Value) -> Result<Vec<String>, String> {
    extract_string_array(v, "signals").or_else(|_| extract_string_array(v, "paths"))
}

fn extract_string_array(v: &Value, key: &str) -> Result<Vec<String>, String> {
    let arr = v
        .get(key)
        .and_then(Value::as_array)
        .ok_or_else(|| format!("missing string array field '{key}'"))?;
    Ok(arr
        .iter()
        .filter_map(Value::as_str)
        .map(ToString::to_string)
        .collect())
}

fn write_http_json(stream: &mut TcpStream, status_code: u16, status_text: &str, json_body: &str) {
    let header = format!(
        "HTTP/1.1 {status_code} {status_text}\r\n\
         Content-Type: application/json\r\n\
         Content-Length: {}\r\n\
         Connection: close\r\n\r\n",
        json_body.len()
    );
    let _ = stream.write_all(header.as_bytes());
    let _ = stream.write_all(json_body.as_bytes());
    let _ = stream.flush();
}
