//! Bounded-evidence AI workflows (`diagnose`, `query`, `ui-focus`, `triage`, clustering).

use std::collections::{BTreeMap, BTreeSet};
use std::path::PathBuf;
use std::time::Duration;

use serde_json::{json, Value};
use svrun::{
    map_wavedb_error, what_if_to_summary, HeadlessUiBridge, Logic4, SimError, SimOptions,
    Simulator, UiBridge, UiCommand, UiState,
};
use svrun_wavedb::{
    closest_matches, diff_traces, DriverConeNode, EvidencePacket, EvidencePayload, TraceMapping,
    WaveDb, WhatIfSummary, WindowQueryOptions,
};

use crate::error::{AiError, AiResult};
use crate::http::{extract_json_object, HttpTimeouts, DEFAULT_OLLAMA_URL};
use crate::ollama::{ChatRequest, OllamaClient};
use crate::prompt::{
    verify_citations, BoundedPrompt, CitationReport, DesignCatalogSummary, DEFAULT_EVIDENCE_TOKENS,
    MAX_CATALOG_SIGNALS, MAX_EVIDENCE_TOKENS,
};
use crate::router::{ModelRole, ModelRouter, ModelSelection};

const DIAGNOSE_SYSTEM_PROMPT: &str = "\
You are a hardware verification engineer analyzing bounded IEEE 1800-2023 SystemVerilog and \
SystemC waveform evidence (`svrun.evidence/1`). Use ONLY facts present in the provided Evidence \
Packets. Do NOT invent file paths, line numbers, signal names, or timestamps. \
Respond with a single JSON object containing exactly: \
{\"root_cause\": string, \"explanation\": string, \"recommended_fix\": string, \
\"confidence\": \"high\"|\"medium\"|\"low\", \"cited_locs\": [string], \"cited_signals\": [string]}.";

const QUERY_PLAN_SYSTEM_PROMPT: &str = "\
You are a deterministic WaveDb query planner. Given a user question and a bounded signal catalog, \
choose exactly one `svrun.evidence/1` seam to execute. Respond with a single JSON object: \
{\"seam\": \"inspect_state\"|\"active_driver_cone\"|\"find_x_origin\"|\"query_wave_window\", \
\"signal\": string|null, \"scope_or_glob\": string|null, \"signals\": [string], \
\"time\": integer|null, \"t_start\": integer|null, \"t_end\": integer|null, \
\"max_depth\": integer|null, \"max_signals\": integer|null, \
\"clock_signal\": string|null, \"stall_min_cycles\": integer|null}.";

const QUERY_ANSWER_SYSTEM_PROMPT: &str = "\
You are a hardware verification assistant. Answer the user's question concisely using ONLY \
the provided `svrun.evidence/1` Evidence Packet. Cite exact `file:line` spans and signal names \
present in the packet. Respond with a single JSON object: \
{\"answer\": string, \"cited_locs\": [string], \"cited_signals\": [string]}.";

const UI_FOCUS_SYSTEM_PROMPT: &str = "\
You are a waveform viewer assistant selecting signals and time window to focus for an engineer. \
Given the user request and bounded signal catalog, respond with a single JSON object: \
{\"seam\": \"active_driver_cone\"|\"find_x_origin\"|\"query_wave_window\"|\"inspect_state\", \
\"signal\": string|null, \"signals\": [string], \"time\": integer|null, \
\"t_start\": integer|null, \"t_end\": integer|null, \"panel\": \"cone\"|\"waveform\"|null, \
\"focus_note\": string|null}.";

const TRIAGE_SYSTEM_PROMPT: &str = "\
You are triaging a SystemC reference vs SystemVerilog RTL trace divergence using a bounded \
`svrun.evidence/1` `diff_traces` packet. Classify the divergence into EXACTLY ONE of: \
`rtl_bug`, `sc_abstraction_latency`, `two_state_x_coercion_leak`, or `delta_cycle_race`. \
Respond with a single JSON object: \
{\"classification\": string, \"summary\": string, \"recommended_action\": string, \
\"cited_locs\": [string], \"cited_signals\": [string]}.";

const CLUSTER_BRIEF_SYSTEM_PROMPT: &str = "\
You are summarizing a regression failure cluster for verification engineers. Write a concise \
(~150-200 word) cited technical brief grounded strictly in the provided `svrun.evidence/1` packet. \
Respond with a single JSON object: \
{\"brief\": string, \"cited_locs\": [string], \"cited_signals\": [string]}.";

/// Runtime configuration for [`AiCompanion`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AiConfig {
    /// Base HTTP URL for local Ollama (precedence: `--ollama-url` > `SVRUN_AI_OLLAMA_URL` > `OLLAMA_HOST` > `http://localhost:11434`).
    pub ollama_url: String,
    /// Optional explicit override for [`ModelRole::Fast`].
    pub fast_model: Option<String>,
    /// Optional explicit override for [`ModelRole::Coder`].
    pub coder_model: Option<String>,
    /// Allow fallback to installed models when an explicit override is missing.
    pub allow_fallback: bool,
    /// Token budget per Evidence Packet (`128..=2000`, default `1800`).
    pub max_tokens: usize,
    /// Socket connect/read/write timeouts.
    pub timeouts: HttpTimeouts,
}

impl Default for AiConfig {
    fn default() -> Self {
        Self {
            ollama_url: DEFAULT_OLLAMA_URL.to_string(),
            fast_model: None,
            coder_model: None,
            allow_fallback: false,
            max_tokens: DEFAULT_EVIDENCE_TOKENS,
            timeouts: HttpTimeouts::default(),
        }
    }
}

impl AiConfig {
    /// Builds [`AiConfig`] from environment variables:
    /// `SVRUN_AI_OLLAMA_URL`, `OLLAMA_HOST`, `SVRUN_AI_FAST_MODEL`,
    /// `SVRUN_AI_CODER_MODEL`, and `SVRUN_AI_TIMEOUT_MS`.
    #[must_use]
    pub fn from_env() -> Self {
        let mut cfg = Self::default();
        if let Some(url) =
            non_empty_env("SVRUN_AI_OLLAMA_URL").or_else(|| non_empty_env("OLLAMA_HOST"))
        {
            cfg.ollama_url = url;
        }
        cfg.fast_model = non_empty_env("SVRUN_AI_FAST_MODEL");
        cfg.coder_model = non_empty_env("SVRUN_AI_CODER_MODEL");
        if let Some(ms_raw) = non_empty_env("SVRUN_AI_TIMEOUT_MS") {
            if let Ok(ms) = ms_raw.parse::<u64>() {
                if ms > 0 {
                    cfg.timeouts.read = Duration::from_millis(ms);
                }
            }
        }
        cfg
    }

    /// Clamps `max_tokens` to the enforced `128..=2000` Evidence Packet ceiling.
    #[must_use]
    pub fn effective_max_tokens(&self) -> usize {
        self.max_tokens.clamp(128, MAX_EVIDENCE_TOKENS)
    }
}

fn non_empty_env(key: &str) -> Option<String> {
    std::env::var(key).ok().and_then(|v| {
        let trimmed = v.trim();
        if trimmed.is_empty() {
            None
        } else {
            Some(trimmed.to_string())
        }
    })
}

/// High-level local Ollama companion binding an [`OllamaClient`], [`ModelRouter`], and [`AiConfig`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AiCompanion {
    client: OllamaClient,
    router: ModelRouter,
    config: AiConfig,
}

impl AiCompanion {
    /// Validates `config` and constructs an [`AiCompanion`].
    pub fn from_config(mut config: AiConfig) -> AiResult<Self> {
        config.max_tokens = config.effective_max_tokens();
        let client = OllamaClient::from_url(&config.ollama_url, config.timeouts)?;
        let router = ModelRouter::new(
            config.fast_model.clone(),
            config.coder_model.clone(),
            config.allow_fallback,
        );
        Ok(Self {
            client,
            router,
            config,
        })
    }

