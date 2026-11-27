//! Opaque-box E2E tests (`Tier 1..4`) for `svrun-ai` local Ollama companion workflows,
//! `MockOllamaServer`, CLI subcommands (`diagnose`, `query`, `ui-focus`, `triage`),
//! `UiBridge` synchronization, prompt boundedness, and scalar-vs-parallel determinism.

#![allow(clippy::unwrap_used, clippy::expect_used, clippy::panic)]

use std::collections::VecDeque;
use std::fmt::Write as _;
use std::io::{Read, Write};
use std::net::{SocketAddr, TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use serde_json::{json, Value};
use svrun::{exit_code, BackendKind, ExecutionConfig, HeadlessUiBridge, SimOptions, Simulator};
use svrun_ai::{
    cluster_triage_cases, diagnose, diagnose_with_ui, load_wavedb, nl_query_wavedb,
    nl_query_wavedb_with_ui, populate_ui_from_nl, triage_divergence, triage_divergence_with_ui,
    AiCompanion, AiConfig, AiError, BoundedPrompt, ChatMessage, ChatRequest, DiagnoseRequest,
    DiagnoseSource, DivergenceClass, GenerateRequest, HttpTimeouts, NlQueryRequest, OllamaClient,
    SourceSpec, TriageCaseInput, TriageRequest, UiFocusRequest, MAX_EVIDENCE_TOKENS,
    MAX_PROMPT_BYTES, MAX_USER_QUERY_BYTES,
};
use svrun_wavedb::{EvidencePayload, PortMapping, TraceMapping, WaveDb, EVIDENCE_SCHEMA_V1};

static TEMP_SEQ: AtomicUsize = AtomicUsize::new(0);

struct TempWorkspace {
    root: PathBuf,
}

impl TempWorkspace {
    fn new(tag: &str) -> Self {
        let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
        let pid = std::process::id();
        let root = std::env::temp_dir().join(format!("svrun_v03_ai_e2e_{tag}_{pid}_{seq}"));
        std::fs::create_dir_all(&root).expect("create TempWorkspace root");
        Self { root }
    }

    fn write_file(&self, rel: &str, content: &str) -> PathBuf {
        let path = self.root.join(rel);
        if let Some(parent) = path.parent() {
            std::fs::create_dir_all(parent).expect("create parent dirs");
        }
        std::fs::write(&path, content).expect("write workspace file");
        path
    }

    fn path(&self, rel: &str) -> PathBuf {
        self.root.join(rel)
    }
}

impl Drop for TempWorkspace {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.root);
    }
}

#[derive(Clone, Debug)]
enum MockResponse {
    JsonOk {
        body: String,
    },
    NdjsonOk {
        chunks: Vec<String>,
    },
    HttpError {
        status: u16,
        reason: &'static str,
        body: String,
    },
    TruncatedBody {
        partial: String,
    },
    MalformedJson {
        raw: String,
    },
    DropConnection,
}

#[derive(Clone, Debug)]
struct RecordedHttpRequest {
    method: String,
    path: String,
    body: String,
}

struct MockOllamaServer {
    addr: SocketAddr,
    requests: Arc<Mutex<Vec<RecordedHttpRequest>>>,
    shutdown: Arc<AtomicBool>,
    handle: Option<thread::JoinHandle<()>>,
}

impl MockOllamaServer {
    fn start<F>(handler: F) -> Self
    where
        F: Fn(&RecordedHttpRequest, usize) -> MockResponse + Send + Sync + 'static,
    {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind MockOllamaServer");
        let addr = listener.local_addr().expect("mock local_addr");
        let requests = Arc::new(Mutex::new(Vec::new()));
        let requests_bg = Arc::clone(&requests);
        let shutdown = Arc::new(AtomicBool::new(false));
        let shutdown_bg = Arc::clone(&shutdown);
        let handler = Arc::new(handler);

        let handle = thread::spawn(move || {
            let mut inference_idx = 0usize;
            while !shutdown_bg.load(Ordering::SeqCst) {
                let Ok((mut stream, _)) = listener.accept() else {
                    break;
                };
                if shutdown_bg.load(Ordering::SeqCst) {
                    break;
                }
                let req = read_http_request(&mut stream);
                requests_bg.lock().expect("lock requests").push(req.clone());
                let cur_idx = if req.path.ends_with("/api/tags") {
                    0
                } else {
                    let idx = inference_idx;
                    inference_idx += 1;
                    idx
                };
                let resp = handler(&req, cur_idx);
                write_mock_response(&mut stream, resp);
            }
        });

        Self {
            addr,
            requests,
            shutdown,
            handle: Some(handle),
        }
    }

    fn with_script(tags_json: String, scripted: Vec<MockResponse>) -> Self {
        let queue = Arc::new(Mutex::new(VecDeque::from(scripted)));
        Self::start(move |req, _idx| {
            if req.path.ends_with("/api/tags") {
                MockResponse::JsonOk {
                    body: tags_json.clone(),
                }
            } else {
                queue
                    .lock()
                    .expect("lock mock queue")
                    .pop_front()
                    .unwrap_or_else(|| MockResponse::HttpError {
                        status: 500,
                        reason: "Internal Server Error",
                        body: json!({"error": "mock script exhausted"}).to_string(),
                    })
            }
        })
    }

    fn base_url(&self) -> String {
        format!("http://{}", self.addr)
    }

    fn requests(&self) -> Vec<RecordedHttpRequest> {
        self.requests.lock().expect("lock requests").clone()
    }

    fn inference_requests(&self) -> Vec<RecordedHttpRequest> {
        self.requests()
            .into_iter()
            .filter(|r| !r.path.ends_with("/api/tags"))
            .collect()
    }
}

impl Drop for MockOllamaServer {
    fn drop(&mut self) {
        self.shutdown.store(true, Ordering::SeqCst);
        let _ = TcpStream::connect_timeout(&self.addr, Duration::from_millis(100));
        if let Some(handle) = self.handle.take() {
            let _ = handle.join();
        }
    }
}

fn read_http_request(stream: &mut TcpStream) -> RecordedHttpRequest {
    let mut raw = Vec::with_capacity(2048);
    let mut buf = [0u8; 4096];
    let header_end = loop {
        if let Some(pos) = raw.windows(4).position(|w| w == b"\r\n\r\n") {
            break pos;
        }
        match stream.read(&mut buf) {
            Ok(0) | Err(_) => break raw.len(),
            Ok(n) => raw.extend_from_slice(&buf[..n]),
        }
    };
    let head = String::from_utf8_lossy(&raw[..header_end]);
    let mut lines = head.split("\r\n");
    let first_line = lines.next().unwrap_or("");
    let mut parts = first_line.split_whitespace();
    let method = parts.next().unwrap_or("").to_string();
    let path = parts.next().unwrap_or("").to_string();

    let mut content_length = 0usize;
    for line in lines {
        if let Some((name, val)) = line.split_once(':') {
            if name.trim().eq_ignore_ascii_case("content-length") {
                content_length = val.trim().parse().unwrap_or(0);
            }
        }
    }

    let body_start = (header_end + 4).min(raw.len());
    let mut body = raw[body_start..].to_vec();
    while body.len() < content_length {
        match stream.read(&mut buf) {
            Ok(0) | Err(_) => break,
            Ok(n) => body.extend_from_slice(&buf[..n]),
        }
    }
    body.truncate(content_length);

    RecordedHttpRequest {
        method,
        path,
        body: String::from_utf8_lossy(&body).to_string(),
    }
}

fn write_mock_response(stream: &mut TcpStream, resp: MockResponse) {
    match resp {
        MockResponse::JsonOk { body } => {
            let wire = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            let _ = stream.write_all(wire.as_bytes());
            let _ = stream.flush();
        }
        MockResponse::NdjsonOk { chunks } => {
            let mut body = String::new();
            for chunk in chunks {
                body.push_str(&chunk);
                body.push('\n');
            }
            let wire = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            let _ = stream.write_all(wire.as_bytes());
            let _ = stream.flush();
        }
        MockResponse::HttpError {
            status,
            reason,
            body,
        } => {
            let wire = format!(
                "HTTP/1.1 {status} {reason}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            let _ = stream.write_all(wire.as_bytes());
            let _ = stream.flush();
        }
        MockResponse::TruncatedBody { partial } => {
            let declared = partial.len() + 128;
            let wire = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {declared}\r\nConnection: close\r\n\r\n{partial}"
            );
            let _ = stream.write_all(wire.as_bytes());
            let _ = stream.flush();
        }
        MockResponse::MalformedJson { raw } => {
            let wire = format!(
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{raw}",
                raw.len()
            );
            let _ = stream.write_all(wire.as_bytes());
            let _ = stream.flush();
        }
        MockResponse::DropConnection => {
            // Drop immediately without sending headers or body.
        }
    }
}

fn default_tags_json() -> String {
    json!({
        "models": [
            {"name": "gemma3:12b", "model": "gemma3:12b", "size": 8_000_000_000u64, "details": {"family": "gemma3"}},
            {"name": "qwen2.5-coder:7b", "model": "qwen2.5-coder:7b", "size": 5_000_000_000u64, "details": {"family": "qwen2"}}
        ]
    })
    .to_string()
}

fn chat_json_reply(model: &str, content: &Value) -> MockResponse {
    MockResponse::JsonOk {
        body: json!({
            "model": model,
            "message": {
                "role": "assistant",
                "content": content.to_string(),
            },
            "done": true,
            "total_duration": 1_500_000u64,
            "prompt_eval_count": 120u64,
            "eval_count": 48u64,
        })
        .to_string(),
    }
}

