//! Native Metal (`eframe`/`egui` + `wgpu`) desktop studio UI for `svrun`.
//!
//! Renders planar 4-state waveforms (`0`/`1`/`X`/`Z`) directly from [`svrun_wavedb::WaveDb`],
//! displays causal driver cones and `file:line` RTL source previews, hosts interactive
//! Human-in-the-Loop [`svrun::UiDecision`] cards, and connects to local Ollama via
//! [`svrun_ai`] without blocking the 120 FPS render loop.

use std::collections::{BTreeMap, BTreeSet};
use std::path::PathBuf;
use std::sync::Arc;
use std::thread;

use egui::{
    Align2, Color32, CornerRadius, FontId, Pos2, Rect, RichText, ScrollArea, Sense, Stroke,
    StrokeKind, Vec2,
};
use svrun::{AnnotationSeverity, DecisionStatus, HeadlessUiBridge, UiBridge, UiCommand, UiState};
use svrun_ai::{
    diagnose_with_ui, nl_query_wavedb_with_ui, AiCompanion, AiConfig, DiagnoseRequest,
    DiagnoseSource, NlQueryRequest,
};
use svrun_wavedb::{EvidencePayload, WaveBit4, WaveDb, WaveSignalId, WaveValue};

use crate::controller::SharedController;
use crate::demo::DemoKind;

const ROW_HEIGHT: f32 = 30.0;
const RULER_HEIGHT: f32 = 28.0;
const LABEL_COL_WIDTH: f32 = 225.0;

const COL_BG: Color32 = Color32::from_rgb(15, 18, 24);
const COL_ROW_ALT: Color32 = Color32::from_rgb(20, 24, 32);
const COL_ROW_CONE: Color32 = Color32::from_rgb(38, 30, 18);
const COL_GRID: Color32 = Color32::from_rgb(36, 42, 54);
const COL_ONE: Color32 = Color32::from_rgb(64, 212, 134);
const COL_ZERO: Color32 = Color32::from_rgb(86, 178, 240);
const COL_X: Color32 = Color32::from_rgb(235, 82, 82);
const COL_X_FILL: Color32 = Color32::from_rgba_premultiplied(150, 32, 32, 95);
const COL_Z: Color32 = Color32::from_rgb(238, 184, 62);
const COL_Z_FILL: Color32 = Color32::from_rgba_premultiplied(140, 102, 24, 80);
const COL_BUS_FILL: Color32 = Color32::from_rgba_premultiplied(28, 62, 94, 120);
const COL_CURSOR_C1: Color32 = Color32::from_rgb(252, 211, 77);
const COL_CURSOR_C2: Color32 = Color32::from_rgb(56, 189, 248);

/// Native `eframe::App` implementation for `SVRun Studio`.
pub struct StudioApp {
    controller: SharedController,
    path_input: String,
    max_time_input: String,
    signal_filter: String,
    prompt_input: String,
    decision_notes: BTreeMap<u64, String>,
    selected_demo: DemoKind,
    bottom_tab: BottomTab,
    status_banner: Option<(String, bool)>,
    max_time_default: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum BottomTab {
    CausalCone,
    SourcePreview,
    EvidenceJson,
    Console,
}

struct SidebarRow {
    path: String,
    width: u32,
    val_str: String,
    has_x: bool,
    has_z: bool,
}

impl StudioApp {
    /// Constructs a [`StudioApp`] bound to `controller` and registers the `egui` repaint hook.
    #[must_use]
    pub fn new(
        cc: &eframe::CreationContext<'_>,
        controller: SharedController,
        max_time_default: u64,
    ) -> Self {
        cc.egui_ctx.set_visuals(egui::Visuals::dark());
        let ctx_clone = cc.egui_ctx.clone();
        if let Ok(mut guard) = controller.lock() {
            guard.set_repaint_hook(Arc::new(move || {
                ctx_clone.request_repaint();
            }));
        }

        let path_input = controller
            .lock()
            .ok()
            .and_then(|g| {
                g.workspace
                    .source_path
                    .as_ref()
                    .map(|p| p.display().to_string())
            })
            .unwrap_or_default();

        Self {
            controller,
            path_input,
            max_time_input: max_time_default.to_string(),
            signal_filter: String::new(),
            prompt_input: String::new(),
            decision_notes: BTreeMap::new(),
            selected_demo: DemoKind::XOriginPipeline,
            bottom_tab: BottomTab::CausalCone,
            status_banner: None,
            max_time_default,
        }
    }

    fn launch_ollama_query(&mut self, question: &str, run_diagnose: bool) {
        let trimmed = question.trim().to_string();
        if trimmed.is_empty() && !run_diagnose {
            return;
        }
        let (db, ollama_url, cursor_time, target_sig) = {
            let Ok(mut guard) = self.controller.lock() else {
                return;
            };
            if guard.ai_busy {
                return;
            }
            guard.ai_busy = true;
            let state = guard.snapshot();
            let t = state
                .viewport
                .cursor_primary
                .unwrap_or_else(|| guard.workspace.db.end_time());
            let target = state
                .highlighted_cone
                .first()
                .or_else(|| state.watched_signals.first())
                .cloned();
            let ollama_url = guard.ollama_url.clone();
            guard.push_console(
                "ollama",
                if run_diagnose {
                    "Running local Ollama diagnose...".to_string()
                } else {
                    format!("Querying Ollama: {trimmed}")
                },
                format!("Endpoint: {ollama_url}"),
            );
            (guard.clone_wavedb(), ollama_url, t, target)
        };

        let controller = Arc::clone(&self.controller);
        let _ = thread::Builder::new()
            .name("svrun-studio-ollama".to_string())
            .spawn(move || {
                let mut cfg = AiConfig::from_env();
                cfg.ollama_url = ollama_url;
                cfg.allow_fallback = true;

                let outcome: Result<(String, String, Option<svrun_wavedb::EvidencePacket>, UiState), String> =
                    AiCompanion::from_config(cfg)
                        .map_err(|e| e.to_string())
                        .and_then(|companion| {
                            let mut temp_ui = HeadlessUiBridge::new(Some("studio-live".to_string()));
                            if run_diagnose {
                                let mut req = DiagnoseRequest::new(DiagnoseSource::WaveDb(&db));
                                req.signal = target_sig;
                                req.time = Some(cursor_time);
                                let res = diagnose_with_ui(&companion, &req, &mut temp_ui)
                                    .map_err(|e| e.to_string())?;
                                let detail = format!(
                                    "Model: {} | Confidence: {}\nRoot Cause: {}\nExplanation: {}\nRecommended Fix: {}",
                                    res.model,
                                    res.confidence,
                                    res.root_cause,
                                    res.explanation,
                                    res.recommended_fix
                                );
                                let pkt = res.evidence_packets.into_iter().next();
                                Ok((
                                    format!("Diagnosis ({})", res.target),
                                    detail,
                                    pkt,
                                    res.ui_state,
                                ))
                            } else {
                                let req = NlQueryRequest::new(trimmed);
                                let res = nl_query_wavedb_with_ui(&companion, &db, &mut temp_ui, &req)
                                    .map_err(|e| e.to_string())?;
                                let detail = format!(
                                    "Model: {} | Seam: {}\n{}",
                                    res.model, res.plan.seam, res.answer
                                );
                                let pkt = res.evidence_packets.into_iter().next();
                                Ok((
                                    format!("Ollama Answer ({})", res.plan.seam),
                                    detail,
                                    pkt,
                                    res.ui_state,
                                ))
                            }
                        });

                if let Ok(mut guard) = controller.lock() {
                    guard.ai_busy = false;
                    match outcome {
                        Ok((headline, detail, pkt, new_ui)) => {
                            if !new_ui.watched_signals.is_empty() {
                                let _ = guard.apply(UiCommand::AddSignals(new_ui.watched_signals));
                            }
                            if !new_ui.highlighted_cone.is_empty() {
                                let _ =
                                    guard.apply(UiCommand::HighlightCone(new_ui.highlighted_cone));
                            }
                            let _ = guard.apply(UiCommand::FocusTime {
                                t_start: new_ui.viewport.t_start,
                                t_end: new_ui.viewport.t_end,
                                cursor_primary: new_ui.viewport.cursor_primary,
                                cursor_secondary: new_ui.viewport.cursor_secondary,
                            });
                            if let Some(p) = pkt {
                                guard.set_last_evidence(p);
                            }
                            guard.push_console("ollama", headline, detail);
                        }
                        Err(err) => {
                            guard.push_console("error", "Ollama request failed", err);
                        }
                    }
                    guard.request_repaint();
                }
            });
    }

