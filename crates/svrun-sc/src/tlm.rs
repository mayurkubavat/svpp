//! Loosely-timed IEEE 1666-2011 / TLM-2.0 `b_transport` and `tlm_quantumkeeper` bridge.
//!
//! Provides safe Rust initiator/target socket bridges (`simple_initiator_socket`
//! and `simple_target_socket`), quantum-keeper time-decoupling controls
//! (`QuantumKeeper`), and SV→TLM two-state readback X-guards.

#![forbid(unsafe_code)]

use crate::error::{ScError, ScResult};
#[cfg(svrun_has_systemc)]
use crate::ffi;
use crate::runtime::ScRuntime;
pub use crate::xguard::read_sv_signal_for_tlm;

/// TLM-2.0 generic payload command (`tlm::tlm_command`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum TlmCmd {
    /// `tlm::TLM_READ_COMMAND`.
    Read,
    /// `tlm::TLM_WRITE_COMMAND`.
    Write,
    /// `tlm::TLM_IGNORE_COMMAND`.
    Ignore,
}

impl TlmCmd {
    #[cfg(svrun_has_systemc)]
    pub(crate) const fn to_raw(self) -> i32 {
        match self {
            Self::Read => 0,
            Self::Write => 1,
            Self::Ignore => 2,
        }
    }

    #[cfg(svrun_has_systemc)]
    pub(crate) const fn from_raw(raw: i32) -> Self {
        match raw {
            0 => Self::Read,
            1 => Self::Write,
            _ => Self::Ignore,
        }
    }
}

/// TLM-2.0 generic payload response status (`tlm::tlm_response_status`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum TlmStatus {
    /// `tlm::TLM_OK_RESPONSE` (`1`).
    Ok,
    /// `tlm::TLM_INCOMPLETE_RESPONSE` (`0`).
    Incomplete,
    /// `tlm::TLM_GENERIC_ERROR_RESPONSE` (`-1`).
    GenericError,
    /// `tlm::TLM_ADDRESS_ERROR_RESPONSE` (`-2`).
    AddressError,
    /// `tlm::TLM_COMMAND_ERROR_RESPONSE` (`-3`).
    CommandError,
    /// `tlm::TLM_BURST_ERROR_RESPONSE` (`-4`).
    BurstError,
    /// `tlm::TLM_BYTE_ENABLE_ERROR_RESPONSE` (`-5`).
    ByteEnableError,
}

impl TlmStatus {
    /// Returns `true` when `self` is [`Self::Ok`].
    #[must_use]
    pub const fn is_ok(self) -> bool {
        matches!(self, Self::Ok)
    }

    #[cfg(svrun_has_systemc)]
    pub(crate) const fn to_raw(self) -> i32 {
        match self {
            Self::Ok => 1,
            Self::Incomplete => 0,
            Self::GenericError => -1,
            Self::AddressError => -2,
            Self::CommandError => -3,
            Self::BurstError => -4,
            Self::ByteEnableError => -5,
        }
    }

    #[cfg(svrun_has_systemc)]
    pub(crate) const fn from_raw(raw: i32) -> Self {
        match raw {
            1 => Self::Ok,
            0 => Self::Incomplete,
            -2 => Self::AddressError,
            -3 => Self::CommandError,
            -4 => Self::BurstError,
            -5 => Self::ByteEnableError,
            _ => Self::GenericError,
        }
    }
}

/// Safe Rust representation of a TLM-2.0 `tlm_generic_payload` transaction.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TlmTxn {
    /// Transaction command (`Read`, `Write`, or `Ignore`).
    pub cmd: TlmCmd,
    /// 64-bit byte address.
    pub addr: u64,
    /// Payload data bytes (written on `Write`, filled on `Read`).
    pub data: Vec<u8>,
    /// Optional byte-enable mask (`0xFF` = enabled, `0x00` = disabled).
    pub byte_enable: Option<Vec<u8>>,
    /// Optional streaming width (`None` defaults to `data.len()`).
    pub streaming_width: Option<u32>,
    /// Annotated transaction delay in picoseconds.
    pub delay_ps: u64,
    /// Returned TLM-2.0 response status.
    pub status: TlmStatus,
}

