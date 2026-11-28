//! Isolated C++17 SystemC 3.0 FFI boundary.
//!
//! All `unsafe` blocks in `crates/svrun-sc` are confined strictly to this module.
//! Every `extern "C"` call is serialized by the process-global session lock in
//! `runtime.rs`, and the C++ shim catches all `sc_report` / `std::exception` /
//! unknown exceptions before returning across the ABI boundary.

use std::cell::RefCell;
use std::ffi::{c_char, c_void, CString};
use std::marker::PhantomData;
use std::pin::Pin;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, PoisonError};

use crate::error::{ScError, ScResult, ScSeverity};
use crate::tlm::{TlmCmd, TlmStatus, TlmTxn};

const SVRUN_SC_OK: i32 = 0;
const SVRUN_SC_ERR_INVALID_ARG: i32 = 1;
const SVRUN_SC_ERR_STOPPED: i32 = 3;
const SVRUN_SC_ERR_FATAL_REPORT: i32 = 4;
const SVRUN_SC_ERR_INVALID_TIME: i32 = 6;
const SVRUN_SC_ERR_DELTA_LIMIT: i32 = 7;

static NEXT_HANDLE_SESSION_ID: AtomicU64 = AtomicU64::new(1);

#[repr(C)]
struct SvrunScRuntime {
    _private: [u8; 0],
    _marker: PhantomData<(*mut u8, std::marker::PhantomPinned)>,
}

#[repr(C)]
struct SvrunScProbe {
    _private: [u8; 0],
    _marker: PhantomData<(*mut u8, std::marker::PhantomPinned)>,
}

#[repr(C)]
struct SvrunScModule {
    _private: [u8; 0],
    _marker: PhantomData<(*mut u8, std::marker::PhantomPinned)>,
}

#[repr(C)]
struct SvrunScPort {
    _private: [u8; 0],
    _marker: PhantomData<(*mut u8, std::marker::PhantomPinned)>,
}

#[repr(C)]
struct SvrunScTlmInitiator {
    _private: [u8; 0],
    _marker: PhantomData<(*mut u8, std::marker::PhantomPinned)>,
}

#[repr(C)]
struct SvrunScTlmTarget {
    _private: [u8; 0],
    _marker: PhantomData<(*mut u8, std::marker::PhantomPinned)>,
}

