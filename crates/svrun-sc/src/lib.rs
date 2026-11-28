//! Optional C++17 IEEE 1666 SystemC 3.0 / TLM-2.0 adapter crate for `svrun`.
//!
//! All C++ FFI lives strictly inside the private `ffi` module, while the
//! public Rust API is 100% safe and enforces process-global SystemC context
//! serialization and thread affinity. When SystemC 3.0 is not discovered at
//! build time (or `SVRUN_SC_NO_SYSTEMC=1` is set), this crate builds cleanly in
//! stub mode where [`systemc_available`] returns `false` and
//! [`ScRuntime::new`] returns [`ScError::Unsupported`].

#![deny(unsafe_code)]

pub mod bindings;
pub mod cosim;
pub mod error;
#[cfg(svrun_has_systemc)]
#[allow(unsafe_code)]
mod ffi;
pub mod runtime;
pub mod tlm;
pub mod xguard;

pub use bindings::{
    bit4_to_sc_logic_raw, i64_to_sv_words, sc_logic_raw_to_bit4, sc_lv_to_sv_words,
    sv_to_sc_lv_words, sv_words_to_i64, sv_words_to_u64, u64_to_sv_words, BindingDirection,
    BoundPortId, PortBindingSpec, ScModuleHandle, ScPortType, SvrunScModuleBridge,
};
pub use cosim::{
    run_lockstep, run_lockstep_with_setup, LockstepConfig, LockstepPhaseHook, LockstepResult,
};
pub use error::{ScError, ScResult, ScSeverity};
#[cfg(svrun_has_systemc)]
#[doc(hidden)]
pub use runtime::test_probes;
pub use runtime::{systemc_available, ScConfig, ScRuntime};
pub use tlm::{
    bind_tlm_initiator_to_target, read_sv_signal_for_tlm, QuantumKeeper, TlmCmd,
    TlmInitiatorBridge, TlmStatus, TlmTargetBridge, TlmTxn,
};
pub use xguard::{
    coerce_planar_words_in_place, inspect_planar_words, read_and_guard_signal, XGuardEvent,
    XGuardLog, XGuardWordSummary,
};