    /// Returns the underlying pure-`std` [`OllamaClient`].
    #[must_use]
    pub const fn client(&self) -> &OllamaClient {
        &self.client
    }

    /// Returns the [`ModelRouter`].
    #[must_use]
    pub const fn router(&self) -> &ModelRouter {
        &self.router
    }

    /// Returns the active [`AiConfig`].
    #[must_use]
    pub const fn config(&self) -> &AiConfig {
        &self.config
    }

    /// Resolves the model tag for `role` against Ollama `/api/tags`.
    pub fn resolve_model(&self, role: ModelRole) -> AiResult<ModelSelection> {
        self.router.resolve(&self.client, role)
    }
}

/// Waveform or SystemVerilog simulation input specification.
#[derive(Clone, Debug)]
pub enum SourceSpec {
    /// Load a VCD waveform file.
    Vcd(PathBuf),
    /// Load an FST waveform file (requires `--features fst`).
    Fst(PathBuf),
    /// Compile and run live SystemVerilog inputs with attribution + trace index enabled.
    Sv(Box<SimOptions>),
}

/// Loads a [`WaveDb`] from a [`SourceSpec`].
pub fn load_wavedb(spec: &SourceSpec) -> AiResult<WaveDb> {
    match spec {
        SourceSpec::Vcd(path) => WaveDb::from_vcd_file(path).map_err(AiError::WaveDb),
        SourceSpec::Fst(path) => load_fst_wavedb(path),
        SourceSpec::Sv(opts) => {
            let mut run_opts = (**opts).clone();
            run_opts.record_trace_index = true;
            run_opts.record_attribution = true;
            let mut sim = Simulator::from_options(&run_opts)?;
            let _ = sim.run(run_opts.max_time)?;
            Ok(sim.wavedb())
        }
    }
}

fn load_fst_wavedb(path: &PathBuf) -> AiResult<WaveDb> {
    #[cfg(feature = "fst")]
    {
        WaveDb::from_fst_file(path).map_err(AiError::WaveDb)
    }
    #[cfg(not(feature = "fst"))]
    {
        let _ = path;
        Err(AiError::InvalidUsage(
            "FST waveform input (`--fst`) requires building svrun-ai with `--features fst`"
                .to_string(),
        ))
    }
}

/// Deterministic regression clustering key `(causal_cone_hash, t_div_hash)`.
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ClusterKey {
    /// FNV-1a 64-bit hash over the causal cone (`"0x0000000000000000"` if empty).
    pub causal_cone_hash: String,
    /// FNV-1a 64-bit hash over `T_div` and sorted diverging port pairs (`"0x0000000000000000"` if equivalent).
    pub t_div_hash: String,
    /// Combined key `"<causal_cone_hash>:<t_div_hash>"`.
    pub cluster_key: String,
}

impl ClusterKey {
    /// Computes a [`ClusterKey`] from `cone_hash`, optional `t_div`, and divergence port tuples.
    #[must_use]
    pub fn from_parts(
        causal_cone_hash: String,
        t_div: Option<u64>,
        divergences: &[(String, String, bool)],
    ) -> Self {
        let t_div_hash = compute_t_div_hash(t_div, divergences);
        let cluster_key = format!("{causal_cone_hash}:{t_div_hash}");
        Self {
            causal_cone_hash,
            t_div_hash,
            cluster_key,
        }
    }

    /// Serializes to JSON.
    #[must_use]
    pub fn to_json_value(&self) -> Value {
        json!({
            "causal_cone_hash": self.causal_cone_hash,
            "t_div_hash": self.t_div_hash,
            "cluster_key": self.cluster_key,
        })
    }
}

/// Computes FNV-1a 64-bit hash matching `svrun-wavedb`'s `cone_hash` convention.
#[must_use]
pub fn compute_cone_hash_from_nodes(chain: &[DriverConeNode]) -> String {
    if chain.is_empty() {
        return "0x0000000000000000".to_string();
    }
    let mut hash: u64 = 0xcbf2_9ce4_8422_2325;
    let fnv_prime: u64 = 0x0100_0000_01b3;
    for node in chain {
        for b in node.path.as_bytes() {
            hash ^= u64::from(*b);
            hash = hash.wrapping_mul(fnv_prime);
        }
        hash ^= 0xff;
        hash = hash.wrapping_mul(fnv_prime);
        if let Some(loc) = &node.loc {
            for b in loc.as_bytes() {
                hash ^= u64::from(*b);
                hash = hash.wrapping_mul(fnv_prime);
            }
        }
        if let Some(proc_name) = &node.process {
            for b in proc_name.as_bytes() {
                hash ^= u64::from(*b);
                hash = hash.wrapping_mul(fnv_prime);
            }
        }
    }
    format!("0x{hash:016x}")
}

/// Computes deterministic FNV-1a 64-bit hash over `T_div` and sorted `(ref, dut, x_guard)` entries.
#[must_use]
pub fn compute_t_div_hash(t_div: Option<u64>, divergences: &[(String, String, bool)]) -> String {
    let Some(td) = t_div else {
        return "0x0000000000000000".to_string();
    };
    let mut sorted = divergences.to_vec();
    sorted.sort();
    let mut hash: u64 = 0xcbf2_9ce4_8422_2325;
    let fnv_prime: u64 = 0x0100_0000_01b3;
    for b in td.to_le_bytes() {
        hash ^= u64::from(b);
        hash = hash.wrapping_mul(fnv_prime);
    }
    for (ref_sig, dut_sig, x_guard) in &sorted {
        hash ^= 0xfe;
        hash = hash.wrapping_mul(fnv_prime);
        for b in ref_sig.as_bytes() {
            hash ^= u64::from(*b);
            hash = hash.wrapping_mul(fnv_prime);
        }
        hash ^= 0xfd;
        hash = hash.wrapping_mul(fnv_prime);
        for b in dut_sig.as_bytes() {
            hash ^= u64::from(*b);
            hash = hash.wrapping_mul(fnv_prime);
        }
        hash ^= u64::from(*x_guard);
        hash = hash.wrapping_mul(fnv_prime);
    }
    format!("0x{hash:016x}")
}

/// Input source for [`diagnose`].
#[derive(Clone, Debug)]
pub enum DiagnoseSource<'a> {
    /// Pre-loaded [`WaveDb`] snapshot.
    WaveDb(&'a WaveDb),
    /// Waveform or SystemVerilog specification loaded on demand.
    Spec(SourceSpec),
}

/// Request parameters for [`diagnose`].
#[derive(Clone, Debug)]
pub struct DiagnoseRequest<'a> {
    /// Input trace or SystemVerilog source.
    pub source: DiagnoseSource<'a>,
    /// Optional target hierarchical signal path (auto-detected if `None`).
    pub signal: Option<String>,
    /// Optional target timestamp in ticks (defaults to `db.end_time()`).
    pub time: Option<u64>,
    /// Maximum driver cone traversal depth (default `8`).
    pub max_depth: usize,
    /// Optional counterfactual `SIG=LIT` forces (live SystemVerilog only).
    pub what_if: Vec<(String, String)>,
    /// Counterfactual simulation ticks (default `10`).
    pub what_if_ticks: u64,
    /// Whether `--max-time` was explicitly supplied on CLI.
    pub max_time_explicit: bool,
}

impl<'a> DiagnoseRequest<'a> {
    /// Creates a [`DiagnoseRequest`] with default depth (`8`) and `what_if_ticks` (`10`).
    #[must_use]
    pub fn new(source: DiagnoseSource<'a>) -> Self {
        Self {
            source,
            signal: None,
            time: None,
            max_depth: 8,
            what_if: Vec::new(),
            what_if_ticks: 10,
            max_time_explicit: false,
        }
    }
}