    fn render_top_toolbar(&mut self, ctx: &egui::Context) {
        egui::TopBottomPanel::top("svrun_top_bar").show(ctx, |ui| {
            ui.horizontal_wrapped(|ui| {
                ui.label(
                    RichText::new("SVRun Studio")
                        .strong()
                        .size(16.0)
                        .color(Color32::from_rgb(125, 211, 252)),
                );
                ui.separator();

                let prev_demo = self.selected_demo;
                egui::ComboBox::from_id_salt("demo_picker")
                    .selected_text(self.selected_demo.label())
                    .show_ui(ui, |ui| {
                        for demo in DemoKind::ALL {
                            ui.selectable_value(&mut self.selected_demo, demo, demo.label());
                        }
                    });
                if self.selected_demo != prev_demo {
                    if let Ok(mut guard) = self.controller.lock() {
                        match guard.load_demo_workspace(self.selected_demo) {
                            Ok(()) => {
                                self.status_banner = Some((
                                    format!("Loaded demo: {}", self.selected_demo.label()),
                                    false,
                                ));
                            }
                            Err(e) => self.status_banner = Some((e, true)),
                        }
                    }
                }

                ui.separator();
                ui.label("File (.sv/.vcd/.fst):");
                ui.add(
                    egui::TextEdit::singleline(&mut self.path_input)
                        .desired_width(220.0)
                        .hint_text("/path/to/design.sv or trace.fst"),
                );
                ui.label("Max t:");
                ui.add(egui::TextEdit::singleline(&mut self.max_time_input).desired_width(58.0));
                if ui.button("Load / Sim").clicked() {
                    let path = PathBuf::from(self.path_input.trim());
                    let max_t = self
                        .max_time_input
                        .trim()
                        .parse::<u64>()
                        .unwrap_or(self.max_time_default);
                    if let Ok(mut guard) = self.controller.lock() {
                        match guard.load_file_workspace(&path, max_t) {
                            Ok(()) => {
                                self.status_banner =
                                    Some((format!("Loaded {}", path.display()), false));
                            }
                            Err(e) => self.status_banner = Some((e, true)),
                        }
                    }
                }

                ui.separator();
                if ui.button("Zoom +").clicked() {
                    self.zoom_viewport(0.5);
                }
                if ui.button("Zoom -").clicked() {
                    self.zoom_viewport(2.0);
                }
                if ui.button("Fit All").clicked() {
                    if let Ok(mut guard) = self.controller.lock() {
                        let end_t = guard.workspace.db.end_time().max(20);
                        let c1 = guard.snapshot().viewport.cursor_primary;
                        let c2 = guard.snapshot().viewport.cursor_secondary;
                        let _ = guard.apply(UiCommand::FocusTime {
                            t_start: 0,
                            t_end: end_t,
                            cursor_primary: c1,
                            cursor_secondary: c2,
                        });
                    }
                }

                ui.separator();
                if let Ok(guard) = self.controller.lock() {
                    let st = guard.snapshot();
                    let driver_text = guard.driver_port.map_or_else(
                        || "driver: off".to_string(),
                        |p| format!("driver: 127.0.0.1:{p}"),
                    );
                    ui.label(
                        RichText::new(format!("{driver_text}  |  rev #{}", st.revision))
                            .monospace()
                            .size(11.5)
                            .color(Color32::from_rgb(148, 163, 184)),
                    );
                }
            });

            if let Some((msg, is_err)) = &self.status_banner {
                let col = if *is_err { COL_X } else { COL_ONE };
                ui.label(RichText::new(msg).color(col).size(11.5));
            }
        });
    }

    fn zoom_viewport(&self, factor: f64) {
        let Ok(mut guard) = self.controller.lock() else {
            return;
        };
        let end_max = guard.workspace.db.end_time().max(20);
        let vp = guard.snapshot().viewport;
        let span = vp.t_end.saturating_sub(vp.t_start).max(2);
        let center = vp
            .cursor_primary
            .filter(|&c| c >= vp.t_start && c <= vp.t_end)
            .unwrap_or_else(|| vp.t_start + span / 2);
        let new_span = ((span as f64) * factor).round().clamp(4.0, end_max as f64) as u64;
        let half = new_span / 2;
        let mut new_start = center.saturating_sub(half);
        let mut new_end = new_start.saturating_add(new_span);
        if new_end > end_max {
            new_end = end_max;
            new_start = new_end.saturating_sub(new_span);
        }
        let _ = guard.apply(UiCommand::FocusTime {
            t_start: new_start,
            t_end: new_end.max(new_start + 1),
            cursor_primary: vp.cursor_primary,
            cursor_secondary: vp.cursor_secondary,
        });
    }

