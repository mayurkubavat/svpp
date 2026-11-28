//! Pure-`std` atomic filesystem mailbox bridge watcher for `SVRun Studio`.
//!
//! Runs alongside [`crate::driver::DriverServer`] (`127.0.0.1:7474`) so any external `svrun mcp`
//! process (which has zero networking/HTTP dependencies in `svrun` core) can inspect live
//! `svrun.ui_state/1` snapshots, apply [`svrun::UiCommand`] actions onto the live Tauri React
//! workbench, propose HITL decision cards, and receive human clicks/notes immediately.
//!
//! Protocol directory layout (default: `~/.svrun/live-bridge`, overridable via
//! `SVRUN_STUDIO_BRIDGE_DIR` or `--bridge-dir <DIR>`):
//! - `heartbeat.json`: refreshed periodically with `pid`, `driver_port`, and `updated_ms`.
//! - `ui_state.json`: atomically rewritten on every [`crate::controller::StudioController`] mutation.
//! - `inbox/cmd-*.json`: polled every ~30ms, applied in lexicographical order, then removed.
//! - `outbox/ack-<id>.json`: atomically written with `{"id", "ok", "ui_state"}` after applying.

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use serde_json::{json, Value};
use svrun::ui::{
    default_studio_bridge_dir, unix_epoch_ms, write_atomic_file, StudioHeartbeat, UiBridge,
    UiCommand, UiState,
};

use crate::controller::SharedController;
use crate::driver::parse_ui_command;

/// Default polling interval for incoming `inbox/cmd-*.json` files.
const POLL_INTERVAL: Duration = Duration::from_millis(30);
/// Interval between `heartbeat.json` timestamp refreshes.
const HEARTBEAT_INTERVAL: Duration = Duration::from_millis(1_000);

/// Returns the default mailbox bridge directory (`$SVRUN_STUDIO_BRIDGE_DIR` or
/// `~/.svrun/live-bridge`).
#[must_use]
pub fn default_bridge_dir() -> PathBuf {
    default_studio_bridge_dir()
}

/// Running background filesystem mailbox bridge handle.
#[derive(Debug)]
pub struct MailboxBridge {
    dir: PathBuf,
    shutdown: Arc<AtomicBool>,
    handle: Option<JoinHandle<()>>,
}

impl MailboxBridge {
    /// Starts the live atomic mailbox watcher on `dir`, attached to `controller`.
    pub fn start(dir: impl Into<PathBuf>, controller: SharedController) -> Result<Self, String> {
        let dir = dir.into();
        fs::create_dir_all(dir.join("inbox"))
            .map_err(|e| format!("failed to create mailbox inbox {}: {e}", dir.display()))?;
        fs::create_dir_all(dir.join("outbox"))
            .map_err(|e| format!("failed to create mailbox outbox {}: {e}", dir.display()))?;

        let ui_state_path = dir.join("ui_state.json");
        let heartbeat_path = dir.join("heartbeat.json");

        // Register state hook so every GUI / driver / sim mutation updates `ui_state.json`
        // atomically within <1ms (enabling instant HITL decision wakeups in `svrun mcp`).
        let hook_state_path = ui_state_path.clone();
        let initial_driver_port = {
            let mut guard = controller
                .lock()
                .map_err(|_| "studio state lock poisoned".to_string())?;
            guard.set_mcp_bridge_dir(Some(dir.clone()));
            guard.add_state_hook(Arc::new(move |state: &UiState| {
                let _ = write_atomic_file(&hook_state_path, state.to_json().as_bytes());
            }));
            let snap = guard.snapshot();
            write_atomic_file(&ui_state_path, snap.to_json().as_bytes())
                .map_err(|e| format!("failed to write initial ui_state.json: {e}"))?;
            guard.push_console(
                "mcp",
                format!("Live MCP mailbox bridge active at {}", dir.display()),
                "Zero-network atomic inbox/outbox bridge ready for `svrun mcp`.".to_string(),
            );
            guard.driver_port
        };

        let initial_hb = StudioHeartbeat {
            pid: std::process::id(),
            driver_port: initial_driver_port,
            updated_ms: unix_epoch_ms(),
        };
        write_atomic_file(&heartbeat_path, initial_hb.to_json().as_bytes())
            .map_err(|e| format!("failed to write heartbeat.json: {e}"))?;

        let shutdown = Arc::new(AtomicBool::new(false));
        let stop_flag = Arc::clone(&shutdown);
        let thread_dir = dir.clone();

        let handle = thread::Builder::new()
            .name("svrun-studio-bridge".to_string())
            .spawn(move || {
                let mut last_hb = Instant::now();
                while !stop_flag.load(Ordering::Relaxed) {
                    drain_inbox(&thread_dir, &controller);
                    if last_hb.elapsed() >= HEARTBEAT_INTERVAL {
                        let driver_port = controller.lock().ok().and_then(|g| g.driver_port);
                        let hb = StudioHeartbeat {
                            pid: std::process::id(),
                            driver_port,
                            updated_ms: unix_epoch_ms(),
                        };
                        let _ = write_atomic_file(
                            &thread_dir.join("heartbeat.json"),
                            hb.to_json().as_bytes(),
                        );
                        last_hb = Instant::now();
                    }
                    thread::sleep(POLL_INTERVAL);
                }
            })
            .map_err(|e| format!("failed to spawn mailbox bridge thread: {e}"))?;

        Ok(Self {
            dir,
            shutdown,
            handle: Some(handle),
        })
    }

