//! Rung 3 lockstep RTL divergence detection, `local_causal_cone`, `x_origin_summary`,
//! and SV→SC 2-state X-guard violation tests.

#![forbid(unsafe_code)]

#[cfg(not(svrun_has_systemc))]
#[test]
fn test_divergence_xguard_stub_mode() {
    assert!(!svrun_sc::systemc_available());
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::path::PathBuf;
    use std::sync::{Mutex, PoisonError};

    use svrun::{SimOptions, StopReason};
    use svrun_sc::{run_lockstep, BindingDirection, LockstepConfig, PortBindingSpec, ScPortType};
    use svrun_wavedb::{EvidencePayload, PortMapping};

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

    fn comb_alu_bug_config(stop_on_divergence: bool) -> LockstepConfig {
        LockstepConfig {
            sim_options: sv_opts(
                "tb_comb_alu",
                &[
                    "comb_alu/rtl/comb_alu_dut_bug.sv",
                    "comb_alu/tb/tb_comb_alu.sv",
                ],
                1_000,
            ),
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
            stop_on_divergence,
            ..LockstepConfig::default()
        }
    }

    #[test]
    fn test_comb_alu_bug_t_div_and_causal_cone() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_bug_config(false)).unwrap();
        assert!(!res.sc_retired);
        assert!(!res.early_stop);
        assert_eq!(res.evidence.schema, "svrun.evidence/1");

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(55));
        assert!(diff
            .divergences
            .iter()
            .any(|d| d.dut_signal == "tb_comb_alu.u_dut.y"));
        assert_ne!(
            diff.local_causal_cone,
            [] as [svrun_wavedb::DriverConeNode; 0]
        );
        assert!(
            diff.local_causal_cone.iter().any(|n| n
                .loc
                .as_deref()
                .is_some_and(|l| l.contains("comb_alu_dut_bug.sv"))),
            "expected comb_alu_dut_bug.sv in cone: {:?}",
            diff.local_causal_cone
        );
    }

    #[test]
    fn test_comb_alu_bug_stop_on_divergence_early_exit() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_bug_config(true)).unwrap();
        assert!(!res.sc_retired);
        assert!(res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Stopped);
        assert_eq!(res.sim_output.end_time, 55);

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(55));
        assert_ne!(
            diff.local_causal_cone,
            [] as [svrun_wavedb::DriverConeNode; 0]
        );
    }

    #[test]
    fn test_pipelined_alu_bug_t_div_and_cone() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_pipelined_alu",
                &[
                    "pipelined_alu/rtl/pipelined_alu_bug.sv",
                    "pipelined_alu/tb/tb_pipelined_alu.sv",
                ],
                5_000,
            ),
            sc_module_type: "PipelinedAluRef".to_string(),
            sc_instance_name: "pipelined_alu_ref".to_string(),
            bindings: vec![
                bind_in("tb_pipelined_alu.clk", "clk", ScPortType::Bool),
                bind_in("tb_pipelined_alu.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_pipelined_alu.valid_in", "valid_in", ScPortType::Bool),
                bind_in("tb_pipelined_alu.op", "op", ScPortType::ScUint(3)),
                bind_in("tb_pipelined_alu.a", "a", ScPortType::ScInt(32)),
                bind_in("tb_pipelined_alu.b", "b", ScPortType::ScInt(32)),
            ],
            comparisons: vec![
                cmp(
                    "pipelined_alu_ref.valid_out",
                    "tb_pipelined_alu.u_dut.valid_out",
                    true,
                ),
                cmp("pipelined_alu_ref.res", "tb_pipelined_alu.u_dut.res", true),
                cmp("pipelined_alu_ref.ovf", "tb_pipelined_alu.u_dut.ovf", true),
            ],
            clock_signal: Some("tb_pipelined_alu.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(res.early_stop);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert!(diff.t_div.is_some());
        assert!(diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("pipelined_alu_bug.sv"))));
    }

    #[test]
    fn test_rr_arbiter_bug_t_div_and_cone() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_rr_arbiter",
                &[
                    "rr_arbiter/rtl/rr_arbiter_bug.sv",
                    "rr_arbiter/tb/tb_rr_arbiter.sv",
                ],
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
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(res.early_stop);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert!(diff.t_div.is_some());
        assert!(diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("rr_arbiter_bug.sv"))));
    }

    #[test]
    fn test_wide_crypto_crc_bug_t_div_and_cone() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_wide_crypto_crc",
                &[
                    "wide_crypto_delta/rtl/wide_crypto_crc_bug.sv",
                    "wide_crypto_delta/tb/tb_wide_crypto_crc.sv",
                ],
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
            clock_signal: Some("tb_wide_crypto_crc.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(res.early_stop);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(15));
        assert!(diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("wide_crypto_crc_bug.sv"))));
    }

    #[test]
    fn test_axi_lite_regbank_bug_t_div_and_cone() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_axi_lite_regbank",
                &[
                    "axi_lite_regbank/rtl/axi_lite_regbank_bug.sv",
                    "axi_lite_regbank/tb/tb_axi_lite_regbank.sv",
                ],
                5_000,
            ),
            sc_module_type: "AxiLiteRegBankRef".to_string(),
            sc_instance_name: "axil_ref".to_string(),
            bindings: vec![
                bind_in("tb_axi_lite_regbank.clk", "clk", ScPortType::Bool),
                bind_in("tb_axi_lite_regbank.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_axi_lite_regbank.awvalid", "awvalid", ScPortType::Bool),
                bind_in(
                    "tb_axi_lite_regbank.awaddr",
                    "awaddr",
                    ScPortType::ScUint(32),
                ),
                bind_in("tb_axi_lite_regbank.wvalid", "wvalid", ScPortType::Bool),
                bind_in("tb_axi_lite_regbank.wdata", "wdata", ScPortType::ScUint(32)),
                bind_in("tb_axi_lite_regbank.wstrb", "wstrb", ScPortType::ScUint(4)),
                bind_in("tb_axi_lite_regbank.bready", "bready", ScPortType::Bool),
                bind_in("tb_axi_lite_regbank.arvalid", "arvalid", ScPortType::Bool),
                bind_in(
                    "tb_axi_lite_regbank.araddr",
                    "araddr",
                    ScPortType::ScUint(32),
                ),
                bind_in("tb_axi_lite_regbank.rready", "rready", ScPortType::Bool),
            ],
            comparisons: vec![
                cmp("axil_ref.bvalid", "tb_axi_lite_regbank.u_dut.bvalid", true),
                cmp("axil_ref.rvalid", "tb_axi_lite_regbank.u_dut.rvalid", true),
                cmp("axil_ref.rdata", "tb_axi_lite_regbank.u_dut.rdata", true),
                cmp("axil_ref.rresp", "tb_axi_lite_regbank.u_dut.rresp", true),
            ],
            clock_signal: Some("tb_axi_lite_regbank.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(res.early_stop);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert!(diff.t_div.is_some());
        assert!(diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("axi_lite_regbank_bug.sv"))));
    }

    #[test]
    fn test_cdc_async_rst_bug_missing_async_reset_and_mid_cycle_t_div_68() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_cdc_pulse_sync",
                &[
                    "cdc_async_rst_multiclk/rtl/cdc_pulse_sync_bug.sv",
                    "cdc_async_rst_multiclk/tb/tb_cdc_pulse_sync.sv",
                ],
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
            clock_signal: None,
            stop_on_divergence: false,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.early_stop);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        // Before the first clk_a posedge at t=5, missing async reset leaves toggle_dbg = 1'bx at t=0.
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(0));
        assert!(diff
            .divergences
            .iter()
            .any(|d| d.dut_signal == "tb_cdc_pulse_sync.u_dut.toggle_dbg"));

        // After synchronous reset settles at clk_a posedge (t=5), mid-cycle rst_n=0 at t=68
        // immediately clears C++ CdcPulseSyncRef while RTL holds toggle_dbg=1 until t=75.
        let post_reset_pkt = svrun_wavedb::diff_traces(
            &res.ref_wavedb,
            &res.dut_wavedb,
            &svrun_wavedb::TraceMapping {
                ports: cfg.comparisons.clone(),
                auto_match_by_name: false,
                t_start: 8,
                t_end: None,
                clock_signal: None,
                cone_depth: 4,
                max_tokens: 1_800,
            },
        );
        let EvidencePayload::DiffTraces(post_diff) = &post_reset_pkt.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!post_diff.equivalent);
        assert_eq!(post_diff.t_div, Some(68));
        assert!(post_diff
            .divergences
            .iter()
            .any(|d| d.dut_signal == "tb_cdc_pulse_sync.u_dut.toggle_dbg"));
        assert!(post_diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("cdc_pulse_sync_bug.sv"))));
    }

    #[test]
    fn test_sync_fifo_xbug_captures_xguard_and_x_origin() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_sync_fifo",
                &[
                    "sync_fifo/rtl/sync_fifo_xbug.sv",
                    "sync_fifo/tb/tb_sync_fifo.sv",
                ],
                2_000,
            ),
            sc_module_type: "SyncFifoRef".to_string(),
            sc_instance_name: "sync_fifo_ref".to_string(),
            bindings: vec![
                bind_in("tb_sync_fifo.clk", "clk", ScPortType::Bool),
                bind_in("tb_sync_fifo.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_sync_fifo.wr_en", "wr_en", ScPortType::Bool),
                bind_in("tb_sync_fifo.rd_en", "rd_en", ScPortType::Bool),
                bind_in("tb_sync_fifo.din", "din", ScPortType::ScUint(32)),
            ],
            comparisons: vec![
                cmp("sync_fifo_ref.dout", "tb_sync_fifo.u_dut.dout", true),
                cmp("sync_fifo_ref.empty", "tb_sync_fifo.u_dut.empty", true),
            ],
            clock_signal: Some("tb_sync_fifo.clk".to_string()),
            stop_on_x_guard: true,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Stopped);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_ne!(
            diff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
        assert!(diff.x_guard_violations[0].has_x);
        assert_eq!(diff.x_guard_violations[0].xz_bit_count, 32);
        let x_origin = diff
            .x_origin_summary
            .as_ref()
            .expect("expected x_origin_summary");
        assert!(
            x_origin
                .origin_loc
                .as_deref()
                .is_some_and(|l| l.contains("sync_fifo_xbug.sv")),
            "unexpected x_origin: {x_origin:?}"
        );
    }

    #[test]
    fn test_x_sink_consumer_runtime_sv_to_sc_xguard_and_stop() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_x_pipe",
                &[
                    "x_leak_guard/rtl/x_pipe_dut.sv",
                    "x_leak_guard/tb/tb_x_pipe.sv",
                ],
                1_000,
            ),
            sc_module_type: "XSinkConsumer".to_string(),
            sc_instance_name: "sink".to_string(),
            bindings: vec![bind_in(
                "tb_x_pipe.u_dut.rtl_bus",
                "bus_in",
                ScPortType::ScUint(8),
            )],
            stop_on_x_guard: true,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Stopped);
        assert_ne!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let ev = &res.x_guard_events[0];
        assert_eq!(ev.signal_path, "tb_x_pipe.u_dut.rtl_bus");
        assert_eq!(ev.sc_port, "bus_in");
        assert!(ev.has_x);
        assert_eq!(ev.xz_bit_count, 8);

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(ev.time));
        assert_ne!(
            diff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
        assert_ne!(
            diff.local_causal_cone,
            [] as [svrun_wavedb::DriverConeNode; 0]
        );
        let xo = diff
            .x_origin_summary
            .as_ref()
            .expect("expected merged x_origin_summary");
        assert!(xo
            .origin_loc
            .as_deref()
            .is_some_and(|l| l.contains("x_pipe_dut.sv")));
    }

    #[test]
    fn test_earlier_value_divergence_then_later_sv_to_sc_xguard_stays_scoped_to_t_div() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv_src = r"
