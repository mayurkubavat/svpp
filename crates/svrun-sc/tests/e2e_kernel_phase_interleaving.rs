//! E2E Test Suite 2: `svrun` Kernel & `StateBuffer` Seams (`F4`),
//! IEEE 1666 ↔ IEEE 1800 Phase Interleaving (`F5`), and Pairwise (`T3-PW-02`, `T3-PW-03`, `T3-PW-15`).
//!
//! Pure-`svrun` (`F4`) tests run in both active and stub modes; SystemC (`F5`) tests run under
//! `#[cfg(svrun_has_systemc)]`, with stub checks under `#[cfg(not(svrun_has_systemc))]`.

#![forbid(unsafe_code)]
#![allow(
    clippy::doc_lazy_continuation,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic,
    clippy::items_after_statements
)]

use std::cell::RefCell;
use std::rc::Rc;

use svrun::backend::{build_backend, ExecutionConfig};
use svrun::ir::SignalId;
use svrun::partition::PartitionPlan;
use svrun::scheduler::Kernel;
use svrun::svrun_wavedb::EvidencePayload;
use svrun::trace::NullSink;
use svrun::{
    DebugSession, Logic4, PhaseHook, SimError, SimOptions, Simulator, StateBuffer, StopReason,
};

/// [T1-F04-01] `StateBuffer::effective_word` blends `force_mask` with driven words and matches `read()`.
#[test]
fn t1_f04_01_state_buffer_effective_word_blends_force_mask() {
    let init = Logic4::from_u64(4, false, 0b1010);
    let mut buf = StateBuffer::from_inits(&[(4, false, true, init)]);
    assert_eq!(buf.effective_word(0), Some((0b1010, 0)));

    let forced = Logic4::from_u64(4, false, 0b0101);
    assert_eq!(buf.force(0, &forced), Some(true));
    assert_eq!(buf.effective_word(0), Some((0b0101, 0)));
    assert_eq!(buf.read(0).and_then(|v| v.to_u64()), Some(0b0101));

    // Also verify partial 4-state force blending
    let forced_xz = Logic4::from_planes(4, false, vec![0b0011], vec![0b1100]);
    assert_eq!(buf.force(0, &forced_xz), Some(true));
    let (ev, exz) = buf.effective_word(0).unwrap();
    let r = buf.read(0).unwrap();
    assert_eq!(ev, r.val_words()[0]);
    assert_eq!(exz, r.xz_words()[0]);
}

/// [T1-F04-02] `PhaseHook::on_initialize_with_state` drives primary input at `t=0` and wakes SV fanout.
#[test]
fn t1_f04_02_phase_hook_on_initialize_with_state_drives_t0_fanout() {
    struct InitHook {
        in_id: SignalId,
    }
    impl PhaseHook for InitHook {
        fn on_initialize_with_state(
            &mut self,
            _design: &svrun::ir::SimDesign,
            _state: &StateBuffer,
            writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            writes.push((self.in_id, Logic4::from_u64(8, false, 0x2A)));
            None
        }
    }

    let sv = r"
module top;
    logic [7:0] a = 8'd0;
    logic [7:0] y;
    always_comb y = a + 8'd1;
endmodule
";
    let mut sim =
        Simulator::from_options(&SimOptions::from_source("init_hook.sv", sv, 10)).unwrap();
    let a_id = sim.resolve_signal("top.a").unwrap();
    let y_id = sim.resolve_signal("top.y").unwrap();
    sim.set_phase_hook(Some(Box::new(InitHook { in_id: a_id })));
    assert_eq!(sim.run_until(10).unwrap(), StopReason::NoEvents);
    assert_eq!(sim.read_signal(y_id).and_then(|v| v.to_u64()), Some(0x2B));
}

/// [T1-F04-03] `PhaseHook::on_delta_end_with_state` has identical `(time, delta)` sequence in `step_time` & `step_delta`.
#[test]
fn t1_f04_03_step_delta_and_step_time_hook_parity() {
    struct DeltaLogHook {
        log: Rc<RefCell<Vec<(u64, u64, u64)>>>,
        q_id: SignalId,
    }
    impl PhaseHook for DeltaLogHook {
        fn on_delta_end_with_state(
            &mut self,
            time: u64,
            delta: u64,
            state: &StateBuffer,
            _writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            let q = state
                .read(self.q_id.0 as usize)
                .and_then(|v| v.to_u64())
                .unwrap_or(999);
            self.log.borrow_mut().push((time, delta, q));
            None
        }
    }

    let sv = r"
module top;
    logic clk = 1'b0;
    logic [3:0] q = 4'd0;
    always #5 clk = ~clk;
    always_ff @(posedge clk) q <= q + 4'd1;
    initial begin
        #26;
        $finish;
    end
endmodule
";
    let run_mode = |use_delta: bool| -> (Vec<(u64, u64, u64)>, u64) {
        let mut sim =
            Simulator::from_options(&SimOptions::from_source("step_parity.sv", sv, 50)).unwrap();
        let q_id = sim.resolve_signal("top.q").unwrap();
        let log = Rc::new(RefCell::new(Vec::new()));
        sim.set_phase_hook(Some(Box::new(DeltaLogHook {
            log: Rc::clone(&log),
            q_id,
        })));
        loop {
            let stop = if use_delta {
                sim.step_delta().unwrap()
            } else {
                sim.step_time().unwrap()
            };
            if matches!(
                stop,
                StopReason::Finished | StopReason::NoEvents | StopReason::TimeLimit
            ) {
                break;
            }
        }
        let q_final = sim.read_signal(q_id).and_then(|v| v.to_u64()).unwrap();
        let entries = log.borrow().clone();
        (entries, q_final)
    };

    let (delta_log, q_d) = run_mode(true);
    let (time_log, q_t) = run_mode(false);
    assert_eq!(q_d, 3);
    assert_eq!(q_d, q_t);
    assert_eq!(delta_log, time_log);
}

