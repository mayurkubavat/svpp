//! Thread-based TLM-2.0 `tlm_quantumkeeper::sync()` (`SC_THREAD`) and
//! `SC_ONE_WRITER` error-containment tests for `svrun-sc`.
//!
//! Isolated in its own integration test binary so retired `SC_THREAD`
//! coroutines do not affect clean-teardown assertions in `unit_ports_tlm`.

#![forbid(unsafe_code)]

#[cfg(not(svrun_has_systemc))]
#[test]
fn test_threads_stub_mode_reports_unavailable() {
    assert!(!svrun_sc::systemc_available());
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::sync::{Mutex, PoisonError};
    use svrun::Logic4;
    use svrun_sc::{
        BindingDirection, ScConfig, ScError, ScPortType, ScRuntime, ScSeverity,
        SvrunScModuleBridge, TlmInitiatorBridge, TlmStatus, TlmTxn,
    };

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    #[test]
    fn test_dma_quantum_master_sc_thread_and_clean_followup() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(40_000),
            })
            .unwrap();
            let mut dma =
                SvrunScModuleBridge::attach(&mut rt, "DmaQuantumSystem", "dma_sys").unwrap();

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
            let done_irq = dma
                .bind_sc_port(
                    &mut rt,
                    "done_irq",
                    BindingDirection::ScToSv,
                    ScPortType::Bool,
                )
                .unwrap();
            let beats_done = dma
                .bind_sc_port(
                    &mut rt,
                    "beats_done",
                    BindingDirection::ScToSv,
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
                &Logic4::from_u64(32, false, 0),
                0,
                0,
                true,
            )
            .unwrap();
            dma.write_port_logic4(&mut rt, len, &Logic4::from_u64(32, false, 0), 0, 0, true)
                .unwrap();

            rt.advance_to(8_000).unwrap();
            while rt.step_delta().unwrap() {}
            assert_eq!(
                dma.read_port_logic4(&rt, done_irq).unwrap().to_u64(),
                Some(0)
            );

            // Release reset at 8ns, drive start at 10ns, posedge at 15ns
            dma.write_port_logic4(&mut rt, rst_n, &Logic4::from_bool(true), 8, 0, false)
                .unwrap();
            rt.advance_to(10_000).unwrap();
            dma.write_port_logic4(&mut rt, start, &Logic4::from_bool(true), 10, 0, false)
                .unwrap();
            dma.write_port_logic4(
                &mut rt,
                base_addr,
                &Logic4::from_u64(32, false, 0x20),
                10,
                0,
                false,
            )
            .unwrap();
            dma.write_port_logic4(&mut rt, len, &Logic4::from_u64(32, false, 4), 10, 0, false)
                .unwrap();

            // Clock posedge at 15ns starts the 4-beat * 10ns = 40ns DMA burst (completes at 55ns)
            rt.advance_to(15_000).unwrap();
            dma.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 15, 0, false)
                .unwrap();
            while rt.step_delta().unwrap() {}

            rt.advance_to(20_000).unwrap();
            dma.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 20, 0, false)
                .unwrap();
            dma.write_port_logic4(&mut rt, start, &Logic4::from_bool(false), 20, 0, false)
                .unwrap();

            rt.advance_to(45_000).unwrap();
            while rt.step_delta().unwrap() {}
            assert_eq!(
                dma.read_port_logic4(&rt, done_irq).unwrap().to_u64(),
                Some(0)
            );

            rt.advance_to(56_000).unwrap();
            while rt.step_delta().unwrap() {}
            assert_eq!(
                dma.read_port_logic4(&rt, done_irq).unwrap().to_u64(),
                Some(1)
            );
            assert_eq!(
                dma.read_port_logic4(&rt, beats_done).unwrap().to_u64(),
                Some(4)
            );
            assert_eq!(
                dma.read_port_logic4(&rt, last_word).unwrap().to_u64(),
                Some(0xA500_002C)
            );
        }
        assert!(ScRuntime::last_teardown_retired());

        // Subsequent clean SC_METHOD session must succeed without retirement
        {
            let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
            let mut probe =
                SvrunScModuleBridge::attach(&mut rt2, "SigTypesProbe", "probe").unwrap();
            let in_u32 = probe
                .bind_sc_port(
                    &mut rt2,
                    "in_u32",
                    BindingDirection::SvToSc,
                    ScPortType::ScUint(32),
                )
                .unwrap();
            let out_u32 = probe
                .bind_sc_port(
                    &mut rt2,
                    "out_u32",
                    BindingDirection::ScToSv,
                    ScPortType::ScUint(32),
                )
                .unwrap();
            probe
                .write_port_logic4(
                    &mut rt2,
                    in_u32,
                    &Logic4::from_u64(32, false, 41),
                    0,
                    0,
                    true,
                )
                .unwrap();
            while rt2.step_delta().unwrap() {}
            assert_eq!(
                probe.read_port_logic4(&rt2, out_u32).unwrap().to_u64(),
                Some(42)
            );
        }
        assert!(!ScRuntime::last_teardown_retired());
    }

    #[test]
    fn test_threaded_tlm_initiator_b_transport_and_real_qk_sync() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(40_000),
            })
            .unwrap();
            let _sram = SvrunScModuleBridge::attach(&mut rt, "SramTlmTarget", "sram").unwrap();
            let mut init =
                TlmInitiatorBridge::attach_threaded_to_target(&mut rt, "target").unwrap();

            for beat in 0..4u64 {
                let addr = beat * 4;
                let word = 0xCAFE_0000u32 + (beat as u32);
                let mut txn = TlmTxn::write(addr, word.to_le_bytes().to_vec());
                assert_eq!(init.b_transport(&mut rt, &mut txn).unwrap(), TlmStatus::Ok);
                assert_eq!(txn.delay_ps, 10_000);
                init.qk_inc(&mut rt, txn.delay_ps).unwrap();
                assert_eq!(init.qk_need_sync(&rt).unwrap(), beat == 3);
            }

            assert_eq!(rt.time_ps(), 0);
            assert_eq!(init.qk_local_time_ps(&rt).unwrap(), 40_000);
            assert_eq!(init.qk_current_time_ps(&rt).unwrap(), 40_000);

            // Real SC_THREAD tlm_quantumkeeper::sync() -> sc_core::wait(40 ns)
            init.qk_sync_threaded(&mut rt).unwrap();
            assert_eq!(rt.time_ps(), 40_000);
            assert_eq!(init.qk_local_time_ps(&rt).unwrap(), 0);
            assert!(!init.qk_need_sync(&rt).unwrap());

            for beat in 0..4u64 {
                let mut rd = TlmTxn::read(beat * 4, 4);
                assert_eq!(init.b_transport(&mut rt, &mut rd).unwrap(), TlmStatus::Ok);
                let expected = (0xCAFE_0000u32 + (beat as u32)).to_le_bytes();
                assert_eq!(rd.data, expected);
            }
        }
        assert!(ScRuntime::last_teardown_retired());
    }

    #[test]
    fn test_sc_one_writer_conflict_returns_report_error() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _conflict =
                SvrunScModuleBridge::attach(&mut rt, "OneWriterConflictProbe", "conflict").unwrap();
            let err = rt.elaborate().unwrap_err();
            match err {
                ScError::Report {
                    severity, message, ..
                } => {
                    assert_eq!(severity, ScSeverity::Error);
                    assert!(
                        message.contains("more than one driver") || message.contains("sc_signal"),
                        "unexpected SC_ONE_WRITER message: {message}"
                    );
                }
                other => {
                    panic!("expected ScError::Report for SC_ONE_WRITER conflict, got {other:?}")
                }
            }
        }

        // Subsequent session must remain completely healthy.
        let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
        rt2.advance_to(1_000).unwrap();
        assert_eq!(rt2.time_ps(), 1_000);
    }
}
