//! Tier 5 Adversarial Hardening E2E Suite (`G1`–`G9` + `probe4a`).
//!
//! Covers all Gap Report regressions and boundary/fault-injection cases across
//! `svrun-sc`, `svrun-wavedb`, `svrun-ai`, and SystemC 3.0 / TLM-2.0.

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
fn t5_stub_mode_tier5_surfaces_report_unsupported() {
    use svrun::SimOptions;
    use svrun_sc::{
        run_lockstep, systemc_available, LockstepConfig, ScConfig, ScError, ScRuntime, TlmTxn,
    };

    assert!(!systemc_available());
    assert!(matches!(
        ScRuntime::new(ScConfig::default()),
        Err(ScError::Unsupported(_))
    ));
    let cfg = LockstepConfig {
        sc_module_type: "CombAluRef".to_string(),
        sim_options: SimOptions::from_source("stub.sv", "module top; endmodule", 10),
        ..LockstepConfig::default()
    };
    assert!(matches!(run_lockstep(&cfg), Err(ScError::Unsupported(_))));

    let txn = TlmTxn::write(0, vec![1, 2])
        .with_byte_enable(vec![0xff])
        .with_streaming_width(0);
    assert_eq!(txn.streaming_width, Some(0));
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::cell::RefCell;
    use std::path::PathBuf;
    use std::rc::Rc;
    use std::sync::{Mutex, PoisonError};

    use svrun::{sync_ui_from_evidence, HeadlessUiBridge, SimOptions, StopReason};
    use svrun_ai::compute_t_div_hash;
    use svrun_sc::{
        run_lockstep, test_probes, BindingDirection, LockstepConfig, PortBindingSpec, ScConfig,
        ScError, ScPortType, ScRuntime, ScSeverity, TlmCmd, TlmInitiatorBridge, TlmStatus,
        TlmTargetBridge, TlmTxn,
    };
    use svrun_wavedb::{EvidencePayload, PortMapping};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    fn fixture_path(rel: &str) -> PathBuf {
        PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("tests/fixtures")
            .join(rel)
    }

    fn bind_in(sv_path: &str, sc_port: &str, port_type: ScPortType) -> PortBindingSpec {
        PortBindingSpec {
            sv_path: sv_path.to_string(),
            sc_port: sc_port.to_string(),
            direction: BindingDirection::SvToSc,
            port_type,
        }
    }

    fn bind_out(sv_path: &str, sc_port: &str, port_type: ScPortType) -> PortBindingSpec {
        PortBindingSpec {
            sv_path: sv_path.to_string(),
            sc_port: sc_port.to_string(),
            direction: BindingDirection::ScToSv,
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

    /// [T5-G1] `merge_x_guard_events` must NOT emit duplicate `XGuardViolation` entries
    /// when an `SvToSc` input is also present in `comparisons` with `is_two_state_ref: true`.
    #[test]
    fn t5_g1_merge_x_guard_no_duplicate_when_sv2sc_in_comparisons() {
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
        b = 32'hxxxx_0001;
        #10;
        $finish;
    end
endmodule
";
        let cfg = LockstepConfig {
            sim_options: SimOptions::from_source("t5_g1.sv", sv_src, 50),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![
                cmp("comb_alu_ref.y", "top.y", true),
                cmp("comb_alu_ref.b", "top.b", true),
            ],
            stop_on_x_guard: false,
            stop_on_divergence: false,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        let b_viols: Vec<_> = diff
            .x_guard_violations
            .iter()
            .filter(|v| v.dut_signal == "top.b" && v.time == 15)
            .collect();
        assert_eq!(
            b_viols.len(),
            1,
            "expected exactly 1 deduplicated XGuardViolation at t=15, got {b_viols:?}"
        );
        assert_eq!(b_viols[0].ref_signal, "comb_alu_ref.b");
    }

    /// [T5-G2] Earlier `SvToSc` `XGuardEvent` (`t=10`) lowering `diff.t_div` from `25` -> `10`
    /// reconciles `diff.divergences` and downstream `svrun_ai::compute_t_div_hash`.
    #[test]
    fn t5_g2_earlier_sv2sc_xguard_reconciles_divergences_and_t_div_hash() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv_src = r"
module top;
    logic        clk;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    logic        zero;

    initial begin
        clk = 1'b0;
        a = 32'd2;
        b = 32'd3;
        op = 3'd0;
        y = 32'd5;
        zero = 1'b0;
        #10;
        b = 32'hxxxx_0001; // t=10: SvToSc X-guard between clk edges
        #4;
        b = 32'd3; // t=14: restored before posedge at t=15
        #1;
        clk = 1'b1; // t=15: posedge, y == comb_alu_ref.y (5)
        #5;
        clk = 1'b0; // t=20
        #5;
        y = 32'd9999; // t=25: posedge, output diverges
        clk = 1'b1;
        #10;
        $finish;
    end
endmodule
";
        let cfg = LockstepConfig {
            sim_options: SimOptions::from_source("t5_g2.sv", sv_src, 50),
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
            clock_signal: Some("top.clk".to_string()),
            stop_on_x_guard: false,
            stop_on_divergence: false,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(10));
        assert!(
            diff.divergences.iter().all(|d| d.time == 10),
            "divergences must not retain stale entries > t_div (10): {:?}",
            diff.divergences
        );
        assert!(
            diff.divergences
                .iter()
                .any(|d| d.time == 10 && d.dut_signal == "top.b" && d.x_guard_violated),
            "expected causal x_guard_violated DivergenceEntry at t=10: {:?}",
            diff.divergences
        );

        let div_tuples: Vec<(String, String, bool)> = diff
            .divergences
            .iter()
            .map(|d| {
                (
                    d.ref_signal.clone(),
                    d.dut_signal.clone(),
                    d.x_guard_violated,
                )
            })
            .collect();
        let h = compute_t_div_hash(diff.t_div, &div_tuples);
        assert_ne!(h, "0x0000000000000000");
    }

    /// [T5-G3] `run_lockstep` + `diff_traces` and `LockstepPhaseHook` (`stop_on_divergence`)
    /// agree on ignoring intra-timestep 0-delay clock glitches (`0 -> 1 -> 0` where Postponed `clk == 0`).
    #[test]
    fn t5_g3_lockstep_and_diff_traces_ignore_zero_delay_clock_glitch() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv_src = r"
module top;
    logic        glitch_trig;
    logic        clk;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    logic        zero;

    always @(*) clk = glitch_trig;

    initial begin
        glitch_trig = 1'b0;
        a = 32'd2;
        b = 32'd3;
        op = 3'd0;
        y = 32'd5;
        zero = 1'b0;
        #15;
        y = 32'd999; // transient mismatch during 0-delay clock glitch
        glitch_trig = 1'b1;
        glitch_trig <= 1'b0; // settles back to clk == 0 at Postponed t=15
        #10;
        y = 32'd5; // matches comb_alu_ref.y at real posedge t=25
        glitch_trig = 1'b1;
        #10;
        $finish;
    end
endmodule
";
        let cfg = LockstepConfig {
            sim_options: SimOptions::from_source("t5_g3.sv", sv_src, 50),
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
            clock_signal: Some("top.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(!res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Finished);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(
            diff.equivalent,
            "0-delay clock glitch must not cause false divergence: {diff:?}"
        );
        assert_eq!(diff.t_div, None);
    }

    /// [T5-G5A] `advance_to` enforces `max_sc_deltas` even on timed SystemC events at `t > 0`.
    #[test]
    fn t5_g5_timed_delta_limit_enforced_during_advance_to() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            rt.set_max_deltas(250).unwrap();
            let _probe = test_probes::attach_timed_delta_loop(&mut rt, 1_000).unwrap();

            let err = rt.advance_to(2_000).unwrap_err();
            match err {
                ScError::DeltaLimitExceeded {
                    time_ps,
                    max_deltas,
                } => {
                    assert_eq!(time_ps, 1_000);
                    assert_eq!(max_deltas, 250);
                }
                other => panic!("expected ScError::DeltaLimitExceeded, got {other:?}"),
            }
        }
        assert!(!ScRuntime::last_teardown_retired());
    }

    /// [T5-G5B] Timed wakeup (`DmaQuantumSystem` `qk.sync()` at `t=55`) + simultaneous SV `rst_n=0` at `t=55`.
    #[test]
    fn t5_g5_timed_wakeup_and_sv_reset_at_same_timestamp() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let tb_src = r"
module tb_dma_rst55;
    logic        clk = 1'b0;
    logic        rst_n = 1'b0;
    logic        start = 1'b0;
    logic [31:0] base_addr = 32'h0;
    logic [31:0] len = 32'h0;
    logic        done_irq;
    logic [31:0] beats_done;
    logic [31:0] last_word;

    always #5 clk = ~clk;

    dma_burst_ctrl u_dut (
        .clk(clk),
        .rst_n(rst_n),
        .start(start),
        .base_addr(base_addr),
        .len(len),
        .done_irq(done_irq),
        .beats_done(beats_done),
        .last_word(last_word)
    );

    initial begin
        #8 rst_n = 1'b1;
        #2 start = 1'b1; base_addr = 32'h20; len = 32'd4;
        #10 start = 1'b0;
        #35 rst_n = 1'b0; // t=55: same timestamp as DmaQuantumSystem qk.sync() wakeup!
        #10 $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("tb_dma_rst55.sv", tb_src, 200)
            .with_file(fixture_path("dma_quantum_tlm/rtl/dma_burst_ctrl.sv"));
        opts.frontend.tops.push("tb_dma_rst55".to_string());

        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_config: ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(40_000),
            },
            sc_module_type: "DmaQuantumSystem".to_string(),
            sc_instance_name: "dma_sys".to_string(),
            bindings: vec![
                bind_in("tb_dma_rst55.clk", "clk", ScPortType::Bool),
                bind_in("tb_dma_rst55.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_dma_rst55.start", "start", ScPortType::Bool),
                bind_in(
                    "tb_dma_rst55.base_addr",
                    "base_addr",
                    ScPortType::ScUint(32),
                ),
                bind_in("tb_dma_rst55.len", "len", ScPortType::ScUint(32)),
            ],
            comparisons: vec![
                cmp("dma_sys.done_irq", "tb_dma_rst55.u_dut.done_irq", true),
                cmp("dma_sys.beats_done", "tb_dma_rst55.u_dut.beats_done", true),
            ],
            clock_signal: Some("tb_dma_rst55.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        })
        .unwrap();

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(
            diff.equivalent,
            "simultaneous qk.sync() + rst_n=0 at t=55 must settle equivalently: {diff:?}"
        );
    }

    /// [T5-G6] `SC_FATAL` report marks `rt.is_stopped() == true` and causes subsequent
    /// `elaborate()`, `step_delta()`, `advance_to()`, and `b_transport()` to fail fast.
    #[test]
    fn t5_g6_fatal_report_marks_stopped_and_subsequent_ops_fail_fast() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _target = TlmTargetBridge::attach_handler(&mut rt, "t5_g6_tgt", |txn| {
            txn.status = TlmStatus::Ok;
        })
        .unwrap();
        let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "t5_g6_tgt").unwrap();
        let _probe = test_probes::attach_fatal_report(&mut rt, true, true).unwrap();
        rt.elaborate().unwrap();
        assert!(!rt.is_stopped());

        let err = rt.advance_to(2_000).unwrap_err();
        assert!(
            matches!(
                err,
                ScError::Report {
                    severity: ScSeverity::Fatal,
                    ..
                }
            ),
            "expected Fatal report, got {err:?}"
        );

        assert!(
            rt.is_stopped(),
            "runtime must report is_stopped() == true after SC_FATAL"
        );
        assert!(matches!(rt.elaborate(), Err(ScError::Stopped)));
        assert!(matches!(rt.step_delta(), Err(ScError::Stopped)));
        assert!(matches!(rt.advance_to(3_000), Err(ScError::Stopped)));

        let mut txn = TlmTxn::write(0, vec![1, 2, 3, 4]);
        assert!(matches!(
            init.b_transport(&mut rt, &mut txn),
            Err(ScError::Stopped)
        ));
    }

    /// [T5-G7] Comparison bit-width mismatches reject cleanly (`InvalidBinding`), and
    /// `stop_on_divergence: true` validates/auto-populates empty `comparisons`.
    #[test]
    fn t5_g7_comparison_width_mismatch_and_stop_on_divergence_empty_comparisons() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);

        // 1. Bound 3-bit `op` compared against 32-bit `top.wide_op` must reject with InvalidBinding.
        let sv_mismatch = r"
