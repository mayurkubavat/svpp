//! Phase 2A tests: force/deposit/release, `PhaseHook` watchpoints, `TraceIndex`,
//! causality backtracing (`why_changed` / `why_x`), zero-side-effect `what_if`,
//! semantic CLI exit codes / `--json`, and stdio JSON-RPC 2.0 MCP server.

use std::process::Command;

use svrun::debug::DebugSession;
use svrun::ir::{EdgeKind, SignalId};
use svrun::{exit_code, Logic4, PhaseHook, SimError, SimOptions, Simulator, StopReason};

#[test]
fn force_release_deposit_and_unknown_guard() {
    let src = r"
module fr_tb;
  logic clk = 0;
  logic [3:0] d = 4'd0;
  logic [3:0] q = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) q <= d;
  initial begin
    #1 d = 4'd3;
    #20 d = 4'd7;
    #20 $finish;
  end
endmodule
";
    let opts = SimOptions::from_source("fr.sv", src, 100).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).unwrap();
    assert!(!sim.status().under_ai);

    // Run past first posedge clk (t=5): q captures d=3.
    let _ = sim.run_until(6).unwrap();
    let q_id = sim.resolve_signal("fr_tb.q").unwrap();
    assert_eq!(sim.read_signal(q_id).unwrap().to_u64(), Some(3));

    // Force q = 4'hA; normal posedge writes (d=7 at t=25) must NOT override forced value.
    sim.force_signal(q_id, &Logic4::parse_sv_literal("4'hA").unwrap())
        .unwrap();
    assert!(sim.status().under_ai);
    assert!(sim.is_forced(q_id));
    assert_eq!(sim.status().forced_count, 1);

    let _ = sim.run_until(26).unwrap();
    assert_eq!(sim.read_signal(q_id).unwrap().to_u64(), Some(0xA));

    // Release q -> underlying driven value (d=7 captured at t=25) becomes visible immediately!
    sim.release_signal(q_id).unwrap();
    assert!(!sim.is_forced(q_id));
    assert_eq!(sim.read_signal(q_id).unwrap().to_u64(), Some(7));

    // Deposit q = 4'b101x -> visible immediately, has unknown bits, and is overwritten by next flop edge.
    sim.deposit_signal(q_id, &Logic4::parse_sv_literal("4'b101x").unwrap())
        .unwrap();
    assert!(!sim.read_signal(q_id).unwrap().is_known());
    let _ = sim.run_until(36).unwrap();
    assert_eq!(sim.read_signal(q_id).unwrap().to_u64(), Some(7));
}

struct StopOnXHook {
    target: SignalId,
    hit_time: Option<u64>,
}

impl PhaseHook for StopOnXHook {
    fn on_signal_change(&mut self, time: u64, signal: SignalId, value: &Logic4) -> bool {
        if signal == self.target && !value.is_known() {
            self.hit_time = Some(time);
            return true;
        }
        false
    }
}

#[test]
fn phase_hook_stops_on_x_propagation() {
    let src = r"
module xwatch_tb;
  logic clk = 0;
  logic [3:0] bad;
  logic [3:0] s1 = 4'd0;
  logic [3:0] s2 = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    s1 <= bad;
    s2 <= s1;
  end
  initial begin
    #40 $finish;
  end
endmodule
";
    let opts = SimOptions::from_source("xwatch.sv", src, 100).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).unwrap();
    let s2_id = sim.resolve_signal("xwatch_tb.s2").unwrap();
    sim.set_phase_hook(Some(Box::new(StopOnXHook {
        target: s2_id,
        hit_time: None,
    })));
    // s1 gets X at t=5 (posedge clk), s2 gets X at t=15 (second posedge clk).
    let reason = sim.run_until(50).unwrap();
    assert_eq!(reason, StopReason::Stopped);
    assert_eq!(sim.status().time, 15);
    assert!(!sim.read_signal(s2_id).unwrap().is_known());
}

