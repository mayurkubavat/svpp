//! Safe Rust runtime wrapper for the IEEE 1666 SystemC 3.0 kernel.

#![forbid(unsafe_code)]

use std::marker::PhantomData;
#[cfg(svrun_has_systemc)]
use std::sync::atomic::{AtomicU64, Ordering};
#[cfg(svrun_has_systemc)]
use std::sync::{Condvar, Mutex, PoisonError};
#[cfg(svrun_has_systemc)]
use std::thread::ThreadId;

use crate::error::{ScError, ScResult};
#[cfg(svrun_has_systemc)]
use crate::ffi;

#[cfg(svrun_has_systemc)]
static SESSION_OWNER: Mutex<Option<ThreadId>> = Mutex::new(None);
#[cfg(svrun_has_systemc)]
static SESSION_CVAR: Condvar = Condvar::new();
#[cfg(svrun_has_systemc)]
static NEXT_SESSION_ID: AtomicU64 = AtomicU64::new(1);

#[cfg(svrun_has_systemc)]
struct SessionToken;

#[cfg(svrun_has_systemc)]
impl SessionToken {
    fn acquire() -> ScResult<Self> {
        let current = std::thread::current().id();
        let mut guard = SESSION_OWNER.lock().unwrap_or_else(PoisonError::into_inner);
        loop {
            match *guard {
                None => {
                    *guard = Some(current);
                    return Ok(Self);
                }
                Some(owner) if owner == current => {
                    return Err(ScError::SessionActive);
                }
                Some(_) => {
                    guard = SESSION_CVAR
                        .wait(guard)
                        .unwrap_or_else(PoisonError::into_inner);
                }
            }
        }
    }
}

#[cfg(svrun_has_systemc)]
impl Drop for SessionToken {
    fn drop(&mut self) {
        let mut guard = SESSION_OWNER.lock().unwrap_or_else(PoisonError::into_inner);
        *guard = None;
        SESSION_CVAR.notify_all();
    }
}

/// Returns `true` when SystemC >= 3.0 was discovered and linked at build time.
#[must_use]
pub const fn systemc_available() -> bool {
    cfg!(svrun_has_systemc)
}

/// Configuration for an [`ScRuntime`] SystemC 3.0 simulation session.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ScConfig {
    /// Picoseconds per `svrun` simulation tick (must be `>= 1`).
    pub timescale_ps_per_tick: u64,
    /// Optional TLM-2.0 `tlm_global_quantum` in picoseconds (`None` resets to `SC_ZERO_TIME`).
    pub global_quantum_ps: Option<u64>,
}

impl Default for ScConfig {
    fn default() -> Self {
        Self {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: None,
        }
    }
}

impl ScConfig {
    /// Validates configuration invariants.
    pub fn validate(&self) -> ScResult<()> {
        if self.timescale_ps_per_tick == 0 {
            return Err(ScError::InvalidConfig(
                "timescale_ps_per_tick must be >= 1".to_string(),
            ));
        }
        Ok(())
    }

    /// Converts an `svrun` tick count into SystemC picoseconds using checked multiplication.
    pub fn tick_to_ps(&self, ticks: u64) -> ScResult<u64> {
        self.validate()?;
        ticks
            .checked_mul(self.timescale_ps_per_tick)
            .ok_or_else(|| {
                ScError::InvalidConfig(format!(
                    "tick timestamp {ticks} overflows u64 picoseconds at {} ps/tick",
                    self.timescale_ps_per_tick
                ))
            })
    }
}

/// Exclusive, thread-affine handle to an active SystemC 3.0 simulation context.
///
/// `ScRuntime` is `!Send` and `!Sync` (enforced via `PhantomData<*mut ()>`) so
/// QuickThreads coroutines stay bound to the OS thread that created them.
/// Concurrent creation across distinct OS threads is serialized safely via a
/// process-global `Mutex<Option<ThreadId>> + Condvar`, while same-thread
/// re-entrancy fails fast with [`ScError::SessionActive`].
pub struct ScRuntime {
    #[cfg(svrun_has_systemc)]
    handle: Option<ffi::ContextHandle>,
    #[cfg(svrun_has_systemc)]
    session_id: u64,
    #[cfg(svrun_has_systemc)]
    _token: SessionToken,
    config: ScConfig,
    _not_send_sync: PhantomData<*mut ()>,
}

