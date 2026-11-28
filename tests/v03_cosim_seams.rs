//! Milestone M1 integration tests for `svrun` Kernel & `StateBuffer` co-simulation seams.

use std::cell::RefCell;
use std::rc::Rc;

use svrun::backend::{BackendKind, ExecutionConfig};
use svrun::debug::DebugSession;
use svrun::ir::{SignalId, SimDesign};
use svrun::svrun_wavedb::{EvidencePayload, WaveDb};
use svrun::{
    Logic4, PhaseHook, SignalLayout, SimError, SimOptions, SimResult, Simulator, StateBuffer,
    StopReason,
};

struct CoSimStimulusHook {
    clk_id: SignalId,
    d_id: SignalId,
    q_id: SignalId,
    y_id: SignalId,
    next_edge_time: Option<u64>,
    observed_postponed: Rc<RefCell<Vec<(u64, u64, u64)>>>,
    stop_at_time: Option<u64>,
    return_wakeup_from_delta: bool,
}

impl PhaseHook for CoSimStimulusHook {
    fn on_initialize_with_state(
        &mut self,
        design: &SimDesign,
        _state: &StateBuffer,
        writes: &mut Vec<(SignalId, Logic4)>,
    ) -> Option<u64> {
        assert!(design.signal(self.clk_id).is_some());
        writes.push((self.clk_id, Logic4::from_bool(false)));
        writes.push((self.d_id, Logic4::from_u64(8, false, 10)));
        self.next_edge_time = Some(10);
        Some(10)
    }

    fn on_delta_end_with_state(
        &mut self,
        time: u64,
        _delta: u64,
        state: &StateBuffer,
        writes: &mut Vec<(SignalId, Logic4)>,
    ) -> Option<u64> {
        if self.next_edge_time != Some(time) {
            return if self.return_wakeup_from_delta {
                self.next_edge_time
            } else {
                None
            };
        }
        let clk_cur = state
            .layout(self.clk_id.0 as usize)
            .and_then(|l| state.effective_word(l.offset))
            .map_or(0, |(v, _)| v);
        let _ = clk_cur;
        match time {
            10 => {
                // Rising edge 1 at t=10 with d=10 -> q becomes 10, y becomes 11.
                writes.push((self.clk_id, Logic4::from_bool(true)));
                self.next_edge_time = Some(20);
                self.return_wakeup_from_delta.then_some(20)
            }
            20 => {
                // Falling edge at t=20, update d=25.
                writes.push((self.clk_id, Logic4::from_bool(false)));
                writes.push((self.d_id, Logic4::from_u64(8, false, 25)));
                self.next_edge_time = Some(30);
                self.return_wakeup_from_delta.then_some(30)
            }
            30 => {
                // Rising edge 2 at t=30 with d=25 -> q becomes 25, y becomes 26.
                writes.push((self.clk_id, Logic4::from_bool(true)));
                self.next_edge_time = None;
                None
            }
            _ => None,
        }
    }

    fn on_postponed_with_state(&mut self, time: u64, state: &StateBuffer) -> bool {
        let q = state
            .read(self.q_id.0 as usize)
            .and_then(|v| v.to_u64())
            .unwrap_or(0);
        let y = state
            .read(self.y_id.0 as usize)
            .and_then(|v| v.to_u64())
            .unwrap_or(0);
        self.observed_postponed.borrow_mut().push((time, q, y));
        self.stop_at_time == Some(time)
    }

    fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
        self.next_edge_time
    }
}

const DUT_SV: &str = r"
module dut;
    logic clk = 0;
    logic [7:0] d = 8'd0;
    logic [7:0] q = 8'd0;
    logic [7:0] y;

    always_ff @(posedge clk) q <= d;
    assign y = q + 8'd1;
endmodule
";

fn resolve_dut_ids(sim: &Simulator) -> (SignalId, SignalId, SignalId, SignalId) {
    (
        sim.resolve_signal("dut.clk").expect("dut.clk"),
        sim.resolve_signal("dut.d").expect("dut.d"),
        sim.resolve_signal("dut.q").expect("dut.q"),
        sim.resolve_signal("dut.y").expect("dut.y"),
    )
}

#[test]
fn state_buffer_and_signal_layout_root_reexport_forced_planar_reads() {
    let init = Logic4::from_u64(48, false, 0x1234_ABCD_5678);
    let mut buf = StateBuffer::from_inits(&[(48, false, true, init)]);
    let layout: SignalLayout = buf.layout(0).expect("layout 0");
    assert_eq!(layout.word_range(), 0..2);
    assert_eq!(layout.top_mask(), 0xFFFF);

    let mut v = [0u32; 2];
    let mut xz = [0u32; 2];
    assert_eq!(buf.read_effective_words(0, &mut v, &mut xz), Some(2));
    assert_eq!(v, [0xABCD_5678, 0x1234]);
    assert_eq!(xz, [0, 0]);

    let forced_x = Logic4::from_planes(
        48,
        false,
        vec![0x00FF_00FF, 0x0000_00AA],
        vec![0x0F00_0F00, 0x0000_0055],
    );
    assert_eq!(buf.force(0, &forced_x), Some(true));
    assert_eq!(buf.effective_word(0), Some((0x00FF_00FF, 0x0F00_0F00)));
    assert_eq!(buf.effective_word(1), Some((0x00AA, 0x0055)));
    assert_eq!(buf.read_effective_words(0, &mut v, &mut xz), Some(2));
    assert_eq!(v, [0x00FF_00FF, 0x00AA]);
    assert_eq!(xz, [0x0F00_0F00, 0x0055]);
}

struct CoSimRunCapture {
    db: WaveDb,
    observed: Vec<(u64, u64, u64)>,
    delta_count: u64,
}

#[test]
fn simulator_cosim_hook_preserves_under_ai_attribution_and_step_parity() -> SimResult<()> {
    let run_mode = |use_step_delta: bool, backend: BackendKind| -> SimResult<CoSimRunCapture> {
        let opts = SimOptions::from_source("cosim_dut.sv", DUT_SV, 50)
            .with_trace_index(true)
            .with_execution(ExecutionConfig {
                backend,
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            });
        let mut sim = Simulator::from_options(&opts)?;
        let (clk_id, d_id, q_id, y_id) = resolve_dut_ids(&sim);
        let observed = Rc::new(RefCell::new(Vec::new()));
        sim.set_phase_hook(Some(Box::new(CoSimStimulusHook {
            clk_id,
            d_id,
            q_id,
            y_id,
            next_edge_time: None,
            observed_postponed: Rc::clone(&observed),
            stop_at_time: None,
            return_wakeup_from_delta: true,
        })));

        if use_step_delta {
            loop {
                match sim.step_delta()? {
                    StopReason::StepComplete => {}
                    StopReason::NoEvents => break,
                    other => panic!("unexpected step_delta stop reason: {other:?}"),
                }
            }
        } else {
            assert_eq!(sim.run_until(50)?, StopReason::NoEvents);
        }

        assert_eq!(sim.next_event_time(), None);
        assert!(!sim.status().under_ai);
        assert!(!sim.stats(0).under_ai);
        assert_eq!(sim.read_signal(q_id).and_then(|v| v.to_u64()), Some(25));
        assert_eq!(sim.read_signal(y_id).and_then(|v| v.to_u64()), Some(26));

        let db = sim.wavedb();
        let cone = sim.active_driver_cone("dut.d", Some(20), 4, None);
        match cone.payload {
            EvidencePayload::ActiveDriverCone(payload) => {
                assert!(
                    payload
                        .chain
                        .iter()
                        .any(|n| n.path == "dut.d" && n.process.as_deref() == Some("<external>")),
                    "expected <external> attribution for dut.d, got {:?}",
                    payload.chain
                );
            }
            other => panic!("unexpected cone payload: {other:?}"),
        }

        let obs = observed.borrow().clone();
        Ok(CoSimRunCapture {
            db,
            observed: obs,
            delta_count: sim.status().delta_count,
        })
    };

    let t = run_mode(false, BackendKind::CpuScalar)?;
    let d = run_mode(true, BackendKind::CpuScalar)?;

    assert_eq!(
        t.observed,
        vec![(0, 0, 1), (10, 10, 11), (20, 10, 11), (30, 25, 26)]
    );
    assert_eq!(d.observed, t.observed);
    assert_eq!(d.delta_count, t.delta_count);
    assert_eq!(d.db.end_time(), t.db.end_time());
    let d_sig_t = t.db.signal_id("dut.d").expect("dut.d in wavedb");
    let d_sig_d = d.db.signal_id("dut.d").expect("dut.d in wavedb");
    assert_eq!(d.db.samples(d_sig_d), t.db.samples(d_sig_t));

    if cfg!(feature = "parallel") {
        let p = run_mode(false, BackendKind::CpuParallel { threads: Some(2) })?;
        assert_eq!(p.observed, t.observed);
        assert_eq!(p.delta_count, t.delta_count);
        let y_sig_t = t.db.signal_id("dut.y").expect("dut.y in wavedb");
        let y_sig_p = p.db.signal_id("dut.y").expect("dut.y in wavedb");
        assert_eq!(p.db.samples(y_sig_p), t.db.samples(y_sig_t));
    }

    Ok(())
}

