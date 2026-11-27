//! Deterministic mock `TcpListener` integration tests for `svrun-ai`.

#![allow(clippy::unwrap_used, clippy::expect_used, clippy::panic)]

use std::fmt::Write as _;
use std::io::{Read, Write};
use std::net::{SocketAddr, TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde_json::{json, Value};
use svrun::{exit_code, HeadlessUiBridge, SimOptions};
use svrun_ai::{
    cluster_triage_cases, diagnose, nl_query_wavedb, populate_ui_from_nl, triage_divergence,
    AiCompanion, AiConfig, AiError, ChatMessage, ChatRequest, DiagnoseRequest, DiagnoseSource,
    DivergenceClass, GenerateRequest, HttpTimeouts, NlQueryRequest, OllamaClient, OllamaEndpoint,
    SourceSpec, TriageCaseInput, TriageRequest, UiFocusRequest, MAX_PROMPT_BYTES,
};
use svrun_wavedb::{PortMapping, TraceMapping, WaveDb};

struct TempWorkspace {
    dir: PathBuf,
}

impl TempWorkspace {
    fn new(prefix: &str) -> Self {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let pid = std::process::id();
        let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("../../target/tmp_ai_tests")
            .join(format!("{prefix}_{pid}_{nanos}"));
        std::fs::create_dir_all(&dir).unwrap();
        Self { dir }
    }

    fn write(&self, name: &str, contents: &str) -> PathBuf {
        let path = self.dir.join(name);
        std::fs::write(&path, contents).unwrap();
        path
    }

    fn path(&self, name: &str) -> PathBuf {
        self.dir.join(name)
    }
}

impl Drop for TempWorkspace {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

#[derive(Clone, Debug)]
struct CapturedRequest {
    method: String,
    target: String,
    body: String,
}

enum MockReply {
    Json {
        status: u16,
        body: String,
    },
    Chunked {
        status: u16,
        content_type: String,
        chunks: Vec<String>,
        with_trailer: bool,
    },
    RawBytes(Vec<u8>),
    SlowTimeout(Duration),
}

struct MockServer {
    addr: SocketAddr,
    captured: Arc<Mutex<Vec<CapturedRequest>>>,
    shutdown: Arc<AtomicBool>,
    handle: Option<thread::JoinHandle<()>>,
}

impl MockServer {
    fn start<F>(max_requests: Option<usize>, handler: F) -> Self
    where
        F: Fn(usize, &CapturedRequest) -> MockReply + Send + Sync + 'static,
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
                if let Some(limit) = max_requests {
                    if idx >= limit {
                        break;
                    }
                }
                let Ok((mut stream, _)) = listener.accept() else {
                    break;
                };
                if shutdown_clone.load(Ordering::SeqCst) {
                    break;
                }
                let req = read_http_request(&mut stream);
                captured_clone.lock().unwrap().push(req.clone());
                let reply = handler(idx, &req);
                send_mock_reply(&mut stream, reply);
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

    fn captured(&self) -> Vec<CapturedRequest> {
        self.captured.lock().unwrap().clone()
    }
}

impl Drop for MockServer {
    fn drop(&mut self) {
        self.shutdown.store(true, Ordering::SeqCst);
        let _ = TcpStream::connect_timeout(&self.addr, Duration::from_millis(100));
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

fn read_http_request(stream: &mut TcpStream) -> CapturedRequest {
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
    let head = String::from_utf8_lossy(&raw[..header_end]);
    let mut lines = head.split("\r\n");
    let first = lines.next().unwrap_or("");
    let mut parts = first.split_whitespace();
    let method = parts.next().unwrap_or("").to_string();
    let target = parts.next().unwrap_or("").to_string();

    let mut content_length = 0usize;
    for line in lines {
        if let Some((k, v)) = line.split_once(':') {
            if k.trim().eq_ignore_ascii_case("content-length") {
                content_length = v.trim().parse().unwrap_or(0);
            }
        }
    }

    let body_start = (header_end + 4).min(raw.len());
    let mut body = raw[body_start..].to_vec();
    while body.len() < content_length {
        let n = stream.read(&mut buf).unwrap();
        if n == 0 {
            break;
        }
        body.extend_from_slice(&buf[..n]);
    }
    body.truncate(content_length);

    CapturedRequest {
        method,
        target,
        body: String::from_utf8_lossy(&body).to_string(),
    }
}

fn send_mock_reply(stream: &mut TcpStream, reply: MockReply) {
    match reply {
        MockReply::Json { status, body } => {
            let resp = format!(
                "HTTP/1.1 {status} OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            let _ = stream.write_all(resp.as_bytes());
            let _ = stream.flush();
        }
        MockReply::Chunked {
            status,
            content_type,
            chunks,
            with_trailer,
        } => {
            let head = format!(
                "HTTP/1.1 {status} OK\r\nContent-Type: {content_type}\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
            );
            let _ = stream.write_all(head.as_bytes());
            for (i, ch) in chunks.iter().enumerate() {
                let line = format!("{:x};ext={i}\r\n{ch}\r\n", ch.len());
                let _ = stream.write_all(line.as_bytes());
                let _ = stream.flush();
                thread::sleep(Duration::from_millis(5));
            }
            if with_trailer {
                let _ = stream.write_all(b"0;done=1\r\nX-Trailer: ok\r\n\r\n");
            } else {
                let _ = stream.write_all(b"0\r\n\r\n");
            }
            let _ = stream.flush();
        }
        MockReply::RawBytes(bytes) => {
            let _ = stream.write_all(&bytes);
            let _ = stream.flush();
        }
        MockReply::SlowTimeout(dur) => {
            thread::sleep(dur);
        }
    }
}

fn default_tags_json() -> String {
    json!({
        "models": [
            {"name": "qwen2.5vl:7b", "size": 5_969_245_856u64, "details": {"family": "qwen25vl"}},
            {"name": "gemma3:4b", "size": 3_350_272_403u64, "details": {"family": "gemma3"}},
            {"name": "gemma3:12b", "size": 8_164_039_732u64, "details": {"family": "gemma3"}}
        ]
    })
    .to_string()
}

fn pipe_design_sv() -> &'static str {
    "module m3_pipe;\n\
       logic clk = 0;\n\
       logic rst_n = 0;\n\
       logic [3:0] uninit_src;\n\
       logic [3:0] stg1;\n\
       logic [3:0] out_bus;\n\
       always #5 clk = ~clk;\n\
       always_ff @(posedge clk) begin\n\
         if (!rst_n) begin\n\
           stg1 <= uninit_src;\n\
         end else begin\n\
           stg1 <= 4'd2;\n\
         end\n\
         out_bus <= stg1;\n\
       end\n\
       initial begin\n\
         #25 $finish;\n\
       end\n\
     endmodule\n"
}

#[test]
fn http_chunked_ndjson_generate_and_fault_handling() {
    // 1. Chunked + NDJSON streaming /api/chat and chunked /api/generate
    let server = MockServer::start(None, |_idx, req| {
        match (req.method.as_str(), req.target.as_str()) {
        ("GET", "/api/tags") => MockReply::Json {
            status: 200,
            body: default_tags_json(),
        },
        ("POST", "/api/chat") => MockReply::Chunked {
            status: 200,
            content_type: "application/x-ndjson".to_string(),
            chunks: vec![
                "{\"model\":\"gemma3:12b\",\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"ok\\\":\"},\"done\":false}\n".to_string(),
                "{\"model\":\"gemma3:12b\",\"message\":{\"role\":\"assistant\",\"content\":\"true}\"},\"done\":true,\"eval_count\":4}\n".to_string(),
            ],
            with_trailer: true,
        },
        ("POST", "/api/generate") => MockReply::Chunked {
            status: 200,
            content_type: "application/json".to_string(),
            chunks: vec![
                "{\"model\":\"qwen2.5vl:7b\",\"response\":\"OK".to_string(),
                "\",\"done\":true,\"total_duration\":42}".to_string(),
            ],
            with_trailer: false,
        },
        _ => MockReply::Json {
            status: 404,
            body: "{\"error\":\"not found\"}".to_string(),
        },
    }
    });

    let client = OllamaClient::from_url(&server.url(), HttpTimeouts::default()).unwrap();
    let tags = client.list_tags().unwrap();
    assert_eq!(tags.len(), 3);
    assert_eq!(tags[0].name, "qwen2.5vl:7b");

    let chat = client
        .chat(&ChatRequest {
            model: "gemma3:12b".to_string(),
            messages: vec![ChatMessage::user("hi")],
            format: Some("json".to_string()),
            stream: true,
            temperature: Some(0.0),
        })
        .unwrap();
    assert_eq!(chat.content, "{\"ok\":true}");
    assert_eq!(chat.eval_count, Some(4));

    let gen = client
        .generate(&GenerateRequest {
            model: "qwen2.5vl:7b".to_string(),
            system: None,
            prompt: "hi".to_string(),
            format: None,
            stream: false,
            temperature: Some(0.0),
        })
        .unwrap();
    assert_eq!(gen.content, "OK");
    assert_eq!(gen.total_duration_ns, Some(42));

    // 2. IPv6 URL + path prefix parsing
    let ep_v6 = OllamaEndpoint::parse("http://[::1]:11434/ollama").unwrap();
    assert_eq!(ep_v6.request_target("/api/tags"), "/ollama/api/tags");
    assert_eq!(ep_v6.host_header(), "[::1]:11434");

    // 3. HTTP 404, 500, malformed header, truncated chunk, and timeout fault injection
    let fault_server = MockServer::start(Some(5), |idx, _req| match idx {
        0 => MockReply::Json {
            status: 404,
            body: "{\"error\":\"model 'missing:latest' not found\"}".to_string(),
        },
        1 => MockReply::Json {
            status: 500,
            body: "internal runner crash".to_string(),
        },
        2 => MockReply::RawBytes(b"NOT_HTTP\r\n\r\n".to_vec()),
        3 => MockReply::RawBytes(
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhi".to_vec(),
        ),
        _ => MockReply::SlowTimeout(Duration::from_millis(250)),
    });

    let fast_timeouts = HttpTimeouts {
        connect: Duration::from_secs(2),
        read: Duration::from_millis(60),
        write: Duration::from_secs(2),
    };
    let fault_client = OllamaClient::from_url(&fault_server.url(), fast_timeouts).unwrap();

    let e404 = fault_client.list_tags().unwrap_err();
    assert!(matches!(e404, AiError::HttpStatus { status: 404, .. }));
    assert!(e404.to_string().contains("missing:latest"));

    let e500 = fault_client.list_tags().unwrap_err();
    assert!(matches!(e500, AiError::HttpStatus { status: 500, .. }));

    let e_bad = fault_client.list_tags().unwrap_err();
    assert!(matches!(e_bad, AiError::Protocol(_)));

    let e_trunc = fault_client.list_tags().unwrap_err();
    assert!(matches!(e_trunc, AiError::Protocol(_)));

    let e_timeout = fault_client.list_tags().unwrap_err();
    assert!(matches!(e_timeout, AiError::Transport { .. }));
}

#[test]
fn prompt_boundedness_never_leaks_raw_vcd_or_exceeds_32kib() {
    // Generate a 260-signal VCD with raw VCD markers and 20 samples per signal.
    let mut vcd = String::from(
        "$timescale 1ns $end\n$comment RAW_VCD_SECRET_MARKER $end\n$scope module big_top $end\n",
    );
    for i in 0..260 {
        let _ = writeln!(vcd, "$var reg 8 s{i} sig_{i:03} $end");
    }
    vcd.push_str("$upscope $end\n$enddefinitions $end\n");
    for t in (0..200).step_by(10) {
        let _ = writeln!(vcd, "#{t}");
        for i in 0..260 {
            let _ = writeln!(vcd, "b{:08b} s{i}", (t + i) & 0xff);
        }
    }
    let db = WaveDb::from_vcd_str(&vcd).unwrap();
    assert_eq!(db.signal_count(), 260);

    let server = MockServer::start(None, |_idx, req| {
        if req.target.as_str() == "/api/tags" {
            MockReply::Json {
                status: 200,
                body: default_tags_json(),
            }
        } else {
            let body: Value = serde_json::from_str(&req.body).unwrap();
            let user_content = body["messages"][1]["content"].as_str().unwrap();
            if user_content.contains("\"catalog\"") {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "gemma3:12b",
                        "message": {"role": "assistant", "content": "{\"seam\":\"inspect_state\",\"scope_or_glob\":\"big_top\",\"max_signals\":16}"}
                    })
                    .to_string(),
                }
            } else {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "gemma3:12b",
                        "message": {"role": "assistant", "content": "{\"answer\":\"Checked big_top.sig_000\",\"cited_signals\":[\"big_top.sig_000\"]}"}
                    })
                    .to_string(),
                }
            }
        }
    });

    let cfg = AiConfig {
        ollama_url: server.url(),
        ..AiConfig::default()
    };
    let companion = AiCompanion::from_config(cfg).unwrap();
    let res = nl_query_wavedb(
        &companion,
        &db,
        &NlQueryRequest::new("Inspect big_top state"),
    )
    .unwrap();

    assert!(res.prompt_bytes <= MAX_PROMPT_BYTES * 2);
    assert_eq!(res.evidence_packets[0].schema, "svrun.evidence/1");
    assert!(res.evidence_packets[0].token_estimate <= 2000);

    let captured = server.captured();
    for req in captured.iter().filter(|r| r.target == "/api/chat") {
        let body: Value = serde_json::from_str(&req.body).unwrap();
        let sys_len = body["messages"][0]["content"].as_str().unwrap().len();
        let usr = body["messages"][1]["content"].as_str().unwrap();
        assert!(sys_len + usr.len() <= MAX_PROMPT_BYTES);
        assert!(!usr.contains("RAW_VCD_SECRET_MARKER"));
        assert!(!usr.contains("$dumpvars"));
        assert!(!usr.contains("$enddefinitions"));
        if usr.contains("\"catalog\"") {
            let usr_val: Value = serde_json::from_str(usr).unwrap();
            let sigs = usr_val["catalog"]["signals"].as_array().unwrap();
            assert_eq!(sigs.len(), 128);
            assert_eq!(usr_val["catalog"]["truncated"], true);
        }
    }
}