fn companion_for(url: &str) -> AiCompanion {
    AiCompanion::from_config(AiConfig {
        ollama_url: url.to_string(),
        ..AiConfig::default()
    })
    .expect("construct AiCompanion")
}

fn svrun_ai_bin() -> &'static str {
    env!("CARGO_BIN_EXE_svrun-ai")
}

fn assert_no_raw_vcd_leakage(requests: &[RecordedHttpRequest]) {
    for req in requests {
        assert!(
            !req.body.contains("$dumpvars"),
            "raw VCD $dumpvars leaked into HTTP request {}: {}",
            req.path,
            req.body
        );
        assert!(
            !req.body.contains("$enddefinitions"),
            "raw VCD $enddefinitions leaked into HTTP request {}: {}",
            req.path,
            req.body
        );
        assert!(
            !req.body.contains("$timescale"),
            "raw VCD $timescale leaked into HTTP request {}: {}",
            req.path,
            req.body
        );
        if req.path.ends_with("/api/chat") {
            let parsed: Value = serde_json::from_str(&req.body).expect("parse /api/chat JSON");
            let msgs = parsed["messages"]
                .as_array()
                .expect("/api/chat messages array");
            let total_bytes: usize = msgs
                .iter()
                .filter_map(|m| m["content"].as_str())
                .map(str::len)
                .sum();
            assert!(
                total_bytes <= MAX_PROMPT_BYTES,
                "prompt bytes {total_bytes} exceeded MAX_PROMPT_BYTES ({MAX_PROMPT_BYTES})"
            );
            for msg in msgs {
                if msg["role"] == "user" {
                    if let Some(content_str) = msg["content"].as_str() {
                        if let Ok(user_obj) = serde_json::from_str::<Value>(content_str) {
                            if let Some(pkts) = user_obj["evidence_packets"].as_array() {
                                for pkt in pkts {
                                    assert_eq!(pkt["schema"], EVIDENCE_SCHEMA_V1);
                                    let tok = pkt["token_estimate"].as_u64().unwrap_or(u64::MAX);
                                    assert!(
                                        tok <= MAX_EVIDENCE_TOKENS as u64,
                                        "packet token_estimate {tok} > {MAX_EVIDENCE_TOKENS}"
                                    );
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

fn assert_valid_ui_state_json(ui_val: &Value) {
    assert_eq!(ui_val["schema"], "svrun.ui_state/1");
    assert!(ui_val["revision"].as_u64().is_some());
    assert!(ui_val["active_panel"].as_str().is_some());
    assert!(ui_val["viewport"]["t_start"].as_u64().is_some());
    assert!(ui_val["viewport"]["t_end"].as_u64().is_some());
    assert!(ui_val["watched_signals"].is_array());
    assert!(ui_val["highlighted_cone"].is_array());
    assert!(ui_val["annotations"].is_array());
}

fn line_of(src: &str, needle: &str) -> u32 {
    let line = src
        .lines()
        .position(|l| l.contains(needle))
        .unwrap_or_else(|| panic!("needle `{needle}` not found in fixture"));
    u32::try_from(line + 1).expect("line fits u32")
}

// ---------------------------------------------------------------------------
// Tier 1 — Isolated Feature Coverage (T1-F11-01..05)
// ---------------------------------------------------------------------------

#[test]
fn t1_f11_01_diagnose_with_mock_qwen_coder_and_cli() {
    let ws = TempWorkspace::new("t1_f11_01");
    let sv_src = "\
module top;
  logic clk = 0;
  logic en = 0;
  logic uninit_r;
  logic [7:0] out_bus;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (en)
      out_bus <= {7'b0, uninit_r}; // X_INJECT_LINE
    else
      out_bus <= 8'h00;
  end
  initial begin
    #12 en = 1'b1;
    #20 $finish;
  end
endmodule
";
    let sv_path = ws.write_file("rtl_diag.sv", sv_src);
    let x_line = line_of(sv_src, "X_INJECT_LINE");
    let expected_loc = format!("{}:{x_line}", sv_path.display());

    let server = MockOllamaServer::start(move |req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        assert_eq!(req.method, "POST");
        assert_eq!(req.path, "/api/chat");
        let req_json: Value = serde_json::from_str(&req.body).expect("chat JSON");
        assert_eq!(req_json["model"], "qwen2.5-coder:7b");
        assert_eq!(req_json["format"], "json");
        assert_eq!(req_json["stream"], false);
        assert_eq!(req_json["options"]["temperature"], 0.0);

        chat_json_reply(
            "qwen2.5-coder:7b",
            &json!({
                "root_cause": format!("Uninitialized register top.uninit_r propagates X to top.out_bus at {expected_loc}"),
                "explanation": format!("At {expected_loc}, branch en == 1 drives top.out_bus from uninitialized top.uninit_r."),
                "recommended_fix": "Initialize top.uninit_r to 1'b0 or gate under !rst_n.",
                "confidence": "high",
                "cited_locs": [expected_loc],
                "cited_signals": ["top.out_bus", "top.uninit_r"]
            }),
        )
    });

    // 1. Library API `diagnose`
    let companion = companion_for(&server.base_url());
    let mut sim_opts = SimOptions::default().with_file(&sv_path);
    sim_opts.max_time = 100;
    let mut diag_req =
        DiagnoseRequest::new(DiagnoseSource::Spec(SourceSpec::Sv(Box::new(sim_opts))));
    diag_req.signal = Some("top.out_bus".to_string());
    diag_req.what_if = vec![("top.uninit_r".to_string(), "1'b0".to_string())];
    diag_req.what_if_ticks = 10;

    let res = diagnose(&companion, &diag_req).expect("library diagnose");
    assert_eq!(res.model, "qwen2.5-coder:7b");
    assert!(!res.fallback_used);
    assert_eq!(res.target, "top.out_bus");
    assert!(res.what_if_verified, "what_if should verify X clearance");
    assert!(
        res.citations
            .verified
            .iter()
            .any(|c| c.ends_with(&format!("rtl_diag.sv:{x_line}"))),
        "expected verified file:line citation, got {:?}",
        res.citations
    );
    assert!(res
        .citations
        .verified
        .iter()
        .any(|c| c == "top.out_bus" || c == "top.uninit_r"));
    assert_eq!(res.citations.unverified.len(), 0);

    // 2. CLI `svrun-ai diagnose` with `SVRUN_AI_OLLAMA_URL` precedence over `OLLAMA_HOST`, `--ui-out`, and `--json`
    let ui_out = ws.path("diag_ui.json");
    let out = Command::new(svrun_ai_bin())
        .env("SVRUN_AI_OLLAMA_URL", server.base_url())
        .env("OLLAMA_HOST", "http://127.0.0.1:1")
        .args([
            "diagnose",
            sv_path.to_str().expect("sv path utf8"),
            "--signal",
            "top.out_bus",
            "--what-if",
            "top.uninit_r=1'b0",
            "--ui-out",
            ui_out.to_str().expect("ui path utf8"),
            "--json",
        ])
        .output()
        .expect("run svrun-ai diagnose");
    assert_eq!(
        out.status.code(),
        Some(i32::from(exit_code::OK)),
        "stderr: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    let cli_json: Value = serde_json::from_slice(&out.stdout).expect("parse diagnose JSON");
    assert_eq!(cli_json["schema"], "svrun.ai_diagnose/1");
    assert_eq!(cli_json["what_if_verified"], true);
    let verified = cli_json["citations"]["verified"]
        .as_array()
        .expect("verified array");
    assert!(verified.iter().any(|v| v
        .as_str()
        .is_some_and(|s| s.ends_with(&format!(":{x_line}")))));

    let ui_text = std::fs::read_to_string(&ui_out).expect("read --ui-out");
    let ui_json: Value = serde_json::from_str(&ui_text).expect("parse --ui-out JSON");
    assert_valid_ui_state_json(&ui_json);

    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
fn t1_f11_02_nl_query_wavedb_with_mock_gemma3_and_cli() {
    let ws = TempWorkspace::new("t1_f11_02");
    let vcd = "\
$timescale 1ns $end
$scope module top $end
$var reg 1 ! clk $end
$var reg 1 \" valid $end
$var reg 1 # ready $end
$var reg 8 $ data $end
$upscope $end
$enddefinitions $end
#0
0!
0\"
1#
b00000000 $
#5
1!
1\"
0#
b10100101 $
#10
0!
#15
1!
#20
0!
#25
1!
#30
0!
#35
1!
1#
b11110000 $
";
    let vcd_path = ws.write_file("wave_q.vcd", vcd);
    let db = WaveDb::from_vcd_file(&vcd_path).expect("load VCD");

    let server = MockOllamaServer::start(|req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        if req.path.ends_with("/api/generate") {
            return MockResponse::NdjsonOk {
                chunks: vec![
                    json!({"model": "gemma3:12b", "response": "{\"ok\":", "done": false})
                        .to_string(),
                    json!({"model": "gemma3:12b", "response": "true}", "done": true, "eval_count": 5})
                        .to_string(),
                ],
            };
        }
        let body_json: Value = serde_json::from_str(&req.body).expect("chat body JSON");
        assert_eq!(body_json["model"], "gemma3:12b");
        let sys = body_json["messages"][0]["content"].as_str().unwrap_or("");
        if sys.contains("query planner") {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "seam": "query_wave_window",
                    "signal": null,
                    "scope_or_glob": null,
                    "signals": ["top.valid", "top.ready", "top.data"],
                    "time": null,
                    "t_start": 0,
                    "t_end": 35,
                    "max_depth": null,
                    "max_signals": 8,
                    "clock_signal": "top.clk",
                    "stall_min_cycles": 2
                }),
            )
        } else {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "answer": "top.ready stayed low while top.valid was high between t=5 and t=35.",
                    "cited_locs": [],
                    "cited_signals": ["top.valid", "top.ready"]
                }),
            )
        }
    });

    // 1. Direct `/api/generate` NDJSON and `/api/chat` deterministic check
    let client = OllamaClient::from_url(&server.base_url(), HttpTimeouts::default())
        .expect("build OllamaClient");
    let gen_resp = client
        .generate(&GenerateRequest {
            model: "gemma3:12b".to_string(),
            system: Some("Return JSON".to_string()),
            prompt: "ping".to_string(),
            format: Some("json".to_string()),
            stream: true,
            temperature: Some(0.0),
        })
        .expect("direct /api/generate NDJSON");
    assert_eq!(gen_resp.content, "{\"ok\":true}");

    let chat_resp = client
        .chat(&ChatRequest::json_deterministic(
            "gemma3:12b",
            vec![ChatMessage::user("ping")],
        ))
        .expect("direct /api/chat");
    assert!(chat_resp.content.contains("top.ready"));

    // 2. Library `nl_query_wavedb`
    let companion = companion_for(&server.base_url());
    let req = NlQueryRequest::new("Why did the valid/ready handshake stall?");
    let res = nl_query_wavedb(&companion, &db, &req).expect("nl_query_wavedb");
    assert_eq!(res.model, "gemma3:12b");
    assert_eq!(res.plan.seam, "query_wave_window");
    assert_eq!(res.evidence_packets.len(), 1);
    assert_eq!(res.evidence_packets[0].schema, EVIDENCE_SCHEMA_V1);
    assert!(res.citations.verified.contains(&"top.valid".to_string()));
    assert!(res.citations.verified.contains(&"top.ready".to_string()));

    // 3. CLI `svrun-ai query` with `OLLAMA_HOST`, `--ui-out`, and `--json`
    let ui_out = ws.path("query_ui.json");
    let out = Command::new(svrun_ai_bin())
        .env("OLLAMA_HOST", server.base_url())
        .env_remove("SVRUN_AI_OLLAMA_URL")
        .args([
            "query",
            "--vcd",
            vcd_path.to_str().expect("vcd utf8"),
            "--ask",
            "Summarize handshake activity from 0 to 35",
            "--ui-out",
            ui_out.to_str().expect("ui utf8"),
            "--json",
        ])
        .output()
        .expect("run svrun-ai query");
    assert_eq!(
        out.status.code(),
        Some(i32::from(exit_code::OK)),
        "stderr: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    let q_json: Value = serde_json::from_slice(&out.stdout).expect("parse query JSON");
    assert_eq!(q_json["schema"], "svrun.ai_query/1");
    assert_eq!(q_json["plan"]["seam"], "query_wave_window");
    assert_eq!(q_json["evidence_packets"][0]["schema"], EVIDENCE_SCHEMA_V1);
    assert_valid_ui_state_json(&q_json["ui_state"]);

    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
fn t1_f11_03_auto_populate_ui_bridge_and_cli_ui_focus() {
    let ws = TempWorkspace::new("t1_f11_03");
    let mut vcd = String::from("$timescale 1ns $end\n$scope module top $end\n");
    for i in 0..26 {
        let code = char::from(b'!' + u8::try_from(i).expect("idx < 26"));
        let _ = writeln!(vcd, "$var reg 1 {code} sig_{i:02} $end");
    }
    vcd.push_str("$upscope $end\n$enddefinitions $end\n#0\n");
    for i in 0..26 {
        let code = char::from(b'!' + u8::try_from(i).expect("idx < 26"));
        let bit = if i == 0 { 'x' } else { '0' };
        let _ = writeln!(vcd, "{bit}{code}");
    }
    vcd.push_str("#25\n1\"\n#60\n0\"\n");
    let vcd_path = ws.write_file("ui_focus.vcd", &vcd);
    let db = WaveDb::from_vcd_file(&vcd_path).expect("load VCD");

    let server = MockOllamaServer::start(|req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        chat_json_reply(
            "gemma3:12b",
            &json!({
                "seam": "active_driver_cone",
                "signal": "top.sig_00",
                "signals": ["top.sig_00", "top.sig_01", "top.sig_02", "top.sig_03"],
                "time": 25,
                "t_start": 10,
                "t_end": 50,
                "panel": "cone",
                "focus_note": "Focus on X-carrying top.sig_00"
            }),
        )
    });

    let companion = companion_for(&server.base_url());
    let mut ui = HeadlessUiBridge::new(None);
    let focus_res = populate_ui_from_nl(
        &companion,
        &db,
        &mut ui,
        &UiFocusRequest {
            question: Some("Show causal cone around t=25".to_string()),
            t_start: Some(10),
            t_end: Some(50),
            max_signals: 12,
            ..UiFocusRequest::default()
        },
    )
    .expect("populate_ui_from_nl");

    assert!((1..=20).contains(&focus_res.ui_state.watched_signals.len()));
    assert!(focus_res.ui_state.watched_signals.len() <= 12);
    assert_eq!(focus_res.ui_state.active_panel, "cone");
    assert_eq!(focus_res.ui_state.viewport.t_start, 10);
    assert_eq!(focus_res.ui_state.viewport.t_end, 50);
    assert_ne!(focus_res.ui_state.highlighted_cone.len(), 0);
    assert_ne!(focus_res.ui_state.annotations.len(), 0);
    assert!(focus_res.ui_state.revision > 0);

    // CLI `svrun-ai ui-focus`
    let ui_out = ws.path("focus_out.json");
    let out = Command::new(svrun_ai_bin())
        .args([
            "ui-focus",
            "--ollama-url",
            &server.base_url(),
            "--vcd",
            vcd_path.to_str().expect("vcd utf8"),
            "--ask",
            "Zoom into sig_00 X state",
            "--t-start",
            "10",
            "--t-end",
            "50",
            "--max-signals",
            "10",
            "--ui-out",
            ui_out.to_str().expect("ui utf8"),
            "--json",
        ])
        .output()
        .expect("run svrun-ai ui-focus");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::OK)));
    let cli_ui: Value = serde_json::from_slice(&out.stdout).expect("parse ui-focus JSON");
    assert_valid_ui_state_json(&cli_ui);
    assert_eq!(cli_ui["viewport"]["t_start"], 10);
    assert_eq!(cli_ui["viewport"]["t_end"], 50);
    let watched = cli_ui["watched_signals"].as_array().expect("watched");
    assert!((1..=10).contains(&watched.len()));

    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
fn t1_f11_04_sc_vs_rtl_divergence_triage_and_cli_cluster_brief() {
    let ws = TempWorkspace::new("t1_f11_04");
    let ref_vcd = ws.write_file(
        "ref_sc.vcd",
        "$timescale 1ns $end\n$scope module sc $end\n$var reg 8 ! dout $end\n$upscope $end\n$enddefinitions $end\n#0\nb00000000 !\n#20\nb00000101 !\n#40\nb00001010 !\n",
    );
    let dut_bug_vcd = ws.write_file(
        "dut_bug.vcd",
        "$timescale 1ns $end\n$scope module rtl $end\n$var reg 8 ! dout $end\n$upscope $end\n$enddefinitions $end\n#0\nb00000000 !\n#20\nb00000101 !\n#40\nb11111111 !\n",
    );
    let dut_x_vcd = ws.write_file(
        "dut_x.vcd",
        "$timescale 1ns $end\n$scope module rtl $end\n$var reg 8 ! dout $end\n$upscope $end\n$enddefinitions $end\n#0\nb00000000 !\n#20\nb00000101 !\n#40\nb0000000x !\n",
    );

    let ref_db = WaveDb::from_vcd_file(&ref_vcd).expect("load ref");
    let dut_bug_db = WaveDb::from_vcd_file(&dut_bug_vcd).expect("load dut_bug");
    let dut_x_db = WaveDb::from_vcd_file(&dut_x_vcd).expect("load dut_x");

    let server = MockOllamaServer::start(|req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        let body: Value = serde_json::from_str(&req.body).expect("chat body");
        let user_content = body["messages"][1]["content"].as_str().unwrap_or("");
        if user_content.contains("cluster_key=") {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "brief": "Cluster fails at T_div=40 on sc.dout/rtl.dout due to divergence.",
                    "cited_locs": [],
                    "cited_signals": ["sc.dout", "rtl.dout"]
                }),
            )
        } else if user_content.contains("x_guard_violations\":[{") {
            chat_json_reply(
                "qwen2.5-coder:7b",
                &json!({
                    "classification": "two_state_x_coercion_leak",
                    "summary": "2-state X-guard violation on sc.dout vs rtl.dout at T_div=40.",
                    "recommended_action": "Initialize RTL register feeding rtl.dout.",
                    "cited_locs": [],
                    "cited_signals": ["sc.dout", "rtl.dout"]
                }),
            )
        } else {
            chat_json_reply(
                "qwen2.5-coder:7b",
                &json!({
                    "classification": "rtl_bug",
                    "summary": "Value mismatch on sc.dout vs rtl.dout at T_div=40 (8'h0a vs 8'hff).",
                    "recommended_action": "Inspect rtl.dout driver cone at t=40.",
                    "cited_locs": [],
                    "cited_signals": ["sc.dout", "rtl.dout"]
                }),
            )
        }
    });

    let companion = companion_for(&server.base_url());
    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc.dout".to_string(),
            dut_signal: "rtl.dout".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        ..TraceMapping::default()
    };

    // 1. Equivalent short-circuit -> 0 inference HTTP calls
    let before = server.inference_requests().len();
    let eq_res = triage_divergence(
        &companion,
        &ref_db,
        &ref_db,
        &TriageRequest {
            mapping: TraceMapping {
                ports: vec![PortMapping {
                    ref_signal: "sc.dout".to_string(),
                    dut_signal: "sc.dout".to_string(),
                    is_two_state_ref: true,
                    ignore_x_on_ref: false,
                }],
                ..TraceMapping::default()
            },
        },
    )
    .expect("equivalent triage");
    assert!(eq_res.equivalent);
    assert_eq!(eq_res.model, "none");
    assert_eq!(eq_res.classification, DivergenceClass::Equivalent);
    assert_eq!(eq_res.prompt_bytes, 0);
    assert_eq!(server.inference_requests().len(), before);

    // 2. TwoStateXCoercionLeak
    let x_res = triage_divergence(
        &companion,
        &ref_db,
        &dut_x_db,
        &TriageRequest {
            mapping: mapping.clone(),
        },
    )
    .expect("x-leak triage");
    assert!(!x_res.equivalent);
    assert_eq!(x_res.t_div, Some(40));
    assert_eq!(x_res.classification, DivergenceClass::TwoStateXCoercionLeak);
    assert!(x_res.citations.verified.contains(&"rtl.dout".to_string()));

    // 3. CLI `svrun-ai triage --cluster-brief --ui-out --json`
    let ui_out = ws.path("triage_ui.json");
    let out = Command::new(svrun_ai_bin())
        .args([
            "triage",
            "--ollama-url",
            &server.base_url(),
            "--ref-vcd",
            ref_vcd.to_str().expect("ref utf8"),
            "--dut-vcd",
            dut_bug_vcd.to_str().expect("dut utf8"),
            "--port",
            "sc.dout=rtl.dout:2state",
            "--cluster-brief",
            "--ui-out",
            ui_out.to_str().expect("ui utf8"),
            "--json",
        ])
        .output()
        .expect("run svrun-ai triage");
    assert_eq!(
        out.status.code(),
        Some(i32::from(exit_code::OK)),
        "stderr: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    let triage_json: Value = serde_json::from_slice(&out.stdout).expect("parse triage JSON");
    assert_eq!(triage_json["schema"], "svrun.ai_triage/1");
    assert_eq!(triage_json["t_div"], 40);
    assert_eq!(triage_json["classification"], "rtl_bug");
    assert!(triage_json["cluster_brief"]["brief"].as_str().is_some());
    assert_eq!(triage_json["cluster_brief"]["count"], 1);
    assert_valid_ui_state_json(&triage_json["ui_state"]);

    let _ = dut_bug_db;
    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
fn t1_f11_05_manifest_audit_zero_http_and_no_raw_vcd_leakage() {
    let ai_manifest_dir = Path::new(env!("CARGO_MANIFEST_DIR"));
    let repo_root = ai_manifest_dir.join("../..");

    let ai_toml =
        std::fs::read_to_string(ai_manifest_dir.join("Cargo.toml")).expect("read svrun-ai Cargo");
    let core_toml =
        std::fs::read_to_string(repo_root.join("Cargo.toml")).expect("read root Cargo.toml");
    let wavedb_toml = std::fs::read_to_string(repo_root.join("crates/svrun-wavedb/Cargo.toml"))
        .expect("read svrun-wavedb Cargo.toml");

    assert!(
        ai_toml.contains("publish = false"),
        "apps/svrun-ai/Cargo.toml must stay publish = false"
    );
    let forbidden_deps = [
        "reqwest",
        "ureq",
        "hyper",
        "isahc",
        "surf",
        "attohttpc",
        "tokio",
        "ollama-rs",
        "async-openai",
        "langchain",
    ];
    for (name, toml_text) in [
        ("apps/svrun-ai/Cargo.toml", &ai_toml),
        ("Cargo.toml", &core_toml),
        ("crates/svrun-wavedb/Cargo.toml", &wavedb_toml),
    ] {
        for dep in forbidden_deps {
            assert!(
                !toml_text.contains(dep),
                "{name} must not depend on HTTP/LLM crate `{dep}`"
            );
        }
    }

    // Also run an end-to-end query over a multi-signal VCD and verify compact bounded JSON only.
    let ws = TempWorkspace::new("t1_f11_05");
    let mut vcd = String::from("$timescale 1ns $end\n$scope module top $end\n");
    for i in 0..40 {
        let code = format!("s{i}");
        let _ = writeln!(vcd, "$var reg 8 {code} bus_{i:02} $end");
    }
    vcd.push_str("$upscope $end\n$enddefinitions $end\n#0\n");
    for t in (0..=100).step_by(10) {
        let _ = writeln!(vcd, "#{t}");
        for i in 0..40 {
            let _ = writeln!(vcd, "b{:08b} s{i}", (t + i) & 0xff);
        }
    }
    let vcd_path = ws.write_file("large_leak_check.vcd", &vcd);
    let db = WaveDb::from_vcd_file(&vcd_path).expect("load VCD");

    let server = MockOllamaServer::with_script(
        default_tags_json(),
        vec![
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "seam": "inspect_state",
                    "scope_or_glob": "top.*",
                    "signals": [],
                    "time": 100,
                    "max_signals": 16
                }),
            ),
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "answer": "Inspected top.* at t=100.",
                    "cited_locs": [],
                    "cited_signals": ["top.bus_00"]
                }),
            ),
        ],
    );

    let companion = companion_for(&server.base_url());
    let res = nl_query_wavedb(
        &companion,
        &db,
        &NlQueryRequest::new("Inspect top.* at t=100"),
    )
    .expect("nl_query_wavedb");
    assert!(res.prompt_bytes <= MAX_PROMPT_BYTES * 2);
    assert_no_raw_vcd_leakage(&server.requests());
}

