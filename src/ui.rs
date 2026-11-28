//! Chrome-DevTools-style AI-controlled UI protocol and live state model.
//!
//! Decouples `svrun`'s simulation and MCP control plane from any concrete GUI framework
//! (`apps/svrun-studio` Tauri 2 + React workbench). An AI agent inspects the live
//! UI via [`UiState`] (structured semantic snapshot, analogous to Playwright's accessibility
//! tree / Chrome DevTools CDP), drives viewport/waveform/highlight actions via [`UiCommand`],
//! drops diagnostic [`UiAnnotation`] callouts, and presents interactive [`UiDecision`] cards
//! so a human engineer can observe the UI live and steer decisions via clicks or prompts.
//!
//! Includes [`FileMailboxUiBridge`], a 100% pure-`std` atomic-rename filesystem mailbox
//! that links `svrun mcp` to a live `SVRun Studio` desktop window with zero networking or
//! GUI crate dependencies.
//!
//! **Zero `svlang` and zero GUI crate dependencies.**

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

/// Environment variable overriding the live `svrun mcp` <-> `SVRun Studio` mailbox directory.
pub const STUDIO_BRIDGE_ENV_VAR: &str = "SVRUN_STUDIO_BRIDGE_DIR";

/// Default maximum age (ms) of `heartbeat.json` before `SVRun Studio` is considered offline.
pub const DEFAULT_BRIDGE_HEARTBEAT_TTL_MS: u64 = 10_000;

/// Default maximum wait (ms) for `SVRun Studio` to acknowledge an inbox command.
pub const DEFAULT_BRIDGE_ACK_TIMEOUT_MS: u64 = 1_500;

static ATOMIC_TMP_SEQ: AtomicU64 = AtomicU64::new(0);

/// Severity level for waveform/UI diagnostic callouts placed by an agent.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum AnnotationSeverity {
    /// Informational note or landmark.
    Info,
    /// Suspicious transition or X-propagation warning.
    Warning,
    /// Root-cause failure or assertion violation.
    Error,
}

impl AnnotationSeverity {
    /// Lowercase wire representation (`"info"`, `"warning"`, `"error"`).
    #[must_use]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Info => "info",
            Self::Warning => "warning",
            Self::Error => "error",
        }
    }
}

/// Active waveform time viewport and cursors visible in the GUI.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct UiViewport {
    /// Leftmost visible timestamp in ticks.
    pub t_start: u64,
    /// Rightmost visible timestamp in ticks.
    pub t_end: u64,
    /// Primary inspection cursor (`C1`).
    pub cursor_primary: Option<u64>,
    /// Secondary delta-measurement cursor (`C2`).
    pub cursor_secondary: Option<u64>,
}

impl Default for UiViewport {
    fn default() -> Self {
        Self {
            t_start: 0,
            t_end: 100,
            cursor_primary: None,
            cursor_secondary: None,
        }
    }
}

/// One visual callout marker anchored to a timestamp and optional signal path.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UiAnnotation {
    /// Unique monotonic annotation ID.
    pub id: u64,
    /// Simulation timestamp where the callout is pinned.
    pub time: u64,
    /// Optional hierarchical signal path (`"top.u0.q"`).
    pub signal_path: Option<String>,
    /// Short human-readable label displayed in the waveform/cone canvas.
    pub label: String,
    /// Visual severity styling.
    pub severity: AnnotationSeverity,
}

/// Lifecycle state of an interactive human-in-the-loop [`UiDecision`] card.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DecisionStatus {
    /// Waiting for user click or prompt reply.
    Pending,
    /// User chose `option_id` with optional free-form prompt note.
    Resolved {
        /// Selected option identifier.
        option_id: String,
        /// Optional follow-up note or prompt text from the user.
        note: Option<String>,
    },
    /// Dismissed without selecting an option.
    Dismissed,
}

/// One selectable option displayed inside a [`UiDecision`] card.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DecisionOption {
    /// Stable option identifier (e.g. `"apply_reset_fix"`).
    pub id: String,
    /// Button/choice label shown in the UI.
    pub label: String,
    /// Concise explanation of what happens if selected.
    pub description: String,
}

/// Interactive decision card presented in the UI so the user can observe and steer the agent.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UiDecision {
    /// Unique monotonic decision ID.
    pub id: u64,
    /// Card headline.
    pub title: String,
    /// Diagnostic summary / evidence backing the decision.
    pub summary: String,
    /// Structured choices the user can pick (in addition to free-form prompts).
    pub options: Vec<DecisionOption>,
    /// Current resolution state.
    pub status: DecisionStatus,
}

/// Complete, structured semantic snapshot of the live UI (`schema: svrun.ui_state/1`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UiState {
    /// Currently focused panel (`"waveform"`, `"hierarchy"`, `"cone"`, `"console"`).
    pub active_panel: String,
    /// Active simulation session ID bound to the UI.
    pub session_id: Option<String>,
    /// Visible waveform time window and cursors.
    pub viewport: UiViewport,
    /// Signals currently pinned in the waveform viewer in display order.
    pub watched_signals: Vec<String>,
    /// Signals highlighted as the active causal cone (`why_x` / `why_changed`).
    pub highlighted_cone: Vec<String>,
    /// Currently selected hierarchical scope in the design browser.
    pub selected_scope: Option<String>,
    /// Live callout markers placed on the timeline.
    pub annotations: Vec<UiAnnotation>,
    /// Interactive human-in-the-loop decision cards (pending and resolved).
    pub decisions: Vec<UiDecision>,
    /// Monotonic revision counter incremented on every UI mutation (for live polling/subscriptions).
    pub revision: u64,
}

impl Default for UiState {
    fn default() -> Self {
        Self {
            active_panel: "waveform".to_string(),
            session_id: None,
            viewport: UiViewport::default(),
            watched_signals: Vec::new(),
            highlighted_cone: Vec::new(),
            selected_scope: None,
            annotations: Vec::new(),
            decisions: Vec::new(),
            revision: 0,
        }
    }
}

