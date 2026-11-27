//! `svrun-ai` — Local Ollama companion (Gemma 3 + Qwen) for `svrun` bounded
//! `svrun.evidence/1` Evidence Packets and `UiBridge` workflows.
//!
//! Features:
//! - Pure-`std` HTTP/1.1 client over [`std::net::TcpStream`] + `serde_json` (zero external HTTP/LLM crates).
//! - Task-based routing across [`ModelRole::Fast`] (Gemma 3) and [`ModelRole::Coder`] (Qwen / Gemma 3)
//!   with `/api/tags` discovery and graceful fallback.
//! - Strict prompt boundedness: raw VCD/FST waveforms and full RTL sources are never read into prompts;
//!   only bounded `svrun.evidence/1` packets (`<= 2000` tokens) and capped signal catalogs (`<= 128`) are sent.
//! - Workflows: [`diagnose`], [`nl_query_wavedb`], [`populate_ui_from_nl`], [`triage_divergence`],
//!   and [`cluster_triage_cases`].

#![forbid(unsafe_code)]

pub mod error;
pub mod http;
pub mod ollama;
pub mod prompt;
pub mod router;
pub mod workflows;

pub use error::{AiError, AiResult};
pub use http::{
    extract_json_object, HttpResponse, HttpTimeouts, OllamaEndpoint, DEFAULT_OLLAMA_PORT,
    DEFAULT_OLLAMA_URL, MAX_HTTP_BODY_BYTES, MAX_HTTP_HEADER_BYTES,
};
pub use ollama::{
    ChatMessage, ChatRequest, GenerateRequest, InferenceResponse, InstalledModel, OllamaClient,
};
pub use prompt::{
    verify_citations, BoundedPrompt, CatalogSignalEntry, CitationReport, DesignCatalogSummary,
    DEFAULT_EVIDENCE_TOKENS, MAX_CATALOG_BYTES, MAX_CATALOG_SIGNALS, MAX_EVIDENCE_TOKENS,
    MAX_PROMPT_BYTES, MAX_USER_QUERY_BYTES,
};
pub use router::{ModelRole, ModelRouter, ModelSelection, DEFAULT_CODER_MODEL, DEFAULT_FAST_MODEL};
pub use workflows::{
    cluster_triage_cases, compute_cone_hash_from_nodes, compute_t_div_hash, diagnose,
    diagnose_simulator_with_ui, diagnose_with_ui, load_wavedb, nl_query_wavedb,
    nl_query_wavedb_with_ui, populate_ui_from_nl, triage_divergence, triage_divergence_with_ui,
    AiCompanion, AiConfig, ClusterKey, DiagnoseRequest, DiagnoseResult, DiagnoseSource,
    DivergenceClass, NlQueryRequest, NlQueryResult, PlannedWaveQuery, RegressionClusterBrief,
    SourceSpec, TriageCaseInput, TriageRequest, TriageResult, UiFocusRequest, UiFocusResult,
};