#[test]
fn simulator_run_until_time_limit_vs_no_events_and_postponed_stop() -> SimResult<()> {
    let opts = SimOptions::from_source("cosim_limit.sv", DUT_SV, 15);
    let mut sim = Simulator::from_options(&opts)?;
    let (clk_id, d_id, q_id, y_id) = resolve_dut_ids(&sim);
    let observed = Rc::new(RefCell::new(Vec::new()));
    sim.set_phase_hook(Some(Box::new(CoSimStimulusHook {
        clk_id,
        d_id,
        q_id,
        y_id,
        next_edge_time: None,
        observed_postponed: Rc::clone(&observed),
        stop_at_time: Some(10),
        return_wakeup_from_delta: false,
    })));

    // Stops in Postponed at t=10 when on_postponed_with_state returns true.
    assert_eq!(sim.run_until(50)?, StopReason::Stopped);
    assert_eq!(sim.status().time, 10);
    // `return_wakeup_from_delta == false`, so t=20 stays in `next_pending_time` until next run.
    assert_eq!(sim.next_event_time(), None);

    // Step through t=20; next_pending_time will be Some(30), so run_until(25) hits TimeLimit.
    assert_eq!(sim.run_until(25)?, StopReason::TimeLimit);
    assert_eq!(sim.status().time, 20);
    // Pending t=30 > max_time=25 was NOT eagerly inserted into wheel.
    assert_eq!(sim.next_event_time(), None);

    // Resuming up to 40 executes t=30 and finishes with NoEvents.
    assert_eq!(sim.run_until(40)?, StopReason::NoEvents);
    assert_eq!(sim.status().time, 30);
    assert_eq!(sim.read_signal(y_id).and_then(|v| v.to_u64()), Some(26));
    Ok(())
}

#[test]
fn simulator_mid_slot_stop_resume_preserves_wavedb_deltas_and_step_parity() -> SimResult<()> {
    const MID_SLOT_SV: &str = r"
module mid_slot_dut;
    logic clk = 0;
    logic [7:0] a = 8'd0;
    logic [7:0] b = 8'd0;

    always_ff @(posedge clk) a <= 8'd2;
    always @(a) b = a + 8'd10;
endmodule
";

    struct MidSlotHook {
        clk_id: SignalId,
        a_id: SignalId,
        b_id: SignalId,
        driven_t10: bool,
        stopped_once: bool,
    }

    impl PhaseHook for MidSlotHook {
        fn on_signal_change(&mut self, time: u64, signal: SignalId, value: &Logic4) -> bool {
            if time == 10 && signal == self.b_id && value.to_u64() == Some(15) && !self.stopped_once
            {
                self.stopped_once = true;
                return true;
            }
            false
        }

        fn on_initialize_with_state(
            &mut self,
            _design: &SimDesign,
            _state: &StateBuffer,
            _writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            Some(10)
        }

        fn on_delta_end_with_state(
            &mut self,
            time: u64,
            _delta: u64,
            _state: &StateBuffer,
            writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            if time == 10 && !self.driven_t10 {
                self.driven_t10 = true;
                writes.push((self.a_id, Logic4::from_u64(8, false, 5)));
                writes.push((self.clk_id, Logic4::from_bool(true)));
            }
            None
        }
    }

    #[derive(Clone, Copy)]
    enum StepMode {
        RunUntil,
        StepTime,
        StepDelta,
    }

    let run_mode = |mode: StepMode, backend: BackendKind| -> SimResult<(WaveDb, u64, u64)> {
        let opts = SimOptions::from_source("mid_slot.sv", MID_SLOT_SV, 50)
            .with_trace_index(true)
            .with_execution(ExecutionConfig {
                backend,
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            });
        let mut sim = Simulator::from_options(&opts)?;
        let clk_id = sim.resolve_signal("mid_slot_dut.clk").expect("clk");
        let a_id = sim.resolve_signal("mid_slot_dut.a").expect("a");
        let b_id = sim.resolve_signal("mid_slot_dut.b").expect("b");
        sim.set_phase_hook(Some(Box::new(MidSlotHook {
            clk_id,
            a_id,
            b_id,
            driven_t10: false,
            stopped_once: false,
        })));

        let mut saw_stop = false;
        match mode {
            StepMode::RunUntil => {
                assert_eq!(sim.run_until(50)?, StopReason::Stopped);
                assert_eq!(sim.status().time, 10);
                saw_stop = true;
                assert_eq!(sim.run_until(50)?, StopReason::NoEvents);
            }
            StepMode::StepTime => loop {
                match sim.step_time()? {
                    StopReason::StepComplete => {}
                    StopReason::Stopped => {
                        assert_eq!(sim.status().time, 10);
                        assert!(!saw_stop);
                        saw_stop = true;
                    }
                    StopReason::NoEvents => break,
                    other => panic!("unexpected step_time stop reason: {other:?}"),
                }
            },
            StepMode::StepDelta => loop {
                match sim.step_delta()? {
                    StopReason::StepComplete => {}
                    StopReason::Stopped => {
                        assert_eq!(sim.status().time, 10);
                        assert!(!saw_stop);
                        saw_stop = true;
                    }
                    StopReason::NoEvents => break,
                    other => panic!("unexpected step_delta stop reason: {other:?}"),
                }
            },
        }
        assert!(saw_stop);
        assert_eq!(sim.read_signal(a_id).and_then(|v| v.to_u64()), Some(2));
        assert_eq!(sim.read_signal(b_id).and_then(|v| v.to_u64()), Some(12));
        Ok((sim.wavedb(), sim.status().time, sim.status().delta_count))
    };

    let (db_run, t_run, deltas_run) = run_mode(StepMode::RunUntil, BackendKind::CpuScalar)?;
    let (db_time, t_time, deltas_time) = run_mode(StepMode::StepTime, BackendKind::CpuScalar)?;
    let (db_delta, t_delta, deltas_delta) = run_mode(StepMode::StepDelta, BackendKind::CpuScalar)?;

    assert_eq!((t_run, deltas_run), (t_time, deltas_time));
    assert_eq!((t_run, deltas_run), (t_delta, deltas_delta));

    let a_run = db_run.signal_id("mid_slot_dut.a").expect("a in db_run");
    let a_time = db_time.signal_id("mid_slot_dut.a").expect("a in db_time");
    let a_delta = db_delta.signal_id("mid_slot_dut.a").expect("a in db_delta");
    let b_run = db_run.signal_id("mid_slot_dut.b").expect("b in db_run");
    let b_time = db_time.signal_id("mid_slot_dut.b").expect("b in db_time");
    let b_delta = db_delta.signal_id("mid_slot_dut.b").expect("b in db_delta");

    let a_samples = db_run.samples(a_run);
    assert_eq!(db_time.samples(a_time), a_samples);
    assert_eq!(db_delta.samples(a_delta), a_samples);
    assert!(
        a_samples
            .iter()
            .any(|s| s.time == 10 && s.delta == 0 && s.value.val_words() == [5]),
        "expected (10, 0) sample a=5 to survive mid-slot resume, got {a_samples:?}"
    );
    assert!(
        a_samples
            .iter()
            .any(|s| s.time == 10 && s.delta > 0 && s.value.val_words() == [2]),
        "expected (10, >0) NBA sample a=2 after mid-slot resume, got {a_samples:?}"
    );

    let b_samples = db_run.samples(b_run);
    assert_eq!(db_time.samples(b_time), b_samples);
    assert_eq!(db_delta.samples(b_delta), b_samples);
    let b_15 = b_samples
        .iter()
        .find(|s| s.time == 10 && s.value.val_words() == [15])
        .expect("b=15 sample at t=10");
    let b_12 = b_samples
        .iter()
        .find(|s| s.time == 10 && s.value.val_words() == [12])
        .expect("b=12 sample at t=10");
    assert!(b_15.delta > 0);
    assert!(b_12.delta > b_15.delta);

    if cfg!(feature = "parallel") {
        let (db_par, t_par, deltas_par) = run_mode(
            StepMode::RunUntil,
            BackendKind::CpuParallel { threads: Some(2) },
        )?;
        assert_eq!((t_par, deltas_par), (t_run, deltas_run));
        let a_par = db_par.signal_id("mid_slot_dut.a").expect("a in db_par");
        let b_par = db_par.signal_id("mid_slot_dut.b").expect("b in db_par");
        assert_eq!(db_par.samples(a_par), a_samples);
        assert_eq!(db_par.samples(b_par), b_samples);
    }
    Ok(())
}

#[test]
fn simulator_what_if_detaches_and_restores_stateful_phase_hook() -> SimResult<()> {
    use svrun::SimError;

    const WHATIF_SV: &str = r"
module whatif_dut;
    logic clk = 0;
    logic rst = 0;
    logic [7:0] q = 8'd0;

    always_ff @(posedge clk) q <= rst ? 8'd0 : (q + 8'd1);
