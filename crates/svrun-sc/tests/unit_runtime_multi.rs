//! Multi-run SystemC 3.0 module & coroutine tests for `svrun-sc`.
//!
//! Isolated in its own integration test binary so retired infinite-loop
//! `SC_THREAD` contexts do not affect unrelated test binaries.

#![forbid(unsafe_code)]

#[cfg(not(svrun_has_systemc))]
#[test]
fn test_multi_stub_mode_reports_unavailable() {
    assert!(!svrun_sc::systemc_available());
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::sync::{Mutex, PoisonError};
    use svrun_sc::{test_probes, ScConfig, ScError, ScRuntime, ScSeverity};

    // Keep assertions against process-global `ScRuntime::last_teardown_retired()`
    // deterministic even when cargo test runs test functions in parallel threads.
    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    #[test]
    fn test_delta_chain_sc_method_and_clean_teardown() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let probe = test_probes::attach_delta_chain(&mut rt).unwrap();

            assert!(rt.step_delta().unwrap());
            assert!(rt.has_pending_current());
            assert_eq!(rt.next_pending_ps(), None);
            assert_eq!(test_probes::delta_chain_s3(&rt, probe).unwrap(), 0);

            assert!(rt.step_delta().unwrap());
            assert!(rt.has_pending_current());
            assert_eq!(test_probes::delta_chain_s3(&rt, probe).unwrap(), 0);

            assert!(rt.step_delta().unwrap());
            assert!(rt.has_pending_current());
            assert_eq!(test_probes::delta_chain_s3(&rt, probe).unwrap(), 0);

            assert!(!rt.step_delta().unwrap());
            assert!(!rt.has_pending_current());
            assert_eq!(test_probes::delta_chain_s3(&rt, probe).unwrap(), 3);
            assert_eq!(test_probes::delta_chain_steps(&rt, probe).unwrap(), 4);
            assert!(rt.delta_count() >= 3);
        }
        assert!(!ScRuntime::last_teardown_retired());
    }

    #[test]
    fn test_mixed_delta_and_timed_thread_next_pending_ps() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let probe = test_probes::attach_mixed_delta_timed(&mut rt).unwrap();

        // Delta 0 runs worker() (writes sig=10, wait(3 ns)), leaving on_sig pending
        // at t=0 AND a future timed event at 3_000 ps.
        assert!(rt.step_delta().unwrap());
        assert!(rt.has_pending_current());
        assert_eq!(test_probes::mixed_stage(&rt, probe).unwrap(), 1);
        assert_eq!(rt.next_pending_ps(), Some(3_000));

        // Finish remaining delta at t=0.
        assert!(!rt.step_delta().unwrap());
        assert!(!rt.has_pending_current());
        assert_eq!(test_probes::mixed_sig_seen(&rt, probe).unwrap(), 10);
        assert_eq!(rt.next_pending_ps(), Some(3_000));

        // Advance past t=3_000 ps to t=5_000 ps: worker runs t=3_000 (stage=2, wait 2 ns)
        // and schedules t=5_000, stopping at 5_000 before delta 0 executes.
        rt.advance_to(5_000).unwrap();
        assert_eq!(rt.time_ps(), 5_000);
        assert_eq!(test_probes::mixed_stage(&rt, probe).unwrap(), 2);
        assert!(rt.has_pending_current());

        // Step delta at t=5_000: worker advances stage=3 and schedules wait(5 ns) -> 10_000 ps.
        assert!(!rt.step_delta().unwrap());
        assert_eq!(test_probes::mixed_stage(&rt, probe).unwrap(), 3);
        assert_eq!(rt.next_pending_ps(), Some(10_000));

        rt.advance_to(10_000).unwrap();
        assert!(!rt.step_delta().unwrap());
        assert_eq!(test_probes::mixed_stage(&rt, probe).unwrap(), 4);
        assert_eq!(rt.next_pending_ps(), None);
    }

    #[test]
    fn test_report_error_and_fatal_containment_without_abort() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        // SC_REPORT_ERROR in SC_METHOD
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _probe = test_probes::attach_fatal_report(&mut rt, false, false).unwrap();
            let err = rt.step_delta().unwrap_err();
            match err {
                ScError::Report {
                    severity,
                    id,
                    message,
                    ..
                } => {
                    assert_eq!(severity, ScSeverity::Error);
                    assert_eq!(id, "SVRUN_PROBE_ERROR");
                    assert!(message.contains("synthetic error report"));
                }
                other => panic!("expected ScError::Report, got {other:?}"),
            }
        }

        // SC_REPORT_FATAL in SC_THREAD (must not std::abort())
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _probe = test_probes::attach_fatal_report(&mut rt, true, true).unwrap();
            let err = rt.advance_to(2_000).unwrap_err();
            match err {
                ScError::Report {
                    severity,
                    id,
                    message,
                    ..
                } => {
                    assert_eq!(severity, ScSeverity::Fatal);
                    assert_eq!(id, "SVRUN_PROBE_FATAL");
                    assert!(message.contains("synthetic fatal report"));
                }
                other => panic!("expected ScError::Report(Fatal), got {other:?}"),
            }
        }

        // Subsequent clean runtime in the same process must succeed.
        let mut rt3 = ScRuntime::new(ScConfig::default()).unwrap();
        rt3.advance_to(1_000).unwrap();
        assert_eq!(rt3.time_ps(), 1_000);
    }

    #[test]
    fn test_clean_exit_vs_infinite_thread_retirement_sequence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        // 1. Clean-exit SC_THREAD should NOT require retirement after thread terminates.
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let probe = test_probes::attach_clean_exit_thread(&mut rt).unwrap();
            rt.advance_to(3_000).unwrap();
            assert!(!rt.step_delta().unwrap());
            assert_eq!(test_probes::clean_exit_runs(&rt, probe).unwrap(), 2);
        }
        assert!(!ScRuntime::last_teardown_retired());

        // 2. Three sequential infinite-loop SC_THREAD sessions retire safely without SIGSEGV.
        for iter in 1..=3_u64 {
            {
                let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
                let probe = test_probes::attach_infinite_thread(&mut rt).unwrap();
                rt.advance_to(iter * 2_000).unwrap();
                let _ = rt.step_delta().unwrap();
                assert!(test_probes::infinite_ticks(&rt, probe).unwrap() >= 1);
            }
            assert!(ScRuntime::last_teardown_retired());
        }

        // 3. Follow immediately with a clean SC_METHOD module in the same process.
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let probe = test_probes::attach_delta_chain(&mut rt).unwrap();
            while rt.step_delta().unwrap() {}
            assert_eq!(test_probes::delta_chain_s3(&rt, probe).unwrap(), 3);
        }
        assert!(!ScRuntime::last_teardown_retired());
    }
}
