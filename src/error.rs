//! Error, machine-code, and semantic exit-code types shared across `svrun`.
//!
//! This module has zero external or internal dependencies so it can be extracted
//! cleanly alongside any sub-crate. Every error carries a stable machine code
//! (`E_*`), a deterministic CLI exit code, and an optional recovery hint so both
//! human users and autonomous AI agents can self-correct without scraping prose.

use std::fmt;

/// Result alias using [`SimError`].
pub type SimResult<T> = Result<T, SimError>;

/// Deterministic CLI exit codes for agent-friendly automation.
///
/// Matches modern agent-first CLI conventions:
/// - `0`: Success
/// - `1`: Runtime or simulation failure (e.g., zero-delay delta loop, I/O error)
/// - `2`: CLI usage or option error
/// - `3`: Compilation or elaboration error
/// - `4`: Valid SystemVerilog construct not yet supported
/// - `5`: Simulation time limit reached (optional strict mode)
pub mod exit_code {
    /// Clean completion.
    pub const OK: u8 = 0;
    /// Runtime error, delta-loop abort, or I/O error.
    pub const RUNTIME: u8 = 1;
    /// Invalid CLI flag, backend option, or missing input.
    pub const USAGE: u8 = 2;
    /// Front-end preprocessor, syntax, semantic, or elaboration error.
    pub const COMPILE: u8 = 3;
    /// Construct outside the currently implemented subset.
    pub const UNSUPPORTED: u8 = 4;
    /// Simulation stopped at `max_time` before `$finish`.
    pub const TIME_LIMIT: u8 = 5;
}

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
    /// Requested hierarchical signal or scope path was not found (with closest-match hints).
    UnknownSignal {
        /// Missing path requested by the caller.
        path: String,
        /// Closest existing signal paths ranked by edit distance.
        did_you_mean: Vec<String>,
    },
    /// Simulation runtime error (e.g., invalid signal ID or delta-cycle limit exceeded).
    Runtime(String),
    /// Filesystem or trace I/O error.
    Io(std::io::Error),
}

impl SimError {
    /// Stable machine-readable error code for JSON and MCP responses.
    #[must_use]
    pub const fn code(&self) -> &'static str {
        match self {
            Self::Compile(_) => "E_COMPILE",
            Self::Elaborate(_) => "E_ELABORATE",
            Self::UnsupportedConstruct(_) => "E_UNSUPPORTED_CONSTRUCT",
            Self::UnsupportedBackend(_) => "E_UNSUPPORTED_BACKEND",
            Self::InvalidOption(_) => "E_INVALID_OPTION",
            Self::UnknownSignal { .. } => "E_UNKNOWN_SIGNAL",
            Self::Runtime(_) => "E_RUNTIME",
            Self::Io(_) => "E_IO",
        }
    }

    /// Deterministic process exit code matching [`exit_code`].
    #[must_use]
    pub const fn cli_exit_code(&self) -> u8 {
        match self {
            Self::Compile(_) | Self::Elaborate(_) => exit_code::COMPILE,
            Self::UnsupportedConstruct(_) => exit_code::UNSUPPORTED,
            Self::UnsupportedBackend(_) | Self::InvalidOption(_) => exit_code::USAGE,
            Self::UnknownSignal { .. } | Self::Runtime(_) | Self::Io(_) => exit_code::RUNTIME,
        }
    }

    /// Optional closest-match suggestions (populated for [`SimError::UnknownSignal`]).
    #[must_use]
    pub fn did_you_mean(&self) -> &[String] {
        match self {
            Self::UnknownSignal { did_you_mean, .. } => did_you_mean,
            _ => &[],
        }
    }

    /// Concise, actionable recovery hint for autonomous agents and CLI users.
    #[must_use]
    pub fn suggested_action(&self) -> &'static str {
        match self {
            Self::Compile(_) => "Fix the reported syntax or semantic error in the SystemVerilog source.",
            Self::Elaborate(_) => "Verify the top module name with `-s/--top` or inspect module definitions.",
            Self::UnsupportedConstruct(_) => {
                "Simplify the construct to the supported subset or file a reproducer against svrun."
            }
            Self::UnsupportedBackend(_) => {
                "Use `--backend scalar`, or rebuild with `--features parallel` for `--backend parallel`."
            }
            Self::InvalidOption(_) => "Run `svrun --help` to inspect valid flags and value ranges.",
            Self::UnknownSignal { .. } => {
                "Call `design_hierarchy` to list valid full hierarchical signal paths."
            }
            Self::Runtime(_) => "Check for zero-delay combinational loops or out-of-range handles.",
            Self::Io(_) => "Verify the file path exists and has read/write permissions.",
        }
    }
}

/// Returns up to `max_results` closest candidate strings to `query` using Levenshtein distance.
#[must_use]
pub fn closest_matches<'a, I>(query: &str, candidates: I, max_results: usize) -> Vec<String>
where
    I: IntoIterator<Item = &'a str>,
{
    let q_lower = query.to_ascii_lowercase();
    let mut scored: Vec<(usize, &str)> = candidates
        .into_iter()
        .map(|cand| {
            let c_lower = cand.to_ascii_lowercase();
            let base = edit_distance(&q_lower, &c_lower);
            // Boost suffix matches (e.g. `cnt` matching `top.u0.cnt`).
            let bonus = usize::from(!c_lower.ends_with(&q_lower));
            (
                base.min(if c_lower.ends_with(&q_lower) { 1 } else { base }) + bonus,
                cand,
            )
        })
        .collect();
    scored.sort_by(|a, b| a.0.cmp(&b.0).then_with(|| a.1.cmp(b.1)));
    let max_dist = (query.len() / 2).max(4);
    scored
        .into_iter()
        .filter(|(dist, _)| *dist <= max_dist + 2)
        .take(max_results)
        .map(|(_, s)| s.to_string())
        .collect()
}

fn edit_distance(a: &str, b: &str) -> usize {
    let ab: Vec<char> = a.chars().collect();
    let bb: Vec<char> = b.chars().collect();
    let mut prev: Vec<usize> = (0..=bb.len()).collect();
    let mut curr = vec![0usize; bb.len() + 1];
    for (i, &ac) in ab.iter().enumerate() {
        curr[0] = i + 1;
        for (j, &bc) in bb.iter().enumerate() {
            let cost = usize::from(ac != bc);
            curr[j + 1] = (prev[j + 1] + 1).min(curr[j] + 1).min(prev[j] + cost);
        }
        std::mem::swap(&mut prev, &mut curr);
    }
    prev[bb.len()]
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
            Self::UnknownSignal { path, did_you_mean } => {
                write!(f, "unknown signal '{path}'")?;
                if !did_you_mean.is_empty() {
                    write!(f, " (did you mean: {}?)", did_you_mean.join(", "))?;
                }
                Ok(())
            }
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
