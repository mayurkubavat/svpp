//! Interactive debug & introspection seam for GUI (`apps/svrun-studio`) and MCP agents.
//!
//! Exposes stepping (`step_delta`, `step_time`, `run_until`), live signal reads,
//! `force`/`deposit`/`release`, hierarchical scope browsing, and static driver/load
//! fanin queries without coupling the core kernel to any GUI framework or transport layer.

use crate::error::{closest_matches, SimError, SimResult};
use crate::ir::{ArrayId, ProcessId, ScopeId, SignalId, SimDesign};
use crate::scheduler::StopReason;
use crate::value::Logic4;

/// Snapshot of a single signal's metadata and live value.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SignalSnapshot {
    /// Dense signal ID.
    pub id: SignalId,
    /// Full hierarchical path (`"top.u_dut.count"`).
    pub full_path: String,
    /// Bit width.
    pub width: u32,
    /// Live 4-state value at the current simulation timestamp.
    pub value: Logic4,
    /// `true` when an active `force` overrides normal drivers on this signal.
    pub forced: bool,
}

/// Summary of the simulator's live state for interactive GUI/debugger/MCP refresh.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SessionStatus {
    /// Current simulation timestamp in ticks.
    pub time: u64,
    /// Total delta cycles executed.
    pub delta_count: u64,
    /// Active backend name (`"cpu-scalar"`, `"cpu-parallel"`).
    pub backend: &'static str,
    /// Total number of simulated signals.
    pub signal_count: usize,
    /// Total number of simulated processes.
    pub process_count: usize,
    /// Number of static parallel dataflow partitions.
    pub partition_count: usize,
    /// `true` if any AI/interactive force or deposit has touched this session (D17 taint flag).
    pub under_ai: bool,
    /// Number of signals currently held under an active `force`.
    pub forced_count: usize,
}

/// Interactive debugging and introspection interface implemented by [`crate::session::Simulator`].
pub trait DebugSession {
    /// Returns live status counters and active backend metadata.
    fn status(&self) -> SessionStatus;

    /// Borrows the immutable elaborated [`SimDesign`] (scopes, signals, processes).
    fn design(&self) -> &SimDesign;

    /// Advances by a single IEEE 1800 delta cycle.
    fn step_delta(&mut self) -> SimResult<StopReason>;

    /// Advances through the next complete simulation timestamp.
    fn step_time(&mut self) -> SimResult<StopReason>;

    /// Runs until `$finish`, `$stop`, empty queue, or `max_time`.
    fn run_until(&mut self, max_time: u64) -> SimResult<StopReason>;

    /// Reads the live 4-state value of `signal`.
    fn read_signal(&self, signal: SignalId) -> Option<Logic4>;

    /// Resolves `path` to a [`SignalId`] or returns [`SimError::UnknownSignal`] with closest matches.
    fn resolve_signal(&self, path: &str) -> SimResult<SignalId> {
        if let Some(id) = self.design().signal_by_path(path) {
            return Ok(id);
        }
        let hints = closest_matches(
            path,
            self.design().signal_by_path.keys().map(String::as_str),
            5,
        );
        Err(SimError::UnknownSignal {
            path: path.to_string(),
            did_you_mean: hints,
        })
    }

    /// Looks up a signal by hierarchical path (`"top.count"`) and returns its live value.
    fn read_signal_by_path(&self, path: &str) -> Option<Logic4> {
        let id = self.design().signal_by_path(path)?;
        self.read_signal(id)
    }

    /// Reads the live 4-state value of unpacked array `array` at flattened element `flat_idx`.
    fn read_array_elem(&self, _array: ArrayId, _flat_idx: usize) -> Option<Logic4> {
        None
    }

    /// Looks up an unpacked array by hierarchical path (`"top.mem"`) and reads element `flat_idx`.
    fn read_array_elem_by_path(&self, path: &str, flat_idx: usize) -> Option<Logic4> {
        let id = self.design().array_by_path(path)?;
        self.read_array_elem(id, flat_idx)
    }

    /// Forces `signal` to `value` (overriding normal drivers until [`Self::release_signal`]).
    fn force_signal(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()>;

    /// Releases an active `force` on `signal`, restoring its underlying driven value.
    fn release_signal(&mut self, signal: SignalId) -> SimResult<()>;

    /// Deposits `value` onto `signal` (overridable by future driver writes).
    fn deposit_signal(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()>;

    /// Returns `true` when `signal` currently has an active `force`.
    fn is_forced(&self, signal: SignalId) -> bool;

    /// Lists all signals declared directly under `scope` with their current values.
    fn scope_signals(&self, scope: ScopeId) -> Vec<SignalSnapshot> {
        let Some(sc) = self.design().scope(scope) else {
            return Vec::new();
        };
        sc.signals
            .iter()
            .filter_map(|&id| {
                let decl = self.design().signal(id)?;
                let value = self.read_signal(id)?;
                Some(SignalSnapshot {
                    id,
                    full_path: decl.full_path.clone(),
                    width: decl.width,
                    value,
                    forced: self.is_forced(id),
                })
            })
            .collect()
    }

    /// Returns static driver processes of `signal` (for Verdi-style backward cone tracing).
    fn drivers_of(&self, signal: SignalId) -> Vec<ProcessId> {
        self.design().drivers_of(signal)
    }

    /// Returns static fanout processes reading `signal`.
    fn loads_of(&self, signal: SignalId) -> Vec<ProcessId> {
        self.design().loads_of(signal)
    }
}