// ---------------------------------------------------------------------------
// Tier 2 — Boundary, Edge & Negative Cases (T2-F11-01..05)
// ---------------------------------------------------------------------------

#[test]
fn t2_f11_01_unreachable_ollama_port_returns_transport_error() {
    // Use privileged TCPMUX port 1 on loopback (outside the OS ephemeral port range)
    // so parallel `MockOllamaServer` tests (`127.0.0.1:0`) can never collide with it.
    let closed_addr = "127.0.0.1:1";
    let closed_url = format!("http://{closed_addr}");

    let ws = TempWorkspace::new("t2_f11_01");
    let vcd_path = ws.write_file(
        "simple.vcd",
        "$timescale 1ns $end\n$scope module top $end\n$var reg 1 ! sig $end\n$upscope $end\n$enddefinitions $end\n#0\nx!\n",
    );
    let db = WaveDb::from_vcd_file(&vcd_path).expect("load VCD");

    let companion = companion_for(&closed_url);
    let err = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)),
    )
    .expect_err("closed port must return AiError::Transport");
    assert!(matches!(err, AiError::Transport { .. }), "got {err:?}");
    assert_eq!(err.code(), "E_AI_TRANSPORT");
    assert_eq!(err.cli_exit_code(), exit_code::RUNTIME);
    assert!(
        err.to_string().contains(closed_addr),
        "error should name unreachable address: {err}"
    );

    let out = Command::new(svrun_ai_bin())
        .args([
            "diagnose",
            "--ollama-url",
            &closed_url,
            "--vcd",
            vcd_path.to_str().expect("vcd utf8"),
            "--json",
        ])
        .output()
        .expect("run CLI against closed port");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::RUNTIME)));
    let err_json: Value = serde_json::from_slice(&out.stdout).expect("parse svrun.error/1");
    assert_eq!(err_json["schema"], "svrun.error/1");
    assert_eq!(err_json["code"], "E_AI_TRANSPORT");
}

