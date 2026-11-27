//! Structured errors, machine error codes, and CLI exit codes for `svrun-ai`.

use std::fmt;

use serde_json::json;
use svrun::{exit_code, SimError};

/// Result alias for `svrun-ai` operations.
pub type AiResult<T> = Result<T, AiError>;

/// Errors produced by `svrun-ai` HTTP/1.1 transport, model routing, prompt budgeting,
/// workflow execution, or underlying `svrun` simulation/waveform APIs.
#[non_exhaustive]
#[derive(Debug)]
pub enum AiError {
    /// Invalid CLI usage, flag syntax, or incompatible option combination.
    InvalidUsage(String),
    /// Invalid or unsupported Ollama endpoint URL (for example `https://`).
    InvalidEndpoint(String),
    /// Network or socket I/O error while communicating with Ollama or local files.
    Transport {
        /// Human-readable operation context.
        context: String,
        /// Underlying OS I/O error.
        source: std::io::Error,
    },
    /// Malformed HTTP/1.1 or JSON response from Ollama.
    Protocol(String),
    /// Non-2xx HTTP status returned by Ollama.
    HttpStatus {
        /// HTTP status code (e.g. `404`, `500`).
        status: u16,
        /// Target endpoint URL.
        endpoint: String,
        /// Extracted server error message or body snippet.
        message: String,
    },
    /// Requested model override was not found in Ollama `/api/tags`.
    ModelNotFound {
        /// Model name requested by caller/env.
        requested: String,
        /// Models reported by Ollama `/api/tags`.
        available: Vec<String>,
    },
    /// Prompt or Evidence Packet exceeded strict boundedness caps.
    PromptBudgetExceeded {
        /// Measured byte or token size.
        actual: usize,
        /// Configured hard limit.
        limit: usize,
        /// Human-readable explanation.
        detail: String,
    },
    /// Underlying `svrun` simulation, compilation, or elaboration failure.
    Sim(SimError),
    /// Underlying `svrun-wavedb` failure.
    WaveDb(svrun_wavedb::WaveDbError),
}

impl AiError {
    /// Stable machine-readable error code for JSON diagnostics (`svrun.error/1`).
    #[must_use]
    pub const fn code(&self) -> &'static str {
        match self {
            Self::InvalidUsage(_) => "E_AI_USAGE",
            Self::InvalidEndpoint(_) => "E_AI_ENDPOINT",
            Self::Transport { .. } => "E_AI_TRANSPORT",
            Self::Protocol(_) => "E_AI_PROTOCOL",
            Self::HttpStatus { .. } => "E_AI_HTTP_STATUS",
            Self::ModelNotFound { .. } => "E_AI_MODEL_NOT_FOUND",
            Self::PromptBudgetExceeded { .. } => "E_AI_PROMPT_BUDGET",
            Self::Sim(err) => err.code(),
            Self::WaveDb(_) => "E_AI_WAVEDB",
        }
    }

    /// Semantic CLI exit code aligned with [`svrun::exit_code`].
    #[must_use]
    pub const fn cli_exit_code(&self) -> u8 {
        match self {
            Self::InvalidUsage(_) | Self::InvalidEndpoint(_) => exit_code::USAGE,
            Self::Transport { .. }
            | Self::Protocol(_)
            | Self::HttpStatus { .. }
            | Self::ModelNotFound { .. }
            | Self::PromptBudgetExceeded { .. }
            | Self::WaveDb(_) => exit_code::RUNTIME,
            Self::Sim(err) => err.cli_exit_code(),
        }
    }

    /// Closest-match hints when available.
    #[must_use]
    pub fn did_you_mean(&self) -> &[String] {
        match self {
            Self::ModelNotFound { available, .. } => available,
            Self::Sim(err) => err.did_you_mean(),
            Self::WaveDb(svrun_wavedb::WaveDbError::UnknownSignal { did_you_mean, .. }) => {
                did_you_mean
            }
            _ => &[],
        }
    }

    /// Concise, actionable recovery guidance.
    #[must_use]
    pub fn suggested_action(&self) -> &'static str {
        match self {
            Self::InvalidUsage(_) => "Run `svrun-ai --help` to inspect valid subcommands and flags.",
            Self::InvalidEndpoint(_) => {
                "Set `--ollama-url` or `OLLAMA_HOST` to an `http://host:port` endpoint (e.g. `http://localhost:11434`)."
            }
            Self::Transport { .. } => {
                "Ensure Ollama is running (`ollama serve`) and reachable at the configured URL."
            }
            Self::Protocol(_) => {
                "Verify the target endpoint speaks Ollama HTTP/1.1 JSON (`/api/tags`, `/api/chat`, `/api/generate`)."
            }
            Self::HttpStatus { .. } => {
                "Inspect the HTTP status and run `ollama list` to check installed models."
            }
            Self::ModelNotFound { .. } => {
                "Pull the requested model with `ollama pull <model>`, pick an installed tag, or pass `--allow-model-fallback`."
            }
            Self::PromptBudgetExceeded { .. } => {
                "Reduce `--max-tokens` (<= 2000), narrow `--scope`/`--signal`, or shorten the query text."
            }
            Self::Sim(err) => err.suggested_action(),
            Self::WaveDb(_) => {
                "Verify the waveform path, signal names, and query parameters."
            }
        }
    }

    /// Formats this error as a `svrun.error/1` JSON string.
    #[must_use]
    pub fn to_error_json(&self) -> String {
        let val = json!({
            "schema": "svrun.error/1",
            "code": self.code(),
            "exit_code": self.cli_exit_code(),
            "message": self.to_string(),
            "did_you_mean": self.did_you_mean(),
            "suggested_action": self.suggested_action(),
        });
        val.to_string()
    }
}

impl fmt::Display for AiError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidUsage(msg) => write!(f, "invalid usage: {msg}"),
            Self::InvalidEndpoint(msg) => write!(f, "invalid Ollama endpoint: {msg}"),
            Self::Transport { context, source } => write!(f, "{context}: {source}"),
            Self::Protocol(msg) => write!(f, "Ollama HTTP/JSON protocol error: {msg}"),
            Self::HttpStatus {
                status,
                endpoint,
                message,
            } => write!(f, "Ollama HTTP {status} from {endpoint}: {message}"),
            Self::ModelNotFound {
                requested,
                available,
            } => {
                if available.is_empty() {
                    write!(
                        f,
                        "requested model '{requested}' not found (no models installed in Ollama)"
                    )
                } else {
                    write!(
                        f,
                        "requested model '{requested}' not found (available: {})",
                        available.join(", ")
                    )
                }
            }
            Self::PromptBudgetExceeded {
                actual,
                limit,
                detail,
            } => write!(f, "prompt budget exceeded ({actual} > {limit}): {detail}"),
            Self::Sim(err) => write!(f, "{err}"),
            Self::WaveDb(err) => write!(f, "{err}"),
        }
    }
}

impl std::error::Error for AiError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Transport { source, .. } => Some(source),
            Self::Sim(err) => Some(err),
            Self::WaveDb(err) => Some(err),
            _ => None,
        }
    }
}

impl From<SimError> for AiError {
    fn from(err: SimError) -> Self {
        Self::Sim(err)
    }
}

impl From<svrun_wavedb::WaveDbError> for AiError {
    fn from(err: svrun_wavedb::WaveDbError) -> Self {
        Self::WaveDb(err)
    }
}

impl From<std::io::Error> for AiError {
    fn from(err: std::io::Error) -> Self {
        Self::Transport {
            context: "I/O error".to_string(),
            source: err,
        }
    }
}
