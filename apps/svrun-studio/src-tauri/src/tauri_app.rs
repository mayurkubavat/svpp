//! Tauri 2 desktop runtime, IPC commands, and live `svrun://ui-state` event bridge.

use std::path::PathBuf;
use std::sync::Arc;

use serde::Serialize;
use serde_json::Value;
use svrun::{HeadlessUiBridge, UiBridge, UiCommand, UiState};
use svrun_ai::{
    diagnose_with_ui, nl_query_wavedb_with_ui, AiCompanion, AiConfig, DiagnoseRequest,
    DiagnoseSource, NlQueryRequest,
};
use tauri::{Emitter, State};

use crate::controller::SharedController;
use crate::demo::DemoKind;
use crate::driver::parse_ui_command;
use crate::waveform::{
    build_workspace_summary, extract_waveform_window, WaveformWindowPayload, WhatIfForceInput,
    WhatIfResponsePayload, WorkspaceSummary,
};

/// Tauri event name pushed to the frontend whenever `StudioController` state updates.
pub const UI_STATE_EVENT: &str = "svrun://ui-state";

/// Managed Tauri state wrapping [`SharedController`].
pub struct StudioTauriState {
    /// Shared studio controller synchronized with `--driver`.
    pub controller: SharedController,
    /// Default simulation end time for `.sv` files opened from the UI.
    pub max_time_default: u64,
}

/// Source file payload returned by `get_source_file`.
#[derive(Clone, Debug, Serialize)]
pub struct SourceFilePayload {
    /// Requested or resolved source path.
    pub path: String,
    /// Full UTF-8 source text.
    pub text: String,
}