#[test]
fn trace_index_causality_and_what_if_rollback() {
    let src = r"
module pipe_tb;
  logic clk = 0;
  logic [3:0] src_reg;
  logic [3:0] stg1 = 4'd1;
  logic [3:0] stg2 = 4'd2;
  logic [3:0] out_bus;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    stg1 <= src_reg;
    stg2 <= stg1;
  end
  assign out_bus = stg2 + 4'd1;
  initial begin
    #60 $finish;
  end
endmodule
";
    let opts = SimOptions::from_source("pipe.sv", src, 50).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).unwrap();

    // Fuzzy did_you_mean on typoed signal path.
    let err = sim.resolve_signal("pipe_tb.out_bs").unwrap_err();
    assert_eq!(err.code(), "E_UNKNOWN_SIGNAL");
    assert!(matches!(err, SimError::UnknownSignal { .. }));
    assert!(err.did_you_mean().iter().any(|s| s == "pipe_tb.out_bus"));

    // Run until t=16 so X propagates: src_reg (t=0) -> stg1 (t=5) -> stg2 (t=15) -> out_bus (t=15).
    let _ = sim.run_until(16).unwrap();
    let idx = sim.trace_index();
    let first_x = idx
        .find_first_x(sim.design(), Some("pipe_tb.stg"), 1, 20)
        .unwrap();
    assert_eq!(first_x.full_path, "pipe_tb.stg1");
    assert_eq!(first_x.time, 5);

    let clk_id = sim.resolve_signal("pipe_tb.clk").unwrap();
    let prev_pos = idx.find_edge(clk_id, EdgeKind::Posedge, 16, true).unwrap();
    assert_eq!(prev_pos.time, 15);

    // Causal X backtrace from out_bus at t=16 must trace all the way back to src_reg!
    let out_id = sim.resolve_signal("pipe_tb.out_bus").unwrap();
    let report = sim.why_x(out_id, 16, 6);
    assert!(report.root_causes.iter().any(|r| r == "pipe_tb.src_reg"));

    // Counterfactual `what_if`: force src_reg = 4'd5 for 20 ticks -> out_bus becomes 6, then rolls back!
    let src_id = sim.resolve_signal("pipe_tb.src_reg").unwrap();
    let pre_time = sim.status().time;
    let pre_under_ai = sim.status().under_ai;
    let pre_out = sim.read_signal(out_id).unwrap();

    let wi = sim
        .what_if(&[(src_id, Logic4::from_u64(4, false, 5))], 20)
        .unwrap();
    assert!(wi.under_ai);
    assert!(wi
        .changed_signals
        .iter()
        .any(|d| d.full_path == "pipe_tb.out_bus" && d.after.to_u64() == Some(6)));

    // Verify exact rollback: baseline time, under_ai flag, and signal value are untouched!
    assert_eq!(sim.status().time, pre_time);
    assert_eq!(sim.status().under_ai, pre_under_ai);
    assert_eq!(sim.read_signal(out_id).unwrap(), pre_out);
    assert!(!sim.journal().is_empty());
}