/// [T1-F04-04] `Kernel::next_event_time` & `PhaseHook::next_pending_time` wake SV when SV wheel is empty.
#[test]
fn t1_f04_04_next_pending_time_wakes_empty_sv_wheel() {
    struct WakeHook {
        sig: SignalId,
        fired_at: Vec<u64>,
    }
    impl PhaseHook for WakeHook {
        fn on_delta_end_with_state(
            &mut self,
            time: u64,
            _delta: u64,
            _state: &StateBuffer,
            writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            if time == 25 && !self.fired_at.contains(&25) {
                self.fired_at.push(25);
                writes.push((self.sig, Logic4::from_u64(8, false, 77)));
            }
            None
        }

        fn next_pending_time(&mut self, current_time: u64) -> Option<u64> {
            (current_time < 25).then_some(25)
        }
    }

    let sv = r"
module top;
    logic [7:0] x = 8'd0;
    initial begin
        #10 x = 8'd10;
    end
endmodule
";
    let mut sim = Simulator::from_options(&SimOptions::from_source("wake.sv", sv, 30)).unwrap();
    let x_id = sim.resolve_signal("top.x").unwrap();
    sim.set_phase_hook(Some(Box::new(WakeHook {
        sig: x_id,
        fired_at: Vec::new(),
    })));
    assert_eq!(sim.run_until(30).unwrap(), StopReason::NoEvents);
    assert_eq!(sim.next_event_time(), None);
    assert_eq!(sim.read_signal(x_id).and_then(|v| v.to_u64()), Some(77));
}

/// [T1-F04-05] External writeback via `commit_external_writes` does NOT taint `under_ai` and records `<external>`.
#[test]
fn t1_f04_05_external_writeback_preserves_under_ai_false_and_attribution() {
    struct ExtHook {
        sig: SignalId,
        wrote: bool,
    }
    impl PhaseHook for ExtHook {
        fn on_initialize_with_state(
            &mut self,
            _design: &svrun::ir::SimDesign,
            _state: &StateBuffer,
            _writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            Some(5)
        }

        fn on_delta_end_with_state(
            &mut self,
            time: u64,
            _delta: u64,
            _state: &StateBuffer,
            writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            if time == 5 && !self.wrote {
                self.wrote = true;
                writes.push((self.sig, Logic4::from_u64(8, false, 0xAB)));
            }
            None
        }
    }

    let sv = "module top; logic [7:0] d = 8'd0; endmodule";
    let opts = SimOptions::from_source("ext_attr.sv", sv, 20).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).unwrap();
    let d_id = sim.resolve_signal("top.d").unwrap();
    sim.set_phase_hook(Some(Box::new(ExtHook {
        sig: d_id,
        wrote: false,
    })));
    assert_eq!(sim.run_until(20).unwrap(), StopReason::NoEvents);
    assert!(!sim.status().under_ai);
    assert!(!sim.stats(0).under_ai);

    let cone = sim.active_driver_cone("top.d", Some(5), 4, None);
    let EvidencePayload::ActiveDriverCone(payload) = cone.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert!(payload
        .chain
        .iter()
        .any(|n| n.path == "top.d" && n.process.as_deref() == Some("<external>")));
}

/// [T2-F04-01] `StateBuffer::effective_word` returns `None` cleanly for out-of-bounds indices.
#[test]
fn t2_f04_01_effective_word_out_of_bounds_returns_none() {
    let buf = StateBuffer::from_inits(&[(32, false, true, Logic4::from_u64(32, false, 1))]);
    let layout = buf.layout(0).unwrap();
    assert_eq!(layout.word_len, 1);
    assert_eq!(buf.effective_word(1), None);
    assert_eq!(buf.effective_word(usize::MAX), None);
}

