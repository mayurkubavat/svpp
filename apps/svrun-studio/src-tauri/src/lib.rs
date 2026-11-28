//! `svrun-studio` — Tauri 2 + React 18 + Dockview + `CodeMirror` 6 + ELK.js desktop
//! verification workbench, 4-state waveform debugger, and live AI-steered studio for `svrun`.
//!
//! Features:
//! - Direct zero-copy in-process access to [`svrun_wavedb::WaveDb`] and [`svrun::Simulator`].
//! - Live loopback `--driver <port>` (`127.0.0.1:7474`) HTTP/JSON control server speaking
//!   [`svrun::UiState`] (`svrun.ui_state/1`), [`svrun::UiCommand`], and `svrun.evidence/1`,
//!   pushing real-time `svrun://ui-state` Tauri events to the React workbench.
//! - Asynchronous local Ollama copilot powered by [`svrun_ai`] over `http://localhost:11434`.
//! - Interactive Human-in-the-Loop [`svrun::UiDecision`] cards and Rung 3 SC↔RTL trace diff.

#![forbid(unsafe_code)]

pub mod bridge;
pub mod controller;
pub mod demo;
pub mod driver;
pub mod tauri_app;
pub mod waveform;

pub use bridge::{default_bridge_dir, MailboxBridge};
pub use controller::{ConsoleEntry, SharedController, StudioController};
pub use demo::{
    load_demo, load_demo_with_sim, load_path, load_path_with_sim, DemoKind, LiveSimHandle,
    LiveSimStatus, LiveSimStepOutput, LoadedWorkspace, SimOrigin,
};
pub use driver::{parse_ui_command, DriverServer, DEFAULT_DRIVER_PORT};
pub use tauri_app::{run_tauri_studio, UI_STATE_EVENT};
pub use waveform::{
    build_workspace_summary, extract_waveform_window, McpBridgeStatus, ScopeNode, SignalSummary,
    SignalTraceRow, SimControlStatus, SourceFocus, WaveSegment, WaveformWindowPayload,
    WhatIfForceInput, WhatIfResponsePayload, WhatIfSignalDiffPayload, WorkspaceSummary,
};
