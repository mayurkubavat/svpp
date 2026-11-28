//! Rung 3 lockstep equivalence tests across all `SC_METHOD` E2E fixtures.
//!
//! Covers `CombAluRef`, `SyncFifoRef`, `PipelinedAluRef`, `RrArbiterRef`,
//! `WideCryptoCrcRef` (128-bit multi-delta), `CdcPulseSyncRef` (10ns:14ns dual-clock
//! + mid-cycle async reset + 4-state `sc_lv<8>`), `AxiLiteRegBankRef` (pin-to-TLM),
//! closed-loop `ScToSv` writeback, sub-tick `next_pending_time`, and `InvalidBinding`.

#![forbid(unsafe_code)]
#![allow(clippy::doc_lazy_continuation)]

#[cfg(not(svrun_has_systemc))]
mod stub_tests {
    use svrun::SimOptions;
    use svrun_sc::{run_lockstep, run_lockstep_with_setup, LockstepConfig, ScError};

    #[test]
    fn test_cosim_equivalence_stub_mode_returns_unsupported() {
        let mut cfg = LockstepConfig {
            sc_module_type: "CombAluRef".to_string(),
            ..LockstepConfig::default()
        };
        cfg.sim_options = SimOptions::from_source("stub.sv", "module top; endmodule", 10);

        let err = run_lockstep(&cfg).unwrap_err();
        assert_eq!(err.code(), "E_SC_UNSUPPORTED");
        assert!(matches!(err, ScError::Unsupported(_)));

        let err2 = run_lockstep_with_setup(&cfg, |_, _, _| Ok(())).unwrap_err();
        assert_eq!(err2.code(), "E_SC_UNSUPPORTED");
        assert!(matches!(err2, ScError::Unsupported(_)));
    }
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::path::PathBuf;
    use std::sync::{Mutex, PoisonError};

    use svrun::{Logic4, SimOptions, StopReason};
    use svrun_sc::{
        run_lockstep, run_lockstep_with_setup, BindingDirection, LockstepConfig, PortBindingSpec,
        QuantumKeeper, ScError, ScPortType,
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

    #[test]
    fn test_lockstep_comb_alu_clean() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_comb_alu",
                &["comb_alu/rtl/comb_alu_dut.sv", "comb_alu/tb/tb_comb_alu.sv"],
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
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(!res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Finished);
        assert!(res.sim_output.stdout.contains("PASS tb_comb_alu"));
        assert_eq!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        assert_eq!(res.evidence.schema, "svrun.evidence/1");
        assert!(
            res.evidence.warnings.is_empty(),
            "unexpected warnings: {:?}",
            res.evidence.warnings
        );
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces payload");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.t_div, None);
        assert_eq!(diff.compared_ports, 2);
        assert_eq!(diff.divergences, [] as [svrun_wavedb::DivergenceEntry; 0]);
        assert_eq!(
            diff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
    }

    #[test]
    fn test_lockstep_sync_fifo_clean() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_sync_fifo",
                &["sync_fifo/rtl/sync_fifo.sv", "sync_fifo/tb/tb_sync_fifo.sv"],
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
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("PASS tb_sync_fifo"));
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces payload");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.compared_ports, 4);
        assert_eq!(
            diff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
    }

