//! End-to-end opaque-box MCP tests for `svrun` `v0.3.0` Evidence Engine and `UiBridge` control.
//!
//! Exercises `svrun mcp` over stdio JSON-RPC 2.0 using `WaveDb` Evidence tools (`inspect_state`,
//! `active_driver_cone`, `find_x_origin`, `query_wave_window`, `diff_traces`), `what_if`
//! counterfactual rollback & `under_ai` truthfulness, `sync_ui` propagation into `UiBridge`,
//! `ui_control` actions (`set_watched_signals`, `clear_annotations`, `dismiss_decision`),
//! HITL decision workflows, and malformed/error recovery paths.

#![cfg(feature = "mcp")]

use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};
use std::sync::atomic::{AtomicUsize, Ordering};

use serde_json::{json, Value};

static WORKSPACE_SEQ: AtomicUsize = AtomicUsize::new(0);

struct TempWorkspace {
    root: PathBuf,
}

impl TempWorkspace {
    fn new(tag: &str) -> Self {
        let seq = WORKSPACE_SEQ.fetch_add(1, Ordering::Relaxed);
        let root = std::env::temp_dir().join(format!(
            "svrun_v03_mcp_{tag}_{}_{}",
            std::process::id(),
            seq
        ));
        std::fs::create_dir_all(&root).expect("create temp workspace");
        Self { root }
    }

    fn write_file(&self, rel: &str, content: &str) -> PathBuf {
        let path = self.root.join(rel);
        if let Some(parent) = path.parent() {
            std::fs::create_dir_all(parent).expect("create parent dir");
        }
        std::fs::write(&path, content).expect("write temp file");
        path
    }

    #[cfg(feature = "fst")]
    fn path(&self, rel: &str) -> PathBuf {
        self.root.join(rel)
    }
}

impl Drop for TempWorkspace {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.root);
    }
}

struct McpTestClient {
    child: Option<Child>,
    stdin: Option<ChildStdin>,
    stdout: BufReader<ChildStdout>,
    next_id: u64,
}

impl McpTestClient {
    fn spawn() -> Self {
        let bin = env!("CARGO_BIN_EXE_svrun");
        let mut child = Command::new(bin)
            .arg("mcp")
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .expect("spawn svrun mcp");
        let stdin = child.stdin.take().expect("take child stdin");
        let stdout = BufReader::new(child.stdout.take().expect("take child stdout"));
        Self {
            child: Some(child),
            stdin: Some(stdin),
            stdout,
            next_id: 1,
        }
    }

    fn read_reply_line(&mut self) -> Value {
        let mut line = String::new();
        let n = self
            .stdout
            .read_line(&mut line)
            .expect("read line from svrun mcp");
        assert!(n > 0, "unexpected EOF from svrun mcp stdout");
        serde_json::from_str(line.trim_end()).expect("valid JSON-RPC reply line")
    }

    fn request(&mut self, method: &str, params: Value) -> Value {
        let id = self.next_id;
        self.next_id += 1;
        let mut req = serde_json::Map::new();
        req.insert("jsonrpc".to_string(), Value::String("2.0".to_string()));
        req.insert("id".to_string(), Value::from(id));
        req.insert("method".to_string(), Value::String(method.to_string()));
        req.insert("params".to_string(), params);
        let req = Value::Object(req);
        let stdin = self.stdin.as_mut().expect("stdin open");
        writeln!(stdin, "{req}").expect("write JSON-RPC request");
        stdin.flush().expect("flush stdin");
        let reply = self.read_reply_line();
        assert_eq!(reply["jsonrpc"], "2.0");
        assert_eq!(reply["id"], id);
        reply
    }

    fn initialize(&mut self) -> Value {
        let reply = self.request("initialize", json!({}));
        let result = &reply["result"];
        assert_eq!(result["protocolVersion"], "2024-11-05");
        assert!(result["capabilities"]["tools"].is_object());
        assert_eq!(result["serverInfo"]["name"], "svrun");
        reply
    }

    fn tools_list(&mut self) -> Vec<Value> {
        let reply = self.request("tools/list", json!({}));
        reply["result"]["tools"]
            .as_array()
            .expect("tools array")
            .clone()
    }

    fn call_tool_raw(&mut self, name: &str, args: Value) -> (bool, String, Value) {
        let mut params = serde_json::Map::new();
        params.insert("name".to_string(), Value::String(name.to_string()));
        params.insert("arguments".to_string(), args);
        let reply = self.request("tools/call", Value::Object(params));
        let result = &reply["result"];
        assert!(
            reply.get("error").is_none(),
            "unexpected JSON-RPC error for tools/call {name}: {reply}"
        );
        let content = result["content"].as_array().expect("content array");
        assert!(!content.is_empty(), "content array must be non-empty");
        assert_eq!(content[0]["type"], "text");
        let text = content[0]["text"]
            .as_str()
            .expect("content[0].text string")
            .to_string();
        let structured = result["structuredContent"].clone();
        assert!(
            !structured.is_null(),
            "structuredContent must be present for {name}"
        );
        let is_error = result["isError"].as_bool().expect("isError bool");
        (is_error, text, structured)
    }

    fn call_tool(&mut self, name: &str, args: Value) -> (bool, Value) {
        let (is_error, _text, structured) = self.call_tool_raw(name, args);
        (is_error, structured)
    }

    fn call_evidence(
        &mut self,
        name: &str,
        args: Value,
        expected_kind: &str,
        min_tokens: Option<usize>,
        max_tokens: usize,
        expect_truncated: Option<bool>,
    ) -> Value {
        let (is_error, text, structured) = self.call_tool_raw(name, args);
        assert!(
            !is_error,
            "expected success from evidence tool '{name}', got error: {structured}"
        );
        assert_evidence_packet_bounds(
            &text,
            &structured,
            expected_kind,
            min_tokens,
            max_tokens,
            expect_truncated,
        );
        structured
    }

    fn send_notification(&mut self, method: &str, params: Value) {
        let mut msg = serde_json::Map::new();
        msg.insert("jsonrpc".to_string(), Value::String("2.0".to_string()));
        msg.insert("method".to_string(), Value::String(method.to_string()));
        msg.insert("params".to_string(), params);
        let msg = Value::Object(msg);
        let stdin = self.stdin.as_mut().expect("stdin open");
        writeln!(stdin, "{msg}").expect("write notification");
        stdin.flush().expect("flush stdin");
    }