/// [T2-F04-02] 64-bit `StateBuffer` partial-word force/release isolates word 0 vs word 1.
#[test]
fn t2_f04_02_partial_word_force_and_release_64bit() {
    let init = Logic4::from_u64(64, false, 0x1111_2222_3333_4444);
    let mut buf = StateBuffer::from_inits(&[(64, false, true, init)]);
    let layout = buf.layout(0).unwrap();
    assert_eq!(layout.word_len, 2);

    // Force keeping word 1 equal to driven 0x1111_2222 while changing word 0 to 0xAAAA_BBBB.
    let forced = Logic4::from_planes(64, false, vec![0xAAAA_BBBB, 0x1111_2222], vec![0, 0]);
    assert_eq!(buf.force(0, &forced), Some(true));
    assert_eq!(buf.effective_word(0), Some((0xAAAA_BBBB, 0)));
    assert_eq!(buf.effective_word(1), Some((0x1111_2222, 0)));

    assert_eq!(buf.release(0), Some(true));
    assert_eq!(buf.effective_word(0), Some((0x3333_4444, 0)));
    assert_eq!(buf.effective_word(1), Some((0x1111_2222, 0)));
}

/// [T2-F04-03] `PhaseHook::next_pending_time` returning past/current/future-beyond-max timestamps never spins or overruns.
#[test]
fn t2_f04_03_next_pending_time_boundary_timestamps_no_spin_no_overrun() {
    struct BoundaryHook {
        ret_time: u64,
        calls: usize,
    }
    impl PhaseHook for BoundaryHook {
        fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
            self.calls += 1;
            Some(self.ret_time)
        }
    }

    for ret_time in [0, 5, 1_000] {
        let sv = "module top; logic a = 0; initial #5 a = 1; endmodule";
        let mut sim =
            Simulator::from_options(&SimOptions::from_source("boundary_wake.sv", sv, 20)).unwrap();
        sim.set_phase_hook(Some(Box::new(BoundaryHook { ret_time, calls: 0 })));
        let stop = sim.run_until(20).unwrap();
        assert!(matches!(stop, StopReason::NoEvents | StopReason::TimeLimit));
        assert!(sim.status().time <= 20);
    }
}

/// [T2-F04-04] `Kernel::commit_external_writes` with unknown `SignalId(999_999)` returns `Err(SimError)` atomically.
#[test]
fn t2_f04_04_commit_external_writes_unknown_signal_id_returns_err() {
    let sv = "module top; logic [7:0] a = 8'h5A; endmodule";
    let sim = Simulator::from_options(&SimOptions::from_source("kern_err.sv", sv, 10)).unwrap();
    let design = sim.design().clone();
    let plan = PartitionPlan::build(&design);
    let backend = build_backend(&ExecutionConfig::default()).unwrap();
    let mut kernel = Kernel::new(design, plan, backend, false);
    let mut sink = NullSink;

    let err = kernel
        .commit_external_writes(
            &[
                (SignalId(0), Logic4::from_u64(8, false, 0xFF)),
                (SignalId(999_999), Logic4::from_u64(8, false, 0x01)),
            ],
            &mut sink,
        )
        .unwrap_err();
    assert!(matches!(err, SimError::Runtime(_)));
    // Atomic pre-validation: SignalId(0) must remain unchanged at 0x5A.
    assert_eq!(
        kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
        Some(0x5A)
    );
    assert!(!kernel.under_ai());
}

/// [T2-F04-05] `step_delta` and `step_time` hook parity on zero-delay NBA self-trigger loop hitting delta limit.
#[test]
fn t2_f04_05_step_delta_and_step_time_abort_on_nba_loop() {
    struct CountHook {
        calls: Rc<RefCell<usize>>,
    }
    impl PhaseHook for CountHook {
        fn on_delta_end_with_state(
            &mut self,
            _time: u64,
            _delta: u64,
            _state: &StateBuffer,
            _writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            *self.calls.borrow_mut() += 1;
            None
        }
    }

    let sv = r"
module top;
    logic x = 1'b0;
    always @(x) x <= ~x;
    initial #1 x = 1'b1;
endmodule
";
    let run_until_err = |use_delta: bool| -> (SimError, usize) {
        let mut sim =
            Simulator::from_options(&SimOptions::from_source("nba_loop.sv", sv, 10)).unwrap();
        let calls = Rc::new(RefCell::new(0usize));
        sim.set_phase_hook(Some(Box::new(CountHook {
            calls: Rc::clone(&calls),
        })));
        let mut steps = 0usize;
        loop {
            steps += 1;
            assert!(
                steps <= 200_000,
                "step_delta did not abort at MAX_DELTA_CYCLES (100_000); ran {steps} steps (hook calls={})",
                *calls.borrow()
            );
            let res = if use_delta {
                sim.step_delta()
            } else {
                sim.step_time()
            };
            match res {
                Ok(StopReason::StepComplete) => {}
                Ok(other) => panic!("expected delta-limit error, got {other:?}"),
                Err(e) => return (e, *calls.borrow()),
            }
        }
    };

    let (e_delta, calls_delta) = run_until_err(true);
    let (e_time, calls_time) = run_until_err(false);
    assert_eq!(e_delta.code(), e_time.code());
    assert!(calls_delta > 0);
    assert_eq!(calls_delta, calls_time);
}