impl TlmTxn {
    /// Constructs a `Read` transaction for `len` bytes at `addr`.
    #[must_use]
    pub fn read(addr: u64, len: usize) -> Self {
        Self {
            cmd: TlmCmd::Read,
            addr,
            data: vec![0u8; len],
            byte_enable: None,
            streaming_width: None,
            delay_ps: 0,
            status: TlmStatus::Incomplete,
        }
    }

    /// Constructs a `Write` transaction carrying `data` to `addr`.
    #[must_use]
    pub fn write(addr: u64, data: Vec<u8>) -> Self {
        Self {
            cmd: TlmCmd::Write,
            addr,
            data,
            byte_enable: None,
            streaming_width: None,
            delay_ps: 0,
            status: TlmStatus::Incomplete,
        }
    }

    /// Constructs an `Ignore` command transaction at `addr`.
    #[must_use]
    pub fn ignore(addr: u64) -> Self {
        Self {
            cmd: TlmCmd::Ignore,
            addr,
            data: Vec::new(),
            byte_enable: None,
            streaming_width: None,
            delay_ps: 0,
            status: TlmStatus::Incomplete,
        }
    }

    /// Attaches a byte-enable mask (`0xFF` enabled, `0x00` disabled).
    #[must_use]
    pub fn with_byte_enable(mut self, byte_enable: Vec<u8>) -> Self {
        self.byte_enable = Some(byte_enable);
        self
    }

    /// Sets the initial annotated delay in picoseconds.
    #[must_use]
    pub const fn with_delay_ps(mut self, delay_ps: u64) -> Self {
        self.delay_ps = delay_ps;
        self
    }

    /// Sets an explicit streaming width.
    #[must_use]
    pub const fn with_streaming_width(mut self, streaming_width: u32) -> Self {
        self.streaming_width = Some(streaming_width);
        self
    }
}

/// Safe Rust TLM-2.0 initiator bridge backed by `tlm_utils::simple_initiator_socket`.
///
/// Supports both immediate same-delta `b_transport` (for `SC_METHOD`-clean tests)
/// and `SC_THREAD`-backed `b_transport` + `tlm_quantumkeeper::sync()` execution.
#[derive(Debug)]
pub struct TlmInitiatorBridge {
    #[cfg(svrun_has_systemc)]
    session_id: u64,
    #[cfg(svrun_has_systemc)]
    idx: usize,
    #[cfg(svrun_has_systemc)]
    threaded: bool,
}