#[test]
fn diagnose_with_what_if_and_ui_sync_and_citation_verification() {
    let ws = TempWorkspace::new("diag_what_if");
    let sv_path = ws.write("pipe.sv", pipe_design_sv());

    let seen_packets = Arc::new(AtomicUsize::new(0));
    let seen_clone = Arc::clone(&seen_packets);

    let server = MockServer::start(None, move |_idx, req| match req.target.as_str() {
        "/api/tags" => MockReply::Json {
            status: 200,
            body: default_tags_json(),
        },
        "/api/chat" => {
            let body: Value = serde_json::from_str(&req.body).unwrap();
            assert_eq!(body["model"], "qwen2.5vl:7b");
            let usr: Value =
                serde_json::from_str(body["messages"][1]["content"].as_str().unwrap()).unwrap();
            let pkts = usr["evidence_packets"].as_array().unwrap();
            seen_clone.store(pkts.len(), Ordering::SeqCst);

            // Extract real loc from the cone/x_origin packet to cite accurately.
            let real_loc = pkts
                .iter()
                .find_map(|p| p["payload"]["origin_loc"].as_str().map(ToString::to_string))
                .unwrap_or_else(|| format!("{}:10", sv_path.display()));

            // Intentionally wrap response in markdown fences and include one fabricated loc to verify citation checker.
            let content = format!(
                "```json\n{}\n```",
                json!({
                    "root_cause": "Uninitialized register m3_pipe.uninit_src propagates X into m3_pipe.stg1 and m3_pipe.out_bus",
                    "explanation": format!("At {real_loc}, !rst_n loads X from m3_pipe.uninit_src."),
                    "recommended_fix": "Initialize uninit_src or drive reset constant.",
                    "confidence": "high",
                    "cited_locs": [real_loc, "bogus.sv:999"],
                    "cited_signals": ["m3_pipe.uninit_src", "m3_pipe.out_bus", "m3_pipe.nonexistent"]
                })
            );
            MockReply::Json {
                status: 200,
                body: json!({
                    "model": "qwen2.5vl:7b",
                    "message": {"role": "assistant", "content": content}
                })
                .to_string(),
            }
        }
        _ => unreachable!(),
    });

    let cfg = AiConfig {
        ollama_url: server.url(),
        ..AiConfig::default()
    };
    let companion = AiCompanion::from_config(cfg).unwrap();
    let opts = SimOptions::default()
        .with_file(ws.path("pipe.sv"))
        .with_trace_index(true);
    let mut req = DiagnoseRequest::new(DiagnoseSource::Spec(SourceSpec::Sv(Box::new(opts))));
    req.signal = Some("m3_pipe.out_bus".to_string());
    req.time = Some(20);
    req.what_if = vec![("m3_pipe.uninit_src".to_string(), "4'd3".to_string())];
    req.what_if_ticks = 15;

    let res = diagnose(&companion, &req).unwrap();
    assert_eq!(res.model, "qwen2.5vl:7b");
    assert!(res.fallback_used);
    assert!(res.what_if_verified);
    assert_eq!(seen_packets.load(Ordering::SeqCst), 2);
    assert!(res
        .citations
        .verified
        .iter()
        .any(|c| c == "m3_pipe.uninit_src"));
    assert!(res
        .citations
        .verified
        .iter()
        .any(|c| c.contains("pipe.sv:")));
    assert!(res.citations.unverified.iter().any(|c| c == "bogus.sv:999"));
    assert!(res
        .citations
        .unverified
        .iter()
        .any(|c| c == "m3_pipe.nonexistent"));
    assert_eq!(res.ui_state.active_panel, "cone");
    assert_ne!(res.ui_state.highlighted_cone, [] as [String; 0]);
    assert_ne!(res.ui_state.annotations, [] as [svrun::UiAnnotation; 0]);
    let json_out: Value = serde_json::from_str(&res.to_json()).unwrap();
    assert_eq!(json_out["schema"], "svrun.ai_diagnose/1");
    assert_eq!(json_out["what_if_verified"], true);
}