module top;
    logic [31:0] a, b, wide_op;
    logic [2:0]  op;
    initial begin
        a = 32'd1;
        b = 32'd2;
        op = 3'd5;
        wide_op = 32'd5;
        #10 $finish;
    end
endmodule
";
        let err_width = run_lockstep(&LockstepConfig {
            sim_options: SimOptions::from_source("t5_g7_w.sv", sv_mismatch, 50),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("comb_alu_ref.op", "top.wide_op", true)],
            ..LockstepConfig::default()
        })
        .unwrap_err();
        assert_eq!(err_width.code(), "E_SC_INVALID_BINDING");

        // 2. `stop_on_divergence: true` with empty comparisons and NO ScToSv bindings fails fast.
        let sv_empty_cmp = r"
module top;
    logic [31:0] a, b;
    logic [2:0]  op;
    initial begin
        a = 32'd1; b = 32'd2; op = 3'd0;
        #10 $finish;
    end
endmodule
";
        let err_empty = run_lockstep(&LockstepConfig {
            sim_options: SimOptions::from_source("t5_g7_empty.sv", sv_empty_cmp, 50),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: Vec::new(),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        })
        .unwrap_err();
        assert_eq!(err_empty.code(), "E_SC_INVALID_CONFIG");

        // 3. `stop_on_divergence: true` with empty `comparisons` AND `ScToSv` auto-matched binding
        //    auto-populates online checks cleanly (`compared_ports == 1`).
        let sv_auto_clean = r"