#[cfg(not(svrun_has_systemc))]
#[test]
fn t1_f05_stub_mode_runtime_controls_return_unsupported() {
    use svrun_sc::{ScConfig, ScError, ScRuntime};
    assert!(!svrun_sc::systemc_available());
    assert!(matches!(
        ScRuntime::new(ScConfig::default()),
        Err(ScError::Unsupported(_))
    ));
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::path::PathBuf;
    use std::sync::{Mutex, PoisonError};

    use svrun::{DebugSession, Logic4, PhaseHook, SimOptions, Simulator, StateBuffer, StopReason};
    use svrun_sc::{
        run_lockstep, test_probes, BindingDirection, LockstepConfig, PortBindingSpec,
        QuantumKeeper, ScConfig, ScError, ScPortType, ScRuntime, SvrunScModuleBridge,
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

    fn cmp(ref_signal: &str, dut_signal: &str, is_two_state_ref: bool) -> PortMapping {
        PortMapping {
            ref_signal: ref_signal.to_string(),
            dut_signal: dut_signal.to_string(),
            is_two_state_ref,
            ignore_x_on_ref: false,
        }
    }

    /// [T1-F05-01] `Evaluate` ↔ `Active` and `Update` ↔ `NBA` single-delta lockstep equivalence.
    #[test]
    fn t1_f05_01_evaluate_active_and_update_nba_single_delta() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut opts = SimOptions::default().with_top("tb_comb_alu");
        opts.max_time = 1_000;
        opts = opts
            .with_file(fixture_path("comb_alu/rtl/comb_alu_dut.sv"))
            .with_file(fixture_path("comb_alu/tb/tb_comb_alu.sv"));
        let cfg = LockstepConfig {
            sim_options: opts,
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
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        assert!(res.sc_deltas > 0);
    }

    /// [T1-F05-02] Multi-delta `Delta-Notify` loop convergence (`DeltaChainModule`: 4 steps until drain).
    #[test]
    fn t1_f05_02_multi_delta_notify_loop_convergence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let probe = test_probes::attach_delta_chain(&mut rt).unwrap();

        assert!(rt.step_delta().unwrap());
        assert!(rt.has_pending_current());
        assert!(rt.step_delta().unwrap());
        assert!(rt.step_delta().unwrap());
        assert!(!rt.step_delta().unwrap());
        assert!(!rt.has_pending_current());
        assert_eq!(test_probes::delta_chain_s3(&rt, probe).unwrap(), 3);
        assert_eq!(test_probes::delta_chain_steps(&rt, probe).unwrap(), 4);
    }

    /// [T1-F05-03] `Timed-Notify` interleaving (`min(sv_next, sc_next)`) in chronological order.
    #[test]
    fn t1_f05_03_timed_notify_interleaving_chronological() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic clk = 1'b0;
    always #5 clk = ~clk;
    initial begin
        #18;
        $finish;
    end
endmodule
";
        let mut sim =
            Simulator::from_options(&SimOptions::from_source("timed.sv", sv, 30)).unwrap();
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let probe = test_probes::attach_mixed_delta_timed(&mut rt).unwrap();
        let stages = std::rc::Rc::new(std::cell::RefCell::new(Vec::new()));

        struct TimedInterleaveHook {
            rt: ScRuntime,
            probe: test_probes::ProbeToken,
            stages: std::rc::Rc<std::cell::RefCell<Vec<(u64, u32)>>>,
        }
        impl PhaseHook for TimedInterleaveHook {
            fn on_initialize_with_state(
                &mut self,
                _design: &svrun::ir::SimDesign,
                _state: &StateBuffer,
                _writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                while self.rt.step_delta().unwrap() {}
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                _delta: u64,
                _state: &StateBuffer,
                _writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                let target_ps = time * 1_000;
                if self.rt.time_ps() < target_ps {
                    self.rt.advance_to(target_ps).unwrap();
                }
                while self.rt.step_delta().unwrap() {}
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }

            fn on_postponed_with_state(&mut self, time: u64, _state: &StateBuffer) -> bool {
                let st = test_probes::mixed_stage(&self.rt, self.probe).unwrap();
                self.stages.borrow_mut().push((time, st));
                false
            }

            fn next_pending_time(&mut self, current_time: u64) -> Option<u64> {
                if self.rt.has_pending_current() {
                    Some(current_time)
                } else {
                    self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
                }
            }
        }

        sim.set_phase_hook(Some(Box::new(TimedInterleaveHook {
            rt,
            probe,
            stages: std::rc::Rc::clone(&stages),
        })));
        assert_eq!(sim.run(30).unwrap().stop_reason, StopReason::Finished);
        let obs = stages.borrow().clone();
        // SV timestamps: 0, 5, 10, 15, 18; SC timed event at 3ns must appear in chronological order!
        assert!(obs.windows(2).all(|w| w[0].0 < w[1].0));
        assert!(obs.contains(&(0, 1)));
        assert!(obs.contains(&(3, 2)));
        assert!(obs.contains(&(5, 3)));
        assert!(obs.contains(&(10, 4)));
    }

    /// [T1-F05-04] `Postponed` lockstep comparator evaluates only after NBA/Update settle (zero delta false mismatches).
    #[test]
    fn t1_f05_04_postponed_comparator_after_nba_settle() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut opts = SimOptions::default().with_top("tb_sync_fifo");
        opts.max_time = 2_000;
        opts = opts
            .with_file(fixture_path("sync_fifo/rtl/sync_fifo.sv"))
            .with_file(fixture_path("sync_fifo/tb/tb_sync_fifo.sv"));
        let cfg = LockstepConfig {
            sim_options: opts,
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
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.divergences.len(), 0);
    }

    /// [T1-F05-05] Timescale alignment (`1000 ps/tick` ↔ `-9` exponent in `ref_wavedb` & `dut_wavedb`).
    #[test]
    fn t1_f05_05_timescale_alignment_1ns_to_1000ps() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: None,
        })
        .unwrap();
        let probe = test_probes::attach_mixed_delta_timed(&mut rt).unwrap();
        while rt.step_delta().unwrap() {}
        rt.advance_to(3_000).unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(rt.time_ps(), 3_000);
        assert_eq!(test_probes::mixed_stage(&rt, probe).unwrap(), 2);
        drop(rt);

        let mut opts = SimOptions::default().with_top("tb_comb_alu");
        opts.max_time = 200;
        opts = opts
            .with_file(fixture_path("comb_alu/rtl/comb_alu_dut.sv"))
            .with_file(fixture_path("comb_alu/tb/tb_comb_alu.sv"));
        let cfg = LockstepConfig {
            sim_options: opts,
            sc_config: ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: None,
            },
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("tb_comb_alu.a", "a", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.b", "b", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
            ..LockstepConfig::default()
        };
        let res = run_lockstep(&cfg).unwrap();
        assert_eq!(res.ref_wavedb.timescale_exponent(), -9);
        assert_eq!(
            res.ref_wavedb.timescale_exponent(),
            res.dut_wavedb.timescale_exponent()
        );
    }

    /// [T2-F05-01] Delta-cycle livelock / exceeding `max_sc_deltas` aborts with `ScError::DeltaLimitExceeded`.
    #[test]
    fn t2_f05_01_max_sc_deltas_exceeded_returns_delta_limit_error() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut opts = SimOptions::default().with_top("tb_wide_crypto_crc");
        opts.max_time = 200;
        opts = opts
            .with_file(fixture_path("wide_crypto_delta/rtl/wide_crypto_crc.sv"))
            .with_file(fixture_path("wide_crypto_delta/tb/tb_wide_crypto_crc.sv"));
        let cfg = LockstepConfig {
            sim_options: opts,
            sc_module_type: "WideCryptoCrcRef".to_string(),
            sc_instance_name: "wide".to_string(),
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
            max_sc_deltas: 1,
            ..LockstepConfig::default()
        };
        let err = run_lockstep(&cfg).unwrap_err();
        assert_eq!(err.code(), "E_SC_DELTA_LIMIT");
        assert!(matches!(
            err,
            ScError::DeltaLimitExceeded { max_deltas: 1, .. }
        ));
    }

    /// [T2-F05-02] `ScConfig { timescale_ps_per_tick: 0 }` rejected with `ScError::InvalidConfig`.
    #[test]
    fn t2_f05_02_zero_timescale_ps_per_tick_rejected() {
        let Err(err) = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 0,
            global_quantum_ps: None,
        }) else {
            panic!("expected InvalidConfig");
        };
        assert_eq!(err.code(), "E_SC_INVALID_CONFIG");
        assert!(matches!(err, ScError::InvalidConfig(_)));
    }

    /// [T2-F05-03] Idle `ScRuntime` with no future events returns `next_pending_ps() == None` (not `u64::MAX`).
    #[test]
    fn t2_f05_03_idle_runtime_next_pending_ps_is_none() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        rt.elaborate().unwrap();
        assert!(!rt.has_pending_current());
        assert_eq!(rt.next_pending_ps(), None);
        rt.advance_to(10_000).unwrap();
        assert_eq!(rt.next_pending_ps(), None);
    }

    /// [T2-F05-04] Sub-tick SC event (`500 ps` with `1000 ps/tick`) wakes idle SV wheel deterministically via `div_ceil`.
    #[test]
    fn t2_f05_04_subtick_500ps_event_surfaces_via_div_ceil() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);

        // 1. Direct ScRuntime + QuantumKeeper::schedule_sync(rt) check at 500 ps.
        {
            let mut rt = ScRuntime::new(ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(10_000),
            })
            .unwrap();
            let mut qk = QuantumKeeper::new(&mut rt).unwrap();
            rt.elaborate().unwrap();
            qk.set(&mut rt, 500).unwrap();
            assert_eq!(qk.schedule_sync(&mut rt).unwrap(), Some(500));
            assert_eq!(rt.next_pending_ps(), Some(500));
            assert_eq!(rt.next_pending_ps().map(|ps| ps.div_ceil(1_000)), Some(1));
        }

        // 2. SV design with ZERO events after t=0: strictly fails if qk.schedule_sync is omitted.
        let sv = r"