#[test]
fn ui_focus_populates_headless_bridge_capped_at_20_signals() {
    let mut vcd = String::from("$timescale 1ns $end\n$scope module focus_top $end\n");
    for i in 0..25 {
        let _ = writeln!(vcd, "$var reg 4 s{i} sig_{i:02} $end");
    }
    vcd.push_str("$upscope $end\n$enddefinitions $end\n#0\n");
    for i in 0..25 {
        let _ = writeln!(vcd, "b0000 s{i}");
    }
    vcd.push_str("#10\nbxxxx s0\n#20\nbxxxx s1\n");
    let db = WaveDb::from_vcd_str(&vcd).unwrap();

    let server = MockServer::start(None, |_idx, req| match req.target.as_str() {
        "/api/tags" => MockReply::Json {
            status: 200,
            body: default_tags_json(),
        },
        "/api/chat" => {
            let mut sigs = Vec::new();
            for i in 0..24 {
                sigs.push(format!("focus_top.sig_{i:02}"));
            }
            MockReply::Json {
                status: 200,
                body: json!({
                    "model": "gemma3:12b",
                    "message": {
                        "role": "assistant",
                        "content": json!({
                            "seam": "inspect_state",
                            "signal": "focus_top.sig_01",
                            "signals": sigs,
                            "time": 20,
                            "t_start": 5,
                            "t_end": 20,
                            "panel": "waveform",
                            "focus_note": "Inspect X propagation window"
                        }).to_string()
                    }
                })
                .to_string(),
            }
        }
        _ => unreachable!(),
    });

    let cfg = AiConfig {
        ollama_url: server.url(),
        ..AiConfig::default()
    };
    let companion = AiCompanion::from_config(cfg).unwrap();
    let mut ui = HeadlessUiBridge::new(Some("sess_1".to_string()));
    let req = UiFocusRequest {
        question: Some("Focus on sig_00 and sig_01 between t=5 and t=20".to_string()),
        t_start: Some(5),
        t_end: Some(20),
        max_signals: 25, // Must clamp to <= 20
        ..UiFocusRequest::default()
    };
    let res = populate_ui_from_nl(&companion, &db, &mut ui, &req).unwrap();
    assert_eq!(res.model, "gemma3:12b");
    assert_eq!(res.ui_state.viewport.t_start, 5);
    assert_eq!(res.ui_state.viewport.t_end, 20);
    assert!(res.ui_state.viewport.cursor_primary.is_some());
    assert!(res.ui_state.viewport.cursor_secondary.is_some());
    assert_eq!(res.ui_state.watched_signals.len(), 20);
    let ui_json: Value = serde_json::from_str(&res.ui_state.to_json()).unwrap();
    assert_eq!(ui_json["schema"], "svrun.ui_state/1");
}

