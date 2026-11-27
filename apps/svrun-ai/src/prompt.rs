//! Strict prompt boundedness (`svrun.evidence/1` only) and citation verification.

use std::collections::BTreeSet;

use serde_json::{json, Value};
use svrun_wavedb::{EvidencePacket, EvidencePayload, WaveDb, WaveVarKind, EVIDENCE_SCHEMA_V1};

use crate::error::{AiError, AiResult};
use crate::ollama::ChatMessage;

/// Default token budget per Evidence Packet (`1800` tokens).
pub const DEFAULT_EVIDENCE_TOKENS: usize = 1800;
/// Hard ceiling on tokens per Evidence Packet (`2000` tokens).
pub const MAX_EVIDENCE_TOKENS: usize = 2000;
/// Maximum number of signal entries exposed in a stage-1 planning catalog.
pub const MAX_CATALOG_SIGNALS: usize = 128;
/// Adaptive serialized JSON byte ceiling for a stage-1 [`DesignCatalogSummary`] (`24 KiB`),
/// leaving ample room inside [`MAX_PROMPT_BYTES`] for system instructions and user queries.
pub const MAX_CATALOG_BYTES: usize = 24_576;
/// Maximum byte length allowed for a natural-language user query.
pub const MAX_USER_QUERY_BYTES: usize = 1024;
/// Hard ceiling on total assembled LLM prompt bytes (`32 KiB`).
pub const MAX_PROMPT_BYTES: usize = 32_768;

/// Compact signal entry in a [`DesignCatalogSummary`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CatalogSignalEntry {
    /// Hierarchical signal path.
    pub path: String,
    /// Bit width.
    pub width: u32,
    /// Variable kind (`"logic"`, `"real"`, `"string"`, `"event"`).
    pub kind: &'static str,
    /// True when initial state contains `X` or `Z`.
    pub has_xz_init: bool,
}

impl CatalogSignalEntry {
    fn to_json_value(&self) -> Value {
        json!({
            "path": self.path,
            "width": self.width,
            "kind": self.kind,
            "has_xz_init": self.has_xz_init,
        })
    }
}

/// Bounded design metadata catalog (`<= 128` signals and adaptively capped at `<= 24 KiB` JSON,
/// zero raw samples or source text) used only for stage-1 `query` and `ui-focus` planning.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DesignCatalogSummary {
    /// Simulation end timestamp in `WaveDb`.
    pub end_time: u64,
    /// Base-10 timescale exponent (e.g. `-9` for `1ns`).
    pub timescale_exponent: i8,
    /// Total signal count in `WaveDb`.
    pub total_signals: usize,
    /// True if `signals` was truncated at `MAX_CATALOG_SIGNALS` or `MAX_CATALOG_BYTES`.
    pub truncated: bool,
    /// Deterministic lexicographically ordered signal entries (`<= 128`).
    pub signals: Vec<CatalogSignalEntry>,
}

impl DesignCatalogSummary {
    /// Extracts a bounded catalog from `db` metadata (capped at `MAX_CATALOG_SIGNALS` and `MAX_CATALOG_BYTES`).
    #[must_use]
    pub fn from_wavedb(db: &WaveDb, max_signals: usize) -> Self {
        Self::from_wavedb_with_byte_budget(db, max_signals, MAX_CATALOG_BYTES)
    }

    /// Extracts a bounded catalog from `db` metadata capped by both `max_signals` and `max_bytes`.
    #[must_use]
    pub fn from_wavedb_with_byte_budget(db: &WaveDb, max_signals: usize, max_bytes: usize) -> Self {
        let cap = max_signals.clamp(1, MAX_CATALOG_SIGNALS);
        let total_signals = db.signal_count();
        let mut summary = Self {
            end_time: db.end_time(),
            timescale_exponent: db.timescale_exponent(),
            total_signals,
            truncated: false,
            signals: Vec::with_capacity(total_signals.min(cap)),
        };
        let mut used_bytes =
            serde_json::to_string(&summary.to_json_value()).map_or(128, |s| s.len());

        for (path, &id) in db.by_path() {
            if summary.signals.len() >= cap {
                summary.truncated = true;
                break;
            }
            if let Some(meta) = db.signal_meta(id) {
                let kind = match meta.kind {
                    WaveVarKind::Logic => "logic",
                    WaveVarKind::Real => "real",
                    WaveVarKind::String => "string",
                    WaveVarKind::Event => "event",
                };
                let entry = CatalogSignalEntry {
                    path: path.clone(),
                    width: meta.width,
                    kind,
                    has_xz_init: meta.init.has_x() || meta.init.has_z(),
                };
                let entry_bytes = serde_json::to_string(&entry.to_json_value())
                    .map_or(path.len().saturating_add(64), |s| s.len())
                    .saturating_add(usize::from(!summary.signals.is_empty()));
                if !summary.signals.is_empty() && used_bytes.saturating_add(entry_bytes) > max_bytes
                {
                    summary.truncated = true;
                    break;
                }
                used_bytes = used_bytes.saturating_add(entry_bytes);
                summary.signals.push(entry);
            }
        }
        if total_signals > summary.signals.len() {
            summary.truncated = true;
        }
        summary
    }