#[test]
fn t2_f11_02_http_404_500_and_model_not_found() {
    let ws = TempWorkspace::new("t2_f11_02");
    let vcd_path = ws.write_file(
        "err_models.vcd",
        "$timescale 1ns $end\n$scope module top $end\n$var reg 1 ! sig $end\n$upscope $end\n$enddefinitions $end\n#0\nx!\n",
    );
    let db = WaveDb::from_vcd_file(&vcd_path).expect("load VCD");

    let server = MockOllamaServer::with_script(
        default_tags_json(),
        vec![
            MockResponse::HttpError {
                status: 404,
                reason: "Not Found",
                body: json!({"error": "model 'qwen2.5-coder:7b' not found"}).to_string(),
            },
            MockResponse::HttpError {
                status: 500,
                reason: "Internal Server Error",
                body: json!({"error": "internal server error"}).to_string(),
            },
            MockResponse::HttpError {
                status: 404,
                reason: "Not Found",
                body: json!({"error": "model 'qwen2.5-coder:7b' not found"}).to_string(),
            },
        ],
    );

    let companion = companion_for(&server.base_url());
    let err_404 = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)),
    )
    .expect_err("HTTP 404 must fail");
    assert!(
        matches!(err_404, AiError::HttpStatus { status: 404, .. }),
        "got {err_404:?}"
    );
    assert!(err_404.to_string().contains("404"));
    assert!(err_404.to_string().contains("not found"));

    let err_500 = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)),
    )
    .expect_err("HTTP 500 must fail");
    assert!(
        matches!(err_500, AiError::HttpStatus { status: 500, .. }),
        "got {err_500:?}"
    );
    assert!(err_500.to_string().contains("500"));

    // CLI exits 1 with svrun.error/1 on HTTP 404
    let out = Command::new(svrun_ai_bin())
        .args([
            "diagnose",
            "--ollama-url",
            &server.base_url(),
            "--vcd",
            vcd_path.to_str().expect("vcd utf8"),
            "--json",
        ])
        .output()
        .expect("run CLI HTTP 404");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::RUNTIME)));
    let err_json: Value = serde_json::from_slice(&out.stdout).expect("parse svrun.error/1");
    assert_eq!(err_json["schema"], "svrun.error/1");
    assert_eq!(err_json["code"], "E_AI_HTTP_STATUS");

    // Missing explicit model override without `--allow-model-fallback` -> AiError::ModelNotFound
    let strict = AiCompanion::from_config(AiConfig {
        ollama_url: server.base_url(),
        coder_model: Some("nonexistent-model:99b".to_string()),
        allow_fallback: false,
        ..AiConfig::default()
    })
    .expect("companion");
    let err_missing = diagnose(&strict, &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)))
        .expect_err("missing override must fail");
    assert!(
        matches!(err_missing, AiError::ModelNotFound { .. }),
        "got {err_missing:?}"
    );
    assert_eq!(err_missing.code(), "E_AI_MODEL_NOT_FOUND");
}