#[test]
fn triage_x_coercion_leak_equivalent_short_circuit_and_clustering() {
    let ref_vcd = "$timescale 1ns $end\n$scope module sc_top $end\n$var reg 4 ! out $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#10\nb0000 !\n#20\nb0000 !\n";
    let dut_vcd = "$timescale 1ns $end\n$scope module rtl $end\n$var reg 4 ! out $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#10\nbxxxx !\n#20\nbxxxx !\n";
    let dut_vcd_later = "$timescale 1ns $end\n$scope module rtl $end\n$var reg 4 ! out $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#15\nbxxxx !\n#20\nbxxxx !\n";

    let ref_db = WaveDb::from_vcd_str(ref_vcd).unwrap();
    let dut_db = WaveDb::from_vcd_str(dut_vcd).unwrap();
    let dut_later_db = WaveDb::from_vcd_str(dut_vcd_later).unwrap();

    // 1. Equivalent short-circuit must make ZERO HTTP requests.
    let eq_server = MockServer::start(Some(0), |_idx, _req| unreachable!());
    let eq_companion = AiCompanion::from_config(AiConfig {
        ollama_url: eq_server.url(),
        ..AiConfig::default()
    })
    .unwrap();
    let eq_res = triage_divergence(
        &eq_companion,
        &ref_db,
        &ref_db,
        &TriageRequest {
            mapping: TraceMapping {
                ports: vec![PortMapping {
                    ref_signal: "sc_top.out".to_string(),
                    dut_signal: "sc_top.out".to_string(),
                    is_two_state_ref: true,
                    ignore_x_on_ref: false,
                }],
                auto_match_by_name: false,
                ..TraceMapping::default()
            },
        },
    )
    .unwrap();
    assert!(eq_res.equivalent);
    assert_eq!(eq_res.classification, DivergenceClass::Equivalent);
    assert_eq!(eq_res.prompt_bytes, 0);
    assert_eq!(eq_server.captured().len(), 0);

    // 2. Two-state X-coercion leak triage + clustering (2 cases @ t=10 + 1 case @ t=15 -> 2 clusters)
    let server = MockServer::start(None, |_idx, req| match req.target.as_str() {
        "/api/tags" => MockReply::Json {
            status: 200,
            body: default_tags_json(),
        },
        "/api/chat" => {
            let body: Value = serde_json::from_str(&req.body).unwrap();
            let model = body["model"].as_str().unwrap();
            if model == "qwen2.5vl:7b" {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "qwen2.5vl:7b",
                        "message": {
                            "role": "assistant",
                            "content": json!({
                                "classification": "two_state_x_coercion_leak",
                                "summary": "4-state X on rtl.out leaked onto 2-state sc_top.out",
                                "recommended_action": "Add X-guard assertion on SV->SC boundary",
                                "cited_signals": ["rtl.out", "sc_top.out"]
                            }).to_string()
                        }
                    })
                    .to_string(),
                }
            } else {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "gemma3:12b",
                        "message": {
                            "role": "assistant",
                            "content": json!({
                                "brief": "Cluster shares X-coercion leak on rtl.out -> sc_top.out.",
                                "cited_signals": ["rtl.out", "sc_top.out"]
                            }).to_string()
                        }
                    })
                    .to_string(),
                }
            }
        }
        _ => unreachable!(),
    });

    let companion = AiCompanion::from_config(AiConfig {
        ollama_url: server.url(),
        ..AiConfig::default()
    })
    .unwrap();
    let req = TriageRequest {
        mapping: TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "sc_top.out".to_string(),
                dut_signal: "rtl.out".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            ..TraceMapping::default()
        },
    };

    let t1 = triage_divergence(&companion, &ref_db, &dut_db, &req).unwrap();
    let t2 = triage_divergence(&companion, &ref_db, &dut_db, &req).unwrap();
    let t3 = triage_divergence(&companion, &ref_db, &dut_later_db, &req).unwrap();

    assert_eq!(t1.classification, DivergenceClass::TwoStateXCoercionLeak);
    assert_eq!(t1.t_div, Some(10));
    assert_eq!(t1.cluster, t2.cluster);
    assert_ne!(t1.cluster.t_div_hash, t3.cluster.t_div_hash);

    let clusters = cluster_triage_cases(
        &companion,
        &[
            TriageCaseInput {
                case_id: "seed_2".to_string(),
                triage: t2,
            },
            TriageCaseInput {
                case_id: "seed_1".to_string(),
                triage: t1,
            },
            TriageCaseInput {
                case_id: "seed_3".to_string(),
                triage: t3,
            },
        ],
    )
    .unwrap();
    assert_eq!(clusters.len(), 2);
    let counts: Vec<usize> = clusters.iter().map(|c| c.count).collect();
    assert!(counts.contains(&2));
    assert!(counts.contains(&1));
}