module top;
    logic [31:0] woken;
    initial woken = 32'd0;
endmodule
";
        let mut sim_options =
            SimOptions::from_source("subtick_500.sv", sv, 5).with_trace_index(true);
        sim_options.frontend.tops.push("top".to_string());
        let mut sim = Simulator::from_options(&sim_options).unwrap();
        let woken_id = sim.resolve_signal("top.woken").unwrap();

        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: Some(10_000),
        })
        .unwrap();
        let qk = QuantumKeeper::new(&mut rt).unwrap();
        let visited_times = std::rc::Rc::new(std::cell::RefCell::new(Vec::new()));

        struct SubtickHook {
            rt: ScRuntime,
            qk: QuantumKeeper,
            woken_id: svrun::ir::SignalId,
            visited_times: std::rc::Rc<std::cell::RefCell<Vec<u64>>>,
            wrote: bool,
        }
        impl PhaseHook for SubtickHook {
            fn on_initialize_with_state(
                &mut self,
                _design: &svrun::ir::SimDesign,
                _state: &StateBuffer,
                _writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                self.rt.elaborate().unwrap();
                self.qk.set(&mut self.rt, 500).unwrap();
                assert_eq!(self.qk.schedule_sync(&mut self.rt).unwrap(), Some(500));
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                _delta: u64,
                _state: &StateBuffer,
                writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                self.visited_times.borrow_mut().push(time);
                let target_ps = time * 1_000;
                if self.rt.time_ps() < target_ps {
                    self.rt.advance_to(target_ps).unwrap();
                }
                while self.rt.step_delta().unwrap() {}
                if time == 1 && self.rt.time_ps() >= 500 && !self.wrote {
                    self.wrote = true;
                    writes.push((self.woken_id, Logic4::from_u64(32, false, 2)));
                }
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }

            fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }
        }

        sim.set_phase_hook(Some(Box::new(SubtickHook {
            rt,
            qk,
            woken_id,
            visited_times: std::rc::Rc::clone(&visited_times),
            wrote: false,
        })));
        assert_eq!(sim.run_until(5).unwrap(), StopReason::NoEvents);
        drop(sim.take_phase_hook());

        assert!(
            visited_times.borrow().contains(&1),
            "Kernel never woke at tick 1 from 500 ps scheduled sync: {:?}",
            *visited_times.borrow()
        );
        let dut_wavedb = sim.wavedb();
        let woken_wave_id = dut_wavedb.signal_id("top.woken").unwrap();
        let samples = dut_wavedb.samples(woken_wave_id);
        assert!(
            samples
                .iter()
                .any(|s| s.time == 1 && s.value.to_u64() == Some(2)),
            "expected exact t=1 sample with value 2 (div_ceil(500, 1000)), got {samples:?}"
        );
        assert!(
            !samples
                .iter()
                .any(|s| s.time == 0 && s.value.to_u64() == Some(2)),
            "woken must remain 0 at t=0, got {samples:?}"
        );
    }

    /// [T2-F05-05] `sc_set_time_resolution` across multiple sequential `ScRuntime` sessions succeeds cleanly.
    #[test]
    fn t2_f05_05_multi_session_time_resolution_reuse() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        for ticks in [1_u64, 2, 3] {
            let mut rt = ScRuntime::new(ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: None,
            })
            .unwrap();
            rt.advance_to(ticks * 1_000).unwrap();
            assert_eq!(rt.time_ps(), ticks * 1_000);
        }
        assert!(!ScRuntime::last_teardown_retired());
    }

    /// [T3-PW-02] Pairwise (`F3+F5`): Retired `InfiniteThreadModule` followed by clean `DeltaChain` + `CombAluRef` lockstep.
    #[test]
    fn t3_pw_02_retired_sc_thread_followed_by_lockstep_interleaving() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let probe = test_probes::attach_infinite_thread(&mut rt).unwrap();
            rt.advance_to(3_000).unwrap();
            let _ = rt.step_delta().unwrap();
            assert!(test_probes::infinite_ticks(&rt, probe).unwrap() >= 2);
        }
        assert!(ScRuntime::last_teardown_retired());

        let mut opts = SimOptions::default().with_top("tb_comb_alu");
        opts.max_time = 500;
        opts = opts
            .with_file(fixture_path("comb_alu/rtl/comb_alu_dut.sv"))
            .with_file(fixture_path("comb_alu/tb/tb_comb_alu.sv"));
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb".to_string(),
            bindings: vec![
                bind_in("tb_comb_alu.a", "a", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.b", "b", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("comb.y", "tb_comb_alu.u_dut.y", true)],
            clock_signal: Some("tb_comb_alu.clk".to_string()),
            ..LockstepConfig::default()
        })
        .unwrap();
        assert!(!res.sc_retired);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
    }

    /// [T3-PW-03] Pairwise (`F4+F5`): `step_delta`-driven lockstep matches `run_lockstep` sample-for-sample with `!under_ai`.
    #[test]
    fn t3_pw_03_step_delta_hook_parity_with_run_lockstep() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut opts = SimOptions::default().with_top("tb_comb_alu");
        opts.max_time = 500;
        opts.record_trace_index = true;
        opts.record_attribution = true;
        opts = opts
            .with_file(fixture_path("comb_alu/rtl/comb_alu_dut.sv"))
            .with_file(fixture_path("comb_alu/tb/tb_comb_alu.sv"));

        let lockstep_res = run_lockstep(&LockstepConfig {
            sim_options: opts.clone(),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb".to_string(),
            bindings: vec![
                bind_in("tb_comb_alu.a", "a", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.b", "b", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("comb.y", "tb_comb_alu.u_dut.y", true)],
            clock_signal: Some("tb_comb_alu.clk".to_string()),
            ..LockstepConfig::default()
        })
        .unwrap();

        // Manual step_delta loop using public PhaseHook + ScRuntime + SvrunScModuleBridge.
        let mut sim = Simulator::from_options(&opts).unwrap();
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::attach(&mut rt, "CombAluRef", "comb").unwrap();
        for (sv_p, sc_p, ty) in [
            ("tb_comb_alu.a", "a", ScPortType::ScUint(32)),
            ("tb_comb_alu.b", "b", ScPortType::ScUint(32)),
            ("tb_comb_alu.op", "op", ScPortType::ScUint(3)),
        ] {
            bridge
                .bind_port(
                    &mut rt,
                    sim.design(),
                    PortBindingSpec {
                        sv_path: sv_p.to_string(),
                        sc_port: sc_p.to_string(),
                        direction: BindingDirection::SvToSc,
                        port_type: ty,
                    },
                )
                .unwrap();
        }
        let y_port = bridge
            .bind_sc_port(
                &mut rt,
                "y",
                BindingDirection::ScToSv,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let sampled_sc_y = std::rc::Rc::new(std::cell::RefCell::new(Vec::new()));

        struct ManualDeltaHook {
            rt: ScRuntime,
            bridge: SvrunScModuleBridge,
            y_port: svrun_sc::BoundPortId,
            sampled: std::rc::Rc<std::cell::RefCell<Vec<(u64, u64)>>>,
        }
        impl PhaseHook for ManualDeltaHook {
            fn on_initialize_with_state(
                &mut self,
                _design: &svrun::ir::SimDesign,
                state: &StateBuffer,
                _writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                self.bridge.init_sv_to_sc(&mut self.rt, state).unwrap();
                self.rt.elaborate().unwrap();
                while self.rt.step_delta().unwrap() {}
                None
            }
            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                delta: u64,
                state: &StateBuffer,
                _writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                let ps = time * 1_000;
                if self.rt.time_ps() < ps {
                    self.rt.advance_to(ps).unwrap();
                }
                self.bridge
                    .sync_sv_to_sc(&mut self.rt, state, time, delta)
                    .unwrap();
                while self.rt.step_delta().unwrap() {}
                None
            }
            fn on_postponed_with_state(&mut self, time: u64, _state: &StateBuffer) -> bool {
                let val = self
                    .bridge
                    .read_port_logic4(&self.rt, self.y_port)
                    .unwrap()
                    .to_u64()
                    .unwrap();
                self.sampled.borrow_mut().push((time, val));
                false
            }
        }

        sim.set_phase_hook(Some(Box::new(ManualDeltaHook {
            rt,
            bridge,
            y_port,
            sampled: std::rc::Rc::clone(&sampled_sc_y),
        })));
        loop {
            match sim.step_delta().unwrap() {
                StopReason::StepComplete => {}
                StopReason::Finished | StopReason::NoEvents => break,
                other => panic!("unexpected stop reason: {other:?}"),
            }
        }
        assert!(!sim.status().under_ai);
        let manual_db = sim.wavedb();
        let dut_y_a = lockstep_res
            .dut_wavedb
            .signal_id("tb_comb_alu.u_dut.y")
            .unwrap();
        let dut_y_b = manual_db.signal_id("tb_comb_alu.u_dut.y").unwrap();
        assert_eq!(
            lockstep_res.dut_wavedb.samples(dut_y_a),
            manual_db.samples(dut_y_b)
        );
        let ref_y = lockstep_res.ref_wavedb.signal_id("comb.y").unwrap();
        for (t, sc_val) in sampled_sc_y.borrow().iter() {
            assert_eq!(
                lockstep_res
                    .ref_wavedb
                    .value_at(ref_y, *t)
                    .and_then(|v| v.to_u64()),
                Some(*sc_val)
            );
        }
    }

    /// [T3-PW-15] Pairwise (`F5+F9+F13`): Sequential `sync_fifo` stepped via `step_delta` matches `run_lockstep` bit-for-bit.
    #[test]
    fn t3_pw_15_sync_fifo_step_delta_vs_run_lockstep_parity() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut opts = SimOptions::default().with_top("tb_sync_fifo");
        opts.max_time = 2_000;
        opts.record_trace_index = true;
        opts.record_attribution = true;
        opts = opts
            .with_file(fixture_path("sync_fifo/rtl/sync_fifo.sv"))
            .with_file(fixture_path("sync_fifo/tb/tb_sync_fifo.sv"));

        let cfg = LockstepConfig {
            sim_options: opts.clone(),
            sc_module_type: "SyncFifoRef".to_string(),
            sc_instance_name: "fifo".to_string(),
            bindings: vec![
                bind_in("tb_sync_fifo.clk", "clk", ScPortType::Bool),
                bind_in("tb_sync_fifo.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_sync_fifo.wr_en", "wr_en", ScPortType::Bool),
                bind_in("tb_sync_fifo.rd_en", "rd_en", ScPortType::Bool),
                bind_in("tb_sync_fifo.din", "din", ScPortType::ScUint(32)),
            ],
            comparisons: vec![
                cmp("fifo.dout", "tb_sync_fifo.u_dut.dout", true),
                cmp("fifo.empty", "tb_sync_fifo.u_dut.empty", true),
                cmp("fifo.count", "tb_sync_fifo.u_dut.count", true),
            ],
            clock_signal: Some("tb_sync_fifo.clk".to_string()),
            ..LockstepConfig::default()
        };

        let res_a = run_lockstep(&cfg).unwrap();

        let mut sim = Simulator::from_options(&opts).unwrap();
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::attach(&mut rt, "SyncFifoRef", "fifo").unwrap();
        for spec in &cfg.bindings {
            bridge
                .bind_port(&mut rt, sim.design(), spec.clone())
                .unwrap();
        }
        let sc_dout = bridge
            .bind_sc_port(
                &mut rt,
                "dout",
                BindingDirection::ScToSv,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let sc_samples = std::rc::Rc::new(std::cell::RefCell::new(Vec::new()));

        struct FifoDeltaHook {
            rt: ScRuntime,
            bridge: SvrunScModuleBridge,
            sc_dout: svrun_sc::BoundPortId,
            sc_samples: std::rc::Rc<std::cell::RefCell<Vec<(u64, u64)>>>,
        }
        impl PhaseHook for FifoDeltaHook {
            fn on_initialize_with_state(
                &mut self,
                _design: &svrun::ir::SimDesign,
                state: &StateBuffer,
                _writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                self.bridge.init_sv_to_sc(&mut self.rt, state).unwrap();
                self.rt.elaborate().unwrap();
                while self.rt.step_delta().unwrap() {}
                None
            }
            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                delta: u64,
                state: &StateBuffer,
                _writes: &mut Vec<(svrun::ir::SignalId, Logic4)>,
            ) -> Option<u64> {
                let ps = time * 1_000;
                if self.rt.time_ps() < ps {
                    self.rt.advance_to(ps).unwrap();
                }
                self.bridge
                    .sync_sv_to_sc(&mut self.rt, state, time, delta)
                    .unwrap();
                while self.rt.step_delta().unwrap() {}
                None
            }
            fn on_postponed_with_state(&mut self, time: u64, _state: &StateBuffer) -> bool {
                let v = self
                    .bridge
                    .read_port_logic4(&self.rt, self.sc_dout)
                    .unwrap()
                    .to_u64()
                    .unwrap();
                self.sc_samples.borrow_mut().push((time, v));
                false
            }
        }

        sim.set_phase_hook(Some(Box::new(FifoDeltaHook {
            rt,
            bridge,
            sc_dout,
            sc_samples: std::rc::Rc::clone(&sc_samples),
        })));
        loop {
            match sim.step_delta().unwrap() {
                StopReason::StepComplete => {}
                StopReason::Finished | StopReason::NoEvents => break,
                other => panic!("unexpected stop: {other:?}"),
            }
        }

        let db_b = sim.wavedb();
        let a_sig = res_a
            .dut_wavedb
            .signal_id("tb_sync_fifo.u_dut.dout")
            .unwrap();
        let b_sig = db_b.signal_id("tb_sync_fifo.u_dut.dout").unwrap();
        assert_eq!(res_a.dut_wavedb.samples(a_sig), db_b.samples(b_sig));
        let ref_dout = res_a.ref_wavedb.signal_id("fifo.dout").unwrap();
        for (t, v) in sc_samples.borrow().iter() {
            assert_eq!(
                res_a
                    .ref_wavedb
                    .value_at(ref_dout, *t)
                    .and_then(|x| x.to_u64()),
                Some(*v)
            );
        }
    }
}