impl UiState {
    /// Serializes this UI state snapshot into compact deterministic `svrun.ui_state/1` JSON
    /// using only `std` (zero external `serde` dependency).
    #[must_use]
    pub fn to_json(&self) -> String {
        use std::fmt::Write as _;

        let mut out = String::with_capacity(512);
        let _ = write!(
            out,
            "{{\"schema\":\"svrun.ui_state/1\",\"revision\":{},\"active_panel\":",
            self.revision
        );
        push_json_str(&mut out, &self.active_panel);
        out.push_str(",\"session_id\":");
        push_opt_json_str(&mut out, self.session_id.as_deref());
        let _ = write!(
            out,
            ",\"viewport\":{{\"t_start\":{},\"t_end\":{},\"cursor_primary\":",
            self.viewport.t_start, self.viewport.t_end
        );
        push_opt_u64(&mut out, self.viewport.cursor_primary);
        out.push_str(",\"cursor_secondary\":");
        push_opt_u64(&mut out, self.viewport.cursor_secondary);
        out.push_str("},\"watched_signals\":[");
        for (i, s) in self.watched_signals.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            push_json_str(&mut out, s);
        }
        out.push_str("],\"highlighted_cone\":[");
        for (i, s) in self.highlighted_cone.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            push_json_str(&mut out, s);
        }
        out.push_str("],\"selected_scope\":");
        push_opt_json_str(&mut out, self.selected_scope.as_deref());
        out.push_str(",\"annotations\":[");
        for (i, ann) in self.annotations.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(
                out,
                "{{\"id\":{},\"time\":{},\"signal_path\":",
                ann.id, ann.time
            );
            push_opt_json_str(&mut out, ann.signal_path.as_deref());
            out.push_str(",\"label\":");
            push_json_str(&mut out, &ann.label);
            out.push_str(",\"severity\":");
            push_json_str(&mut out, ann.severity.as_str());
            out.push('}');
        }
        out.push_str("],\"decisions\":[");
        for (i, dec) in self.decisions.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(out, "{{\"id\":{},\"title\":", dec.id);
            push_json_str(&mut out, &dec.title);
            out.push_str(",\"summary\":");
            push_json_str(&mut out, &dec.summary);
            out.push_str(",\"options\":[");
            for (j, opt) in dec.options.iter().enumerate() {
                if j > 0 {
                    out.push(',');
                }
                out.push_str("{\"id\":");
                push_json_str(&mut out, &opt.id);
                out.push_str(",\"label\":");
                push_json_str(&mut out, &opt.label);
                out.push_str(",\"description\":");
                push_json_str(&mut out, &opt.description);
                out.push('}');
            }
            out.push_str("],\"status\":");
            match &dec.status {
                DecisionStatus::Pending => out.push_str("{\"state\":\"pending\"}"),
                DecisionStatus::Resolved { option_id, note } => {
                    out.push_str("{\"state\":\"resolved\",\"option_id\":");
                    push_json_str(&mut out, option_id);
                    out.push_str(",\"note\":");
                    push_opt_json_str(&mut out, note.as_deref());
                    out.push('}');
                }
                DecisionStatus::Dismissed => out.push_str("{\"state\":\"dismissed\"}"),
            }
            out.push('}');
        }
        out.push_str("]}");
        out
    }
}