    fn send_raw_line(&mut self, raw: &str) -> Value {
        let stdin = self.stdin.as_mut().expect("stdin open");
        writeln!(stdin, "{raw}").expect("write raw line");
        stdin.flush().expect("flush stdin");
        self.read_reply_line()
    }

    fn shutdown(mut self) {
        drop(self.stdin.take());
        let child = self.child.take().expect("child present");
        let output = child.wait_with_output().expect("wait svrun mcp");
        assert!(
            output.status.success(),
            "svrun mcp exited with {:?}, stderr: {}",
            output.status.code(),
            String::from_utf8_lossy(&output.stderr)
        );
    }
}

impl Drop for McpTestClient {
    fn drop(&mut self) {
        drop(self.stdin.take());
        if let Some(mut child) = self.child.take() {
            let _ = child.kill();
            let _ = child.wait();
        }
    }
}

fn assert_valid_loc(loc: &str) {
    let (file, line_str) = loc
        .rsplit_once(':')
        .unwrap_or_else(|| panic!("expected file:line loc format, got '{loc}'"));
    assert!(!file.trim().is_empty(), "empty file in loc '{loc}'");
    let line: u64 = line_str
        .parse()
        .unwrap_or_else(|_| panic!("invalid line number in loc '{loc}'"));
    assert!(line >= 1, "line number must be >= 1 in loc '{loc}'");
}

fn validate_locs_recursive(val: &Value) {
    match val {
        Value::Array(arr) => {
            for item in arr {
                validate_locs_recursive(item);
            }
        }
        Value::Object(map) => {
            for (k, v) in map {
                if (k == "loc" || k == "origin_loc") && v.is_string() {
                    if let Some(s) = v.as_str() {
                        assert_valid_loc(s);
                    }
                } else {
                    validate_locs_recursive(v);
                }
            }
        }
        _ => {}
    }
}

fn assert_evidence_packet_bounds(
    text: &str,
    structured: &Value,
    expected_kind: &str,
    min_tokens: Option<usize>,
    max_tokens: usize,
    expect_truncated: Option<bool>,
) {
    assert_eq!(structured["schema"], "svrun.evidence/1");
    assert_eq!(structured["kind"], expected_kind);
    let est = structured["token_estimate"]
        .as_u64()
        .expect("token_estimate u64") as usize;
    let expected_est = text.len().div_ceil(4);
    assert_eq!(
        est,
        expected_est,
        "token_estimate ({est}) must equal content[0].text.len().div_ceil(4) ({expected_est}, len={})",
        text.len()
    );
    assert!(
        est <= max_tokens,
        "token_estimate ({est}) exceeded max_tokens ({max_tokens}) for {expected_kind}"
    );
    if let Some(min) = min_tokens {
        assert!(
            est >= min,
            "token_estimate ({est}) below min_tokens ({min}) for {expected_kind}"
        );
    }
    if let Some(trunc) = expect_truncated {
        assert_eq!(
            structured["truncated"], trunc,
            "truncated mismatch for {expected_kind}"
        );
    }
    validate_locs_recursive(structured);
}

fn assert_ui_state_schema(val: &Value) -> u64 {
    assert_eq!(val["schema"], "svrun.ui_state/1");
    assert!(val["viewport"].is_object());
    assert!(val["watched_signals"].is_array());
    assert!(val["highlighted_cone"].is_array());
    assert!(val["annotations"].is_array());
    assert!(val["decisions"].is_array());
    val["revision"].as_u64().expect("revision u64")
}

fn assert_error_schema(val: &Value, expected_code: &str) {
    assert_eq!(val["schema"], "svrun.error/1");
    assert_eq!(val["code"], expected_code);
    assert!(
        val["message"]
            .as_str()
            .is_some_and(|m| !m.trim().is_empty()),
        "error message must be non-empty: {val}"
    );
}

fn path_str(p: &Path) -> &str {
    p.to_str().expect("UTF-8 temp path")
}

fn evidence_dut_sv() -> &'static str {
    r"module ev_dut;
  logic clk = 1'b0;
  logic rst_n = 1'b0;
  logic sel = 1'b0;
  logic [3:0] uninit_a;
  logic [3:0] known_b = 4'h5;
  logic [3:0] stage1 = 4'd0;
  logic [3:0] stage2 = 4'd0;
  logic [3:0] out_bus;
  wire z_bus = 1'bz;
  logic [1:0] fsm_state = 2'd0;
  logic valid = 1'b0;
  logic ready = 1'b0;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      stage1 <= 4'd0;
      stage2 <= 4'd0;
      fsm_state <= 2'd0;
    end else begin
      if (sel) begin
        stage1 <= uninit_a;
      end else begin
        stage1 <= known_b;
      end
      stage2 <= stage1;
      case (fsm_state)
        2'd0: fsm_state <= 2'd1;
        2'd1: fsm_state <= 2'd2;
        default: fsm_state <= 2'd2;
      endcase
    end
  end

  assign out_bus = stage2 + 4'd1;

  initial begin
    #12;
    rst_n = 1'b1;
    sel = 1'b1;
    valid = 1'b1;
    ready = 1'b0;
    #50;
    ready = 1'b1;
    #20;
    valid = 1'b0;
    #20 $finish;
  end
endmodule
"
}

#[test]
fn t1_f10_02_mcp_initialize_notification_and_tools_list() {
    let mut client = McpTestClient::spawn();
    let _ = client.initialize();

    // Notifications must emit zero reply lines; verify by immediately issuing `ping`.
    client.send_notification("notifications/initialized", json!({}));
    let ping_reply = client.request("ping", json!({}));
    assert_eq!(ping_reply["result"], json!({}));

    let tools = client.tools_list();
    assert_eq!(
        tools.len(),
        24,
        "expected 24 MCP tools, got {}",
        tools.len()
    );

    let expected_tools = [
        // 15 baseline simulation/query tools
        "session_open",
        "session_status",
        "session_close",
        "sim_run",
        "sim_step",
        "sim_script",
        "design_hierarchy",
        "signal_read",
        "signal_force",
        "signal_release",
        "trace_query",
        "why_changed",
        "why_x",
        "what_if",
        "journal_export",
        // 4 UiBridge tools
        "ui_snapshot",
        "ui_control",
        "ui_propose_decision",
        "ui_resolve_decision",
        // 5 Evidence Engine tools
        "inspect_state",
        "active_driver_cone",
        "find_x_origin",
        "query_wave_window",
        "diff_traces",
    ];
    for name in expected_tools {
        assert!(
            tools.iter().any(|t| t["name"] == name),
            "missing expected MCP tool '{name}'"
        );
    }

    // Verify ui_control advertises the new v0.3.0 actions.
    let ui_control = tools
        .iter()
        .find(|t| t["name"] == "ui_control")
        .expect("ui_control tool definition");
    let actions = ui_control["inputSchema"]["properties"]["action"]["enum"]
        .as_array()
        .expect("ui_control action enum");
    for action in [
        "set_panel",
        "focus_time",
        "add_signals",
        "set_watched_signals",
        "remove_signals",
        "highlight_cone",
        "select_scope",
        "annotate",
        "clear_annotations",
        "dismiss_decision",
    ] {
        assert!(
            actions.iter().any(|a| a == action),
            "ui_control missing action '{action}'"
        );
    }

    client.shutdown();
}