#[test]
fn cli_json_output_and_semantic_exit_codes() {
    let bin = env!("CARGO_BIN_EXE_svrun");
    let dir = std::env::temp_dir();

    // Exit code 2: usage error with --json.
    let usage = Command::new(bin).arg("--json").output().unwrap();
    assert_eq!(usage.status.code(), Some(i32::from(exit_code::USAGE)));
    let usage_out = String::from_utf8(usage.stdout).unwrap();
    assert!(usage_out.contains("\"schema\":\"svrun.error/1\""));
    assert!(usage_out.contains("\"code\":\"E_INVALID_OPTION\""));

    // Exit code 3: syntax/compile error.
    let bad_sv = dir.join(format!("svrun_bad_{}.sv", std::process::id()));
    std::fs::write(&bad_sv, "module broken( input logic a ; endmodule\n").unwrap();
    let comp = Command::new(bin)
        .args([bad_sv.to_str().unwrap(), "--json"])
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&bad_sv);
    assert_eq!(comp.status.code(), Some(i32::from(exit_code::COMPILE)));

    // Exit code 0 + schema svrun.run/1 on clean run; exit code 5 on --strict-time-limit.
    let ok_sv = dir.join(format!("svrun_ok_{}.sv", std::process::id()));
    std::fs::write(
        &ok_sv,
        "module ok; logic clk = 0; always #5 clk = ~clk; initial begin #20 $display(\"hi\"); $finish; end endmodule\n",
    )
    .unwrap();
    let ok_run = Command::new(bin)
        .args([ok_sv.to_str().unwrap(), "--json"])
        .output()
        .unwrap();
    assert_eq!(ok_run.status.code(), Some(i32::from(exit_code::OK)));
    let ok_stdout = String::from_utf8(ok_run.stdout).unwrap();
    assert!(ok_stdout.contains("\"schema\":\"svrun.run/1\""));
    assert!(ok_stdout.contains("\"stop_reason\":\"finished\""));

    let tl_run = Command::new(bin)
        .args([
            ok_sv.to_str().unwrap(),
            "--max-time",
            "10",
            "--strict-time-limit",
            "--json",
        ])
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&ok_sv);
    assert_eq!(tl_run.status.code(), Some(i32::from(exit_code::TIME_LIMIT)));
}

#[cfg(feature = "mcp")]
#[test]
fn mcp_stdio_end_to_end_session() {
    use serde_json::{json, Value};
    use std::io::Write;
    use std::process::Stdio;

    let bin = env!("CARGO_BIN_EXE_svrun");
    let mut child = Command::new(bin)
        .arg("mcp")
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();

    let src = r"
module mcp_dut;
  logic clk = 0;
  logic [3:0] bad;
  logic [3:0] q = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) q <= bad;
  initial #40 $finish;
