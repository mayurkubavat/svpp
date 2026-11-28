//! Error types for the `svrun-vpi` IEEE 1800-2023 VPI & `cocotb` runner crate.

use std::fmt;

use svrun::SimError;

/// Result alias for `svrun-vpi` operations.
pub type VpiResult<T> = Result<T, VpiError>;

/// Errors produced when loading VPI shared libraries, discovering `cocotb`, or executing VPI runs.
#[derive(Debug)]
pub enum VpiError {
    /// Failed to load a VPI shared library via `dlopen`.
    LibraryLoad {
        /// Shared library path.
        path: String,
        /// Dynamic loader diagnostic.
        reason: String,
    },
    /// VPI plugin missing required `vlog_startup_routines` entry table.
    MissingStartupRoutines(String),
    /// Failed to discover `cocotb` or its VPI shared library / `libpython`.
    CocotbDiscovery(String),
    /// Runtime VPI host error.
    Runtime(String),
    /// Underlying `svrun` simulation error.
    Sim(SimError),
    /// Filesystem I/O error.
    Io(std::io::Error),
}

impl fmt::Display for VpiError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::LibraryLoad { path, reason } => {
                write!(f, "failed to load VPI library '{path}': {reason}")
            }
            Self::MissingStartupRoutines(path) => {
                write!(
                    f,
                    "VPI library '{path}' does not export `vlog_startup_routines`"
                )
            }
            Self::CocotbDiscovery(msg) => write!(f, "cocotb discovery error: {msg}"),
            Self::Runtime(msg) => write!(f, "VPI runtime error: {msg}"),
            Self::Sim(err) => write!(f, "{err}"),
            Self::Io(err) => write!(f, "I/O error: {err}"),
        }
    }
}

impl std::error::Error for VpiError {}

impl From<SimError> for VpiError {
    fn from(err: SimError) -> Self {
        Self::Sim(err)
    }
}

impl From<std::io::Error> for VpiError {
    fn from(err: std::io::Error) -> Self {
        Self::Io(err)
    }
}
