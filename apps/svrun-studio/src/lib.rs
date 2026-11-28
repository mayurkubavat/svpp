//! `svrun-studio` — Native Metal (`egui` + `wgpu`) desktop waveform viewer, causal cone
//! debugger, and live AI-steered verification IDE for `svrun`.
//!
//! Features:
//! - Direct zero-copy access to [`svrun_wavedb::WaveDb`] and [`svrun::Simulator`] (zero IPC for pan/zoom).
//! - Built-in AccessKit accessibility tree + live loopback `--driver <port>` HTTP/JSON endpoint
//!   speaking [`svrun::UiState`] (`svrun.ui_state/1`), [`svrun::UiCommand`], and `svrun.evidence/1`.
//! - Asynchronous local Ollama copilot powered by [`svrun_ai`] over `http://localhost:11434`.
//! - Interactive Human-in-the-Loop [`svrun::UiDecision`] cards.

#![forbid(unsafe_code)]

pub mod app;
pub mod controller;
pub mod demo;
pub mod driver;

pub use app::{run_native_studio, StudioApp};
pub use controller::{ConsoleEntry, SharedController, StudioController};
pub use demo::{load_demo, load_path, DemoKind, LoadedWorkspace};
pub use driver::{parse_ui_command, DriverServer, DEFAULT_DRIVER_PORT};
