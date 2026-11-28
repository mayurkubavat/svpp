//! End-to-end `apps/svrun-ai` (`triage_divergence_with_ui`, `cluster_triage_cases`),
//! `UiBridge` focus, `svrun-sc` CLI, and `svrun cosim` delegation integration tests.

#![forbid(unsafe_code)]
#![allow(clippy::unwrap_used, clippy::expect_used, clippy::panic)]

use std::path::PathBuf;
use std::process::Command;

fn fixture_path(rel: &str) -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("tests/fixtures")
        .join(rel)
}

fn ensure_svrun_binary(_sc_bin: &str) -> PathBuf {
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../..");
    let status = Command::new("cargo")
        .current_dir(&root)
        .args(["build", "-p", "svrun", "--bin", "svrun"])
        .status()
        .unwrap();
    assert!(status.success(), "cargo build -p svrun failed");
    let target_bin =
        root.join("target/debug")
            .join(if cfg!(windows) { "svrun.exe" } else { "svrun" });
    assert!(
        target_bin.is_file(),
        "missing svrun binary at {}",
        target_bin.display()
    );
    target_bin
}

#[test]
fn test_svrun_sc_cli_help_and_usage_errors() {
    let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");

    let help_out = Command::new(sc_bin).arg("--help").output().unwrap();
    assert!(help_out.status.success());
    let stdout = String::from_utf8_lossy(&help_out.stdout);
    assert!(stdout.contains("svrun-sc"));
    assert!(stdout.contains("--sc-module"));
    assert!(stdout.contains("--compare"));

    let bad_out = Command::new(sc_bin)
        .args(["--json", "--unknown-flag"])
        .output()
        .unwrap();
    assert_eq!(bad_out.status.code(), Some(2));
    let err_json: serde_json::Value = serde_json::from_slice(&bad_out.stdout).unwrap();
    assert_eq!(err_json["schema"], "svrun.error/1");
    assert_eq!(err_json["exit_code"], 2);
}

