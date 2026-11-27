//! Error types and deterministic closest-match helpers for `svrun-wavedb`.

use std::fmt;

use crate::model::WaveSignalId;

/// Result alias using [`WaveDbError`].
pub type WaveDbResult<T> = Result<T, WaveDbError>;

/// Errors returned while loading VCD/FST waveforms or ingesting live trace samples.
#[non_exhaustive]
#[derive(Debug)]
pub enum WaveDbError {
    /// Filesystem or stream I/O failure.
    Io(std::io::Error),
    /// Malformed VCD header or value-change stream.
    VcdParse {
        /// 1-based source line number where parsing failed.
        line: usize,
        /// Diagnostic description of the syntax or semantic issue.
        message: String,
    },
    /// Malformed or unreadable FST waveform.
    FstParse(String),
    /// Signal path could not be resolved in [`crate::model::WaveDb`].
    UnknownSignal {
        /// Missing signal path query.
        query: String,
        /// Closest existing signal paths ranked by edit distance.
        did_you_mean: Vec<String>,
    },
    /// Out-of-range [`WaveSignalId`].
    InvalidSignalId(WaveSignalId),
    /// Invalid signal bit width (e.g. `0` for a logic vector).
    InvalidWidth {
        /// Provided bit width.
        width: u32,
        /// Reason the width is invalid.
        message: String,
    },
    /// Invalid query or mapping configuration.
    InvalidQuery(String),
    /// Waveform ingestion or live recording exceeded a configured memory budget.
    MemoryBudgetExceeded {
        /// Configured limit in bytes.
        limit_bytes: u64,
        /// Total bytes requested/reached after this operation.
        requested_bytes: u64,
        /// Diagnostic description of which budget was exceeded.
        message: String,
    },
}

impl WaveDbError {
    /// Stable machine-readable error code matching `svrun` error conventions.
    #[must_use]
    pub const fn code(&self) -> &'static str {
        match self {
            Self::Io(_) => "E_WAVEDB_IO",
            Self::VcdParse { .. } => "E_WAVEDB_VCD_PARSE",
            Self::FstParse(_) => "E_WAVEDB_FST_PARSE",
            Self::UnknownSignal { .. } => "E_WAVEDB_UNKNOWN_SIGNAL",
            Self::InvalidSignalId(_) => "E_WAVEDB_INVALID_SIGNAL_ID",
            Self::InvalidWidth { .. } => "E_WAVEDB_INVALID_WIDTH",
            Self::InvalidQuery(_) => "E_WAVEDB_INVALID_QUERY",
            Self::MemoryBudgetExceeded { .. } => "E_WAVEDB_MEMORY_BUDGET",
        }
    }

    /// Optional closest-match suggestions (populated for [`WaveDbError::UnknownSignal`]).
    #[must_use]
    pub fn did_you_mean(&self) -> &[String] {
        match self {
            Self::UnknownSignal { did_you_mean, .. } => did_you_mean,
            _ => &[],
        }
    }

    /// Concise recovery hint for agents and CLI callers.
    #[must_use]
    pub const fn suggested_action(&self) -> &'static str {
        match self {
            Self::Io(_) => "Verify the waveform file path exists and is readable.",
            Self::VcdParse { .. } => {
                "Inspect the reported VCD line for valid IEEE 1364 directives and tokens."
            }
            Self::FstParse(_) => "Verify the FST file is complete and not truncated.",
            Self::UnknownSignal { .. } => {
                "Call `inspect_state` with a broader scope or glob to list valid signal paths."
            }
            Self::InvalidSignalId(_) => {
                "Ensure the signal ID was allocated by this WaveDb instance."
            }
            Self::InvalidWidth { .. } => "Provide a non-zero positive bit width for logic signals.",
            Self::InvalidQuery(_) => "Check time bounds, port mappings, and query arguments.",
            Self::MemoryBudgetExceeded { .. } => {
                "Reduce waveform scope/window size or raise WaveDbLimits if intentional."
            }
        }
    }
}

/// Returns up to `max_results` closest candidate strings to `query` using deterministic
/// Levenshtein distance with a suffix-match boost.
#[must_use]
pub fn closest_matches<'a, I>(query: &str, candidates: I, max_results: usize) -> Vec<String>
where
    I: IntoIterator<Item = &'a str>,
{
    if max_results == 0 {
        return Vec::new();
    }
    let q_lower = query.to_ascii_lowercase();
    let mut scored: Vec<(usize, &str)> = candidates
        .into_iter()
        .map(|cand| {
            let c_lower = cand.to_ascii_lowercase();
            let base = edit_distance(&q_lower, &c_lower);
            let is_suffix = !q_lower.is_empty() && c_lower.ends_with(&q_lower);
            let bonus = usize::from(!is_suffix);
            (base.min(if is_suffix { 1 } else { base }) + bonus, cand)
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

impl fmt::Display for WaveDbError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Io(err) => write!(f, "waveform I/O error: {err}"),
            Self::VcdParse { line, message } => {
                write!(f, "VCD parse error at line {line}: {message}")
            }
            Self::FstParse(msg) => write!(f, "FST parse error: {msg}"),
            Self::UnknownSignal {
                query,
                did_you_mean,
            } => {
                write!(f, "unknown signal '{query}'")?;
                if !did_you_mean.is_empty() {
                    write!(f, " (did you mean: {}?)", did_you_mean.join(", "))?;
                }
                Ok(())
            }
            Self::InvalidSignalId(id) => write!(f, "invalid signal ID {}", id.0),
            Self::InvalidWidth { width, message } => {
                write!(f, "invalid signal width {width}: {message}")
            }
            Self::InvalidQuery(msg) => write!(f, "invalid query: {msg}"),
            Self::MemoryBudgetExceeded {
                limit_bytes,
                requested_bytes,
                message,
            } => write!(
                f,
                "memory budget exceeded ({requested_bytes} > {limit_bytes} bytes): {message}"
            ),
        }
    }
}

impl std::error::Error for WaveDbError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Io(err) => Some(err),
            _ => None,
        }
    }
}

impl From<std::io::Error> for WaveDbError {
    fn from(err: std::io::Error) -> Self {
        Self::Io(err)
    }
}