#[test]
fn t2_f11_03_truncated_body_malformed_json_and_drop_connection() {
    let ws = TempWorkspace::new("t2_f11_03");
    let vcd_path = ws.write_file(
        "proto_err.vcd",
        "$timescale 1ns $end\n$scope module top $end\n$var reg 1 ! sig $end\n$upscope $end\n$enddefinitions $end\n#0\nx!\n",
    );
    let db = WaveDb::from_vcd_file(&vcd_path).expect("load VCD");

    let server = MockOllamaServer::with_script(
        default_tags_json(),
        vec![
            MockResponse::TruncatedBody {
                partial: "{\"model\":\"qwen2.5-coder:7b\",\"message\":{\"role\":\"ass".to_string(),
            },
            MockResponse::MalformedJson {
                raw: "not valid json at all".to_string(),
            },
            chat_json_reply("qwen2.5-coder:7b", &json!({})),
            MockResponse::DropConnection,
        ],
    );
    // Note: third item is valid JSON envelope? Let's test non-JSON assistant text explicitly too:
    drop(server);

    let server = MockOllamaServer::with_script(
        default_tags_json(),
        vec![
            MockResponse::TruncatedBody {
                partial: "{\"model\":\"qwen2.5-coder:7b\",\"message\":{\"role\":\"ass".to_string(),
            },
            MockResponse::MalformedJson {
                raw: "not valid json at all".to_string(),
            },
            MockResponse::JsonOk {
                body: json!({
                    "model": "qwen2.5-coder:7b",
                    "message": {
                        "role": "assistant",
                        "content": "Sorry, I cannot output JSON right now."
                    },
                    "done": true
                })
                .to_string(),
            },
            MockResponse::DropConnection,
            MockResponse::MalformedJson {
                raw: "{bad".to_string(),
            },
        ],
    );

    let companion = companion_for(&server.base_url());

    // 1. Truncated HTTP body
    let err1 = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)),
    )
    .expect_err("truncated body");
    assert!(matches!(err1, AiError::Protocol(_)), "got {err1:?}");

    // 2. Malformed HTTP JSON
    let err2 = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)),
    )
    .expect_err("malformed HTTP JSON");
    assert!(matches!(err2, AiError::Protocol(_)), "got {err2:?}");

    // 3. Non-JSON assistant text
    let err3 = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)),
    )
    .expect_err("non-JSON assistant text");
    assert!(matches!(err3, AiError::Protocol(_)), "got {err3:?}");

    // 4. Dropped connection
    let err4 = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::WaveDb(&db)),
    )
    .expect_err("dropped connection");
    assert!(
        matches!(err4, AiError::Protocol(_) | AiError::Transport { .. }),
        "got {err4:?}"
    );

    // 5. CLI emits svrun.error/1 exit 1 on malformed JSON
    let out = Command::new(svrun_ai_bin())
        .args([
            "diagnose",
            "--ollama-url",
            &server.base_url(),
            "--vcd",
            vcd_path.to_str().expect("vcd utf8"),
            "--json",
        ])
        .output()
        .expect("CLI malformed JSON");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::RUNTIME)));
    let err_json: Value = serde_json::from_slice(&out.stdout).expect("parse svrun.error/1");
    assert_eq!(err_json["schema"], "svrun.error/1");
    assert_eq!(err_json["code"], "E_AI_PROTOCOL");
}

#[test]
fn t2_f11_04_missing_ask_and_oversized_query_fail_before_http() {
    let ws = TempWorkspace::new("t2_f11_04");
    let sv_path = ws.write_file("q_err.sv", "module top; logic a = 0; endmodule\n");
    let vcd_path = ws.write_file(
        "q_err.vcd",
        "$timescale 1ns $end\n$scope module top $end\n$var reg 1 ! a $end\n$upscope $end\n$enddefinitions $end\n#0\n0!\n",
    );
    let db = WaveDb::from_vcd_file(&vcd_path).expect("load VCD");

    let server = MockOllamaServer::start(|_req, _idx| {
        panic!("MockOllamaServer must NOT receive any HTTP request on early validation failures")
    });

    // 1. CLI `svrun-ai query` with SV file and missing `--ask` -> exit 2, 0 HTTP requests
    let out_sv = Command::new(svrun_ai_bin())
        .args([
            "query",
            "--ollama-url",
            &server.base_url(),
            sv_path.to_str().expect("sv utf8"),
            "--json",
        ])
        .output()
        .expect("run query missing --ask");
    assert_eq!(out_sv.status.code(), Some(i32::from(exit_code::USAGE)));
    let err_sv: Value = serde_json::from_slice(&out_sv.stdout).expect("parse error JSON");
    assert_eq!(err_sv["schema"], "svrun.error/1");
    assert_eq!(err_sv["code"], "E_AI_USAGE");

    // 2. CLI `svrun-ai query` with `--vcd` and missing `--ask`/positional -> exit 2, 0 HTTP requests
    let out_vcd = Command::new(svrun_ai_bin())
        .args([
            "query",
            "--ollama-url",
            &server.base_url(),
            "--vcd",
            vcd_path.to_str().expect("vcd utf8"),
            "--json",
        ])
        .output()
        .expect("run query vcd missing question");
    assert_eq!(out_vcd.status.code(), Some(i32::from(exit_code::USAGE)));
    let err_vcd: Value = serde_json::from_slice(&out_vcd.stdout).expect("parse error JSON");
    assert_eq!(err_vcd["schema"], "svrun.error/1");
    assert_eq!(err_vcd["code"], "E_AI_USAGE");

    // 3. `BoundedPrompt::build` and `nl_query_wavedb` with query > 1024 bytes -> PromptBudgetExceeded, 0 HTTP requests
    let huge_query = "q".repeat(MAX_USER_QUERY_BYTES + 1);
    let pkt = db.inspect_state("", 0, 16);
    let prompt_err =
        BoundedPrompt::build("sys", Some(&huge_query), &[pkt], None, 1800).expect_err("budget");
    assert!(matches!(prompt_err, AiError::PromptBudgetExceeded { .. }));
    assert_eq!(prompt_err.code(), "E_AI_PROMPT_BUDGET");

    let companion = companion_for(&server.base_url());
    let api_err =
        nl_query_wavedb(&companion, &db, &NlQueryRequest::new(huge_query)).expect_err("oversized");
    assert!(matches!(api_err, AiError::PromptBudgetExceeded { .. }));

    // 4. `https://` endpoint rejected before socket I/O
    let https_err = AiCompanion::from_config(AiConfig {
        ollama_url: "https://127.0.0.1:11434".to_string(),
        ..AiConfig::default()
    })
    .expect_err("https must be rejected");
    assert!(matches!(https_err, AiError::InvalidEndpoint(_)));

    // 5. `--fst` rejected cleanly when `fst` feature is disabled (0 HTTP requests)
    #[cfg(not(feature = "fst"))]
    {
        let dummy_fst = ws.path("missing.fst");
        let fst_err = load_wavedb(&SourceSpec::Fst(dummy_fst.clone()))
            .expect_err("fst requires --features fst");
        assert!(matches!(fst_err, AiError::InvalidUsage(_)));

        let out_fst = Command::new(svrun_ai_bin())
            .args([
                "query",
                "--ollama-url",
                &server.base_url(),
                "--fst",
                dummy_fst.to_str().expect("fst utf8"),
                "--ask",
                "inspect",
                "--json",
            ])
            .output()
            .expect("run query --fst without feature");
        assert_eq!(out_fst.status.code(), Some(i32::from(exit_code::USAGE)));
    }

    assert_eq!(
        server.requests().len(),
        0,
        "expected 0 HTTP requests, got {:?}",
        server.requests()
    );
}