fn push_json_str(out: &mut String, s: &str) {
    use std::fmt::Write as _;

    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

fn push_opt_json_str(out: &mut String, opt: Option<&str>) {
    match opt {
        Some(s) => push_json_str(out, s),
        None => out.push_str("null"),
    }
}

fn push_opt_u64(out: &mut String, opt: Option<u64>) {
    use std::fmt::Write as _;

    match opt {
        Some(v) => {
            let _ = write!(out, "{v}");
        }
        None => out.push_str("null"),
    }
}

/// Programmatic UI command sent by an AI agent (analogous to Chrome DevTools CDP commands).
#[non_exhaustive]
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum UiCommand {
    /// Switch active panel (`"waveform"`, `"hierarchy"`, `"cone"`, `"console"`).
    SetPanel(String),
    /// Focus the waveform viewport on `[t_start, t_end]` and optional primary/secondary cursors.
    FocusTime {
        /// Left viewport edge.
        t_start: u64,
        /// Right viewport edge.
        t_end: u64,
        /// Optional primary cursor timestamp (`C1`).
        cursor_primary: Option<u64>,
        /// Optional secondary cursor timestamp (`C2`).
        cursor_secondary: Option<u64>,
    },
    /// Add signals to the waveform viewer (deduplicated, preserving order).
    AddSignals(Vec<String>),
    /// Replace the watched signal list with `paths` (deduplicated, preserving order).
    SetWatchedSignals(Vec<String>),
    /// Remove signals from the waveform viewer.
    RemoveSignals(Vec<String>),
    /// Highlight a causal cone of signal paths in the waveform/schematic views.
    HighlightCone(Vec<String>),
    /// Select a scope in the hierarchy browser.
    SelectScope(String),
    /// Pin a diagnostic annotation callout onto the timeline.
    AddAnnotation {
        /// Anchor timestamp.
        time: u64,
        /// Optional anchor signal path.
        signal_path: Option<String>,
        /// Callout text.
        label: String,
        /// Severity styling.
        severity: AnnotationSeverity,
    },
    /// Clear all diagnostic timeline annotations.
    ClearAnnotations,
    /// Propose an interactive decision card for the human observer.
    ProposeDecision {
        /// Card title.
        title: String,
        /// Evidence summary.
        summary: String,
        /// Selectable options.
        options: Vec<DecisionOption>,
    },
    /// Record the human user's selection (from GUI click or chat prompt) on a pending decision.
    ResolveDecision {
        /// Target decision ID.
        decision_id: u64,
        /// Chosen option ID.
        option_id: String,
        /// Optional user prompt note.
        note: Option<String>,
    },
    /// Dismiss a pending decision card without selecting an option.
    DismissDecision {
        /// Target decision ID.
        decision_id: u64,
    },
}

/// Bridge connecting `svrun` / `svrun mcp` to either a live GUI window or a headless state mirror.
pub trait UiBridge {
    /// Returns the current structured [`UiState`] snapshot.
    fn snapshot(&self) -> UiState;

    /// Applies a [`UiCommand`], returning the updated [`UiState`].
    fn apply(&mut self, cmd: UiCommand) -> UiState;

    /// Convenience helper focusing the UI on causal evidence (panel, viewport, watched signals,
    /// highlighted driver cone, and an optional diagnostic annotation).
    #[allow(clippy::too_many_arguments)]
    fn focus_causal_evidence(
        &mut self,
        panel: Option<&str>,
        t_start: u64,
        t_end: u64,
        cursor_primary: Option<u64>,
        cursor_secondary: Option<u64>,
        signals: Vec<String>,
        cone: Vec<String>,
        annotation: Option<(u64, Option<String>, String, AnnotationSeverity)>,
    ) -> UiState {
        if let Some(p) = panel {
            let _ = self.apply(UiCommand::SetPanel(p.to_string()));
        }
        let _ = self.apply(UiCommand::FocusTime {
            t_start,
            t_end,
            cursor_primary,
            cursor_secondary,
        });
        if !signals.is_empty() {
            let _ = self.apply(UiCommand::AddSignals(signals));
        }
        let mut state = self.apply(UiCommand::HighlightCone(cone));
        if let Some((time, signal_path, label, severity)) = annotation {
            state = self.apply(UiCommand::AddAnnotation {
                time,
                signal_path,
                label,
                severity,
            });
        }
        state
    }
}

/// Deterministic in-memory [`UiBridge`] used when no desktop GUI is attached (and in unit/MCP tests).
///
/// A future `apps/svrun-studio` GUI connects a live IPC/WebSocket bridge implementing the exact
/// same [`UiBridge`] trait so agents and users share one unified state machine.
#[derive(Clone, Debug, Default)]
pub struct HeadlessUiBridge {
    state: UiState,
    next_annotation_id: u64,
    next_decision_id: u64,
}

impl HeadlessUiBridge {
    /// Creates an empty [`HeadlessUiBridge`] optionally bound to `session_id`.
    #[must_use]
    pub fn new(session_id: Option<String>) -> Self {
        Self {
            state: UiState {
                session_id,
                ..UiState::default()
            },
            next_annotation_id: 0,
            next_decision_id: 0,
        }
    }

    /// Binds the UI state mirror to `session_id`.
    pub fn bind_session(&mut self, session_id: Option<String>) {
        self.state.session_id = session_id;
        self.state.revision += 1;
    }
}

impl UiBridge for HeadlessUiBridge {
    fn snapshot(&self) -> UiState {
        self.state.clone()
    }

    fn apply(&mut self, cmd: UiCommand) -> UiState {
        match cmd {
            UiCommand::SetPanel(panel) => {
                self.state.active_panel = panel;
            }
            UiCommand::FocusTime {
                t_start,
                t_end,
                cursor_primary,
                cursor_secondary,
            } => {
                self.state.viewport = UiViewport {
                    t_start,
                    t_end: t_end.max(t_start),
                    cursor_primary,
                    cursor_secondary,
                };
            }
            UiCommand::AddSignals(paths) => {
                for p in paths {
                    if !self.state.watched_signals.contains(&p) {
                        self.state.watched_signals.push(p);
                    }
                }
            }
            UiCommand::SetWatchedSignals(paths) => {
                self.state.watched_signals.clear();
                for p in paths {
                    if !self.state.watched_signals.contains(&p) {
                        self.state.watched_signals.push(p);
                    }
                }
            }
            UiCommand::RemoveSignals(paths) => {
                self.state
                    .watched_signals
                    .retain(|existing| !paths.contains(existing));
            }
            UiCommand::HighlightCone(paths) => {
                self.state.highlighted_cone = paths;
            }
            UiCommand::SelectScope(scope) => {
                self.state.selected_scope = Some(scope);
            }
            UiCommand::AddAnnotation {
                time,
                signal_path,
                label,
                severity,
            } => {
                self.next_annotation_id += 1;
                self.state.annotations.push(UiAnnotation {
                    id: self.next_annotation_id,
                    time,
                    signal_path,
                    label,
                    severity,
                });
            }
            UiCommand::ClearAnnotations => {
                self.state.annotations.clear();
            }
            UiCommand::ProposeDecision {
                title,
                summary,
                options,
            } => {
                self.next_decision_id += 1;
                self.state.decisions.push(UiDecision {
                    id: self.next_decision_id,
                    title,
                    summary,
                    options,
                    status: DecisionStatus::Pending,
                });
            }
            UiCommand::ResolveDecision {
                decision_id,
                option_id,
                note,
            } => {
                if let Some(dec) = self
                    .state
                    .decisions
                    .iter_mut()
                    .find(|d| d.id == decision_id)
                {
                    dec.status = DecisionStatus::Resolved { option_id, note };
                }
            }
            UiCommand::DismissDecision { decision_id } => {
                if let Some(dec) = self
                    .state
                    .decisions
                    .iter_mut()
                    .find(|d| d.id == decision_id)
                {
                    dec.status = DecisionStatus::Dismissed;
                }
            }
        }
        self.state.revision += 1;
        self.state.clone()
    }
}

impl HeadlessUiBridge {
    /// Replaces the local mirror state with an authoritative [`UiState`] snapshot received from a
    /// live desktop workbench, keeping local annotation/decision ID counters monotonic.
    pub fn sync_from(&mut self, state: UiState) {
        if let Some(max_ann) = state.annotations.iter().map(|a| a.id).max() {
            self.next_annotation_id = self.next_annotation_id.max(max_ann);
        }
        if let Some(max_dec) = state.decisions.iter().map(|d| d.id).max() {
            self.next_decision_id = self.next_decision_id.max(max_dec);
        }
        self.state = state;
    }
}

impl UiState {
    /// Parses a `svrun.ui_state/1` JSON payload back into a [`UiState`] using only `std`
    /// (zero external `serde` dependency).
    pub fn from_json(raw: &str) -> Result<Self, String> {
        let val = JsonVal::parse(raw)?;
        Self::from_json_val(&val)
    }

    fn from_json_val(val: &JsonVal) -> Result<Self, String> {
        let obj = val
            .as_object()
            .ok_or_else(|| "expected JSON object for UiState".to_string())?;
        if let Some(schema) = obj.get("schema").and_then(JsonVal::as_str) {
            if schema != "svrun.ui_state/1" {
                return Err(format!("unsupported UiState schema '{schema}'"));
            }
        }
        let revision = obj.get("revision").and_then(JsonVal::as_u64).unwrap_or(0);
        let active_panel = obj
            .get("active_panel")
            .and_then(JsonVal::as_str)
            .unwrap_or("waveform")
            .to_string();
        let session_id = obj
            .get("session_id")
            .and_then(JsonVal::as_str)
            .map(ToString::to_string);

        let viewport = match obj.get("viewport").and_then(JsonVal::as_object) {
            Some(vp) => UiViewport {
                t_start: vp.get("t_start").and_then(JsonVal::as_u64).unwrap_or(0),
                t_end: vp.get("t_end").and_then(JsonVal::as_u64).unwrap_or(100),
                cursor_primary: vp.get("cursor_primary").and_then(JsonVal::as_u64),
                cursor_secondary: vp.get("cursor_secondary").and_then(JsonVal::as_u64),
            },
            None => UiViewport::default(),
        };

        let watched_signals = extract_str_vec(obj.get("watched_signals"));
        let highlighted_cone = extract_str_vec(obj.get("highlighted_cone"));
        let selected_scope = obj
            .get("selected_scope")
            .and_then(JsonVal::as_str)
            .map(ToString::to_string);

        let mut annotations = Vec::new();
        if let Some(arr) = obj.get("annotations").and_then(JsonVal::as_array) {
            for item in arr {
                let Some(ann_map) = item.as_object() else {
                    continue;
                };
                let severity = match ann_map
                    .get("severity")
                    .and_then(JsonVal::as_str)
                    .unwrap_or("info")
                {
                    "warning" => AnnotationSeverity::Warning,
                    "error" => AnnotationSeverity::Error,
                    _ => AnnotationSeverity::Info,
                };
                annotations.push(UiAnnotation {
                    id: ann_map.get("id").and_then(JsonVal::as_u64).unwrap_or(0),
                    time: ann_map.get("time").and_then(JsonVal::as_u64).unwrap_or(0),
                    signal_path: ann_map
                        .get("signal_path")
                        .and_then(JsonVal::as_str)
                        .map(ToString::to_string),
                    label: ann_map
                        .get("label")
                        .and_then(JsonVal::as_str)
                        .unwrap_or("")
                        .to_string(),
                    severity,
                });
            }
        }

        let mut decisions = Vec::new();
        if let Some(arr) = obj.get("decisions").and_then(JsonVal::as_array) {
            for item in arr {
                let Some(dec_map) = item.as_object() else {
                    continue;
                };
                let mut options = Vec::new();
                if let Some(oarr) = dec_map.get("options").and_then(JsonVal::as_array) {
                    for oitem in oarr {
                        let Some(opt_map) = oitem.as_object() else {
                            continue;
                        };
                        options.push(DecisionOption {
                            id: opt_map
                                .get("id")
                                .and_then(JsonVal::as_str)
                                .unwrap_or("")
                                .to_string(),
                            label: opt_map
                                .get("label")
                                .and_then(JsonVal::as_str)
                                .unwrap_or("")
                                .to_string(),
                            description: opt_map
                                .get("description")
                                .and_then(JsonVal::as_str)
                                .unwrap_or("")
                                .to_string(),
                        });
                    }
                }
                let status = match dec_map.get("status").and_then(JsonVal::as_object) {
                    Some(status_map) => match status_map
                        .get("state")
                        .and_then(JsonVal::as_str)
                        .unwrap_or("pending")
                    {
                        "resolved" => DecisionStatus::Resolved {
                            option_id: status_map
                                .get("option_id")
                                .and_then(JsonVal::as_str)
                                .unwrap_or("")
                                .to_string(),
                            note: status_map
                                .get("note")
                                .and_then(JsonVal::as_str)
                                .map(ToString::to_string),
                        },
                        "dismissed" => DecisionStatus::Dismissed,
                        _ => DecisionStatus::Pending,
                    },
                    None => DecisionStatus::Pending,
                };
                decisions.push(UiDecision {
                    id: dec_map.get("id").and_then(JsonVal::as_u64).unwrap_or(0),
                    title: dec_map
                        .get("title")
                        .and_then(JsonVal::as_str)
                        .unwrap_or("")
                        .to_string(),
                    summary: dec_map
                        .get("summary")
                        .and_then(JsonVal::as_str)
                        .unwrap_or("")
                        .to_string(),
                    options,
                    status,
                });
            }
        }

        Ok(Self {
            active_panel,
            session_id,
            viewport,
            watched_signals,
            highlighted_cone,
            selected_scope,
            annotations,
            decisions,
            revision,
        })
    }
}

impl UiCommand {
    /// Serializes this [`UiCommand`] into compact JSON compatible with `SVRun Studio`'s live
    /// mailbox bridge and `--driver` command parser (`action` schema).
    #[must_use]
    pub fn to_json(&self) -> String {
        use std::fmt::Write as _;

        let mut out = String::with_capacity(256);
        match self {
            Self::SetPanel(panel) => {
                out.push_str("{\"action\":\"set_panel\",\"panel\":");
                push_json_str(&mut out, panel);
                out.push('}');
            }
            Self::FocusTime {
                t_start,
                t_end,
                cursor_primary,
                cursor_secondary,
            } => {
                let _ = write!(
                    out,
                    "{{\"action\":\"focus_time\",\"t_start\":{t_start},\"t_end\":{t_end},\"cursor_primary\":"
                );
                push_opt_u64(&mut out, *cursor_primary);
                out.push_str(",\"cursor_secondary\":");
                push_opt_u64(&mut out, *cursor_secondary);
                out.push('}');
            }
            Self::AddSignals(paths) => {
                out.push_str("{\"action\":\"add_signals\",\"signals\":");
                push_json_str_array(&mut out, paths);
                out.push('}');
            }
            Self::SetWatchedSignals(paths) => {
                out.push_str("{\"action\":\"set_watched_signals\",\"signals\":");
                push_json_str_array(&mut out, paths);
                out.push('}');
            }
            Self::RemoveSignals(paths) => {
                out.push_str("{\"action\":\"remove_signals\",\"signals\":");
                push_json_str_array(&mut out, paths);
                out.push('}');
            }
            Self::HighlightCone(paths) => {
                out.push_str("{\"action\":\"highlight_cone\",\"signals\":");
                push_json_str_array(&mut out, paths);
                out.push('}');
            }
            Self::SelectScope(scope) => {
                out.push_str("{\"action\":\"select_scope\",\"scope\":");
                push_json_str(&mut out, scope);
                out.push('}');
            }
            Self::AddAnnotation {
                time,
                signal_path,
                label,
                severity,
            } => {
                let _ = write!(
                    out,
                    "{{\"action\":\"add_annotation\",\"time\":{time},\"signal_path\":"
                );
                push_opt_json_str(&mut out, signal_path.as_deref());
                out.push_str(",\"label\":");
                push_json_str(&mut out, label);
                out.push_str(",\"severity\":");
                push_json_str(&mut out, severity.as_str());
                out.push('}');
            }
            Self::ClearAnnotations => {
                out.push_str("{\"action\":\"clear_annotations\"}");
            }
            Self::ProposeDecision {
                title,
                summary,
                options,
            } => {
                out.push_str("{\"action\":\"propose_decision\",\"title\":");
                push_json_str(&mut out, title);
                out.push_str(",\"summary\":");
                push_json_str(&mut out, summary);
                out.push_str(",\"options\":[");
                for (i, opt) in options.iter().enumerate() {
                    if i > 0 {
                        out.push(',');
                    }
                    out.push_str("{\"id\":");
                    push_json_str(&mut out, &opt.id);
                    out.push_str(",\"label\":");
                    push_json_str(&mut out, &opt.label);
                    out.push_str(",\"description\":");
                    push_json_str(&mut out, &opt.description);
                    out.push('}');
                }
                out.push_str("]}");
            }
            Self::ResolveDecision {
                decision_id,
                option_id,
                note,
            } => {
                let _ = write!(
                    out,
                    "{{\"action\":\"resolve_decision\",\"decision_id\":{decision_id},\"option_id\":"
                );
                push_json_str(&mut out, option_id);
                out.push_str(",\"note\":");
                push_opt_json_str(&mut out, note.as_deref());
                out.push('}');
            }
            Self::DismissDecision { decision_id } => {
                let _ = write!(
                    out,
                    "{{\"action\":\"dismiss_decision\",\"decision_id\":{decision_id}}}"
                );
            }
        }
        out
    }
}

fn push_json_str_array(out: &mut String, items: &[String]) {
    out.push('[');
    for (i, s) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        push_json_str(out, s);
    }
    out.push(']');
}