    /// Returns the active mailbox directory path.
    #[must_use]
    pub fn dir(&self) -> &Path {
        &self.dir
    }

    /// Gracefully stops the background mailbox watcher and removes `heartbeat.json`.
    pub fn stop(&mut self) {
        self.shutdown.store(true, Ordering::Relaxed);
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
        let _ = fs::remove_file(self.dir.join("heartbeat.json"));
    }
}

impl Drop for MailboxBridge {
    fn drop(&mut self) {
        self.stop();
    }
}

fn drain_inbox(dir: &Path, controller: &SharedController) {
    let inbox = dir.join("inbox");
    let Ok(entries) = fs::read_dir(&inbox) else {
        return;
    };
    let mut files: Vec<PathBuf> = entries
        .filter_map(Result::ok)
        .map(|e| e.path())
        .filter(|p| {
            p.file_name()
                .and_then(|n| n.to_str())
                .is_some_and(|name| name.starts_with("cmd-"))
                && p.extension()
                    .is_some_and(|ext| ext.eq_ignore_ascii_case("json"))
        })
        .collect();
    if files.is_empty() {
        return;
    }
    files.sort();

    for path in files {
        process_command_file(dir, &path, controller);
    }
}

fn process_command_file(dir: &Path, cmd_path: &Path, controller: &SharedController) {
    let Ok(raw) = fs::read_to_string(cmd_path) else {
        return;
    };
    let parsed: Value = match serde_json::from_str(&raw) {
        Ok(v) => v,
        Err(err) => {
            let fallback_id = cmd_path
                .file_stem()
                .and_then(|s| s.to_str())
                .unwrap_or("unknown");
            let ack = json!({
                "id": fallback_id,
                "ok": false,
                "error": format!("invalid command JSON: {err}")
            });
            let _ = write_atomic_file(
                &dir.join("outbox").join(format!("ack-{fallback_id}.json")),
                ack.to_string().as_bytes(),
            );
            let _ = fs::remove_file(cmd_path);
            return;
        }
    };

    let cmd_id = parsed.get("id").and_then(Value::as_str).map_or_else(
        || {
            cmd_path
                .file_stem()
                .and_then(|s| s.to_str())
                .unwrap_or("cmd")
                .to_string()
        },
        ToString::to_string,
    );
    let cmd_val = parsed.get("command").unwrap_or(&parsed);
    let source = parsed
        .get("source")
        .and_then(Value::as_str)
        .unwrap_or("svrun-mcp");

    let ack_path = dir.join("outbox").join(format!("ack-{cmd_id}.json"));

    match parse_ui_command(cmd_val) {
        Ok(cmd) => {
            let summary = summarize_ui_command(&cmd);
            let applied = {
                if let Ok(mut guard) = controller.lock() {
                    Some(guard.apply_external_mcp_command(cmd, source, &summary))
                } else {
                    None
                }
            };
            if let Some(state) = applied {
                let state_val: Value =
                    serde_json::from_str(&state.to_json()).unwrap_or(Value::Null);
                let ack = json!({
                    "id": cmd_id,
                    "ok": true,
                    "ui_state": state_val
                });
                let _ = write_atomic_file(&ack_path, ack.to_string().as_bytes());
            } else {
                let ack = json!({
                    "id": cmd_id,
                    "ok": false,
                    "error": "studio controller lock poisoned"
                });
                let _ = write_atomic_file(&ack_path, ack.to_string().as_bytes());
            }
        }
        Err(err) => {
            let ack = json!({
                "id": cmd_id,
                "ok": false,
                "error": err
            });
            let _ = write_atomic_file(&ack_path, ack.to_string().as_bytes());
        }
    }

    let _ = fs::remove_file(cmd_path);
}

fn summarize_ui_command(cmd: &UiCommand) -> String {
    match cmd {
        UiCommand::SetPanel(p) => format!("set_panel -> {p}"),
        UiCommand::FocusTime {
            t_start,
            t_end,
            cursor_primary,
            ..
        } => format!(
            "focus_time [{t_start}..{t_end}] (C1={})",
            cursor_primary.map_or_else(|| "none".to_string(), |t| t.to_string())
        ),
        UiCommand::AddSignals(sigs) => format!("add_signals ({})", sigs.len()),
        UiCommand::SetWatchedSignals(sigs) => format!("set_watched_signals ({})", sigs.len()),
        UiCommand::RemoveSignals(sigs) => format!("remove_signals ({})", sigs.len()),
        UiCommand::HighlightCone(sigs) => format!("highlight_cone ({} signals)", sigs.len()),
        UiCommand::SelectScope(scope) => format!("select_scope -> {scope}"),
        UiCommand::AddAnnotation { time, label, .. } => {
            format!("annotate @ t={time}: {label}")
        }
        UiCommand::ClearAnnotations => "clear_annotations".to_string(),
        UiCommand::ProposeDecision { title, options, .. } => {
            format!("propose_decision \"{title}\" ({} options)", options.len())
        }
        UiCommand::ResolveDecision {
            decision_id,
            option_id,
            ..
        } => format!("resolve_decision #{decision_id} -> {option_id}"),
        UiCommand::DismissDecision { decision_id } => format!("dismiss_decision #{decision_id}"),
        _ => "ui_command".to_string(),
    }
}