#[test]
fn t1_f10_03_mcp_evidence_tools_all_five_seams_and_under_ai() {
    let ws = TempWorkspace::new("t1_f10_03");
    let ref_vcd = ws.write_file(
        "ref_sc.vcd",
        "$timescale 1ns $end\n\
         $scope module ref_top $end\n\
         $var reg 4 ! stage1 $end\n\
         $upscope $end\n\
         $enddefinitions $end\n\
         #0\nb0000 !\n\
         #80\nb0000 !\n",
    );

    let mut client = McpTestClient::spawn();
    let _ = client.initialize();

    let (err, open_res) = client.call_tool(
        "session_open",
        json!({
            "source": evidence_dut_sv(),
            "source_name": "rtl/ev_dut.sv"
        }),
    );
    assert!(!err);
    assert_eq!(open_res["schema"], "svrun.session/1");
    assert_eq!(open_res["session_id"], "s1");
    assert_eq!(open_res["status"]["under_ai"], false);

    let (err, run_res) = client.call_tool(
        "sim_run",
        json!({
            "session_id": "s1",
            "max_time": 80
        }),
    );
    assert!(!err);
    assert_eq!(run_res["schema"], "svrun.run/1");
    assert_eq!(run_res["under_ai"], false);
    assert_eq!(run_res["end_time"], 80);

    // 1. inspect_state + sync_ui: true
    let insp = client.call_evidence(
        "inspect_state",
        json!({
            "session_id": "s1",
            "scope_or_glob": "ev_dut.*",
            "time": 80,
            "sync_ui": true
        }),
        "inspect_state",
        None,
        1800,
        Some(false),
    );
    assert!(insp["payload"]["x_count"].as_u64().expect("x_count") >= 1);
    assert!(insp["payload"]["z_count"].as_u64().expect("z_count") >= 1);
    let sigs = insp["payload"]["signals"].as_array().expect("signals");
    assert!(sigs
        .iter()
        .any(|s| s["path"] == "ev_dut.out_bus" && s["has_x"] == true));
    assert!(sigs
        .iter()
        .any(|s| s["path"] == "ev_dut.z_bus" && s["has_z"] == true));

    let (err, ui_after_insp) = client.call_tool("ui_snapshot", json!({}));
    assert!(!err);
    let rev1 = assert_ui_state_schema(&ui_after_insp);
    assert!(rev1 >= 1);
    assert_eq!(ui_after_insp["active_panel"], "waveform");
    assert_ne!(
        ui_after_insp["watched_signals"]
            .as_array()
            .expect("watched")
            .len(),
        0
    );

    // 2. active_driver_cone + what_if + sync_ui: true
    let cone = client.call_evidence(
        "active_driver_cone",
        json!({
            "session_id": "s1",
            "signal": "ev_dut.out_bus",
            "time": 80,
            "max_depth": 8,
            "what_if": {
                "ticks": 25,
                "forces": [{"path": "ev_dut.uninit_a", "value": "4'd3"}]
            },
            "sync_ui": true
        }),
        "active_driver_cone",
        None,
        1800,
        Some(false),
    );
    let chain = cone["payload"]["chain"].as_array().expect("cone chain");
    assert_ne!(chain.len(), 0);
    assert!(chain.iter().any(|n| n["loc"].is_string()));
    assert!(chain
        .iter()
        .any(|n| !n["branches"].as_array().expect("branches").is_empty()));
    let wi = &cone["payload"]["what_if"];
    assert_eq!(wi["under_ai"], true);
    assert!(wi["changed_signals"]
        .as_array()
        .expect("changed_signals")
        .iter()
        .any(|d| d["path"] == "ev_dut.out_bus" && d["has_x"] == false));

    let (err, ui_after_cone) = client.call_tool("ui_snapshot", json!({}));
    assert!(!err);
    let rev2 = assert_ui_state_schema(&ui_after_cone);
    assert!(rev2 > rev1);
    assert_eq!(ui_after_cone["active_panel"], "cone");
    assert_ne!(
        ui_after_cone["highlighted_cone"]
            .as_array()
            .expect("cone")
            .len(),
        0
    );

    // Baseline session must remain completely untainted after `what_if`.
    let (err, status_res) = client.call_tool("session_status", json!({ "session_id": "s1" }));
    assert!(!err);
    assert_eq!(status_res["status"]["under_ai"], false);
    assert_eq!(status_res["status"]["time"], 80);

    // 3. find_x_origin + sync_ui: true
    let x_orig = client.call_evidence(
        "find_x_origin",
        json!({
            "session_id": "s1",
            "signal": "ev_dut.out_bus",
            "time": 80,
            "sync_ui": true
        }),
        "find_x_origin",
        None,
        1800,
        Some(false),
    );
    assert_eq!(x_orig["payload"]["found"], true);
    assert_eq!(x_orig["payload"]["origin_signal"], "ev_dut.uninit_a");

    // 4. query_wave_window (stalls + FSM + bursts) + sync_ui: true
    let win = client.call_evidence(
        "query_wave_window",
        json!({
            "session_id": "s1",
            "signals": ["ev_dut.clk", "ev_dut.fsm_state", "ev_dut.valid", "ev_dut.ready"],
            "t_start": 0,
            "t_end": 80,
            "options": {
                "clock_signal": "ev_dut.clk",
                "stall_conditions": [{
                    "label": "hs_stall",
                    "min_cycles": 3,
                    "terms": [["ev_dut.valid", "1'b1"], ["ev_dut.ready", "1'b0"]]
                }],
                "fsm_signals": [{
                    "signal": "ev_dut.fsm_state",
                    "state_names": { "0": "IDLE", "1": "RUN", "2": "DONE" }
                }],
                "protocol_bursts": [{
                    "name": "req_tx",
                    "valid_signal": "ev_dut.valid",
                    "ready_signal": "ev_dut.ready"
                }]
            },
            "sync_ui": true
        }),
        "query_wave_window",
        None,
        1800,
        Some(false),
    );
    assert!(win["payload"]["stall_intervals"]
        .as_array()
        .expect("stalls")
        .iter()
        .any(|st| st["label"] == "hs_stall" && st["cycles"].as_u64().unwrap_or(0) >= 3));
    let fsm = &win["payload"]["fsm_timelines"][0];
    assert_eq!(fsm["signal"], "ev_dut.fsm_state");
    assert!(fsm["transitions"]
        .as_array()
        .expect("fsm transitions")
        .iter()
        .any(|t| t["from_state"] == "IDLE" && t["to_state"] == "RUN"));
    assert_ne!(
        win["payload"]["protocol_bursts"]
            .as_array()
            .expect("bursts")
            .len(),
        0
    );

    // 5. diff_traces (SV->SC 2-state X-guard violation) + sync_ui: true
    let diff = client.call_evidence(
        "diff_traces",
        json!({
            "ref_vcd_path": path_str(&ref_vcd),
            "dut_session_id": "s1",
            "mapping": {
                "auto_match_by_name": false,
                "ports": [{
                    "ref_signal": "ref_top.stage1",
                    "dut_signal": "ev_dut.stage1",
                    "is_two_state_ref": true
                }]
            },
            "sync_ui": true
        }),
        "diff_traces",
        None,
        1800,
        Some(false),
    );
    assert_eq!(diff["payload"]["equivalent"], false);
    assert_eq!(diff["payload"]["t_div"], 15);
    assert_eq!(
        diff["payload"]["x_guard_violations"][0]["dut_signal"],
        "ev_dut.stage1"
    );
    assert_ne!(
        diff["payload"]["local_causal_cone"]
            .as_array()
            .expect("local_causal_cone")
            .len(),
        0
    );
    assert_eq!(
        diff["payload"]["x_origin_summary"]["origin_signal"],
        "ev_dut.uninit_a"
    );

    // Direct signal_force sets under_ai: true; signal_release clears it back to false.
    let (err, force_res) = client.call_tool(
        "signal_force",
        json!({
            "session_id": "s1",
            "path": "ev_dut.uninit_a",
            "value": "4'd1"
        }),
    );
    assert!(!err);
    assert_eq!(force_res["schema"], "svrun.force/1");
    assert_eq!(force_res["under_ai"], true);

    let (err, rel_res) = client.call_tool(
        "signal_release",
        json!({
            "session_id": "s1",
            "path": "ev_dut.uninit_a"
        }),
    );
    assert!(!err);
    assert_eq!(rel_res["schema"], "svrun.release/1");
    // D17 truthfulness: once an AI force/deposit occurs, `under_ai` stays latched `true`.
    assert_eq!(rel_res["under_ai"], true);

    // Also verify VCD-backed inspect_state works identically without an open session.
    let vcd_insp = client.call_evidence(
        "inspect_state",
        json!({
            "vcd_path": path_str(&ref_vcd),
            "scope_or_glob": "ref_top.*"
        }),
        "inspect_state",
        None,
        1800,
        Some(false),
    );
    assert_eq!(vcd_insp["payload"]["signals"][0]["path"], "ref_top.stage1");

    let (err, close_res) = client.call_tool("session_close", json!({ "session_id": "s1" }));
    assert!(!err);
    assert_eq!(close_res["schema"], "svrun.closed/1");
    assert_eq!(close_res["closed"], true);

    client.shutdown();
}

