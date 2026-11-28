//! Integration tests for `svrun-studio` live demos, 4-state waveform extraction,
//! `UiBridge` sync, `diff_traces`, and `--driver` HTTP control.

#![allow(clippy::unwrap_used, clippy::expect_used)]

use std::io::{Read, Write};
use std::net::TcpStream;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use serde_json::{json, Value};
use svrun::ui::{DecisionOption, FileMailboxUiBridge, UiCommand};
use svrun::{DecisionStatus, UiBridge};
use svrun_studio::{
    build_workspace_summary, extract_waveform_window, DemoKind, DriverServer, MailboxBridge,
    StudioController, WhatIfForceInput,
};

fn http_request(
    addr: std::net::SocketAddr,
    method: &str,
    path: &str,
    body: Option<&str>,
) -> (u16, Value) {
    let mut stream = TcpStream::connect_timeout(&addr, Duration::from_secs(2))
        .expect("connect to studio driver");
    let _ = stream.set_read_timeout(Some(Duration::from_secs(3)));
    let payload = body.unwrap_or("");
    let req = format!(
        "{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{payload}",
        payload.len()
    );
    stream.write_all(req.as_bytes()).expect("write request");
    let mut raw = String::new();
    stream.read_to_string(&mut raw).expect("read response");
    let (head, body_str) = raw.split_once("\r\n\r\n").expect("valid HTTP response");
    let status = head
        .lines()
        .next()
        .and_then(|l| l.split_whitespace().nth(1))
        .and_then(|s| s.parse::<u16>().ok())
        .expect("status code");
    let json_val: Value = serde_json::from_str(body_str).expect("JSON response body");
    (status, json_val)
}

#[test]
fn all_builtin_demos_load_and_extract_4state_waveforms() {
    for demo in DemoKind::ALL {
        let ctrl = StudioController::from_demo(demo, "http://localhost:11434".to_string())
            .expect("demo simulates cleanly");
        assert!(ctrl.workspace.db.signal_count() >= 4);
        assert!(ctrl.workspace.db.end_time() > 0);
        let ui = ctrl.snapshot();
        assert_ne!(ui.watched_signals.len(), 0);

        let summary = build_workspace_summary(&ctrl);
        assert_eq!(summary.demo_key.as_deref(), Some(demo.key()));
        assert_ne!(summary.scopes.len(), 0);

        let wave = extract_waveform_window(&ctrl, None, None, None);
        assert_ne!(wave.rows.len(), 0);
        for row in &wave.rows {
            assert_ne!(row.segments.len(), 0);
        }

        if demo == DemoKind::XOriginPipeline {
            assert_ne!(
                ui.decisions.len(),
                0,
                "X-origin demo should present an initial HITL decision card"
            );
            assert!(matches!(ui.decisions[0].status, DecisionStatus::Pending));
            assert_ne!(
                ui.annotations.len(),
                0,
                "X-origin demo should pin an error annotation on the timeline"
            );
            assert!(
                ctrl.focused_source.is_some(),
                "X-origin demo should resolve file:line RTL source span"
            );
            let data_out = wave
                .rows
                .iter()
                .find(|r| r.path == "x_origin_pipe.data_out")
                .expect("data_out row");
            assert!(
                data_out.segments.iter().any(|s| s.has_x),
                "data_out must expose X segments in waveform window"
            );
        }

        if demo == DemoKind::TristateBus {
            let bus = wave
                .rows
                .iter()
                .find(|r| r.path == "tristate_bus.bus")
                .expect("bus row");
            assert!(
                bus.segments.iter().any(|s| s.has_z),
                "tristate bus must expose Z segments in waveform window"
            );
        }
    }
}