#[test]
fn t2_f11_05_hallucination_guard_and_ui_filter_preserve_grounded_state() {
    let ws = TempWorkspace::new("t2_f11_05");
    let sv_src = "\
module top;
  logic clk = 0;
  logic bad_init;
  logic [3:0] real_out;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    real_out <= {3'b0, bad_init}; // REAL_LINE
  end
  initial begin
    #15 $finish;
  end
endmodule
";
    let sv_path = ws.write_file("hallucinate.sv", sv_src);
    let real_line = line_of(sv_src, "REAL_LINE");
    let real_loc = format!("{}:{real_line}", sv_path.display());

    let server = MockOllamaServer::start(move |req, idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        if idx == 0 {
            chat_json_reply(
                "qwen2.5-coder:7b",
                &json!({
                    "root_cause": format!("Uninitialized top.bad_init hits {real_loc} and ghost_file.sv:42"),
                    "explanation": "Hallucinated top.fake_sig alongside grounded top.real_out.",
                    "recommended_fix": "Reset top.bad_init.",
                    "confidence": "medium",
                    "cited_locs": [real_loc, "bogus_hallucinated.sv:999"],
                    "cited_signals": ["top.real_out", "top.fake_sig"]
                }),
            )
        } else {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "seam": "active_driver_cone",
                    "signal": "top.fake_sig",
                    "signals": ["top.fake_sig", "top.real_out", "top.bad_init"],
                    "time": 15,
                    "t_start": 0,
                    "t_end": 15,
                    "panel": "bogus_panel",
                    "focus_note": "Focus real signals only"
                }),
            )
        }
    });

    let companion = companion_for(&server.base_url());
    let mut sim_opts = SimOptions::default().with_file(&sv_path);
    sim_opts.max_time = 20;
    let mut request = DiagnoseRequest::new(DiagnoseSource::Spec(SourceSpec::Sv(Box::new(
        sim_opts.clone(),
    ))));
    request.signal = Some("top.real_out".to_string());

    let diagnosis = diagnose(&companion, &request).expect("diagnose tolerates hallucinations");
    assert!(
        diagnosis
            .citations
            .verified
            .iter()
            .any(|c| c.ends_with(&format!("hallucinate.sv:{real_line}"))),
        "grounded loc must be verified: {:?}",
        diagnosis.citations
    );
    assert!(diagnosis
        .citations
        .verified
        .contains(&"top.real_out".to_string()));
    assert!(diagnosis
        .citations
        .unverified
        .contains(&"bogus_hallucinated.sv:999".to_string()));
    assert!(diagnosis
        .citations
        .unverified
        .contains(&"ghost_file.sv:42".to_string()));
    assert!(diagnosis
        .citations
        .unverified
        .contains(&"top.fake_sig".to_string()));

    // Verify `populate_ui_from_nl` ignores invalid panel and filters hallucinated signals.
    let db = load_wavedb(&SourceSpec::Sv(Box::new(sim_opts))).expect("load sv WaveDb");
    let mut ui = HeadlessUiBridge::new(None);
    let focus_res = populate_ui_from_nl(
        &companion,
        &db,
        &mut ui,
        &UiFocusRequest {
            question: Some("Focus on real_out".to_string()),
            ..UiFocusRequest::default()
        },
    )
    .expect("populate_ui_from_nl filters hallucinations");
    assert_ne!(focus_res.ui_state.active_panel, "bogus_panel");
    assert!(matches!(
        focus_res.ui_state.active_panel.as_str(),
        "waveform" | "cone" | "hierarchy" | "console"
    ));
    assert!(
        !focus_res
            .ui_state
            .watched_signals
            .iter()
            .any(|s| s == "top.fake_sig"),
        "hallucinated signal leaked into watched_signals: {:?}",
        focus_res.ui_state.watched_signals
    );
    assert!(
        !focus_res
            .ui_state
            .highlighted_cone
            .iter()
            .any(|s| s == "top.fake_sig"),
        "hallucinated signal leaked into highlighted_cone"
    );
    let ui_val: Value = serde_json::from_str(&focus_res.ui_state.to_json()).expect("ui JSON");
    assert_valid_ui_state_json(&ui_val);
}

// ---------------------------------------------------------------------------
// Tier 3 — Cross-Feature Pairwise Combinations (T3-PW-10..12)
// ---------------------------------------------------------------------------

#[test]
fn t3_pw_10_diagnose_feeds_x_origin_and_cone_to_coder_and_updates_ui() {
    let ws = TempWorkspace::new("t3_pw_10");
    let sv_src = "\
module top;
  logic clk = 0;
  logic x_src;
  logic [7:0] stage1;
  logic [7:0] out_bus;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    stage1 <= {7'b0, x_src}; // STAGE1_LOC
    out_bus <= stage1;       // OUT_BUS_LOC
  end
  initial begin
    #25 $finish;
  end
endmodule
";
    let sv_path = ws.write_file("pw10_x_cone.sv", sv_src);
    let stage1_line = line_of(sv_src, "STAGE1_LOC");
    let out_line = line_of(sv_src, "OUT_BUS_LOC");
    let stage1_loc = format!("{}:{stage1_line}", sv_path.display());

    let server = MockOllamaServer::start(move |req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        let body: Value = serde_json::from_str(&req.body).expect("chat body");
        let user_str = body["messages"][1]["content"].as_str().expect("user json");
        let user_json: Value = serde_json::from_str(user_str).expect("parse user json");
        let pkts = user_json["evidence_packets"]
            .as_array()
            .expect("evidence_packets");
        let kinds: Vec<&str> = pkts.iter().filter_map(|p| p["kind"].as_str()).collect();
        assert!(
            kinds.contains(&"find_x_origin") && kinds.contains(&"active_driver_cone"),
            "expected both find_x_origin and active_driver_cone, got {kinds:?}"
        );

        chat_json_reply(
            "qwen2.5-coder:7b",
            &json!({
                "root_cause": format!("top.x_src injected X into top.stage1 at {stage1_loc}"),
                "explanation": format!("Propagated from top.stage1 ({stage1_loc}) to top.out_bus (line {out_line})."),
                "recommended_fix": "Initialize top.x_src on reset.",
                "confidence": "high",
                "cited_locs": [stage1_loc],
                "cited_signals": ["top.x_src", "top.stage1", "top.out_bus"]
            }),
        )
    });

    let companion = companion_for(&server.base_url());
    let mut sim_opts = SimOptions::default().with_file(&sv_path);
    sim_opts.max_time = 30;
    let mut diag_req =
        DiagnoseRequest::new(DiagnoseSource::Spec(SourceSpec::Sv(Box::new(sim_opts))));
    diag_req.signal = Some("top.out_bus".to_string());

    let mut ui = HeadlessUiBridge::new(None);
    let res = diagnose_with_ui(&companion, &diag_req, &mut ui).expect("diagnose_with_ui");

    assert_eq!(res.evidence_packets.len(), 2);
    assert!(matches!(
        res.evidence_packets[0].payload,
        EvidencePayload::FindXOrigin(ref p) if p.found
    ));
    assert!(matches!(
        res.evidence_packets[1].payload,
        EvidencePayload::ActiveDriverCone(_)
    ));
    assert!(res
        .citations
        .verified
        .iter()
        .any(|c| c.ends_with(&format!("pw10_x_cone.sv:{stage1_line}"))));
    assert_ne!(res.ui_state.highlighted_cone.len(), 0);
    assert_ne!(res.ui_state.watched_signals.len(), 0);
    assert_ne!(res.ui_state.annotations.len(), 0);
    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
fn t3_pw_11_nl_query_wavedb_stall_fsm_and_ui_sync() {
    let ws = TempWorkspace::new("t3_pw_11");
    let sv_src = "\
module top;
  logic clk = 0;
  logic valid = 0;
  logic ready = 1;
  logic [1:0] fsm_state = 2'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    case (fsm_state)
      2'd0: if (valid) fsm_state <= 2'd1;
      2'd1: fsm_state <= 2'd2;
      2'd2: if (ready) fsm_state <= 2'd3;
      default: fsm_state <= 2'd3;
    endcase
  end
  initial begin
    #4  valid = 1'b1; ready = 1'b0;
    #70 ready = 1'b1;
    #20 $finish;
  end
endmodule
";
    let sv_path = ws.write_file("pw11_stall_fsm.sv", sv_src);
    let mut sim_opts = SimOptions::default()
        .with_file(&sv_path)
        .with_trace_index(true);
    sim_opts.max_time = 120;
    let db = load_wavedb(&SourceSpec::Sv(Box::new(sim_opts))).expect("run SV to WaveDb");

    let server = MockOllamaServer::with_script(
        default_tags_json(),
        vec![
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "seam": "query_wave_window",
                    "signals": ["top.fsm_state", "top.valid", "top.ready"],
                    "t_start": 0,
                    "t_end": 94,
                    "clock_signal": "top.clk",
                    "stall_min_cycles": 3
                }),
            ),
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "answer": "top.fsm_state stalled waiting on top.ready for >= 3 cycles before advancing.",
                    "cited_locs": [],
                    "cited_signals": ["top.fsm_state", "top.ready"]
                }),
            ),
        ],
    );

    let companion = companion_for(&server.base_url());
    let mut ui = HeadlessUiBridge::new(None);
    let res = nl_query_wavedb_with_ui(
        &companion,
        &db,
        &mut ui,
        &NlQueryRequest::new("Summarize FSM transitions and any stall >= 3 cycles"),
    )
    .expect("nl_query_wavedb_with_ui");

    assert_eq!(res.plan.seam, "query_wave_window");
    match &res.evidence_packets[0].payload {
        EvidencePayload::QueryWaveWindow(p) => {
            assert_ne!(p.fsm_timelines.len(), 0, "expected FSM timeline");
            assert_ne!(
                p.stall_intervals.len(),
                0,
                "expected stall interval >= 3 cycles"
            );
        }
        other => panic!("expected QueryWaveWindow, got {other:?}"),
    }
    assert_ne!(res.ui_state.watched_signals.len(), 0);
    assert!(res.ui_state.viewport.t_end >= res.ui_state.viewport.t_start);
    assert!(res
        .citations
        .verified
        .contains(&"top.fsm_state".to_string()));
    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