endmodule
";
    const COMB_LOOP_SV: &str = r"
module comb_loop_dut;
    logic en = 0;
    logic a = 0;
    logic b = 0;

    always_comb a = en ? ~b : 1'b0;
    always_comb b = a;
endmodule
";

    #[derive(Clone, Debug, Default, PartialEq, Eq)]
    struct HookStats {
        inits: usize,
        delta_calls: usize,
        postponed_calls: usize,
        signal_changes: usize,
        ticks_driven: usize,
    }

    struct StatefulClockHook {
        clk_id: SignalId,
        schedule: [u64; 10],
        idx: usize,
        stats: Rc<RefCell<HookStats>>,
    }

    impl StatefulClockHook {
        fn new(clk_id: SignalId, stats: Rc<RefCell<HookStats>>) -> Self {
            Self {
                clk_id,
                schedule: [10, 15, 20, 25, 30, 35, 40, 45, 50, 55],
                idx: 0,
                stats,
            }
        }
    }

    impl PhaseHook for StatefulClockHook {
        fn on_signal_change(&mut self, _time: u64, _signal: SignalId, _value: &Logic4) -> bool {
            self.stats.borrow_mut().signal_changes += 1;
            false
        }

        fn on_initialize_with_state(
            &mut self,
            _design: &SimDesign,
            _state: &StateBuffer,
            _writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            self.stats.borrow_mut().inits += 1;
            self.schedule.get(self.idx).copied()
        }

        fn on_delta_end_with_state(
            &mut self,
            time: u64,
            _delta: u64,
            _state: &StateBuffer,
            writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            self.stats.borrow_mut().delta_calls += 1;
            if self.schedule.get(self.idx).copied() == Some(time) {
                let rising = self.idx.is_multiple_of(2);
                writes.push((self.clk_id, Logic4::from_bool(rising)));
                if rising {
                    self.stats.borrow_mut().ticks_driven += 1;
                }
                self.idx += 1;
                return self.schedule.get(self.idx).copied();
            }
            None
        }

        fn on_postponed_with_state(&mut self, _time: u64, _state: &StateBuffer) -> bool {
            self.stats.borrow_mut().postponed_calls += 1;
            false
        }

        fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
            self.schedule.get(self.idx).copied()
        }
    }

    let opts = SimOptions::from_source("whatif_dut.sv", WHATIF_SV, 100).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts)?;
    let clk_id = sim.resolve_signal("whatif_dut.clk").expect("clk");
    let rst_id = sim.resolve_signal("whatif_dut.rst").expect("rst");
    let q_id = sim.resolve_signal("whatif_dut.q").expect("q");

    let stats = Rc::new(RefCell::new(HookStats::default()));
    sim.set_phase_hook(Some(Box::new(StatefulClockHook::new(
        clk_id,
        Rc::clone(&stats),
    ))));

    // 1. Pre-init what_if (Ok path): hook stats stay all zero and journal records 1 WhatIf.
    let pre_report = sim.what_if(&[(rst_id, Logic4::from_bool(true))], 30)?;
    assert!(pre_report.under_ai);
    assert_eq!(*stats.borrow(), HookStats::default());
    assert_eq!(sim.status().time, 0);
    assert!(!sim.status().under_ai);
    assert_eq!(sim.journal().entries().len(), 1);

    // 2. Real simulation advances cleanly to t=30 with q == 3 and ticks_driven == 3.
    assert_eq!(sim.run_until(30)?, StopReason::TimeLimit);
    assert_eq!(sim.status().time, 30);
    assert_eq!(sim.read_signal(q_id).and_then(|v| v.to_u64()), Some(3));
    assert_eq!(stats.borrow().ticks_driven, 3);

    // 3. Mid-sim what_if (Ok path) + active_driver_cone_with_what_if preserve hook stats and state.
    let mid_stats = stats.borrow().clone();
    let mid_report = sim.what_if(&[(rst_id, Logic4::from_bool(true))], 20)?;
    assert!(mid_report.under_ai);
    assert_eq!(*stats.borrow(), mid_stats);
    assert_eq!(sim.status().time, 30);
    assert_eq!(sim.read_signal(q_id).and_then(|v| v.to_u64()), Some(3));
    assert!(!sim.status().under_ai);

    let _cone = sim.active_driver_cone_with_what_if(
        "whatif_dut.q",
        Some(30),
        4,
        &[(rst_id, Logic4::from_bool(true))],
        20,
    )?;
    assert_eq!(*stats.borrow(), mid_stats);
    assert_eq!(sim.status().time, 30);
    assert!(!sim.status().under_ai);

    // 4. Error-path what_if (invalid SignalId) reattaches hook untouched and leaves under_ai false.
    let err_sig = sim.what_if(&[(SignalId(9999), Logic4::from_bool(true))], 20);
    assert!(matches!(err_sig, Err(SimError::Runtime(_))));
    assert_eq!(*stats.borrow(), mid_stats);
    assert_eq!(sim.status().time, 30);
    assert!(!sim.status().under_ai);

    // 5. Hook remains active for subsequent run_until(100), driving remaining edges at t=40, 50.
    assert_eq!(sim.run_until(100)?, StopReason::NoEvents);
    assert_eq!(sim.read_signal(q_id).and_then(|v| v.to_u64()), Some(5));
    assert_eq!(stats.borrow().ticks_driven, 5);

    // 6. Error-path what_if hitting MAX_DELTA_CYCLES also detaches and reattaches the hook cleanly.
    let loop_opts = SimOptions::from_source("comb_loop.sv", COMB_LOOP_SV, 50);
    let mut loop_sim = Simulator::from_options(&loop_opts)?;
    let en_id = loop_sim.resolve_signal("comb_loop_dut.en").expect("en");
    let loop_stats = Rc::new(RefCell::new(HookStats::default()));
    loop_sim.set_phase_hook(Some(Box::new(StatefulClockHook::new(
        en_id,
        Rc::clone(&loop_stats),
    ))));
    let err_loop = loop_sim.what_if(&[(en_id, Logic4::from_bool(true))], 10);
    assert!(matches!(err_loop, Err(SimError::Runtime(_))));
    assert_eq!(*loop_stats.borrow(), HookStats::default());
    assert!(!loop_sim.status().under_ai);
    assert!(loop_sim.take_phase_hook().is_some());
    Ok(())
}

#[derive(Clone, Copy)]
enum RegressionStepMode {
    RunUntil,
    StepTime,
    StepDelta,
}

fn resolve_sig(sim: &Simulator, path: &str) -> SimResult<SignalId> {
    sim.resolve_signal(path)
}

fn read_u64(sim: &Simulator, id: SignalId, name: &str) -> SimResult<u64> {
    sim.read_signal(id)
        .and_then(|v| v.to_u64())
        .ok_or_else(|| SimError::Runtime(format!("missing/X value for '{name}'")))
}

fn step_with_stop_counter(
    sim: &mut Simulator,
    mode: RegressionStepMode,
    max_time: u64,
    mut on_stop: impl FnMut(&Simulator, usize) -> SimResult<()>,
) -> SimResult<(StopReason, usize)> {
    let mut stops = 0usize;
    let end_reason = match mode {
        RegressionStepMode::RunUntil => loop {
            let reason = sim.run_until(max_time)?;
            if reason == StopReason::Stopped {
                stops += 1;
                on_stop(sim, stops)?;
            } else {
                break reason;
            }
        },
        RegressionStepMode::StepTime => loop {
            let reason = sim.step_time()?;
            if reason == StopReason::Stopped {
                stops += 1;
                on_stop(sim, stops)?;
            } else if matches!(reason, StopReason::NoEvents | StopReason::Finished) {
                break reason;
            } else if reason != StopReason::StepComplete {
                return Err(SimError::Runtime(format!(
                    "unexpected step_time reason: {reason:?}"
                )));
            }
        },
        RegressionStepMode::StepDelta => loop {
            let reason = sim.step_delta()?;
            if reason == StopReason::Stopped {
                stops += 1;
                on_stop(sim, stops)?;
            } else if matches!(reason, StopReason::NoEvents | StopReason::Finished) {
                break reason;
            } else if reason != StopReason::StepComplete {
                return Err(SimError::Runtime(format!(
                    "unexpected step_delta reason: {reason:?}"
                )));
            }
        },
    };
    Ok((end_reason, stops))
}

struct SignalWriteStopHook {
    watched: Vec<SignalId>,
}

impl PhaseHook for SignalWriteStopHook {
    fn on_signal_change(&mut self, _time: u64, signal: SignalId, _value: &Logic4) -> bool {
        self.watched.contains(&signal)
    }
}