#[test]
fn cli_end_to_end_svrun_diagnose_delegation_and_subcommands() {
    let ws = TempWorkspace::new("cli_e2e");
    let sv_path = ws.write("pipe.sv", pipe_design_sv());
    let ui_out_path = ws.path("ui_state.json");

    let server = MockServer::start(None, |_idx, req| match req.target.as_str() {
        "/api/tags" => MockReply::Json {
            status: 200,
            body: default_tags_json(),
        },
        "/api/chat" => {
            let body: Value = serde_json::from_str(&req.body).unwrap();
            let model = body["model"].as_str().unwrap();
            let usr = body["messages"][1]["content"].as_str().unwrap();
            if model == "qwen2.5vl:7b" {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "qwen2.5vl:7b",
                        "message": {
                            "role": "assistant",
                            "content": json!({
                                "root_cause": "m3_pipe.uninit_src is uninitialized",
                                "explanation": "X propagates to m3_pipe.out_bus.",
                                "recommended_fix": "Initialize m3_pipe.uninit_src.",
                                "confidence": "high",
                                "cited_signals": ["m3_pipe.uninit_src", "m3_pipe.out_bus"]
                            }).to_string()
                        }
                    })
                    .to_string(),
                }
            } else if usr.contains("\"catalog\"") {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "gemma3:12b",
                        "message": {
                            "role": "assistant",
                            "content": json!({
                                "seam": "active_driver_cone",
                                "signal": "m3_pipe.out_bus",
                                "signals": ["m3_pipe.out_bus", "m3_pipe.stg1", "m3_pipe.uninit_src"],
                                "time": 20,
                                "panel": "cone"
                            }).to_string()
                        }
                    })
                    .to_string(),
                }
            } else {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "gemma3:12b",
                        "message": {
                            "role": "assistant",
                            "content": json!({
                                "answer": "m3_pipe.out_bus is driven by m3_pipe.stg1.",
                                "cited_signals": ["m3_pipe.out_bus", "m3_pipe.stg1"]
                            }).to_string()
                        }
                    })
                    .to_string(),
                }
            }
        }
        _ => unreachable!(),
    });

    let ai_bin = env!("CARGO_BIN_EXE_svrun-ai");
    let svrun_bin = ensure_svrun_binary(ai_bin);

    // 1. `svrun diagnose` delegation with `--what-if`, `--ui-out`, and `--json`
    let diag_out = Command::new(&svrun_bin)
        .env("SVRUN_AI_BIN", ai_bin)
        .args([
            "diagnose",
            sv_path.to_str().unwrap(),
            "--ollama-url",
            &server.url(),
            "--signal",
            "m3_pipe.out_bus",
            "--time",
            "20",
            "--what-if",
            "m3_pipe.uninit_src=4'd3",
            "--ui-out",
            ui_out_path.to_str().unwrap(),
            "--json",
        ])
        .output()
        .unwrap();
    assert_eq!(
        diag_out.status.code(),
        Some(i32::from(exit_code::OK)),
        "stderr: {}",
        String::from_utf8_lossy(&diag_out.stderr)
    );
    let diag_json: Value = serde_json::from_slice(&diag_out.stdout).unwrap();
    assert_eq!(diag_json["schema"], "svrun.ai_diagnose/1");
    assert_eq!(diag_json["what_if_verified"], true);
    assert!(ui_out_path.is_file());
    let ui_file_json: Value =
        serde_json::from_str(&std::fs::read_to_string(&ui_out_path).unwrap()).unwrap();
    assert_eq!(ui_file_json["schema"], "svrun.ui_state/1");

    // 2. `svrun-ai query --json`
    let query_out = Command::new(ai_bin)
        .args([
            "query",
            sv_path.to_str().unwrap(),
            "--ollama-url",
            &server.url(),
            "--ask",
            "Why is out_bus X?",
            "--json",
        ])
        .output()
        .unwrap();
    assert_eq!(query_out.status.code(), Some(i32::from(exit_code::OK)));
    let query_json: Value = serde_json::from_slice(&query_out.stdout).unwrap();
    assert_eq!(query_json["schema"], "svrun.ai_query/1");

    // 3. `svrun-ai ui-focus --json`
    let focus_out = Command::new(ai_bin)
        .args([
            "ui-focus",
            sv_path.to_str().unwrap(),
            "--ollama-url",
            &server.url(),
            "--ask",
            "Focus on out_bus cone",
            "--json",
        ])
        .output()
        .unwrap();
    assert_eq!(focus_out.status.code(), Some(i32::from(exit_code::OK)));
    let focus_json: Value = serde_json::from_slice(&focus_out.stdout).unwrap();
    assert_eq!(focus_json["schema"], "svrun.ui_state/1");

    // 4. Usage error emits `svrun.error/1` and exit code 2
    let err_out = Command::new(ai_bin)
        .args(["diagnose", "--https-nope", "--json"])
        .output()
        .unwrap();
    assert_eq!(err_out.status.code(), Some(i32::from(exit_code::USAGE)));
    let err_json: Value = serde_json::from_slice(&err_out.stdout).unwrap();
    assert_eq!(err_json["schema"], "svrun.error/1");
    assert_eq!(err_json["code"], "E_AI_USAGE");
}