#[test]
fn live_driver_http_endpoint_drives_ui_and_evidence_seams() {
    let ctrl = StudioController::from_demo(
        DemoKind::XOriginPipeline,
        "http://localhost:11434".to_string(),
    )
    .expect("load demo");
    let state_events = Arc::new(AtomicUsize::new(0));
    let shared = Arc::new(Mutex::new(ctrl));
    {
        let events_clone = Arc::clone(&state_events);
        shared.lock().unwrap().set_state_hook(Arc::new(move |_st| {
            events_clone.fetch_add(1, Ordering::Relaxed);
        }));
    }

    let mut srv = DriverServer::start(0, Arc::clone(&shared)).expect("start driver server");
    let addr = srv.addr();

    let (code, health) = http_request(addr, "GET", "/health", None);
    assert_eq!(code, 200);
    assert_eq!(health["status"], "ok");
    assert_eq!(health["app"], "svrun-studio");

    let (code, ws) = http_request(addr, "GET", "/workspace", None);
    assert_eq!(code, 200);
    assert_eq!(ws["demo_key"], "x-origin");

    let (code, state0) = http_request(addr, "GET", "/ui/state", None);
    assert_eq!(code, 200);
    assert_eq!(state0["schema"], "svrun.ui_state/1");
    let rev0 = state0["revision"].as_u64().unwrap();

    let cmd = json!({
        "action": "focus_time",
        "t_start": 10,
        "t_end": 80,
        "cursor_primary": 35,
        "cursor_secondary": 25
    })
    .to_string();
    let (code, state1) = http_request(addr, "POST", "/ui/command", Some(&cmd));
    assert_eq!(code, 200);
    assert_eq!(state1["viewport"]["t_start"], 10);
    assert_eq!(state1["viewport"]["t_end"], 80);
    assert_eq!(state1["viewport"]["cursor_primary"], 35);
    assert!(state1["revision"].as_u64().unwrap() > rev0);
    assert!(state_events.load(Ordering::Relaxed) >= 1);

    let x_req = json!({
        "signal": "x_origin_pipe.data_out",
        "time": 35,
        "sync_ui": true
    })
    .to_string();
    let (code, x_pkt) = http_request(addr, "POST", "/evidence/x-origin", Some(&x_req));
    assert_eq!(code, 200);
    assert_eq!(x_pkt["schema"], "svrun.evidence/1");
    assert_eq!(x_pkt["kind"], "find_x_origin");
    assert_eq!(x_pkt["payload"]["found"], true);

    let cone_req = json!({
        "signal": "x_origin_pipe.data_out",
        "time": 35,
        "max_depth": 4,
        "sync_ui": true
    })
    .to_string();
    let (code, cone_pkt) = http_request(addr, "POST", "/evidence/cone", Some(&cone_req));
    assert_eq!(code, 200);
    assert_eq!(cone_pkt["schema"], "svrun.evidence/1");
    assert_eq!(cone_pkt["kind"], "active_driver_cone");

    let win_req = json!({
        "signals": ["x_origin_pipe.data_out", "x_origin_pipe.stage1_q"],
        "t_start": 0,
        "t_end": 100,
        "sync_ui": false
    })
    .to_string();
    let (code, win_pkt) = http_request(addr, "POST", "/evidence/window", Some(&win_req));
    assert_eq!(code, 200);
    assert_eq!(win_pkt["schema"], "svrun.evidence/1");
    assert_eq!(win_pkt["kind"], "query_wave_window");

    // Verify /sim/control and /sim/what-if driver endpoints.
    let (code, reset_ws) = http_request(
        addr,
        "POST",
        "/sim/control",
        Some(&json!({"action": "reset"}).to_string()),
    );
    assert_eq!(code, 200);
    assert_eq!(reset_ws["sim_control"]["time"], 0);
    assert_eq!(reset_ws["sim_control"]["finished"], false);

    let (code, run_ws) = http_request(
        addr,
        "POST",
        "/sim/control",
        Some(&json!({"action": "run_ticks", "ticks": 15}).to_string()),
    );
    assert_eq!(code, 200);
    assert!(run_ws["sim_control"]["time"].as_u64().unwrap() >= 15);

    let (code, wi) = http_request(
        addr,
        "POST",
        "/sim/what-if",
        Some(
            &json!({
                "forces": [{"path": "x_origin_pipe.stage1_q", "value": "8'h00"}],
                "ticks": 25
            })
            .to_string(),
        ),
    );
    assert_eq!(code, 200);
    assert_eq!(wi["rolled_back"], true);
    assert_eq!(wi["under_ai"], true);
    assert_ne!(wi["changed_signals"].as_array().unwrap().len(), 0);

    srv.stop();
}