fn t3_pw_12_triage_scalar_vs_parallel_determinism_and_classification() {
    let ws = TempWorkspace::new("t3_pw_12");
    let ref_sv = ws.write_file(
        "ref_pw12.sv",
        "\
module top;
  logic clk = 0;
  logic [7:0] a = 8'd1;
  logic [7:0] b = 8'd2;
  always #5 clk = ~clk;
  always_ff @(posedge clk) a <= a + 8'd1;
  always_ff @(posedge clk) b <= b + 8'd2;
  initial #35 $finish;
endmodule
",
    );
    let dut_sv = ws.write_file(
        "dut_pw12.sv",
        "\
module top;
  logic clk = 0;
  logic [7:0] a = 8'd1;
  logic [7:0] b = 8'd2;
  always #5 clk = ~clk;
  always_ff @(posedge clk) a <= a + 8'd1;
  always_ff @(posedge clk) b <= (b == 8'd6) ? 8'd99 : (b + 8'd2); // BUG_B
  initial #35 $finish;
endmodule
",
    );

    let run_sv = |path: &Path, backend: BackendKind| -> WaveDb {
        let mut opts = SimOptions::default()
            .with_file(path)
            .with_trace_index(true)
            .with_execution(ExecutionConfig {
                backend,
                ..ExecutionConfig::default()
            });
        opts.max_time = 40;
        let mut sim = Simulator::from_options(&opts).expect("build Simulator");
        let _ = sim.run(40).expect("run Simulator");
        sim.wavedb()
    };

    let ref_db = run_sv(&ref_sv, BackendKind::CpuScalar);
    let dut_scalar_db = run_sv(&dut_sv, BackendKind::CpuScalar);

    #[cfg(feature = "parallel")]
    let dut_peer_db = run_sv(&dut_sv, BackendKind::CpuParallel { threads: Some(4) });
    #[cfg(not(feature = "parallel"))]
    let dut_peer_db = run_sv(&dut_sv, BackendKind::CpuScalar);

    let server = MockOllamaServer::start(|req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        let body: Value = serde_json::from_str(&req.body).expect("chat body");
        let user = body["messages"][1]["content"].as_str().unwrap_or("");
        if user.contains("cluster_key=") {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "brief": "Both runs share identical cluster key at T_div=25 on top.b.",
                    "cited_locs": [],
                    "cited_signals": ["top.b"]
                }),
            )
        } else {
            chat_json_reply(
                "qwen2.5-coder:7b",
                &json!({
                    "classification": "rtl_bug",
                    "summary": "top.b diverged to 8'h63 at T_div=25.",
                    "recommended_action": "Fix ternary override on top.b.",
                    "cited_locs": [],
                    "cited_signals": ["top.b"]
                }),
            )
        }
    });

    let companion = companion_for(&server.base_url());
    let req = TriageRequest {
        mapping: TraceMapping {
            ports: vec![
                PortMapping {
                    ref_signal: "top.a".to_string(),
                    dut_signal: "top.a".to_string(),
                    is_two_state_ref: true,
                    ignore_x_on_ref: false,
                },
                PortMapping {
                    ref_signal: "top.b".to_string(),
                    dut_signal: "top.b".to_string(),
                    is_two_state_ref: true,
                    ignore_x_on_ref: false,
                },
            ],
            ..TraceMapping::default()
        },
    };

    let mut scalar_ui = HeadlessUiBridge::new(None);
    let res_scalar =
        triage_divergence_with_ui(&companion, &ref_db, &dut_scalar_db, &req, &mut scalar_ui)
            .expect("triage scalar");
    let res_peer = triage_divergence(&companion, &ref_db, &dut_peer_db, &req).expect("triage peer");
    assert!(res_scalar.ui_state.revision > 0);

    assert_eq!(
        res_scalar.evidence_packet.to_json(),
        res_peer.evidence_packet.to_json(),
        "diff_traces EvidencePacket must be byte-identical across scalar vs parallel"
    );
    assert_eq!(res_scalar.t_div, Some(25));
    assert_eq!(res_scalar.t_div, res_peer.t_div);
    assert_eq!(res_scalar.classification, DivergenceClass::RtlBug);
    assert_eq!(res_scalar.classification, res_peer.classification);
    assert_eq!(res_scalar.cluster, res_peer.cluster);

    let clusters = cluster_triage_cases(
        &companion,
        &[
            TriageCaseInput {
                case_id: "scalar_run".to_string(),
                triage: res_scalar,
            },
            TriageCaseInput {
                case_id: "peer_run".to_string(),
                triage: res_peer,
            },
        ],
    )
    .expect("cluster_triage_cases");
    assert_eq!(clusters.len(), 1);
    assert_eq!(clusters[0].count, 2);
    assert_eq!(clusters[0].case_ids, vec!["peer_run", "scalar_run"]);
    assert_no_raw_vcd_leakage(&server.requests());
}

// ---------------------------------------------------------------------------
// Tier 4 — Real-World Application Workloads (T4-APP-03, T4-APP-06 + live)
// ---------------------------------------------------------------------------