#[test]
fn regression_pretty_json_lf_chunked_framing_and_trailer_limit() {
    let ws = TempWorkspace::new("remediation_http");
    let vcd_path = ws.write(
        "tiny.vcd",
        "$timescale 1ns $end\n$scope module top $end\n$var reg 4 ! out $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#10\nbxxxx !\n",
    );

    // 1. `\n\n`-terminated HTTP/1.0 headers + dual Content-Length/Transfer-Encoding: chunked + `0\r\n\r\n`
    //    sent in a single TCP write on `/api/tags`, followed by pretty-printed single JSON on `/api/chat`.
    let tags_json = default_tags_json();
    let tags_chunked_single_write = format!(
        "HTTP/1.0 200 OK\nContent-Type: application/json\nContent-Length: 99999\nTransfer-Encoding: gzip, chunked\n\n{:x}\r\n{}\r\n0\r\n\r\n",
        tags_json.len(),
        tags_json
    )
    .into_bytes();

    let pretty_chat_body = serde_json::to_string_pretty(&json!({
        "model": "qwen2.5vl:7b",
        "message": {
            "role": "assistant",
            "content": serde_json::to_string_pretty(&json!({
                "root_cause": "top.out becomes X at t=10",
                "explanation": "Sampled X on top.out.",
                "recommended_fix": "Drive top.out before t=10.",
                "confidence": "high",
                "cited_signals": ["top.out"]
            })).unwrap()
        },
        "done": true
    }))
    .unwrap();

    let server = MockServer::start(None, move |_idx, req| match req.target.as_str() {
        "/api/tags" => MockReply::RawBytes(tags_chunked_single_write.clone()),
        "/api/chat" => MockReply::Json {
            status: 200,
            body: pretty_chat_body.clone(),
        },
        _ => unreachable!(),
    });

    let ai_bin = env!("CARGO_BIN_EXE_svrun-ai");
    let out = Command::new(ai_bin)
        .args([
            "diagnose",
            "--vcd",
            vcd_path.to_str().unwrap(),
            "--ollama-url",
            &server.url(),
            "--json",
        ])
        .output()
        .unwrap();
    assert_eq!(
        out.status.code(),
        Some(i32::from(exit_code::OK)),
        "stderr: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    let diag_json: Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(diag_json["schema"], "svrun.ai_diagnose/1");
    assert_eq!(diag_json["root_cause"], "top.out becomes X at t=10");

    // 2. Unbounded chunked trailers (> 64 KiB) must be rejected with AiError::Protocol.
    let mut huge_trailer =
        b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n".to_vec();
    for _ in 0..1200 {
        huge_trailer.extend_from_slice(
            b"X-Overflow-Trailer: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n",
        );
    }
    huge_trailer.extend_from_slice(b"\r\n");

    let trailer_server = MockServer::start(Some(1), move |_idx, _req| {
        MockReply::RawBytes(huge_trailer.clone())
    });
    let client = OllamaClient::from_url(&trailer_server.url(), HttpTimeouts::default()).unwrap();
    let err = client.list_tags().unwrap_err();
    assert!(
        matches!(err, AiError::Protocol(ref m) if m.contains("trailers exceeded")),
        "unexpected error: {err:?}"
    );
}

#[test]
fn regression_long_path_260_signal_vcd_query_and_ui_focus_stay_under_prompt_budget() {
    let long_prefix = "subsys_cluster_tile_lane_unit_".repeat(9); // 270 chars
    let mut vcd = String::from("$timescale 1ns $end\n$scope module soc_top $end\n");
    for i in 0..260 {
        let _ = writeln!(vcd, "$var reg 8 s{i} {long_prefix}_{i:03} $end");
    }
    vcd.push_str("$upscope $end\n$enddefinitions $end\n#0\n");
    for i in 0..260 {
        let _ = writeln!(vcd, "b00000000 s{i}");
    }
    vcd.push_str("#10\nbxxxx s0\n");
    let db = WaveDb::from_vcd_str(&vcd).unwrap();
    assert_eq!(db.signal_count(), 260);
    let first_sig = format!("soc_top.{long_prefix}_000");

    let first_sig_clone = first_sig.clone();
    let server = MockServer::start(None, move |_idx, req| match req.target.as_str() {
        "/api/tags" => MockReply::Json {
            status: 200,
            body: default_tags_json(),
        },
        "/api/chat" => {
            let body: Value = serde_json::from_str(&req.body).unwrap();
            let usr = body["messages"][1]["content"].as_str().unwrap();
            let sys = body["messages"][0]["content"].as_str().unwrap();
            assert!(
                sys.len() + usr.len() <= MAX_PROMPT_BYTES,
                "prompt exceeded 32 KiB: {}",
                sys.len() + usr.len()
            );
            if usr.contains("\"catalog\"") {
                let usr_val: Value = serde_json::from_str(usr).unwrap();
                assert_eq!(usr_val["catalog"]["truncated"], true);
                let cat_sigs = usr_val["catalog"]["signals"].as_array().unwrap();
                assert_ne!(cat_sigs.len(), 0);
                assert!(cat_sigs.len() < 128);
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "gemma3:12b",
                        "message": {
                            "role": "assistant",
                            "content": json!({
                                "seam": "inspect_state",
                                "scope_or_glob": "soc_top",
                                "signal": first_sig_clone,
                                "signals": [first_sig_clone],
                                "time": 10,
                                "t_start": 0,
                                "t_end": 10,
                                "max_signals": 8,
                                "panel": "waveform"
                            }).to_string()
                        }
                    })
                    .to_string(),
                }
            } else {
                MockReply::Json {
                    status: 200,
                    body: json!({
                        "model": "gemma3:12b",
                        "message": {
                            "role": "assistant",
                            "content": json!({
                                "answer": format!("Inspected {first_sig_clone}."),
                                "cited_signals": [first_sig_clone]
                            }).to_string()
                        }
                    })
                    .to_string(),
                }
            }
        }
        _ => unreachable!(),
    });

    let companion = AiCompanion::from_config(AiConfig {
        ollama_url: server.url(),
        ..AiConfig::default()
    })
    .unwrap();

    let query_res =
        nl_query_wavedb(&companion, &db, &NlQueryRequest::new("Inspect long paths")).unwrap();
    assert!(query_res.prompt_bytes <= MAX_PROMPT_BYTES * 2);

    let mut ui = HeadlessUiBridge::new(None);
    let focus_res = populate_ui_from_nl(
        &companion,
        &db,
        &mut ui,
        &UiFocusRequest {
            question: Some("Focus on long-path signal".to_string()),
            ..UiFocusRequest::default()
        },
    )
    .unwrap();
    assert!(focus_res.prompt_bytes <= MAX_PROMPT_BYTES);
    assert_ne!(focus_res.ui_state.watched_signals.len(), 0);
}

