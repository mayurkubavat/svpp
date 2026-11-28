//! E2E Test Suite 4: Loosely-Timed TLM-2.0 Bridge (`F7`) and Pairwise (`T3-PW-07`, `T3-PW-08`).
//!
//! Isolates `SC_THREAD`-backed `TlmInitiatorBridge::attach_threaded_to_target` and
//! `DmaQuantumSystem` in their own binary, holding `RETIRE_OBSERVATION_LOCK` whenever
//! asserting on `ScRuntime::last_teardown_retired()`.

#![forbid(unsafe_code)]
#![allow(
    clippy::doc_lazy_continuation,
    clippy::similar_names,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic,
    clippy::type_complexity
)]

#[cfg(not(svrun_has_systemc))]
#[test]
fn tlm2_stub_mode_returns_unsupported() {
    use svrun_sc::{
        bind_tlm_initiator_to_target, QuantumKeeper, ScConfig, ScError, ScRuntime, TlmCmd,
        TlmInitiatorBridge, TlmStatus, TlmTargetBridge, TlmTxn,
    };

    assert!(!svrun_sc::systemc_available());
    assert!(matches!(
        ScRuntime::new(ScConfig::default()),
        Err(ScError::Unsupported(_))
    ));
    let txn = TlmTxn::write(0x08, vec![1, 2, 3, 4])
        .with_byte_enable(vec![0xFF; 4])
        .with_delay_ps(5_000)
        .with_streaming_width(4);
    assert_eq!(txn.cmd, TlmCmd::Write);
    assert_eq!(txn.status, TlmStatus::Incomplete);
    let _ = (
        TlmInitiatorBridge::attach_to_target,
        TlmInitiatorBridge::attach_threaded_to_target,
        TlmTargetBridge::attach_handler::<fn(&mut TlmTxn)>,
        QuantumKeeper::new,
        bind_tlm_initiator_to_target,
    );
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::cell::RefCell;
    use std::collections::BTreeMap;
    use std::path::PathBuf;
    use std::rc::Rc;
    use std::sync::{Mutex, PoisonError};

    use svrun::ir::{ScopeId, SignalDecl, SignalId, SimDesign};
    use svrun::value::NetKind;
    use svrun::{DebugSession, Logic4, PhaseHook, SimOptions, Simulator, StateBuffer, StopReason};
    use svrun_sc::{
        bind_tlm_initiator_to_target, read_sv_signal_for_tlm, run_lockstep, BindingDirection,
        LockstepConfig, PortBindingSpec, QuantumKeeper, ScConfig, ScPortType, ScRuntime,
        SvrunScModuleBridge, TlmCmd, TlmInitiatorBridge, TlmStatus, TlmTargetBridge, TlmTxn,
        XGuardLog,
    };
    use svrun_wavedb::{EvidencePayload, PortMapping};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    fn fixture_path(rel: &str) -> PathBuf {
        PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("tests/fixtures")
            .join(rel)
    }

    fn make_design(specs: &[(&str, u32, bool, bool)]) -> (SimDesign, StateBuffer, Vec<SignalId>) {
        let mut design = SimDesign {
            top: "tb".to_string(),
            ..SimDesign::default()
        };
        let mut inits = Vec::with_capacity(specs.len());
        let mut ids = Vec::with_capacity(specs.len());
        for (idx, &(path, width, signed, four_state)) in specs.iter().enumerate() {
            let id = SignalId(idx as u32);
            let name = path.rsplit('.').next().unwrap_or(path).to_string();
            let init = if four_state {
                Logic4::all_x(width, signed)
            } else {
                Logic4::zero(width, signed)
            };
            design.signals.push(SignalDecl {
                id,
                name,
                full_path: path.to_string(),
                scope: ScopeId(0),
                width,
                signed,
                four_state,
                is_net: false,
                net_kind: Some(NetKind::Wire),
                init: init.clone(),
            });
            design.signal_by_path.insert(path.to_string(), id);
            inits.push((width, signed, four_state, init));
            ids.push(id);
        }
        let state = StateBuffer::from_inits(&inits);
        (design, state, ids)
    }

    /// [T1-F07-01] `simple_initiator_socket` → SC `simple_target_socket` WRITE + READ (`0xDEADBEEF` at `addr=8`).
    #[test]
    fn t1_f07_01_initiator_to_sc_target_write_and_read() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _regbank =
                SvrunScModuleBridge::attach(&mut rt, "TlmRegBankTarget", "regbank").unwrap();
            let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "target_socket").unwrap();

            let mut wr = TlmTxn::write(0x08, 0xDEAD_BEEFu32.to_le_bytes().to_vec());
            assert_eq!(init.b_transport(&mut rt, &mut wr).unwrap(), TlmStatus::Ok);

            let mut rd = TlmTxn::read(0x08, 4);
            assert_eq!(init.b_transport(&mut rt, &mut rd).unwrap(), TlmStatus::Ok);
            assert_eq!(rd.data, vec![0xEF, 0xBE, 0xAD, 0xDE]);
        }
        // Also verify delay_ps annotation via SramTlmTarget (+10 ns).
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _sram = SvrunScModuleBridge::attach(&mut rt, "SramTlmTarget", "sram_dly").unwrap();
            let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "target").unwrap();
            let mut wr = TlmTxn::write(0x00, 0x1234_5678u32.to_le_bytes().to_vec());
            assert_eq!(init.b_transport(&mut rt, &mut wr).unwrap(), TlmStatus::Ok);
            assert_eq!(wr.delay_ps, 10_000);
        }
        assert!(!ScRuntime::last_teardown_retired());
    }

    /// [T1-F07-02] SC initiator (`AxiLitePinToTlmBridge`) → Rust `TlmTargetBridge` `b_transport` callback.
    #[test]
    fn t1_f07_02_sc_initiator_to_rust_target_bridge_callback() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut axil =
            SvrunScModuleBridge::attach(&mut rt, "AxiLitePinToTlmBridge", "axil_cb").unwrap();

        let seen: Rc<RefCell<Vec<(TlmCmd, u64, Vec<u8>)>>> = Rc::new(RefCell::new(Vec::new()));
        let seen_cb = Rc::clone(&seen);
        let regs: Rc<RefCell<BTreeMap<u64, u32>>> = Rc::new(RefCell::new(BTreeMap::new()));
        let regs_cb = Rc::clone(&regs);

        let _target =
            TlmTargetBridge::bind_to_initiator(&mut rt, "axil_cb.init_socket", move |txn| {
                seen_cb
                    .borrow_mut()
                    .push((txn.cmd, txn.addr, txn.data.clone()));
                match txn.cmd {
                    TlmCmd::Write if txn.data.len() == 4 => {
                        let w = u32::from_le_bytes(txn.data[..4].try_into().unwrap());
                        regs_cb.borrow_mut().insert(txn.addr, w);
                        txn.status = TlmStatus::Ok;
                    }
                    TlmCmd::Read if txn.data.len() == 4 => {
                        let w = regs_cb.borrow().get(&txn.addr).copied().unwrap_or(0);
                        txn.data.copy_from_slice(&w.to_le_bytes());
                        txn.status = TlmStatus::Ok;
                    }
                    _ => txn.status = TlmStatus::CommandError,
                }
            })
            .unwrap();

        let clk = axil
            .bind_sc_port(&mut rt, "clk", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let rst_n = axil
            .bind_sc_port(&mut rt, "rst_n", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let awvalid = axil
            .bind_sc_port(
                &mut rt,
                "awvalid",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let awaddr = axil
            .bind_sc_port(
                &mut rt,
                "awaddr",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let wvalid = axil
            .bind_sc_port(
                &mut rt,
                "wvalid",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let wdata = axil
            .bind_sc_port(
                &mut rt,
                "wdata",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let wstrb = axil
            .bind_sc_port(
                &mut rt,
                "wstrb",
                BindingDirection::SvToSc,
                ScPortType::ScUint(4),
            )
            .unwrap();
        let bvalid = axil
            .bind_sc_port(
                &mut rt,
                "bvalid",
                BindingDirection::ScToSv,
                ScPortType::Bool,
            )
            .unwrap();
        let bready = axil
            .bind_sc_port(
                &mut rt,
                "bready",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();

        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, rst_n, &Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, bready, &Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        while rt.step_delta().unwrap() {}

        axil.write_port_logic4(&mut rt, awvalid, &Logic4::from_bool(true), 1, 0, false)
            .unwrap();
        axil.write_port_logic4(&mut rt, wvalid, &Logic4::from_bool(true), 1, 0, false)
            .unwrap();
        axil.write_port_logic4(
            &mut rt,
            awaddr,
            &Logic4::from_u64(32, false, 0x0C),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(
            &mut rt,
            wdata,
            &Logic4::from_u64(32, false, 0xCAFE_1234),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(
            &mut rt,
            wstrb,
            &Logic4::from_u64(4, false, 0xF),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 1, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}

        assert_eq!(
            axil.read_port_logic4(&rt, bvalid).unwrap().to_u64(),
            Some(1)
        );
        let log = seen.borrow();
        assert_eq!(log.len(), 1);
        assert_eq!(log[0].0, TlmCmd::Write);
        assert_eq!(log[0].1, 0x0C);
        assert_eq!(log[0].2, 0xCAFE_1234u32.to_le_bytes().to_vec());
    }

    /// [T1-F07-03] `tlm_quantumkeeper` `set_global_quantum` & deferred `need_sync() == false` below quantum.
    #[test]
    fn t1_f07_03_quantumkeeper_deferred_below_quantum() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: Some(20_000),
        })
        .unwrap();
        let mut qk = QuantumKeeper::new(&mut rt).unwrap();
        assert_eq!(qk.global_quantum_ps(&rt).unwrap(), 20_000);
        for _ in 0..3 {
            qk.inc(&mut rt, 5_000).unwrap();
        }
        assert_eq!(qk.local_time_ps(&rt).unwrap(), 15_000);
        assert!(!qk.need_sync(&rt).unwrap());
        assert_eq!(rt.time_ps(), 0);
    }

    /// [T1-F07-04] `tlm_quantumkeeper::sync()` advances SystemC time and resets `local_time = 0`.
    #[test]
    fn t1_f07_04_quantumkeeper_sync_advances_time_and_resets_local() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: Some(20_000),
        })
        .unwrap();
        let mut qk = QuantumKeeper::new(&mut rt).unwrap();
        for _ in 0..4 {
            qk.inc(&mut rt, 5_000).unwrap();
        }
        assert!(qk.need_sync(&rt).unwrap());
        let new_t = qk.sync(&mut rt).unwrap();
        assert_eq!(new_t, 20_000);
        assert_eq!(rt.time_ps(), 20_000);
        assert_eq!(qk.local_time_ps(&rt).unwrap(), 0);
        assert!(!qk.need_sync(&rt).unwrap());
    }

    /// [T1-F07-05] TLM `b_transport` byte-enable partial write preserves disabled bytes.
    #[test]
    fn t1_f07_05_tlm_byte_enable_partial_write() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _regbank = SvrunScModuleBridge::attach(&mut rt, "TlmRegBankTarget", "rb_be").unwrap();
        let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "target_socket").unwrap();

        let mut wr0 = TlmTxn::write(0x08, vec![0xDD, 0xCC, 0xBB, 0xAA]);
        assert_eq!(init.b_transport(&mut rt, &mut wr0).unwrap(), TlmStatus::Ok);

        let mut wr_be = TlmTxn::write(0x08, vec![0x44, 0x33, 0x22, 0x11])
            .with_byte_enable(vec![0xFF, 0x00, 0xFF, 0x00]);
        assert_eq!(
            init.b_transport(&mut rt, &mut wr_be).unwrap(),
            TlmStatus::Ok
        );

        let mut rd = TlmTxn::read(0x08, 4);
        assert_eq!(init.b_transport(&mut rt, &mut rd).unwrap(), TlmStatus::Ok);
        assert_eq!(rd.data, vec![0x44, 0xCC, 0x22, 0xAA]);
    }

    /// [T2-F07-01] Zero quantum (`global_quantum_ps = Some(0)`) requires immediate sync.
    #[test]
    fn t2_f07_01_zero_quantum_triggers_need_sync_immediately() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: Some(0),
        })
        .unwrap();
        let mut qk = QuantumKeeper::new(&mut rt).unwrap();
        assert_eq!(qk.global_quantum_ps(&rt).unwrap(), 0);
        assert!(qk.need_sync(&rt).unwrap());
        qk.inc(&mut rt, 10_000).unwrap();
        assert!(qk.need_sync(&rt).unwrap());
        assert_eq!(qk.sync(&mut rt).unwrap(), 10_000);
        assert_eq!(rt.time_ps(), 10_000);
    }

    /// [T2-F07-02] Oversized quantum (`10_000 ns > max_time 50 ns`) terminates cleanly at `max_time`.
    #[test]
    fn t2_f07_02_oversized_quantum_terminates_cleanly_at_max_time() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut opts = SimOptions::default().with_top("tb_dma_burst_ctrl");
        opts.max_time = 50;
        opts = opts
            .with_file(fixture_path("dma_quantum_tlm/rtl/dma_burst_ctrl.sv"))
            .with_file(fixture_path("dma_quantum_tlm/tb/tb_dma_burst_ctrl.sv"));

        let bind = |sv: &str, sc: &str, ty: ScPortType| PortBindingSpec {
            sv_path: sv.to_string(),
            sc_port: sc.to_string(),
            direction: BindingDirection::SvToSc,
            port_type: ty,
        };
        let cfg = LockstepConfig {
            sim_options: opts,
            sc_config: ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(10_000_000),
            },
            sc_module_type: "DmaQuantumSystem".to_string(),
            sc_instance_name: "dma_sys".to_string(),
            bindings: vec![
                bind("tb_dma_burst_ctrl.clk", "clk", ScPortType::Bool),
                bind("tb_dma_burst_ctrl.rst_n", "rst_n", ScPortType::Bool),
                bind("tb_dma_burst_ctrl.start", "start", ScPortType::Bool),
                bind(
                    "tb_dma_burst_ctrl.base_addr",
                    "base_addr",
                    ScPortType::ScUint(32),
                ),
                bind("tb_dma_burst_ctrl.len", "len", ScPortType::ScUint(32)),
            ],
            comparisons: vec![PortMapping {
                ref_signal: "dma_sys.done_irq".to_string(),
                dut_signal: "tb_dma_burst_ctrl.u_dut.done_irq".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            clock_signal: Some("tb_dma_burst_ctrl.clk".to_string()),
            ..LockstepConfig::default()
        };
        let res = run_lockstep(&cfg).unwrap();
        assert!(res.sc_retired);
        assert!(res.sim_output.end_time <= 50);
    }

    /// [T2-F07-03] Zero-length (`len=0`) & large (`4096 B`) TLM payloads handled cleanly.
    #[test]
    fn t2_f07_03_zero_length_and_4096_byte_tlm_payloads() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _regbank = SvrunScModuleBridge::attach(&mut rt, "TlmRegBankTarget", "rb_len").unwrap();
        let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "target_socket").unwrap();

        let mut zero_rd = TlmTxn::read(0x08, 0);
        assert_eq!(
            init.b_transport(&mut rt, &mut zero_rd).unwrap(),
            TlmStatus::BurstError
        );
        let mut big_wr = TlmTxn::write(0x08, vec![0xAA; 4096]);
        assert_eq!(
            init.b_transport(&mut rt, &mut big_wr).unwrap(),
            TlmStatus::BurstError
        );
        drop(rt);

        // Also verify 0 B and 4096 B intact payload transfer against a Rust TlmTargetBridge handler
        // in a fresh runtime before elaboration starts.
        let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
        let mem: Rc<RefCell<Vec<u8>>> = Rc::new(RefCell::new(vec![0u8; 4096]));
        let mem_cb = Rc::clone(&mem);
        let _rust_target = TlmTargetBridge::attach_handler(&mut rt2, "bulk_target", move |txn| {
            if txn.data.is_empty() {
                txn.status = TlmStatus::Ok;
                return;
            }
            if txn.data.len() == 4096 {
                let mut m = mem_cb.borrow_mut();
                match txn.cmd {
                    TlmCmd::Write => m.copy_from_slice(&txn.data),
                    TlmCmd::Read => txn.data.copy_from_slice(&m),
                    TlmCmd::Ignore => {}
                }
                txn.status = TlmStatus::Ok;
            } else {
                txn.status = TlmStatus::BurstError;
            }
        })
        .unwrap();
        let mut bulk_init = TlmInitiatorBridge::attach_to_target(&mut rt2, "bulk_target").unwrap();
        let mut z = TlmTxn::read(0, 0);
        assert_eq!(
            bulk_init.b_transport(&mut rt2, &mut z).unwrap(),
            TlmStatus::Ok
        );
        let payload: Vec<u8> = (0..4096).map(|i| (i & 0xFF) as u8).collect();
        let mut w4k = TlmTxn::write(0, payload.clone());
        assert_eq!(
            bulk_init.b_transport(&mut rt2, &mut w4k).unwrap(),
            TlmStatus::Ok
        );
        let mut r4k = TlmTxn::read(0, 4096);
        assert_eq!(
            bulk_init.b_transport(&mut rt2, &mut r4k).unwrap(),
            TlmStatus::Ok
        );
        assert_eq!(r4k.data, payload);
    }

    /// [T2-F07-04] TLM error response propagation (`TLM_ADDRESS_ERROR_RESPONSE` & `TLM_COMMAND_ERROR_RESPONSE`).
    #[test]
    fn t2_f07_04_tlm_address_and_command_error_responses() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _regbank = SvrunScModuleBridge::attach(&mut rt, "TlmRegBankTarget", "rb_err").unwrap();
        let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "target_socket").unwrap();

        let mut bad_addr = TlmTxn::read(0xFFFF_FFF0, 4);
        assert_eq!(
            init.b_transport(&mut rt, &mut bad_addr).unwrap(),
            TlmStatus::AddressError
        );

        let mut ign = TlmTxn::ignore(0x08);
        ign.data = vec![0; 4];
        assert_eq!(
            init.b_transport(&mut rt, &mut ign).unwrap(),
            TlmStatus::CommandError
        );
    }

    /// [T2-F07-05] SV→TLM readback containing `X`/`Z` trips X-guard and coerces unknown bytes to `0`.
    #[test]
    fn t2_f07_05_sv_to_tlm_readback_with_xz_trips_xguard_and_coerces() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let (_design, mut state, ids) = make_design(&[("tb.tlm_bus", 32, false, true)]);
        state.write(
            ids[0].0 as usize,
            &Logic4::from_planes(32, false, vec![0xABCD_0055], vec![0x0000_00FF]),
        );
        let mut log = XGuardLog::new();
        let bytes = read_sv_signal_for_tlm(
            &state,
            ids[0],
            "tb.tlm_bus",
            "tlm_target",
            12,
            0,
            4,
            &mut log,
        )
        .unwrap();
        assert_eq!(bytes, vec![0x00, 0x00, 0xCD, 0xAB]);
        assert_eq!(log.len(), 1);
        assert_eq!(log.events()[0].xz_bit_count, 8);
    }

    /// [T3-PW-07] Pairwise (`F5+F7`): `tlm_quantumkeeper` (`inc` + `schedule_sync` / `qk_sync_threaded`) interleaves with SV wheel.
    #[test]
    fn t3_pw_07_quantumkeeper_sync_interleaves_with_sv_wheel() {
        struct QkWheelHook {
            rt: ScRuntime,
            qk: QuantumKeeper,
            qk_seen_id: SignalId,
            visited_times: Rc<RefCell<Vec<u64>>>,
            wrote: bool,
        }
        impl PhaseHook for QkWheelHook {
            fn on_initialize_with_state(
                &mut self,
                _design: &SimDesign,
                _state: &StateBuffer,
                _writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                self.rt.elaborate().unwrap();
                for _ in 0..4 {
                    self.qk.inc(&mut self.rt, 3_000).unwrap();
                }
                assert!(self.qk.need_sync(&self.rt).unwrap());
                assert_eq!(self.qk.schedule_sync(&mut self.rt).unwrap(), Some(12_000));
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                _delta: u64,
                _state: &StateBuffer,
                writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                self.visited_times.borrow_mut().push(time);
                let target_ps = time * 1_000;
                if self.rt.time_ps() < target_ps {
                    self.rt.advance_to(target_ps).unwrap();
                }
                while self.rt.step_delta().unwrap() {}
                if time == 12 && self.rt.time_ps() >= 12_000 && !self.wrote {
                    self.wrote = true;
                    writes.push((self.qk_seen_id, Logic4::from_u64(32, false, 42)));
                }
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }

            fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
                self.rt.next_pending_ps().map(|ps| ps.div_ceil(1_000))
            }
        }

        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(12_000),
            })
            .unwrap();
            let _sram = SvrunScModuleBridge::attach(&mut rt, "SramTlmTarget", "sram_pw07").unwrap();
            let mut init =
                TlmInitiatorBridge::attach_threaded_to_target(&mut rt, "target").unwrap();
            for beat in 0..4_u64 {
                let mut wr = TlmTxn::write(beat * 4, (0x1000 + beat as u32).to_le_bytes().to_vec());
                assert_eq!(init.b_transport(&mut rt, &mut wr).unwrap(), TlmStatus::Ok);
                init.qk_inc(&mut rt, 3_000).unwrap();
                assert_eq!(init.qk_need_sync(&rt).unwrap(), beat == 3);
            }
            init.qk_sync_threaded(&mut rt).unwrap();
            assert_eq!(rt.time_ps(), 12_000);
        }
        assert!(ScRuntime::last_teardown_retired());

        // Verify QuantumKeeper::schedule_sync wakes SV Kernel::wheel at t=12 (between #5 clk edges 10 and 15).
        let sv = r"