#[test]
fn t1_f10_05_mcp_ui_control_new_actions_and_decision_lifecycle() {
    let mut client = McpTestClient::spawn();
    let _ = client.initialize();

    let (err, s0) = client.call_tool("ui_snapshot", json!({}));
    assert!(!err);
    let rev0 = assert_ui_state_schema(&s0);
    assert_eq!(rev0, 0);
    assert_eq!(s0["active_panel"], "waveform");

    // add_signals -> set_watched_signals (replace + deduplicate) -> remove_signals
    let (err, s1) = client.call_tool(
        "ui_control",
        json!({
            "action": "add_signals",
            "paths": ["top.clk", "top.a", "top.b"]
        }),
    );
    assert!(!err);
    let rev1 = assert_ui_state_schema(&s1);
    assert_eq!(rev1, 1);
    assert_eq!(s1["watched_signals"], json!(["top.clk", "top.a", "top.b"]));

    let (err, s2) = client.call_tool(
        "ui_control",
        json!({
            "action": "set_watched_signals",
            "paths": ["top.x", "top.y", "top.x"]
        }),
    );
    assert!(!err);
    let rev2 = assert_ui_state_schema(&s2);
    assert_eq!(rev2, 2);
    assert_eq!(s2["watched_signals"], json!(["top.x", "top.y"]));

    let (err, s3) = client.call_tool(
        "ui_control",
        json!({
            "action": "remove_signals",
            "paths": ["top.x"]
        }),
    );
    assert!(!err);
    let rev3 = assert_ui_state_schema(&s3);
    assert_eq!(rev3, 3);
    assert_eq!(s3["watched_signals"], json!(["top.y"]));

    // annotate x2 -> clear_annotations
    let (err, _) = client.call_tool(
        "ui_control",
        json!({
            "action": "annotate",
            "time": 10,
            "signal_path": "top.y",
            "label": "First warning",
            "severity": "warning"
        }),
    );
    assert!(!err);
    let (err, s4) = client.call_tool(
        "ui_control",
        json!({
            "action": "annotate",
            "time": 20,
            "signal_path": "top.y",
            "label": "Root error",
            "severity": "error"
        }),
    );
    assert!(!err);
    assert_eq!(s4["annotations"].as_array().expect("annotations").len(), 2);

    let (err, s5) = client.call_tool("ui_control", json!({ "action": "clear_annotations" }));
    assert!(!err);
    let rev5 = assert_ui_state_schema(&s5);
    assert!(rev5 > rev3);
    assert_eq!(s5["annotations"], json!([]));

    // propose decision 1 -> resolve decision 1
    let (err, p1) = client.call_tool(
        "ui_propose_decision",
        json!({
            "title": "Reset missing on seed_q",
            "summary": "find_x_origin traced X to top.seed_q at t=0",
            "options": [
                { "id": "add_rst", "label": "Add reset", "description": "Reset seed_q to 0" },
                { "id": "ignore", "label": "Ignore", "description": "Leave uninitialized" }
            ]
        }),
    );
    assert!(!err);
    let rev6 = assert_ui_state_schema(&p1);
    assert!(rev6 > rev5);
    assert_eq!(p1["decisions"][0]["id"], 1);
    assert_eq!(p1["decisions"][0]["status"]["state"], "pending");

    let (err, r1) = client.call_tool(
        "ui_resolve_decision",
        json!({
            "decision_id": 1,
            "option_id": "add_rst",
            "note": "Proceed with sync reset"
        }),
    );
    assert!(!err);
    let rev7 = assert_ui_state_schema(&r1);
    assert!(rev7 > rev6);
    assert_eq!(r1["decisions"][0]["status"]["state"], "resolved");
    assert_eq!(r1["decisions"][0]["status"]["option_id"], "add_rst");
    assert_eq!(
        r1["decisions"][0]["status"]["note"],
        "Proceed with sync reset"
    );

    // propose decision 2 -> dismiss_decision via ui_control
    let (err, p2) = client.call_tool(
        "ui_propose_decision",
        json!({
            "title": "Optional waveform zoom",
            "summary": "Zoom into t=0..50?",
            "options": [{ "id": "zoom", "label": "Zoom" }]
        }),
    );
    assert!(!err);
    assert_eq!(p2["decisions"][1]["id"], 2);
    assert_eq!(p2["decisions"][1]["status"]["state"], "pending");

    let (err, d2) = client.call_tool(
        "ui_control",
        json!({
            "action": "dismiss_decision",
            "decision_id": 2
        }),
    );
    assert!(!err);
    let rev8 = assert_ui_state_schema(&d2);
    assert!(rev8 > rev7);
    assert_eq!(d2["decisions"][1]["status"]["state"], "dismissed");

    // Final ui_snapshot confirms durability across calls.
    let (err, snap) = client.call_tool("ui_snapshot", json!({}));
    assert!(!err);
    assert_eq!(assert_ui_state_schema(&snap), rev8);
    assert_eq!(snap["decisions"][0]["status"]["state"], "resolved");
    assert_eq!(snap["decisions"][1]["status"]["state"], "dismissed");

    client.shutdown();
}