module top;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    initial begin
        a = 32'd2;
        b = 32'd3;
        op = 3'd0;
        #15;
        $finish;
    end
endmodule
";
        let res_auto = run_lockstep(&LockstepConfig {
            sim_options: SimOptions::from_source("t5_g7_auto.sv", sv_auto_clean, 50),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
                bind_out("top.y", "y", ScPortType::ScUint(32)),
            ],
            comparisons: Vec::new(),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        })
        .unwrap();
        assert!(!res_auto.early_stop);
        assert_eq!(res_auto.sim_output.stop_reason, StopReason::Finished);
        let EvidencePayload::DiffTraces(adiff) = &res_auto.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(adiff.equivalent);
        assert_eq!(adiff.t_div, None);
        assert_eq!(adiff.compared_ports, 1);
    }

    /// [T5-G9] Degenerate `TlmTxn` boundary fields (`data=[]`, `streaming_width=Some(0)`,
    /// `streaming_width=Some(2)`, and short `byte_enable` `< data.len()`) transfer safely without UB.
    #[test]
    fn t5_g9_tlm_txn_degenerate_boundary_fields() {
        type ObservedTxns = Rc<RefCell<Vec<(usize, Option<usize>, u32)>>>;
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let observed: ObservedTxns = Rc::new(RefCell::new(Vec::new()));
        let obs_cb = Rc::clone(&observed);

        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _target = TlmTargetBridge::attach_handler(&mut rt, "t5_g9_tgt", move |txn| {
            obs_cb.borrow_mut().push((
                txn.data.len(),
                txn.byte_enable.as_ref().map(Vec::len),
                txn.streaming_width.unwrap_or(0),
            ));
            txn.status = TlmStatus::Ok;
        })
        .unwrap();
        let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "t5_g9_tgt").unwrap();

        // 1. Empty payload + Ignore command
        let mut t_empty = TlmTxn::ignore(0x10);
        assert_eq!(
            init.b_transport(&mut rt, &mut t_empty).unwrap(),
            TlmStatus::Ok
        );

        // 2. streaming_width == Some(0) defaults safely to data_len in C++ shim
        let mut t_sw0 = TlmTxn::write(0x20, vec![1, 2, 3, 4]).with_streaming_width(0);
        assert_eq!(
            init.b_transport(&mut rt, &mut t_sw0).unwrap(),
            TlmStatus::Ok
        );

        // 3. streaming_width < data_len + short repeating byte_enable (len=1 < data.len()=4)
        let mut t_short = TlmTxn::write(0x30, vec![0xaa, 0xbb, 0xcc, 0xdd])
            .with_streaming_width(2)
            .with_byte_enable(vec![0xff]);
        assert_eq!(
            init.b_transport(&mut rt, &mut t_short).unwrap(),
            TlmStatus::Ok
        );
        assert_eq!(t_short.cmd, TlmCmd::Write, "cmd preserved after round-trip");

        let log = observed.borrow();
        assert_eq!(log[0], (0, None, 0));
        assert_eq!(log[1], (4, None, 4));
        assert_eq!(log[2], (4, Some(1), 2));
    }

    /// [T5-probe4a] Rust panic inside a threaded `TlmTargetBridge` callback is contained across FFI
    /// as `ScError::Report` (`SVRUN_RUST_PANIC`) + `take_callback_error()`, without abort/UB.
    #[test]
    fn t5_probe4a_threaded_tlm_target_panic_containment() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let target = TlmTargetBridge::attach_handler(&mut rt, "t5_panic_tgt", |_txn| {
            panic!("synthetic threaded tlm panic");
        })
        .unwrap();
        let mut init =
            TlmInitiatorBridge::attach_threaded_to_target(&mut rt, "t5_panic_tgt").unwrap();

        let mut txn = TlmTxn::write(0x00, vec![1, 2, 3, 4]);
        let err = init.b_transport(&mut rt, &mut txn).unwrap_err();
        match err {
            ScError::Report {
                severity,
                id,
                message,
                ..
            } => {
                assert_eq!(severity, ScSeverity::Error);
                assert_eq!(id, "SVRUN_RUST_PANIC");
                assert!(message.contains("synthetic threaded tlm panic"));
            }
            other => panic!("expected ScError::Report(SVRUN_RUST_PANIC), got {other:?}"),
        }
        let cb_err = target
            .take_callback_error(&rt)
            .unwrap()
            .expect("expected captured callback panic error");
        assert!(cb_err.to_string().contains("synthetic threaded tlm panic"));
    }

    /// [T5-R2-2] `qualify_x_guard_ref_signal` must not confuse an `sc_instance_name` that is a
    /// bare string prefix of `sc_port` (`"o"` vs `"op"`) with an already-qualified `"o.op"` path.
    #[test]
    fn t5_r2_qualify_x_guard_ref_signal_prefix_collision() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv_src = r"