/// Structured output of [`diagnose`] (`schema: svrun.ai_diagnose/1`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DiagnoseResult {
    /// Selected Ollama model tag.
    pub model: String,
    /// True if model router used a fallback tag.
    pub fallback_used: bool,
    /// Target hierarchical signal diagnosed.
    pub target: String,
    /// Diagnosed timestamp in ticks.
    pub time: u64,
    /// Concise root-cause headline.
    pub root_cause: String,
    /// Cited technical explanation.
    pub explanation: String,
    /// Actionable RTL/testbench fix recommendation.
    pub recommended_fix: String,
    /// Confidence label (`"high"`, `"medium"`, `"low"`).
    pub confidence: String,
    /// True when counterfactual `--what-if` ran and verified signal changes.
    pub what_if_verified: bool,
    /// Grounded vs unverified citation report.
    pub citations: CitationReport,
    /// Deterministic regression cluster key.
    pub cluster: ClusterKey,
    /// Bounded `svrun.evidence/1` packets supplied to the model.
    pub evidence_packets: Vec<EvidencePacket>,
    /// Resulting synchronized [`UiState`] (`svrun.ui_state/1`).
    pub ui_state: UiState,
    /// Total bytes sent to the model (`system + user`).
    pub prompt_bytes: usize,
    /// Deterministic prompt token estimate (`prompt_bytes.div_ceil(4)`).
    pub prompt_tokens_est: usize,
}

impl DiagnoseResult {
    /// Serializes this result as `svrun.ai_diagnose/1` JSON.
    #[must_use]
    pub fn to_json(&self) -> String {
        let packets: Vec<Value> = self
            .evidence_packets
            .iter()
            .map(EvidencePacket::to_json_value)
            .collect();
        let ui_val: Value = serde_json::from_str(&self.ui_state.to_json()).unwrap_or(Value::Null);
        let root = json!({
            "schema": "svrun.ai_diagnose/1",
            "model": self.model,
            "fallback_used": self.fallback_used,
            "target": self.target,
            "time": self.time,
            "root_cause": self.root_cause,
            "explanation": self.explanation,
            "recommended_fix": self.recommended_fix,
            "confidence": self.confidence,
            "what_if_verified": self.what_if_verified,
            "citations": {
                "verified": self.citations.verified,
                "unverified": self.citations.unverified,
            },
            "cluster": self.cluster.to_json_value(),
            "evidence_packets": packets,
            "ui_state": ui_val,
            "prompt_bytes": self.prompt_bytes,
            "prompt_tokens_est": self.prompt_tokens_est,
        });
        root.to_string()
    }
}

/// Runs AI-assisted cited root-cause diagnosis over bounded `svrun.evidence/1` packets.
pub fn diagnose(companion: &AiCompanion, req: &DiagnoseRequest<'_>) -> AiResult<DiagnoseResult> {
    let mut bridge = HeadlessUiBridge::new(None);
    diagnose_with_ui(companion, req, &mut bridge)
}

/// Runs [`diagnose`] and populates a caller-supplied [`UiBridge`].
pub fn diagnose_with_ui(
    companion: &AiCompanion,
    req: &DiagnoseRequest<'_>,
    ui: &mut dyn UiBridge,
) -> AiResult<DiagnoseResult> {
    match &req.source {
        DiagnoseSource::WaveDb(db) => {
            if !req.what_if.is_empty() {
                return Err(AiError::InvalidUsage(
                    "`--what-if` requires live SystemVerilog input files".to_string(),
                ));
            }
            diagnose_wavedb_with_summary(
                companion,
                db,
                req.signal.as_deref(),
                req.time,
                req.max_depth,
                None,
                ui,
            )
        }
        DiagnoseSource::Spec(SourceSpec::Vcd(path)) => {
            if !req.what_if.is_empty() {
                return Err(AiError::InvalidUsage(
                    "`--what-if` requires live SystemVerilog input files".to_string(),
                ));
            }
            let db = WaveDb::from_vcd_file(path)?;
            diagnose_wavedb_with_summary(
                companion,
                &db,
                req.signal.as_deref(),
                req.time,
                req.max_depth,
                None,
                ui,
            )
        }
        DiagnoseSource::Spec(SourceSpec::Fst(path)) => {
            if !req.what_if.is_empty() {
                return Err(AiError::InvalidUsage(
                    "`--what-if` requires live SystemVerilog input files".to_string(),
                ));
            }
            let db = load_fst_wavedb(path)?;
            diagnose_wavedb_with_summary(
                companion,
                &db,
                req.signal.as_deref(),
                req.time,
                req.max_depth,
                None,
                ui,
            )
        }
        DiagnoseSource::Spec(SourceSpec::Sv(opts)) => {
            let mut run_opts = (**opts).clone();
            run_opts.record_trace_index = true;
            run_opts.record_attribution = true;
            let mut sim = Simulator::from_options(&run_opts)?;
            let horizon = if req.max_time_explicit || req.time.is_none() {
                run_opts.max_time
            } else {
                req.time.unwrap_or(run_opts.max_time)
            };
            let _ = sim.run(horizon)?;
            diagnose_simulator_with_ui(
                companion,
                &mut sim,
                req.signal.as_deref(),
                req.time,
                req.max_depth,
                &req.what_if,
                req.what_if_ticks,
                ui,
            )
        }
    }
}

/// Runs diagnosis directly against an active [`Simulator`] (including optional `--what-if` probes).
#[allow(clippy::too_many_arguments)]
pub fn diagnose_simulator_with_ui(
    companion: &AiCompanion,
    sim: &mut Simulator,
    signal: Option<&str>,
    time: Option<u64>,
    max_depth: usize,
    what_if: &[(String, String)],
    what_if_ticks: u64,
    ui: &mut dyn UiBridge,
) -> AiResult<DiagnoseResult> {
    let summary = if what_if.is_empty() {
        None
    } else {
        let mut forces = Vec::with_capacity(what_if.len());
        for (path, lit) in what_if {
            let sig = svrun::DebugSession::resolve_signal(sim, path)?;
            let val = Logic4::parse_sv_literal(lit).ok_or_else(|| {
                SimError::InvalidOption(format!("invalid SystemVerilog literal '{lit}'"))
            })?;
            forces.push((sig, val));
        }
        let report = sim.what_if(&forces, what_if_ticks)?;
        Some(what_if_to_summary(&report))
    };
    let db = sim.wavedb();
    diagnose_wavedb_with_summary(
        companion,
        &db,
        signal,
        time,
        max_depth,
        summary.as_ref(),
        ui,
    )
}