/// Returns the default `~/.svrun/live-bridge` directory (ignoring [`STUDIO_BRIDGE_ENV_VAR`]).
#[must_use]
pub fn default_home_studio_bridge_dir() -> PathBuf {
    if let Some(home) = std::env::var_os("HOME").filter(|v| !v.is_empty()) {
        return PathBuf::from(home).join(".svrun").join("live-bridge");
    }
    if let Some(profile) = std::env::var_os("USERPROFILE").filter(|v| !v.is_empty()) {
        return PathBuf::from(profile).join(".svrun").join("live-bridge");
    }
    std::env::temp_dir().join("svrun-live-bridge")
}

/// Returns the configured live bridge directory: `$SVRUN_STUDIO_BRIDGE_DIR` if set and non-empty,
/// otherwise [`default_home_studio_bridge_dir`].
#[must_use]
pub fn default_studio_bridge_dir() -> PathBuf {
    if let Some(override_dir) = std::env::var_os(STUDIO_BRIDGE_ENV_VAR).filter(|v| !v.is_empty()) {
        return PathBuf::from(override_dir);
    }
    default_home_studio_bridge_dir()
}

/// Atomically writes `content` to `path` via a sibling temporary file + rename so concurrent
/// readers never observe partial JSON.
pub fn write_atomic_file(path: &Path, content: &[u8]) -> std::io::Result<()> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
    }
    let seq = ATOMIC_TMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let file_name = path
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("payload");
    let tmp_name = format!(".tmp-{file_name}-{}-{seq}", std::process::id());
    let tmp_path = path.with_file_name(tmp_name);
    fs::write(&tmp_path, content)?;
    if let Err(err) = fs::rename(&tmp_path, path) {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }
    Ok(())
}