    /// Serializes this catalog to compact JSON.
    #[must_use]
    pub fn to_json_value(&self) -> Value {
        let sigs: Vec<Value> = self
            .signals
            .iter()
            .map(CatalogSignalEntry::to_json_value)
            .collect();
        json!({
            "end_time": self.end_time,
            "timescale_exponent": self.timescale_exponent,
            "total_signals": self.total_signals,
            "truncated": self.truncated,
            "signals": sigs,
        })
    }
}

/// Verified bounded prompt ready for Ollama `/api/chat`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BoundedPrompt {
    /// System instruction text.
    pub system: String,
    /// User prompt text containing only bounded `svrun.evidence/1` packets / catalog.
    pub user: String,
    /// Exact total byte length (`system.len() + user.len()`).
    pub prompt_bytes: usize,
    /// Deterministic token estimate (`prompt_bytes.div_ceil(4)`).
    pub prompt_tokens_est: usize,
}

impl BoundedPrompt {
    /// Assembles a bounded prompt from `svrun.evidence/1` packets and an optional catalog.
    ///
    /// Enforces:
    /// - `user_query.len() <= MAX_USER_QUERY_BYTES`
    /// - Every packet has `schema == "svrun.evidence/1"` and `token_estimate <= MAX_EVIDENCE_TOKENS`
    /// - Total `system.len() + user.len() <= MAX_PROMPT_BYTES` (`32_768` bytes)
    pub fn build(
        system: impl Into<String>,
        user_query: Option<&str>,
        packets: &[EvidencePacket],
        catalog: Option<&DesignCatalogSummary>,
        max_tokens_per_packet: usize,
    ) -> AiResult<Self> {
        let system = system.into();
        let token_limit = max_tokens_per_packet.clamp(128, MAX_EVIDENCE_TOKENS);

        if let Some(q) = user_query {
            if q.len() > MAX_USER_QUERY_BYTES {
                return Err(AiError::PromptBudgetExceeded {
                    actual: q.len(),
                    limit: MAX_USER_QUERY_BYTES,
                    detail: "user query exceeds 1024-byte prompt budget".to_string(),
                });
            }
        }

        let mut packet_values = Vec::with_capacity(packets.len());
        for packet in packets {
            if packet.schema != EVIDENCE_SCHEMA_V1 {
                return Err(AiError::PromptBudgetExceeded {
                    actual: packet.token_estimate,
                    limit: token_limit,
                    detail: format!(
                        "refusing non-evidence packet schema '{}' (expected '{EVIDENCE_SCHEMA_V1}')",
                        packet.schema
                    ),
                });
            }
            let packet_json = packet.to_json();
            let actual_tokens = EvidencePacket::estimate_tokens_for_bytes(packet_json.len());
            if packet.token_estimate > MAX_EVIDENCE_TOKENS || actual_tokens > MAX_EVIDENCE_TOKENS {
                return Err(AiError::PromptBudgetExceeded {
                    actual: packet.token_estimate.max(actual_tokens),
                    limit: MAX_EVIDENCE_TOKENS,
                    detail: format!(
                        "EvidencePacket '{}' exceeds {MAX_EVIDENCE_TOKENS}-token ceiling",
                        packet.kind.as_str()
                    ),
                });
            }
            if packet.token_estimate > token_limit || actual_tokens > token_limit {
                return Err(AiError::PromptBudgetExceeded {
                    actual: packet.token_estimate.max(actual_tokens),
                    limit: token_limit,
                    detail: format!(
                        "EvidencePacket '{}' exceeds configured --max-tokens ({token_limit})",
                        packet.kind.as_str()
                    ),
                });
            }
            packet_values.push(packet.to_json_value());
        }

        let mut root = serde_json::Map::new();
        if let Some(q) = user_query {
            root.insert("query".to_string(), Value::String(q.to_string()));
        }
        if let Some(cat) = catalog {
            if cat.signals.len() > MAX_CATALOG_SIGNALS {
                return Err(AiError::PromptBudgetExceeded {
                    actual: cat.signals.len(),
                    limit: MAX_CATALOG_SIGNALS,
                    detail: "design catalog signal count exceeds 128".to_string(),
                });
            }
            root.insert("catalog".to_string(), cat.to_json_value());
        }
        if !packet_values.is_empty() {
            root.insert("evidence_packets".to_string(), Value::Array(packet_values));
        }

        let user = serde_json::to_string(&Value::Object(root)).map_err(|err| {
            AiError::Protocol(format!("failed serializing bounded prompt JSON: {err}"))
        })?;
        let prompt_bytes = system.len().saturating_add(user.len());
        if prompt_bytes > MAX_PROMPT_BYTES {
            return Err(AiError::PromptBudgetExceeded {
                actual: prompt_bytes,
                limit: MAX_PROMPT_BYTES,
                detail: "total assembled LLM prompt exceeds 32768 bytes".to_string(),
            });
        }

        Ok(Self {
            system,
            user,
            prompt_bytes,
            prompt_tokens_est: prompt_bytes.div_ceil(4),
        })
    }

