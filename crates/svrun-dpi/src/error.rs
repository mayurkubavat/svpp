//! Error types for the `svrun-dpi` IEEE 1800-2023 DPI-C runtime crate.

use std::fmt;

use svrun::SimError;

/// Result alias for `svrun-dpi` operations.
pub type DpiResult<T> = Result<T, DpiError>;

/// Errors produced when loading DPI-C shared libraries, compiling export trampolines,
/// or marshaling calls across the C ABI.
#[derive(Debug)]
pub enum DpiError {
    /// Failed to load a shared library via `dlopen`.
    LibraryLoad {
        /// Filesystem path that failed to open.
        path: String,
        /// Dynamic loader diagnostic message.
        reason: String,
    },
    /// Symbol not found in any loaded DPI-C shared library.
    SymbolNotFound {
        /// Missing C symbol name.
        symbol: String,
    },
    /// C ABI invocation or argument marshaling failure.
    Invoke(String),
    /// Failed to compile an `export "DPI-C"` C trampoline shared library.
    ExportTrampoline(String),
    /// Underlying `svrun` simulation error.
    Sim(SimError),
    /// Filesystem I/O error.
    Io(std::io::Error),
}

impl fmt::Display for DpiError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::LibraryLoad { path, reason } => {
                write!(f, "failed to load DPI-C shared library '{path}': {reason}")
            }
            Self::SymbolNotFound { symbol } => {
                write!(f, "DPI-C C symbol '{symbol}' not found in loaded libraries")
            }
            Self::Invoke(msg) => write!(f, "DPI-C invocation error: {msg}"),
            Self::ExportTrampoline(msg) => write!(f, "DPI-C export trampoline error: {msg}"),
            Self::Sim(err) => write!(f, "{err}"),
            Self::Io(err) => write!(f, "I/O error: {err}"),
        }
    }
}

impl std::error::Error for DpiError {}

impl From<SimError> for DpiError {
    fn from(err: SimError) -> Self {
        Self::Sim(err)
    }
}

impl From<std::io::Error> for DpiError {
    fn from(err: std::io::Error) -> Self {
        Self::Io(err)
    }
}

impl From<DpiError> for SimError {
    fn from(err: DpiError) -> Self {
        match err {
            DpiError::Sim(s) => s,
            other => Self::Runtime(other.to_string()),
        }
    }
}