#[cfg(not(svrun_has_systemc))]
#[test]
fn test_svrun_sc_cli_and_cosim_delegation_stub_exit_4() {
    let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
    let svrun_bin = ensure_svrun_binary(sc_bin);

    let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
    let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");

    let out = Command::new(sc_bin)
        .args([
            "--sc-module",
            "CombAluRef",
            "--json",
            dut.to_str().unwrap(),
            tb.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    assert_eq!(out.status.code(), Some(4));
    let err_json: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(err_json["schema"], "svrun.error/1");
    assert_eq!(err_json["code"], "E_SC_UNSUPPORTED");
    assert_eq!(err_json["exit_code"], 4);

    let delegated = Command::new(&svrun_bin)
        .env("SVRUN_COSIM_BIN", sc_bin)
        .args([
            "cosim",
            "--sc-module",
            "CombAluRef",
            "--json",
            dut.to_str().unwrap(),
            tb.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    assert_eq!(delegated.status.code(), Some(4));
    let del_json: serde_json::Value = serde_json::from_slice(&delegated.stdout).unwrap();
    assert_eq!(del_json["code"], "E_SC_UNSUPPORTED");
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::io::{Read, Write};
    use std::net::{SocketAddr, TcpListener, TcpStream};
    use std::process::Command;
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::{Arc, Mutex, PoisonError};
    use std::thread;
    use std::time::Duration;

    use serde_json::{json, Value};
    use svrun::{AnnotationSeverity, HeadlessUiBridge, SimOptions, UiBridge};
    use svrun_ai::{
        cluster_triage_cases, triage_divergence_with_ui, AiCompanion, AiConfig, DivergenceClass,
        HttpTimeouts, TriageCaseInput, TriageRequest,
    };
    use svrun_sc::{run_lockstep, BindingDirection, LockstepConfig, PortBindingSpec, ScPortType};
    use svrun_wavedb::{EvidencePayload, PortMapping, TraceMapping};

    use super::{ensure_svrun_binary, fixture_path};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    #[derive(Clone, Debug)]
    struct CapturedReq {
        method: String,
        target: String,
        body: String,
    }

    struct MockOllamaServer {
        addr: SocketAddr,
        captured: Arc<Mutex<Vec<CapturedReq>>>,
        shutdown: Arc<AtomicBool>,
        handle: Option<thread::JoinHandle<()>>,
    }

    impl MockOllamaServer {
        fn start<F>(handler: F) -> Self
        where
            F: Fn(usize, &CapturedReq) -> String + Send + Sync + 'static,
        {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let addr = listener.local_addr().unwrap();
            let captured = Arc::new(Mutex::new(Vec::new()));
            let captured_clone = Arc::clone(&captured);
            let shutdown = Arc::new(AtomicBool::new(false));
            let shutdown_clone = Arc::clone(&shutdown);
            let handler = Arc::new(handler);

            let handle = thread::spawn(move || {
                let mut idx = 0usize;
                while !shutdown_clone.load(Ordering::SeqCst) {
                    let Ok((mut stream, _)) = listener.accept() else {
                        break;
                    };
                    if shutdown_clone.load(Ordering::SeqCst) {
                        break;
                    }
                    let req = read_http_req(&mut stream);
                    captured_clone.lock().unwrap().push(req.clone());
                    let body = handler(idx, &req);
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = stream.write_all(resp.as_bytes());
                    let _ = stream.flush();
                    idx += 1;
                }
            });

            Self {
                addr,
                captured,
                shutdown,
                handle: Some(handle),
            }
        }

        fn url(&self) -> String {
            format!("http://{}", self.addr)
        }

        fn captured(&self) -> Vec<CapturedReq> {
            self.captured.lock().unwrap().clone()
        }
    }

    impl Drop for MockOllamaServer {
        fn drop(&mut self) {
            self.shutdown.store(true, Ordering::SeqCst);
            let _ = TcpStream::connect_timeout(&self.addr, Duration::from_millis(100));
            if let Some(h) = self.handle.take() {
                let _ = h.join();
            }
        }
    }

    fn read_http_req(stream: &mut TcpStream) -> CapturedReq {
        let mut raw = Vec::new();
        let mut buf = [0u8; 4096];
        let header_end = loop {
            if let Some(pos) = raw.windows(4).position(|w| w == b"\r\n\r\n") {
                break pos;
            }
            let n = stream.read(&mut buf).unwrap();
            if n == 0 {
                break raw.len();
            }
            raw.extend_from_slice(&buf[..n]);
        };
        let header_str = String::from_utf8_lossy(&raw[..header_end]);
        let mut lines = header_str.lines();
        let req_line = lines.next().unwrap_or("");
        let mut parts = req_line.split_whitespace();
        let method = parts.next().unwrap_or("GET").to_string();
        let target = parts.next().unwrap_or("/").to_string();
        let content_len = lines
            .find_map(|l| {
                let (k, v) = l.split_once(':')?;
                if k.trim().eq_ignore_ascii_case("content-length") {
                    v.trim().parse::<usize>().ok()
                } else {
                    None
                }
            })
            .unwrap_or(0);
        let body_start = (header_end + 4).min(raw.len());
        while raw.len() < body_start + content_len {
            let n = stream.read(&mut buf).unwrap();
            if n == 0 {
                break;
            }
            raw.extend_from_slice(&buf[..n]);
        }
        let body =
            String::from_utf8_lossy(&raw[body_start..raw.len().min(body_start + content_len)])
                .into_owned();
        CapturedReq {
            method,
            target,
            body,
        }
    }

    fn bind_in(sv_path: &str, sc_port: &str, port_type: ScPortType) -> PortBindingSpec {
        PortBindingSpec {
            sv_path: sv_path.to_string(),
            sc_port: sc_port.to_string(),
            direction: BindingDirection::SvToSc,
            port_type,
        }
    }

    fn cmp(ref_signal: &str, dut_signal: &str, is_two_state_ref: bool) -> PortMapping {
        PortMapping {
            ref_signal: ref_signal.to_string(),
            dut_signal: dut_signal.to_string(),
            is_two_state_ref,
            ignore_x_on_ref: false,
        }
    }

    #[test]
    fn test_end_to_end_svrun_ai_triage_ui_and_clustering() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);

        // Case 1: comb_alu bug (T_div = 55)
        let mut comb_opts = SimOptions::default().with_top("tb_comb_alu");
        comb_opts.max_time = 1_000;
        comb_opts = comb_opts
            .with_file(fixture_path("comb_alu/rtl/comb_alu_dut_bug.sv"))
            .with_file(fixture_path("comb_alu/tb/tb_comb_alu.sv"));
        let comb_cfg = LockstepConfig {
            sim_options: comb_opts,
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("tb_comb_alu.a", "a", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.b", "b", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![
                cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true),
                cmp("comb_alu_ref.zero", "tb_comb_alu.u_dut.zero", true),
            ],
            clock_signal: Some("tb_comb_alu.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };
        let comb_res = run_lockstep(&comb_cfg).unwrap();
        let EvidencePayload::DiffTraces(comb_diff) = &comb_res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        let comb_loc = comb_diff.local_causal_cone[0].loc.clone().unwrap();

        // Case 2: wide_crypto_crc bug (T_div = 15)
        let mut wide_opts = SimOptions::default().with_top("tb_wide_crypto_crc");
        wide_opts.max_time = 2_000;
        wide_opts = wide_opts
            .with_file(fixture_path("wide_crypto_delta/rtl/wide_crypto_crc_bug.sv"))
            .with_file(fixture_path("wide_crypto_delta/tb/tb_wide_crypto_crc.sv"));
        let wide_cfg = LockstepConfig {
            sim_options: wide_opts,
            sc_module_type: "WideCryptoCrcRef".to_string(),
            sc_instance_name: "wide_crypto_crc_ref".to_string(),
            bindings: vec![
                bind_in("tb_wide_crypto_crc.clk", "clk", ScPortType::Bool),
                bind_in("tb_wide_crypto_crc.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_wide_crypto_crc.valid_in", "valid_in", ScPortType::Bool),
                bind_in(
                    "tb_wide_crypto_crc.data_in",
                    "data_in",
                    ScPortType::ScLv(128),
                ),
                bind_in("tb_wide_crypto_crc.key_in", "key_in", ScPortType::ScBv(128)),
            ],
            comparisons: vec![cmp(
                "wide_crypto_crc_ref.digest_out",
                "tb_wide_crypto_crc.u_dut.digest_out",
                false,
            )],
            clock_signal: Some("tb_wide_crypto_crc.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };
        let wide_res = run_lockstep(&wide_cfg).unwrap();
        let EvidencePayload::DiffTraces(wide_diff) = &wide_res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        let wide_loc = wide_diff.local_causal_cone[0].loc.clone().unwrap();

        let comb_loc_srv = comb_loc.clone();
        let wide_loc_srv = wide_loc.clone();
        let server = MockOllamaServer::start(move |_idx, req| {
            if req.method == "GET" && req.target == "/api/tags" {
                return json!({
                    "models": [
                        {"name": "gemma3:latest"},
                        {"name": "qwen2.5-coder:7b"}
                    ]
                })
                .to_string();
            }
            let body_val: Value = serde_json::from_str(&req.body).unwrap_or(Value::Null);
            let is_cluster = req.body.contains("cluster_key=");
            let is_wide = req.body.contains("wide_crypto_crc");
            let inner = if is_cluster {
                let (sig, loc) = if is_wide {
                    ("tb_wide_crypto_crc.u_dut.digest_out", wide_loc_srv.as_str())
                } else {
                    ("tb_comb_alu.u_dut.y", comb_loc_srv.as_str())
                };
                json!({
                    "brief": format!("Cluster fails at {sig} ({loc})."),
                    "cited_locs": [loc],
                    "cited_signals": [sig]
                })
            } else if is_wide {
                json!({
                    "classification": "rtl_bug",
                    "summary": format!("XOR MSB flip on tb_wide_crypto_crc.u_dut.digest_out at {}", wide_loc_srv),
                    "recommended_action": "Remove 32'h8000_0000 mask in wide_crypto_crc_bug.sv.",
                    "cited_locs": [wide_loc_srv.as_str()],
                    "cited_signals": ["tb_wide_crypto_crc.u_dut.digest_out"]
                })
            } else {
                json!({
                    "classification": "rtl_bug",
                    "summary": format!("XOR opcode mismatch on tb_comb_alu.u_dut.y at {}", comb_loc_srv),
                    "recommended_action": "Remove spurious ^ 1 on op == 3'd4 in comb_alu_dut_bug.sv.",
                    "cited_locs": [comb_loc_srv.as_str()],
                    "cited_signals": ["tb_comb_alu.u_dut.y"]
                })
            };
            let _ = body_val;
            json!({
                "model": "qwen2.5-coder:7b",
                "message": { "role": "assistant", "content": inner.to_string() },
                "done": true
            })
            .to_string()
        });

        let ai_cfg = AiConfig {
            ollama_url: server.url(),
            fast_model: Some("gemma3:latest".to_string()),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            allow_fallback: false,
            max_tokens: 1_800,
            timeouts: HttpTimeouts::default(),
        };
        let companion = AiCompanion::from_config(ai_cfg).unwrap();

        let mut ui = HeadlessUiBridge::new(Some("cosim_triage".to_string()));
        let comb_triage = triage_divergence_with_ui(
            &companion,
            &comb_res.ref_wavedb,
            &comb_res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: comb_cfg.comparisons.clone(),
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: comb_cfg.clock_signal.clone(),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui,
        )
        .unwrap();

        assert!(!comb_triage.equivalent);
        assert_eq!(comb_triage.t_div, Some(55));
        assert_eq!(comb_triage.classification, DivergenceClass::RtlBug);
        assert_ne!(comb_triage.citations.verified, [] as [String; 0]);
        assert_eq!(comb_triage.citations.unverified, [] as [String; 0]);

        // Verify UiBridge synchronized to [T_div - 20, T_div + 20] = [35, 75], cone, and error annotation
        let ui_state = ui.snapshot();
        assert_eq!(ui_state.viewport.cursor_primary, Some(55));
        assert_eq!(ui_state.viewport.t_start, 35);
        assert_eq!(ui_state.viewport.t_end, 75);
        assert!(ui_state
            .highlighted_cone
            .iter()
            .any(|s| s == "tb_comb_alu.u_dut.y"));
        assert!(ui_state
            .annotations
            .iter()
            .any(|a| a.severity == AnnotationSeverity::Error));

        let mut ui_wide = HeadlessUiBridge::new(None);
        let wide_triage = triage_divergence_with_ui(
            &companion,
            &wide_res.ref_wavedb,
            &wide_res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: wide_cfg.comparisons.clone(),
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: wide_cfg.clock_signal.clone(),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui_wide,
        )
        .unwrap();
        assert_eq!(wide_triage.t_div, Some(15));

        let clusters = cluster_triage_cases(
            &companion,
            &[
                TriageCaseInput {
                    case_id: "seed_001".to_string(),
                    triage: comb_triage.clone(),
                },
                TriageCaseInput {
                    case_id: "seed_002".to_string(),
                    triage: comb_triage,
                },
                TriageCaseInput {
                    case_id: "seed_003".to_string(),
                    triage: wide_triage,
                },
            ],
        )
        .unwrap();
        assert_eq!(clusters.len(), 2);
        assert!(clusters.iter().any(|c| c.count == 2));
        assert!(clusters.iter().any(|c| c.count == 1));
        assert!(server.captured().iter().any(|r| r.target == "/api/chat"));
    }

    #[test]
    fn test_svrun_sc_cli_and_svrun_cosim_delegation_active() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let svrun_bin = ensure_svrun_binary(sc_bin);

        let dut_bug = fixture_path("comb_alu/rtl/comb_alu_dut_bug.sv");
        let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");

        let cli_args = [
            "--sc-module",
            "CombAluRef",
            "--sc-instance",
            "comb_alu_ref",
            "--top",
            "tb_comb_alu",
            "--port",
            "tb_comb_alu.a=a:sv2sc:sc_uint<32>",
            "--port",
            "tb_comb_alu.b=b:sv2sc:sc_uint<32>",
            "--port",
            "tb_comb_alu.op=op:sv2sc:sc_uint<3>",
            "--compare",
            "comb_alu_ref.y=tb_comb_alu.u_dut.y:2state",
            "--compare",
            "comb_alu_ref.zero=tb_comb_alu.u_dut.zero:2state",
            "--clock",
            "tb_comb_alu.clk",
            "--stop-on-divergence",
            "--json",
            dut_bug.to_str().unwrap(),
            tb.to_str().unwrap(),
        ];

        let out = Command::new(sc_bin).args(cli_args).output().unwrap();
        assert!(
            out.status.success(),
            "svrun-sc stderr: {}",
            String::from_utf8_lossy(&out.stderr)
        );
        let pkt: Value = serde_json::from_slice(&out.stdout).unwrap();
        assert_eq!(pkt["schema"], "svrun.evidence/1");
        assert_eq!(pkt["kind"], "diff_traces");
        assert_eq!(pkt["payload"]["equivalent"], false);
        assert_eq!(pkt["payload"]["t_div"], 55);

        let delegated = Command::new(&svrun_bin)
            .env("SVRUN_COSIM_BIN", sc_bin)
            .arg("cosim")
            .args(cli_args)
            .output()
            .unwrap();
        assert!(
            delegated.status.success(),
            "svrun cosim stderr: {}",
            String::from_utf8_lossy(&delegated.stderr)
        );
        let del_pkt: Value = serde_json::from_slice(&delegated.stdout).unwrap();
        assert_eq!(del_pkt["schema"], "svrun.evidence/1");
        assert_eq!(del_pkt["payload"]["equivalent"], false);
        assert_eq!(del_pkt["payload"]["t_div"], 55);
    }
}
