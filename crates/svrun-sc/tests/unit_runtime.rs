//! Unit tests for `svrun-sc` discovery, configuration, stub mode, locking, and empty lifecycle.

#![forbid(unsafe_code)]

use svrun::SimError;
use svrun_sc::{systemc_available, ScConfig, ScError, ScRuntime, ScSeverity};

#[test]
fn test_systemc_discovery_and_config_validation() {
    let default_cfg = ScConfig::default();
    assert_eq!(default_cfg.timescale_ps_per_tick, 1_000);
    assert_eq!(default_cfg.global_quantum_ps, None);
    assert_eq!(default_cfg.tick_to_ps(5).unwrap(), 5_000);

    let zero_cfg = ScConfig {
        timescale_ps_per_tick: 0,
        global_quantum_ps: None,
    };
    let err = zero_cfg.validate().unwrap_err();
    assert_eq!(err.code(), "E_SC_INVALID_CONFIG");
    assert!(matches!(err, ScError::InvalidConfig(_)));

    let ovf_cfg = ScConfig {
        timescale_ps_per_tick: u64::MAX,
        global_quantum_ps: None,
    };
    assert!(matches!(
        ovf_cfg.tick_to_ps(2),
        Err(ScError::InvalidConfig(_))
    ));

    let new_err = ScRuntime::new(zero_cfg);
    assert!(matches!(new_err, Err(ScError::InvalidConfig(_))));
}

#[test]
fn test_error_conversions_and_codes() {
    let sim_unsupported: SimError = ScError::Unsupported("missing".to_string()).into();
    assert_eq!(sim_unsupported.code(), "E_UNSUPPORTED_BACKEND");

    let sim_invalid: SimError = ScError::InvalidConfig("bad".to_string()).into();
    assert_eq!(sim_invalid.code(), "E_INVALID_OPTION");

    let sc_from_sim = ScError::from(SimError::Runtime("boom".to_string()));
    assert_eq!(sc_from_sim.code(), "E_RUNTIME");
    let sim_roundtrip: SimError = sc_from_sim.into();
    assert_eq!(sim_roundtrip.code(), "E_RUNTIME");

    let report_err = ScError::Report {
        severity: ScSeverity::Fatal,
        id: "TEST".to_string(),
        message: "fatal".to_string(),
        time_ps: 100,
    };
    assert_eq!(report_err.code(), "E_SC_REPORT");
    assert!(report_err.to_string().contains("FATAL"));
}

#[cfg(not(svrun_has_systemc))]
#[test]
fn test_stub_mode_returns_unsupported() {
    assert!(!systemc_available());
    let Err(err) = ScRuntime::new(ScConfig::default()) else {
        panic!("expected Unsupported error in stub mode");
    };
    assert_eq!(err.code(), "E_SC_UNSUPPORTED");
    assert!(matches!(err, ScError::Unsupported(_)));
    let sim_err: SimError = err.into();
    assert_eq!(sim_err.code(), "E_UNSUPPORTED_BACKEND");
}

#[cfg(svrun_has_systemc)]
#[test]
fn test_empty_runtime_lifecycle_and_time_advance() {
    assert!(systemc_available());

    let mut rt = ScRuntime::new(ScConfig {
        timescale_ps_per_tick: 1_000,
        global_quantum_ps: Some(50_000),
    })
    .unwrap();

    assert_eq!(rt.time_ps(), 0);
    assert!(!rt.has_pending_current());
    assert_eq!(rt.next_pending_ps(), None);
    assert!(!rt.is_stopped());

    rt.elaborate().unwrap();
    // Idempotent second elaborate call.
    rt.elaborate().unwrap();

    assert!(!rt.step_delta().unwrap());
    // Subsequent step_delta short-circuits cleanly without error.
    assert!(!rt.step_delta().unwrap());
    assert_eq!(rt.time_ps(), 0);

    rt.advance_to(10_000).unwrap();
    assert_eq!(rt.time_ps(), 10_000);
    // Equal-time advance is a clean no-op.
    rt.advance_to(10_000).unwrap();

    let back_err = rt.advance_to(5_000).unwrap_err();
    assert_eq!(back_err.code(), "E_SC_INVALID_TIME");
    assert!(matches!(
        back_err,
        ScError::InvalidTime {
            current_ps: 10_000,
            target_ps: 5_000
        }
    ));

    drop(rt);
    assert!(!ScRuntime::last_teardown_retired());
}

#[cfg(svrun_has_systemc)]
#[test]
fn test_same_thread_reentrancy_returns_session_active() {
    let _rt1 = ScRuntime::new(ScConfig::default()).unwrap();
    let Err(err) = ScRuntime::new(ScConfig::default()) else {
        panic!("expected SessionActive on same-thread reentrancy");
    };
    assert_eq!(err.code(), "E_SC_SESSION_ACTIVE");
    assert!(matches!(err, ScError::SessionActive));
}

#[cfg(svrun_has_systemc)]
#[test]
fn test_concurrent_threads_serialize_cleanly() {
    let mut handles = Vec::new();
    for idx in 0..4_u64 {
        handles.push(std::thread::spawn(move || {
            let quantum = (idx + 1) * 10_000;
            let mut rt = ScRuntime::new(ScConfig {
                timescale_ps_per_tick: 1_000,
                global_quantum_ps: Some(quantum),
            })
            .unwrap();
            assert_eq!(rt.config().global_quantum_ps, Some(quantum));
            assert!(!rt.step_delta().unwrap());
            rt.advance_to((idx + 1) * 2_000).unwrap();
            assert_eq!(rt.time_ps(), (idx + 1) * 2_000);
        }));
    }
    for h in handles {
        h.join().unwrap();
    }
}

#[cfg(svrun_has_systemc)]
#[test]
fn test_panic_while_holding_runtime_recovers_lock() {
    let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _ = rt.step_delta().unwrap();
        panic!("intentional panic while holding ScRuntime");
    }));
    assert!(res.is_err());

    let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
    rt2.advance_to(1_000).unwrap();
    assert_eq!(rt2.time_ps(), 1_000);
}