#[test]
fn t2_f10_03_mcp_malformed_json_unknown_method_and_notification_recovery() {
    let mut client = McpTestClient::spawn();
    let _ = client.initialize();

    // 1. Malformed JSON -> -32700 parse error with id: null, server remains alive.
    let parse_err = client.send_raw_line("{bad");
    assert_eq!(parse_err["jsonrpc"], "2.0");
    assert_eq!(parse_err["id"], Value::Null);
    assert_eq!(parse_err["error"]["code"], -32700);

    // 2. Unknown JSON-RPC method -> -32601.
    let meth_err = client.request("nonexistent/method", json!({}));
    assert_eq!(meth_err["error"]["code"], -32601);

    // 3. Notification with no id -> zero reply lines emitted (verified via immediate ping).
    client.send_notification("notifications/progress", json!({ "progress": 50 }));
    let ping = client.request("ping", json!({}));
    assert_eq!(ping["result"], json!({}));

    // 4. Server still processes valid simulation + Evidence calls normally afterward.
    let (err, open) = client.call_tool(
        "session_open",
        json!({
            "source": "module ok_m; logic a = 1'b1; initial #5 $finish; endmodule\n",
            "source_name": "ok_m.sv"
        }),
    );
    assert!(!err);
    assert_eq!(open["session_id"], "s1");

    let (err, _) = client.call_tool("sim_run", json!({ "session_id": "s1", "max_time": 10 }));
    assert!(!err);

    let insp = client.call_evidence(
        "inspect_state",
        json!({ "session_id": "s1", "scope_or_glob": "ok_m.*" }),
        "inspect_state",
        None,
        1800,
        Some(false),
    );
    assert_eq!(insp["payload"]["signals"][0]["path"], "ok_m.a");

    client.shutdown();
}