/// Returns the current wall-clock timestamp in Unix epoch milliseconds.
#[must_use]
pub fn unix_epoch_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_millis() as u64)
}

/// Heartbeat record written periodically by a live `SVRun Studio` instance to `heartbeat.json`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StudioHeartbeat {
    /// OS process identifier of the running `SVRun Studio` process.
    pub pid: u32,
    /// Optional loopback HTTP `--driver` port bound by `SVRun Studio`.
    pub driver_port: Option<u16>,
    /// Unix epoch milliseconds when this heartbeat was last refreshed.
    pub updated_ms: u64,
}

impl StudioHeartbeat {
    /// Serializes this heartbeat into compact JSON (`{"pid":...,"driver_port":...,"updated_ms":...}`).
    #[must_use]
    pub fn to_json(&self) -> String {
        use std::fmt::Write as _;

        let mut out = String::with_capacity(96);
        let _ = write!(out, "{{\"pid\":{},\"driver_port\":", self.pid);
        push_opt_u64(&mut out, self.driver_port.map(u64::from));
        let _ = write!(out, ",\"updated_ms\":{}}}", self.updated_ms);
        out
    }

    /// Parses a `heartbeat.json` payload written by `SVRun Studio`.
    pub fn from_json(raw: &str) -> Result<Self, String> {
        let val = JsonVal::parse(raw)?;
        let obj = val
            .as_object()
            .ok_or_else(|| "expected JSON object for StudioHeartbeat".to_string())?;
        let pid = obj
            .get("pid")
            .and_then(JsonVal::as_u64)
            .ok_or_else(|| "heartbeat missing integer 'pid'".to_string())? as u32;
        let driver_port = obj
            .get("driver_port")
            .and_then(JsonVal::as_u64)
            .map(|p| p as u16);
        let updated_ms = obj
            .get("updated_ms")
            .and_then(JsonVal::as_u64)
            .ok_or_else(|| "heartbeat missing integer 'updated_ms'".to_string())?;
        Ok(Self {
            pid,
            driver_port,
            updated_ms,
        })
    }

    /// Returns `true` if this heartbeat was updated within `ttl` of `now_ms`.
    #[must_use]
    pub fn is_fresh_at(&self, now_ms: u64, ttl: Duration) -> bool {
        let ttl_ms = ttl.as_millis() as u64;
        now_ms.saturating_sub(self.updated_ms) <= ttl_ms
    }
}