#[test]
fn regression_triage_empty_port_rejected_and_max_time_honored() {
    let ws = TempWorkspace::new("remediation_triage");
    let ref_vcd = ws.write(
        "ref.vcd",
        "$timescale 1ns $end\n$scope module sc $end\n$var reg 4 ! out $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#10\nb0001 !\n",
    );
    let dut_vcd = ws.write(
        "dut.vcd",
        "$timescale 1ns $end\n$scope module rtl $end\n$var reg 4 ! out $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#10\nb0001 !\n",
    );

    let ai_bin = env!("CARGO_BIN_EXE_svrun-ai");

    // 1. `--port =rtl.out` and `--port sc.out=` must fail with exit code 2 (`E_AI_USAGE`).
    for bad_port in ["=rtl.out", "sc.out=", " = "] {
        let out = Command::new(ai_bin)
            .args([
                "triage",
                "--ref-vcd",
                ref_vcd.to_str().unwrap(),
                "--dut-vcd",
                dut_vcd.to_str().unwrap(),
                "--port",
                bad_port,
                "--json",
            ])
            .output()
            .unwrap();
        assert_eq!(
            out.status.code(),
            Some(i32::from(exit_code::USAGE)),
            "expected exit 2 for --port '{bad_port}', got {:?}, stdout: {}",
            out.status.code(),
            String::from_utf8_lossy(&out.stdout)
        );
        let err_json: Value = serde_json::from_slice(&out.stdout).unwrap();
        assert_eq!(err_json["schema"], "svrun.error/1");
        assert_eq!(err_json["code"], "E_AI_USAGE");
    }

    // 2. Direct API call with 0 compared ports (e.g. unresolved `--port` or disjoint auto-match)
    //    must fail with `AiError::InvalidUsage` instead of silently reporting `equivalent: true`.
    let ref_db = WaveDb::from_vcd_file(&ref_vcd).unwrap();
    let dut_db = WaveDb::from_vcd_file(&dut_vcd).unwrap();
    let dummy_server = MockServer::start(Some(0), |_idx, _req| unreachable!());
    let dummy_companion = AiCompanion::from_config(AiConfig {
        ollama_url: dummy_server.url(),
        ..AiConfig::default()
    })
    .unwrap();
    let zero_port_err = triage_divergence(
        &dummy_companion,
        &ref_db,
        &dut_db,
        &TriageRequest::default(),
    )
    .unwrap_err();
    assert!(matches!(zero_port_err, AiError::InvalidUsage(_)));

    // 3. `svrun-ai triage --ref-sv ... --dut-sv ... --max-time 20` honors `--max-time` (stops at t=20,
    //    before divergence at t=30).
    let ref_sv = ws.write(
        "ref_free.sv",
        "module t_top; logic clk = 0; logic [3:0] cnt = 0; always #5 clk = ~clk; always_ff @(posedge clk) cnt <= cnt + 4'd1; endmodule\n",
    );
    let dut_sv = ws.write(
        "dut_free.sv",
        "module t_top; logic clk = 0; logic [3:0] cnt = 0; always #5 clk = ~clk; always_ff @(posedge clk) cnt <= (cnt == 4'd2) ? 4'd9 : (cnt + 4'd1); endmodule\n",
    );
    let eq_server = MockServer::start(Some(0), |_idx, _req| unreachable!());
    let out = Command::new(ai_bin)
        .args([
            "triage",
            "--ref-sv",
            ref_sv.to_str().unwrap(),
            "--dut-sv",
            dut_sv.to_str().unwrap(),
            "--max-time",
            "20",
            "--ollama-url",
            &eq_server.url(),
            "--json",
        ])
        .output()
        .unwrap();
    assert_eq!(
        out.status.code(),
        Some(i32::from(exit_code::OK)),
        "stderr: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    let triage_json: Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(triage_json["schema"], "svrun.ai_triage/1");
    assert_eq!(triage_json["equivalent"], true);
    assert!(
        triage_json["evidence_packet"]["payload"]["compared_ports"]
            .as_u64()
            .unwrap()
            >= 1
    );
}

fn ensure_svrun_binary(ai_bin: &str) -> PathBuf {
    let ai_path = Path::new(ai_bin);
    if let Some(dir) = ai_path.parent() {
        let bin_name = if cfg!(windows) { "svrun.exe" } else { "svrun" };
        let sibling = dir.join(bin_name);
        if sibling.is_file() {
            return sibling;
        }
    }
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../..");
    let status = Command::new("cargo")
        .current_dir(&root)
        .args(["build", "-p", "svrun"])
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