#[repr(C)]
struct SvrunScQuantumKeeper {
    _private: [u8; 0],
    _marker: PhantomData<(*mut u8, std::marker::PhantomPinned)>,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct SvrunScStatus {
    code: i32,
    severity: i32,
    time_ps: u64,
    id: [c_char; 128],
    msg: [c_char; 512],
}

impl Default for SvrunScStatus {
    fn default() -> Self {
        Self {
            code: SVRUN_SC_OK,
            severity: -1,
            time_ps: 0,
            id: [0; 128],
            msg: [0; 512],
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct SvrunScConfig {
    timescale_ps_per_tick: u64,
    global_quantum_ps: u64,
    has_global_quantum: u8,
}

#[repr(C)]
struct SvrunScTlmTxn {
    cmd: i32,
    addr: u64,
    data: *mut u8,
    data_len: u32,
    byte_enable: *const u8,
    byte_enable_len: u32,
    streaming_width: u32,
    delay_ps: u64,
    status: i32,
    dmi_allowed: u8,
}

type SvrunScTlmTargetCallback = extern "C" fn(
    user_data: *mut c_void,
    cmd: i32,
    addr: u64,
    data: *mut u8,
    data_len: u32,
    byte_enable: *const u8,
    byte_enable_len: u32,
    streaming_width: u32,
    io_delay_ps: *mut u64,
    out_status: *mut i32,
    out_panicked: *mut u8,
    out_panic_msg: *mut c_char,
    panic_msg_cap: usize,
);

extern "C" {
    fn svrun_sc_runtime_create(
        cfg: *const SvrunScConfig,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScRuntime;
    fn svrun_sc_runtime_destroy(rt: *mut SvrunScRuntime);

    fn svrun_sc_runtime_elaborate(rt: *mut SvrunScRuntime, out_status: *mut SvrunScStatus) -> i32;
    fn svrun_sc_runtime_step_delta(
        rt: *mut SvrunScRuntime,
        out_more_deltas: *mut u8,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_runtime_advance_to(
        rt: *mut SvrunScRuntime,
        target_ps: u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_runtime_set_max_deltas(
        rt: *mut SvrunScRuntime,
        max_deltas: u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;

    fn svrun_sc_runtime_has_pending_current(rt: *const SvrunScRuntime) -> u8;
    fn svrun_sc_runtime_next_pending_ps(rt: *const SvrunScRuntime, out_ps: *mut u64) -> u8;
    fn svrun_sc_runtime_time_ps(rt: *const SvrunScRuntime) -> u64;
    fn svrun_sc_runtime_delta_count(rt: *const SvrunScRuntime) -> u64;
    fn svrun_sc_runtime_is_stopped(rt: *const SvrunScRuntime) -> u8;
    fn svrun_sc_runtime_last_teardown_retired() -> u8;

    fn svrun_sc_probe_attach_delta_chain(
        rt: *mut SvrunScRuntime,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScProbe;
    fn svrun_sc_probe_delta_chain_s3(probe: *const SvrunScProbe) -> u32;
    fn svrun_sc_probe_delta_chain_steps(probe: *const SvrunScProbe) -> u32;

    fn svrun_sc_probe_attach_mixed_delta_timed(
        rt: *mut SvrunScRuntime,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScProbe;
    fn svrun_sc_probe_mixed_stage(probe: *const SvrunScProbe) -> u32;
    fn svrun_sc_probe_mixed_sig_seen(probe: *const SvrunScProbe) -> u32;

    fn svrun_sc_probe_attach_clean_exit_thread(
        rt: *mut SvrunScRuntime,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScProbe;
    fn svrun_sc_probe_clean_exit_runs(probe: *const SvrunScProbe) -> u32;

    fn svrun_sc_probe_attach_infinite_thread(
        rt: *mut SvrunScRuntime,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScProbe;
    fn svrun_sc_probe_infinite_ticks(probe: *const SvrunScProbe) -> u32;

    fn svrun_sc_probe_attach_fatal_report(
        rt: *mut SvrunScRuntime,
        is_fatal: u8,
        in_thread: u8,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScProbe;
    fn svrun_sc_probe_attach_timed_delta_loop(
        rt: *mut SvrunScRuntime,
        delay_ps: u64,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScProbe;

    // Port & module binding FFI (svrun_sc_ports)
    fn svrun_sc_module_attach(
        rt: *mut SvrunScRuntime,
        type_name: *const c_char,
        instance_name: *const c_char,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScModule;
    fn svrun_sc_module_find_port(
        mod_ptr: *mut SvrunScModule,
        port_name: *const c_char,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScPort;
    fn svrun_sc_module_port_count(mod_ptr: *const SvrunScModule) -> u32;
    fn svrun_sc_port_create_standalone(
        rt: *mut SvrunScRuntime,
        name: *const c_char,
        kind: i32,
        width: u32,
        dir: i32,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScPort;
    fn svrun_sc_port_meta(
        port: *const SvrunScPort,
        out_kind: *mut i32,
        out_width: *mut u32,
        out_dir: *mut i32,
    ) -> i32;
    fn svrun_sc_port_write_planar(
        rt: *mut SvrunScRuntime,
        port: *mut SvrunScPort,
        val_words: *const u32,
        xz_words: *const u32,
        word_len: usize,
        init_no_event: u8,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_port_read_planar(
        rt: *const SvrunScRuntime,
        port: *const SvrunScPort,
        out_val_words: *mut u32,
        out_xz_words: *mut u32,
        word_len: usize,
        out_status: *mut SvrunScStatus,
    ) -> i32;

    // TLM-2.0 & QuantumKeeper FFI (svrun_sc_tlm)
    fn svrun_sc_tlm_initiator_attach(
        rt: *mut SvrunScRuntime,
        target_socket_name: *const c_char,
        threaded: u8,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScTlmInitiator;
    fn svrun_sc_tlm_initiator_b_transport(
        rt: *mut SvrunScRuntime,
        init: *mut SvrunScTlmInitiator,
        io_txn: *mut SvrunScTlmTxn,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_tlm_initiator_b_transport_threaded(
        rt: *mut SvrunScRuntime,
        init: *mut SvrunScTlmInitiator,
        io_txn: *mut SvrunScTlmTxn,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_tlm_initiator_qk_inc_ps(
        rt: *mut SvrunScRuntime,
        init: *mut SvrunScTlmInitiator,
        delta_ps: u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_tlm_initiator_qk_set_ps(
        rt: *mut SvrunScRuntime,
        init: *mut SvrunScTlmInitiator,
        local_ps: u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_tlm_initiator_qk_reset(
        rt: *mut SvrunScRuntime,
        init: *mut SvrunScTlmInitiator,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_tlm_initiator_qk_need_sync(
        rt: *const SvrunScRuntime,
        init: *const SvrunScTlmInitiator,
    ) -> u8;
    fn svrun_sc_tlm_initiator_qk_local_time_ps(
        rt: *const SvrunScRuntime,
        init: *const SvrunScTlmInitiator,
    ) -> u64;
    fn svrun_sc_tlm_initiator_qk_current_time_ps(
        rt: *const SvrunScRuntime,
        init: *const SvrunScTlmInitiator,
    ) -> u64;
    fn svrun_sc_tlm_initiator_qk_sync_threaded(
        rt: *mut SvrunScRuntime,
        init: *mut SvrunScTlmInitiator,
        out_status: *mut SvrunScStatus,
    ) -> i32;

    fn svrun_sc_tlm_target_create(
        rt: *mut SvrunScRuntime,
        socket_name: *const c_char,
        cb: SvrunScTlmTargetCallback,
        user_data: *mut c_void,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScTlmTarget;
    fn svrun_sc_tlm_bind_initiator_to_target(
        rt: *mut SvrunScRuntime,
        initiator_socket_name: *const c_char,
        target_socket_name: *const c_char,
        out_status: *mut SvrunScStatus,
    ) -> i32;

    fn svrun_sc_qk_create(
        rt: *mut SvrunScRuntime,
        out_status: *mut SvrunScStatus,
    ) -> *mut SvrunScQuantumKeeper;
    fn svrun_sc_qk_set_global_quantum_ps(
        rt: *mut SvrunScRuntime,
        qk: *mut SvrunScQuantumKeeper,
        quantum_ps: u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_qk_get_global_quantum_ps(rt: *const SvrunScRuntime) -> u64;
    fn svrun_sc_qk_inc_ps(
        rt: *mut SvrunScRuntime,
        qk: *mut SvrunScQuantumKeeper,
        delta_ps: u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_qk_set_ps(
        rt: *mut SvrunScRuntime,
        qk: *mut SvrunScQuantumKeeper,
        local_ps: u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_qk_reset(
        rt: *mut SvrunScRuntime,
        qk: *mut SvrunScQuantumKeeper,
        out_status: *mut SvrunScStatus,
    ) -> i32;
    fn svrun_sc_qk_need_sync(rt: *const SvrunScRuntime, qk: *const SvrunScQuantumKeeper) -> u8;
    fn svrun_sc_qk_local_time_ps(rt: *const SvrunScRuntime, qk: *const SvrunScQuantumKeeper)
        -> u64;
    fn svrun_sc_qk_current_time_ps(
        rt: *const SvrunScRuntime,
        qk: *const SvrunScQuantumKeeper,
    ) -> u64;
    fn svrun_sc_qk_schedule_sync(
        rt: *mut SvrunScRuntime,
        qk: *mut SvrunScQuantumKeeper,
        out_scheduled: *mut u8,
        out_target_ps: *mut u64,
        out_status: *mut SvrunScStatus,
    ) -> i32;
}

type TlmTargetHandler = Box<dyn FnMut(&mut TlmTxn) + 'static>;

pub(crate) struct TlmTargetCallbackState {
    handler: RefCell<TlmTargetHandler>,
    last_error: Mutex<Option<String>>,
}

struct ActiveSession {
    session_id: u64,
    raw: NonNull<SvrunScRuntime>,
    modules: Vec<NonNull<SvrunScModule>>,
    ports: Vec<NonNull<SvrunScPort>>,
    tlm_initiators: Vec<NonNull<SvrunScTlmInitiator>>,
    tlm_targets: Vec<NonNull<SvrunScTlmTarget>>,
    quantum_keepers: Vec<NonNull<SvrunScQuantumKeeper>>,
    // Heap-pinned so `Vec` reallocations never invalidate `user_data` pointers held by C++.
    tlm_callbacks: Vec<Pin<Box<TlmTargetCallbackState>>>,
}

thread_local! {
    static ACTIVE_SESSION: RefCell<Option<ActiveSession>> = const { RefCell::new(None) };
}

fn with_active_session<R>(f: impl FnOnce(&ActiveSession) -> ScResult<R>) -> ScResult<R> {
    ACTIVE_SESSION.with(|cell| {
        let borrow = cell.borrow();
        let active = borrow.as_ref().ok_or_else(|| {
            ScError::Ffi("no active ScRuntime session on this thread".to_string())
        })?;
        f(active)
    })
}

fn with_active_session_mut<R>(f: impl FnOnce(&mut ActiveSession) -> ScResult<R>) -> ScResult<R> {
    ACTIVE_SESSION.with(|cell| {
        let mut borrow = cell.borrow_mut();
        let active = borrow.as_mut().ok_or_else(|| {
            ScError::Ffi("no active ScRuntime session on this thread".to_string())
        })?;
        f(active)
    })
}

fn to_cstring(s: &str, label: &str) -> ScResult<CString> {
    CString::new(s)
        .map_err(|_| ScError::InvalidConfig(format!("{label} contains interior NUL byte: {s:?}")))
}

fn decode_cstr_buf(buf: &[c_char]) -> String {
    let bytes: Vec<u8> = buf
        .iter()
        .take_while(|&&ch| ch != 0)
        .map(|&ch| ch as u8)
        .collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

fn status_to_error(status: &SvrunScStatus, target_ps: Option<u64>) -> ScError {
    status_to_error_with_deltas(status, target_ps, 10_000)
}

fn status_to_error_with_deltas(
    status: &SvrunScStatus,
    target_ps: Option<u64>,
    max_deltas: u64,
) -> ScError {
    let msg = decode_cstr_buf(&status.msg);
    let id = decode_cstr_buf(&status.id);
    match status.code {
        SVRUN_SC_ERR_INVALID_ARG => ScError::InvalidConfig(msg),
        SVRUN_SC_ERR_STOPPED => ScError::Stopped,
        SVRUN_SC_ERR_INVALID_TIME => ScError::InvalidTime {
            current_ps: status.time_ps,
            target_ps: target_ps.unwrap_or(status.time_ps),
        },
        SVRUN_SC_ERR_DELTA_LIMIT => ScError::DeltaLimitExceeded {
            time_ps: status.time_ps,
            max_deltas,
        },
        SVRUN_SC_ERR_FATAL_REPORT => ScError::Report {
            severity: ScSeverity::from_raw(status.severity).unwrap_or(ScSeverity::Fatal),
            id: if id.is_empty() {
                "SystemC".to_string()
            } else {
                id
            },
            message: msg,
            time_ps: status.time_ps,
        },
        _ => {
            if let Some(sev) = ScSeverity::from_raw(status.severity) {
                if matches!(sev, ScSeverity::Error | ScSeverity::Fatal) {
                    return ScError::Report {
                        severity: sev,
                        id: if id.is_empty() {
                            "SystemC".to_string()
                        } else {
                            id
                        },
                        message: msg,
                        time_ps: status.time_ps,
                    };
                }
            }
            ScError::Runtime(msg)
        }
    }
}

/// Safe Rust owner for a live C++ `SvrunScRuntime` and its attached probe pointers.
///
/// The C++ `SvrunScRuntime` owns and destroys all attached `SvrunScProbe` and
/// `SC_MODULE` instances inside `svrun_sc_runtime_destroy`, so probe pointers
/// stored in `probes` stay valid for the entire lifetime of `ContextHandle`.
pub(crate) struct ContextHandle {
    raw: NonNull<SvrunScRuntime>,
    probes: Vec<NonNull<SvrunScProbe>>,
    max_sc_deltas: u64,
}

impl ContextHandle {
    pub(crate) fn create(
        timescale_ps_per_tick: u64,
        global_quantum_ps: Option<u64>,
    ) -> ScResult<Self> {
        let cfg = SvrunScConfig {
            timescale_ps_per_tick,
            global_quantum_ps: global_quantum_ps.unwrap_or(0),
            has_global_quantum: u8::from(global_quantum_ps.is_some()),
        };
        let mut status = SvrunScStatus::default();
        // SAFETY: Caller (`ScRuntime::new`) holds the process-global SystemC session lock
        // exclusively on the creating OS thread; `cfg` and `status` are valid stack pointers;
        // `svrun_sc_runtime_create` catches all C++ exceptions before returning.
        let ptr = unsafe { svrun_sc_runtime_create(&raw const cfg, &raw mut status) };
        let Some(raw) = NonNull::new(ptr) else {
            return Err(status_to_error(&status, None));
        };
        let session_id = NEXT_HANDLE_SESSION_ID.fetch_add(1, Ordering::Relaxed);
        ACTIVE_SESSION.with(|cell| {
            *cell.borrow_mut() = Some(ActiveSession {
                session_id,
                raw,
                modules: Vec::new(),
                ports: Vec::new(),
                tlm_initiators: Vec::new(),
                tlm_targets: Vec::new(),
                quantum_keepers: Vec::new(),
                tlm_callbacks: Vec::new(),
            });
        });
        Ok(Self {
            raw,
            probes: Vec::new(),
            max_sc_deltas: 10_000,
        })
    }

    pub(crate) fn elaborate(&mut self) -> ScResult<()> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is a live `SvrunScRuntime` created by `create()` and uniquely
        // borrowed (`&mut self`) under the active session lock; `status` is valid on stack.
        let rc = unsafe { svrun_sc_runtime_elaborate(self.raw.as_ptr(), &raw mut status) };
        if rc == SVRUN_SC_OK {
            Ok(())
        } else {
            Err(status_to_error(&status, None))
        }
    }

    pub(crate) fn step_delta(&mut self) -> ScResult<bool> {
        let mut more_deltas: u8 = 0;
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is a valid, uniquely borrowed `SvrunScRuntime` under the active
        // session lock; `more_deltas` and `status` are distinct valid stack pointers.
        let rc = unsafe {
            svrun_sc_runtime_step_delta(self.raw.as_ptr(), &raw mut more_deltas, &raw mut status)
        };
        if rc == SVRUN_SC_OK {
            Ok(more_deltas != 0)
        } else {
            Err(status_to_error(&status, None))
        }
    }

    pub(crate) fn advance_to(&mut self, target_ps: u64) -> ScResult<()> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is a valid, uniquely borrowed `SvrunScRuntime` under the active
        // session lock; `status` is valid on stack and C++ catches all exceptions.
        let rc =
            unsafe { svrun_sc_runtime_advance_to(self.raw.as_ptr(), target_ps, &raw mut status) };
        if rc == SVRUN_SC_OK {
            Ok(())
        } else {
            Err(status_to_error_with_deltas(
                &status,
                Some(target_ps),
                self.max_sc_deltas,
            ))
        }
    }

    pub(crate) fn set_max_deltas(&mut self, max_deltas: u64) -> ScResult<()> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is a valid, uniquely borrowed `SvrunScRuntime` under the active
        // session lock; `status` is valid on stack.
        let rc = unsafe {
            svrun_sc_runtime_set_max_deltas(self.raw.as_ptr(), max_deltas, &raw mut status)
        };
        if rc == SVRUN_SC_OK {
            self.max_sc_deltas = if max_deltas == 0 { 10_000 } else { max_deltas };
            Ok(())
        } else {
            Err(status_to_error(&status, None))
        }
    }

    pub(crate) fn has_pending_current(&self) -> bool {
        // SAFETY: `self.raw` is a valid `SvrunScRuntime` alive for `&self` under the active
        // session lock; C++ catches all exceptions before returning.
        unsafe { svrun_sc_runtime_has_pending_current(self.raw.as_ptr()) != 0 }
    }

    pub(crate) fn next_pending_ps(&self) -> Option<u64> {
        let mut next_ps: u64 = 0;
        // SAFETY: `self.raw` is a valid `SvrunScRuntime` alive for `&self` under the active
        // session lock; `next_ps` is a valid writable stack pointer.
        let has_next =
            unsafe { svrun_sc_runtime_next_pending_ps(self.raw.as_ptr(), &raw mut next_ps) };
        (has_next != 0).then_some(next_ps)
    }

    pub(crate) fn time_ps(&self) -> u64 {
        // SAFETY: `self.raw` is a valid `SvrunScRuntime` alive for `&self` under the active
        // session lock.
        unsafe { svrun_sc_runtime_time_ps(self.raw.as_ptr()) }
    }

    pub(crate) fn delta_count(&self) -> u64 {
        // SAFETY: `self.raw` is a valid `SvrunScRuntime` alive for `&self` under the active
        // session lock.
        unsafe { svrun_sc_runtime_delta_count(self.raw.as_ptr()) }
    }

    pub(crate) fn is_stopped(&self) -> bool {
        // SAFETY: `self.raw` is a valid `SvrunScRuntime` alive for `&self` under the active
        // session lock.
        unsafe { svrun_sc_runtime_is_stopped(self.raw.as_ptr()) != 0 }
    }

    pub(crate) fn last_teardown_retired() -> bool {
        // SAFETY: Reads a process-static boolean inside the C++ runtime shim with no pointers.
        unsafe { svrun_sc_runtime_last_teardown_retired() != 0 }
    }

    fn push_probe(&mut self, ptr: *mut SvrunScProbe, status: &SvrunScStatus) -> ScResult<usize> {
        let Some(non_null) = NonNull::new(ptr) else {
            return Err(status_to_error(status, None));
        };
        let idx = self.probes.len();
        self.probes.push(non_null);
        Ok(idx)
    }

    fn probe_ptr(&self, idx: usize) -> ScResult<*const SvrunScProbe> {
        self.probes
            .get(idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid probe handle index {idx}")))
    }

    pub(crate) fn attach_delta_chain(&mut self) -> ScResult<usize> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is valid and uniquely borrowed under the session lock; the created
        // module & probe are registered for cleanup in `svrun_sc_runtime_destroy`.
        let ptr = unsafe { svrun_sc_probe_attach_delta_chain(self.raw.as_ptr(), &raw mut status) };
        self.push_probe(ptr, &status)
    }

    pub(crate) fn delta_chain_s3(&self, idx: usize) -> ScResult<u32> {
        let ptr = self.probe_ptr(idx)?;
        // SAFETY: `ptr` was returned by `attach_delta_chain` on this live `ContextHandle` and
        // stays valid until `ContextHandle::drop`.
        Ok(unsafe { svrun_sc_probe_delta_chain_s3(ptr) })
    }

    pub(crate) fn delta_chain_steps(&self, idx: usize) -> ScResult<u32> {
        let ptr = self.probe_ptr(idx)?;
        // SAFETY: `ptr` was returned by `attach_delta_chain` on this live `ContextHandle`.
        Ok(unsafe { svrun_sc_probe_delta_chain_steps(ptr) })
    }

    pub(crate) fn attach_mixed_delta_timed(&mut self) -> ScResult<usize> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is valid and uniquely borrowed under the session lock.
        let ptr =
            unsafe { svrun_sc_probe_attach_mixed_delta_timed(self.raw.as_ptr(), &raw mut status) };
        self.push_probe(ptr, &status)
    }

    pub(crate) fn mixed_stage(&self, idx: usize) -> ScResult<u32> {
        let ptr = self.probe_ptr(idx)?;
        // SAFETY: `ptr` is a live probe owned by `self`.
        Ok(unsafe { svrun_sc_probe_mixed_stage(ptr) })
    }

    pub(crate) fn mixed_sig_seen(&self, idx: usize) -> ScResult<u32> {
        let ptr = self.probe_ptr(idx)?;
        // SAFETY: `ptr` is a live probe owned by `self`.
        Ok(unsafe { svrun_sc_probe_mixed_sig_seen(ptr) })
    }

    pub(crate) fn attach_clean_exit_thread(&mut self) -> ScResult<usize> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is valid and uniquely borrowed under the session lock.
        let ptr =
            unsafe { svrun_sc_probe_attach_clean_exit_thread(self.raw.as_ptr(), &raw mut status) };
        self.push_probe(ptr, &status)
    }

    pub(crate) fn clean_exit_runs(&self, idx: usize) -> ScResult<u32> {
        let ptr = self.probe_ptr(idx)?;
        // SAFETY: `ptr` is a live probe owned by `self`.
        Ok(unsafe { svrun_sc_probe_clean_exit_runs(ptr) })
    }

    pub(crate) fn attach_infinite_thread(&mut self) -> ScResult<usize> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is valid and uniquely borrowed under the session lock.
        let ptr =
            unsafe { svrun_sc_probe_attach_infinite_thread(self.raw.as_ptr(), &raw mut status) };
        self.push_probe(ptr, &status)
    }

    pub(crate) fn infinite_ticks(&self, idx: usize) -> ScResult<u32> {
        let ptr = self.probe_ptr(idx)?;
        // SAFETY: `ptr` is a live probe owned by `self`.
        Ok(unsafe { svrun_sc_probe_infinite_ticks(ptr) })
    }

    pub(crate) fn attach_fatal_report(
        &mut self,
        is_fatal: bool,
        in_thread: bool,
    ) -> ScResult<usize> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is valid and uniquely borrowed under the session lock.
        let ptr = unsafe {
            svrun_sc_probe_attach_fatal_report(
                self.raw.as_ptr(),
                u8::from(is_fatal),
                u8::from(in_thread),
                &raw mut status,
            )
        };
        self.push_probe(ptr, &status)
    }

    pub(crate) fn attach_timed_delta_loop(&mut self, delay_ps: u64) -> ScResult<usize> {
        let mut status = SvrunScStatus::default();
        // SAFETY: `self.raw` is valid and uniquely borrowed under the session lock.
        let ptr = unsafe {
            svrun_sc_probe_attach_timed_delta_loop(self.raw.as_ptr(), delay_ps, &raw mut status)
        };
        self.push_probe(ptr, &status)
    }
}

impl Drop for ContextHandle {
    fn drop(&mut self) {
        self.probes.clear();
        let active = ACTIVE_SESSION.with(|cell| cell.borrow_mut().take());
        // SAFETY: `self.raw` is owned exclusively by this `ContextHandle`, `ScRuntime::drop`
        // runs while the process-global session lock is still held, and C++ destroys all
        // attached modules/probes and safely deletes or retires `sc_simcontext`.
        unsafe { svrun_sc_runtime_destroy(self.raw.as_ptr()) };
        // Drop `active` (including `tlm_callbacks`) only AFTER `svrun_sc_runtime_destroy` finishes.
        drop(active);
    }
}

/// Attaches a compiled `SC_MODULE` registered under `type_name` and returns `(session_id, idx)`.
pub(crate) fn module_attach(type_name: &str, instance_name: &str) -> ScResult<(u64, usize)> {
    let type_c = to_cstring(type_name, "type_name")?;
    let inst_c = to_cstring(instance_name, "instance_name")?;
    let rt_ptr = with_active_session(|active| Ok(active.raw.as_ptr()))?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` is the live `SvrunScRuntime` owned by the caller's `&mut ScRuntime`,
    // `type_c` and `inst_c` are valid NUL-terminated C strings, and `status` is stack-allocated.
    let mod_ptr = unsafe {
        svrun_sc_module_attach(rt_ptr, type_c.as_ptr(), inst_c.as_ptr(), &raw mut status)
    };
    let Some(non_null) = NonNull::new(mod_ptr) else {
        return Err(status_to_error(&status, None));
    };
    with_active_session_mut(|active| {
        let idx = active.modules.len();
        active.modules.push(non_null);
        Ok((active.session_id, idx))
    })
}

pub(crate) fn module_port_count(session_id: u64, mod_idx: usize) -> ScResult<u32> {
    let mod_ptr = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "module handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        active
            .modules
            .get(mod_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid module handle index {mod_idx}")))
    })?;
    // SAFETY: `mod_ptr` is owned by the live active `SvrunScRuntime` verified above.
    Ok(unsafe { svrun_sc_module_port_count(mod_ptr) })
}

/// Resolves a named port on an attached module and returns `(port_idx, kind, width, dir)`.
pub(crate) fn module_find_port(
    session_id: u64,
    mod_idx: usize,
    port_name: &str,
) -> ScResult<(usize, i32, u32, i32)> {
    let port_c = to_cstring(port_name, "port_name")?;
    let mod_ptr = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "module handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        active
            .modules
            .get(mod_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid module handle index {mod_idx}")))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `mod_ptr` is owned by the live active session; `port_c` and `status` are valid.
    let port_ptr = unsafe { svrun_sc_module_find_port(mod_ptr, port_c.as_ptr(), &raw mut status) };
    let Some(non_null) = NonNull::new(port_ptr) else {
        return Err(status_to_error(&status, None));
    };
    let mut kind = 0i32;
    let mut width = 0u32;
    let mut dir = 0i32;
    // SAFETY: `non_null` was just returned by `svrun_sc_module_find_port` on this live session.
    let rc = unsafe {
        svrun_sc_port_meta(
            non_null.as_ptr(),
            &raw mut kind,
            &raw mut width,
            &raw mut dir,
        )
    };
    if rc != SVRUN_SC_OK {
        return Err(ScError::Ffi("failed to read port metadata".to_string()));
    }
    let idx = with_active_session_mut(|active| {
        let idx = active.ports.len();
        active.ports.push(non_null);
        Ok(idx)
    })?;
    Ok((idx, kind, width, dir))
}

pub(crate) fn port_create_standalone(
    name: &str,
    kind: i32,
    width: u32,
    dir: i32,
) -> ScResult<(u64, usize)> {
    let name_c = to_cstring(name, "signal name")?;
    let rt_ptr = with_active_session(|active| Ok(active.raw.as_ptr()))?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` is live for this session; `name_c` and `status` are valid.
    let port_ptr = unsafe {
        svrun_sc_port_create_standalone(rt_ptr, name_c.as_ptr(), kind, width, dir, &raw mut status)
    };
    let Some(non_null) = NonNull::new(port_ptr) else {
        return Err(status_to_error(&status, None));
    };
    with_active_session_mut(|active| {
        let idx = active.ports.len();
        active.ports.push(non_null);
        Ok((active.session_id, idx))
    })
}

pub(crate) fn port_write_planar(
    session_id: u64,
    port_idx: usize,
    val_words: &[u32],
    xz_words: &[u32],
    init_no_event: bool,
) -> ScResult<()> {
    let (rt_ptr, port_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "port handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let port = active
            .ports
            .get(port_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid port handle index {port_idx}")))?;
        Ok((active.raw.as_ptr(), port))
    })?;
    let mut status = SvrunScStatus::default();
    let word_len = val_words.len().min(xz_words.len());
    // SAFETY: `rt_ptr` and `port_ptr` belong to the live active session; `val_words` and
    // `xz_words` stay valid across this synchronous FFI call for at least `word_len` elements.
    let rc = unsafe {
        svrun_sc_port_write_planar(
            rt_ptr,
            port_ptr,
            val_words.as_ptr(),
            xz_words.as_ptr(),
            word_len,
            u8::from(init_no_event),
            &raw mut status,
        )
    };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn port_read_planar(
    session_id: u64,
    port_idx: usize,
    out_val_words: &mut [u32],
    out_xz_words: &mut [u32],
) -> ScResult<()> {
    let (rt_ptr, port_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "port handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let port = active
            .ports
            .get(port_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid port handle index {port_idx}")))?;
        Ok((active.raw.as_ptr().cast_const(), port))
    })?;
    let mut status = SvrunScStatus::default();
    let word_len = out_val_words.len().min(out_xz_words.len());
    // SAFETY: `rt_ptr` and `port_ptr` belong to the live active session; `out_val_words` and
    // `out_xz_words` are distinct writable slices of length >= `word_len`.
    let rc = unsafe {
        svrun_sc_port_read_planar(
            rt_ptr,
            port_ptr,
            out_val_words.as_mut_ptr(),
            out_xz_words.as_mut_ptr(),
            word_len,
            &raw mut status,
        )
    };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn tlm_initiator_attach(
    target_socket_name: &str,
    threaded: bool,
) -> ScResult<(u64, usize)> {
    let sock_c = to_cstring(target_socket_name, "target_socket_name")?;
    let rt_ptr = with_active_session(|active| Ok(active.raw.as_ptr()))?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` is live for this session; `sock_c` and `status` are valid.
    let ptr = unsafe {
        svrun_sc_tlm_initiator_attach(rt_ptr, sock_c.as_ptr(), u8::from(threaded), &raw mut status)
    };
    let Some(non_null) = NonNull::new(ptr) else {
        return Err(status_to_error(&status, None));
    };
    with_active_session_mut(|active| {
        let idx = active.tlm_initiators.len();
        active.tlm_initiators.push(non_null);
        Ok((active.session_id, idx))
    })
}

pub(crate) fn tlm_initiator_b_transport(
    session_id: u64,
    init_idx: usize,
    threaded: bool,
    txn: &mut TlmTxn,
) -> ScResult<TlmStatus> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr(), init))
    })?;

    let data_ptr = if txn.data.is_empty() {
        std::ptr::null_mut()
    } else {
        txn.data.as_mut_ptr()
    };
    let data_len = u32::try_from(txn.data.len())
        .map_err(|_| ScError::InvalidConfig("TLM payload length exceeds u32::MAX".to_string()))?;

    let (be_ptr, be_len) = match &txn.byte_enable {
        Some(be) if !be.is_empty() => {
            let len = u32::try_from(be.len()).map_err(|_| {
                ScError::InvalidConfig("TLM byte_enable length exceeds u32::MAX".to_string())
            })?;
            (be.as_ptr(), len)
        }
        _ => (std::ptr::null(), 0),
    };

    let mut raw_txn = SvrunScTlmTxn {
        cmd: txn.cmd.to_raw(),
        addr: txn.addr,
        data: data_ptr,
        data_len,
        byte_enable: be_ptr,
        byte_enable_len: be_len,
        streaming_width: txn.streaming_width.unwrap_or(0),
        delay_ps: txn.delay_ps,
        status: txn.status.to_raw(),
        dmi_allowed: 0,
    };
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `init_ptr` are valid for this live session; `raw_txn.data` and
    // `raw_txn.byte_enable` point to `txn`'s owned Vec buffers for the duration of this call;
    // `ACTIVE_SESSION` borrow has already been released so target callbacks cannot deadlock.
    let rc = unsafe {
        if threaded {
            svrun_sc_tlm_initiator_b_transport_threaded(
                rt_ptr,
                init_ptr,
                &raw mut raw_txn,
                &raw mut status,
            )
        } else {
            svrun_sc_tlm_initiator_b_transport(rt_ptr, init_ptr, &raw mut raw_txn, &raw mut status)
        }
    };
    if rc != SVRUN_SC_OK {
        return Err(status_to_error(&status, None));
    }
    txn.delay_ps = raw_txn.delay_ps;
    txn.status = TlmStatus::from_raw(raw_txn.status);
    Ok(txn.status)
}

pub(crate) fn tlm_initiator_qk_inc_ps(
    session_id: u64,
    init_idx: usize,
    delta_ps: u64,
) -> ScResult<()> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr(), init))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `init_ptr` are live for this active session.
    let rc =
        unsafe { svrun_sc_tlm_initiator_qk_inc_ps(rt_ptr, init_ptr, delta_ps, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn tlm_initiator_qk_set_ps(
    session_id: u64,
    init_idx: usize,
    local_ps: u64,
) -> ScResult<()> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr(), init))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `init_ptr` are live for this active session.
    let rc =
        unsafe { svrun_sc_tlm_initiator_qk_set_ps(rt_ptr, init_ptr, local_ps, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn tlm_initiator_qk_reset(session_id: u64, init_idx: usize) -> ScResult<()> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr(), init))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `init_ptr` are live for this active session.
    let rc = unsafe { svrun_sc_tlm_initiator_qk_reset(rt_ptr, init_ptr, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn tlm_initiator_qk_need_sync(session_id: u64, init_idx: usize) -> ScResult<bool> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr().cast_const(), init))
    })?;
    // SAFETY: `rt_ptr` and `init_ptr` are live for this active session.
    Ok(unsafe { svrun_sc_tlm_initiator_qk_need_sync(rt_ptr, init_ptr) != 0 })
}

pub(crate) fn tlm_initiator_qk_local_time_ps(session_id: u64, init_idx: usize) -> ScResult<u64> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr().cast_const(), init))
    })?;
    // SAFETY: `rt_ptr` and `init_ptr` are live for this active session.
    Ok(unsafe { svrun_sc_tlm_initiator_qk_local_time_ps(rt_ptr, init_ptr) })
}

pub(crate) fn tlm_initiator_qk_current_time_ps(session_id: u64, init_idx: usize) -> ScResult<u64> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr().cast_const(), init))
    })?;
    // SAFETY: `rt_ptr` and `init_ptr` are live for this active session.
    Ok(unsafe { svrun_sc_tlm_initiator_qk_current_time_ps(rt_ptr, init_ptr) })
}

pub(crate) fn tlm_initiator_qk_sync_threaded(session_id: u64, init_idx: usize) -> ScResult<()> {
    let (rt_ptr, init_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM initiator handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let init = active
            .tlm_initiators
            .get(init_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM initiator index {init_idx}")))?;
        Ok((active.raw.as_ptr(), init))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `init_ptr` are live for this active session.
    let rc = unsafe { svrun_sc_tlm_initiator_qk_sync_threaded(rt_ptr, init_ptr, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

extern "C" fn tlm_target_trampoline(
    user_data: *mut c_void,
    cmd: i32,
    addr: u64,
    data: *mut u8,
    data_len: u32,
    byte_enable: *const u8,
    byte_enable_len: u32,
    streaming_width: u32,
    io_delay_ps: *mut u64,
    out_status: *mut i32,
    out_panicked: *mut u8,
    out_panic_msg: *mut c_char,
    panic_msg_cap: usize,
) {
    if user_data.is_null() {
        if !out_status.is_null() {
            // SAFETY: C++ caller passed a valid `out_status` stack pointer.
            unsafe { *out_status = TlmStatus::GenericError.to_raw() };
        }
        return;
    }

    // SAFETY: `user_data` is the heap-pinned `Box<TlmTargetCallbackState>` owned by the active
    // `ActiveSession::tlm_callbacks`, which outlives `svrun_sc_runtime_destroy`.
    let state = unsafe { &*user_data.cast::<TlmTargetCallbackState>() };

    let res = catch_unwind_ffi(|| {
        let data_vec = if !data.is_null() && data_len > 0 {
            // SAFETY: C++ caller guarantees `data` is readable for `data_len` bytes.
            unsafe { std::slice::from_raw_parts(data, data_len as usize) }.to_vec()
        } else {
            Vec::new()
        };

        let be_opt = if !byte_enable.is_null() && byte_enable_len > 0 {
            // SAFETY: C++ caller guarantees `byte_enable` is readable for `byte_enable_len` bytes.
            Some(
                unsafe { std::slice::from_raw_parts(byte_enable, byte_enable_len as usize) }
                    .to_vec(),
            )
        } else {
            None
        };

        // SAFETY: `io_delay_ps` is a valid non-null pointer provided by `SvrunTlmTargetMod`.
        let initial_delay = if io_delay_ps.is_null() {
            0
        } else {
            unsafe { *io_delay_ps }
        };

        let mut txn = TlmTxn {
            cmd: TlmCmd::from_raw(cmd),
            addr,
            data: data_vec,
            byte_enable: be_opt,
            streaming_width: (streaming_width > 0).then_some(streaming_width),
            delay_ps: initial_delay,
            status: TlmStatus::Incomplete,
        };

        {
            let mut handler = state.handler.borrow_mut();
            (handler)(&mut txn);
        }

        if !data.is_null() && data_len > 0 && !txn.data.is_empty() {
            let copy_len = txn.data.len().min(data_len as usize);
            // SAFETY: `data` is writable for `data_len` bytes when `data_len > 0`.
            let dst = unsafe { std::slice::from_raw_parts_mut(data, data_len as usize) };
            dst[..copy_len].copy_from_slice(&txn.data[..copy_len]);
        }
        if !io_delay_ps.is_null() {
            // SAFETY: `io_delay_ps` is a valid writable stack pointer from C++.
            unsafe { *io_delay_ps = txn.delay_ps };
        }
        if !out_status.is_null() {
            // SAFETY: `out_status` is a valid writable stack pointer from C++.
            unsafe { *out_status = txn.status.to_raw() };
        }
    });

    if let Err(panic_msg) = res {
        {
            let mut err_guard = state
                .last_error
                .lock()
                .unwrap_or_else(PoisonError::into_inner);
            *err_guard = Some(panic_msg.clone());
        }
        if !out_status.is_null() {
            // SAFETY: `out_status` is a valid writable stack pointer from C++.
            unsafe { *out_status = TlmStatus::GenericError.to_raw() };
        }
        if !out_panicked.is_null() {
            // SAFETY: `out_panicked` is a valid writable stack pointer from C++.
            unsafe { *out_panicked = 1 };
        }
        if !out_panic_msg.is_null() && panic_msg_cap > 0 {
            let bytes = panic_msg.as_bytes();
            let copy_len = bytes.len().min(panic_msg_cap - 1);
            // SAFETY: `out_panic_msg` points to a C buffer of `panic_msg_cap` bytes.
            let dst = unsafe { std::slice::from_raw_parts_mut(out_panic_msg, panic_msg_cap) };
            for (i, &b) in bytes[..copy_len].iter().enumerate() {
                dst[i] = b as c_char;
            }
            dst[copy_len] = 0;
        }
    }
}

pub(crate) fn tlm_target_create<F>(socket_name: &str, handler: F) -> ScResult<(u64, usize)>
where
    F: FnMut(&mut TlmTxn) + 'static,
{
    let sock_c = to_cstring(socket_name, "socket_name")?;
    let cb_box = Box::pin(TlmTargetCallbackState {
        handler: RefCell::new(Box::new(handler)),
        last_error: Mutex::new(None),
    });
    let user_data: *mut c_void = std::ptr::from_ref::<TlmTargetCallbackState>(&*cb_box)
        .cast_mut()
        .cast();
    let rt_ptr = with_active_session(|active| Ok(active.raw.as_ptr()))?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` is valid for this live session; `user_data` points to `cb_box` which is
    // immediately pushed into `ActiveSession::tlm_callbacks` and outlives `svrun_sc_runtime_destroy`.
    let ptr = unsafe {
        svrun_sc_tlm_target_create(
            rt_ptr,
            sock_c.as_ptr(),
            tlm_target_trampoline,
            user_data,
            &raw mut status,
        )
    };
    let Some(non_null) = NonNull::new(ptr) else {
        return Err(status_to_error(&status, None));
    };
    with_active_session_mut(|active| {
        let idx = active.tlm_targets.len();
        active.tlm_targets.push(non_null);
        active.tlm_callbacks.push(cb_box);
        Ok((active.session_id, idx))
    })
}

pub(crate) fn tlm_target_take_error(
    session_id: u64,
    target_idx: usize,
) -> ScResult<Option<ScError>> {
    with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "TLM target handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let cb = active
            .tlm_callbacks
            .get(target_idx)
            .ok_or_else(|| ScError::Ffi(format!("invalid TLM target index {target_idx}")))?;
        let msg = cb
            .last_error
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .take();
        Ok(msg.map(ScError::Runtime))
    })
}

pub(crate) fn tlm_bind_initiator_to_target(
    initiator_socket_name: &str,
    target_socket_name: &str,
) -> ScResult<()> {
    let init_c = to_cstring(initiator_socket_name, "initiator_socket_name")?;
    let tgt_c = to_cstring(target_socket_name, "target_socket_name")?;
    let rt_ptr = with_active_session(|active| Ok(active.raw.as_ptr()))?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` is valid for this active session; `init_c` and `tgt_c` are valid C strings.
    let rc = unsafe {
        svrun_sc_tlm_bind_initiator_to_target(
            rt_ptr,
            init_c.as_ptr(),
            tgt_c.as_ptr(),
            &raw mut status,
        )
    };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn qk_create() -> ScResult<(u64, usize)> {
    let rt_ptr = with_active_session(|active| Ok(active.raw.as_ptr()))?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` is valid for this active session.
    let ptr = unsafe { svrun_sc_qk_create(rt_ptr, &raw mut status) };
    let Some(non_null) = NonNull::new(ptr) else {
        return Err(status_to_error(&status, None));
    };
    with_active_session_mut(|active| {
        let idx = active.quantum_keepers.len();
        active.quantum_keepers.push(non_null);
        Ok((active.session_id, idx))
    })
}

pub(crate) fn qk_set_global_quantum_ps(
    session_id: u64,
    qk_idx: usize,
    quantum_ps: u64,
) -> ScResult<()> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr(), qk))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session.
    let rc =
        unsafe { svrun_sc_qk_set_global_quantum_ps(rt_ptr, qk_ptr, quantum_ps, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn qk_get_global_quantum_ps(session_id: u64) -> ScResult<u64> {
    let rt_ptr = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        Ok(active.raw.as_ptr().cast_const())
    })?;
    // SAFETY: `rt_ptr` belongs to the live active session.
    Ok(unsafe { svrun_sc_qk_get_global_quantum_ps(rt_ptr) })
}

pub(crate) fn qk_inc_ps(session_id: u64, qk_idx: usize, delta_ps: u64) -> ScResult<()> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr(), qk))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session.
    let rc = unsafe { svrun_sc_qk_inc_ps(rt_ptr, qk_ptr, delta_ps, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn qk_set_ps(session_id: u64, qk_idx: usize, local_ps: u64) -> ScResult<()> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr(), qk))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session.
    let rc = unsafe { svrun_sc_qk_set_ps(rt_ptr, qk_ptr, local_ps, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn qk_reset(session_id: u64, qk_idx: usize) -> ScResult<()> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr(), qk))
    })?;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session.
    let rc = unsafe { svrun_sc_qk_reset(rt_ptr, qk_ptr, &raw mut status) };
    if rc == SVRUN_SC_OK {
        Ok(())
    } else {
        Err(status_to_error(&status, None))
    }
}

pub(crate) fn qk_need_sync(session_id: u64, qk_idx: usize) -> ScResult<bool> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr().cast_const(), qk))
    })?;
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session.
    Ok(unsafe { svrun_sc_qk_need_sync(rt_ptr, qk_ptr) != 0 })
}

pub(crate) fn qk_local_time_ps(session_id: u64, qk_idx: usize) -> ScResult<u64> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr().cast_const(), qk))
    })?;
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session.
    Ok(unsafe { svrun_sc_qk_local_time_ps(rt_ptr, qk_ptr) })
}

pub(crate) fn qk_current_time_ps(session_id: u64, qk_idx: usize) -> ScResult<u64> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr().cast_const())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr().cast_const(), qk))
    })?;
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session.
    Ok(unsafe { svrun_sc_qk_current_time_ps(rt_ptr, qk_ptr) })
}

