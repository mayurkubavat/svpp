//! End-to-end tests for the live `svrun mcp` <-> `SVRun Studio` atomic filesystem mailbox bridge,
//! `--studio-bridge` / `SVRUN_STUDIO_BRIDGE_DIR` / `--no-studio-bridge` CLI flags, bidirectional
//! `UiCommand` execution, HITL decision card wait/resolution (`ui_snapshot` wait + `ui_wait_decision`),
//! and clean headless fallback when Studio is offline.

#![cfg(feature = "mcp")]
#![allow(clippy::unwrap_used, clippy::expect_used)]

use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

use serde_json::{json, Value};
use svrun::ui::{
    unix_epoch_ms, write_atomic_file, AnnotationSeverity, DecisionOption, HeadlessUiBridge,
    StudioHeartbeat, UiBridge, UiCommand,
};

static TEST_SEQ: AtomicUsize = AtomicUsize::new(0);

struct TempBridgeDir {
    path: PathBuf,
}

impl TempBridgeDir {
    fn new(tag: &str) -> Self {
        let seq = TEST_SEQ.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!(
            "svrun_v04_mcp_bridge_{tag}_{}_{}",
            std::process::id(),
            seq
        ));
        fs::create_dir_all(&path).expect("create temp bridge dir");
        Self { path }
    }

    fn path(&self) -> &Path {
        &self.path
    }
}

impl Drop for TempBridgeDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.path);
    }
}

/// Minimal in-test Studio mailbox peer implementing the exact atomic protocol used by
/// `apps/svrun-studio/src-tauri/src/bridge.rs`.
struct MockStudioPeer {
    dir: PathBuf,
    state: Arc<Mutex<HeadlessUiBridge>>,
    shutdown: Arc<AtomicBool>,
    handle: Option<JoinHandle<()>>,
}

impl MockStudioPeer {
    fn start(dir: &Path) -> Self {
        fs::create_dir_all(dir.join("inbox")).expect("create inbox");
        fs::create_dir_all(dir.join("outbox")).expect("create outbox");

        let mut initial = HeadlessUiBridge::new(Some("studio-live".to_string()));
        let snap = initial.apply(UiCommand::SelectScope("x_origin_pipe".to_string()));
        write_atomic_file(&dir.join("ui_state.json"), snap.to_json().as_bytes())
            .expect("write initial ui_state");

        let hb = StudioHeartbeat {
            pid: std::process::id(),
            driver_port: Some(7474),
            updated_ms: unix_epoch_ms(),
        };
        write_atomic_file(&dir.join("heartbeat.json"), hb.to_json().as_bytes())
            .expect("write heartbeat");

        let state = Arc::new(Mutex::new(initial));
        let shutdown = Arc::new(AtomicBool::new(false));
        let stop = Arc::clone(&shutdown);
        let shared_state = Arc::clone(&state);
        let peer_dir = dir.to_path_buf();

        let handle = thread::spawn(move || {
            while !stop.load(Ordering::Relaxed) {
                if let Ok(entries) = fs::read_dir(peer_dir.join("inbox")) {
                    let mut files: Vec<PathBuf> = entries
                        .filter_map(Result::ok)
                        .map(|e| e.path())
                        .filter(|p| {
                            p.file_name()
                                .and_then(|s| s.to_str())
                                .is_some_and(|n| n.starts_with("cmd-"))
                                && p.extension()
                                    .is_some_and(|ext| ext.eq_ignore_ascii_case("json"))
                        })
                        .collect();
                    files.sort();
                    for cmd_path in files {
                        if let Ok(raw) = fs::read_to_string(&cmd_path) {
                            if let Ok(v) = serde_json::from_str::<Value>(&raw) {
                                let id = v["id"].as_str().unwrap_or("unknown");
                                let cmd_v = &v["command"];
                                if let Some(cmd) = decode_cmd(cmd_v) {
                                    let next = shared_state.lock().unwrap().apply(cmd);
                                    let _ = write_atomic_file(
                                        &peer_dir.join("ui_state.json"),
                                        next.to_json().as_bytes(),
                                    );
                                    let next_val: Value =
                                        serde_json::from_str(&next.to_json()).unwrap();
                                    let ack = json!({
                                        "id": id,
                                        "ok": true,
                                        "ui_state": next_val
                                    });
                                    let _ = write_atomic_file(
                                        &peer_dir.join("outbox").join(format!("ack-{id}.json")),
                                        ack.to_string().as_bytes(),
                                    );
                                }
                            }
                        }
                        let _ = fs::remove_file(&cmd_path);
                    }
                }
                thread::sleep(Duration::from_millis(15));
            }
        });

        Self {
            dir: dir.to_path_buf(),
            state,
            shutdown,
            handle: Some(handle),
        }
    }