    /// Converts this prompt into `[system, user]` [`ChatMessage`]s for Ollama `/api/chat`.
    #[must_use]
    pub fn into_messages(self) -> Vec<ChatMessage> {
        vec![
            ChatMessage::system(self.system),
            ChatMessage::user(self.user),
        ]
    }
}

/// Citation verification result comparing LLM references against grounded `EvidencePacket`s.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct CitationReport {
    /// Grounded `file:line` spans and hierarchical signal paths present in the Evidence Packets.
    pub verified: Vec<String>,
    /// Cited `file:line` spans or signal paths not found in the Evidence Packets.
    pub unverified: Vec<String>,
}

#[derive(Default)]
struct EvidenceFacts {
    locs: BTreeSet<String>,
    signals: BTreeSet<String>,
}

impl EvidenceFacts {
    fn from_packets(packets: &[EvidencePacket]) -> Self {
        let mut facts = Self::default();
        for pkt in packets {
            match &pkt.payload {
                EvidencePayload::InspectState(p) => {
                    for s in &p.signals {
                        facts.signals.insert(s.path.clone());
                    }
                }
                EvidencePayload::ActiveDriverCone(p) => {
                    facts.signals.insert(p.target.clone());
                    for r in &p.root_causes {
                        facts.signals.insert(r.clone());
                    }
                    for n in &p.chain {
                        facts.signals.insert(n.path.clone());
                        if let Some(loc) = &n.loc {
                            facts.locs.insert(loc.clone());
                        }
                        for b in &n.branches {
                            if let Some(loc) = &b.loc {
                                facts.locs.insert(loc.clone());
                            }
                        }
                        for u in &n.upstream {
                            facts.signals.insert(u.clone());
                        }
                    }
                    if let Some(wi) = &p.what_if {
                        for d in &wi.changed_signals {
                            facts.signals.insert(d.path.clone());
                        }
                    }
                }
                EvidencePayload::FindXOrigin(p) => {
                    facts.signals.insert(p.target.clone());
                    if let Some(s) = &p.origin_signal {
                        facts.signals.insert(s.clone());
                    }
                    if let Some(loc) = &p.origin_loc {
                        facts.locs.insert(loc.clone());
                    }
                    for b in &p.origin_branches {
                        if let Some(loc) = &b.loc {
                            facts.locs.insert(loc.clone());
                        }
                    }
                    for step in &p.chain {
                        facts.signals.insert(step.signal.clone());
                        if let Some(loc) = &step.loc {
                            facts.locs.insert(loc.clone());
                        }
                        for b in &step.branches {
                            if let Some(loc) = &b.loc {
                                facts.locs.insert(loc.clone());
                            }
                        }
                        for xi in &step.x_inputs {
                            facts.signals.insert(xi.clone());
                        }
                    }
                }
                EvidencePayload::QueryWaveWindow(p) => {
                    for s in &p.signals {
                        facts.signals.insert(s.path.clone());
                    }
                    for st in &p.stall_intervals {
                        facts.signals.insert(st.signal.clone());
                    }
                    for fsm in &p.fsm_timelines {
                        facts.signals.insert(fsm.signal.clone());
                        for tr in &fsm.transitions {
                            if let Some(loc) = &tr.loc {
                                facts.locs.insert(loc.clone());
                            }
                        }
                    }
                }
                EvidencePayload::DiffTraces(p) => {
                    for d in &p.divergences {
                        facts.signals.insert(d.ref_signal.clone());
                        facts.signals.insert(d.dut_signal.clone());
                    }
                    for xg in &p.x_guard_violations {
                        facts.signals.insert(xg.ref_signal.clone());
                        facts.signals.insert(xg.dut_signal.clone());
                    }
                    for n in &p.local_causal_cone {
                        facts.signals.insert(n.path.clone());
                        if let Some(loc) = &n.loc {
                            facts.locs.insert(loc.clone());
                        }
                        for b in &n.branches {
                            if let Some(loc) = &b.loc {
                                facts.locs.insert(loc.clone());
                            }
                        }
                        for u in &n.upstream {
                            facts.signals.insert(u.clone());
                        }
                    }
                    if let Some(xo) = &p.x_origin_summary {
                        facts.signals.insert(xo.target.clone());
                        if let Some(s) = &xo.origin_signal {
                            facts.signals.insert(s.clone());
                        }
                        if let Some(loc) = &xo.origin_loc {
                            facts.locs.insert(loc.clone());
                        }
                    }
                }
            }
        }
        facts
    }