    fn render_hierarchy_sidebar(&mut self, ctx: &egui::Context) {
        egui::SidePanel::left("svrun_hierarchy")
            .default_width(250.0)
            .resizable(true)
            .show(ctx, |ui| {
                ui.heading("Design Hierarchy");
                ui.horizontal(|ui| {
                    ui.label("Filter:");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.signal_filter)
                            .desired_width(165.0)
                            .hint_text("signal / scope"),
                    );
                });
                ui.separator();

                let snapshot_data = {
                    let Ok(guard) = self.controller.lock() else {
                        return;
                    };
                    let ui_state = guard.snapshot();
                    let c1 = ui_state
                        .viewport
                        .cursor_primary
                        .unwrap_or_else(|| guard.workspace.db.end_time());
                    let scopes = guard.scopes_map();
                    let mut sig_rows: BTreeMap<String, Vec<SidebarRow>> = BTreeMap::new();
                    for (scope, paths) in scopes {
                        let mut rows = Vec::new();
                        for path in paths {
                            if !self.signal_filter.is_empty()
                                && !path
                                    .to_ascii_lowercase()
                                    .contains(&self.signal_filter.to_ascii_lowercase())
                            {
                                continue;
                            }
                            if let Some(id) = guard.workspace.db.signal_id(&path) {
                                let width =
                                    guard.workspace.db.signal_meta(id).map_or(1, |m| m.width);
                                let val = guard.workspace.db.value_at(id, c1);
                                let (val_str, has_x, has_z) = val.map_or_else(
                                    || ("?".to_string(), false, false),
                                    |v| {
                                        let s = guard
                                            .workspace
                                            .db
                                            .format_value_for_signal(id, &v, None);
                                        (s, v.has_x(), v.has_z())
                                    },
                                );
                                rows.push(SidebarRow {
                                    path,
                                    width,
                                    val_str,
                                    has_x,
                                    has_z,
                                });
                            }
                        }
                        if !rows.is_empty() {
                            sig_rows.insert(scope, rows);
                        }
                    }
                    (ui_state, c1, sig_rows)
                };

                let (ui_state, c1, sig_rows) = snapshot_data;
                let watched: BTreeSet<&str> = ui_state
                    .watched_signals
                    .iter()
                    .map(String::as_str)
                    .collect();

                ScrollArea::vertical().show(ui, |ui| {
                    for (scope, rows) in sig_rows {
                        egui::CollapsingHeader::new(RichText::new(&scope).strong())
                            .default_open(true)
                            .show(ui, |ui| {
                                for SidebarRow {
                                    path,
                                    width,
                                    val_str,
                                    has_x,
                                    has_z,
                                } in rows
                                {
                                    let short_name =
                                        path.rsplit_once('.').map_or(path.as_str(), |(_, n)| n);
                                    let is_watched = watched.contains(path.as_str());
                                    ui.horizontal(|ui| {
                                        let toggle_label = if is_watched { "−" } else { "+" };
                                        if ui.small_button(toggle_label).clicked() {
                                            if let Ok(mut guard) = self.controller.lock() {
                                                let cmd = if is_watched {
                                                    UiCommand::RemoveSignals(vec![path.clone()])
                                                } else {
                                                    UiCommand::AddSignals(vec![path.clone()])
                                                };
                                                let _ = guard.apply(cmd);
                                            }
                                        }
                                        let width_tag = if width > 1 {
                                            format!("{short_name}[{}:0]", width - 1)
                                        } else {
                                            short_name.to_string()
                                        };
                                        let val_col = if has_x {
                                            COL_X
                                        } else if has_z {
                                            COL_Z
                                        } else {
                                            COL_ONE
                                        };
                                        ui.label(RichText::new(width_tag).monospace().size(11.5));
                                        ui.label(
                                            RichText::new(&val_str)
                                                .monospace()
                                                .size(11.0)
                                                .color(val_col),
                                        );
                                        if ui.small_button("Cone").clicked() {
                                            if let Ok(mut guard) = self.controller.lock() {
                                                let _ = guard
                                                    .run_active_driver_cone(&path, c1, 6, true);
                                            }
                                            self.bottom_tab = BottomTab::CausalCone;
                                        }
                                        if has_x && ui.small_button("X?").clicked() {
                                            if let Ok(mut guard) = self.controller.lock() {
                                                let _ = guard.run_find_x_origin(&path, c1, true);
                                            }
                                            self.bottom_tab = BottomTab::CausalCone;
                                        }
                                    });
                                }
                            });
                    }
                });
            });
    }

    fn render_ai_and_decisions_dock(&mut self, ctx: &egui::Context) {
        egui::SidePanel::right("svrun_ai_dock")
            .default_width(320.0)
            .resizable(true)
            .show(ctx, |ui| {
                ui.heading("AI Copilot & Decisions");

                let (ai_busy, ollama_url, decisions, console) = {
                    let Ok(guard) = self.controller.lock() else {
                        return;
                    };
                    (
                        guard.ai_busy,
                        guard.ollama_url.clone(),
                        guard.snapshot().decisions,
                        guard.console.clone(),
                    )
                };

                ui.label(
                    RichText::new(format!("Local Ollama: {ollama_url}"))
                        .monospace()
                        .size(11.0)
                        .color(Color32::from_rgb(148, 163, 184)),
                );

                ui.horizontal(|ui| {
                    let resp = ui.add(
                        egui::TextEdit::singleline(&mut self.prompt_input)
                            .desired_width(210.0)
                            .hint_text("Ask Ollama (e.g. why is data_out X?)"),
                    );
                    let enter_pressed =
                        resp.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter));
                    if (ui.add_enabled(!ai_busy, egui::Button::new("Ask")).clicked()
                        || enter_pressed)
                        && !ai_busy
                    {
                        let q = self.prompt_input.clone();
                        self.launch_ollama_query(&q, false);
                    }
                });

                ui.horizontal(|ui| {
                    if ui
                        .add_enabled(!ai_busy, egui::Button::new("Diagnose @ C1"))
                        .clicked()
                    {
                        self.launch_ollama_query("", true);
                    }
                    if ui.button("Inspect Scope @ C1").clicked() {
                        if let Ok(mut guard) = self.controller.lock() {
                            let c1 = guard
                                .snapshot()
                                .viewport
                                .cursor_primary
                                .unwrap_or_else(|| guard.workspace.db.end_time());
                            let _ = guard.run_inspect_state("*", c1, 32, false);
                        }
                        self.bottom_tab = BottomTab::EvidenceJson;
                    }
                    if ai_busy {
                        ui.spinner();
                    }
                });

                ui.separator();
                ui.label(RichText::new("HITL Decision Cards").strong());

                ScrollArea::vertical()
                    .id_salt("decisions_scroll")
                    .max_height(260.0)
                    .show(ui, |ui| {
                        if decisions.is_empty() {
                            ui.label(
                                RichText::new("No active decision cards.")
                                    .italics()
                                    .color(Color32::GRAY),
                            );
                        }
                        for dec in &decisions {
                            egui::Frame::group(ui.style())
                                .fill(Color32::from_rgb(24, 29, 39))
                                .corner_radius(CornerRadius::same(6))
                                .show(ui, |ui| {
                                    let badge = match &dec.status {
                                        DecisionStatus::Pending => {
                                            RichText::new("[PENDING]").color(COL_Z).strong()
                                        }
                                        DecisionStatus::Resolved { option_id, .. } => {
                                            RichText::new(format!("[RESOLVED: {option_id}]"))
                                                .color(COL_ONE)
                                                .strong()
                                        }
                                        DecisionStatus::Dismissed => {
                                            RichText::new("[DISMISSED]").color(Color32::GRAY)
                                        }
                                    };
                                    ui.horizontal_wrapped(|ui| {
                                        ui.label(badge);
                                        ui.label(RichText::new(&dec.title).strong());
                                    });
                                    ui.label(RichText::new(&dec.summary).size(11.5));

                                    if matches!(dec.status, DecisionStatus::Pending) {
                                        let note = self.decision_notes.entry(dec.id).or_default();
                                        ui.add(
                                            egui::TextEdit::singleline(note)
                                                .desired_width(f32::INFINITY)
                                                .hint_text("Optional note for agent..."),
                                        );
                                        let note_opt = if note.trim().is_empty() {
                                            None
                                        } else {
                                            Some(note.trim().to_string())
                                        };
                                        ui.horizontal_wrapped(|ui| {
                                            for opt in &dec.options {
                                                if ui
                                                    .button(&opt.label)
                                                    .on_hover_text(&opt.description)
                                                    .clicked()
                                                {
                                                    self.resolve_decision_card(
                                                        dec.id,
                                                        &opt.id,
                                                        note_opt.clone(),
                                                    );
                                                }
                                            }
                                            if ui.small_button("Dismiss").clicked() {
                                                if let Ok(mut guard) = self.controller.lock() {
                                                    let _ =
                                                        guard.apply(UiCommand::DismissDecision {
                                                            decision_id: dec.id,
                                                        });
                                                }
                                            }
                                        });
                                    }
                                });
                            ui.add_space(4.0);
                        }
                    });

                ui.separator();
                ui.label(RichText::new("Activity & Copilot Log").strong());
                ScrollArea::vertical()
                    .id_salt("ai_log_scroll")
                    .stick_to_bottom(true)
                    .show(ui, |ui| {
                        for entry in console.iter().rev().take(25).rev() {
                            let tag_col = match entry.source.as_str() {
                                "ollama" => Color32::from_rgb(167, 139, 250),
                                "driver" => Color32::from_rgb(56, 189, 248),
                                "evidence" => COL_ONE,
                                "error" => COL_X,
                                _ => Color32::from_rgb(148, 163, 184),
                            };
                            ui.horizontal_wrapped(|ui| {
                                ui.label(
                                    RichText::new(format!("[{}]", entry.source))
                                        .monospace()
                                        .size(11.0)
                                        .color(tag_col),
                                );
                                ui.label(RichText::new(&entry.headline).strong().size(11.5));
                            });
                            if !entry.detail.is_empty() {
                                ui.label(
                                    RichText::new(&entry.detail)
                                        .size(11.0)
                                        .color(Color32::from_rgb(203, 213, 225)),
                                );
                            }
                            ui.add_space(3.0);
                        }
                    });
            });
    }

    fn resolve_decision_card(&mut self, decision_id: u64, option_id: &str, note: Option<String>) {
        if let Ok(mut guard) = self.controller.lock() {
            let _ = guard.apply(UiCommand::ResolveDecision {
                decision_id,
                option_id: option_id.to_string(),
                note,
            });
            match option_id {
                "focus_origin" => {
                    let end_t = guard.workspace.db.end_time().max(20);
                    let focus_t = guard
                        .last_evidence
                        .as_ref()
                        .and_then(|p| match &p.payload {
                            EvidencePayload::FindXOrigin(x) => x.origin_time,
                            _ => None,
                        })
                        .unwrap_or(0);
                    let t_start = focus_t.saturating_sub(15);
                    let t_end = (focus_t + 35).min(end_t).max(t_start + 10);
                    let _ = guard.apply(UiCommand::FocusTime {
                        t_start,
                        t_end,
                        cursor_primary: Some(focus_t),
                        cursor_secondary: Some(focus_t + 10),
                    });
                }
                "inspect_all" => {
                    let c1 = guard
                        .snapshot()
                        .viewport
                        .cursor_primary
                        .unwrap_or_else(|| guard.workspace.db.end_time());
                    let _ = guard.run_inspect_state("*", c1, 32, false);
                    self.bottom_tab = BottomTab::EvidenceJson;
                }
                _ => {}
            }
        }
        if option_id == "ask_ollama" {
            self.launch_ollama_query("", true);
        }
    }

    fn render_bottom_inspector(&mut self, ctx: &egui::Context) {
        egui::TopBottomPanel::bottom("svrun_bottom_inspector")
            .default_height(210.0)
            .resizable(true)
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.selectable_value(&mut self.bottom_tab, BottomTab::CausalCone, "Causal Cone");
                    ui.selectable_value(
                        &mut self.bottom_tab,
                        BottomTab::SourcePreview,
                        "RTL Source (file:line)",
                    );
                    ui.selectable_value(
                        &mut self.bottom_tab,
                        BottomTab::EvidenceJson,
                        "svrun.evidence/1 JSON",
                    );
                    ui.selectable_value(&mut self.bottom_tab, BottomTab::Console, "Sim Output");
                });
                ui.separator();

                let (last_evidence, focused_source, sim_stdout, source_text) = {
                    let Ok(guard) = self.controller.lock() else {
                        return;
                    };
                    let src_text = guard
                        .focused_source
                        .as_ref()
                        .and_then(|(f, _)| guard.source_text_for(f));
                    (
                        guard.last_evidence.clone(),
                        guard.focused_source.clone(),
                        guard.workspace.sim_stdout.clone(),
                        src_text,
                    )
                };

                ScrollArea::vertical().show(ui, |ui| match self.bottom_tab {
                    BottomTab::CausalCone => {
                        render_causal_cone_tab(ui, last_evidence.as_ref(), &self.controller);
                    }
                    BottomTab::SourcePreview => {
                        render_source_preview_tab(
                            ui,
                            focused_source.as_ref(),
                            source_text.as_deref(),
                        );
                    }
                    BottomTab::EvidenceJson => {
                        if let Some(pkt) = &last_evidence {
                            let pretty = serde_json::to_string_pretty(&pkt.to_json_value())
                                .unwrap_or_else(|_| pkt.to_json());
                            ui.add(
                                egui::TextEdit::multiline(&mut pretty.as_str())
                                    .font(egui::TextStyle::Monospace)
                                    .desired_width(f32::INFINITY),
                            );
                        } else {
                            ui.label(
                                "No Evidence Packet generated yet. Click Cone or X? on any signal.",
                            );
                        }
                    }
                    BottomTab::Console => {
                        if sim_stdout.trim().is_empty() {
                            ui.label(
                                "No `$display` / `$strobe` output captured for this workspace.",
                            );
                        } else {
                            ui.label(RichText::new(sim_stdout).monospace());
                        }
                    }
                });
            });
    }

    fn render_waveform_canvas(&mut self, ctx: &egui::Context) {
        egui::CentralPanel::default()
            .frame(egui::Frame::NONE.fill(COL_BG))
            .show(ctx, |ui| {
                let Ok(mut guard) = self.controller.lock() else {
                    return;
                };
                let ui_state = guard.snapshot();
                let vp = ui_state.viewport;
                let end_max = guard.workspace.db.end_time().max(20);
                let t_start = vp.t_start;
                let t_end = vp.t_end.max(t_start + 1);
                let cone_set: BTreeSet<&str> =
                    ui_state.highlighted_cone.iter().map(String::as_str).collect();

                // Header bar with cursor measurements.
                egui::Frame::NONE
                    .fill(Color32::from_rgb(22, 27, 36))
                    .inner_margin(egui::Margin::symmetric(10, 4))
                    .show(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.label(
                                RichText::new(&guard.workspace.title)
                                    .strong()
                                    .color(Color32::WHITE),
                            );
                            ui.separator();
                            let c1_txt = vp
                                .cursor_primary
                                .map_or_else(|| "—".to_string(), |t| format!("{t}"));
                            let c2_txt = vp
                                .cursor_secondary
                                .map_or_else(|| "—".to_string(), |t| format!("{t}"));
                            ui.label(
                                RichText::new(format!("C1: {c1_txt}"))
                                    .monospace()
                                    .color(COL_CURSOR_C1),
                            );
                            ui.label(
                                RichText::new(format!("C2: {c2_txt}"))
                                    .monospace()
                                    .color(COL_CURSOR_C2),
                            );
                            if let (Some(c1), Some(c2)) = (vp.cursor_primary, vp.cursor_secondary) {
                                ui.label(
                                    RichText::new(format!("Δt: {}", c1.abs_diff(c2)))
                                        .monospace()
                                        .color(COL_ONE),
                                );
                            }
                            ui.separator();
                            ui.label(
                                RichText::new(format!(
                                    "Window: [{t_start}, {t_end}] / {end_max}  |  Scroll: zoom, Drag: pan, Click: C1, Shift+Click: C2"
                                ))
                                .size(11.0)
                                .color(Color32::from_rgb(148, 163, 184)),
                            );
                        });
                    });

                let watched = ui_state.watched_signals.clone();
                let mut pending_cmd: Option<UiCommand> = None;

                ScrollArea::vertical().show(ui, |ui| {
                    let total_height =
                        (RULER_HEIGHT + (watched.len().max(1) as f32) * ROW_HEIGHT + 16.0)
                            .max(ui.available_height());
                    let desired = Vec2::new(ui.available_width().max(400.0), total_height);
                    let (rect, response) = ui.allocate_exact_size(desired, Sense::click_and_drag());
                    let painter = ui.painter_at(rect);

                    let wave_left = rect.left() + LABEL_COL_WIDTH;
                    let wave_width = (rect.right() - wave_left).max(80.0);
                    let wave_rect = Rect::from_min_max(
                        Pos2::new(wave_left, rect.top()),
                        Pos2::new(rect.right(), rect.bottom()),
                    );

                    // Mouse wheel zoom & horizontal drag pan inside waveform area.
                    if let Some(pointer_pos) = response.hover_pos() {
                        if wave_rect.contains(pointer_pos) {
                            let scroll_y = ui.input(|i| i.smooth_scroll_delta.y);
                            if scroll_y.abs() > 0.5 {
                                let factor = if scroll_y > 0.0 { 0.8 } else { 1.25 };
                                let rel = ((pointer_pos.x - wave_left) / wave_width).clamp(0.0, 1.0);
                                let span = (t_end - t_start).max(2);
                                let anchor = t_start + ((span as f64) * f64::from(rel)) as u64;
                                let new_span =
                                    ((span as f64) * factor).round().clamp(4.0, end_max as f64)
                                        as u64;
                                let mut ns = anchor
                                    .saturating_sub(((new_span as f64) * f64::from(rel)) as u64);
                                let mut ne = ns.saturating_add(new_span);
                                if ne > end_max {
                                    ne = end_max;
                                    ns = ne.saturating_sub(new_span);
                                }
                                pending_cmd = Some(UiCommand::FocusTime {
                                    t_start: ns,
                                    t_end: ne.max(ns + 1),
                                    cursor_primary: vp.cursor_primary,
                                    cursor_secondary: vp.cursor_secondary,
                                });
                            }
                        }
                    }

                    if response.dragged() {
                        let dx = response.drag_delta().x;
                        if dx.abs() > 0.5 {
                            let span = (t_end - t_start).max(1);
                            let dt = ((f64::from(-dx) / f64::from(wave_width)) * (span as f64))
                                .round() as i64;
                            if dt != 0 {
                                let max_start = end_max.saturating_sub(span);
                                let ns = if dt > 0 {
                                    t_start.saturating_add(dt as u64).min(max_start)
                                } else {
                                    t_start.saturating_sub(dt.unsigned_abs())
                                };
                                pending_cmd = Some(UiCommand::FocusTime {
                                    t_start: ns,
                                    t_end: ns.saturating_add(span).min(end_max).max(ns + 1),
                                    cursor_primary: vp.cursor_primary,
                                    cursor_secondary: vp.cursor_secondary,
                                });
                            }
                        }
                    }

                    if response.clicked() {
                        if let Some(pos) = response.interact_pointer_pos() {
                            if pos.x >= wave_left {
                                let rel = ((pos.x - wave_left) / wave_width).clamp(0.0, 1.0);
                                let clicked_t = t_start
                                    + (((t_end - t_start) as f64) * f64::from(rel)).round() as u64;
                                let shift = ui.input(|i| i.modifiers.shift);
                                pending_cmd = Some(UiCommand::FocusTime {
                                    t_start,
                                    t_end,
                                    cursor_primary: if shift {
                                        vp.cursor_primary
                                    } else {
                                        Some(clicked_t)
                                    },
                                    cursor_secondary: if shift {
                                        Some(clicked_t)
                                    } else {
                                        vp.cursor_secondary
                                    },
                                });
                            }
                        }
                    }

                    // Draw time ruler.
                    let ruler_rect = Rect::from_min_max(
                        rect.min,
                        Pos2::new(rect.right(), rect.top() + RULER_HEIGHT),
                    );
                    painter.rect_filled(ruler_rect, 0.0, Color32::from_rgb(24, 29, 39));
                    painter.line_segment(
                        [
                            Pos2::new(rect.left(), ruler_rect.bottom()),
                            Pos2::new(rect.right(), ruler_rect.bottom()),
                        ],
                        Stroke::new(1.0_f32, COL_GRID),
                    );
                    painter.text(
                        Pos2::new(rect.left() + 8.0, ruler_rect.center().y),
                        Align2::LEFT_CENTER,
                        "Signal (value @ C1)",
                        FontId::monospace(11.0),
                        Color32::from_rgb(148, 163, 184),
                    );

                    let ticks = 8usize;
                    let span = (t_end - t_start).max(1);
                    for i in 0..=ticks {
                        let frac = (i as f32) / (ticks as f32);
                        let x = wave_left + frac * wave_width;
                        let tick_t = t_start + ((span as f64) * f64::from(frac)).round() as u64;
                        painter.line_segment(
                            [Pos2::new(x, ruler_rect.bottom()), Pos2::new(x, rect.bottom())],
                            Stroke::new(0.75_f32, COL_GRID),
                        );
                        painter.text(
                            Pos2::new(x + 3.0, ruler_rect.center().y),
                            Align2::LEFT_CENTER,
                            format!("{tick_t}"),
                            FontId::monospace(10.5),
                            Color32::from_rgb(148, 163, 184),
                        );
                    }

                    // Vertical separator between labels and waveforms.
                    painter.line_segment(
                        [Pos2::new(wave_left, rect.top()), Pos2::new(wave_left, rect.bottom())],
                        Stroke::new(1.0_f32, Color32::from_rgb(56, 66, 84)),
                    );

                    // Draw each watched signal row.
                    let c1_time = vp.cursor_primary.unwrap_or(t_end);
                    for (idx, path) in watched.iter().enumerate() {
                        let row_top = rect.top() + RULER_HEIGHT + (idx as f32) * ROW_HEIGHT;
                        let row_rect = Rect::from_min_max(
                            Pos2::new(rect.left(), row_top),
                            Pos2::new(rect.right(), row_top + ROW_HEIGHT),
                        );
                        let in_cone = cone_set.contains(path.as_str());
                        let bg = if in_cone {
                            COL_ROW_CONE
                        } else if idx % 2 == 1 {
                            COL_ROW_ALT
                        } else {
                            COL_BG
                        };
                        painter.rect_filled(row_rect, 0.0, bg);
                        painter.line_segment(
                            [
                                Pos2::new(rect.left(), row_rect.bottom()),
                                Pos2::new(rect.right(), row_rect.bottom()),
                            ],
                            Stroke::new(0.5_f32, COL_GRID),
                        );

                        if in_cone {
                            painter.rect_filled(
                                Rect::from_min_max(
                                    Pos2::new(rect.left(), row_top),
                                    Pos2::new(rect.left() + 3.5, row_rect.bottom()),
                                ),
                                0.0,
                                COL_Z,
                            );
                        }

                        if let Some(id) = guard.workspace.db.signal_id(path) {
                            let val_c1 = guard.workspace.db.value_at(id, c1_time);
                            let val_txt = val_c1.as_ref().map_or_else(
                                || "?".to_string(),
                                |v| guard.workspace.db.format_value_for_signal(id, v, None),
                            );
                            let short = path.rsplit_once('.').map_or(path.as_str(), |(_, n)| n);
                            painter.text(
                                Pos2::new(rect.left() + 8.0, row_rect.center().y),
                                Align2::LEFT_CENTER,
                                short,
                                FontId::monospace(11.5),
                                if in_cone { COL_Z } else { Color32::from_rgb(226, 232, 240) },
                            );
                            let vcol = val_c1.as_ref().map_or(Color32::GRAY, |v| {
                                if v.has_x() {
                                    COL_X
                                } else if v.has_z() {
                                    COL_Z
                                } else {
                                    COL_ONE
                                }
                            });
                            painter.text(
                                Pos2::new(wave_left - 8.0, row_rect.center().y),
                                Align2::RIGHT_CENTER,
                                val_txt,
                                FontId::monospace(11.0),
                                vcol,
                            );

                            let row_wave = Rect::from_min_max(
                                Pos2::new(wave_left, row_top + 4.0),
                                Pos2::new(rect.right(), row_rect.bottom() - 4.0),
                            );
                            paint_signal_waveform(
                                &painter,
                                &guard.workspace.db,
                                id,
                                row_wave,
                                t_start,
                                t_end,
                            );
                        }
                    }

                    // Draw annotations pinned onto the timeline.
                    for ann in &ui_state.annotations {
                        if ann.time >= t_start && ann.time <= t_end {
                            let x = time_to_x(ann.time, t_start, t_end, wave_left, wave_width);
                            let col = match ann.severity {
                                AnnotationSeverity::Error => COL_X,
                                AnnotationSeverity::Warning => COL_Z,
                                AnnotationSeverity::Info => COL_CURSOR_C2,
                            };
                            painter.line_segment(
                                [Pos2::new(x, ruler_rect.bottom()), Pos2::new(x, rect.bottom())],
                                Stroke::new(1.5_f32, col),
                            );
                            let badge_rect = Rect::from_min_size(
                                Pos2::new(x + 3.0, ruler_rect.bottom() + 2.0),
                                Vec2::new((ann.label.len() as f32 * 6.5 + 10.0).min(240.0), 18.0),
                            );
                            painter.rect_filled(badge_rect, 3.0, col);
                            painter.text(
                                Pos2::new(badge_rect.left() + 4.0, badge_rect.center().y),
                                Align2::LEFT_CENTER,
                                &ann.label,
                                FontId::monospace(10.0),
                                Color32::BLACK,
                            );
                        }
                    }

                    // Draw C1 and C2 vertical cursors.
                    if let Some(c1) = vp.cursor_primary {
                        if c1 >= t_start && c1 <= t_end {
                            let x = time_to_x(c1, t_start, t_end, wave_left, wave_width);
                            painter.line_segment(
                                [Pos2::new(x, rect.top()), Pos2::new(x, rect.bottom())],
                                Stroke::new(1.5_f32, COL_CURSOR_C1),
                            );
                        }
                    }
                    if let Some(c2) = vp.cursor_secondary {
                        if c2 >= t_start && c2 <= t_end {
                            let x = time_to_x(c2, t_start, t_end, wave_left, wave_width);
                            painter.line_segment(
                                [Pos2::new(x, rect.top()), Pos2::new(x, rect.bottom())],
                                Stroke::new(1.25_f32, COL_CURSOR_C2),
                            );
                        }
                    }
                });

                if let Some(cmd) = pending_cmd {
                    let _ = guard.apply(cmd);
                }
            });
    }
}