#[test]
fn static_and_auto_static_task_mid_process_stop_resume_preserves_locals() -> SimResult<()> {
    const T1_SV: &str = r"
module t1_dut;
    logic [7:0] probe_sig = 8'd0;
    logic [7:0] out_s = 8'd0;
    logic [7:0] out_as = 8'd0;
    logic [7:0] out_aa = 8'd0;
    logic [7:0] out_h = 8'd0;
    logic [7:0] out_nba = 8'd0;
    logic [7:0] out_nested_inner = 8'd0;
    logic [7:0] out_nested_outer = 8'd0;

    task my_static_task;
        logic [7:0] local_x;
        local_x = 8'd42;
        $stop;
        out_s = local_x;
    endtask

    task automatic my_auto_static_task;
        static logic [7:0] s_loc = 8'd0;
        logic [7:0] a_loc;
        s_loc = 8'd77;
        a_loc = 8'd33;
        $stop;
        out_as = s_loc;
        out_aa = a_loc;
    endtask

    task my_hook_static_task;
        logic [7:0] local_x;
        local_x = 8'd42;
        probe_sig = 8'd5;
        out_h = local_x;
    endtask

    task my_nba_static_task;
        logic [7:0] local_nba;
        local_nba = 8'd0;
        local_nba <= 8'd99;
        $stop;
        #1;
        out_nba = local_nba;
    endtask

    task inner_static_task(output logic [7:0] dst);
        logic [7:0] in_loc;
        in_loc = 8'd123;
        $stop;
        dst = in_loc;
    endtask

    task outer_static_task;
        logic [7:0] out_loc;
        out_loc = 8'd88;
        inner_static_task(out_nested_inner);
        out_nested_outer = out_loc;
    endtask

    initial begin
        my_static_task();
        my_auto_static_task();
        my_hook_static_task();
        my_nba_static_task();
        outer_static_task();
    end
endmodule
";

    struct ProbeStopHook {
        probe_id: SignalId,
        stopped: bool,
    }
    impl PhaseHook for ProbeStopHook {
        fn on_signal_change(&mut self, _time: u64, signal: SignalId, value: &Logic4) -> bool {
            if signal == self.probe_id && value.to_u64() == Some(5) && !self.stopped {
                self.stopped = true;
                return true;
            }
            false
        }
    }

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("t1_dut.sv", T1_SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let probe_id = resolve_sig(&sim, "t1_dut.probe_sig")?;
        let out_static_id = resolve_sig(&sim, "t1_dut.out_s")?;
        let out_auto_static_id = resolve_sig(&sim, "t1_dut.out_as")?;
        let out_auto_local_id = resolve_sig(&sim, "t1_dut.out_aa")?;
        let out_hook_id = resolve_sig(&sim, "t1_dut.out_h")?;
        let out_nba_id = resolve_sig(&sim, "t1_dut.out_nba")?;
        let out_nested_inner = resolve_sig(&sim, "t1_dut.out_nested_inner")?;
        let out_nested_outer = resolve_sig(&sim, "t1_dut.out_nested_outer")?;

        sim.set_phase_hook(Some(Box::new(ProbeStopHook {
            probe_id,
            stopped: false,
        })));

        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |s, stop_idx| {
            if stop_idx == 1 {
                assert_eq!(read_u64(s, out_static_id, "out_s")?, 0);
            } else if stop_idx == 3 {
                assert_eq!(read_u64(s, probe_id, "probe_sig")?, 5);
                assert_eq!(read_u64(s, out_hook_id, "out_h")?, 0);
            }
            Ok(())
        })?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 5);
        assert_eq!(read_u64(&sim, out_static_id, "out_s")?, 42);
        assert_eq!(read_u64(&sim, out_auto_static_id, "out_as")?, 77);
        assert_eq!(read_u64(&sim, out_auto_local_id, "out_aa")?, 33);
        assert_eq!(read_u64(&sim, out_hook_id, "out_h")?, 42);
        assert_eq!(read_u64(&sim, out_nba_id, "out_nba")?, 99);
        assert_eq!(read_u64(&sim, out_nested_inner, "out_nested_inner")?, 123);
        assert_eq!(read_u64(&sim, out_nested_outer, "out_nested_outer")?, 88);
    }
    Ok(())
}

#[test]
fn expr_side_effect_stop_inside_blocking_and_nba_assign_completes_lhs() -> SimResult<()> {
    const T2_SV: &str = r"
module t2_dut;
    logic [7:0] b = 8'd0;
    logic [7:0] a = 8'd0;
    logic [7:0] a_nba = 8'd0;
    logic [7:0] mem [0:3];
    logic [7:0] mem_out = 8'd0;

    function automatic logic [7:0] inc_b();
        b = b + 8'd1;
        return b;
    endfunction

    initial begin
        mem[0] = 8'd0;
        mem[1] = 8'd0;
        mem[2] = 8'd0;
        mem[3] = 8'd0;
        a = inc_b();
        a_nba <= inc_b();
        mem[inc_b()] = 8'hAA;
        #1 mem_out = mem[3];
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("t2_dut.sv", T2_SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let b_id = resolve_sig(&sim, "t2_dut.b")?;
        let a_id = resolve_sig(&sim, "t2_dut.a")?;
        let a_nba_id = resolve_sig(&sim, "t2_dut.a_nba")?;
        let mem_out_id = resolve_sig(&sim, "t2_dut.mem_out")?;

        sim.set_phase_hook(Some(Box::new(SignalWriteStopHook {
            watched: vec![b_id],
        })));

        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |s, stop_idx| {
            assert_eq!(read_u64(s, b_id, "b")?, stop_idx as u64);
            if stop_idx == 1 {
                assert_eq!(read_u64(s, a_id, "a")?, 1);
            }
            Ok(())
        })?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 3);
        assert_eq!(read_u64(&sim, b_id, "b")?, 3);
        assert_eq!(read_u64(&sim, a_id, "a")?, 1);
        assert_eq!(read_u64(&sim, a_nba_id, "a_nba")?, 2);
        assert_eq!(read_u64(&sim, mem_out_id, "mem_out")?, 0xAA);
    }
    Ok(())
}

#[test]
fn expr_side_effect_stop_inside_while_cond_preserves_loop() -> SimResult<()> {
    const T3_SV: &str = r"
module t3_dut;
    logic [7:0] b = 8'd0;
    logic [7:0] sum = 8'd0;
    logic [7:0] after_while = 8'd0;

    function automatic logic [7:0] inc_b();
        b = b + 8'd1;
        return b;
    endfunction

    initial begin
        while (inc_b() < 8'd3) begin
            sum = sum + b;
        end
        after_while = 8'd1;
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("t3_dut.sv", T3_SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let b_id = resolve_sig(&sim, "t3_dut.b")?;
        let sum_id = resolve_sig(&sim, "t3_dut.sum")?;
        let after_id = resolve_sig(&sim, "t3_dut.after_while")?;

        sim.set_phase_hook(Some(Box::new(SignalWriteStopHook {
            watched: vec![b_id],
        })));

        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |s, stop_idx| {
            assert_eq!(read_u64(s, b_id, "b")?, stop_idx as u64);
            Ok(())
        })?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 3);
        assert_eq!(read_u64(&sim, b_id, "b")?, 3);
        assert_eq!(read_u64(&sim, sum_id, "sum")?, 3);
        assert_eq!(read_u64(&sim, after_id, "after_while")?, 1);
    }
    Ok(())
}

#[test]
fn expr_side_effect_stop_inside_for_cond_and_step_preserves_loop() -> SimResult<()> {
    const T4_SV: &str = r"
module t4_dut;
    logic [7:0] b = 8'd0;
    logic [7:0] c = 8'd0;
    logic [7:0] count = 8'd0;
    logic [7:0] count_step = 8'd0;

    function automatic logic [7:0] inc_b();
        b = b + 8'd1;
        return b;
    endfunction

    function automatic logic [7:0] inc_c();
        c = c + 8'd1;
        return c;
    endfunction

    initial begin
        for (int i = 0; inc_b() <= 8'd3; i = i + 1) begin
            count = count + 8'd1;
        end
        for (logic [7:0] j = 8'd0; j < 8'd3; j = inc_c()) begin
            count_step = count_step + 8'd1;
        end
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("t4_dut.sv", T4_SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let b_id = resolve_sig(&sim, "t4_dut.b")?;
        let c_id = resolve_sig(&sim, "t4_dut.c")?;
        let count_id = resolve_sig(&sim, "t4_dut.count")?;
        let count_step_id = resolve_sig(&sim, "t4_dut.count_step")?;

        sim.set_phase_hook(Some(Box::new(SignalWriteStopHook {
            watched: vec![b_id, c_id],
        })));

        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |s, stop_idx| {
            if stop_idx <= 4 {
                assert_eq!(read_u64(s, b_id, "b")?, stop_idx as u64);
            } else {
                assert_eq!(read_u64(s, c_id, "c")?, (stop_idx - 4) as u64);
            }
            Ok(())
        })?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 7);
        assert_eq!(read_u64(&sim, b_id, "b")?, 4);
        assert_eq!(read_u64(&sim, count_id, "count")?, 3);
        assert_eq!(read_u64(&sim, c_id, "c")?, 3);
        assert_eq!(read_u64(&sim, count_step_id, "count_step")?, 3);
    }
    Ok(())
}

