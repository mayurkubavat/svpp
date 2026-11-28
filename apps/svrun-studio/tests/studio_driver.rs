//! Integration tests for `svrun-studio` live demos, `UiBridge` sync, and `--driver` HTTP control.

#![allow(clippy::unwrap_used, clippy::expect_used)]

use std::io::{Read, Write};
use std::net::TcpStream;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use serde_json::{json, Value};
use svrun::{DecisionStatus, UiBridge};
use svrun_studio::{DemoKind, DriverServer, StudioController};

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
fn all_builtin_demos_load_and_x_origin_demo_populates_decision_card() {
    for demo in DemoKind::ALL {
        let ctrl = StudioController::from_demo(demo, "http://localhost:11434".to_string())
            .expect("demo simulates cleanly");
        assert!(ctrl.workspace.db.signal_count() >= 4);
        assert!(ctrl.workspace.db.end_time() > 0);
        let ui = ctrl.snapshot();
        assert_ne!(ui.watched_signals.len(), 0);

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
    let repaints = Arc::new(AtomicUsize::new(0));
    let shared = Arc::new(Mutex::new(ctrl));
    {
        let repaints_clone = Arc::clone(&repaints);
        shared.lock().unwrap().set_repaint_hook(Arc::new(move || {
            repaints_clone.fetch_add(1, Ordering::Relaxed);
        }));
    }

    let mut srv = DriverServer::start(0, Arc::clone(&shared)).expect("start driver server");
    let addr = srv.addr();

    let (code, health) = http_request(addr, "GET", "/health", None);
    assert_eq!(code, 200);
    assert_eq!(health["status"], "ok");
    assert_eq!(health["app"], "svrun-studio");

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
    assert!(repaints.load(Ordering::Relaxed) >= 1);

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

    srv.stop();
}