module top;
    logic clk = 1'b0;
    logic [31:0] qk_seen;
    always #5 clk = ~clk;
    initial begin
        qk_seen = 32'd0;
        #20;
        $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("pw07_qk_wheel.sv", sv, 50).with_trace_index(true);
        opts.frontend.tops.push("top".to_string());
        let mut sim = Simulator::from_options(&opts).unwrap();
        let qk_seen_id = sim.resolve_signal("top.qk_seen").unwrap();

        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: Some(10_000),
        })
        .unwrap();
        let qk = QuantumKeeper::new(&mut rt).unwrap();
        let visited_times = Rc::new(RefCell::new(Vec::new()));

        sim.set_phase_hook(Some(Box::new(QkWheelHook {
            rt,
            qk,
            qk_seen_id,
            visited_times: Rc::clone(&visited_times),
            wrote: false,
        })));
        assert_eq!(sim.run_until(50).unwrap(), StopReason::Finished);
        drop(sim.take_phase_hook());

        assert!(
            visited_times.borrow().contains(&12),
            "SV Kernel::wheel never woke at tick 12: {:?}",
            *visited_times.borrow()
        );
        let dut_wavedb = sim.wavedb();
        let qk_seen_wave_id = dut_wavedb.signal_id("top.qk_seen").unwrap();
        let samples = dut_wavedb.samples(qk_seen_wave_id);
        assert!(
            samples
                .iter()
                .any(|s| s.time == 12 && s.value.to_u64() == Some(42)),
            "expected exact t=12 sample with value 42, got {samples:?}"
        );
        assert!(
            !samples
                .iter()
                .any(|s| s.time == 0 && s.value.to_u64() == Some(42)),
            "qk_seen must remain 0 at t=0, got {samples:?}"
        );
    }

    /// [T3-PW-08] Pairwise (`F7+F8`): TLM-2.0 `b_transport` target reading live SV `StateBuffer` `X` records `XGuardEvent` and returns coerced `0` bytes.
    #[test]
    fn t3_pw_08_tlm_b_transport_target_readback_from_sv_x_state() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let (_d, mut state, ids) = make_design(&[("tb.reg_x", 32, false, true)]);
        state.write(
            ids[0].0 as usize,
            &Logic4::from_planes(32, false, vec![0xDEAD_0000], vec![0x0000_FFFF]),
        );
        let state = Rc::new(state);
        let sig_id = ids[0];
        let xg_log = Rc::new(RefCell::new(XGuardLog::new()));
        let xg_cb = Rc::clone(&xg_log);
        let st_cb = Rc::clone(&state);

        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _target = TlmTargetBridge::attach_handler(&mut rt, "sv_x_target", move |txn| {
            if txn.cmd == TlmCmd::Read && txn.data.len() == 4 {
                let mut log = xg_cb.borrow_mut();
                let bytes = read_sv_signal_for_tlm(
                    &st_cb,
                    sig_id,
                    "tb.reg_x",
                    "sv_x_target",
                    7,
                    0,
                    4,
                    &mut log,
                )
                .unwrap();
                txn.data.copy_from_slice(&bytes);
                txn.status = TlmStatus::Ok;
            }
        })
        .unwrap();

        let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "sv_x_target").unwrap();
        let mut rd = TlmTxn::read(0x00, 4);
        assert_eq!(init.b_transport(&mut rt, &mut rd).unwrap(), TlmStatus::Ok);
        assert_eq!(rd.data, vec![0x00, 0x00, 0xAD, 0xDE]);
        assert_eq!(xg_log.borrow().len(), 1);
        assert_eq!(xg_log.borrow().events()[0].xz_bit_count, 16);
        drop(rt);

        // Also test bind_tlm_initiator_to_target explicitly in a fresh pre-elaboration runtime.
        let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
        let _target2 = TlmTargetBridge::attach_handler(&mut rt2, "explicit_t", |t| {
            t.status = TlmStatus::Ok;
        })
        .unwrap();
        let _axil =
            SvrunScModuleBridge::attach(&mut rt2, "AxiLitePinToTlmBridge", "axil_pw08").unwrap();
        bind_tlm_initiator_to_target(&mut rt2, "axil_pw08.init_socket", "explicit_t").unwrap();
        let _ = (run_lockstep, EvidencePayload::DiffTraces);
    }
}