impl eframe::App for StudioApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.render_top_toolbar(ctx);
        self.render_hierarchy_sidebar(ctx);
        self.render_ai_and_decisions_dock(ctx);
        self.render_bottom_inspector(ctx);
        self.render_waveform_canvas(ctx);
    }
}

fn time_to_x(t: u64, t_start: u64, t_end: u64, left: f32, width: f32) -> f32 {
    let span = (t_end.saturating_sub(t_start)).max(1) as f64;
    let rel = (t.saturating_sub(t_start) as f64) / span;
    left + (rel as f32) * width
}

fn paint_signal_waveform(
    painter: &egui::Painter,
    db: &WaveDb,
    id: WaveSignalId,
    rect: Rect,
    t_start: u64,
    t_end: u64,
) {
    let Some(meta) = db.signal_meta(id) else {
        return;
    };
    let width_bits = meta.width;
    let samples = db.samples(id);

    // Build settled intervals [(seg_start, seg_end, WaveValue)] clipped to [t_start, t_end].
    let mut cur_val = db
        .value_at(id, t_start)
        .unwrap_or_else(|| meta.init.clone());
    let mut cur_t = t_start;

    let first_idx = samples.partition_point(|s| s.time <= t_start);
    let mut segments: Vec<(u64, u64, WaveValue)> = Vec::new();
    let mut i = first_idx;
    while i < samples.len() && samples[i].time <= t_end {
        let next_t = samples[i].time;
        // Take the last settled delta at `next_t`.
        let mut last_at_t = i;
        while last_at_t + 1 < samples.len() && samples[last_at_t + 1].time == next_t {
            last_at_t += 1;
        }
        if next_t > cur_t {
            segments.push((cur_t, next_t, cur_val));
        }
        cur_val = samples[last_at_t].value.clone();
        cur_t = next_t;
        i = last_at_t + 1;
    }
    if t_end > cur_t {
        segments.push((cur_t, t_end, cur_val));
    }

    let left = rect.left();
    let w = rect.width();

    if width_bits == 1 {
        let mut prev_y: Option<f32> = None;
        for (s_t, e_t, val) in segments {
            let x0 = time_to_x(s_t, t_start, t_end, left, w);
            let x1 = time_to_x(e_t, t_start, t_end, left, w);
            match val.bit(0) {
                WaveBit4::One => {
                    let y = rect.top();
                    if let Some(py) = prev_y {
                        if (py - y).abs() > 0.5 {
                            painter.line_segment(
                                [Pos2::new(x0, py), Pos2::new(x0, y)],
                                Stroke::new(1.5_f32, COL_ONE),
                            );
                        }
                    }
                    painter.line_segment(
                        [Pos2::new(x0, y), Pos2::new(x1, y)],
                        Stroke::new(1.75_f32, COL_ONE),
                    );
                    prev_y = Some(y);
                }
                WaveBit4::Zero => {
                    let y = rect.bottom();
                    if let Some(py) = prev_y {
                        if (py - y).abs() > 0.5 {
                            painter.line_segment(
                                [Pos2::new(x0, py), Pos2::new(x0, y)],
                                Stroke::new(1.5_f32, COL_ZERO),
                            );
                        }
                    }
                    painter.line_segment(
                        [Pos2::new(x0, y), Pos2::new(x1, y)],
                        Stroke::new(1.5_f32, COL_ZERO),
                    );
                    prev_y = Some(y);
                }
                WaveBit4::X => {
                    let seg_rect =
                        Rect::from_min_max(Pos2::new(x0, rect.top()), Pos2::new(x1, rect.bottom()));
                    painter.rect_filled(seg_rect, 0.0, COL_X_FILL);
                    painter.rect_stroke(
                        seg_rect,
                        0.0,
                        Stroke::new(1.25_f32, COL_X),
                        StrokeKind::Inside,
                    );
                    prev_y = Some(rect.center().y);
                }
                WaveBit4::Z => {
                    let y = rect.center().y;
                    painter.line_segment(
                        [Pos2::new(x0, y), Pos2::new(x1, y)],
                        Stroke::new(1.75_f32, COL_Z),
                    );
                    prev_y = Some(y);
                }
            }
        }
    } else {
        for (s_t, e_t, val) in segments {
            let x0 = time_to_x(s_t, t_start, t_end, left, w);
            let x1 = time_to_x(e_t, t_start, t_end, left, w);
            let seg_w = x1 - x0;
            if seg_w < 1.0 {
                continue;
            }
            let (fill, stroke) = if val.has_x() {
                (COL_X_FILL, COL_X)
            } else if val.has_z() {
                (COL_Z_FILL, COL_Z)
            } else {
                (COL_BUS_FILL, COL_ZERO)
            };
            let seg_rect =
                Rect::from_min_max(Pos2::new(x0, rect.top()), Pos2::new(x1, rect.bottom()));
            painter.rect_filled(seg_rect, 2.0, fill);
            painter.rect_stroke(
                seg_rect,
                2.0,
                Stroke::new(1.25_f32, stroke),
                StrokeKind::Inside,
            );
            if seg_w >= 26.0 {
                let txt = db.format_value_for_signal(id, &val, None);
                painter.text(
                    seg_rect.center(),
                    Align2::CENTER_CENTER,
                    txt,
                    FontId::monospace(10.5),
                    Color32::WHITE,
                );
            }
        }
    }
}

