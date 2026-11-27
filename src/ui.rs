//! Chrome-DevTools-style AI-controlled UI protocol and live state model.
//!
//! Decouples `svrun`'s simulation and MCP control plane from any concrete GUI framework
//! (`apps/svrun-studio` in `egui`/`wgpu` or Tauri/PulseWave). An AI agent inspects the live
//! UI via [`UiState`] (structured semantic snapshot, analogous to Playwright's accessibility
//! tree / Chrome DevTools CDP), drives viewport/waveform/highlight actions via [`UiCommand`],
//! drops diagnostic [`UiAnnotation`] callouts, and presents interactive [`UiDecision`] cards
//! so a human engineer can observe the UI live and steer decisions via clicks or prompts.
//!
//! **Zero `svlang` and zero GUI crate dependencies.**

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