fn diagnose_wavedb_with_summary(
    companion: &AiCompanion,
    db: &WaveDb,
    signal: Option<&str>,
    time: Option<u64>,
    max_depth: usize,
    what_if_summary: Option<&WhatIfSummary>,
    ui: &mut dyn UiBridge,
) -> AiResult<DiagnoseResult> {
    let query_time = time.unwrap_or_else(|| db.end_time());
    let target = pick_diagnose_target(db, signal, query_time)?;
    let budget = companion.config.effective_max_tokens();

    let mut packets = Vec::new();
    let target_has_xz = db
        .signal_id(&target)
        .and_then(|id| db.value_at(id, query_time))
        .is_some_and(|v| v.has_x() || v.has_z());

    // Keep combined JSON well within MAX_PROMPT_BYTES when two packets are included.
    let per_packet_budget = if target_has_xz {
        budget.min(1600)
    } else {
        budget
    };

    let mut x_origin_packet = None;
    if target_has_xz {
        let xo = db.find_x_origin_with_budget(&target, query_time, per_packet_budget);
        x_origin_packet = Some(xo.clone());
        packets.push(xo);
    }

    let cone_pkt = db.active_driver_cone_with_budget(
        &target,
        query_time,
        max_depth.max(1),
        what_if_summary,
        per_packet_budget,
    );
    let (cone_hash, cone_signals) = match &cone_pkt.payload {
        EvidencePayload::ActiveDriverCone(p) => (
            p.cone_hash.clone(),
            p.chain.iter().map(|n| n.path.clone()).collect::<Vec<_>>(),
        ),
        _ => ("0x0000000000000000".to_string(), Vec::new()),
    };
    packets.push(cone_pkt.clone());

    let primary_for_ui = x_origin_packet.as_ref().unwrap_or(&cone_pkt);
    let mut ui_state = svrun::sync_ui_from_evidence(ui, primary_for_ui);
    if !cone_signals.is_empty() {
        let mut combined = ui_state.watched_signals.clone();
        for s in &cone_signals {
            if !combined.contains(s) && combined.len() < 20 {
                combined.push(s.clone());
            }
        }
        ui_state = ui.apply(UiCommand::SetWatchedSignals(combined));
        if ui_state.highlighted_cone.is_empty() {
            ui_state = ui.apply(UiCommand::HighlightCone(cone_signals));
        }
    }

    let prompt = BoundedPrompt::build(
        DIAGNOSE_SYSTEM_PROMPT,
        None,
        &packets,
        None,
        companion.config.effective_max_tokens(),
    )?;
    let prompt_bytes = prompt.prompt_bytes;
    let prompt_tokens_est = prompt.prompt_tokens_est;

    let selection = companion.resolve_model(ModelRole::Coder)?;
    let resp = companion.client.chat(&ChatRequest::json_deterministic(
        &selection.resolved,
        prompt.into_messages(),
    ))?;
    let parsed = extract_json_object(&resp.content)?;

    let root_cause = json_str(&parsed, "root_cause")
        .unwrap_or_else(|| format!("Root cause analysis for {target} at t={query_time}"));
    let explanation = json_str(&parsed, "explanation").unwrap_or_else(|| root_cause.clone());
    let recommended_fix = json_str(&parsed, "recommended_fix").unwrap_or_else(|| {
        "Inspect the cited driver and guard uninitialized/unknown inputs.".to_string()
    });
    let confidence = match json_str(&parsed, "confidence")
        .unwrap_or_else(|| "medium".to_string())
        .to_ascii_lowercase()
        .as_str()
    {
        "high" => "high".to_string(),
        "low" => "low".to_string(),
        _ => "medium".to_string(),
    };

    let cited_locs = json_str_list(&parsed, "cited_locs");
    let cited_signals = json_str_list(&parsed, "cited_signals");
    let citations = verify_citations(
        &packets,
        &cited_locs,
        &cited_signals,
        &[&root_cause, &explanation, &recommended_fix],
    );

    let what_if_verified =
        what_if_summary.is_some_and(|w| w.under_ai && !w.changed_signals.is_empty());
    let cluster = ClusterKey::from_parts(cone_hash, Some(query_time), &[]);

    Ok(DiagnoseResult {
        model: selection.resolved,
        fallback_used: selection.fallback_used,
        target,
        time: query_time,
        root_cause,
        explanation,
        recommended_fix,
        confidence,
        what_if_verified,
        citations,
        cluster,
        evidence_packets: packets,
        ui_state,
        prompt_bytes,
        prompt_tokens_est,
    })
}

fn pick_diagnose_target(db: &WaveDb, explicit: Option<&str>, time: u64) -> AiResult<String> {
    if let Some(sig) = explicit {
        let trimmed = sig.trim();
        if let Some(id) = db.signal_id(trimmed) {
            if let Some(meta) = db.signal_meta(id) {
                return Ok(meta.full_path.clone());
            }
        }
        let candidates: Vec<&str> = db.by_path().keys().map(String::as_str).collect();
        return Err(AiError::WaveDb(svrun_wavedb::WaveDbError::UnknownSignal {
            query: trimmed.to_string(),
            did_you_mean: closest_matches(trimmed, candidates, 4),
        }));
    }

    // Auto-select first signal carrying X/Z at `time`.
    for (path, &id) in db.by_path() {
        if db
            .value_at(id, time)
            .is_some_and(|v| v.has_x() || v.has_z())
        {
            return Ok(path.clone());
        }
    }
    // Otherwise pick first non-clock signal with samples.
    for (path, &id) in db.by_path() {
        if !path.to_ascii_lowercase().ends_with("clk") && !db.samples(id).is_empty() {
            return Ok(path.clone());
        }
    }
    db.by_path()
        .keys()
        .next()
        .cloned()
        .ok_or_else(|| AiError::InvalidUsage("waveform database contains zero signals".to_string()))
}

/// Request parameters for [`nl_query_wavedb`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NlQueryRequest {
    /// Natural-language question about the simulation / waveform.
    pub question: String,
    /// Maximum signals returned in `inspect_state` / `query_wave_window` (default `32`).
    pub max_signals: usize,
    /// Synchronize [`HeadlessUiBridge`] from the executed Evidence Packet (default `true`).
    pub sync_ui: bool,
}

impl NlQueryRequest {
    /// Creates a new [`NlQueryRequest`] with default limits.
    #[must_use]
    pub fn new(question: impl Into<String>) -> Self {
        Self {
            question: question.into(),
            max_signals: 32,
            sync_ui: true,
        }
    }
}

/// Planned seam and parameters chosen by stage-1 NL-to-`WaveDb` planning.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PlannedWaveQuery {
    /// Selected seam (`"inspect_state"`, `"active_driver_cone"`, `"find_x_origin"`, `"query_wave_window"`).
    pub seam: String,
    /// Target signal (for cone / x-origin), if applicable.
    pub signal: Option<String>,
    /// Scope or glob (for `inspect_state`), if applicable.
    pub scope_or_glob: Option<String>,
    /// Target signals (for wave-window), if applicable.
    pub signals: Vec<String>,
    /// Point-in-time query timestamp, if applicable.
    pub time: Option<u64>,
    /// Window start timestamp, if applicable.
    pub t_start: Option<u64>,
    /// Window end timestamp, if applicable.
    pub t_end: Option<u64>,
}

impl PlannedWaveQuery {
    /// Serializes to JSON.
    #[must_use]
    pub fn to_json_value(&self) -> Value {
        json!({
            "seam": self.seam,
            "signal": self.signal,
            "scope_or_glob": self.scope_or_glob,
            "signals": self.signals,
            "time": self.time,
            "t_start": self.t_start,
            "t_end": self.t_end,
        })
    }
}

/// Structured output of [`nl_query_wavedb`] (`schema: svrun.ai_query/1`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NlQueryResult {
    /// Selected Ollama model tag.
    pub model: String,
    /// True if model router used a fallback tag.
    pub fallback_used: bool,
    /// Original natural-language question.
    pub question: String,
    /// Executed deterministic `WaveDb` query plan.
    pub plan: PlannedWaveQuery,
    /// Cited natural-language answer grounded in `evidence_packets`.
    pub answer: String,
    /// Grounded vs unverified citation report.
    pub citations: CitationReport,
    /// Executed `svrun.evidence/1` packet(s).
    pub evidence_packets: Vec<EvidencePacket>,
    /// Synchronized [`UiState`] (`svrun.ui_state/1`).
    pub ui_state: UiState,
    /// Total prompt bytes across planning and answering stages.
    pub prompt_bytes: usize,
    /// Total deterministic token estimate (`prompt_bytes.div_ceil(4)`).
    pub prompt_tokens_est: usize,
}