    fn simulate_human_click(&self, decision_id: u64, option_id: &str, note: Option<&str>) {
        let next = self
            .state
            .lock()
            .unwrap()
            .apply(UiCommand::ResolveDecision {
                decision_id,
                option_id: option_id.to_string(),
                note: note.map(ToString::to_string),
            });
        write_atomic_file(&self.dir.join("ui_state.json"), next.to_json().as_bytes())
            .expect("rewrite ui_state after human click");
    }
}

impl Drop for MockStudioPeer {
    fn drop(&mut self) {
        self.shutdown.store(true, Ordering::Relaxed);
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
        let _ = fs::remove_file(self.dir.join("heartbeat.json"));
    }
}

fn decode_cmd(v: &Value) -> Option<UiCommand> {
    let action = v.get("action")?.as_str()?;
    match action {
        "set_panel" => Some(UiCommand::SetPanel(v.get("panel")?.as_str()?.to_string())),
        "focus_time" => Some(UiCommand::FocusTime {
            t_start: v.get("t_start")?.as_u64()?,
            t_end: v.get("t_end")?.as_u64()?,
            cursor_primary: v.get("cursor_primary").and_then(Value::as_u64),
            cursor_secondary: v.get("cursor_secondary").and_then(Value::as_u64),
        }),
        "add_signals" => Some(UiCommand::AddSignals(str_arr(v, "signals"))),
        "set_watched_signals" => Some(UiCommand::SetWatchedSignals(str_arr(v, "signals"))),
        "remove_signals" => Some(UiCommand::RemoveSignals(str_arr(v, "signals"))),
        "highlight_cone" => Some(UiCommand::HighlightCone(str_arr(v, "signals"))),
        "select_scope" => Some(UiCommand::SelectScope(
            v.get("scope")?.as_str()?.to_string(),
        )),
        "add_annotation" | "annotate" => Some(UiCommand::AddAnnotation {
            time: v.get("time")?.as_u64()?,
            signal_path: v
                .get("signal_path")
                .and_then(Value::as_str)
                .map(ToString::to_string),
            label: v.get("label")?.as_str()?.to_string(),
            severity: match v.get("severity").and_then(Value::as_str).unwrap_or("info") {
                "warning" => AnnotationSeverity::Warning,
                "error" => AnnotationSeverity::Error,
                _ => AnnotationSeverity::Info,
            },
        }),
        "clear_annotations" => Some(UiCommand::ClearAnnotations),
        "propose_decision" => {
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
            Some(UiCommand::ProposeDecision {
                title: v.get("title")?.as_str()?.to_string(),
                summary: v
                    .get("summary")
                    .and_then(Value::as_str)
                    .unwrap_or("")
                    .to_string(),
                options,
            })
        }
        "resolve_decision" => Some(UiCommand::ResolveDecision {
            decision_id: v.get("decision_id")?.as_u64()?,
            option_id: v.get("option_id")?.as_str()?.to_string(),
            note: v
                .get("note")
                .and_then(Value::as_str)
                .map(ToString::to_string),
        }),
        "dismiss_decision" => Some(UiCommand::DismissDecision {
            decision_id: v.get("decision_id")?.as_u64()?,
        }),
        _ => None,
    }
}

fn str_arr(v: &Value, key: &str) -> Vec<String> {
    v.get(key)
        .and_then(Value::as_array)
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(ToString::to_string))
                .collect()
        })
        .unwrap_or_default()
}