#[test]
fn t2_f10_04_mcp_evidence_and_ui_error_paths() {
    let ws = TempWorkspace::new("t2_f10_04");
    let dummy_vcd = ws.write_file(
        "dummy.vcd",
        "$timescale 1ns $end\n$scope module d $end\n$var reg 4 ! out_bus $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n",
    );

    let mut client = McpTestClient::spawn();
    let _ = client.initialize();

    let (err, _) = client.call_tool(
        "session_open",
        json!({
            "source": evidence_dut_sv(),
            "source_name": "rtl/ev_dut.sv"
        }),
    );
    assert!(!err);
    let (err, _) = client.call_tool("sim_run", json!({ "session_id": "s1", "max_time": 20 }));
    assert!(!err);

    // 1. Unknown signal in Evidence seam (`active_driver_cone` / `find_x_origin`) ->
    //    returns bounded `svrun.evidence/1` with status == "not_found" and `did you mean:` hint.
    let cone_missing = client.call_evidence(
        "active_driver_cone",
        json!({
            "session_id": "s1",
            "signal": "ev_dut.out_bs",
            "time": 20
        }),
        "active_driver_cone",
        None,
        1800,
        Some(false),
    );
    assert_eq!(cone_missing["status"], "not_found");
    assert!(cone_missing["warnings"][0]
        .as_str()
        .is_some_and(|w| w.contains("did you mean:") && w.contains("ev_dut.out_bus")));

    let xo_missing = client.call_evidence(
        "find_x_origin",
        json!({
            "session_id": "s1",
            "signal": "ev_dut.out_bs",
            "time": 20
        }),
        "find_x_origin",
        None,
        1800,
        Some(false),
    );
    assert_eq!(xo_missing["status"], "not_found");
    assert!(xo_missing["warnings"][0]
        .as_str()
        .is_some_and(|w| w.contains("did you mean:") && w.contains("ev_dut.out_bus")));

    // 2. Typoed signal in `what_if.forces` and `signal_read` ->
    //    `isError: true`, `svrun.error/1`, `E_UNKNOWN_SIGNAL` + `did_you_mean`.
    let (err, wi_sig_err) = client.call_tool(
        "active_driver_cone",
        json!({
            "session_id": "s1",
            "signal": "ev_dut.out_bus",
            "what_if": {
                "ticks": 5,
                "forces": [{ "path": "ev_dut.out_bs", "value": "4'd1" }]
            }
        }),
    );
    assert!(err);
    assert_error_schema(&wi_sig_err, "E_UNKNOWN_SIGNAL");
    assert!(wi_sig_err["did_you_mean"]
        .as_array()
        .expect("did_you_mean")
        .iter()
        .any(|s| s == "ev_dut.out_bus"));

    let (err, read_err) = client.call_tool(
        "signal_read",
        json!({ "session_id": "s1", "paths": ["ev_dut.out_bs"] }),
    );
    assert!(err);
    assert_error_schema(&read_err, "E_UNKNOWN_SIGNAL");
    assert!(read_err["did_you_mean"]
        .as_array()
        .expect("did_you_mean")
        .iter()
        .any(|s| s == "ev_dut.out_bus"));

    // 3. Invalid `ui_control` action -> `isError: true`, `svrun.error/1`, `E_INVALID_OPTION`.
    let (err, ui_bad) = client.call_tool("ui_control", json!({ "action": "bogus_ui_action" }));
    assert!(err);
    assert_error_schema(&ui_bad, "E_INVALID_OPTION");

    // 4. `dismiss_decision` missing `decision_id` -> `isError: true`, `E_INVALID_OPTION`.
    let (err, dismiss_bad) =
        client.call_tool("ui_control", json!({ "action": "dismiss_decision" }));
    assert!(err);
    assert_error_schema(&dismiss_bad, "E_INVALID_OPTION");

    // 5. Conflicting / missing wave sources & `what_if` with `vcd_path` -> `E_INVALID_OPTION`.
    let (err, both_src) = client.call_tool(
        "inspect_state",
        json!({
            "session_id": "s1",
            "vcd_path": path_str(&dummy_vcd)
        }),
    );
    assert!(err);
    assert_error_schema(&both_src, "E_INVALID_OPTION");

    let (err, no_src) = client.call_tool("query_wave_window", json!({}));
    assert!(err);
    assert_error_schema(&no_src, "E_INVALID_OPTION");

    let (err, wi_vcd) = client.call_tool(
        "active_driver_cone",
        json!({
            "vcd_path": path_str(&dummy_vcd),
            "signal": "d.out_bus",
            "what_if": { "forces": [{ "path": "d.out_bus", "value": "4'd1" }] }
        }),
    );
    assert!(err);
    assert_error_schema(&wi_vcd, "E_INVALID_OPTION");

    let (err, bad_tool) = client.call_tool("nonexistent_tool", json!({}));
    assert!(err);
    assert_error_schema(&bad_tool, "E_INVALID_OPTION");

    // 6. Tight max_tokens budget (128) forces deterministic compaction while preserving token_estimate.
    let _compact = client.call_evidence(
        "inspect_state",
        json!({
            "session_id": "s1",
            "scope_or_glob": "ev_dut.*",
            "time": 20,
            "max_tokens": 128
        }),
        "inspect_state",
        None,
        128,
        Some(true),
    );

    // 7. FST source handling: rejected cleanly without `fst`, accepted cleanly with `fst`.
    #[cfg(not(feature = "fst"))]
    {
        let missing_fst = ws.write_file("dummy.fst", "");
        let (err, fst_err) = client.call_tool(
            "inspect_state",
            json!({ "fst_path": path_str(&missing_fst) }),
        );
        assert!(err);
        assert_error_schema(&fst_err, "E_INVALID_OPTION");
    }

    #[cfg(feature = "fst")]
    {
        let fst_out = ws.path("mcp_trace.fst");
        let (err, _) = client.call_tool(
            "session_open",
            json!({
                "source": "module fst_m; logic clk = 0; always #5 clk = ~clk; initial #20 $finish; endmodule\n",
                "source_name": "fst_m.sv",
                "fst_path": path_str(&fst_out)
            }),
        );
        assert!(!err);
        let (err, _) = client.call_tool("sim_run", json!({ "session_id": "s2", "max_time": 20 }));
        assert!(!err);
        let (err, _) = client.call_tool("session_close", json!({ "session_id": "s2" }));
        assert!(!err);
        assert!(fst_out.is_file());

        let fst_insp = client.call_evidence(
            "inspect_state",
            json!({
                "fst_path": path_str(&fst_out),
                "scope_or_glob": "fst_m.*"
            }),
            "inspect_state",
            None,
            1800,
            Some(false),
        );
        assert_eq!(fst_insp["payload"]["signals"][0]["path"], "fst_m.clk");
    }

    client.shutdown();
}