/// Structured response returned by `ask_ollama` and `diagnose_ollama`.
#[derive(Clone, Debug, Serialize)]
pub struct OllamaResponsePayload {
    /// Model name selected by `svrun-ai` router.
    pub model: String,
    /// Short headline describing the inference result.
    pub headline: String,
    /// Grounded diagnostic text or answer body.
    pub detail: String,
    /// Cited `file:line` spans extracted from the evidence/answer.
    pub citations: Vec<String>,
    /// Updated workspace summary snapshot.
    pub workspace: WorkspaceSummary,
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn get_workspace_summary(state: State<'_, StudioTauriState>) -> Result<WorkspaceSummary, String> {
    let guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    Ok(build_workspace_summary(&guard))
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn load_demo(state: State<'_, StudioTauriState>, demo: String) -> Result<WorkspaceSummary, String> {
    let kind = DemoKind::from_key(&demo)?;
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    guard.load_demo_workspace(kind)?;
    Ok(build_workspace_summary(&guard))
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn load_file(
    state: State<'_, StudioTauriState>,
    path: String,
    max_time: Option<u64>,
) -> Result<WorkspaceSummary, String> {
    let trimmed = path.trim();
    if trimmed.is_empty() {
        return Err("file path must not be empty".to_string());
    }
    let limit = max_time.unwrap_or(state.max_time_default).max(1);
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    guard.load_file_workspace(&PathBuf::from(trimmed), limit)?;
    Ok(build_workspace_summary(&guard))
}

#[tauri::command]
async fn pick_native_file() -> Result<Option<String>, String> {
    #[cfg(target_os = "macos")]
    {
        tauri::async_runtime::spawn_blocking(|| {
            let output = std::process::Command::new("osascript")
                .args([
                    "-e",
                    "POSIX path of (choose file with prompt \"Open SystemVerilog (.sv/.v) or Waveform (.vcd/.fst)\" of type {\"sv\", \"v\", \"svh\", \"vcd\", \"fst\", \"public.source-code\", \"public.data\"})",
                ])
                .output()
                .map_err(|e| format!("failed to launch native file dialog: {e}"))?;
            if !output.status.success() {
                // User cancelled dialog (`-128`).
                return Ok(None);
            }
            let picked = String::from_utf8_lossy(&output.stdout).trim().to_string();
            if picked.is_empty() {
                Ok(None)
            } else {
                Ok(Some(picked))
            }
        })
        .await
        .map_err(|e| format!("file dialog task failed: {e}"))?
    }
    #[cfg(not(target_os = "macos"))]
    {
        Ok(None)
    }
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn get_ui_state(state: State<'_, StudioTauriState>) -> Result<Value, String> {
    let guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    serde_json::from_str(&guard.snapshot().to_json())
        .map_err(|e| format!("failed to parse ui_state JSON: {e}"))
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn apply_ui_command(state: State<'_, StudioTauriState>, command: Value) -> Result<Value, String> {
    let cmd = parse_ui_command(&command)?;
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    let next = guard.apply(cmd);
    serde_json::from_str(&next.to_json()).map_err(|e| format!("failed to parse ui_state JSON: {e}"))
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn get_waveform_window(
    state: State<'_, StudioTauriState>,
    signals: Option<Vec<String>>,
    t_start: Option<u64>,
    t_end: Option<u64>,
) -> Result<WaveformWindowPayload, String> {
    let guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    Ok(extract_waveform_window(
        &guard,
        signals.as_deref(),
        t_start,
        t_end,
    ))
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn run_inspect_state(
    state: State<'_, StudioTauriState>,
    query: String,
    time: u64,
    max_signals: Option<usize>,
    sync_ui: Option<bool>,
) -> Result<Value, String> {
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    let pkt = guard.run_inspect_state(
        &query,
        time,
        max_signals.unwrap_or(64),
        sync_ui.unwrap_or(true),
    );
    Ok(pkt.to_json_value())
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn run_active_driver_cone(
    state: State<'_, StudioTauriState>,
    signal: String,
    time: u64,
    max_depth: Option<usize>,
    sync_ui: Option<bool>,
) -> Result<Value, String> {
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    let pkt = guard.run_active_driver_cone(
        &signal,
        time,
        max_depth.unwrap_or(6),
        sync_ui.unwrap_or(true),
    );
    Ok(pkt.to_json_value())
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn run_find_x_origin(
    state: State<'_, StudioTauriState>,
    signal: String,
    time: u64,
    sync_ui: Option<bool>,
) -> Result<Value, String> {
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    let pkt = guard.run_find_x_origin(&signal, time, sync_ui.unwrap_or(true));
    Ok(pkt.to_json_value())
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn run_wave_window(
    state: State<'_, StudioTauriState>,
    signals: Vec<String>,
    t_start: u64,
    t_end: u64,
    sync_ui: Option<bool>,
) -> Result<Value, String> {
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    let pkt = guard.run_wave_window(&signals, t_start, t_end, sync_ui.unwrap_or(false));
    Ok(pkt.to_json_value())
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn run_diff_traces(
    state: State<'_, StudioTauriState>,
    ref_path: String,
    dut_path: Option<String>,
    max_time: Option<u64>,
    clock_signal: Option<String>,
    sync_ui: Option<bool>,
) -> Result<Value, String> {
    let ref_pb = PathBuf::from(ref_path.trim());
    let dut_pb = dut_path
        .as_deref()
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .map(PathBuf::from);
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    let pkt = guard.run_diff_traces(
        &ref_pb,
        dut_pb.as_deref(),
        max_time.unwrap_or(state.max_time_default),
        clock_signal,
        sync_ui.unwrap_or(true),
    )?;
    Ok(pkt.to_json_value())
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn sim_control(
    state: State<'_, StudioTauriState>,
    action: String,
    ticks: Option<u64>,
) -> Result<WorkspaceSummary, String> {
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    match action.as_str() {
        "reset" => guard.sim_reset()?,
        "step_delta" => {
            let _ = guard.sim_step_delta()?;
        }
        "step_time" => {
            let _ = guard.sim_step_time()?;
        }
        "run_ticks" => {
            let _ = guard.sim_run_ticks(ticks.unwrap_or(50))?;
        }
        "run_to_end" => {
            let _ = guard.sim_run_to_end()?;
        }
        other => {
            return Err(format!(
                "unknown sim_control action '{other}' (expected reset|step_delta|step_time|run_ticks|run_to_end)"
            ));
        }
    }
    Ok(build_workspace_summary(&guard))
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn run_what_if(
    state: State<'_, StudioTauriState>,
    forces: Vec<WhatIfForceInput>,
    ticks: Option<u64>,
    at_time: Option<u64>,
) -> Result<WhatIfResponsePayload, String> {
    let mut guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    guard.run_what_if(&forces, ticks.unwrap_or(20), at_time)
}

#[tauri::command]
#[allow(clippy::needless_pass_by_value)]
fn get_source_file(
    state: State<'_, StudioTauriState>,
    path: String,
) -> Result<SourceFilePayload, String> {
    let guard = state
        .controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    let text = guard
        .source_text_for(&path)
        .ok_or_else(|| format!("source file not found: {path}"))?;
    Ok(SourceFilePayload { path, text })
}

#[tauri::command]
async fn ask_ollama(
    state: State<'_, StudioTauriState>,
    question: String,
) -> Result<OllamaResponsePayload, String> {
    let trimmed = question.trim().to_string();
    if trimmed.is_empty() {
        return Err("question must not be empty".to_string());
    }
    run_ollama_task(Arc::clone(&state.controller), Some(trimmed), false).await
}

#[tauri::command]
async fn diagnose_ollama(
    state: State<'_, StudioTauriState>,
    signal: Option<String>,
    time: Option<u64>,
) -> Result<OllamaResponsePayload, String> {
    run_ollama_task_with_target(Arc::clone(&state.controller), signal, time).await
}

async fn run_ollama_task(
    controller: SharedController,
    question: Option<String>,
    run_diagnose: bool,
) -> Result<OllamaResponsePayload, String> {
    if run_diagnose {
        return run_ollama_task_with_target(controller, None, None).await;
    }
    let prompt = question.unwrap_or_default();
    let (db, ollama_url) = {
        let mut guard = controller
            .lock()
            .map_err(|_| "studio state lock poisoned".to_string())?;
        if guard.ai_busy {
            return Err("an Ollama request is already running".to_string());
        }
        guard.ai_busy = true;
        let url = guard.ollama_url.clone();
        guard.push_console(
            "ollama",
            format!("Querying Ollama: {prompt}"),
            format!("Endpoint: {url}"),
        );
        (guard.clone_wavedb(), url)
    };

    let outcome = tauri::async_runtime::spawn_blocking(move || {
        let mut cfg = AiConfig::from_env();
        cfg.ollama_url = ollama_url;
        cfg.allow_fallback = true;
        let companion = AiCompanion::from_config(cfg).map_err(|e| e.to_string())?;
        let mut temp_ui = HeadlessUiBridge::new(Some("studio-live".to_string()));
        let req = NlQueryRequest::new(prompt);
        let res = nl_query_wavedb_with_ui(&companion, &db, &mut temp_ui, &req)
            .map_err(|e| e.to_string())?;
        let headline = format!("Ollama Answer ({})", res.plan.seam);
        let detail = format!(
            "Model: {} | Seam: {}\n{}",
            res.model, res.plan.seam, res.answer
        );
        let citations = extract_citations_from_text(&res.answer);
        let pkt = res.evidence_packets.into_iter().next();
        Ok::<_, String>((res.model, headline, detail, citations, pkt, res.ui_state))
    })
    .await
    .map_err(|e| format!("Ollama task join failed: {e}"))?;

    finalize_ollama_outcome(&controller, outcome)
}

async fn run_ollama_task_with_target(
    controller: SharedController,
    signal: Option<String>,
    time: Option<u64>,
) -> Result<OllamaResponsePayload, String> {
    let (db, ollama_url, cursor_time, target_sig) = {
        let mut guard = controller
            .lock()
            .map_err(|_| "studio state lock poisoned".to_string())?;
        if guard.ai_busy {
            return Err("an Ollama request is already running".to_string());
        }
        guard.ai_busy = true;
        let st = guard.snapshot();
        let t = time
            .or(st.viewport.cursor_primary)
            .unwrap_or_else(|| guard.workspace.db.end_time());
        let target = signal
            .or_else(|| st.highlighted_cone.first().cloned())
            .or_else(|| st.watched_signals.first().cloned());
        let url = guard.ollama_url.clone();
        guard.push_console(
            "ollama",
            "Running local Ollama diagnose...".to_string(),
            format!("Endpoint: {url} @ t={t}"),
        );
        (guard.clone_wavedb(), url, t, target)
    };

    let outcome = tauri::async_runtime::spawn_blocking(move || {
        let mut cfg = AiConfig::from_env();
        cfg.ollama_url = ollama_url;
        cfg.allow_fallback = true;
        let companion = AiCompanion::from_config(cfg).map_err(|e| e.to_string())?;
        let mut temp_ui = HeadlessUiBridge::new(Some("studio-live".to_string()));
        let mut req = DiagnoseRequest::new(DiagnoseSource::WaveDb(&db));
        req.signal = target_sig;
        req.time = Some(cursor_time);
        let res = diagnose_with_ui(&companion, &req, &mut temp_ui).map_err(|e| e.to_string())?;
        let headline = format!("Diagnosis ({})", res.target);
        let detail = format!(
            "Model: {} | Confidence: {}\nRoot Cause: {}\nExplanation: {}\nRecommended Fix: {}",
            res.model, res.confidence, res.root_cause, res.explanation, res.recommended_fix
        );
        let citations = extract_citations_from_text(&detail);
        let pkt = res.evidence_packets.into_iter().next();
        Ok::<_, String>((res.model, headline, detail, citations, pkt, res.ui_state))
    })
    .await
    .map_err(|e| format!("Ollama diagnose task join failed: {e}"))?;

    finalize_ollama_outcome(&controller, outcome)
}

type OllamaRawOutcome = Result<
    (
        String,
        String,
        String,
        Vec<String>,
        Option<svrun_wavedb::EvidencePacket>,
        UiState,
    ),
    String,
>;

fn finalize_ollama_outcome(
    controller: &SharedController,
    outcome: OllamaRawOutcome,
) -> Result<OllamaResponsePayload, String> {
    let mut guard = controller
        .lock()
        .map_err(|_| "studio state lock poisoned".to_string())?;
    guard.ai_busy = false;
    match outcome {
        Ok((model, headline, detail, citations, pkt, new_ui)) => {
            if !new_ui.watched_signals.is_empty() {
                let _ = guard.apply(UiCommand::AddSignals(new_ui.watched_signals));
            }
            if !new_ui.highlighted_cone.is_empty() {
                let _ = guard.apply(UiCommand::HighlightCone(new_ui.highlighted_cone));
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
            guard.push_console("ollama", &headline, &detail);
            let workspace = build_workspace_summary(&guard);
            Ok(OllamaResponsePayload {
                model,
                headline,
                detail,
                citations,
                workspace,
            })
        }
        Err(err) => {
            guard.push_console("error", "Ollama request failed", &err);
            Err(err)
        }
    }
}

fn extract_citations_from_text(text: &str) -> Vec<String> {
    let mut out = Vec::new();
    for raw in
        text.split(|c: char| c.is_whitespace() || matches!(c, '(' | ')' | '[' | ']' | ',' | '`'))
    {
        let token = raw.trim_matches(|c: char| matches!(c, '.' | ';' | '"' | '\''));
        if let Some((file, line_str)) = token.rsplit_once(':') {
            let is_sv = std::path::Path::new(file).extension().is_some_and(|ext| {
                ext.eq_ignore_ascii_case("sv")
                    || ext.eq_ignore_ascii_case("v")
                    || ext.eq_ignore_ascii_case("svh")
            });
            if is_sv
                && line_str.parse::<u32>().is_ok_and(|l| l > 0)
                && !out.iter().any(|existing| existing == token)
            {
                out.push(token.to_string());
            }
        }
    }
    out
}

/// Launches the Tauri 2 desktop workbench window wired to `controller`.
#[allow(clippy::unwrap_used, clippy::expect_used)]
pub fn run_tauri_studio(controller: SharedController, max_time_default: u64) -> Result<(), String> {
    let hook_controller = Arc::clone(&controller);
    tauri::Builder::default()
        .manage(StudioTauriState {
            controller,
            max_time_default,
        })
        .setup(move |app| {
            let handle = app.handle().clone();
            if let Ok(mut guard) = hook_controller.lock() {
                guard.set_state_hook(Arc::new(move |ui_state: &UiState| {
                    if let Ok(val) = serde_json::from_str::<Value>(&ui_state.to_json()) {
                        let _ = handle.emit(UI_STATE_EVENT, val);
                    }
                }));
            }
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![
            get_workspace_summary,
            load_demo,
            load_file,
            pick_native_file,
            get_ui_state,
            apply_ui_command,
            get_waveform_window,
            run_inspect_state,
            run_active_driver_cone,
            run_find_x_origin,
            run_wave_window,
            run_diff_traces,
            sim_control,
            run_what_if,
            get_source_file,
            ask_ollama,
            diagnose_ollama,
        ])
        .run(tauri::generate_context!())
        .map_err(|e| format!("failed to launch SVRun Studio Tauri runtime: {e}"))
}