struct McpProc {
    child: Child,
    stdin: Option<ChildStdin>,
    stdout: BufReader<ChildStdout>,
    next_id: u64,
}

impl McpProc {
    fn spawn(args: &[&str], env: &[(&str, &str)]) -> Self {
        let bin = env!("CARGO_BIN_EXE_svrun");
        let mut cmd = Command::new(bin);
        cmd.arg("mcp")
            .args(args)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        for (k, v) in env {
            cmd.env(k, v);
        }
        let mut child = cmd.spawn().expect("spawn svrun mcp");
        let stdin = child.stdin.take().expect("stdin");
        let stdout = BufReader::new(child.stdout.take().expect("stdout"));
        Self {
            child,
            stdin: Some(stdin),
            stdout,
            next_id: 1,
        }
    }

    fn call_tool(&mut self, name: &str, arguments: &Value) -> (bool, Value) {
        let id = self.next_id;
        self.next_id += 1;
        let req = json!({
            "jsonrpc": "2.0",
            "id": id,
            "method": "tools/call",
            "params": {
                "name": name,
                "arguments": arguments
            }
        });
        let stdin = self.stdin.as_mut().expect("stdin open");
        writeln!(stdin, "{req}").expect("write request");
        stdin.flush().expect("flush stdin");

        let mut line = String::new();
        let n = self.stdout.read_line(&mut line).expect("read reply");
        assert!(n > 0, "unexpected EOF from svrun mcp");
        let reply: Value = serde_json::from_str(line.trim_end()).expect("valid json reply");
        assert_eq!(reply["id"], id);
        let is_err = reply["result"]["isError"].as_bool().unwrap_or(true);
        (is_err, reply["result"]["structuredContent"].clone())
    }

    fn close(mut self) {
        drop(self.stdin.take());
        let status = self.child.wait().expect("wait svrun mcp");
        assert!(status.success(), "svrun mcp exited with {status}");
    }
}

#[test]
fn live_mcp_studio_bridge_bidirectional_commands_and_hitl_decision_wait() {
    let dir = TempBridgeDir::new("bidir_hitl");
    let peer = Arc::new(MockStudioPeer::start(dir.path()));

    let dir_str = dir.path().to_str().unwrap();
    let mut mcp = McpProc::spawn(&["--studio-bridge", dir_str], &[]);

    // 1. Initial ui_snapshot reads live Studio state directly from ui_state.json.
    let (err, snap0) = mcp.call_tool("ui_snapshot", &json!({}));
    assert!(!err);
    assert_eq!(snap0["schema"], "svrun.ui_state/1");
    assert_eq!(snap0["session_id"], "studio-live");
    assert_eq!(snap0["selected_scope"], "x_origin_pipe");
    assert_eq!(snap0["revision"], 1);

    // 2. MCP drives ui_control -> peer applies command -> Studio state + ack updated.
    let (err, after_focus) = mcp.call_tool(
        "ui_control",
        &json!({
            "action": "focus_time",
            "t_start": 10,
            "t_end": 90,
            "cursor_primary": 35,
            "cursor_secondary": 25
        }),
    );
    assert!(!err);
    assert_eq!(after_focus["viewport"]["t_start"], 10);
    assert_eq!(after_focus["viewport"]["t_end"], 90);
    assert_eq!(after_focus["viewport"]["cursor_primary"], 35);
    assert_eq!(after_focus["revision"], 2);

    let (err, after_cone) = mcp.call_tool(
        "ui_control",
        &json!({
            "action": "highlight_cone",
            "paths": ["x_origin_pipe.data_out", "x_origin_pipe.stage1_q"]
        }),
    );
    assert!(!err);
    assert_eq!(
        after_cone["highlighted_cone"],
        json!(["x_origin_pipe.data_out", "x_origin_pipe.stage1_q"])
    );

    // 3. MCP proposes a HITL Decision Card in the live Studio window.
    let (err, proposed) = mcp.call_tool(
        "ui_propose_decision",
        &json!({
            "title": "Reset stage1_q on !rst_n?",
            "summary": "Uninit stage1_q injects X into stage2_q and data_out at t=35.",
            "options": [
                { "id": "apply_reset", "label": "Reset to 8'h00", "description": "Clear stage1_q when !rst_n" },
                { "id": "keep_debug", "label": "Inspect further", "description": "Hold fix for manual review" }
            ]
        }),
    );
    assert!(!err);
    let decision_id = proposed["decisions"][0]["id"].as_u64().unwrap();
    assert_eq!(proposed["decisions"][0]["status"]["state"], "pending");

    // 4. Spawn a simulated human clicking the HITL option + note in Studio 120ms later,
    //    while MCP waits cleanly via `ui_snapshot(wait_decision_id)`.
    let peer_click = Arc::clone(&peer);
    let human = thread::spawn(move || {
        thread::sleep(Duration::from_millis(120));
        peer_click.simulate_human_click(
            decision_id,
            "apply_reset",
            Some("Approved — add sync reset and re-run"),
        );
    });

    let (err, waited) = mcp.call_tool(
        "ui_snapshot",
        &json!({
            "wait_decision_id": decision_id,
            "timeout_ms": 3000,
            "poll_ms": 20
        }),
    );
    human.join().unwrap();

    assert!(!err);
    assert_eq!(waited["timed_out"], false);
    assert_eq!(waited["decision"]["id"], decision_id);
    assert_eq!(waited["decision"]["status"]["state"], "resolved");
    assert_eq!(waited["decision"]["status"]["option_id"], "apply_reset");
    assert_eq!(
        waited["decision"]["status"]["note"],
        "Approved — add sync reset and re-run"
    );

    // 5. Also verify `ui_wait_decision` alias works on an already-resolved decision immediately.
    let (err, alias_wait) = mcp.call_tool(
        "ui_wait_decision",
        &json!({
            "decision_id": decision_id,
            "timeout_ms": 500
        }),
    );
    assert!(!err);
    assert_eq!(alias_wait["timed_out"], false);
    assert_eq!(alias_wait["decision"]["status"]["option_id"], "apply_reset");

    mcp.close();
}