/// Pure-`std` atomic filesystem mailbox [`UiBridge`] connecting `svrun mcp` to a live
/// `SVRun Studio` desktop window without any network or HTTP dependencies.
///
/// Protocol layout inside `dir`:
/// - `heartbeat.json`: written by `SVRun Studio` with `pid`, `driver_port`, `updated_ms`.
/// - `ui_state.json`: atomically updated by `SVRun Studio` on every `UiState` mutation.
/// - `inbox/cmd-<seq>-<id>.json`: atomically dropped by [`FileMailboxUiBridge::apply`].
/// - `outbox/ack-<id>.json`: atomically written by `SVRun Studio` with the resulting `UiState`.
///
/// When `SVRun Studio` is not running (missing or stale `heartbeat.json`) or fails to ack within
/// `ack_timeout`, [`FileMailboxUiBridge`] falls back cleanly to its local [`HeadlessUiBridge`]
/// mirror so headless MCP workflows never break.
#[derive(Clone, Debug)]
pub struct FileMailboxUiBridge {
    dir: PathBuf,
    fallback: HeadlessUiBridge,
    ack_timeout: Duration,
    heartbeat_ttl: Duration,
    seq: u64,
}

impl FileMailboxUiBridge {
    /// Creates a new [`FileMailboxUiBridge`] targeting `dir`.
    ///
    /// Does not create directories on disk until [`Self::ensure_dirs`] is called or a live Studio
    /// heartbeat is detected, keeping pure-headless runs free of filesystem side effects.
    #[must_use]
    pub fn new(dir: impl Into<PathBuf>) -> Self {
        Self {
            dir: dir.into(),
            fallback: HeadlessUiBridge::new(None),
            ack_timeout: Duration::from_millis(DEFAULT_BRIDGE_ACK_TIMEOUT_MS),
            heartbeat_ttl: Duration::from_millis(DEFAULT_BRIDGE_HEARTBEAT_TTL_MS),
            seq: 0,
        }
    }

    /// Overrides the maximum duration to wait for `outbox/ack-<id>.json`.
    #[must_use]
    pub const fn with_ack_timeout(mut self, timeout: Duration) -> Self {
        self.ack_timeout = timeout;
        self
    }

    /// Overrides the maximum age of `heartbeat.json` considered live.
    #[must_use]
    pub const fn with_heartbeat_ttl(mut self, ttl: Duration) -> Self {
        self.heartbeat_ttl = ttl;
        self
    }

    /// Returns the mailbox directory path.
    #[must_use]
    pub fn bridge_dir(&self) -> &Path {
        &self.dir
    }

    /// Ensures the mailbox root, `inbox/`, and `outbox/` directories exist.
    pub fn ensure_dirs(&self) -> std::io::Result<()> {
        fs::create_dir_all(self.dir.join("inbox"))?;
        fs::create_dir_all(self.dir.join("outbox"))?;
        Ok(())
    }

    /// Reads and parses `heartbeat.json` if present and valid.
    #[must_use]
    pub fn read_heartbeat(&self) -> Option<StudioHeartbeat> {
        let raw = fs::read_to_string(self.dir.join("heartbeat.json")).ok()?;
        StudioHeartbeat::from_json(&raw).ok()
    }

    /// Returns `true` when a live `SVRun Studio` heartbeat is fresh in `dir/heartbeat.json`.
    #[must_use]
    pub fn is_studio_live(&self) -> bool {
        self.read_heartbeat()
            .is_some_and(|hb| hb.is_fresh_at(unix_epoch_ms(), self.heartbeat_ttl))
    }

    fn read_live_state(&self) -> Option<UiState> {
        let raw = fs::read_to_string(self.dir.join("ui_state.json")).ok()?;
        UiState::from_json(&raw).ok()
    }

    fn parse_ack_state(raw: &str) -> Result<UiState, String> {
        let val = JsonVal::parse(raw)?;
        if let Some(obj) = val.as_object() {
            if let Some(inner) = obj.get("ui_state") {
                return UiState::from_json_val(inner);
            }
            if let Some(err) = obj.get("error").and_then(JsonVal::as_str) {
                return Err(err.to_string());
            }
        }
        UiState::from_json_val(&val)
    }

    fn try_apply_live(&mut self, cmd: &UiCommand) -> Option<UiState> {
        if !self.is_studio_live() {
            return None;
        }
        if self.ensure_dirs().is_err() {
            return None;
        }
        self.seq += 1;
        let now_ms = unix_epoch_ms();
        let id = format!("{}-{now_ms}-{}", std::process::id(), self.seq);
        let inbox_file = self
            .dir
            .join("inbox")
            .join(format!("cmd-{:012}-{id}.json", self.seq));
        let ack_file = self.dir.join("outbox").join(format!("ack-{id}.json"));

        let mut envelope = String::with_capacity(320);
        envelope.push_str("{\"id\":");
        push_json_str(&mut envelope, &id);
        envelope.push_str(",\"seq\":");
        envelope.push_str(&self.seq.to_string());
        envelope.push_str(",\"source\":\"svrun-mcp\",\"sent_ms\":");
        envelope.push_str(&now_ms.to_string());
        envelope.push_str(",\"command\":");
        envelope.push_str(&cmd.to_json());
        envelope.push('}');

        if write_atomic_file(&inbox_file, envelope.as_bytes()).is_err() {
            return None;
        }

        let deadline = Instant::now() + self.ack_timeout;
        loop {
            if let Ok(raw) = fs::read_to_string(&ack_file) {
                let _ = fs::remove_file(&ack_file);
                if let Ok(state) = Self::parse_ack_state(&raw) {
                    self.fallback.sync_from(state.clone());
                    return Some(state);
                }
                return None;
            }
            if Instant::now() >= deadline {
                let _ = fs::remove_file(&inbox_file);
                return None;
            }
            thread::sleep(Duration::from_millis(12));
        }
    }
}

impl UiBridge for FileMailboxUiBridge {
    fn snapshot(&self) -> UiState {
        if self.is_studio_live() {
            if let Some(state) = self.read_live_state() {
                return state;
            }
        }
        self.fallback.snapshot()
    }

    fn apply(&mut self, cmd: UiCommand) -> UiState {
        if let Some(live_state) = self.try_apply_live(&cmd) {
            return live_state;
        }
        self.fallback.apply(cmd)
    }
}

