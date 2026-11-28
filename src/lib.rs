//! `svrun` — modular, deterministic IEEE 1800-2023 SystemVerilog simulator built on `svlang`.
//!
//! # Module Architecture
//!
//! `svrun` is organized as an acyclic dependency DAG designed for clean extraction of
//! individual components into standalone crates and integration with GUIs, AI agents,
//! and accelerators:
//!
//! - [`error`]: machine-coded [`error::SimError`], semantic exit codes, and fuzzy `did_you_mean` hints
//! - [`value`]: planar 4-state (`0`/`1`/`X`/`Z`) [`value::Logic4`], flat SoA [`value::StateBuffer`]
//!   with orthogonal `force`/`release` planes, and 128-byte-aligned [`value::PartitionWriteLog`]s
//! - [`ir`]: immutable, `svlang`-free [`ir::SimDesign`] intermediate representation
//! - [`partition`]: static dataflow cone levelizer and write-disjoint partitioner
//! - [`frontend`]: single adapter boundary importing `svlang`
//! - [`backend`]: pluggable [`backend::ExecutionBackend`] (`CpuScalar`, feature-gated `CpuParallel`, `Gpu` seam)
//! - [`scheduler`]: IEEE 1800-2023 §4.4 stratified event wheel + [`scheduler::PhaseHook`] seam
//! - [`trace`]: [`trace::TraceSink`], [`trace::VcdSink`], [`trace::MemoryTraceSink`], [`trace::TeeSink`]
//! - [`debug`]: interactive [`debug::DebugSession`] control and fanin/fanout query trait
//! - [`query`]: [`query::TraceIndex`], `why_changed`/`why_x`, `what_if`, [`query::ActionJournal`],
//!   [`query::SimStats`], [`query::SharedWaveDbSink`], and `svrun-wavedb` Evidence adapters
//! - [`ui`]: Chrome-DevTools-style AI-controlled UI protocol ([`ui::UiState`], [`ui::UiCommand`], [`ui::UiBridge`])
//! - [`session`]: re-entrant [`session::SimOptions`] and [`session::Simulator`] entry points
//! - `mcp` *(feature `mcp`)*: stdio JSON-RPC 2.0 MCP server (`svrun mcp`)
//! - [`svrun_wavedb`]: standalone deterministic planar 4-state waveform database & bounded `svrun.evidence/1` engine
//!
//! # Example
//!
//! ```
//! let out = svrun::simulate(
//!     "module top;\n\
//!        logic clk = 0;\n\
//!        logic [3:0] q = 0;\n\
//!        always #5 clk = ~clk;\n\
//!        always_ff @(posedge clk) q <= q + 4'd1;\n\
//!        initial begin\n\
//!          repeat (3) @(posedge clk);\n\
//!          #1 $display(\"q=%0d\", q);\n\
//!          $finish;\n\
//!        end\n\
//!      endmodule\n",
//!     100,
//! ).unwrap();
//! assert_eq!(out.stdout.trim(), "q=3");
//! ```

pub mod backend;
pub mod debug;
pub mod error;
pub mod frontend;
pub mod ir;
#[cfg(feature = "mcp")]
pub mod mcp;
pub mod partition;
pub mod query;
pub mod scheduler;
pub mod session;
pub mod trace;
pub mod ui;
pub mod value;

pub use backend::{BackendKind, DeterminismMode, ExecutionConfig};
pub use debug::{DebugSession, SessionStatus, SignalSnapshot};
pub use error::{exit_code, SimError, SimResult};
pub use ir::{
    DpiExportDecl, DpiExportId, DpiImportDecl, DpiImportId, DpiParam, DpiSpecKind, DpiType,
};
pub use query::{
    build_live_wavedb, build_wavedb, build_wavedb_with_event_counts, logic4_to_wave_value,
    map_wavedb_error, register_design_into_wavedb, sync_ui_from_evidence, to_wavedb_branch_kind,
    to_wavedb_loc, to_wavedb_loc_opt, what_if_to_summary, ActionEntry, ActionJournal, CausalNode,
    CausalReport, FirstXHit, SharedWaveDbSink, SignalDiff, SimStats, TraceIndex, WhatIfReport,
    WindowResult,
};
pub use scheduler::{DpiContext, DpiDispatcher, DpiValue, KernelSnapshot, PhaseHook, StopReason};
#[cfg(feature = "parallel")]
pub use session::simulate_batch_parallel;
pub use session::{simulate, simulate_with, SimOptions, SimOutput, Simulator};
pub use svrun_wavedb::{
    self, diff_traces, EvidenceKind, EvidencePacket, TraceMapping, WaveDb, WhatIfSummary,
    WindowQueryOptions,
};
pub use ui::{
    AnnotationSeverity, DecisionOption, DecisionStatus, HeadlessUiBridge, UiAnnotation, UiBridge,
    UiCommand, UiDecision, UiState, UiViewport,
};
pub use value::{Bit4, Logic4, SignalLayout, StateBuffer};