#[test]
fn env_var_auto_attach_no_studio_bridge_opt_out_and_offline_fallback() {
    let dir = TempBridgeDir::new("env_and_fallback");
    let _peer = MockStudioPeer::start(dir.path());
    let dir_str = dir.path().to_str().unwrap();

    // Auto-attach via SVRUN_STUDIO_BRIDGE_DIR sees live Studio session.
    let mut attached = McpProc::spawn(&[], &[("SVRUN_STUDIO_BRIDGE_DIR", dir_str)]);
    let (err, snap) = attached.call_tool("ui_snapshot", &json!({}));
    assert!(!err);
    assert_eq!(snap["session_id"], "studio-live");
    attached.close();

    // Explicit --no-studio-bridge ignores SVRUN_STUDIO_BRIDGE_DIR and runs strictly headless.
    let mut headless = McpProc::spawn(
        &["--no-studio-bridge"],
        &[("SVRUN_STUDIO_BRIDGE_DIR", dir_str)],
    );
    let (err, hsnap) = headless.call_tool("ui_snapshot", &json!({}));
    assert!(!err);
    assert!(hsnap["session_id"].is_null());
    assert_eq!(hsnap["revision"], 0);
    headless.close();

    // Pointing at an empty/offline directory falls back cleanly to HeadlessUiBridge.
    let offline_dir = TempBridgeDir::new("offline");
    let offline_str = offline_dir.path().to_str().unwrap();
    let mut offline = McpProc::spawn(&["--studio-bridge", offline_str], &[]);
    let (err, osnap0) = offline.call_tool("ui_snapshot", &json!({}));
    assert!(!err);
    assert_eq!(osnap0["revision"], 0);
    let (err, osnap1) = offline.call_tool(
        "ui_control",
        &json!({ "action": "set_panel", "panel": "console" }),
    );
    assert!(!err);
    assert_eq!(osnap1["active_panel"], "console");
    assert_eq!(osnap1["revision"], 1);
    offline.close();
}
