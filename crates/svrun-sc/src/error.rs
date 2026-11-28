//! Error and severity types for the `svrun-sc` SystemC runtime bridge.

#![forbid(unsafe_code)]

use std::fmt;

/// Result alias using [`ScError`].
pub type ScResult<T> = Result<T, ScError>;

/// SystemC report severity levels matching `sc_core::sc_severity`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ScSeverity {
    /// Informational report (`SC_INFO`).
    Info,
    /// Non-fatal warning report (`SC_WARNING`).
    Warning,
    /// Recoverable error report (`SC_ERROR`).
    Error,
    /// Fatal report (`SC_FATAL`) intercepted before `std::abort()`.
    Fatal,
}

impl ScSeverity {
    /// Converts a raw `sc_severity` integer to [`ScSeverity`].
    #[cfg(svrun_has_systemc)]
    #[must_use]
    pub(crate) const fn from_raw(raw: i32) -> Option<Self> {
        match raw {
            0 => Some(Self::Info),
            1 => Some(Self::Warning),
            2 => Some(Self::Error),
            3 => Some(Self::Fatal),
            _ => None,
        }
    }
}

impl fmt::Display for ScSeverity {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Info => f.write_str("INFO"),
            Self::Warning => f.write_str("WARNING"),
            Self::Error => f.write_str("ERROR"),
            Self::Fatal => f.write_str("FATAL"),
        }
    }
}

/// Errors returned by the `svrun-sc` SystemC 3.0 runtime and co-simulation bridge.
#[non_exhaustive]
#[derive(Debug)]
pub enum ScError {
    /// SystemC 3.0 was not found at build time or was disabled via `SVRUN_SC_NO_SYSTEMC=1`.
    Unsupported(String),
    /// Another [`crate::ScRuntime`] session is already active on the current OS thread.
    SessionActive,
    /// Invalid [`crate::ScConfig`] parameter or time conversion overflow.
    InvalidConfig(String),
    /// Invalid port binding or signal mapping for lockstep co-simulation.
    InvalidBinding(String),
    /// Waveform database error propagated from `svrun-wavedb`.
    WaveDb(svrun_wavedb::WaveDbError),
    /// Attempted to advance SystemC simulation backward in time.
    InvalidTime {
        /// Current SystemC simulation time in picoseconds.
        current_ps: u64,
        /// Requested target simulation time in picoseconds.
        target_ps: u64,
    },
    /// SystemC kernel has already stopped (`sc_stop` or `SC_END_OF_SIMULATION`).
    Stopped,
    /// SystemC report (`SC_ERROR` or `SC_FATAL`) intercepted by the C++ report handler.
    Report {
        /// Severity of the SystemC report.
        severity: ScSeverity,
        /// SystemC report message type identifier.
        id: String,
        /// Report message payload.
        message: String,
        /// SystemC simulation time in picoseconds when the report occurred.
        time_ps: u64,
    },
    /// SystemC delta-cycle loop exceeded the configured limit at a single timestamp.
    DeltaLimitExceeded {
        /// Simulation time in picoseconds.
        time_ps: u64,
        /// Maximum delta cycles permitted.
        max_deltas: u64,
    },
    /// General SystemC runtime failure.
    Runtime(String),
    /// FFI boundary, pointer, or string conversion error.
    Ffi(String),
    /// Error propagated from `svrun` core.
    Sim(svrun::SimError),
}

impl ScError {
    /// Stable machine-readable error code.
    #[must_use]
    pub const fn code(&self) -> &'static str {
        match self {
            Self::Unsupported(_) => "E_SC_UNSUPPORTED",
            Self::SessionActive => "E_SC_SESSION_ACTIVE",
            Self::InvalidConfig(_) => "E_SC_INVALID_CONFIG",
            Self::InvalidBinding(_) => "E_SC_INVALID_BINDING",
            Self::WaveDb(_) => "E_SC_WAVEDB",
            Self::InvalidTime { .. } => "E_SC_INVALID_TIME",
            Self::Stopped => "E_SC_STOPPED",
            Self::Report { .. } => "E_SC_REPORT",
            Self::DeltaLimitExceeded { .. } => "E_SC_DELTA_LIMIT",
            Self::Runtime(_) => "E_SC_RUNTIME",
            Self::Ffi(_) => "E_SC_FFI",
            Self::Sim(err) => err.code(),
        }
    }
}

impl fmt::Display for ScError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Unsupported(msg) => write!(f, "SystemC backend unsupported: {msg}"),
            Self::SessionActive => {
                f.write_str("an active ScRuntime session already exists on this thread")
            }
            Self::InvalidConfig(msg) => write!(f, "invalid SystemC config: {msg}"),
            Self::InvalidBinding(msg) => write!(f, "invalid SystemC port binding: {msg}"),
            Self::WaveDb(err) => fmt::Display::fmt(err, f),
            Self::InvalidTime {
                current_ps,
                target_ps,
            } => write!(
                f,
                "cannot advance SystemC time backward from {current_ps} ps to {target_ps} ps"
            ),
            Self::Stopped => f.write_str("SystemC simulation has stopped"),
            Self::Report {
                severity,
                id,
                message,
                time_ps,
            } => write!(f, "SystemC {severity} ({id}) at {time_ps} ps: {message}"),
            Self::DeltaLimitExceeded {
                time_ps,
                max_deltas,
            } => write!(
                f,
                "SystemC delta limit ({max_deltas}) exceeded at {time_ps} ps"
            ),
            Self::Runtime(msg) => write!(f, "SystemC runtime error: {msg}"),
            Self::Ffi(msg) => write!(f, "SystemC FFI error: {msg}"),
            Self::Sim(err) => fmt::Display::fmt(err, f),
        }
    }
}

impl std::error::Error for ScError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Sim(err) => Some(err),
            Self::WaveDb(err) => Some(err),
            _ => None,
        }
    }
}

impl From<ScError> for svrun::SimError {
    fn from(err: ScError) -> Self {
        match err {
            ScError::Unsupported(msg) => Self::UnsupportedBackend(msg),
            ScError::InvalidConfig(msg) | ScError::InvalidBinding(msg) => Self::InvalidOption(msg),
            ScError::WaveDb(err) => svrun::map_wavedb_error(err),
            ScError::Sim(sim_err) => sim_err,
            other => Self::Runtime(other.to_string()),
        }
    }
}

impl From<svrun::SimError> for ScError {
    fn from(err: svrun::SimError) -> Self {
        Self::Sim(err)
    }
}

impl From<svrun_wavedb::WaveDbError> for ScError {
    fn from(err: svrun_wavedb::WaveDbError) -> Self {
        Self::WaveDb(err)
    }
}