    #[test]
    fn test_lockstep_pipelined_alu_signed_clean() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_pipelined_alu",
                &[
                    "pipelined_alu/rtl/pipelined_alu.sv",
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
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("PASS pipelined_alu"));
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces payload");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.compared_ports, 3);
    }

    #[test]
    fn test_lockstep_rr_arbiter_clean() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_rr_arbiter",
                &[
                    "rr_arbiter/rtl/rr_arbiter.sv",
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
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("PASS rr_arbiter"));
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces payload");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.compared_ports, 2);
    }

    #[test]
    fn test_lockstep_wide_crypto_crc_multi_delta_clean() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_wide_crypto_crc",
                &[
                    "wide_crypto_delta/rtl/wide_crypto_crc.sv",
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
                // `digest_out` carries 4-state X propagation in vector 3 (`sc_lv<128>`)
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
            clock_signal: None,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("PASS wide_crypto_crc"));
        assert!(res.sc_deltas > 4);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces payload");
        };
        assert!(
            diff.equivalent,
            "unexpected divergences: {:?}",
            diff.divergences
        );
        assert_eq!(diff.compared_ports, 2);
    }

    #[test]
    fn test_lockstep_cdc_async_rst_multiclk_clean() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_cdc_pulse_sync",
                &[
                    "cdc_async_rst_multiclk/rtl/cdc_pulse_sync.sv",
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
            // Multi-clock (10ns:14ns) + mid-cycle async reset at t=68ns requires tick-level comparison.
            clock_signal: None,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("PASS cdc_pulse_sync"));
        assert_eq!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces payload");
        };
        assert!(
            diff.equivalent,
            "unexpected divergences: {:?}",
            diff.divergences
        );
        assert_eq!(diff.compared_ports, 3);
    }

    #[test]
    fn test_lockstep_axi_lite_regbank_clean() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_axi_lite_regbank",
                &[
                    "axi_lite_regbank/rtl/axi_lite_regbank.sv",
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
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("PASS tb_axi_lite_regbank"));
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces payload");
        };
        assert!(
            diff.equivalent,
            "unexpected divergences: {:?}",
            diff.divergences
        );
        assert_eq!(diff.compared_ports, 8);
    }

    #[test]
    fn test_lockstep_closed_loop_sc_to_sv_subtick_and_invalid_binding() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);

        // 1. Invalid comparison port returns ScError::InvalidBinding cleanly.
        let bad_cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_comb_alu",
                &["comb_alu/rtl/comb_alu_dut.sv", "comb_alu/tb/tb_comb_alu.sv"],
                100,
            ),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            comparisons: vec![cmp("comb_alu_ref.nonexistent", "tb_comb_alu.u_dut.y", true)],
            ..LockstepConfig::default()
        };
        let err = run_lockstep(&bad_cfg).unwrap_err();
        assert_eq!(err.code(), "E_SC_INVALID_BINDING");
        assert!(matches!(err, ScError::InvalidBinding(_)));

        // 2. Closed-loop ScToSv writeback + sub-tick QuantumKeeper schedule_sync (div_ceil).
        let sv_src = r#"
module top;
    logic [31:0] a;
    logic [31:0] sc_y;
    initial begin
        a = 32'd10;
        #5;
        a = 32'd25;
        #20;
        $display("sc_y=%0d", sc_y);
        $finish;
    end
endmodule
"#;
        let mut sim_options = SimOptions::from_source("closed_loop.sv", sv_src, 100);
        sim_options.frontend.tops.push("top".to_string());
        let cfg = LockstepConfig {
            sim_options,
            sc_module_type: "SigTypesProbe".to_string(),
            sc_instance_name: "probe".to_string(),
            bindings: vec![
                bind_in("top.a", "in_u32", ScPortType::ScUint(32)),
                PortBindingSpec {
                    sv_path: "top.sc_y".to_string(),
                    sc_port: "out_u32".to_string(),
                    direction: BindingDirection::ScToSv,
                    port_type: ScPortType::ScUint(32),
                },
            ],
            ..LockstepConfig::default()
        };

        let res = run_lockstep_with_setup(&cfg, |rt, _bridge, _design| {
            // Schedule a sub-tick SystemC wakeup at 15_500 ps (must wake SV at tick 16 via div_ceil).
            let mut qk = QuantumKeeper::new(rt)?;
            qk.set(rt, 15_500)?;
            let scheduled = qk.schedule_sync(rt)?;
            assert_eq!(scheduled, Some(15_500));
            Ok(())
        })
        .unwrap();

        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("sc_y=26"));
        let sig_id = res.ref_wavedb.signal_id("top.sc_y").unwrap();
        let val_at_25 = res.ref_wavedb.value_at(sig_id, 25).unwrap();
        assert_eq!(val_at_25.to_u64(), Some(26));
        assert_eq!(Logic4::from_u64(32, false, 26).to_u64(), val_at_25.to_u64());
    }
}