    fn matches_loc(&self, candidate: &str) -> bool {
        if self.locs.contains(candidate) {
            return true;
        }
        // Allow basename:line match if packet loc includes full directory path.
        let suffix = format!("/{candidate}");
        self.locs
            .iter()
            .any(|known| known.ends_with(&suffix) || candidate.ends_with(&format!("/{known}")))
    }

    fn matches_signal(&self, candidate: &str) -> bool {
        self.signals.contains(candidate)
    }
}

/// Verifies `file:line` spans and signal names cited by an LLM response against `packets`.
#[must_use]
pub fn verify_citations(
    packets: &[EvidencePacket],
    explicit_locs: &[String],
    explicit_signals: &[String],
    prose_fields: &[&str],
) -> CitationReport {
    let facts = EvidenceFacts::from_packets(packets);
    let mut verified = BTreeSet::new();
    let mut unverified = BTreeSet::new();

    for loc in explicit_locs {
        let trimmed = loc.trim();
        if trimmed.is_empty() {
            continue;
        }
        if facts.matches_loc(trimmed) {
            verified.insert(trimmed.to_string());
        } else {
            unverified.insert(trimmed.to_string());
        }
    }

    for sig in explicit_signals {
        let trimmed = sig.trim();
        if trimmed.is_empty() {
            continue;
        }
        if facts.matches_signal(trimmed) {
            verified.insert(trimmed.to_string());
        } else {
            unverified.insert(trimmed.to_string());
        }
    }

    for text in prose_fields {
        for token in text.split(|c: char| {
            c.is_whitespace() || matches!(c, ',' | ';' | '(' | ')' | '[' | ']' | '"' | '\'' | '`')
        }) {
            let tok = token.trim_matches(|c: char| c == '.' || c == ':');
            if tok.is_empty() {
                continue;
            }
            if looks_like_file_line(tok) {
                if facts.matches_loc(tok) {
                    verified.insert(tok.to_string());
                } else {
                    unverified.insert(tok.to_string());
                }
            } else if facts.matches_signal(tok) {
                verified.insert(tok.to_string());
            }
        }
    }

    CitationReport {
        verified: verified.into_iter().collect(),
        unverified: unverified.into_iter().collect(),
    }
}

fn looks_like_file_line(token: &str) -> bool {
    let Some((file, line)) = token.rsplit_once(':') else {
        return false;
    };
    if line.is_empty() || !line.chars().all(|c| c.is_ascii_digit()) {
        return false;
    }
    let lower = file.to_ascii_lowercase();
    [
        ".sv", ".svh", ".v", ".vh", ".cpp", ".hpp", ".cc", ".h", ".c",
    ]
    .iter()
    .any(|ext| lower.ends_with(ext))
}

#[cfg(test)]
mod tests {
    use super::*;
    use svrun_wavedb::{EvidenceKind, InspectStatePayload};