impl NlQueryResult {
    /// Serializes this result as `svrun.ai_query/1` JSON.
    #[must_use]
    pub fn to_json(&self) -> String {
        let packets: Vec<Value> = self
            .evidence_packets
            .iter()
            .map(EvidencePacket::to_json_value)
            .collect();
        let ui_val: Value = serde_json::from_str(&self.ui_state.to_json()).unwrap_or(Value::Null);
        let root = json!({
            "schema": "svrun.ai_query/1",
            "model": self.model,
            "fallback_used": self.fallback_used,
            "question": self.question,
            "plan": self.plan.to_json_value(),
            "answer": self.answer,
            "citations": {
                "verified": self.citations.verified,
                "unverified": self.citations.unverified,
            },
            "evidence_packets": packets,
            "ui_state": ui_val,
            "prompt_bytes": self.prompt_bytes,
            "prompt_tokens_est": self.prompt_tokens_est,
        });
        root.to_string()
    }
}

/// Executes natural-language querying against a [`WaveDb`] using bounded catalog planning
/// and deterministic `svrun.evidence/1` seam execution.
pub fn nl_query_wavedb(
    companion: &AiCompanion,
    db: &WaveDb,
    req: &NlQueryRequest,
) -> AiResult<NlQueryResult> {
    let mut bridge = HeadlessUiBridge::new(None);
    nl_query_wavedb_with_ui(companion, db, &mut bridge, req)
}

/// Same as [`nl_query_wavedb`], syncing a caller-supplied [`UiBridge`].
pub fn nl_query_wavedb_with_ui(
    companion: &AiCompanion,
    db: &WaveDb,
    ui: &mut dyn UiBridge,
    req: &NlQueryRequest,
) -> AiResult<NlQueryResult> {
    if db.signal_count() == 0 {
        return Err(AiError::InvalidUsage(
            "waveform database contains zero signals".to_string(),
        ));
    }

    let catalog = DesignCatalogSummary::from_wavedb(db, MAX_CATALOG_SIGNALS);
    let budget = companion.config.effective_max_tokens();
    let plan_prompt = BoundedPrompt::build(
        QUERY_PLAN_SYSTEM_PROMPT,
        Some(&req.question),
        &[],
        Some(&catalog),
        budget,
    )?;
    let mut total_prompt_bytes = plan_prompt.prompt_bytes;

    let selection = companion.resolve_model(ModelRole::Fast)?;
    let plan_resp = companion.client.chat(&ChatRequest::json_deterministic(
        &selection.resolved,
        plan_prompt.into_messages(),
    ))?;
    let plan_json = extract_json_object(&plan_resp.content)?;

    let (plan, packet) = execute_planned_seam(db, &plan_json, req.max_signals, budget);
    let ui_state = if req.sync_ui {
        svrun::sync_ui_from_evidence(ui, &packet)
    } else {
        ui.snapshot()
    };

    let packets = vec![packet];
    let answer_prompt = BoundedPrompt::build(
        QUERY_ANSWER_SYSTEM_PROMPT,
        Some(&req.question),
        &packets,
        None,
        budget,
    )?;
    total_prompt_bytes = total_prompt_bytes.saturating_add(answer_prompt.prompt_bytes);

    let answer_resp = companion.client.chat(&ChatRequest::json_deterministic(
        &selection.resolved,
        answer_prompt.into_messages(),
    ))?;
    let answer_json = extract_json_object(&answer_resp.content)?;

    let answer = json_str(&answer_json, "answer")
        .unwrap_or_else(|| format!("Executed `{}` seam on waveform database.", plan.seam));
    let cited_locs = json_str_list(&answer_json, "cited_locs");
    let cited_signals = json_str_list(&answer_json, "cited_signals");
    let citations = verify_citations(&packets, &cited_locs, &cited_signals, &[&answer]);

    Ok(NlQueryResult {
        model: selection.resolved,
        fallback_used: selection.fallback_used,
        question: req.question.clone(),
        plan,
        answer,
        citations,
        evidence_packets: packets,
        ui_state,
        prompt_bytes: total_prompt_bytes,
        prompt_tokens_est: total_prompt_bytes.div_ceil(4),
    })
}

fn execute_planned_seam(
    db: &WaveDb,
    plan_json: &Value,
    default_max_signals: usize,
    budget: usize,
) -> (PlannedWaveQuery, EvidencePacket) {
    let raw_seam = json_str(plan_json, "seam").unwrap_or_else(|| "inspect_state".to_string());
    let seam = match raw_seam.as_str() {
        "inspect_state" | "active_driver_cone" | "find_x_origin" | "query_wave_window" => raw_seam,
        _ => "inspect_state".to_string(),
    };
    let end_time = db.end_time();
    let time = plan_json
        .get("time")
        .and_then(Value::as_u64)
        .map_or(end_time, |t| t.min(end_time));

    match seam.as_str() {
        "active_driver_cone" => {
            let target =
                resolve_signal_from_plan(db, json_str(plan_json, "signal").as_deref(), time);
            let max_depth = plan_json
                .get("max_depth")
                .and_then(Value::as_u64)
                .map_or(8, |d| (d as usize).clamp(1, 16));
            let pkt = db.active_driver_cone_with_budget(&target, time, max_depth, None, budget);
            let plan = PlannedWaveQuery {
                seam,
                signal: Some(target),
                scope_or_glob: None,
                signals: Vec::new(),
                time: Some(time),
                t_start: None,
                t_end: None,
            };
            (plan, pkt)
        }
        "find_x_origin" => {
            let target =
                resolve_signal_from_plan(db, json_str(plan_json, "signal").as_deref(), time);
            let pkt = db.find_x_origin_with_budget(&target, time, budget);
            let plan = PlannedWaveQuery {
                seam,
                signal: Some(target),
                scope_or_glob: None,
                signals: Vec::new(),
                time: Some(time),
                t_start: None,
                t_end: None,
            };
            (plan, pkt)
        }
        "query_wave_window" => {
            let t_start = plan_json
                .get("t_start")
                .and_then(Value::as_u64)
                .unwrap_or(0)
                .min(end_time);
            let t_end = plan_json
                .get("t_end")
                .and_then(Value::as_u64)
                .map_or(end_time, |t| t.min(end_time))
                .max(t_start);
            let mut signals: Vec<String> = json_str_list(plan_json, "signals")
                .into_iter()
                .filter_map(|s| resolve_existing_signal(db, &s))
                .collect();
            if signals.is_empty() {
                if let Some(sig) =
                    json_str(plan_json, "signal").and_then(|s| resolve_existing_signal(db, &s))
                {
                    signals.push(sig);
                }
            }
            if signals.is_empty() {
                signals = db.by_path().keys().take(16).cloned().collect();
            }
            let max_sigs = plan_json
                .get("max_signals")
                .and_then(Value::as_u64)
                .map_or(default_max_signals, |n| (n as usize).clamp(1, 64));
            let clock_signal =
                json_str(plan_json, "clock_signal").and_then(|c| resolve_existing_signal(db, &c));
            let stall_min_cycles = plan_json
                .get("stall_min_cycles")
                .and_then(Value::as_u64)
                .unwrap_or(4);
            let opts = WindowQueryOptions {
                max_tokens: budget,
                max_signals: max_sigs,
                clock_signal,
                stall_min_cycles,
                ..WindowQueryOptions::default()
            };
            let pkt = db.query_wave_window(&signals, t_start, t_end, &opts);
            let plan = PlannedWaveQuery {
                seam,
                signal: None,
                scope_or_glob: None,
                signals,
                time: None,
                t_start: Some(t_start),
                t_end: Some(t_end),
            };
            (plan, pkt)
        }
        _ => {
            let scope_or_glob = json_str(plan_json, "scope_or_glob").unwrap_or_default();
            let max_sigs = plan_json
                .get("max_signals")
                .and_then(Value::as_u64)
                .map_or(default_max_signals, |n| (n as usize).clamp(1, 64));
            let pkt = db.inspect_state_with_budget(&scope_or_glob, time, max_sigs, budget);
            let plan = PlannedWaveQuery {
                seam: "inspect_state".to_string(),
                signal: None,
                scope_or_glob: Some(scope_or_glob),
                signals: Vec::new(),
                time: Some(time),
                t_start: None,
                t_end: None,
            };
            (plan, pkt)
        }
    }
}