#[test]
fn expr_side_effect_stop_inside_if_case_repeat_delay_call_return() -> SimResult<()> {
    const T5_SV: &str = r"
module t5_dut;
    logic [7:0] b = 8'd0;
    logic [7:0] c = 8'd0;
    logic [7:0] if_taken = 8'd0;
    logic [7:0] case_arm = 8'd0;
    logic [7:0] case_def = 8'd0;
    logic [7:0] rep_cnt = 8'd0;
    logic [7:0] zero_del_done = 8'd0;
    logic [7:0] del_done = 8'd0;
    logic [7:0] del_time = 8'd0;
    logic [7:0] task_out = 8'd0;
    logic [7:0] ret_out = 8'd0;
    logic [7:0] watched_sig = 8'd0;
    logic [7:0] after_wb = 8'd0;

    function automatic logic [7:0] inc_b();
        b = b + 8'd1;
        return b;
    endfunction

    function automatic logic [7:0] inc_c();
        c = c + 8'd1;
        return c;
    endfunction

    function automatic logic [7:0] inc_b_zero();
        b = b + 8'd1;
        return 8'd0;
    endfunction

    task automatic task_set_out(input logic [7:0] x, input logic [7:0] y, output logic [7:0] o);
        o = x + y;
    endtask

    function automatic logic [7:0] ret_with_inc_b(output logic [7:0] wb);
        wb = 8'd66;
        return inc_b();
        wb = 8'd99;
    endfunction

    task writeback_task(output logic [7:0] o);
        o = 8'd55;
    endtask

    initial begin
        if (inc_b() == 8'd1) if_taken = 8'd11;
        else if_taken = 8'd22;

        case (inc_b())
            8'd99: case_arm = 8'd99;
            inc_c() + 8'd1: case_arm = 8'd22;
            default: case_arm = 8'd77;
        endcase

        case (8'd5)
            inc_c(): case_def = 8'd11;
            default: case_def = 8'd88;
        endcase

        repeat (inc_b()) rep_cnt = rep_cnt + 8'd1;

        #(inc_b_zero()) zero_del_done = 8'd1;
        #(inc_b()) begin
            del_done = 8'd1;
            del_time = $time;
        end

        task_set_out(inc_b(), inc_c(), task_out);
        void'(ret_with_inc_b(ret_out));

        writeback_task(watched_sig);
        after_wb = 8'd1;
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("t5_dut.sv", T5_SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let b_id = resolve_sig(&sim, "t5_dut.b")?;
        let c_id = resolve_sig(&sim, "t5_dut.c")?;
        let if_taken_id = resolve_sig(&sim, "t5_dut.if_taken")?;
        let case_arm_id = resolve_sig(&sim, "t5_dut.case_arm")?;
        let case_def_id = resolve_sig(&sim, "t5_dut.case_def")?;
        let rep_cnt_id = resolve_sig(&sim, "t5_dut.rep_cnt")?;
        let zero_del_id = resolve_sig(&sim, "t5_dut.zero_del_done")?;
        let del_done_id = resolve_sig(&sim, "t5_dut.del_done")?;
        let del_time_id = resolve_sig(&sim, "t5_dut.del_time")?;
        let task_out_id = resolve_sig(&sim, "t5_dut.task_out")?;
        let ret_out_id = resolve_sig(&sim, "t5_dut.ret_out")?;
        let watched_id = resolve_sig(&sim, "t5_dut.watched_sig")?;
        let after_wb_id = resolve_sig(&sim, "t5_dut.after_wb")?;

        sim.set_phase_hook(Some(Box::new(SignalWriteStopHook {
            watched: vec![b_id, c_id, watched_id],
        })));

        let mut saw_wb_stop = false;
        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |s, _stop_idx| {
            if read_u64(s, watched_id, "watched_sig")? == 55 && !saw_wb_stop {
                saw_wb_stop = true;
                assert_eq!(
                    read_u64(s, after_wb_id, "after_wb")?,
                    0,
                    "Frame::CallReturn writeback stop must pause before after_wb = 1"
                );
            }
            Ok(())
        })?;
        assert_eq!(reason, StopReason::NoEvents);
        // Stops: b=1 (If), b=2 (Case1 disc), c=1 (Case1 pat), c=2 (Case2 pat), b=3 (Repeat),
        // b=4 (#0 Delay), b=5 (#5 Delay), b=6 (Call arg0), c=3 (Call arg1), b=7 (Return), watched_sig=55 (CallReturn).
        assert_eq!(stops, 11);
        assert!(saw_wb_stop);
        assert_eq!(read_u64(&sim, b_id, "b")?, 7);
        assert_eq!(read_u64(&sim, c_id, "c")?, 3);
        assert_eq!(read_u64(&sim, if_taken_id, "if_taken")?, 11);
        assert_eq!(read_u64(&sim, case_arm_id, "case_arm")?, 22);
        assert_eq!(read_u64(&sim, case_def_id, "case_def")?, 88);
        assert_eq!(read_u64(&sim, rep_cnt_id, "rep_cnt")?, 3);
        assert_eq!(read_u64(&sim, zero_del_id, "zero_del_done")?, 1);
        assert_eq!(read_u64(&sim, del_done_id, "del_done")?, 1);
        assert_eq!(read_u64(&sim, del_time_id, "del_time")?, 5);
        assert_eq!(read_u64(&sim, task_out_id, "task_out")?, 9);
        assert_eq!(read_u64(&sim, ret_out_id, "ret_out")?, 66);
        assert_eq!(read_u64(&sim, watched_id, "watched_sig")?, 55);
        assert_eq!(read_u64(&sim, after_wb_id, "after_wb")?, 1);
    }

    // Verify `$finish` inside expressions aborts immediately without post-`$finish` writes.
    let fin_cases = [
        r"
module fin_assign;
    logic [7:0] a = 8'd0;
    logic [7:0] after_fin = 8'd0;
    function automatic logic [7:0] fn_fin(); $finish; return 8'd77; endfunction
    initial begin a = fn_fin(); after_fin = 8'd1; end
endmodule
",
        r"
module fin_while;
    logic [7:0] body_ran = 8'd0;
    function automatic logic [7:0] fn_fin(); $finish; return 8'd77; endfunction
    initial begin while (fn_fin() > 8'd0) body_ran = 8'd1; end
endmodule
",
        r"
module fin_if;
    logic [7:0] body_ran = 8'd0;
    function automatic logic [7:0] fn_fin(); $finish; return 8'd77; endfunction
    initial begin if (fn_fin() > 8'd0) body_ran = 8'd1; end
endmodule
",
        r"
module fin_case;
    logic [7:0] body_ran = 8'd0;
    function automatic logic [7:0] fn_fin(); $finish; return 8'd77; endfunction
    initial begin case (fn_fin()) 8'd77: body_ran = 8'd1; default: body_ran = 8'd2; endcase end
endmodule
",
        r"
module fin_call;
    logic [7:0] b = 8'd0;
    logic [7:0] body_ran = 8'd0;
    function automatic logic [7:0] fn_fin(); $finish; return 8'd77; endfunction
    function automatic logic [7:0] inc_b(); b = b + 8'd1; return b; endfunction
    task automatic t(input logic [7:0] x, input logic [7:0] y); body_ran = x + y; endtask
    initial begin t(fn_fin(), inc_b()); end
endmodule
",
    ];
    for (idx, src) in fin_cases.iter().enumerate() {
        let opts = SimOptions::from_source(format!("fin_{idx}.sv"), *src, 50);
        let mut sim = Simulator::from_options(&opts)?;
        assert_eq!(sim.run_until(50)?, StopReason::Finished);
        for sig in &sim.design().signals {
            let val = read_u64(&sim, sig.id, &sig.name)?;
            assert_eq!(
                val, 0,
                "post-$finish write leaked in case {idx} signal {}",
                sig.name
            );
        }
    }

    Ok(())
}

#[cfg(feature = "fst")]
#[test]
fn simulator_with_fst_what_if_and_phase_hook_completes_valid_fst() -> SimResult<()> {
    use fst_reader::{FstFilter, FstHierarchyEntry, FstReader, FstSignalValue};
    use std::collections::BTreeMap;
    use std::path::PathBuf;

    #[derive(Clone, Debug, Default, PartialEq, Eq)]
    struct FstHookStats {
        inits: usize,
        delta_calls: usize,
        postponed_calls: usize,
        signal_changes: usize,
    }

    struct FstCoSimHook {
        clk_id: SignalId,
        d_id: SignalId,
        q_id: SignalId,
        next_edge_time: Option<u64>,
        stopped_at_t10: bool,
        stats: Rc<RefCell<FstHookStats>>,
    }

    impl PhaseHook for FstCoSimHook {
        fn on_signal_change(&mut self, time: u64, signal: SignalId, value: &Logic4) -> bool {
            self.stats.borrow_mut().signal_changes += 1;
            if time == 10
                && signal == self.q_id
                && value.to_u64() == Some(10)
                && !self.stopped_at_t10
            {
                self.stopped_at_t10 = true;
                return true;
            }
            false
        }

        fn on_initialize_with_state(
            &mut self,
            _design: &SimDesign,
            _state: &StateBuffer,
            writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            self.stats.borrow_mut().inits += 1;
            writes.push((self.clk_id, Logic4::from_bool(false)));
            writes.push((self.d_id, Logic4::from_u64(8, false, 10)));
            self.next_edge_time = Some(10);
            Some(10)
        }

        fn on_delta_end_with_state(
            &mut self,
            time: u64,
            _delta: u64,
            _state: &StateBuffer,
            writes: &mut Vec<(SignalId, Logic4)>,
        ) -> Option<u64> {
            self.stats.borrow_mut().delta_calls += 1;
            if self.next_edge_time != Some(time) {
                return None;
            }
            match time {
                10 => {
                    writes.push((self.clk_id, Logic4::from_bool(true)));
                    self.next_edge_time = Some(20);
                    Some(20)
                }
                20 => {
                    writes.push((self.clk_id, Logic4::from_bool(false)));
                    writes.push((self.d_id, Logic4::from_u64(8, false, 25)));
                    self.next_edge_time = Some(30);
                    Some(30)
                }
                30 => {
                    writes.push((self.clk_id, Logic4::from_bool(true)));
                    self.next_edge_time = None;
                    None
                }
                _ => None,
            }
        }

        fn on_postponed_with_state(&mut self, _time: u64, _state: &StateBuffer) -> bool {
            self.stats.borrow_mut().postponed_calls += 1;
            false
        }

        fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
            self.next_edge_time
        }
    }

    let fst_path = PathBuf::from(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("v03_t7_fst_whatif_{}.fst", std::process::id()));
    let _ = std::fs::remove_file(&fst_path);

    let opts = SimOptions::from_source("t7_dut.sv", DUT_SV, 50)
        .with_fst(&fst_path)
        .with_trace_index(true);
    let mut sim = Simulator::from_options(&opts)?;
    let (clk_id, d_id, q_id, y_id) = resolve_dut_ids(&sim);
    let stats = Rc::new(RefCell::new(FstHookStats::default()));
    sim.set_phase_hook(Some(Box::new(FstCoSimHook {
        clk_id,
        d_id,
        q_id,
        next_edge_time: None,
        stopped_at_t10: false,
        stats: Rc::clone(&stats),
    })));

    // 1. Pre-init what_if leaves hook stats at 0 and under_ai false.
    let pre = sim.what_if(&[(d_id, Logic4::from_u64(8, false, 99))], 20)?;
    assert!(pre.under_ai);
    assert_eq!(*stats.borrow(), FstHookStats::default());
    assert!(!sim.status().under_ai);

    // 2. Run until mid-slot StopReason::Stopped at t=10 when q becomes 10.
    assert_eq!(sim.run_until(50)?, StopReason::Stopped);
    assert_eq!(sim.status().time, 10);
    assert_eq!(read_u64(&sim, q_id, "dut.q")?, 10);

    // 3. Mid-stop what_if (Ok), active_driver_cone_with_what_if, and Err what_if.
    let mid_stats = stats.borrow().clone();
    let mid = sim.what_if(&[(d_id, Logic4::from_u64(8, false, 77))], 20)?;
    assert!(mid.under_ai);
    let _cone = sim.active_driver_cone_with_what_if(
        "dut.y",
        Some(10),
        4,
        &[(d_id, Logic4::from_u64(8, false, 77))],
        20,
    )?;
    let err_wi = sim.what_if(&[(SignalId(9999), Logic4::from_bool(true))], 10);
    assert!(matches!(err_wi, Err(SimError::Runtime(_))));
    assert_eq!(*stats.borrow(), mid_stats);
    assert!(!sim.status().under_ai);
    assert_eq!(sim.status().time, 10);

    // 4. Resume to NoEvents (finishes t=10 y=11, t=20 d=25, t=30 q=25, y=26).
    assert_eq!(sim.run_until(50)?, StopReason::NoEvents);
    assert_eq!(sim.status().time, 30);
    assert_eq!(read_u64(&sim, q_id, "dut.q")?, 25);
    assert_eq!(read_u64(&sim, y_id, "dut.y")?, 26);

    // 5. Post-completion what_if preserves hook stats and under_ai.
    let done_stats = stats.borrow().clone();
    let post = sim.what_if(&[(d_id, Logic4::from_u64(8, false, 88))], 10)?;
    assert!(post.under_ai);
    assert_eq!(*stats.borrow(), done_stats);
    assert!(!sim.status().under_ai);

    let db = sim.wavedb();
    drop(sim);

    let mut reader = FstReader::open(std::io::BufReader::new(
        std::fs::File::open(&fst_path)
            .map_err(|e| SimError::Runtime(format!("open fst failed: {e}")))?,
    ))
    .map_err(|e| SimError::Runtime(format!("FstReader::open failed: {e}")))?;
    let header = reader.get_header();
    assert_eq!(header.start_time, 0);
    assert_eq!(header.end_time, 30);

    let mut handle_to_name = BTreeMap::new();
    let mut scope_stack: Vec<String> = Vec::new();
    reader
        .read_hierarchy(|entry| match entry {
            FstHierarchyEntry::Scope { name, .. } => scope_stack.push(name),
            FstHierarchyEntry::UpScope => {
                scope_stack.pop();
            }
            FstHierarchyEntry::Var { name, handle, .. } => {
                let path = if scope_stack.is_empty() {
                    name
                } else {
                    format!("{}.{name}", scope_stack.join("."))
                };
                handle_to_name.insert(handle.get_index(), path);
            }
            _ => {}
        })
        .map_err(|e| SimError::Runtime(format!("read_hierarchy failed: {e}")))?;

    let mut transitions: BTreeMap<String, Vec<(u64, u64)>> = BTreeMap::new();
    reader
        .read_signals(&FstFilter::all(), |time, handle, val| {
            if let Some(name) = handle_to_name.get(&handle.get_index()) {
                if let FstSignalValue::String(bytes) = val {
                    let s = String::from_utf8_lossy(bytes);
                    if let Ok(num) = u64::from_str_radix(s.as_ref(), 2) {
                        transitions
                            .entry(name.clone())
                            .or_default()
                            .push((time, num));
                    }
                }
            }
            Ok::<(), std::convert::Infallible>(())
        })
        .map_err(|e| SimError::Runtime(format!("read_signals failed: {e}")))?;

    let _ = std::fs::remove_file(&fst_path);

    let expected_for = |path: &str| -> SimResult<Vec<(u64, u64)>> {
        let sig = db
            .signal_id(path)
            .ok_or_else(|| SimError::Runtime(format!("missing '{path}' in wavedb")))?;
        let mut out = Vec::new();
        if let Some(init_v) = db.value_at(sig, 0).and_then(|v| v.to_u64()) {
            out.push((0, init_v));
        }
        for sample in db.samples(sig) {
            if let Some(v) = sample.value.to_u64() {
                if out
                    .last()
                    .is_none_or(|&(pt, pv)| !(pt == sample.time && pv == v))
                {
                    out.push((sample.time, v));
                }
            }
        }
        Ok(out)
    };

    for path in ["dut.clk", "dut.d", "dut.q", "dut.y"] {
        let fst_vals = transitions
            .get(path)
            .ok_or_else(|| SimError::Runtime(format!("missing '{path}' in FST")))?;
        let db_vals = expected_for(path)?;
        assert!(
            !fst_vals.is_empty(),
            "expected non-empty FST transitions for {path}"
        );
        // Every FST transition matches the WaveDb sample sequence (no counterfactual values).
        for (t, v) in fst_vals {
            assert!(
                db_vals.iter().any(|&(dt, dv)| dt == *t && dv == *v),
                "unexpected FST sample ({t}, {v}) for {path}; wavedb={db_vals:?}"
            );
        }
    }

    let q_fst = transitions
        .get("dut.q")
        .ok_or_else(|| SimError::Runtime("missing dut.q".to_string()))?;
    assert!(q_fst.contains(&(10, 10)));
    assert!(q_fst.contains(&(30, 25)));
    let y_fst = transitions
        .get("dut.y")
        .ok_or_else(|| SimError::Runtime("missing dut.y".to_string()))?;
    assert!(y_fst.contains(&(10, 11)));
    assert!(y_fst.contains(&(30, 26)));

    Ok(())
}

#[test]
fn nba_local_subcase_a_b_c_d_static_and_auto_call_return() -> SimResult<()> {
    const SV: &str = r"
module nba_local_abcd;
    logic [7:0] out_a = 8'd0;
    logic [7:0] out_a_sl = 8'd0;
    logic [7:0] out_a_cat = 8'd0;
    logic [7:0] cat_sig = 8'd0;
    logic [7:0] out_a0_pre = 8'd0;
    logic [7:0] out_a0_post = 8'd0;
    logic [7:0] out_a0_sl_pre = 8'd0;
    logic [7:0] out_a0_sl_post = 8'd0;

    logic [7:0] out_b1_pre = 8'd0;
    logic [7:0] out_b1_post = 8'd0;
    logic [7:0] out_b1_sl = 8'd0;
    logic [7:0] out_b2_pre = 8'd0;
    logic [7:0] out_b2_post = 8'd0;
    logic [7:0] out_b2_sl = 8'd0;
    logic [7:0] out_b3 = 8'd0;

    logic [7:0] out_c = 8'd0;
    logic [7:0] out_c_sl = 8'd0;
    logic [7:0] out_c_2s = 8'd0;
    logic [7:0] out_c0_pre = 8'd0;
    logic [7:0] out_c0_post = 8'd0;

    logic [7:0] out_d1_pre = 8'd0;
    logic [7:0] out_d1_post = 8'd0;
    logic [7:0] out_d1_sl = 8'd0;
    logic [7:0] out_d2_pre = 8'd0;
    logic [7:0] out_d2_post = 8'd0;
    logic [7:0] out_d2_sl = 8'd0;

    task inner_wait;
        #1;
    endtask

    task inner_wait_zero;
        #0;
    endtask

    // Subcase A: static task schedules local/slice/concat NBA then calls #1 subtask.
    task outer_a;
        logic [7:0] loc;
        logic [7:0] sl;
        logic [7:0] cat_loc;
        loc = 8'd10;
        loc <= 8'd99;
        sl = 8'h05;
        sl[7:4] <= 4'hA;
        cat_loc = 8'd0;
        {cat_loc, cat_sig} <= 16'h7755;
        inner_wait();
        out_a = loc;
        out_a_sl = sl;
        out_a_cat = cat_loc;
    endtask

    // Subcase A (#0 Inactive): subtask returns in Inactive BEFORE NBA, then #1 after NBA.
    task outer_a_zero;
        logic [7:0] loc;
        logic [7:0] sl;
        loc = 8'd10;
        loc <= 8'd99;
        sl = 8'h05;
        sl[7:4] <= 4'hA;
        inner_wait_zero();
        out_a0_pre = loc;
        out_a0_sl_pre = sl;
        #1;
        out_a0_post = loc;
        out_a0_sl_post = sl;
    endtask

    // Subcase B (next-timestamp re-entry): static task returns before NBA, re-called at t+1.
    task ping_b1(
        input logic wr,
        output logic [7:0] obs_pre,
        output logic [7:0] obs_post,
        output logic [7:0] obs_sl
    );
        logic [7:0] s_nba;
        logic [7:0] s_sl;
        if (wr) begin
            s_nba = 8'd10;
            s_nba <= 8'd99;
            s_sl = 8'h05;
            s_sl[7:4] <= 4'hA;
        end else begin
            obs_pre = s_nba;
            obs_post = s_nba;
            obs_sl = s_sl;
        end
    endtask

    // Subcase B (same-timestamp re-entry before NBA, waiting across NBA).
    task ping_b2(
        input logic wr,
        output logic [7:0] obs_pre,
        output logic [7:0] obs_post,
        output logic [7:0] obs_sl
    );
        logic [7:0] s_nba;
        logic [7:0] s_sl;
        if (wr) begin
            s_nba = 8'd10;
            s_nba <= 8'd99;
            s_sl = 8'h05;
            s_sl[7:4] <= 4'hA;
        end else begin
            obs_pre = s_nba;
            #1;
            obs_post = s_nba;
            obs_sl = s_sl;
        end
    endtask

    // Subcase B (Active blocking overwrite overridden by queued NBA).
    task ping_b3(input logic [1:0] op, input logic [7:0] val, output logic [7:0] obs);
        logic [7:0] s_nba;
        if (op == 2'd0) begin
            s_nba = 8'd10;
            s_nba <= 8'd99;
        end else if (op == 2'd1) begin
            s_nba = val;
        end else begin
            obs = s_nba;
        end
    endtask

    // Subcase C: automatic task schedules local/slice/2-state-slice NBA then calls #1 subtask.
    task automatic outer_c;
        logic [7:0] loc;
        logic [7:0] sl;
        bit [7:0] b2;
        loc = 8'd10;
        sl = 8'h05;
        b2 = 8'h05;
        loc <= 8'd99;
        sl[7:4] <= 4'hA;
        b2[7:4] <= 4'b1x0z;
        inner_wait();
        out_c = loc;
        out_c_sl = sl;
        out_c_2s = b2;
    endtask

    // Subcase C (#0 Inactive): automatic task calls #0 subtask (Inactive before NBA) then #1.
    task automatic outer_c_zero;
        logic [7:0] loc;
        loc = 8'd10;
        loc <= 8'd99;
        inner_wait_zero();
        out_c0_pre = loc;
        #1;
        out_c0_post = loc;
    endtask

    // Subcase D: automatic task with static locals returns before NBA, re-entered next/same time.
    task automatic ping_d1(
        input logic wr,
        output logic [7:0] obs_pre,
        output logic [7:0] obs_post,
        output logic [7:0] obs_sl
    );
        static logic [7:0] s_nba = 8'd10;
        static logic [7:0] s_sl = 8'h05;
        if (wr) begin
            s_nba <= 8'd99;
            s_sl[7:4] <= 4'hA;
        end else begin
            obs_pre = s_nba;
            obs_post = s_nba;
            obs_sl = s_sl;
        end
    endtask

    task automatic ping_d2(
        input logic wr,
        output logic [7:0] obs_pre,
        output logic [7:0] obs_post,
        output logic [7:0] obs_sl
    );
        static logic [7:0] s_nba = 8'd10;
        static logic [7:0] s_sl = 8'h05;
        if (wr) begin
            s_nba <= 8'd99;
            s_sl[7:4] <= 4'hA;
        end else begin
            obs_pre = s_nba;
            #1;
            obs_post = s_nba;
            obs_sl = s_sl;
        end
    endtask

    initial begin
        // Same-timestamp tests at t=0 first (all return or wait cleanly).
        ping_b1(1'b1, out_b1_pre, out_b1_post, out_b1_sl);
        ping_d1(1'b1, out_d1_pre, out_d1_post, out_d1_sl);
        ping_b3(2'd0, 8'd0, out_b3);
        ping_b3(2'd1, 8'd20, out_b3);

        // Same-timestamp re-entry while waiting across NBA (fork-like via separate calls):
        // Note: ping_b2(0) and ping_d2(0) run at t=0 Active before t=0 NBA commits.
        // We run them in sequence: first ping_b2(1) returns at t=0 Active, then ping_b2(0) waits #1.
        ping_b2(1'b1, out_b2_pre, out_b2_post, out_b2_sl);
        ping_b2(1'b0, out_b2_pre, out_b2_post, out_b2_sl);
        // Now at t=1 Active: t=0 NBAs for ping_b1, ping_d1, ping_b3 have committed.
        ping_b1(1'b0, out_b1_pre, out_b1_post, out_b1_sl);
        ping_d1(1'b0, out_d1_pre, out_d1_post, out_d1_sl);
        ping_b3(2'd2, 8'd0, out_b3);

        // Same-timestamp re-entry for automatic static local at t=1:
        ping_d2(1'b1, out_d2_pre, out_d2_post, out_d2_sl);
        ping_d2(1'b0, out_d2_pre, out_d2_post, out_d2_sl);

        outer_a();
        outer_a_zero();
        outer_c();
        outer_c_zero();
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("nba_local_abcd.sv", SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |_, _| Ok(()))?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 0);

        let check = |name: &str, expected: u64| -> SimResult<()> {
            let id = resolve_sig(&sim, &format!("nba_local_abcd.{name}"))?;
            assert_eq!(read_u64(&sim, id, name)?, expected, "mismatch on {name}");
            Ok(())
        };

        check("out_a", 99)?;
        check("out_a_sl", 0xA5)?;
        check("out_a_cat", 0x77)?;
        check("cat_sig", 0x55)?;
        check("out_a0_pre", 10)?;
        check("out_a0_sl_pre", 0x05)?;
        check("out_a0_post", 99)?;
        check("out_a0_sl_post", 0xA5)?;

        check("out_b1_pre", 99)?;
        check("out_b1_post", 99)?;
        check("out_b1_sl", 0xA5)?;
        check("out_b2_pre", 10)?;
        check("out_b2_post", 99)?;
        check("out_b2_sl", 0xA5)?;
        check("out_b3", 99)?;

        check("out_c", 99)?;
        check("out_c_sl", 0xA5)?;
        check("out_c_2s", 0x85)?;
        check("out_c0_pre", 10)?;
        check("out_c0_post", 99)?;

        check("out_d1_pre", 99)?;
        check("out_d1_post", 99)?;
        check("out_d1_sl", 0xA5)?;
        check("out_d2_pre", 10)?;
        check("out_d2_post", 99)?;
        check("out_d2_sl", 0xA5)?;
    }
    Ok(())
}

#[test]
fn nba_local_recursive_and_reentrant_automatic_tasks() -> SimResult<()> {
    const SV: &str = r"
module nba_local_rec;
    logic [7:0] out1_a = 8'd0;
    logic [7:0] out1_sl_a = 8'd0;
    logic [7:0] out1_xu_a = 8'd0;
    logic [7:0] out2_a = 8'd0;
    logic [7:0] out2_sl_a = 8'd0;
    logic [7:0] out2_untouched_a = 8'd0;

    logic [7:0] out1_b = 8'd0;
    logic [7:0] out1_sl_b = 8'd0;

    logic [7:0] out_reenter = 8'd0;
    logic [7:0] dummy_c = 8'd0;

    // 2A: Recursive automatic task where depth 2 waits #1 while depth 1 is suspended.
    task automatic rec_wait(
        input int depth,
        output logic [7:0] o_x,
        output logic [7:0] o_xs,
        output logic [7:0] o_xu
    );
        logic [7:0] x;
        logic [7:0] xs;
        logic [7:0] xu;
        if (depth == 1) begin
            x = 8'd1;
            x <= 8'd11;
            xs = 8'h11;
            xs[7:4] <= 4'hA;
            xu = 8'd1;
            xu <= 8'd77;
            rec_wait(2, out2_a, out2_sl_a, out2_untouched_a);
            o_x = x;
            o_xs = xs;
            o_xu = xu;
        end else begin
            x = 8'd2;
            x <= 8'd22;
            xs = 8'h22;
            xs[3:0] <= 4'hB;
            xu = 8'd2;
            #1;
            o_x = x;
            o_xs = xs;
            o_xu = xu;
        end
    endtask

    // 2B: Recursive automatic task where depth 2 schedules NBA and returns immediately.
    task automatic rec_ret_imm(input int depth);
        logic [7:0] x;
        logic [7:0] xs;
        if (depth == 1) begin
            x = 8'd1;
            x <= 8'd11;
            xs = 8'h11;
            rec_ret_imm(2);
            #1;
            out1_b = x;
            out1_sl_b = xs;
        end else begin
            x = 8'd2;
            x <= 8'd22;
            xs = 8'h22;
            xs[7:4] <= 4'hF;
        end
    endtask

    // 2C: Sequential same-depth automatic re-entry at the same Active timestamp.
    task automatic auto_reenter(input logic sched_only, output logic [7:0] obs);
        logic [7:0] x;
        if (sched_only) begin
            x = 8'd10;
            x <= 8'd99;
            obs = 8'd0;
        end else begin
            x = 8'd22;
            #1;
            obs = x;
        end
    endtask

    initial begin
        rec_wait(1, out1_a, out1_sl_a, out1_xu_a);
        rec_ret_imm(1);
        auto_reenter(1'b1, dummy_c);
        auto_reenter(1'b0, out_reenter);
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("nba_local_rec.sv", SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |_, _| Ok(()))?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 0);

        let check = |name: &str, expected: u64| -> SimResult<()> {
            let id = resolve_sig(&sim, &format!("nba_local_rec.{name}"))?;
            assert_eq!(read_u64(&sim, id, name)?, expected, "mismatch on {name}");
            Ok(())
        };

        check("out2_a", 22)?;
        check("out2_sl_a", 0x2B)?;
        check("out2_untouched_a", 2)?;
        check("out1_a", 11)?;
        check("out1_sl_a", 0xA1)?;
        check("out1_xu_a", 77)?;

        check("out1_b", 11)?;
        check("out1_sl_b", 0x11)?;

        check("out_reenter", 22)?;
    }
    Ok(())
}

#[test]
fn nba_local_auto_task_subtask_mid_active_stop_resume() -> SimResult<()> {
    const SV: &str = r"
module nba_local_stop;
    logic [7:0] hook_probe = 8'd0;
    logic [7:0] out_x = 8'd0;
    logic [7:0] out_xs = 8'd0;
    logic [7:0] out_x2 = 8'd0;
    logic [7:0] dummy_w = 8'd0;
    logic [7:0] dummy_r = 8'd0;

    task automatic inner_stop(
        input logic do_wait,
        input logic [7:0] probe_val,
        output logic [7:0] o
    );
        hook_probe = probe_val;
        $stop;
        if (do_wait) #1;
        o = 8'd42;
    endtask

    task automatic outer_stop_wait;
        logic [7:0] x;
        logic [7:0] xs;
        x = 8'd10;
        xs = 8'h05;
        x <= 8'd99;
        xs[7:4] <= 4'hA;
        inner_stop(1'b1, 8'd5, dummy_w);
        out_x = x;
        out_xs = xs;
    endtask

    task automatic outer_stop_ret;
        logic [7:0] x;
        x = 8'd10;
        x <= 8'd99;
        inner_stop(1'b0, 8'd6, dummy_r);
        #1;
        out_x2 = x;
    endtask

    initial begin
        outer_stop_wait();
        outer_stop_ret();
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("nba_local_stop.sv", SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let hook_probe_id = resolve_sig(&sim, "nba_local_stop.hook_probe")?;
        let wait_loc_id = resolve_sig(&sim, "nba_local_stop.out_x")?;
        let wait_slice_id = resolve_sig(&sim, "nba_local_stop.out_xs")?;
        let ret_loc_id = resolve_sig(&sim, "nba_local_stop.out_x2")?;
        let wait_out_arg_id = resolve_sig(&sim, "nba_local_stop.dummy_w")?;
        let ret_out_arg_id = resolve_sig(&sim, "nba_local_stop.dummy_r")?;

        sim.set_phase_hook(Some(Box::new(SignalWriteStopHook {
            watched: vec![hook_probe_id],
        })));

        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |_, _| Ok(()))?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 4);
        assert_eq!(read_u64(&sim, wait_loc_id, "out_x")?, 99);
        assert_eq!(read_u64(&sim, wait_slice_id, "out_xs")?, 0xA5);
        assert_eq!(read_u64(&sim, ret_loc_id, "out_x2")?, 99);
        assert_eq!(read_u64(&sim, wait_out_arg_id, "dummy_w")?, 42);
        assert_eq!(read_u64(&sim, ret_out_arg_id, "dummy_r")?, 42);
    }
    Ok(())
}

#[test]
fn nba_local_top_level_initial_and_always_across_calls() -> SimResult<()> {
    const SV: &str = r"
module nba_local_top;
    logic trig = 1'b0;
    logic [7:0] top_sig = 8'd0;
    logic [7:0] out_init_x = 8'd0;
    logic [7:0] out_init_sl = 8'd0;
    logic [7:0] out_init_cat = 8'd0;
    logic [7:0] out_imm = 8'd0;
    logic [7:0] out_static_in = 8'd0;
    logic [7:0] out_alw_x = 8'd0;
    logic [7:0] out_alw_sl = 8'd0;

    task inner_static_wait;
        logic [7:0] s_in;
        s_in = 8'd33;
        #1;
        out_static_in = s_in;
    endtask

    task inner_static_wait_alw;
        #1;
    endtask

    task automatic inner_imm;
        logic [7:0] tmp;
        tmp = 8'd55;
    endtask

    initial begin
        logic [7:0] top_x;
        logic [7:0] top_sl;
        logic [7:0] top_cat;
        logic [7:0] top_x2;
        top_x = 8'd10;
        top_sl = 8'h05;
        top_cat = 8'd0;
        top_x2 = 8'd10;

        top_x <= 8'd99;
        top_sl[7:4] <= 4'hA;
        top_sl[3:0] <= 4'h5;
        {top_cat[7:4], top_sig[3:0]} <= 8'hC3;
        inner_static_wait();
        out_init_x = top_x;
        out_init_sl = top_sl;
        out_init_cat = top_cat;

        top_x2 <= 8'd99;
        inner_imm();
        #1;
        out_imm = top_x2;

        #1;
        trig = 1'b1;
    end

    always @(posedge trig) begin
        logic [7:0] alw_x;
        logic [7:0] alw_sl;
        alw_x = 8'd10;
        alw_sl = 8'h05;
        alw_x <= 8'd99;
        alw_sl[7:4] <= 4'hD;
        inner_static_wait_alw();
        out_alw_x = alw_x;
        out_alw_sl = alw_sl;
    end
endmodule
";

    for mode in [
        RegressionStepMode::RunUntil,
        RegressionStepMode::StepTime,
        RegressionStepMode::StepDelta,
    ] {
        let opts = SimOptions::from_source("nba_local_top.sv", SV, 50);
        let mut sim = Simulator::from_options(&opts)?;
        let (reason, stops) = step_with_stop_counter(&mut sim, mode, 50, |_, _| Ok(()))?;
        assert_eq!(reason, StopReason::NoEvents);
        assert_eq!(stops, 0);

        let check = |name: &str, expected: u64| -> SimResult<()> {
            let id = resolve_sig(&sim, &format!("nba_local_top.{name}"))?;
            assert_eq!(read_u64(&sim, id, name)?, expected, "mismatch on {name}");
            Ok(())
        };

        check("out_init_x", 99)?;
        check("out_init_sl", 0xA5)?;
        check("out_init_cat", 0xC0)?;
        check("top_sig", 0x03)?;
        check("out_imm", 99)?;
        check("out_static_in", 33)?;
        check("out_alw_x", 99)?;
        check("out_alw_sl", 0xD5)?;
    }
    Ok(())
}
