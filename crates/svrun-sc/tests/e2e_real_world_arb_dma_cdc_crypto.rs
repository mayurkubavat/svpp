//! E2E Test Suite 7: Real-World Application Scenarios 4–7 (`T4-04`, `T4-05`, `T4-06`, `T4-07`).
//!
//! Covers Multi-Master Round-Robin Arbiter (`WaveDb` + `svrun-ai` + `UiBridge`),
//! TLM-2.0 Quantum-Kept DMA Burst Peripheral (`DmaQuantumSystem`), Multi-Clock CDC +
//! Async-Reset Pulse Synchronizer, and 128-bit Multi-Delta Crypto/CRC Datapath.

#![forbid(unsafe_code)]
#![allow(
    clippy::doc_lazy_continuation,
    clippy::similar_names,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic
)]

#[cfg(not(svrun_has_systemc))]
#[test]
fn real_world_arb_dma_cdc_crypto_stub_mode_returns_unsupported() {
    use svrun::SimOptions;
    use svrun_sc::{run_lockstep, LockstepConfig, ScError};

    let cfg = LockstepConfig {
        sim_options: SimOptions::from_source("stub.sv", "module top; endmodule", 10),
        sc_module_type: "RrArbiterRef".to_string(),
        ..LockstepConfig::default()
    };
    let err = run_lockstep(&cfg).unwrap_err();
    assert_eq!(err.code(), "E_SC_UNSUPPORTED");
    assert!(matches!(err, ScError::Unsupported(_)));
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::io::{Read, Write};
    use std::net::{SocketAddr, TcpListener, TcpStream};
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::{Arc, Mutex, PoisonError};
    use std::thread;
    use std::time::Duration;

    use serde_json::json;
    use svrun::{AnnotationSeverity, HeadlessUiBridge, Logic4, SimOptions, StopReason, UiBridge};
    use svrun_ai::{triage_divergence_with_ui, AiCompanion, AiConfig, HttpTimeouts, TriageRequest};
    use svrun_sc::{
        run_lockstep, BindingDirection, LockstepConfig, PortBindingSpec, ScConfig, ScPortType,
        ScRuntime, SvrunScModuleBridge,
    };
    use svrun_wavedb::{EvidencePayload, PortMapping, TraceMapping};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    fn fixture_path(rel: &str) -> PathBuf {
        PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("tests/fixtures")
            .join(rel)
    }

    fn sv_opts(top: &str, files: &[&str], max_time: u64) -> SimOptions {
        let mut opts = SimOptions::default().with_top(top);
        opts.max_time = max_time;
        for f in files {
            opts = opts.with_file(fixture_path(f));
        }
        opts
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

    struct MockOllamaServer {
        addr: SocketAddr,
        shutdown: Arc<AtomicBool>,
        handle: Option<thread::JoinHandle<()>>,
    }

    impl MockOllamaServer {
        fn start(cone_loc: String) -> Self {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let addr = listener.local_addr().unwrap();
            let shutdown = Arc::new(AtomicBool::new(false));
            let shutdown_clone = Arc::clone(&shutdown);

            let handle = thread::spawn(move || {
                while !shutdown_clone.load(Ordering::SeqCst) {
                    let Ok((mut stream, _)) = listener.accept() else {
                        break;
                    };
                    if shutdown_clone.load(Ordering::SeqCst) {
                        break;
                    }
                    let mut buf = [0u8; 4096];
                    let n = stream.read(&mut buf).unwrap_or(0);
                    let req = String::from_utf8_lossy(&buf[..n]);
                    let body = if req.starts_with("GET /api/tags") {
                        json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string()
                    } else {
                        let inner = json!({
                            "classification": "rtl_bug",
                            "summary": format!("Arbiter pointer stall on tb_rr_arbiter.u_dut.gnt at {cone_loc}"),
                            "recommended_action": "Always advance ptr_q when grant occurs.",
                            "cited_locs": [cone_loc],
                            "cited_signals": ["tb_rr_arbiter.u_dut.gnt"]
                        });
                        json!({
                            "model": "qwen2.5-coder:7b",
                            "message": {"role": "assistant", "content": inner.to_string()},
                            "done": true
                        })
                        .to_string()
                    };
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = stream.write_all(resp.as_bytes());
                    let _ = stream.flush();
                }
            });

            Self {
                addr,
                shutdown,
                handle: Some(handle),
            }
        }

        fn url(&self) -> String {
            format!("http://{}", self.addr)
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

    /// [T4-04] Multi-Master Round-Robin Arbiter (`WaveDb` + `svrun-ai` + `HeadlessUiBridge`).
    #[test]
    fn t4_04_rr_arbiter_clean_and_bug_ai_ui_triage() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |rtl_rel: &str, stop_on_divergence: bool| LockstepConfig {
            sim_options: sv_opts(
                "tb_rr_arbiter",
                &[rtl_rel, "rr_arbiter/tb/tb_rr_arbiter.sv"],
                2_000,
            ),
            sc_module_type: "RrArbiterRef".to_string(),
            sc_instance_name: "rr_arbiter_ref".to_string(),
            bindings: vec![
                bind_in("tb_rr_arbiter.clk", "clk", ScPortType::Bool),
                bind_in("tb_rr_arbiter.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_rr_arbiter.req", "req", ScPortType::ScUint(4)),
                bind_in("tb_rr_arbiter.lock", "lock", ScPortType::Bool),
            ],
            comparisons: vec![
                cmp("rr_arbiter_ref.gnt", "tb_rr_arbiter.u_dut.gnt", true),
                cmp(
                    "rr_arbiter_ref.last_ptr",
                    "tb_rr_arbiter.u_dut.last_ptr",
                    true,
                ),
            ],
            clock_signal: Some("tb_rr_arbiter.clk".to_string()),
            stop_on_divergence,
            ..LockstepConfig::default()
        };

        let clean = run_lockstep(&mk_cfg("rr_arbiter/rtl/rr_arbiter.sv", false)).unwrap();
        assert!(!clean.sc_retired);
        assert!(clean.sim_output.stdout.contains("PASS rr_arbiter"));
        let EvidencePayload::DiffTraces(cdiff) = &clean.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(cdiff.equivalent);
        assert_eq!(cdiff.compared_ports, 2);

        let bug = run_lockstep(&mk_cfg("rr_arbiter/rtl/rr_arbiter_bug.sv", true)).unwrap();
        assert!(bug.early_stop);
        let EvidencePayload::DiffTraces(bdiff) = &bug.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!bdiff.equivalent);
        let t_div = bdiff.t_div.expect("expected t_div");
        assert!(bdiff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("rr_arbiter_bug.sv"))));
        let cone_loc = bdiff.local_causal_cone[0].loc.clone().unwrap();

        let server = MockOllamaServer::start(cone_loc);
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            timeouts: HttpTimeouts::default(),
            ..AiConfig::default()
        })
        .unwrap();
        let mut ui = HeadlessUiBridge::new(None);
        let triage = triage_divergence_with_ui(
            &companion,
            &bug.ref_wavedb,
            &bug.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: vec![
                        cmp("rr_arbiter_ref.gnt", "tb_rr_arbiter.u_dut.gnt", true),
                        cmp(
                            "rr_arbiter_ref.last_ptr",
                            "tb_rr_arbiter.u_dut.last_ptr",
                            true,
                        ),
                    ],
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: Some("tb_rr_arbiter.clk".to_string()),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui,
        )
        .unwrap();
        assert_eq!(triage.citations.unverified, [] as [String; 0]);
        let snap = ui.snapshot();
        assert_eq!(snap.viewport.cursor_primary, Some(t_div));
        assert!(snap
            .annotations
            .iter()
            .any(|a| a.severity == AnnotationSeverity::Error));
    }

    /// [T4-05] TLM-2.0 Quantum-Kept DMA Burst Controller: compare ONLY `done_irq` & `beats_done`,
    /// verify `last_word` at burst completion (`done_irq == 1` at `t=55, 85`), and catch `BUG_DMA_SHORT_BURST` at `T_div=45`.
    #[test]
    fn t4_05_dma_quantum_tlm_clean_and_bug_detection() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |rtl_rel: &str, stop_on_divergence: bool| LockstepConfig {
            sim_options: sv_opts(
                "tb_dma_burst_ctrl",
                &[rtl_rel, "dma_quantum_tlm/tb/tb_dma_burst_ctrl.sv"],
                2_000,
            ),
            sc_config: ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(40_000),
            },
            sc_module_type: "DmaQuantumSystem".to_string(),
            sc_instance_name: "dma_sys".to_string(),
            bindings: vec![
                bind_in("tb_dma_burst_ctrl.clk", "clk", ScPortType::Bool),
                bind_in("tb_dma_burst_ctrl.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_dma_burst_ctrl.start", "start", ScPortType::Bool),
                bind_in(
                    "tb_dma_burst_ctrl.base_addr",
                    "base_addr",
                    ScPortType::ScUint(32),
                ),
                bind_in("tb_dma_burst_ctrl.len", "len", ScPortType::ScUint(32)),
            ],
            // Compare ONLY `done_irq` and `beats_done` continuously (last_word deferred in quantum mode).
            comparisons: vec![
                cmp("dma_sys.done_irq", "tb_dma_burst_ctrl.u_dut.done_irq", true),
                cmp(
                    "dma_sys.beats_done",
                    "tb_dma_burst_ctrl.u_dut.beats_done",
                    true,
                ),
            ],
            clock_signal: Some("tb_dma_burst_ctrl.clk".to_string()),
            stop_on_divergence,
            ..LockstepConfig::default()
        };

        let clean = run_lockstep(&mk_cfg("dma_quantum_tlm/rtl/dma_burst_ctrl.sv", false)).unwrap();
        assert!(clean.sc_retired);
        assert!(ScRuntime::last_teardown_retired());
        assert!(clean.sim_output.stdout.contains("PASS dma_burst_ctrl"));
        let EvidencePayload::DiffTraces(cdiff) = &clean.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(cdiff.equivalent);
        assert_eq!(cdiff.compared_ports, 2);

        // Check `last_word` at burst completions (`done_irq == 1` at t=55 and t=85).
        let dut_lw = clean
            .dut_wavedb
            .signal_id("tb_dma_burst_ctrl.u_dut.last_word")
            .unwrap();
        assert_eq!(
            clean.dut_wavedb.value_at(dut_lw, 55).unwrap().to_u64(),
            Some(0xA500_002C)
        );
        assert_eq!(
            clean.dut_wavedb.value_at(dut_lw, 85).unwrap().to_u64(),
            Some(0xA500_0044)
        );

        // Also check SystemC `DmaQuantumSystem::last_word` directly at burst completion.
        {
            let mut rt = ScRuntime::new(ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(40_000),
            })
            .unwrap();
            let mut dma =
                SvrunScModuleBridge::attach(&mut rt, "DmaQuantumSystem", "dma_chk").unwrap();
            let clk = dma
                .bind_sc_port(&mut rt, "clk", BindingDirection::SvToSc, ScPortType::Bool)
                .unwrap();
            let rst_n = dma
                .bind_sc_port(&mut rt, "rst_n", BindingDirection::SvToSc, ScPortType::Bool)
                .unwrap();
            let start = dma
                .bind_sc_port(&mut rt, "start", BindingDirection::SvToSc, ScPortType::Bool)
                .unwrap();
            let base_addr = dma
                .bind_sc_port(
                    &mut rt,
                    "base_addr",
                    BindingDirection::SvToSc,
                    ScPortType::ScUint(32),
                )
                .unwrap();
            let len = dma
                .bind_sc_port(
                    &mut rt,
                    "len",
                    BindingDirection::SvToSc,
                    ScPortType::ScUint(32),
                )
                .unwrap();
            let last_word = dma
                .bind_sc_port(
                    &mut rt,
                    "last_word",
                    BindingDirection::ScToSv,
                    ScPortType::ScUint(32),
                )
                .unwrap();
            dma.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 0, 0, true)
                .unwrap();
            dma.write_port_logic4(&mut rt, rst_n, &Logic4::from_bool(false), 0, 0, true)
                .unwrap();
            dma.write_port_logic4(&mut rt, start, &Logic4::from_bool(false), 0, 0, true)
                .unwrap();
            dma.write_port_logic4(
                &mut rt,
                base_addr,
                &Logic4::from_u64(32, false, 0x20),
                0,
                0,
                true,
            )
            .unwrap();
            dma.write_port_logic4(&mut rt, len, &Logic4::from_u64(32, false, 4), 0, 0, true)
                .unwrap();
            rt.advance_to(8_000).unwrap();
            dma.write_port_logic4(&mut rt, rst_n, &Logic4::from_bool(true), 8, 0, false)
                .unwrap();
            rt.advance_to(10_000).unwrap();
            dma.write_port_logic4(&mut rt, start, &Logic4::from_bool(true), 10, 0, false)
                .unwrap();
            rt.advance_to(15_000).unwrap();
            dma.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 15, 0, false)
                .unwrap();
            while rt.step_delta().unwrap() {}
            rt.advance_to(20_000).unwrap();
            dma.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 20, 0, false)
                .unwrap();
            dma.write_port_logic4(&mut rt, start, &Logic4::from_bool(false), 20, 0, false)
                .unwrap();
            rt.advance_to(56_000).unwrap();
            while rt.step_delta().unwrap() {}
            assert_eq!(
                dma.read_port_logic4(&rt, last_word).unwrap().to_u64(),
                Some(0xA500_002C)
            );
        }

        let bug = run_lockstep(&mk_cfg("dma_quantum_tlm/rtl/dma_burst_ctrl_bug.sv", true)).unwrap();
        assert!(bug.early_stop);
        assert_eq!(bug.sim_output.stop_reason, StopReason::Stopped);
        let EvidencePayload::DiffTraces(bdiff) = &bug.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(bdiff.t_div, Some(45));
        assert!(bdiff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("dma_burst_ctrl_bug.sv"))));
    }

    /// [T4-06] Multi-Clock CDC (`10ns:14ns`) + Async-Reset Pulse Synchronizer (`clock_signal: None`).
    #[test]
    fn t4_06_cdc_async_rst_multiclk_clean_and_bug_detection() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |rtl_rel: &str| LockstepConfig {
            sim_options: sv_opts(
                "tb_cdc_pulse_sync",
                &[rtl_rel, "cdc_async_rst_multiclk/tb/tb_cdc_pulse_sync.sv"],
                2_000,
            ),
            sc_module_type: "CdcPulseSyncRef".to_string(),
            sc_instance_name: "cdc_pulse_sync_ref".to_string(),
            bindings: vec![
                bind_in("tb_cdc_pulse_sync.clk_a", "clk_a", ScPortType::Bool),
                bind_in("tb_cdc_pulse_sync.clk_b", "clk_b", ScPortType::Bool),
                bind_in("tb_cdc_pulse_sync.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_cdc_pulse_sync.pulse_in", "pulse_in", ScPortType::Bool),
                bind_in("tb_cdc_pulse_sync.data_in", "data_in", ScPortType::ScLv(8)),
            ],
            comparisons: vec![
                cmp(
                    "cdc_pulse_sync_ref.pulse_out",
                    "tb_cdc_pulse_sync.u_dut.pulse_out",
                    true,
                ),
                cmp(
                    "cdc_pulse_sync_ref.toggle_dbg",
                    "tb_cdc_pulse_sync.u_dut.toggle_dbg",
                    true,
                ),
                cmp(
                    "cdc_pulse_sync_ref.data_out",
                    "tb_cdc_pulse_sync.u_dut.data_out",
                    false,
                ),
            ],
            // Multi-clock (10ns:14ns) + mid-cycle async rst_n MUST use clock_signal: None.
            clock_signal: None,
            stop_on_divergence: false,
            ..LockstepConfig::default()
        };

        let clean = run_lockstep(&mk_cfg("cdc_async_rst_multiclk/rtl/cdc_pulse_sync.sv")).unwrap();
        assert!(!clean.sc_retired);
        assert!(clean.sim_output.stdout.contains("PASS cdc_pulse_sync"));
        assert_eq!(clean.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(cdiff) = &clean.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(cdiff.equivalent);
        assert_eq!(cdiff.compared_ports, 3);

        let bug =
            run_lockstep(&mk_cfg("cdc_async_rst_multiclk/rtl/cdc_pulse_sync_bug.sv")).unwrap();
        let EvidencePayload::DiffTraces(bdiff) = &bug.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!bdiff.equivalent);
        assert_eq!(bdiff.t_div, Some(0));

        let post_rst = svrun_wavedb::diff_traces(
            &bug.ref_wavedb,
            &bug.dut_wavedb,
            &TraceMapping {
                ports: mk_cfg("cdc_async_rst_multiclk/rtl/cdc_pulse_sync_bug.sv").comparisons,
                auto_match_by_name: false,
                t_start: 8,
                t_end: None,
                clock_signal: None,
                cone_depth: 4,
                max_tokens: 1_800,
            },
        );
        let EvidencePayload::DiffTraces(post_diff) = &post_rst.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!post_diff.equivalent);
        assert_eq!(post_diff.t_div, Some(68));
        assert!(post_diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("cdc_pulse_sync_bug.sv"))));
    }

    /// [T4-07] Delta-Cycle Comb/NBA Boundary & Wide 128-bit Crypto/CRC Datapath (`WideCryptoCrcRef`).
    #[test]
    fn t4_07_wide_crypto_delta_clean_and_msb_flip_bug() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |rtl_rel: &str, stop_on_divergence: bool, clock_signal: Option<String>| {
            LockstepConfig {
                sim_options: sv_opts(
                    "tb_wide_crypto_crc",
                    &[rtl_rel, "wide_crypto_delta/tb/tb_wide_crypto_crc.sv"],
                    2_000,
                ),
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
                comparisons: vec![
                    cmp(
                        "wide_crypto_crc_ref.digest_out",
                        "tb_wide_crypto_crc.u_dut.digest_out",
                        false,
                    ),
                    cmp(
                        "wide_crypto_crc_ref.delta_ack",
                        "tb_wide_crypto_crc.u_dut.delta_ack",
                        true,
                    ),
                ],
                clock_signal,
                stop_on_divergence,
                ..LockstepConfig::default()
            }
        };

        let clean = run_lockstep(&mk_cfg(
            "wide_crypto_delta/rtl/wide_crypto_crc.sv",
            false,
            None,
        ))
        .unwrap();
        assert!(!clean.sc_retired);
        assert!(clean.sim_output.stdout.contains("PASS wide_crypto_crc"));
        assert!(clean.sc_deltas > 4);
        assert_eq!(clean.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(cdiff) = &clean.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(cdiff.equivalent);
        assert_eq!(cdiff.compared_ports, 2);

        let bug = run_lockstep(&mk_cfg(
            "wide_crypto_delta/rtl/wide_crypto_crc_bug.sv",
            true,
            Some("tb_wide_crypto_crc.clk".to_string()),
        ))
        .unwrap();
        assert!(bug.early_stop);
        let EvidencePayload::DiffTraces(bdiff) = &bug.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!bdiff.equivalent);
        assert_eq!(bdiff.t_div, Some(15));
        assert!(bdiff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("wide_crypto_crc_bug.sv"))));
    }
}