fn resolve_existing_signal(db: &WaveDb, candidate: &str) -> Option<String> {
    let trimmed = candidate.trim();
    if trimmed.is_empty() {
        return None;
    }
    if let Some(id) = db.signal_id(trimmed) {
        return db.signal_meta(id).map(|m| m.full_path.clone());
    }
    let suffix = format!(".{trimmed}");
    if let Some(found) = db.by_path().keys().find(|p| p.ends_with(&suffix)) {
        return Some(found.clone());
    }
    let candidates: Vec<&str> = db.by_path().keys().map(String::as_str).collect();
    closest_matches(trimmed, candidates, 1).into_iter().next()
}

fn resolve_signal_from_plan(db: &WaveDb, candidate: Option<&str>, time: u64) -> String {
    if let Some(cand) = candidate {
        if let Some(resolved) = resolve_existing_signal(db, cand) {
            return resolved;
        }
    }
    pick_diagnose_target(db, None, time).unwrap_or_default()
}

/// Request parameters for [`populate_ui_from_nl`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UiFocusRequest {
    /// Natural-language focus instruction (optional when `--signal` is passed).
    pub question: Option<String>,
    /// Optional explicit signal path override.
    pub signal: Option<String>,
    /// Optional explicit focus timestamp override.
    pub time: Option<u64>,
    /// Optional explicit viewport start override.
    pub t_start: Option<u64>,
    /// Optional explicit viewport end override.
    pub t_end: Option<u64>,
    /// Maximum watched signals to populate (clamped to `1..=20`, default `16`).
    pub max_signals: usize,
}

impl Default for UiFocusRequest {
    fn default() -> Self {
        Self {
            question: None,
            signal: None,
            time: None,
            t_start: None,
            t_end: None,
            max_signals: 16,
        }
    }
}

/// Structured output of [`populate_ui_from_nl`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UiFocusResult {
    /// Selected Ollama model tag.
    pub model: String,
    /// True if model router used a fallback tag.
    pub fallback_used: bool,
    /// Executed focus plan.
    pub plan: PlannedWaveQuery,
    /// Grounding `svrun.evidence/1` packets.
    pub evidence_packets: Vec<EvidencePacket>,
    /// Updated [`UiState`] (`svrun.ui_state/1`).
    pub ui_state: UiState,
    /// Total prompt bytes sent to the model.
    pub prompt_bytes: usize,
    /// Deterministic prompt token estimate.
    pub prompt_tokens_est: usize,
}

/// Auto-populates causal waveforms (`<= 20` signals), `[t_start, t_end]` zoom, `C1`/`C2` cursors,
/// cone highlight, and annotations into a [`UiBridge`] from a natural-language focus request.
pub fn populate_ui_from_nl(
    companion: &AiCompanion,
    db: &WaveDb,
    ui: &mut dyn UiBridge,
    req: &UiFocusRequest,
) -> AiResult<UiFocusResult> {
    if db.signal_count() == 0 {
        return Err(AiError::InvalidUsage(
            "waveform database contains zero signals".to_string(),
        ));
    }
    let max_watched = req.max_signals.clamp(1, 20);
    let budget = companion.config.effective_max_tokens();
    let catalog = DesignCatalogSummary::from_wavedb(db, MAX_CATALOG_SIGNALS);
    let question_text = req.question.as_deref().unwrap_or(
        "Select the causal signal cone and interesting time window to focus in the waveform UI.",
    );

    let prompt = BoundedPrompt::build(
        UI_FOCUS_SYSTEM_PROMPT,
        Some(question_text),
        &[],
        Some(&catalog),
        budget,
    )?;
    let prompt_bytes = prompt.prompt_bytes;
    let prompt_tokens_est = prompt.prompt_tokens_est;

    let selection = companion.resolve_model(ModelRole::Fast)?;
    let resp = companion.client.chat(&ChatRequest::json_deterministic(
        &selection.resolved,
        prompt.into_messages(),
    ))?;
    let plan_json = extract_json_object(&resp.content)?;

    // Merge caller explicit overrides with LLM focus plan.
    let mut merged = plan_json.clone();
    if let Some(obj) = merged.as_object_mut() {
        if let Some(sig) = &req.signal {
            obj.insert("signal".to_string(), Value::String(sig.clone()));
            if obj.get("seam").and_then(Value::as_str).is_none() {
                obj.insert(
                    "seam".to_string(),
                    Value::String("active_driver_cone".to_string()),
                );
            }
        }
        if let Some(t) = req.time {
            obj.insert("time".to_string(), Value::Number(t.into()));
        }
        if let Some(ts) = req.t_start {
            obj.insert("t_start".to_string(), Value::Number(ts.into()));
        }
        if let Some(te) = req.t_end {
            obj.insert("t_end".to_string(), Value::Number(te.into()));
        }
    }

    let (plan, primary_pkt) = execute_planned_seam(db, &merged, max_watched, budget);
    let mut packets = vec![primary_pkt.clone()];

    let mut ui_state = svrun::sync_ui_from_evidence(ui, &primary_pkt);

    // If primary was active_driver_cone on an X/Z signal, also capture find_x_origin for C1/C2 + annotation.
    if let EvidencePayload::ActiveDriverCone(cone_p) = &primary_pkt.payload {
        if let Some(id) = db.signal_id(&cone_p.target) {
            if db
                .value_at(id, cone_p.query_time)
                .is_some_and(|v| v.has_x() || v.has_z())
            {
                let xo = db.find_x_origin_with_budget(&cone_p.target, cone_p.query_time, budget);
                ui_state = svrun::sync_ui_from_evidence(ui, &xo);
                packets.push(xo);
            }
        }
    }

    // Build deterministic watched signal list capped at `<= max_watched` (<= 20).
    let mut watched = Vec::new();
    for s in &ui_state.watched_signals {
        if !watched.contains(s) && watched.len() < max_watched {
            watched.push(s.clone());
        }
    }
    for s in &ui_state.highlighted_cone {
        if !watched.contains(s) && watched.len() < max_watched {
            watched.push(s.clone());
        }
    }
    for s in json_str_list(&plan_json, "signals") {
        if let Some(resolved) = resolve_existing_signal(db, &s) {
            if !watched.contains(&resolved) && watched.len() < max_watched {
                watched.push(resolved);
            }
        }
    }
    if watched.is_empty() {
        for p in db.by_path().keys().take(max_watched) {
            watched.push(p.clone());
        }
    }
    ui_state = ui.apply(UiCommand::SetWatchedSignals(watched));

    if let Some(panel) = json_str(&plan_json, "panel") {
        if matches!(
            panel.as_str(),
            "cone" | "waveform" | "hierarchy" | "console"
        ) {
            ui_state = ui.apply(UiCommand::SetPanel(panel));
        }
    }

    if req.t_start.is_some() || req.t_end.is_some() {
        let t_start = req.t_start.unwrap_or(ui_state.viewport.t_start);
        let t_end = req.t_end.unwrap_or(ui_state.viewport.t_end).max(t_start);
        let c1 = ui_state
            .viewport
            .cursor_primary
            .or(req.time)
            .or(Some(t_start));
        let c2 = ui_state.viewport.cursor_secondary.or(Some(t_end));
        ui_state = ui.apply(UiCommand::FocusTime {
            t_start,
            t_end,
            cursor_primary: c1,
            cursor_secondary: c2,
        });
    }

    if let Some(note) = json_str(&plan_json, "focus_note") {
        if !note.trim().is_empty() {
            let anchor_t = ui_state
                .viewport
                .cursor_primary
                .unwrap_or(ui_state.viewport.t_start);
            let anchor_sig = ui_state.watched_signals.first().cloned();
            ui_state = ui.apply(UiCommand::AddAnnotation {
                time: anchor_t,
                signal_path: anchor_sig,
                label: note,
                severity: svrun::AnnotationSeverity::Info,
            });
        }
    }

    Ok(UiFocusResult {
        model: selection.resolved,
        fallback_used: selection.fallback_used,
        plan,
        evidence_packets: packets,
        ui_state,
        prompt_bytes,
        prompt_tokens_est,
    })
}