module top;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    logic        zero;

    initial begin
        a = 32'd5;
        b = 32'd3;
        op = 3'd0;
        y = 32'd8;
        zero = 1'b0;
        #15;
        y = 32'd9999;
        #10;
        b = 32'hxxxx_0001;
        #10;
        $finish;
    end
endmodule
";
        let cfg = LockstepConfig {
            sim_options: SimOptions::from_source("xguard_after_div.sv", sv_src, 100),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![
                cmp("comb_alu_ref.y", "top.y", true),
                cmp("comb_alu_ref.zero", "top.zero", true),
            ],
            clock_signal: None,
            stop_on_divergence: false,
            stop_on_x_guard: false,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(!res.early_stop);
        assert_eq!(res.x_guard_events.len(), 1);
        assert_eq!(res.x_guard_events[0].time, 25);
        assert_eq!(res.x_guard_events[0].signal_path, "top.b");
        assert!(res.x_guard_events[0].has_x);
        assert_eq!(res.x_guard_events[0].xz_bit_count, 16);

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(15));
        assert!(
            diff.x_guard_violations.is_empty(),
            "post-t_div XGuardEvent at t=25 must not leak into diff.x_guard_violations when t_div=15: {:?}",
            diff.x_guard_violations
        );
        assert_eq!(
            diff.x_origin_summary, None,
            "post-t_div XGuardEvent at t=25 must not populate x_origin_summary when t_div=15"
        );
    }

    #[test]
    fn test_sv_to_sc_delta_glitch_xguard_without_postponed_x_keeps_x_origin_none() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv_src = r"
module top;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    logic        zero;

    initial begin
        a = 32'd5;
        b = 32'd3;
        op = 3'd0;
        y = 32'd8;
        zero = 1'b0;
        #25;
        b = 32'hxxxx_0001;
        #0;
        b = 32'h0000_0001;
        y = 32'd6;
        #10;
        $finish;
    end
endmodule
";
        let cfg = LockstepConfig {
            sim_options: SimOptions::from_source("xguard_delta_glitch.sv", sv_src, 100),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![
                cmp("comb_alu_ref.y", "top.y", true),
                cmp("comb_alu_ref.zero", "top.zero", true),
            ],
            clock_signal: None,
            stop_on_divergence: false,
            stop_on_x_guard: false,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(25));
        assert!(diff
            .x_guard_violations
            .iter()
            .any(|v| v.time == 25 && v.dut_signal == "top.b" && v.has_x));
        assert_eq!(
            diff.x_origin_summary, None,
            "expected None when xo.found is false at Postponed t=25"
        );
    }
}