#[test]
fn t3_pw_09_mcp_evidence_what_if_and_ui_decision_workflow() {
    let pw09_sv = r"module pw09_dut;
  logic clk = 1'b0;
  logic rst_n = 1'b1;
  logic en = 1'b1;
  logic [7:0] seed;
  logic [7:0] dout = 8'h00;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      dout <= 8'h00;
    end else if (en) begin
      dout <= seed;
    end
  end

  initial #40 $finish;
endmodule
";

    let mut client = McpTestClient::spawn();
    let _ = client.initialize();

    let (err, open) = client.call_tool(
        "session_open",
        json!({
            "source": pw09_sv,
            "source_name": "rtl/pw09_dut.sv"
        }),
    );
    assert!(!err);
    assert_eq!(open["schema"], "svrun.session/1");

    let (err, run) = client.call_tool("sim_run", json!({ "session_id": "s1", "max_time": 30 }));
    assert!(!err);
    assert_eq!(run["schema"], "svrun.run/1");
    assert_eq!(run["under_ai"], false);

    // Inspect state confirms dout latched X from uninitialized seed.
    let insp = client.call_evidence(
        "inspect_state",
        json!({
            "session_id": "s1",
            "scope_or_glob": "pw09_dut.*",
            "time": 30
        }),
        "inspect_state",
        None,
        1800,
        Some(false),
    );
    assert!(insp["payload"]["signals"]
        .as_array()
        .expect("signals")
        .iter()
        .any(|s| s["path"] == "pw09_dut.dout" && s["has_x"] == true));

    // Active driver cone + what_if probe + sync_ui: true
    let cone = client.call_evidence(
        "active_driver_cone",
        json!({
            "session_id": "s1",
            "signal": "pw09_dut.dout",
            "time": 30,
            "max_depth": 6,
            "what_if": {
                "ticks": 20,
                "forces": [{ "path": "pw09_dut.seed", "value": "8'h42" }]
            },
            "sync_ui": true
        }),
        "active_driver_cone",
        None,
        1800,
        Some(false),
    );
    assert_eq!(cone["payload"]["what_if"]["under_ai"], true);
    assert!(cone["payload"]["what_if"]["changed_signals"]
        .as_array()
        .expect("changed")
        .iter()
        .any(|d| d["path"] == "pw09_dut.dout" && d["after"] == "8'b01000010"));

    // Verify UI synced to cone panel with highlighted_cone + annotation.
    let (err, ui_cone) = client.call_tool("ui_snapshot", json!({}));
    assert!(!err);
    let _ = assert_ui_state_schema(&ui_cone);
    assert_eq!(ui_cone["active_panel"], "cone");
    assert_ne!(
        ui_cone["highlighted_cone"]
            .as_array()
            .expect("highlighted_cone")
            .len(),
        0
    );
    assert_ne!(
        ui_cone["annotations"]
            .as_array()
            .expect("annotations")
            .len(),
        0
    );

    // Baseline simulation remains untouched (under_ai == false, dout still unknown).
    let (err, status) = client.call_tool("session_status", json!({ "session_id": "s1" }));
    assert!(!err);
    assert_eq!(status["status"]["under_ai"], false);
    assert_eq!(status["status"]["time"], 30);

    let (err, read_dout) = client.call_tool(
        "signal_read",
        json!({ "session_id": "s1", "paths": ["pw09_dut.dout"] }),
    );
    assert!(!err);
    assert_eq!(read_dout["under_ai"], false);
    assert_eq!(read_dout["signals"][0]["known"], false);

    // HITL decision proposal and resolution.
    let (err, proposed) = client.call_tool(
        "ui_propose_decision",
        json!({
            "title": "Fix uninitialized pw09_dut.seed",
            "summary": "what_if confirmed forcing seed=8'h42 clears X on dout",
            "options": [
                { "id": "init_seed", "label": "Initialize seed", "description": "Set seed reset value" },
                { "id": "defer", "label": "Defer" }
            ]
        }),
    );
    assert!(!err);
    assert_eq!(proposed["decisions"][0]["status"]["state"], "pending");

    let (err, resolved) = client.call_tool(
        "ui_resolve_decision",
        json!({
            "decision_id": 1,
            "option_id": "init_seed",
            "note": "Approved for RTL fix"
        }),
    );
    assert!(!err);
    let _ = assert_ui_state_schema(&resolved);
    assert_eq!(resolved["decisions"][0]["status"]["state"], "resolved");
    assert_eq!(resolved["decisions"][0]["status"]["option_id"], "init_seed");

    let (err, closed) = client.call_tool("session_close", json!({ "session_id": "s1" }));
    assert!(!err);
    assert_eq!(closed["closed"], true);

    client.shutdown();
}