// ---------------------------------------------------------------------------
// Minimal pure-std RFC 8259 JSON parser (zero external crate dependencies)
// ---------------------------------------------------------------------------

#[derive(Clone, Debug)]
enum JsonVal {
    Null,
    Bool,
    Num(u64),
    Str(String),
    Arr(Vec<JsonVal>),
    Obj(BTreeMap<String, JsonVal>),
}

impl JsonVal {
    fn parse(raw: &str) -> Result<Self, String> {
        let mut p = JsonParser {
            bytes: raw.as_bytes(),
            pos: 0,
        };
        let v = p.parse_value()?;
        p.skip_ws();
        if p.pos != p.bytes.len() {
            return Err(format!("trailing JSON bytes at offset {}", p.pos));
        }
        Ok(v)
    }

    const fn as_u64(&self) -> Option<u64> {
        match self {
            Self::Num(n) => Some(*n),
            _ => None,
        }
    }

    fn as_str(&self) -> Option<&str> {
        match self {
            Self::Str(s) => Some(s.as_str()),
            _ => None,
        }
    }

    fn as_array(&self) -> Option<&[JsonVal]> {
        match self {
            Self::Arr(v) => Some(v.as_slice()),
            _ => None,
        }
    }

    const fn as_object(&self) -> Option<&BTreeMap<String, JsonVal>> {
        match self {
            Self::Obj(m) => Some(m),
            _ => None,
        }
    }
}

fn extract_str_vec(val: Option<&JsonVal>) -> Vec<String> {
    val.and_then(JsonVal::as_array)
        .map(|arr| {
            arr.iter()
                .filter_map(|v| v.as_str().map(ToString::to_string))
                .collect()
        })
        .unwrap_or_default()
}

struct JsonParser<'a> {
    bytes: &'a [u8],
    pos: usize,
}