fn render_causal_cone_tab(
    ui: &mut egui::Ui,
    pkt: Option<&svrun_wavedb::EvidencePacket>,
    controller: &SharedController,
) {
    let Some(pkt) = pkt else {
        ui.label(
            "Select a signal and click `Cone` or `X?` to compute deterministic causal evidence.",
        );
        return;
    };

    ui.horizontal(|ui| {
        ui.label(RichText::new(format!("Seam: {}", pkt.kind.as_str())).strong());
        ui.label(format!(
            "status={} | ~{} tokens",
            pkt.status, pkt.token_estimate
        ));
    });
    ui.separator();

    match &pkt.payload {
        EvidencePayload::FindXOrigin(p) => {
            ui.label(
                RichText::new(format!(
                    "Target: {} @ t={} ({})  ->  Origin: {} @ t={} ({}) [{}]",
                    p.target,
                    p.query_time,
                    p.target_value,
                    p.origin_signal.as_deref().unwrap_or("none"),
                    p.origin_time
                        .map_or_else(|| "?".to_string(), |t| t.to_string()),
                    p.origin_loc.as_deref().unwrap_or("unattributed"),
                    p.injection_kind.as_deref().unwrap_or("unknown"),
                ))
                .monospace()
                .color(if p.found { COL_X } else { COL_ONE }),
            );
            for step in &p.chain {
                ui.horizontal_wrapped(|ui| {
                    ui.label(
                        RichText::new(format!(
                            "  [depth {}] {} = {} @ t={} (Δ{})",
                            step.depth, step.signal, step.value, step.time, step.delta
                        ))
                        .monospace(),
                    );
                    if let Some(loc) = &step.loc {
                        if ui.link(loc).clicked() {
                            if let Ok(mut guard) = controller.lock() {
                                guard.focused_source = crate::controller::parse_file_line(loc);
                            }
                        }
                    }
                    if let Some(proc_name) = &step.process {
                        ui.label(RichText::new(format!("proc={proc_name}")).color(Color32::GRAY));
                    }
                });
                for b in &step.branches {
                    ui.label(
                        RichText::new(format!(
                            "      branch({}): {} == {} [taken={}]",
                            b.kind, b.condition, b.evaluated, b.taken
                        ))
                        .monospace()
                        .size(11.0)
                        .color(COL_Z),
                    );
                }
            }
        }
        EvidencePayload::ActiveDriverCone(p) => {
            ui.label(
                RichText::new(format!(
                    "Target: {} @ t={} | roots: {}",
                    p.target,
                    p.query_time,
                    p.root_causes.join(", ")
                ))
                .monospace()
                .color(COL_CURSOR_C2),
            );
            for node in &p.chain {
                ui.horizontal_wrapped(|ui| {
                    ui.label(
                        RichText::new(format!(
                            "  [depth {}] {} = {} @ t={} ({})",
                            node.depth, node.path, node.value, node.time, node.source
                        ))
                        .monospace(),
                    );
                    if let Some(loc) = &node.loc {
                        if ui.link(loc).clicked() {
                            if let Ok(mut guard) = controller.lock() {
                                guard.focused_source = crate::controller::parse_file_line(loc);
                            }
                        }
                    }
                });
                for b in &node.branches {
                    ui.label(
                        RichText::new(format!(
                            "      branch({}): {} == {} [taken={}]",
                            b.kind, b.condition, b.evaluated, b.taken
                        ))
                        .monospace()
                        .size(11.0)
                        .color(COL_Z),
                    );
                }
            }
        }
        EvidencePayload::InspectState(p) => {
            ui.label(format!(
                "Inspect '{}' @ t={}: {} matched ({} X, {} Z, {} forced)",
                p.query, p.time, p.total_matched, p.x_count, p.z_count, p.forced_count
            ));
            for sig in &p.signals {
                ui.label(
                    RichText::new(format!("  {} [{}b] = {}", sig.path, sig.width, sig.value))
                        .monospace(),
                );
            }
        }
        EvidencePayload::QueryWaveWindow(p) => {
            ui.label(format!(
                "Window [{}, {}]: {} signals, {} stalls",
                p.t_start,
                p.t_end,
                p.signals.len(),
                p.stall_intervals.len()
            ));
        }
        EvidencePayload::DiffTraces(p) => {
            ui.label(format!(
                "DiffTraces: equivalent={} T_div={:?} x_guards={}",
                p.equivalent,
                p.t_div,
                p.x_guard_violations.len()
            ));
        }
    }
}

