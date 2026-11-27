//! Error and result types shared across `svrun`.
//!
//! This module has zero external dependencies so it can be extracted cleanly
//! alongside any sub-crate.

use std::fmt;

/// Result alias using [`SimError`].
pub type SimResult<T> = Result<T, SimError>;

/// Errors produced during SystemVerilog compilation, lowering, or simulation.
#[non_exhaustive]
#[derive(Debug)]
pub enum SimError {
    /// Front-end filelist, preprocessor, syntax, or semantic diagnostics.
    Compile(Vec<String>),
    /// Elaboration failed or no top module was found.
    Elaborate(String),
    /// A valid SystemVerilog construct is not yet supported by this version of `svrun`.
    UnsupportedConstruct(String),
    /// The requested execution backend is unavailable or not enabled at compile time.
    UnsupportedBackend(String),
    /// Invalid CLI or [`crate::session::SimOptions`] configuration.
    InvalidOption(String),
    /// Simulation runtime error (e.g., invalid signal ID or delta-cycle limit exceeded).
    Runtime(String),
    /// Filesystem or trace I/O error.
    Io(std::io::Error),
}

impl fmt::Display for SimError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Compile(diags) => {
                writeln!(f, "compilation failed with {} error(s):", diags.len())?;
                for d in diags {
                    writeln!(f, "  {d}")?;
                }
                Ok(())
            }
            Self::Elaborate(msg) => write!(f, "elaboration error: {msg}"),
            Self::UnsupportedConstruct(msg) => write!(f, "unsupported construct: {msg}"),
            Self::UnsupportedBackend(msg) => write!(f, "unsupported backend: {msg}"),
            Self::InvalidOption(msg) => write!(f, "invalid option: {msg}"),
            Self::Runtime(msg) => write!(f, "simulation runtime error: {msg}"),
            Self::Io(err) => write!(f, "I/O error: {err}"),
        }
    }
}

impl std::error::Error for SimError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Io(err) => Some(err),
            _ => None,
        }
    }
}

impl From<std::io::Error> for SimError {
    fn from(err: std::io::Error) -> Self {
        Self::Io(err)
    }
}