impl JsonParser<'_> {
    fn skip_ws(&mut self) {
        while let Some(&b) = self.bytes.get(self.pos) {
            if matches!(b, b' ' | b'\t' | b'\r' | b'\n') {
                self.pos += 1;
            } else {
                break;
            }
        }
    }

    fn peek(&self) -> Option<u8> {
        self.bytes.get(self.pos).copied()
    }

    fn next_byte(&mut self) -> Result<u8, String> {
        let b = self
            .bytes
            .get(self.pos)
            .copied()
            .ok_or_else(|| "unexpected end of JSON input".to_string())?;
        self.pos += 1;
        Ok(b)
    }

    fn parse_value(&mut self) -> Result<JsonVal, String> {
        self.skip_ws();
        match self.peek() {
            Some(b'{') => self.parse_object(),
            Some(b'[') => self.parse_array(),
            Some(b'"') => self.parse_string().map(JsonVal::Str),
            Some(b't') => {
                self.expect_bytes(b"true")?;
                Ok(JsonVal::Bool)
            }
            Some(b'f') => {
                self.expect_bytes(b"false")?;
                Ok(JsonVal::Bool)
            }
            Some(b'n') => {
                self.expect_bytes(b"null")?;
                Ok(JsonVal::Null)
            }
            Some(b'-' | b'0'..=b'9') => self.parse_number(),
            Some(other) => Err(format!(
                "unexpected JSON token '{}' at offset {}",
                other as char, self.pos
            )),
            None => Err("unexpected end of JSON input".to_string()),
        }
    }

    fn expect_bytes(&mut self, expected: &[u8]) -> Result<(), String> {
        for &eb in expected {
            let got = self.next_byte()?;
            if got != eb {
                return Err(format!("invalid JSON literal at offset {}", self.pos));
            }
        }
        Ok(())
    }

    fn parse_object(&mut self) -> Result<JsonVal, String> {
        let _ = self.next_byte()?; // '{'
        let mut map = BTreeMap::new();
        self.skip_ws();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            return Ok(JsonVal::Obj(map));
        }
        loop {
            self.skip_ws();
            let key = self.parse_string()?;
            self.skip_ws();
            if self.next_byte()? != b':' {
                return Err(format!(
                    "expected ':' in JSON object at offset {}",
                    self.pos
                ));
            }
            let val = self.parse_value()?;
            map.insert(key, val);
            self.skip_ws();
            match self.next_byte()? {
                b',' => {}
                b'}' => break,
                _ => {
                    return Err(format!(
                        "expected ',' or '}}' in JSON object at offset {}",
                        self.pos
                    ));
                }
            }
        }
        Ok(JsonVal::Obj(map))
    }

    fn parse_array(&mut self) -> Result<JsonVal, String> {
        let _ = self.next_byte()?; // '['
        let mut items = Vec::new();
        self.skip_ws();
        if self.peek() == Some(b']') {
            self.pos += 1;
            return Ok(JsonVal::Arr(items));
        }
        loop {
            let val = self.parse_value()?;
            items.push(val);
            self.skip_ws();
            match self.next_byte()? {
                b',' => {}
                b']' => break,
                _ => {
                    return Err(format!(
                        "expected ',' or ']' in JSON array at offset {}",
                        self.pos
                    ));
                }
            }
        }
        Ok(JsonVal::Arr(items))
    }

    fn parse_string(&mut self) -> Result<String, String> {
        if self.next_byte()? != b'"' {
            return Err(format!("expected '\"' at offset {}", self.pos));
        }
        let mut out = String::new();
        loop {
            let b = self.next_byte()?;
            match b {
                b'"' => return Ok(out),
                b'\\' => {
                    let esc = self.next_byte()?;
                    match esc {
                        b'"' => out.push('"'),
                        b'\\' => out.push('\\'),
                        b'/' => out.push('/'),
                        b'b' => out.push('\u{0008}'),
                        b'f' => out.push('\u{000C}'),
                        b'n' => out.push('\n'),
                        b'r' => out.push('\r'),
                        b't' => out.push('\t'),
                        b'u' => {
                            let code = self.parse_hex4()?;
                            if (0xD800..=0xDBFF).contains(&code)
                                && self.bytes.get(self.pos..self.pos + 2) == Some(b"\\u")
                            {
                                self.pos += 2;
                                let low = self.parse_hex4()?;
                                if (0xDC00..=0xDFFF).contains(&low) {
                                    let combined = 0x1_0000
                                        + ((u32::from(code) - 0xD800) << 10)
                                        + (u32::from(low) - 0xDC00);
                                    if let Some(ch) = char::from_u32(combined) {
                                        out.push(ch);
                                        continue;
                                    }
                                }
                            }
                            if let Some(ch) = char::from_u32(u32::from(code)) {
                                out.push(ch);
                            }
                        }
                        other => {
                            return Err(format!("invalid JSON escape '\\{}'", other as char));
                        }
                    }
                }
                c if c < 0x80 => out.push(c as char),
                first => {
                    // Multi-byte UTF-8 sequence copied verbatim.
                    let start = self.pos - 1;
                    let width = if (first & 0xE0) == 0xC0 {
                        2
                    } else if (first & 0xF0) == 0xE0 {
                        3
                    } else if (first & 0xF8) == 0xF0 {
                        4
                    } else {
                        return Err(format!("invalid UTF-8 byte in JSON string at {start}"));
                    };
                    let end = start + width;
                    let slice = self
                        .bytes
                        .get(start..end)
                        .ok_or_else(|| "truncated UTF-8 sequence in JSON string".to_string())?;
                    let s = std::str::from_utf8(slice)
                        .map_err(|_| "invalid UTF-8 sequence in JSON string".to_string())?;
                    out.push_str(s);
                    self.pos = end;
                }
            }
        }
    }

    fn parse_hex4(&mut self) -> Result<u16, String> {
        let mut val = 0u16;
        for _ in 0..4 {
            let b = self.next_byte()?;
            let digit = match b {
                b'0'..=b'9' => u16::from(b - b'0'),
                b'a'..=b'f' => u16::from(b - b'a' + 10),
                b'A'..=b'F' => u16::from(b - b'A' + 10),
                _ => return Err(format!("invalid \\uXXXX hex digit at offset {}", self.pos)),
            };
            val = (val << 4) | digit;
        }
        Ok(val)
    }

    fn parse_number(&mut self) -> Result<JsonVal, String> {
        let start = self.pos;
        if self.peek() == Some(b'-') {
            self.pos += 1;
        }
        while let Some(b) = self.peek() {
            if b.is_ascii_digit() || matches!(b, b'.' | b'e' | b'E' | b'+' | b'-') {
                self.pos += 1;
            } else {
                break;
            }
        }
        let raw = std::str::from_utf8(&self.bytes[start..self.pos])
            .map_err(|_| "invalid UTF-8 number".to_string())?;
        if let Ok(n) = raw.parse::<u64>() {
            Ok(JsonVal::Num(n))
        } else if let Ok(f) = raw.parse::<f64>() {
            Ok(JsonVal::Num(f.max(0.0) as u64))
        } else {
            Err(format!("invalid JSON number '{raw}'"))
        }
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    #[test]
    fn ui_state_json_roundtrip_preserves_all_fields() {
        let mut h = HeadlessUiBridge::new(Some("studio-live".to_string()));
        let _ = h.apply(UiCommand::SetPanel("schematic".to_string()));
        let _ = h.apply(UiCommand::FocusTime {
            t_start: 15,
            t_end: 95,
            cursor_primary: Some(35),
            cursor_secondary: Some(25),
        });
        let _ = h.apply(UiCommand::AddSignals(vec![
            "top.clk".to_string(),
            "top.data_out".to_string(),
        ]));
        let _ = h.apply(UiCommand::HighlightCone(vec![
            "top.data_out".to_string(),
            "top.stage1_q".to_string(),
        ]));
        let _ = h.apply(UiCommand::SelectScope("top".to_string()));
        let _ = h.apply(UiCommand::AddAnnotation {
            time: 35,
            signal_path: Some("top.stage1_q".to_string()),
            label: "X origin \"quoted\"\nline2".to_string(),
            severity: AnnotationSeverity::Error,
        });
        let _ = h.apply(UiCommand::ProposeDecision {
            title: "Fix reset?".to_string(),
            summary: "Add stage1_q <= 8'h00;".to_string(),
            options: vec![DecisionOption {
                id: "fix".to_string(),
                label: "Apply fix".to_string(),
                description: "Reset flop".to_string(),
            }],
        });
        let st = h.apply(UiCommand::ResolveDecision {
            decision_id: 1,
            option_id: "fix".to_string(),
            note: Some("verified @ t=35".to_string()),
        });

        let json = st.to_json();
        let parsed = UiState::from_json(&json).expect("roundtrip parse");
        assert_eq!(parsed, st);
    }

    #[test]
    fn file_mailbox_bridge_falls_back_when_offline_and_syncs_when_live() {
        let dir = std::env::temp_dir().join(format!(
            "svrun_ui_mailbox_unit_{}_{}",
            std::process::id(),
            unix_epoch_ms()
        ));
        let mut bridge = FileMailboxUiBridge::new(&dir)
            .with_ack_timeout(Duration::from_millis(500))
            .with_heartbeat_ttl(Duration::from_secs(5));

        // Offline: falls back cleanly to HeadlessUiBridge with zero directory creation.
        assert!(!bridge.is_studio_live());
        let s0 = bridge.snapshot();
        assert_eq!(s0.revision, 0);
        let s1 = bridge.apply(UiCommand::SetPanel("console".to_string()));
        assert_eq!(s1.active_panel, "console");
        assert_eq!(s1.revision, 1);

        // Bring simulated Studio peer online.
        bridge.ensure_dirs().expect("create mailbox dirs");
        let hb = StudioHeartbeat {
            pid: std::process::id(),
            driver_port: Some(7474),
            updated_ms: unix_epoch_ms(),
        };
        write_atomic_file(&dir.join("heartbeat.json"), hb.to_json().as_bytes())
            .expect("write heartbeat");
        let mut studio_state = HeadlessUiBridge::new(Some("studio-live".to_string()));
        let live_snap = studio_state.apply(UiCommand::SelectScope("x_origin_pipe".to_string()));
        write_atomic_file(&dir.join("ui_state.json"), live_snap.to_json().as_bytes())
            .expect("write ui_state");

        assert!(bridge.is_studio_live());
        assert_eq!(
            bridge.snapshot().selected_scope.as_deref(),
            Some("x_origin_pipe")
        );

        let _ = fs::remove_dir_all(&dir);
    }
}