fn render_source_preview_tab(
    ui: &mut egui::Ui,
    focused: Option<&(String, u32)>,
    text: Option<&str>,
) {
    let Some((file, target_line)) = focused else {
        ui.label("No `file:line` location focused yet. Click a location link in Causal Cone.");
        return;
    };
    ui.label(
        RichText::new(format!("{file}:{target_line}"))
            .strong()
            .monospace()
            .color(COL_CURSOR_C1),
    );
    ui.separator();
    let Some(content) = text else {
        ui.label("Source file text is not available on disk for this trace.");
        return;
    };
    let start = target_line.saturating_sub(6).max(1);
    let end = target_line + 8;
    for (idx, line_str) in content.lines().enumerate() {
        let ln = (idx as u32) + 1;
        if ln < start || ln > end {
            continue;
        }
        let is_hit = ln == *target_line;
        let prefix = if is_hit { "▶" } else { " " };
        let col = if is_hit {
            COL_CURSOR_C1
        } else {
            Color32::from_rgb(203, 213, 225)
        };
        ui.label(
            RichText::new(format!("{prefix} {ln:>4} | {line_str}"))
                .monospace()
                .color(col),
        );
    }
}

/// Launches the native Metal (`eframe`/`wgpu`) desktop window for `SVRun Studio`.
pub fn run_native_studio(
    controller: SharedController,
    max_time_default: u64,
) -> Result<(), String> {
    let native_options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_title("SVRun Studio — Native Metal Waveform & AI Verification IDE")
            .with_inner_size([1440.0, 900.0])
            .with_min_inner_size([960.0, 600.0]),
        ..eframe::NativeOptions::default()
    };

    eframe::run_native(
        "SVRun Studio",
        native_options,
        Box::new(move |cc| Ok(Box::new(StudioApp::new(cc, controller, max_time_default)))),
    )
    .map_err(|e| format!("failed to launch native SVRun Studio window: {e}"))
}