    #[test]
    fn enforces_max_query_bytes_and_packet_budget() {
        let db = WaveDb::from_vcd_str(
            "$timescale 1ns $end\n$scope module top $end\n$var reg 1 ! clk $end\n$upscope $end\n$enddefinitions $end\n#0\n0!\n",
        )
        .unwrap();
        let pkt = db.inspect_state("", 0, 16);

        let long_q = "x".repeat(MAX_USER_QUERY_BYTES + 1);
        let err =
            BoundedPrompt::build("sys", Some(&long_q), std::slice::from_ref(&pkt), None, 1800)
                .unwrap_err();
        assert!(matches!(err, AiError::PromptBudgetExceeded { .. }));

        let mut oversized = EvidencePacket {
            schema: EVIDENCE_SCHEMA_V1,
            kind: EvidenceKind::InspectState,
            status: "ok",
            token_estimate: 2500,
            max_tokens: 2500,
            truncated: false,
            compaction_notes: Vec::new(),
            warnings: Vec::new(),
            payload: EvidencePayload::InspectState(InspectStatePayload {
                time: 0,
                query: String::new(),
                total_matched: 0,
                returned: 0,
                x_count: 0,
                z_count: 0,
                forced_count: 0,
                signals: Vec::new(),
            }),
        };
        oversized.token_estimate = 2500;
        let err2 = BoundedPrompt::build("sys", Some("ok"), &[oversized], None, 1800).unwrap_err();
        assert!(matches!(err2, AiError::PromptBudgetExceeded { .. }));
        let _ = pkt;
    }

    #[test]
    fn adaptive_catalog_byte_budget_handles_long_hierarchical_paths() {
        use std::fmt::Write as _;

        let long_prefix = "deep_subsys_".repeat(22); // ~264 chars
        let mut vcd = String::from("$timescale 1ns $end\n$scope module top $end\n");
        for i in 0..260 {
            let _ = writeln!(vcd, "$var reg 8 s{i} {long_prefix}_{i:03} $end");
        }
        vcd.push_str("$upscope $end\n$enddefinitions $end\n#0\n");
        for i in 0..260 {
            let _ = writeln!(vcd, "b00000000 s{i}");
        }
        let db = WaveDb::from_vcd_str(&vcd).unwrap();
        assert_eq!(db.signal_count(), 260);

        let catalog = DesignCatalogSummary::from_wavedb(&db, MAX_CATALOG_SIGNALS);
        assert!(catalog.truncated);
        assert_ne!(catalog.signals.len(), 0);
        assert!(catalog.signals.len() < MAX_CATALOG_SIGNALS);
        let serialized = serde_json::to_string(&catalog.to_json_value()).unwrap();
        assert!(
            serialized.len() <= MAX_CATALOG_BYTES,
            "catalog JSON len {} > {MAX_CATALOG_BYTES}",
            serialized.len()
        );

        let prompt = BoundedPrompt::build(
            "System instruction",
            Some("Inspect long paths"),
            &[],
            Some(&catalog),
            1800,
        )
        .unwrap();
        assert!(prompt.prompt_bytes <= MAX_PROMPT_BYTES);
    }

    #[test]
    fn adaptive_catalog_keeps_at_least_one_signal_and_prompt_enforces_hard_limit() {
        let huge_name = "s".repeat(25_000);
        let vcd = format!(
            "$timescale 1ns $end\n$scope module top $end\n$var reg 1 ! {huge_name} $end\n$upscope $end\n$enddefinitions $end\n#0\n0!\n"
        );
        let db = WaveDb::from_vcd_str(&vcd).unwrap();
        let catalog = DesignCatalogSummary::from_wavedb(&db, MAX_CATALOG_SIGNALS);
        assert_eq!(catalog.signals.len(), 1);
        assert!(!catalog.truncated);

        let prompt = BoundedPrompt::build("sys", Some("ok"), &[], Some(&catalog), 1800).unwrap();
        assert!(prompt.prompt_bytes <= MAX_PROMPT_BYTES);

        let too_huge_name = "s".repeat(33_000);
        let huge_vcd = format!(
            "$timescale 1ns $end\n$scope module top $end\n$var reg 1 ! {too_huge_name} $end\n$upscope $end\n$enddefinitions $end\n#0\n0!\n"
        );
        let huge_db = WaveDb::from_vcd_str(&huge_vcd).unwrap();
        let huge_cat = DesignCatalogSummary::from_wavedb(&huge_db, MAX_CATALOG_SIGNALS);
        assert_eq!(huge_cat.signals.len(), 1);
        let err = BoundedPrompt::build("sys", Some("ok"), &[], Some(&huge_cat), 1800).unwrap_err();
        assert!(matches!(err, AiError::PromptBudgetExceeded { .. }));
    }
}