#[test]
fn live_mailbox_bridge_bidirectional_mcp_and_hitl_decision_sync() {
    let dir = std::env::temp_dir().join(format!(
        "svrun_studio_mailbox_e2e_{}_{}",
        std::process::id(),
        svrun::ui::unix_epoch_ms()
    ));
    let ctrl = StudioController::from_demo(
        DemoKind::XOriginPipeline,
        "http://localhost:11434".to_string(),
    )
    .expect("load demo");
    let ui_events = Arc::new(AtomicUsize::new(0));
    let shared = Arc::new(Mutex::new(ctrl));
    {
        let ev = Arc::clone(&ui_events);
        shared.lock().unwrap().set_state_hook(Arc::new(move |_st| {
            ev.fetch_add(1, Ordering::Relaxed);
        }));
    }

    let mut studio_bridge =
        MailboxBridge::start(&dir, Arc::clone(&shared)).expect("start MailboxBridge");
    let mut mcp_bridge =
        FileMailboxUiBridge::new(&dir).with_ack_timeout(Duration::from_millis(2000));

    assert!(mcp_bridge.is_studio_live());
    let snap0 = mcp_bridge.snapshot();
    assert_eq!(snap0.session_id.as_deref(), Some("studio-live"));
    let rev0 = snap0.revision;

    // External MCP agent applies FocusTime + ProposeDecision via atomic inbox/outbox.
    let snap1 = mcp_bridge.apply(UiCommand::FocusTime {
        t_start: 5,
        t_end: 75,
        cursor_primary: 35.into(),
        cursor_secondary: 25.into(),
    });
    assert!(snap1.revision > rev0);
    assert_eq!(snap1.viewport.t_start, 5);
    assert_eq!(snap1.viewport.t_end, 75);

    let snap2 = mcp_bridge.apply(UiCommand::ProposeDecision {
        title: "MCP: Reset stage1_q".to_string(),
        summary: "Clear stage1_q during !rst_n".to_string(),
        options: vec![
            DecisionOption {
                id: "approve".to_string(),
                label: "Approve Fix".to_string(),
                description: "Reset stage1_q <= 8'h00".to_string(),
            },
            DecisionOption {
                id: "defer".to_string(),
                label: "Defer".to_string(),
                description: "Keep investigating".to_string(),
            },
        ],
    });
    let mcp_dec = snap2
        .decisions
        .iter()
        .find(|d| d.title == "MCP: Reset stage1_q")
        .expect("MCP decision present in Studio");
    assert!(matches!(mcp_dec.status, DecisionStatus::Pending));

    // Verify StudioController tracked the MCP origin, logged console entry, and fired Tauri hook.
    {
        let guard = shared.lock().unwrap();
        let ws = build_workspace_summary(&guard);
        assert!(ws.mcp_bridge.enabled);
        assert_eq!(ws.mcp_bridge.commands_processed, 2);
        assert!(ws.mcp_decision_ids.contains(&mcp_dec.id));
        assert!(ws.console.iter().any(|e| e.source == "mcp"));
    }
    assert!(ui_events.load(Ordering::Relaxed) >= 2);

    // Human clicks "Approve Fix" + note directly on StudioController -> ui_state.json updates immediately!
    let dec_id = mcp_dec.id;
    let _ = shared.lock().unwrap().apply(UiCommand::ResolveDecision {
        decision_id: dec_id,
        option_id: "approve".to_string(),
        note: Some("Ship the reset fix".to_string()),
    });

    let live_after_click = mcp_bridge.snapshot();
    let resolved = live_after_click
        .decisions
        .iter()
        .find(|d| d.id == dec_id)
        .expect("resolved decision");
    assert_eq!(
        resolved.status,
        DecisionStatus::Resolved {
            option_id: "approve".to_string(),
            note: Some("Ship the reset fix".to_string()),
        }
    );

    studio_bridge.stop();
    assert!(!mcp_bridge.is_studio_live());
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn live_sim_transport_stepping_and_zero_side_effect_what_if() {
    let mut ctrl = StudioController::from_demo(
        DemoKind::XOriginPipeline,
        "http://localhost:11434".to_string(),
    )
    .expect("load demo");

    // Initially finished at t=132; what_if still works via scratch probe at C1/explicit time.
    let initial_st = ctrl.sim_control_status();
    assert!(initial_st.available);
    assert!(initial_st.finished);
    let scratch_wi = ctrl
        .run_what_if(
            &[WhatIfForceInput {
                path: "x_origin_pipe.stage1_q".to_string(),
                value: "8'h00".to_string(),
            }],
            25,
            Some(15),
        )
        .expect("scratch what_if probe");
    assert!(scratch_wi.rolled_back);
    assert!(scratch_wi.under_ai);
    assert_eq!(scratch_wi.used_probe_time, Some(15));
    assert!(
        scratch_wi
            .changed_signals
            .iter()
            .any(|d| d.path == "x_origin_pipe.data_out" && !d.after_has_x),
        "forcing stage1_q=8'h00 at t=15 must clear X on data_out within +25t"
    );

    // Reset live simulator to t=0, then step delta -> step time -> run +20t -> live what_if -> run to end.
    ctrl.sim_reset().expect("reset sim");
    assert_eq!(ctrl.sim_control_status().time, 0);
    assert!(!ctrl.sim_control_status().finished);

    let _ = ctrl.sim_step_delta().expect("step delta");
    assert!(ctrl.sim_control_status().delta_count >= 1);

    let _ = ctrl.sim_step_time().expect("step time");
    let t_after_step = ctrl.sim_control_status().time;
    assert!(t_after_step > 0);

    let _ = ctrl.sim_run_ticks(15).expect("run +15t");
    let t_mid = ctrl.sim_control_status().time;
    assert!(t_mid >= t_after_step);
    assert!(!ctrl.sim_control_status().under_ai);

    // Live zero-side-effect what_if directly on active simulator rolls back time & under_ai cleanly.
    let live_wi = ctrl
        .run_what_if(
            &[WhatIfForceInput {
                path: "x_origin_pipe.stage1_q".to_string(),
                value: "8'h00".to_string(),
            }],
            25,
            None,
        )
        .expect("live what_if");
    assert!(live_wi.rolled_back);
    assert_eq!(live_wi.used_probe_time, None);
    assert_eq!(ctrl.sim_control_status().time, t_mid);
    assert!(!ctrl.sim_control_status().under_ai);
    assert_eq!(ctrl.sim_control_status().forced_count, 0);

    let _ = ctrl.sim_run_to_end().expect("run to end");
    assert!(ctrl.sim_control_status().finished);
    assert!(ctrl.workspace.db.end_time() >= 100);
}