module top;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    logic        zero;

    initial begin
        a = 32'd2;
        b = 32'd3;
        op = 3'd0;
        y = 32'd5;
        zero = 1'b0;
        #10;
        op = 3'bxxx;
        #10;
        $finish;
    end
endmodule
";
        let cfg = LockstepConfig {
            sim_options: SimOptions::from_source("t5_r2_prefix.sv", sv_src, 50),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "o".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("o.y", "top.y", true), cmp("o.zero", "top.zero", true)],
            stop_on_x_guard: false,
            stop_on_divergence: false,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(diff.t_div, Some(10));
        assert_eq!(diff.x_guard_violations.len(), 1);
        assert_eq!(diff.x_guard_violations[0].time, 10);
        assert_eq!(diff.x_guard_violations[0].dut_signal, "top.op");
        assert_eq!(diff.x_guard_violations[0].ref_signal, "o.op");
        assert!(
            diff.divergences.iter().any(|d| {
                d.time == 10
                    && d.ref_signal == "o.op"
                    && d.dut_signal == "top.op"
                    && d.x_guard_violated
            }),
            "expected qualified ref_signal `o.op` in divergences: {:?}",
            diff.divergences
        );
    }

    /// [T5-R2-1] `merge_x_guard_events` ignores post-`t_div` `SvToSc` `XGuardEvent`s when
    /// building `DiffTraces` so `x_guard_violations`, `x_origin_summary`, and `UiBridge` stay
    /// focused on `T_div` (`t = 0`), while `LockstepResult::x_guard_events` still retains all runtime events.
    #[test]
    fn t5_r2_merge_x_guard_ignores_post_tdiv_events_and_preserves_ui_focus() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv_src = r"