#[test]
fn t4_app_03_sv_vs_systemc_lockstep_and_two_state_x_guard_triage() {
    let ws = TempWorkspace::new("t4_app_03");
    // 5-tick clock cycle: posedges at t=5, 10, 15, 20, 25 (cycle 5), 30.
    // Cycle 5 (t=25): uninitialized SV reg leaks X onto sc_obs / dut_bus boundary.
    let ref_vcd = ws.write_file(
        "sc_golden.vcd",
        "\
$timescale 1ns $end
$scope module sc_top $end
$var reg 8 ! sc_bus $end
$upscope $end
$enddefinitions $end
#0
b00000000 !
#5
b00000001 !
#10
b00000010 !
#15
b00000011 !
#20
b00000100 !
#25
b00000000 !
#30
b00000110 !
",
    );
    let dut_sv_src = "\
module rtl_top;
  logic clk = 0;
  logic [2:0] cyc = 3'd0;
  logic uninit_leak;
  logic [7:0] rtl_bus = 8'd0;
  always begin
    #4 clk = 1'b0;
    #1 clk = 1'b1;
  end
  always_ff @(posedge clk) begin
    cyc <= cyc + 3'd1;
    if (cyc == 3'd4)
      rtl_bus <= {7'b0, uninit_leak}; // X_LEAK_GUARD_LINE
    else
      rtl_bus <= {5'b0, cyc + 3'd1};
  end
  initial #32 $finish;
endmodule
";
    let dut_sv = ws.write_file("rtl_dut.sv", dut_sv_src);
    let leak_line = line_of(dut_sv_src, "X_LEAK_GUARD_LINE");
    let leak_loc = format!("{}:{leak_line}", dut_sv.display());

    let server = MockOllamaServer::start(move |req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        let body: Value = serde_json::from_str(&req.body).expect("chat body");
        let user = body["messages"][1]["content"].as_str().unwrap_or("");
        if user.contains("cluster_key=") {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "brief": format!("Cluster hits 2-state X-guard violation at T_div=25 originating at {leak_loc}."),
                    "cited_locs": [leak_loc],
                    "cited_signals": ["sc_top.sc_bus", "rtl_top.rtl_bus"]
                }),
            )
        } else {
            chat_json_reply(
                "qwen2.5-coder:7b",
                &json!({
                    "classification": "two_state_x_coercion_leak",
                    "summary": format!("SV->SC 2-state X-guard violation at T_div=25 caused by uninitialized rtl_top.uninit_leak at {leak_loc}."),
                    "recommended_action": "Reset rtl_top.uninit_leak before cyc==4.",
                    "cited_locs": [leak_loc],
                    "cited_signals": ["sc_top.sc_bus", "rtl_top.rtl_bus"]
                }),
            )
        }
    });

    let ui_out = ws.path("app03_ui.json");
    let out = Command::new(svrun_ai_bin())
        .args([
            "triage",
            "--ollama-url",
            &server.base_url(),
            "--ref-vcd",
            ref_vcd.to_str().expect("ref utf8"),
            "--dut-sv",
            dut_sv.to_str().expect("dut sv utf8"),
            "--max-time",
            "32",
            "--port",
            "sc_top.sc_bus=rtl_top.rtl_bus:2state",
            "--cluster-brief",
            "--ui-out",
            ui_out.to_str().expect("ui utf8"),
            "--json",
        ])
        .output()
        .expect("run svrun-ai triage T4-APP-03");
    assert_eq!(
        out.status.code(),
        Some(i32::from(exit_code::OK)),
        "stderr: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    let json_out: Value = serde_json::from_slice(&out.stdout).expect("parse triage JSON");
    assert_eq!(json_out["schema"], "svrun.ai_triage/1");
    assert_eq!(json_out["equivalent"], false);
    assert_eq!(json_out["t_div"], 25);
    assert_eq!(json_out["classification"], "two_state_x_coercion_leak");
    let x_guards = json_out["evidence_packet"]["payload"]["x_guard_violations"]
        .as_array()
        .expect("x_guard_violations");
    assert_ne!(
        x_guards.len(),
        0,
        "expected SV->SC 2-state X-guard violation at t=25"
    );
    assert_eq!(x_guards[0]["time"], 25);
    assert!(json_out["citations"]["verified"]
        .as_array()
        .expect("verified")
        .iter()
        .any(|v| v
            .as_str()
            .is_some_and(|s| s.ends_with(&format!(":{leak_line}")))));
    assert!(json_out["cluster_brief"]["brief"].as_str().is_some());

    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
fn t4_app_06_full_diagnose_nl_query_what_if_and_ui_bridge_workflow() {
    let ws = TempWorkspace::new("t4_app_06");
    let sv_src = "\
module top;
  logic clk = 0;
  logic rst_n = 0;
  logic valid = 0;
  logic ready = 0;
  logic [1:0] fsm_state = 2'd0;
  logic [7:0] out_data;
  logic uninit_seed;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (!rst_n) begin
      fsm_state <= 2'd0;
      out_data <= 8'd0;
    end else begin
      fsm_state <= fsm_state + 2'd1;
      out_data <= {7'b0, uninit_seed}; // APP06_BUG_LINE
    end
  end
  initial begin
    #12 rst_n = 1'b1; valid = 1'b1;
    #50 $finish;
  end
endmodule
";
    let sv_path = ws.write_file("app06_design.sv", sv_src);
    let bug_line = line_of(sv_src, "APP06_BUG_LINE");
    let bug_loc = format!("{}:{bug_line}", sv_path.display());

    let server = MockOllamaServer::start(move |req, _idx| {
        if req.path.ends_with("/api/tags") {
            return MockResponse::JsonOk {
                body: default_tags_json(),
            };
        }
        let body: Value = serde_json::from_str(&req.body).expect("chat body");
        let sys = body["messages"][0]["content"].as_str().unwrap_or("");
        if sys.contains("root_cause") {
            chat_json_reply(
                "qwen2.5-coder:7b",
                &json!({
                    "root_cause": format!("top.uninit_seed drives X into top.out_data at {bug_loc}"),
                    "explanation": format!("After rst_n=1, {bug_loc} assigns top.uninit_seed to top.out_data."),
                    "recommended_fix": "Initialize top.uninit_seed to 1'b0.",
                    "confidence": "high",
                    "cited_locs": [bug_loc],
                    "cited_signals": ["top.out_data", "top.uninit_seed"]
                }),
            )
        } else if sys.contains("query planner") {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "seam": "query_wave_window",
                    "signals": ["top.fsm_state", "top.valid", "top.ready", "top.out_data"],
                    "t_start": 0,
                    "t_end": 62,
                    "clock_signal": "top.clk",
                    "stall_min_cycles": 3
                }),
            )
        } else if sys.contains("waveform viewer assistant") {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "seam": "active_driver_cone",
                    "signal": "top.out_data",
                    "signals": ["top.out_data", "top.uninit_seed", "top.rst_n", "top.fsm_state"],
                    "time": 50,
                    "t_start": 10,
                    "t_end": 60,
                    "panel": "cone",
                    "focus_note": "Auto-zoomed on X propagation window"
                }),
            )
        } else {
            chat_json_reply(
                "gemma3:12b",
                &json!({
                    "answer": "top.fsm_state transitions cleanly while top.valid=1, top.ready=0 stalls and top.out_data becomes X.",
                    "cited_locs": [],
                    "cited_signals": ["top.fsm_state", "top.out_data"]
                }),
            )
        }
    });

    // Step 1: `svrun-ai diagnose --what-if --ui-out --json`
    let diag_ui = ws.path("app06_diag_ui.json");
    let diag_out = Command::new(svrun_ai_bin())
        .args([
            "diagnose",
            "--ollama-url",
            &server.base_url(),
            sv_path.to_str().expect("sv utf8"),
            "--signal",
            "top.out_data",
            "--what-if",
            "top.uninit_seed=1'b0",
            "--ui-out",
            diag_ui.to_str().expect("ui utf8"),
            "--json",
        ])
        .output()
        .expect("run app06 diagnose");
    assert_eq!(diag_out.status.code(), Some(i32::from(exit_code::OK)));
    let diag_json: Value = serde_json::from_slice(&diag_out.stdout).expect("parse diagnose JSON");
    assert_eq!(diag_json["schema"], "svrun.ai_diagnose/1");
    assert_eq!(diag_json["what_if_verified"], true);
    assert!(diag_json["citations"]["verified"]
        .as_array()
        .expect("verified")
        .iter()
        .any(|v| v
            .as_str()
            .is_some_and(|s| s.ends_with(&format!(":{bug_line}")))));

    // Step 2: `svrun-ai query --ask --json`
    let query_out = Command::new(svrun_ai_bin())
        .args([
            "query",
            "--ollama-url",
            &server.base_url(),
            sv_path.to_str().expect("sv utf8"),
            "--ask",
            "Check FSM and valid/ready activity",
            "--json",
        ])
        .output()
        .expect("run app06 query");
    assert_eq!(query_out.status.code(), Some(i32::from(exit_code::OK)));
    let q_json: Value = serde_json::from_slice(&query_out.stdout).expect("parse query JSON");
    assert_eq!(q_json["schema"], "svrun.ai_query/1");
    assert_eq!(q_json["plan"]["seam"], "query_wave_window");

    // Step 3: `svrun-ai ui-focus --ui-out --json`
    let focus_ui = ws.path("app06_focus_ui.json");
    let focus_out = Command::new(svrun_ai_bin())
        .args([
            "ui-focus",
            "--ollama-url",
            &server.base_url(),
            sv_path.to_str().expect("sv utf8"),
            "--ask",
            "Focus on out_data cone",
            "--t-start",
            "10",
            "--t-end",
            "60",
            "--ui-out",
            focus_ui.to_str().expect("ui utf8"),
            "--json",
        ])
        .output()
        .expect("run app06 ui-focus");
    assert_eq!(focus_out.status.code(), Some(i32::from(exit_code::OK)));
    let ui_json: Value = serde_json::from_slice(&focus_out.stdout).expect("parse ui-focus JSON");
    assert_valid_ui_state_json(&ui_json);
    assert_eq!(ui_json["active_panel"], "cone");
    assert_eq!(ui_json["viewport"]["t_start"], 10);
    assert_eq!(ui_json["viewport"]["t_end"], 60);
    let watched_len = ui_json["watched_signals"]
        .as_array()
        .expect("watched")
        .len();
    assert!((1..=20).contains(&watched_len));
    assert_ne!(
        ui_json["highlighted_cone"].as_array().expect("cone").len(),
        0
    );
    assert_ne!(
        ui_json["annotations"]
            .as_array()
            .expect("annotations")
            .len(),
        0
    );

    // Step 4: Feature-gated `--fst` E2E verification when `fst` feature is enabled
    #[cfg(feature = "fst")]
    {
        let fst_path = ws.path("app06.fst");
        let mut fst_opts = SimOptions::default()
            .with_file(&sv_path)
            .with_fst(&fst_path);
        fst_opts.max_time = 70;
        let _ = svrun::simulate_with(&fst_opts).expect("simulate to FST");
        assert!(fst_path.is_file(), "FST file must exist");

        let fst_query_out = Command::new(svrun_ai_bin())
            .args([
                "query",
                "--ollama-url",
                &server.base_url(),
                "--fst",
                fst_path.to_str().expect("fst utf8"),
                "--ask",
                "Inspect FST waveform",
                "--json",
            ])
            .output()
            .expect("run svrun-ai query --fst");
        assert_eq!(
            fst_query_out.status.code(),
            Some(i32::from(exit_code::OK)),
            "stderr: {}",
            String::from_utf8_lossy(&fst_query_out.stderr)
        );
        let fst_json: Value =
            serde_json::from_slice(&fst_query_out.stdout).expect("parse FST query JSON");
        assert_eq!(fst_json["schema"], "svrun.ai_query/1");
    }

    assert_no_raw_vcd_leakage(&server.requests());
}

#[test]
#[ignore = "Requires live local Ollama on localhost:11434 and SVRUN_AI_LIVE_OLLAMA=1"]
fn t4_app_06_live_ollama_smoke_if_enabled() {
    if std::env::var("SVRUN_AI_LIVE_OLLAMA").ok().as_deref() != Some("1") {
        eprintln!("skipping live Ollama smoke test (set SVRUN_AI_LIVE_OLLAMA=1 to run)");
        return;
    }

    let mut cfg = AiConfig::from_env();
    cfg.allow_fallback = true;
    let companion = AiCompanion::from_config(cfg).expect("live AiCompanion");
    let tags = companion
        .client()
        .list_tags()
        .expect("GET /api/tags from live Ollama");
    assert_ne!(tags.len(), 0, "live Ollama reported zero installed models");

    let ws = TempWorkspace::new("live_ollama");
    let sv_path = ws.write_file(
        "live_smoke.sv",
        "module top; logic clk = 0; logic u; logic q; always #5 clk = ~clk; always_ff @(posedge clk) q <= u; initial #15 $finish; endmodule\n",
    );
    let mut sim_opts = SimOptions::default()
        .with_file(&sv_path)
        .with_trace_index(true);
    sim_opts.max_time = 20;

    let diag = diagnose(
        &companion,
        &DiagnoseRequest::new(DiagnoseSource::Spec(SourceSpec::Sv(Box::new(
            sim_opts.clone(),
        )))),
    )
    .expect("live diagnose");
    let diag_val: Value = serde_json::from_str(&diag.to_json()).expect("diagnose JSON");
    assert_eq!(diag_val["schema"], "svrun.ai_diagnose/1");

    let db = load_wavedb(&SourceSpec::Sv(Box::new(sim_opts))).expect("load live SV WaveDb");
    let query = nl_query_wavedb(&companion, &db, &NlQueryRequest::new("Why is top.q X?"))
        .expect("live nl_query_wavedb");
    let q_val: Value = serde_json::from_str(&query.to_json()).expect("query JSON");
    assert_eq!(q_val["schema"], "svrun.ai_query/1");

    let mut ui = HeadlessUiBridge::new(None);
    let focus = populate_ui_from_nl(
        &companion,
        &db,
        &mut ui,
        &UiFocusRequest {
            question: Some("Focus on top.q".to_string()),
            ..UiFocusRequest::default()
        },
    )
    .expect("live populate_ui_from_nl");
    let ui_val: Value = serde_json::from_str(&focus.ui_state.to_json()).expect("ui JSON");
    assert_valid_ui_state_json(&ui_val);
}