/// SC-vs-RTL divergence root-cause classification.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum DivergenceClass {
    /// No divergence detected across mapped ports.
    Equivalent,
    /// SystemVerilog RTL logic/reset/X bug.
    RtlBug,
    /// SystemC abstraction or transaction/pipeline cycle latency difference.
    ScAbstractionLatency,
    /// 4-state `X`/`Z` leaked across a 2-state SV->SC boundary (`sc_in<bool>`/`uint32_t`).
    TwoStateXCoercionLeak,
    /// Zero-time delta-cycle ordering or NBA-vs-blocking race.
    DeltaCycleRace,
}

impl DivergenceClass {
    /// Canonical `snake_case` wire string.
    #[must_use]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Equivalent => "equivalent",
            Self::RtlBug => "rtl_bug",
            Self::ScAbstractionLatency => "sc_abstraction_latency",
            Self::TwoStateXCoercionLeak => "two_state_x_coercion_leak",
            Self::DeltaCycleRace => "delta_cycle_race",
        }
    }

    fn parse_model_label(raw: &str, has_x_guard: bool) -> Self {
        let norm = raw.trim().to_ascii_lowercase();
        match norm.as_str() {
            "rtl_bug" => Self::RtlBug,
            "sc_abstraction_latency" => Self::ScAbstractionLatency,
            "two_state_x_coercion_leak" => Self::TwoStateXCoercionLeak,
            "delta_cycle_race" => Self::DeltaCycleRace,
            _ => {
                if norm.contains("x_coercion") || norm.contains("two_state") || has_x_guard {
                    Self::TwoStateXCoercionLeak
                } else if norm.contains("latency") || norm.contains("abstraction") {
                    Self::ScAbstractionLatency
                } else if norm.contains("delta") || norm.contains("race") {
                    Self::DeltaCycleRace
                } else {
                    Self::RtlBug
                }
            }
        }
    }
}

/// Request parameters for [`triage_divergence`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct TriageRequest {
    /// Port mappings and comparison window options for [`diff_traces`].
    pub mapping: TraceMapping,
}

/// Structured output of [`triage_divergence`] (`schema: svrun.ai_triage/1`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TriageResult {
    /// Selected Ollama model tag (`"none"` if traces are equivalent).
    pub model: String,
    /// True if model router used a fallback tag.
    pub fallback_used: bool,
    /// True if reference and DUT traces matched across all mapped ports.
    pub equivalent: bool,
    /// Exact first-divergence timestamp `T_div`, if divergent.
    pub t_div: Option<u64>,
    /// Normalized divergence classification.
    pub classification: DivergenceClass,
    /// Cited triage summary.
    pub summary: String,
    /// Recommended verification or RTL action.
    pub recommended_action: String,
    /// Grounded vs unverified citation report.
    pub citations: CitationReport,
    /// Deterministic `(causal_cone_hash, t_div_hash)` regression cluster key.
    pub cluster: ClusterKey,
    /// Underlying `svrun.evidence/1` `diff_traces` packet.
    pub evidence_packet: EvidencePacket,
    /// Synchronized [`UiState`] (`svrun.ui_state/1`).
    pub ui_state: UiState,
    /// Total prompt bytes sent to the model.
    pub prompt_bytes: usize,
    /// Deterministic prompt token estimate.
    pub prompt_tokens_est: usize,
}

impl TriageResult {
    /// Serializes this result as `svrun.ai_triage/1` JSON.
    #[must_use]
    pub fn to_json(&self) -> String {
        let ui_val: Value = serde_json::from_str(&self.ui_state.to_json()).unwrap_or(Value::Null);
        let root = json!({
            "schema": "svrun.ai_triage/1",
            "model": self.model,
            "fallback_used": self.fallback_used,
            "equivalent": self.equivalent,
            "t_div": self.t_div,
            "classification": self.classification.as_str(),
            "summary": self.summary,
            "recommended_action": self.recommended_action,
            "citations": {
                "verified": self.citations.verified,
                "unverified": self.citations.unverified,
            },
            "cluster": self.cluster.to_json_value(),
            "evidence_packet": self.evidence_packet.to_json_value(),
            "ui_state": ui_val,
            "prompt_bytes": self.prompt_bytes,
            "prompt_tokens_est": self.prompt_tokens_est,
        });
        root.to_string()
    }
}

/// Triages SystemC-vs-RTL trace divergence using `svrun_wavedb::diff_traces` and `ModelRole::Coder`.
pub fn triage_divergence(
    companion: &AiCompanion,
    ref_db: &WaveDb,
    dut_db: &WaveDb,
    req: &TriageRequest,
) -> AiResult<TriageResult> {
    let mut bridge = HeadlessUiBridge::new(None);
    triage_divergence_with_ui(companion, ref_db, dut_db, req, &mut bridge)
}