impl ScRuntime {
    /// Creates a fresh SystemC 3.0 simulation context without starting delta 0.
    ///
    /// Elaboration is deferred until [`Self::elaborate`], [`Self::step_delta`],
    /// or [`Self::advance_to`] so modules and bindings can be attached first.
    pub fn new(config: ScConfig) -> ScResult<Self> {
        config.validate()?;
        #[cfg(svrun_has_systemc)]
        {
            let token = SessionToken::acquire()?;
            let handle =
                ffi::ContextHandle::create(config.timescale_ps_per_tick, config.global_quantum_ps)?;
            let session_id = NEXT_SESSION_ID.fetch_add(1, Ordering::Relaxed);
            Ok(Self {
                handle: Some(handle),
                session_id,
                _token: token,
                config,
                _not_send_sync: PhantomData,
            })
        }
        #[cfg(not(svrun_has_systemc))]
        {
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    #[cfg(svrun_has_systemc)]
    fn handle_ref(&self) -> ScResult<&ffi::ContextHandle> {
        self.handle
            .as_ref()
            .ok_or_else(|| ScError::Runtime("SystemC runtime already torn down".to_string()))
    }

    #[cfg(svrun_has_systemc)]
    fn handle_mut(&mut self) -> ScResult<&mut ffi::ContextHandle> {
        self.handle
            .as_mut()
            .ok_or_else(|| ScError::Runtime("SystemC runtime already torn down".to_string()))
    }

    /// Runs SystemC elaboration callbacks (`before_end_of_elaboration` and
    /// `end_of_elaboration`) if not already elaborated.
    pub fn elaborate(&mut self) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            self.handle_mut()?.elaborate()
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = self;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Executes a single SystemC delta cycle at the current simulation timestamp.
    ///
    /// Returns `Ok(true)` if another delta cycle remains pending at the current
    /// time, or `Ok(false)` when the current time slot has drained.
    pub fn step_delta(&mut self) -> ScResult<bool> {
        #[cfg(svrun_has_systemc)]
        {
            self.handle_mut()?.step_delta()
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = self;
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Advances SystemC simulation time to `target_ps` using `SC_RUN_TO_TIME`.
    pub fn advance_to(&mut self, target_ps: u64) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            self.handle_mut()?.advance_to(target_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (self, target_ps);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Configures the per-timestamp delta-cycle guard enforced during [`Self::advance_to`].
    ///
    /// Passing `0` restores the default (`10_000`).
    pub fn set_max_deltas(&mut self, max_deltas: u64) -> ScResult<()> {
        #[cfg(svrun_has_systemc)]
        {
            self.handle_mut()?.set_max_deltas(max_deltas)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = (self, max_deltas);
            Err(ScError::Unsupported(
                "SystemC 3.0 not installed".to_string(),
            ))
        }
    }

    /// Returns `true` if SystemC has pending delta activity at the current timestamp.
    #[must_use]
    pub fn has_pending_current(&self) -> bool {
        #[cfg(svrun_has_systemc)]
        {
            self.handle
                .as_ref()
                .is_some_and(ffi::ContextHandle::has_pending_current)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = self;
            false
        }
    }

    /// Returns the timestamp (in picoseconds) of the next future timed event, if any.
    #[must_use]
    pub fn next_pending_ps(&self) -> Option<u64> {
        #[cfg(svrun_has_systemc)]
        {
            self.handle
                .as_ref()
                .and_then(ffi::ContextHandle::next_pending_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = self;
            None
        }
    }

    /// Returns the current SystemC simulation timestamp in picoseconds.
    #[must_use]
    pub fn time_ps(&self) -> u64 {
        #[cfg(svrun_has_systemc)]
        {
            self.handle.as_ref().map_or(0, ffi::ContextHandle::time_ps)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = self;
            0
        }
    }

    /// Returns the [`ScConfig`] used to create this session.
    #[must_use]
    pub const fn config(&self) -> ScConfig {
        self.config
    }

    /// Returns the SystemC kernel delta count (`sc_delta_count`).
    #[must_use]
    pub fn delta_count(&self) -> u64 {
        #[cfg(svrun_has_systemc)]
        {
            self.handle
                .as_ref()
                .map_or(0, ffi::ContextHandle::delta_count)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = self;
            0
        }
    }

    /// Returns `true` if the SystemC simulation context has reached `SC_STOPPED`
    /// or `SC_END_OF_SIMULATION`.
    #[must_use]
    pub fn is_stopped(&self) -> bool {
        #[cfg(svrun_has_systemc)]
        {
            self.handle
                .as_ref()
                .is_none_or(ffi::ContextHandle::is_stopped)
        }
        #[cfg(not(svrun_has_systemc))]
        {
            let _ = self;
            true
        }
    }

    /// Returns `true` if the most recent session teardown retired an un-collectable
    /// `sc_simcontext` (due to suspended `SC_THREAD` coroutines) rather than deleting it.
    #[must_use]
    pub fn last_teardown_retired() -> bool {
        #[cfg(svrun_has_systemc)]
        {
            ffi::ContextHandle::last_teardown_retired()
        }
        #[cfg(not(svrun_has_systemc))]
        {
            false
        }
    }
}

impl Drop for ScRuntime {
    fn drop(&mut self) {
        #[cfg(svrun_has_systemc)]
        {
            // Destroy C++ runtime state before `_token` releases the session lock.
            drop(self.handle.take());
        }
    }
}

#[cfg(svrun_has_systemc)]
#[doc(hidden)]
pub mod test_probes {
    //! Internal compiled C++17 SystemC 3.0 `SC_MODULE` probes for unit tests.

    use crate::error::{ScError, ScResult};
    use crate::runtime::ScRuntime;

    /// Token referencing a probe owned by a specific [`ScRuntime`] session.
    #[derive(Clone, Copy, Debug)]
    pub struct ProbeToken {
        session_id: u64,
        idx: usize,
    }

    fn verify_session(rt: &ScRuntime, token: ProbeToken) -> ScResult<usize> {
        if rt.session_id != token.session_id {
            return Err(ScError::Ffi(
                "probe token belongs to a different ScRuntime session".to_string(),
            ));
        }
        Ok(token.idx)
    }

    /// Attaches a compiled `DeltaChainModule` (`s1 -> s2 -> s3`).
    pub fn attach_delta_chain(rt: &mut ScRuntime) -> ScResult<ProbeToken> {
        let session_id = rt.session_id;
        let idx = rt.handle_mut()?.attach_delta_chain()?;
        Ok(ProbeToken { session_id, idx })
    }

    /// Reads `observed_s3` from an attached `DeltaChainModule`.
    pub fn delta_chain_s3(rt: &ScRuntime, token: ProbeToken) -> ScResult<u32> {
        let idx = verify_session(rt, token)?;
        rt.handle_ref()?.delta_chain_s3(idx)
    }

    /// Reads `observed_steps` from an attached `DeltaChainModule`.
    pub fn delta_chain_steps(rt: &ScRuntime, token: ProbeToken) -> ScResult<u32> {
        let idx = verify_session(rt, token)?;
        rt.handle_ref()?.delta_chain_steps(idx)
    }

    /// Attaches a compiled `MixedDeltaTimedModule`.
    pub fn attach_mixed_delta_timed(rt: &mut ScRuntime) -> ScResult<ProbeToken> {
        let session_id = rt.session_id;
        let idx = rt.handle_mut()?.attach_mixed_delta_timed()?;
        Ok(ProbeToken { session_id, idx })
    }

    /// Reads the current stage from `MixedDeltaTimedModule`.
    pub fn mixed_stage(rt: &ScRuntime, token: ProbeToken) -> ScResult<u32> {
        let idx = verify_session(rt, token)?;
        rt.handle_ref()?.mixed_stage(idx)
    }

    /// Reads the observed `sig` value from `MixedDeltaTimedModule`.
    pub fn mixed_sig_seen(rt: &ScRuntime, token: ProbeToken) -> ScResult<u32> {
        let idx = verify_session(rt, token)?;
        rt.handle_ref()?.mixed_sig_seen(idx)
    }

    /// Attaches a compiled `CleanExitThreadModule`.
    pub fn attach_clean_exit_thread(rt: &mut ScRuntime) -> ScResult<ProbeToken> {
        let session_id = rt.session_id;
        let idx = rt.handle_mut()?.attach_clean_exit_thread()?;
        Ok(ProbeToken { session_id, idx })
    }

    /// Reads the run count from `CleanExitThreadModule`.
    pub fn clean_exit_runs(rt: &ScRuntime, token: ProbeToken) -> ScResult<u32> {
        let idx = verify_session(rt, token)?;
        rt.handle_ref()?.clean_exit_runs(idx)
    }

    /// Attaches a compiled `InfiniteThreadModule`.
    pub fn attach_infinite_thread(rt: &mut ScRuntime) -> ScResult<ProbeToken> {
        let session_id = rt.session_id;
        let idx = rt.handle_mut()?.attach_infinite_thread()?;
        Ok(ProbeToken { session_id, idx })
    }

    /// Reads the tick count from `InfiniteThreadModule`.
    pub fn infinite_ticks(rt: &ScRuntime, token: ProbeToken) -> ScResult<u32> {
        let idx = verify_session(rt, token)?;
        rt.handle_ref()?.infinite_ticks(idx)
    }

    /// Attaches a compiled `FatalReportModule`.
    pub fn attach_fatal_report(
        rt: &mut ScRuntime,
        is_fatal: bool,
        in_thread: bool,
    ) -> ScResult<ProbeToken> {
        let session_id = rt.session_id;
        let idx = rt.handle_mut()?.attach_fatal_report(is_fatal, in_thread)?;
        Ok(ProbeToken { session_id, idx })
    }

    /// Attaches a compiled `TimedDeltaLoopModule` that triggers an infinite delta loop at `delay_ps`.
    pub fn attach_timed_delta_loop(rt: &mut ScRuntime, delay_ps: u64) -> ScResult<ProbeToken> {
        let session_id = rt.session_id;
        let idx = rt.handle_mut()?.attach_timed_delta_loop(delay_ps)?;
        Ok(ProbeToken { session_id, idx })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn config_default_and_tick_conversion() {
        let cfg = ScConfig::default();
        assert_eq!(cfg.timescale_ps_per_tick, 1_000);
        assert_eq!(cfg.tick_to_ps(42).unwrap(), 42_000);
        assert!(ScConfig {
            timescale_ps_per_tick: 0,
            global_quantum_ps: None,
        }
        .validate()
        .is_err());
    }

    #[test]
    fn runtime_matches_availability() {
        let res = ScRuntime::new(ScConfig::default());
        if systemc_available() {
            let mut rt = res.unwrap();
            assert!(!rt.step_delta().unwrap());
            assert_eq!(rt.time_ps(), 0);
        } else {
            assert!(matches!(res, Err(ScError::Unsupported(_))));
        }
    }
}
