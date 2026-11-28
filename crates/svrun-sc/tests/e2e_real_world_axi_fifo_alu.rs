//! E2E Test Suite 6: Real-World Application Scenarios 1–3 (`T4-01`, `T4-02`, `T4-03`).
//!
//! Covers AXI4-Lite Register Bank (TLM-2.0 ↔ RTL), Synchronous FIFO with backpressure
//! and X-leakage, and 2-stage signed/unsigned Pipelined ALU.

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
fn real_world_axi_fifo_alu_stub_mode_returns_unsupported() {
    use svrun::SimOptions;
    use svrun_sc::{run_lockstep, LockstepConfig, ScError};

    let cfg = LockstepConfig {
        sim_options: SimOptions::from_source("stub.sv", "module top; endmodule", 10),
        sc_module_type: "AxiLiteRegBankRef".to_string(),
        ..LockstepConfig::default()
    };
    let err = run_lockstep(&cfg).unwrap_err();
    assert_eq!(err.code(), "E_SC_UNSUPPORTED");
    assert!(matches!(err, ScError::Unsupported(_)));
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::path::PathBuf;
    use std::sync::{Mutex, PoisonError};

    use svrun::{SimOptions, StopReason};
    use svrun_sc::{
        run_lockstep, BindingDirection, LockstepConfig, PortBindingSpec, ScPortType, ScRuntime,
    };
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

    /// [T4-01] AXI4-Lite Register Bank (TLM-2.0 ↔ RTL Co-Sim): clean equivalence + `BUG_AXIL_ALIAS` detection.
    #[test]
    fn t4_01_axi_lite_regbank_clean_and_bug_alias_detection() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |rtl_rel: &str, stop_on_divergence: bool| LockstepConfig {
            sim_options: sv_opts(
                "tb_axi_lite_regbank",
                &[rtl_rel, "axi_lite_regbank/tb/tb_axi_lite_regbank.sv"],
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
                cmp(
                    "axil_ref.awready",
                    "tb_axi_lite_regbank.u_dut.awready",
                    true,
                ),
                cmp("axil_ref.wready", "tb_axi_lite_regbank.u_dut.wready", true),
                cmp("axil_ref.bvalid", "tb_axi_lite_regbank.u_dut.bvalid", true),
                cmp("axil_ref.bresp", "tb_axi_lite_regbank.u_dut.bresp", true),
                cmp(
                    "axil_ref.arready",
                    "tb_axi_lite_regbank.u_dut.arready",
                    true,
                ),
                cmp("axil_ref.rvalid", "tb_axi_lite_regbank.u_dut.rvalid", true),
                cmp("axil_ref.rdata", "tb_axi_lite_regbank.u_dut.rdata", true),
                cmp("axil_ref.rresp", "tb_axi_lite_regbank.u_dut.rresp", true),
            ],
            clock_signal: Some("tb_axi_lite_regbank.clk".to_string()),
            stop_on_divergence,
            ..LockstepConfig::default()
        };

        let clean =
            run_lockstep(&mk_cfg("axi_lite_regbank/rtl/axi_lite_regbank.sv", false)).unwrap();
        assert!(!clean.sc_retired);
        assert!(!ScRuntime::last_teardown_retired());
        assert!(clean.sim_output.stdout.contains("PASS tb_axi_lite_regbank"));
        assert_eq!(clean.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(cdiff) = &clean.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(cdiff.equivalent);
        assert_eq!(cdiff.compared_ports, 8);

        let bug = run_lockstep(&mk_cfg(
            "axi_lite_regbank/rtl/axi_lite_regbank_bug.sv",
            true,
        ))
        .unwrap();
        assert!(bug.early_stop);
        let EvidencePayload::DiffTraces(bdiff) = &bug.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!bdiff.equivalent);
        assert!(bdiff.t_div.is_some());
        assert!(bdiff
            .divergences
            .iter()
            .any(|d| d.dut_signal == "tb_axi_lite_regbank.u_dut.rdata"));
        assert!(bdiff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("axi_lite_regbank_bug.sv"))));
    }

    /// [T4-02] Synchronous FIFO with backpressure & X-leakage (`sync_fifo` & `sync_fifo_xbug`).
    #[test]
    fn t4_02_sync_fifo_clean_and_x_leak_bug_detection() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |rtl_rel: &str, stop_on_x_guard: bool| LockstepConfig {
            sim_options: sv_opts(
                "tb_sync_fifo",
                &[rtl_rel, "sync_fifo/tb/tb_sync_fifo.sv"],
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
                cmp("sync_fifo_ref.full", "tb_sync_fifo.u_dut.full", true),
                cmp("sync_fifo_ref.empty", "tb_sync_fifo.u_dut.empty", true),
                cmp("sync_fifo_ref.count", "tb_sync_fifo.u_dut.count", true),
            ],
            clock_signal: Some("tb_sync_fifo.clk".to_string()),
            stop_on_x_guard,
            ..LockstepConfig::default()
        };

        let clean = run_lockstep(&mk_cfg("sync_fifo/rtl/sync_fifo.sv", false)).unwrap();
        assert!(!clean.sc_retired);
        assert!(clean.sim_output.stdout.contains("PASS tb_sync_fifo"));
        assert_eq!(clean.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(cdiff) = &clean.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(cdiff.equivalent);
        assert_eq!(cdiff.compared_ports, 4);

        let bug = run_lockstep(&mk_cfg("sync_fifo/rtl/sync_fifo_xbug.sv", true)).unwrap();
        assert!(bug.early_stop);
        assert_eq!(bug.sim_output.stop_reason, StopReason::Stopped);
        let EvidencePayload::DiffTraces(bdiff) = &bug.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!bdiff.equivalent);
        assert_ne!(
            bdiff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
        assert!(bdiff.x_guard_violations[0].has_x);
        assert_eq!(bdiff.x_guard_violations[0].xz_bit_count, 32);
        let xo = bdiff
            .x_origin_summary
            .as_ref()
            .expect("expected x_origin_summary");
        assert!(xo
            .origin_loc
            .as_deref()
            .is_some_and(|l| l.contains("sync_fifo_xbug.sv")));
    }

    /// [T4-03] Pipelined ALU (32/64-bit signed/unsigned + 1-cycle latency bypass bug).
    #[test]
    fn t4_03_pipelined_alu_clean_and_latency_bypass_bug() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |rtl_rel: &str, stop_on_divergence: bool| LockstepConfig {
            sim_options: sv_opts(
                "tb_pipelined_alu",
                &[rtl_rel, "pipelined_alu/tb/tb_pipelined_alu.sv"],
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
            stop_on_divergence,
            ..LockstepConfig::default()
        };

        let clean = run_lockstep(&mk_cfg("pipelined_alu/rtl/pipelined_alu.sv", false)).unwrap();
        assert!(!clean.sc_retired);
        assert!(clean.sim_output.stdout.contains("PASS pipelined_alu"));
        let EvidencePayload::DiffTraces(cdiff) = &clean.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(cdiff.equivalent);
        assert_eq!(cdiff.compared_ports, 3);

        let bug = run_lockstep(&mk_cfg("pipelined_alu/rtl/pipelined_alu_bug.sv", true)).unwrap();
        assert!(bug.early_stop);
        let EvidencePayload::DiffTraces(bdiff) = &bug.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!bdiff.equivalent);
        assert!(bdiff.t_div.is_some());
        assert!(bdiff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("pipelined_alu_bug.sv"))));
    }
}