/// Same as [`triage_divergence`], syncing a caller-supplied [`UiBridge`].
pub fn triage_divergence_with_ui(
    companion: &AiCompanion,
    ref_db: &WaveDb,
    dut_db: &WaveDb,
    req: &TriageRequest,
    ui: &mut dyn UiBridge,
) -> AiResult<TriageResult> {
    for port in &req.mapping.ports {
        if port.ref_signal.trim().is_empty() || port.dut_signal.trim().is_empty() {
            return Err(AiError::InvalidUsage(
                "triage `--port REF=DUT` mapping must specify non-empty reference and DUT signal names"
                    .to_string(),
            ));
        }
    }

    let mut mapping = req.mapping.clone();
    let budget = companion.config.effective_max_tokens();
    mapping.max_tokens = mapping.max_tokens.clamp(128, budget);

    let packet = diff_traces(ref_db, dut_db, &mapping);
    let ui_state = svrun::sync_ui_from_evidence(ui, &packet);

    let EvidencePayload::DiffTraces(diff) = &packet.payload else {
        return Err(AiError::Protocol(
            "expected diff_traces EvidencePayload".to_string(),
        ));
    };

    if packet.status == "invalid_query" {
        let detail = if packet.warnings.is_empty() {
            "invalid trace comparison window".to_string()
        } else {
            packet.warnings.join("; ")
        };
        return Err(AiError::InvalidUsage(detail));
    }

    if packet.status == "empty" || diff.compared_ports == 0 {
        let detail = if !packet.warnings.is_empty() {
            packet.warnings.join("; ")
        } else if !mapping.ports.is_empty() {
            "none of the requested `--port` mappings resolved in both traces".to_string()
        } else if ref_db.signal_count() == 0 || dut_db.signal_count() == 0 {
            "reference or DUT waveform database contains zero signals".to_string()
        } else {
            "no matching ports found between reference and DUT traces (pass `--port REF=DUT`)"
                .to_string()
        };
        return Err(AiError::InvalidUsage(format!(
            "cannot triage trace divergence with 0 compared ports: {detail}"
        )));
    }

    let cone_hash = compute_cone_hash_from_nodes(&diff.local_causal_cone);
    let div_tuples: Vec<(String, String, bool)> = diff
        .divergences
        .iter()
        .map(|d| {
            (
                d.ref_signal.clone(),
                d.dut_signal.clone(),
                d.x_guard_violated,
            )
        })
        .collect();
    let cluster = ClusterKey::from_parts(cone_hash, diff.t_div, &div_tuples);

    if diff.equivalent {
        return Ok(TriageResult {
            model: "none".to_string(),
            fallback_used: false,
            equivalent: true,
            t_div: None,
            classification: DivergenceClass::Equivalent,
            summary: format!(
                "Reference and DUT traces are equivalent across {} mapped port(s).",
                diff.compared_ports
            ),
            recommended_action: "No action required.".to_string(),
            citations: CitationReport::default(),
            cluster,
            evidence_packet: packet,
            ui_state,
            prompt_bytes: 0,
            prompt_tokens_est: 0,
        });
    }

    let packets = vec![packet.clone()];
    let prompt = BoundedPrompt::build(TRIAGE_SYSTEM_PROMPT, None, &packets, None, budget)?;
    let prompt_bytes = prompt.prompt_bytes;
    let prompt_tokens_est = prompt.prompt_tokens_est;

    let selection = companion.resolve_model(ModelRole::Coder)?;
    let resp = companion.client.chat(&ChatRequest::json_deterministic(
        &selection.resolved,
        prompt.into_messages(),
    ))?;
    let parsed = extract_json_object(&resp.content)?;

    let has_x_guard = !diff.x_guard_violations.is_empty();
    let raw_class = json_str(&parsed, "classification").unwrap_or_default();
    let classification = DivergenceClass::parse_model_label(&raw_class, has_x_guard);
    let summary = json_str(&parsed, "summary").unwrap_or_else(|| {
        format!(
            "First divergence ({}) at t={}",
            classification.as_str(),
            diff.t_div.unwrap_or(0)
        )
    });
    let recommended_action = json_str(&parsed, "recommended_action")
        .unwrap_or_else(|| "Inspect diverging signal cone at T_div.".to_string());
    let cited_locs = json_str_list(&parsed, "cited_locs");
    let cited_signals = json_str_list(&parsed, "cited_signals");
    let citations = verify_citations(
        &packets,
        &cited_locs,
        &cited_signals,
        &[&summary, &recommended_action],
    );

    Ok(TriageResult {
        model: selection.resolved,
        fallback_used: selection.fallback_used,
        equivalent: false,
        t_div: diff.t_div,
        classification,
        summary,
        recommended_action,
        citations,
        cluster,
        evidence_packet: packet,
        ui_state,
        prompt_bytes,
        prompt_tokens_est,
    })
}

/// One failure case fed into [`cluster_triage_cases`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TriageCaseInput {
    /// Deterministic test/seed identifier (e.g. `"seed_042"`).
    pub case_id: String,
    /// Triage result produced for this case.
    pub triage: TriageResult,
}

/// Regression failure cluster brief grouped deterministically by `(causal_cone_hash, t_div_hash)`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RegressionClusterBrief {
    /// Deterministic cluster key `(causal_cone_hash, t_div_hash)`.
    pub cluster: ClusterKey,
    /// Number of failing cases sharing this cluster key.
    pub count: usize,
    /// Sorted case IDs belonging to this cluster.
    pub case_ids: Vec<String>,
    /// Representative divergence classification.
    pub classification: DivergenceClass,
    /// Representative `T_div`.
    pub t_div: Option<u64>,
    /// Concise cited brief generated by `ModelRole::Fast` (Gemma 3).
    pub brief: String,
    /// Verified/unverified citations against the representative Evidence Packet.
    pub citations: CitationReport,
    /// Model used for the brief.
    pub model: String,
}

impl RegressionClusterBrief {
    /// Serializes this cluster brief to JSON.
    #[must_use]
    pub fn to_json_value(&self) -> Value {
        json!({
            "cluster": self.cluster.to_json_value(),
            "count": self.count,
            "case_ids": self.case_ids,
            "classification": self.classification.as_str(),
            "t_div": self.t_div,
            "brief": self.brief,
            "citations": {
                "verified": self.citations.verified,
                "unverified": self.citations.unverified,
            },
            "model": self.model,
        })
    }
}

/// Groups triage results deterministically by `(causal_cone_hash, t_div_hash)` and
/// generates a cited ~200-word brief per cluster using [`ModelRole::Fast`].
pub fn cluster_triage_cases(
    companion: &AiCompanion,
    cases: &[TriageCaseInput],
) -> AiResult<Vec<RegressionClusterBrief>> {
    if cases.is_empty() {
        return Ok(Vec::new());
    }

    let mut groups: BTreeMap<(String, String), Vec<&TriageCaseInput>> = BTreeMap::new();
    for item in cases {
        groups
            .entry((
                item.triage.cluster.causal_cone_hash.clone(),
                item.triage.cluster.t_div_hash.clone(),
            ))
            .or_default()
            .push(item);
    }

    let budget = companion.config.effective_max_tokens();
    let selection = companion.resolve_model(ModelRole::Fast)?;
    let mut out = Vec::with_capacity(groups.len());

    for members in groups.into_values() {
        let Some(representative) = members.first().copied() else {
            continue;
        };
        let mut case_ids: Vec<String> = members.iter().map(|m| m.case_id.clone()).collect();
        case_ids.sort();

        let cluster_meta = format!(
            "cluster_key={} count={} classification={} t_div={} cases={}",
            representative.triage.cluster.cluster_key,
            members.len(),
            representative.triage.classification.as_str(),
            representative
                .triage
                .t_div
                .map_or_else(|| "none".to_string(), |t| t.to_string()),
            case_ids
                .iter()
                .take(16)
                .cloned()
                .collect::<Vec<_>>()
                .join(",")
        );
        let packets = vec![representative.triage.evidence_packet.clone()];
        let prompt = BoundedPrompt::build(
            CLUSTER_BRIEF_SYSTEM_PROMPT,
            Some(&cluster_meta),
            &packets,
            None,
            budget,
        )?;
        let resp = companion.client.chat(&ChatRequest::json_deterministic(
            &selection.resolved,
            prompt.into_messages(),
        ))?;
        let parsed = extract_json_object(&resp.content)?;
        let brief =
            json_str(&parsed, "brief").unwrap_or_else(|| representative.triage.summary.clone());
        let cited_locs = json_str_list(&parsed, "cited_locs");
        let cited_signals = json_str_list(&parsed, "cited_signals");
        let citations = verify_citations(&packets, &cited_locs, &cited_signals, &[&brief]);

        out.push(RegressionClusterBrief {
            cluster: representative.triage.cluster.clone(),
            count: members.len(),
            case_ids,
            classification: representative.triage.classification,
            t_div: representative.triage.t_div,
            brief,
            citations,
            model: selection.resolved.clone(),
        });
    }

    Ok(out)
}

fn json_str(val: &Value, key: &str) -> Option<String> {
    val.get(key)
        .and_then(Value::as_str)
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .map(ToString::to_string)
}

fn json_str_list(val: &Value, key: &str) -> Vec<String> {
    let mut seen = BTreeSet::new();
    let mut out = Vec::new();
    if let Some(arr) = val.get(key).and_then(Value::as_array) {
        for item in arr {
            if let Some(s) = item.as_str().map(str::trim).filter(|s| !s.is_empty()) {
                if seen.insert(s.to_string()) {
                    out.push(s.to_string());
                }
            }
        }
    }
    out
}

/// Converts a `SimError` or `WaveDbError` cleanly if needed.
#[must_use]
pub fn sim_error_from_wavedb(err: svrun_wavedb::WaveDbError) -> SimError {
    map_wavedb_error(err)
}