endmodule
";

    let requests = vec![
        json!({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
        json!({"jsonrpc": "2.0", "method": "notifications/initialized"}),
        json!({"jsonrpc": "2.0", "id": 2, "method": "tools/list"}),
        json!({"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {
            "name": "session_open",
            "arguments": {"source": src, "source_name": "mcp_dut.sv"}
        }}),
        json!({"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {
            "name": "sim_run",
            "arguments": {"session_id": "s1", "max_time": 10}
        }}),
        json!({"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {
            "name": "why_x",
            "arguments": {"session_id": "s1", "path": "mcp_dut.q", "time": 10}
        }}),
        json!({"jsonrpc": "2.0", "id": 6, "method": "tools/call", "params": {
            "name": "what_if",
            "arguments": {
                "session_id": "s1",
                "ticks": 10,
                "forces": [{"path": "mcp_dut.bad", "value": "4'd9"}]
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {
            "name": "sim_script",
            "arguments": {
                "session_id": "s1",
                "actions": [
                    {"op": "force", "path": "mcp_dut.bad", "value": "4'd3"},
                    {"op": "run_until", "max_time": 20},
                    {"op": "read", "path": "mcp_dut.q"},
                    {"op": "release", "path": "mcp_dut.bad"}
                ]
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 8, "method": "tools/call", "params": {
            "name": "journal_export",
            "arguments": {"session_id": "s1"}
        }}),
        json!({"jsonrpc": "2.0", "id": 9, "method": "tools/call", "params": {
            "name": "ui_control",
            "arguments": {
                "action": "focus_time",
                "t_start": 0,
                "t_end": 25,
                "cursor_primary": 5
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 10, "method": "tools/call", "params": {
            "name": "ui_control",
            "arguments": {
                "action": "annotate",
                "time": 5,
                "signal_path": "mcp_dut.q",
                "label": "X latched from mcp_dut.bad",
                "severity": "error"
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 11, "method": "tools/call", "params": {
            "name": "ui_propose_decision",
            "arguments": {
                "title": "Uninitialized mcp_dut.bad",
                "summary": "why_x traced X on mcp_dut.q back to mcp_dut.bad at t=5.",
                "options": [
                    {"id": "add_reset", "label": "Add sync reset", "description": "Reset bad to 0"},
                    {"id": "keep_x", "label": "Leave as-is", "description": "Ignore X"}
                ]
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 12, "method": "tools/call", "params": {
            "name": "ui_resolve_decision",
            "arguments": {
                "decision_id": 1,
                "option_id": "add_reset",
                "note": "Proceed with sync reset and re-verify"
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 13, "method": "tools/call", "params": {
            "name": "session_close",
            "arguments": {"session_id": "s1"}
        }}),
    ];

    {
        let stdin = child.stdin.as_mut().unwrap();
        for req in &requests {
            writeln!(stdin, "{req}").unwrap();
        }
    }

    let output = child.wait_with_output().unwrap();
    assert!(
        output.status.success(),
        "mcp stderr: {}",
        String::from_utf8_lossy(&output.stderr)
    );
    let replies: Vec<Value> = String::from_utf8(output.stdout)
        .unwrap()
        .lines()
        .map(|l| serde_json::from_str(l).unwrap())
        .collect();

    // 13 requests with `id` (notification produces no reply).
    assert_eq!(replies.len(), 13);
    // tools/list returns all 24 tools (15 baseline sim/query + 4 UI tools + 5 Evidence Engine tools).
    let tools = replies[1]["result"]["tools"].as_array().unwrap();
    assert_eq!(tools.len(), 24);
    for expected in [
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
        "ui_snapshot",
        "ui_control",
        "ui_propose_decision",
        "ui_resolve_decision",
        "inspect_state",
        "active_driver_cone",
        "find_x_origin",
        "query_wave_window",
        "diff_traces",
    ] {
        assert!(
            tools.iter().any(|t| t["name"] == expected),
            "missing expected MCP tool '{expected}'"
        );
    }
    // session_open returns s1 with svrun.session/1.
    assert_eq!(
        replies[2]["result"]["structuredContent"]["schema"],
        "svrun.session/1"
    );
    assert_eq!(
        replies[2]["result"]["structuredContent"]["session_id"],
        "s1"
    );
    // why_x identifies mcp_dut.bad as root cause.
    let roots = replies[4]["result"]["structuredContent"]["root_causes"]
        .as_array()
        .unwrap();
    assert!(roots.iter().any(|v| v == "mcp_dut.bad"));
    // what_if shows q becoming 4'b1001 under_ai=true and rolled_back=true.
    let wi = &replies[5]["result"]["structuredContent"];
    assert_eq!(wi["schema"], "svrun.what_if/1");
    assert_eq!(wi["under_ai"], true);
    assert_eq!(wi["rolled_back"], true);
    assert!(wi["changed_signals"]
        .as_array()
        .unwrap()
        .iter()
        .any(|d| d["path"] == "mcp_dut.q" && d["after"] == "4'b1001"));
    // sim_script read q == 3 after forcing bad=3 and running to t=20.
    let script = &replies[6]["result"]["structuredContent"];
    assert_eq!(script["schema"], "svrun.script/1");
    assert_eq!(script["results"][2]["dec"], "3");
    assert_eq!(script["status"]["under_ai"], true);
    // journal_export contains recorded actions.
    assert!(
        replies[7]["result"]["structuredContent"]["entries"]
            .as_array()
            .unwrap()
            .len()
            >= 5
    );
    // AI UI control + human decision workflow verified end-to-end.
    assert_eq!(
        replies[8]["result"]["structuredContent"]["viewport"]["cursor_primary"],
        5
    );
    assert_eq!(
        replies[9]["result"]["structuredContent"]["annotations"][0]["severity"],
        "error"
    );
    assert_eq!(
        replies[10]["result"]["structuredContent"]["decisions"][0]["status"]["state"],
        "pending"
    );
    assert_eq!(
        replies[11]["result"]["structuredContent"]["decisions"][0]["status"]["state"],
        "resolved"
    );
    assert_eq!(
        replies[11]["result"]["structuredContent"]["decisions"][0]["status"]["option_id"],
        "add_reset"
    );
    assert_eq!(replies[12]["result"]["structuredContent"]["closed"], true);
}