#[test]
fn t4_app_04_interactive_fsm_tristate_bus_contention_mcp_and_ui() {
    let arb_sv = r"module tristate_arb_top;
  logic clk = 1'b0;
  logic rst_n = 1'b0;
  logic [1:0] fsm_state = 2'd0;
  logic en_a;
  logic en_b;
  logic [7:0] data_a = 8'hA5;
  logic [7:0] data_b = 8'h5A;
  wire [7:0] shared_bus;
  logic [7:0] obs_bus = 8'h00;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      fsm_state <= 2'd0;
      obs_bus <= 8'h00;
    end else begin
      case (fsm_state)
        2'd0: fsm_state <= 2'd1;
        2'd1: fsm_state <= 2'd2;
        2'd2: fsm_state <= 2'd2;
        default: fsm_state <= 2'd0;
      endcase
      obs_bus <= shared_bus;
    end
  end

  always_comb begin
    en_a = (fsm_state == 2'd1) || (fsm_state == 2'd2);
    en_b = (fsm_state == 2'd2);
  end

  assign shared_bus = en_a ? data_a : 8'bz;
  assign shared_bus = en_b ? data_b : 8'bz;

  initial begin
    #12 rst_n = 1'b1;
    #50 $finish;
  end
endmodule
";

    let mut client = McpTestClient::spawn();
    let _ = client.initialize();

    let (err, open) = client.call_tool(
        "session_open",
        json!({
            "source": arb_sv,
            "source_name": "rtl/tristate_arb_top.sv",
            "top": "tristate_arb_top"
        }),
    );
    assert!(!err);
    assert_eq!(open["schema"], "svrun.session/1");

    // Step 1: Run to t=12 (IDLE, before GRANT_A) -> shared_bus is tri-stated Z (`8'bzzzzzzzz`).
    let (err, run_idle) =
        client.call_tool("sim_run", json!({ "session_id": "s1", "max_time": 12 }));
    assert!(!err);
    assert_eq!(run_idle["end_time"], 12);

    let insp_z = client.call_evidence(
        "inspect_state",
        json!({
            "session_id": "s1",
            "scope_or_glob": "tristate_arb_top.shared_bus",
            "time": 12
        }),
        "inspect_state",
        None,
        1800,
        Some(false),
    );
    assert_eq!(insp_z["payload"]["z_count"], 1);
    assert_eq!(insp_z["payload"]["signals"][0]["has_z"], true);
    assert_eq!(insp_z["payload"]["signals"][0]["has_x"], false);

    // Step 2: Advance to t=45 (CONTEND entered at t=25, obs_bus latches X at t=35).
    let (err, run_contend) =
        client.call_tool("sim_run", json!({ "session_id": "s1", "max_time": 45 }));
    assert!(!err);
    assert_eq!(run_contend["end_time"], 45);

    // 3. Query wave window for FSM timeline (`IDLE -> GRANT_A -> CONTEND`).
    let win = client.call_evidence(
        "query_wave_window",
        json!({
            "session_id": "s1",
            "signals": [
                "tristate_arb_top.clk",
                "tristate_arb_top.fsm_state",
                "tristate_arb_top.en_a",
                "tristate_arb_top.en_b",
                "tristate_arb_top.shared_bus",
                "tristate_arb_top.obs_bus"
            ],
            "t_start": 0,
            "t_end": 45,
            "options": {
                "clock_signal": "tristate_arb_top.clk",
                "fsm_signals": [{
                    "signal": "tristate_arb_top.fsm_state",
                    "state_names": {
                        "0": "IDLE",
                        "1": "GRANT_A",
                        "2": "CONTEND",
                        "3": "RECOVER"
                    }
                }]
            },
            "sync_ui": true
        }),
        "query_wave_window",
        None,
        1800,
        Some(false),
    );
    let fsm_tl = &win["payload"]["fsm_timelines"][0];
    assert_eq!(fsm_tl["signal"], "tristate_arb_top.fsm_state");
    let trs = fsm_tl["transitions"].as_array().expect("fsm transitions");
    assert!(trs
        .iter()
        .any(|t| t["from_state"] == "IDLE" && t["to_state"] == "GRANT_A"));
    assert!(trs
        .iter()
        .any(|t| t["from_state"] == "GRANT_A" && t["to_state"] == "CONTEND"));

    // 4. Inspect state detects X on both shared_bus and obs_bus.
    let insp_x = client.call_evidence(
        "inspect_state",
        json!({
            "session_id": "s1",
            "scope_or_glob": "tristate_arb_top.*bus",
            "time": 45
        }),
        "inspect_state",
        None,
        1800,
        Some(false),
    );
    assert_eq!(insp_x["payload"]["x_count"], 2);

    // 5. find_x_origin traces obs_bus back to tristate_contention on shared_bus at t=25.
    let xo = client.call_evidence(
        "find_x_origin",
        json!({
            "session_id": "s1",
            "signal": "tristate_arb_top.obs_bus",
            "time": 45,
            "sync_ui": true
        }),
        "find_x_origin",
        None,
        1800,
        Some(false),
    );
    assert_eq!(xo["payload"]["found"], true);
    assert_eq!(
        xo["payload"]["origin_signal"],
        "tristate_arb_top.shared_bus"
    );
    assert_eq!(xo["payload"]["origin_time"], 25);
    assert_eq!(xo["payload"]["injection_kind"], "tristate_contention");
    let orig_proc = xo["payload"]["origin_process"]
        .as_str()
        .expect("origin_process");
    assert!(
        orig_proc.starts_with("tristate_arb_top.assign#"),
        "expected tri-state continuous assign driver in origin_process, got '{orig_proc}'"
    );
    assert!(
        xo["payload"]["origin_loc"]
            .as_str()
            .is_some_and(|l| l.starts_with("rtl/tristate_arb_top.sv:")),
        "expected rtl/tristate_arb_top.sv loc, got {:?}",
        xo["payload"]["origin_loc"]
    );
    assert_ne!(
        xo["payload"]["origin_branches"]
            .as_array()
            .expect("origin_branches")
            .len(),
        0
    );

    // 6. active_driver_cone + what_if verifies disabling en_b resolves bus contention cleanly.
    let cone = client.call_evidence(
        "active_driver_cone",
        json!({
            "session_id": "s1",
            "signal": "tristate_arb_top.obs_bus",
            "time": 45,
            "max_depth": 6,
            "what_if": {
                "ticks": 15,
                "forces": [{ "path": "tristate_arb_top.en_b", "value": "1'b0" }]
            },
            "sync_ui": true
        }),
        "active_driver_cone",
        None,
        1800,
        Some(false),
    );
    let wi = &cone["payload"]["what_if"];
    assert_eq!(wi["under_ai"], true);
    assert!(wi["changed_signals"]
        .as_array()
        .expect("changed_signals")
        .iter()
        .any(|d| d["path"] == "tristate_arb_top.obs_bus" && d["has_x"] == false));

    let (err, status) = client.call_tool("session_status", json!({ "session_id": "s1" }));
    assert!(!err);
    assert_eq!(status["status"]["under_ai"], false);

    // 7. Interactive UI control + HITL decision resolution.
    let (err, _) = client.call_tool(
        "ui_control",
        json!({
            "action": "set_watched_signals",
            "paths": [
                "tristate_arb_top.fsm_state",
                "tristate_arb_top.en_a",
                "tristate_arb_top.en_b",
                "tristate_arb_top.shared_bus",
                "tristate_arb_top.obs_bus"
            ]
        }),
    );
    assert!(!err);
    let (err, _) = client.call_tool(
        "ui_control",
        json!({
            "action": "focus_time",
            "t_start": 10,
            "t_end": 45,
            "cursor_primary": 25,
            "cursor_secondary": 35
        }),
    );
    assert!(!err);
    let (err, _) = client.call_tool(
        "ui_control",
        json!({
            "action": "clear_annotations"
        }),
    );
    assert!(!err);
    let (err, _) = client.call_tool(
        "ui_control",
        json!({
            "action": "annotate",
            "time": 25,
            "signal_path": "tristate_arb_top.shared_bus",
            "label": "Tri-state contention in CONTEND state",
            "severity": "error"
        }),
    );
    assert!(!err);

    let (err, proposed) = client.call_tool(
        "ui_propose_decision",
        json!({
            "title": "Resolve dual-master bus contention",
            "summary": "en_a and en_b both assert in fsm_state==CONTEND at t=25; what_if confirms gating en_b fixes obs_bus.",
            "options": [
                { "id": "mutex_arb", "label": "Enforce mutual exclusion", "description": "Gate en_b = (fsm_state == CONTEND) && !en_a" },
                { "id": "defer", "label": "Inspect further" }
            ]
        }),
    );
    assert!(!err);
    assert_eq!(proposed["decisions"][0]["status"]["state"], "pending");

    let (err, resolved) = client.call_tool(
        "ui_resolve_decision",
        json!({
            "decision_id": 1,
            "option_id": "mutex_arb",
            "note": "Make arbiter one-hot"
        }),
    );
    assert!(!err);
    let _ = assert_ui_state_schema(&resolved);

    let (err, snap) = client.call_tool("ui_snapshot", json!({}));
    assert!(!err);
    let _ = assert_ui_state_schema(&snap);
    assert_eq!(snap["viewport"]["cursor_primary"], 25);
    assert_eq!(snap["viewport"]["cursor_secondary"], 35);
    assert_eq!(snap["watched_signals"].as_array().expect("w").len(), 5);
    assert_eq!(snap["annotations"].as_array().expect("a").len(), 1);
    assert_eq!(snap["decisions"][0]["status"]["state"], "resolved");
    assert_eq!(snap["decisions"][0]["status"]["option_id"], "mutex_arb");

    let (err, closed) = client.call_tool("session_close", json!({ "session_id": "s1" }));
    assert!(!err);
    assert_eq!(closed["closed"], true);

    client.shutdown();
}
