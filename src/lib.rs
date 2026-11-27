//! `svrun` — modular, deterministic IEEE 1800-2023 SystemVerilog simulator built on `svlang`.
//!
//! # Module Architecture
//!
//! `svrun` is organized as an acyclic dependency DAG designed for clean extraction of
//! individual components into standalone crates and integration with GUIs and accelerators:
//!
//! - [`value`]: planar 4-state (`0`/`1`/`X`/`Z`) [`value::Logic4`] and flat SoA [`value::StateBuffer`]
//!   with 128-byte-aligned [`value::PartitionWriteLog`]s (Apple Silicon M-series friendly)
//! - [`ir`]: immutable, `svlang`-free [`ir::SimDesign`] intermediate representation
//! - [`partition`]: static dataflow cone levelizer and write-disjoint partitioner
//! - [`frontend`]: single adapter boundary importing `svlang`
//! - [`backend`]: pluggable [`backend::ExecutionBackend`] (`CpuScalar`, feature-gated `CpuParallel`, `Gpu` seam)
//! - [`scheduler`]: IEEE 1800-2023 §4.4 stratified event wheel (`Active` / `Inactive` / `NBA` / `Postponed`)
//! - [`trace`]: [`trace::TraceSink`] streaming interface, [`trace::VcdSink`], and [`trace::MemoryTraceSink`]
//! - [`debug`]: interactive [`debug::DebugSession`] control and fanin/fanout query trait
//! - [`session`]: re-entrant [`session::SimOptions`] and [`session::Simulator`] entry points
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
pub mod partition;
pub mod scheduler;
pub mod session;
pub mod trace;
pub mod value;

pub use backend::{BackendKind, DeterminismMode, ExecutionConfig};
pub use debug::{DebugSession, SessionStatus, SignalSnapshot};
pub use error::{SimError, SimResult};
pub use scheduler::StopReason;
#[cfg(feature = "parallel")]
pub use session::simulate_batch_parallel;
pub use session::{simulate, simulate_with, SimOptions, SimOutput, Simulator};
pub use value::{Bit4, Logic4, StateBuffer};