module top;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    logic        zero;

    initial begin
        a = 32'd2;
        b = 32'd3;
        op = 3'd0;
        y = 32'd999;
        zero = 1'b0;
        #20;
        b = 32'hxxxx_0001;
        #10;
        $finish;
    end
endmodule
";
        let cfg = LockstepConfig {
            sim_options: SimOptions::from_source("t5_r2_post_tdiv.sv", sv_src, 50),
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
            stop_on_divergence: false,
            stop_on_x_guard: false,
            ..LockstepConfig::default()
        };

        let res = run_lockstep(&cfg).unwrap();
        assert!(
            res.x_guard_events
                .iter()
                .any(|ev| ev.time == 20 && ev.signal_path == "top.b"),
            "runtime x_guard_events must still retain post-t_div event at t=20: {:?}",
            res.x_guard_events
        );

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(0));
        assert!(
            diff.x_guard_violations.is_empty(),
            "post-t_div XGuardEvent at t=20 must not pollute diff.x_guard_violations: {:?}",
            diff.x_guard_violations
        );
        assert_eq!(diff.x_origin_summary, None);

        let mut ui = HeadlessUiBridge::new(None);
        let ui_state = sync_ui_from_evidence(&mut ui, &res.evidence);
        assert_eq!(ui_state.viewport.cursor_primary, Some(0));
        assert_eq!(ui_state.viewport.cursor_secondary, None);
        assert_eq!(ui_state.annotations.len(), 1);
        assert_eq!(ui_state.annotations[0].time, 0);
        assert_eq!(
            ui_state.annotations[0].signal_path.as_deref(),
            Some("top.y")
        );
        assert!(
            !ui_state.annotations[0].label.contains("top.b"),
            "UI annotation must describe t=0 top.y divergence, got {:?}",
            ui_state.annotations[0]
        );
    }
}