pub(crate) fn qk_schedule_sync(session_id: u64, qk_idx: usize) -> ScResult<Option<u64>> {
    let (rt_ptr, qk_ptr) = with_active_session(|active| {
        if active.session_id != session_id {
            return Err(ScError::Ffi(
                "QuantumKeeper handle belongs to a different ScRuntime session".to_string(),
            ));
        }
        let qk = active
            .quantum_keepers
            .get(qk_idx)
            .map(|p| p.as_ptr())
            .ok_or_else(|| ScError::Ffi(format!("invalid QuantumKeeper index {qk_idx}")))?;
        Ok((active.raw.as_ptr(), qk))
    })?;
    let mut scheduled = 0u8;
    let mut target_ps = 0u64;
    let mut status = SvrunScStatus::default();
    // SAFETY: `rt_ptr` and `qk_ptr` belong to the live active session; stack pointers are valid.
    let rc = unsafe {
        svrun_sc_qk_schedule_sync(
            rt_ptr,
            qk_ptr,
            &raw mut scheduled,
            &raw mut target_ps,
            &raw mut status,
        )
    };
    if rc != SVRUN_SC_OK {
        let fallback_target = (rc == SVRUN_SC_ERR_INVALID_TIME).then_some(u64::MAX);
        return Err(status_to_error(&status, fallback_target));
    }
    Ok((scheduled != 0).then_some(target_ps))
}

/// Catches any Rust panic inside an `extern "C"` callback boundary so unwinding
/// never crosses into C++.
pub(crate) fn catch_unwind_ffi<F, R>(f: F) -> Result<R, String>
where
    F: FnOnce() -> R,
{
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)).map_err(|payload| {
        if let Some(msg) = payload.downcast_ref::<&str>() {
            (*msg).to_string()
        } else if let Some(msg) = payload.downcast_ref::<String>() {
            msg.clone()
        } else {
            "unknown Rust panic across SystemC FFI boundary".to_string()
        }
    })
}