impl TlmInitiatorBridge {
    /// Creates an immediate-mode `simple_initiator_socket` bound to `target_socket_name`.
    pub fn attach_to_target(rt: &mut ScRuntime, target_socket_name: &str) -> ScResult<Self> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let (session_id, idx) = ffi::tlm_initiator_attach(target_socket_name, false)?;
            Ok(Self {
                session_id,
                idx,
                threaded: false,
            })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, target_socket_name);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Creates an `SC_THREAD`-backed `simple_initiator_socket` bound to `target_socket_name`
    /// so `tlm_quantumkeeper::sync()` (`sc_core::wait(m_local_time)`) runs inside a real
    /// SystemC thread process.
    pub fn attach_threaded_to_target(
        rt: &mut ScRuntime,
        target_socket_name: &str,
    ) -> ScResult<Self> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let (session_id, idx) = ffi::tlm_initiator_attach(target_socket_name, true)?;
            Ok(Self {
                session_id,
                idx,
                threaded: true,
            })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, target_socket_name);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Executes a blocking `b_transport` transaction across the bound TLM-2.0 target socket.
    pub fn b_transport(&mut self, rt: &mut ScRuntime, txn: &mut TlmTxn) -> ScResult<TlmStatus> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_b_transport(self.session_id, self.idx, self.threaded, txn)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, txn);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Increments this initiator's embedded `tlm_quantumkeeper` local time offset.
    pub fn qk_inc(&mut self, rt: &mut ScRuntime, delta_ps: u64) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_qk_inc_ps(self.session_id, self.idx, delta_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, delta_ps);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Sets this initiator's embedded `tlm_quantumkeeper` local time offset.
    pub fn qk_set(&mut self, rt: &mut ScRuntime, local_ps: u64) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_qk_set_ps(self.session_id, self.idx, local_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, local_ps);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Resets this initiator's embedded `tlm_quantumkeeper`.
    pub fn qk_reset(&mut self, rt: &mut ScRuntime) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_qk_reset(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns `true` when this initiator's embedded `tlm_quantumkeeper` requires sync.
    pub fn qk_need_sync(&self, rt: &ScRuntime) -> ScResult<bool> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_qk_need_sync(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns this initiator's embedded `tlm_quantumkeeper` local time in picoseconds.
    pub fn qk_local_time_ps(&self, rt: &ScRuntime) -> ScResult<u64> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_qk_local_time_ps(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns `sc_time_stamp() + local_time` from this initiator's embedded `tlm_quantumkeeper`.
    pub fn qk_current_time_ps(&self, rt: &ScRuntime) -> ScResult<u64> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_qk_current_time_ps(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Executes `tlm_quantumkeeper::sync()` inside the initiator's `SC_THREAD` worker.
    pub fn qk_sync_threaded(&mut self, rt: &mut ScRuntime) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_initiator_qk_sync_threaded(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }
}

/// Safe Rust TLM-2.0 target bridge backed by `tlm_utils::simple_target_socket`.
///
/// The Rust closure is owned by the active `ScRuntime` context and invoked
/// inside `catch_unwind` so panics never unwind across C++ and always turn into
/// `TLM_GENERIC_ERROR_RESPONSE` + a captured [`ScError`].
#[derive(Debug)]
pub struct TlmTargetBridge {
    socket_name: String,
    #[cfg(svrun_has_systemc)]
    session_id: u64,
    #[cfg(svrun_has_systemc)]
    idx: usize,
}

impl TlmTargetBridge {
    /// Creates a `simple_target_socket` registered as `socket_name` and backed by `handler`.
    pub fn attach_handler<F>(rt: &mut ScRuntime, socket_name: &str, handler: F) -> ScResult<Self>
    where
        F: FnMut(&mut TlmTxn) + 'static,
    {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let (session_id, idx) = ffi::tlm_target_create(socket_name, handler)?;
            Ok(Self {
                socket_name: socket_name.to_string(),
                session_id,
                idx,
            })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, socket_name, handler);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Creates a `simple_target_socket` backed by `handler` and binds `initiator_socket_name` to it.
    pub fn bind_to_initiator<F>(
        rt: &mut ScRuntime,
        initiator_socket_name: &str,
        handler: F,
    ) -> ScResult<Self>
    where
        F: FnMut(&mut TlmTxn) + 'static,
    {
        let sock_name = format!("svrun_rust_target_for_{initiator_socket_name}");
        let bridge = Self::attach_handler(rt, &sock_name, handler)?;
        bind_tlm_initiator_to_target(rt, initiator_socket_name, &sock_name)?;
        Ok(bridge)
    }

    /// Returns the registered socket name of this target bridge.
    #[must_use]
    pub fn socket_name(&self) -> &str {
        &self.socket_name
    }

    /// Takes any Rust panic error captured during `b_transport` callbacks on this target.
    pub fn take_callback_error(&self, rt: &ScRuntime) -> ScResult<Option<ScError>> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::tlm_target_take_error(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }
}

/// Safe Rust wrapper around `tlm_utils::tlm_quantumkeeper` with both immediate
/// time-advancing `sync()` and event-scheduled `schedule_sync()` for `Kernel::wheel`.
#[derive(Debug)]
pub struct QuantumKeeper {
    #[cfg(svrun_has_systemc)]
    session_id: u64,
    #[cfg(svrun_has_systemc)]
    idx: usize,
}

impl QuantumKeeper {
    /// Creates a new `tlm_quantumkeeper` bound to the active `ScRuntime` session.
    pub fn new(rt: &mut ScRuntime) -> ScResult<Self> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            let (session_id, idx) = ffi::qk_create()?;
            Ok(Self { session_id, idx })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Sets `tlm_global_quantum` in picoseconds and resets this quantum keeper's next sync point.
    pub fn set_global_quantum(&mut self, rt: &mut ScRuntime, quantum_ps: u64) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_set_global_quantum_ps(self.session_id, self.idx, quantum_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, quantum_ps);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns the current `tlm_global_quantum` in picoseconds.
    pub fn global_quantum_ps(&self, rt: &ScRuntime) -> ScResult<u64> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_get_global_quantum_ps(self.session_id)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Increments the local time offset by `delta_ps`.
    pub fn inc(&mut self, rt: &mut ScRuntime, delta_ps: u64) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_inc_ps(self.session_id, self.idx, delta_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, delta_ps);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Sets the local time offset to `local_ps`.
    pub fn set(&mut self, rt: &mut ScRuntime, local_ps: u64) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_set_ps(self.session_id, self.idx, local_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (rt, local_ps);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Resets `local_time` to `0` and recomputes `next_sync_point` from the global quantum.
    pub fn reset(&mut self, rt: &mut ScRuntime) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_reset(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns `true` when `sc_time_stamp() + local_time >= next_sync_point`.
    pub fn need_sync(&self, rt: &ScRuntime) -> ScResult<bool> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_need_sync(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns the local time offset (how far ahead of `sc_time_stamp()`) in picoseconds.
    pub fn local_time_ps(&self, rt: &ScRuntime) -> ScResult<u64> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_local_time_ps(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns `sc_time_stamp() + local_time` in picoseconds.
    pub fn current_time_ps(&self, rt: &ScRuntime) -> ScResult<u64> {
        #[cfg(svrun_has_systemc)]
        {
            let _ = rt;
            ffi::qk_current_time_ps(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Synchronizes SystemC simulation time immediately to `time_ps() + local_time_ps()`,
    /// drains pending deltas, and resets the quantum keeper. Returns the new `time_ps()`.
    pub fn sync(&mut self, rt: &mut ScRuntime) -> ScResult<u64> {
        #[cfg(svrun_has_systemc)]
        {
            let local_ps = self.local_time_ps(rt)?;
            let target_ps = rt
                .time_ps()
                .checked_add(local_ps)
                .ok_or_else(|| ScError::InvalidConfig("QuantumKeeper sync overflow".to_string()))?;
            if local_ps > 0 {
                rt.advance_to(target_ps)?;
                while rt.step_delta()? {}
            }
            self.reset(rt)?;
            Ok(rt.time_ps())
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Schedules a SystemC `sc_event` at `time_ps() + local_time_ps()` so
    /// [`ScRuntime::next_pending_ps`] surfaces the wakeup timestamp to `svrun::Kernel`,
    /// then resets the quantum keeper.
    pub fn schedule_sync(&mut self, rt: &mut ScRuntime) -> ScResult<Option<u64>> {
        #[cfg(svrun_has_systemc)]
        {
            let now_ps = rt.time_ps();
            let local_ps = self.local_time_ps(rt)?;
            if now_ps.checked_add(local_ps).is_none() {
                return Err(ScError::InvalidTime {
                    current_ps: now_ps,
                    target_ps: u64::MAX,
                });
            }
            ffi::qk_schedule_sync(self.session_id, self.idx)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = rt;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }
}

/// Binds a registered SystemC TLM-2.0 initiator socket to a registered target socket.
pub fn bind_tlm_initiator_to_target(
    rt: &mut ScRuntime,
    initiator_socket_name: &str,
    target_socket_name: &str,
) -> ScResult<()> {
    #[cfg(svrun_has_systemc)]
    {
        let _ = rt;
        ffi::tlm_bind_initiator_to_target(initiator_socket_name, target_socket_name)
    }
    #[cfg(not(svrun_has_systemc))]
    {
        let _ = (rt, initiator_socket_name, target_socket_name);
        Err(ScError::Unsupported(
            "SystemC 3.0 not installed".to_string(),
        ))
    }
}
