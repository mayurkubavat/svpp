//! Rung 3 lockstep TLM-2.0 loosely-timed `SC_THREAD` + `tlm_quantumkeeper`
//! (`DmaQuantumSystem`) co-simulation tests.
//!
//! Isolated in its own integration test binary so retired `SC_THREAD`
//! contexts do not interfere with clean-teardown assertions in other binaries.

#![forbid(unsafe_code)]

#[cfg(not(svrun_has_systemc))]
#[test]
fn test_tlm_threads_cosim_stub_mode() {
    assert!(!svrun_sc::systemc_available());
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::path::PathBuf;
    use std::sync::{Mutex, PoisonError};

    use svrun::{SimOptions, StopReason};
    use svrun_sc::{
        run_lockstep, BindingDirection, LockstepConfig, PortBindingSpec, ScConfig, ScPortType,
        ScRuntime,
    };
    use svrun_wavedb::{EvidencePayload, PortMapping};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    fn fixture_path(rel: &str) -> PathBuf {
        PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("tests/fixtures")
            .join(rel)
    }

    fn dma_config(rtl_rel: &str, stop_on_divergence: bool) -> LockstepConfig {
        let mut sim_options = SimOptions::default().with_top("tb_dma_burst_ctrl");
        sim_options.max_time = 2_000;
        sim_options = sim_options
            .with_file(fixture_path(rtl_rel))
            .with_file(fixture_path("dma_quantum_tlm/tb/tb_dma_burst_ctrl.sv"));

        let bind = |sv: &str, sc: &str, ty: ScPortType| PortBindingSpec {
            sv_path: sv.to_string(),
            sc_port: sc.to_string(),
            direction: BindingDirection::SvToSc,
            port_type: ty,
        };
        let cmp = |ref_sig: &str, dut_sig: &str| PortMapping {
            ref_signal: ref_sig.to_string(),
            dut_signal: dut_sig.to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        };

        LockstepConfig {
            sim_options,
            sc_config: ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(40_000),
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
            comparisons: vec![
                cmp("dma_sys.done_irq", "tb_dma_burst_ctrl.u_dut.done_irq"),
                cmp("dma_sys.beats_done", "tb_dma_burst_ctrl.u_dut.beats_done"),
            ],
            clock_signal: Some("tb_dma_burst_ctrl.clk".to_string()),
            stop_on_divergence,
            ..LockstepConfig::default()
        }
    }

    #[test]
    fn test_dma_quantum_tlm_clean_lockstep_equivalence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = dma_config("dma_quantum_tlm/rtl/dma_burst_ctrl.sv", false);
        let res = run_lockstep(&cfg).unwrap();

        assert!(res.sc_retired);
        assert!(ScRuntime::last_teardown_retired());
        assert!(!res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Finished);
        assert!(res.sim_output.stdout.contains("PASS dma_burst_ctrl"));
        assert_eq!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(
            diff.equivalent,
            "unexpected divergences: {:?}",
            diff.divergences
        );
        assert_eq!(diff.compared_ports, 2);

        let irq_id = res.ref_wavedb.signal_id("dma_sys.done_irq").unwrap();
        let beats_id = res.ref_wavedb.signal_id("dma_sys.beats_done").unwrap();
        // Before 40ns quantum completes (t=45): done_irq == 0
        assert_eq!(
            res.ref_wavedb.value_at(irq_id, 45).unwrap().to_u64(),
            Some(0)
        );
        // Burst 1 completes at t=55 (15 + 40): done_irq == 1, beats == 4
        assert_eq!(
            res.ref_wavedb.value_at(irq_id, 55).unwrap().to_u64(),
            Some(1)
        );
        assert_eq!(
            res.ref_wavedb.value_at(beats_id, 55).unwrap().to_u64(),
            Some(4)
        );
        // Burst 2 completes at t=85 (65 + 20): done_irq == 1, beats == 2
        assert_eq!(
            res.ref_wavedb.value_at(irq_id, 85).unwrap().to_u64(),
            Some(1)
        );
        assert_eq!(
            res.ref_wavedb.value_at(beats_id, 85).unwrap().to_u64(),
            Some(2)
        );
    }

    #[test]
    fn test_dma_quantum_tlm_bug_exact_t_div_45_and_causal_cone() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = dma_config("dma_quantum_tlm/rtl/dma_burst_ctrl_bug.sv", true);
        let res = run_lockstep(&cfg).unwrap();

        assert!(res.sc_retired);
        assert!(res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Stopped);
        assert_eq!(res.sim_output.end_time, 45);

        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(45));
        assert!(diff
            .divergences
            .iter()
            .any(|d| d.dut_signal == "tb_dma_burst_ctrl.u_dut.done_irq"));
        assert_ne!(
            diff.local_causal_cone,
            [] as [svrun_wavedb::DriverConeNode; 0]
        );
        assert!(diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("dma_burst_ctrl_bug.sv"))));
    }
}
