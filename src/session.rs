//! Re-entrant simulation session API (`SimOptions`, `Simulator`, `simulate`, `simulate_with`).
//!
//! Zero process-global state: multiple [`Simulator`] instances may be constructed and
//! run concurrently on separate threads (including via [`simulate_batch_parallel`]
//! when `--features parallel` is enabled).

use std::fs::File;
use std::io::BufWriter;
use std::path::PathBuf;

use crate::backend::{build_backend, ExecutionConfig};
use crate::debug::{DebugSession, SessionStatus};
use crate::error::SimResult;
use crate::frontend::{compile_to_ir, FrontendInputs};
use crate::ir::{SignalId, SimDesign};
use crate::partition::PartitionPlan;
use crate::scheduler::{Kernel, StopReason};
use crate::trace::{NullSink, TraceSink, VcdSink};
use crate::value::Logic4;

/// Complete, self-contained configuration for one `svrun` simulation run.
#[derive(Clone, Debug)]
pub struct SimOptions {
    /// Front-end source inputs (files, in-memory buffers, defines, `-f` args, tops, params).
    pub frontend: FrontendInputs,
    /// Maximum simulation timestamp (`u64::MAX` for unbounded runs until `$finish` or empty queue).
    pub max_time: u64,
    /// Execution backend & parallelism configuration.
    pub execution: ExecutionConfig,
    /// Optional VCD waveform output file path.
    pub vcd_path: Option<PathBuf>,
}

impl Default for SimOptions {
    fn default() -> Self {
        Self {
            frontend: FrontendInputs::default(),
            max_time: 1_000_000,
            execution: ExecutionConfig::default(),
            vcd_path: None,
        }
    }
}

impl SimOptions {
    /// Creates [`SimOptions`] from a single in-memory SystemVerilog source buffer.
    #[must_use]
    pub fn from_source(name: impl Into<String>, src: impl Into<String>, max_time: u64) -> Self {
        let mut opts = Self {
            max_time,
            ..Self::default()
        };
        opts.frontend.sources.push((name.into(), src.into()));
        opts
    }

    /// Appends a filesystem SystemVerilog source file.
    #[must_use]
    pub fn with_file(mut self, path: impl Into<PathBuf>) -> Self {
        self.frontend.files.push(path.into());
        self
    }

    /// Sets the explicit top module name.
    #[must_use]
    pub fn with_top(mut self, top: impl Into<String>) -> Self {
        self.frontend.tops.push(top.into());
        self
    }

    /// Sets a preprocessor define (`+define+NAME[=VALUE]`).
    #[must_use]
    pub fn with_define(mut self, name: impl Into<String>, value: Option<String>) -> Self {
        self.frontend.defines.push((name.into(), value));
        self
    }

    /// Sets the execution backend configuration.
    #[must_use]
    pub fn with_execution(mut self, execution: ExecutionConfig) -> Self {
        self.execution = execution;
        self
    }

    /// Enables streaming VCD waveform dumping to `path`.
    #[must_use]
    pub fn with_vcd(mut self, path: impl Into<PathBuf>) -> Self {
        self.vcd_path = Some(path.into());
        self
    }
}

/// Output summary returned after a simulation completes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SimOutput {
    /// Captured `$display` / `$write` / `$strobe` text.
    pub stdout: String,
    /// Final simulation timestamp.
    pub end_time: u64,
    /// Total delta cycles executed.
    pub delta_count: u64,
    /// Reason simulation terminated.
    pub stop_reason: StopReason,
    /// Active backend name (`"cpu-scalar"` or `"cpu-parallel"`).
    pub backend: &'static str,
}

/// Owned, interactive simulation session implementing [`DebugSession`].
pub struct Simulator {
    kernel: Kernel,
    sink: Box<dyn TraceSink>,
}

impl Simulator {
    /// Compiles `options`, builds the static [`PartitionPlan`], and initializes a [`Simulator`].
    pub fn from_options(options: &SimOptions) -> SimResult<Self> {
        let design = compile_to_ir(&options.frontend)?;
        let sink: Box<dyn TraceSink> = if let Some(path) = &options.vcd_path {
            let file = File::create(path)?;
            Box::new(VcdSink::new(BufWriter::new(file)))
        } else {
            Box::new(NullSink)
        };
        Self::from_design(design, options.execution, sink, options.vcd_path.is_some())
    }

    /// Builds a [`Simulator`] from an already-lowered [`SimDesign`] and a custom [`TraceSink`].
    pub fn from_design(
        design: SimDesign,
        execution: ExecutionConfig,
        sink: Box<dyn TraceSink>,
        trace_enabled: bool,
    ) -> SimResult<Self> {
        let plan = PartitionPlan::build(&design);
        let backend = build_backend(&execution)?;
        let kernel = Kernel::new(design, plan, backend, trace_enabled);
        Ok(Self { kernel, sink })
    }

    /// Runs the simulation up to `max_time` and returns a [`SimOutput`].
    pub fn run(&mut self, max_time: u64) -> SimResult<SimOutput> {
        let stop_reason = self.kernel.run_until(max_time, self.sink.as_mut())?;
        Ok(SimOutput {
            stdout: self.kernel.stdout().to_string(),
            end_time: self.kernel.current_time(),
            delta_count: self.kernel.delta_count(),
            stop_reason,
            backend: self.kernel.backend_name(),
        })
    }

    /// Captured `$display` / `$write` / `$strobe` output so far.
    #[must_use]
    pub fn stdout(&self) -> &str {
        self.kernel.stdout()
    }
}

impl DebugSession for Simulator {
    fn status(&self) -> SessionStatus {
        SessionStatus {
            time: self.kernel.current_time(),
            delta_count: self.kernel.delta_count(),
            backend: self.kernel.backend_name(),
            signal_count: self.kernel.design().signals.len(),
            process_count: self.kernel.design().processes.len(),
            partition_count: self.kernel.partition_plan().partition_count(),
        }
    }

    fn design(&self) -> &SimDesign {
        self.kernel.design()
    }

    fn step_delta(&mut self) -> SimResult<StopReason> {
        self.kernel.step_delta(self.sink.as_mut())
    }

    fn step_time(&mut self) -> SimResult<StopReason> {
        self.kernel.step_time(self.sink.as_mut())
    }

    fn run_until(&mut self, max_time: u64) -> SimResult<StopReason> {
        self.kernel.run_until(max_time, self.sink.as_mut())
    }

    fn read_signal(&self, signal: SignalId) -> Option<Logic4> {
        self.kernel.read_signal(signal)
    }

    fn force_signal(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        self.kernel.force_signal(signal, value, self.sink.as_mut())
    }
}

/// Convenience helper: simulates a single SystemVerilog source string up to `max_time`.
pub fn simulate(src: &str, max_time: u64) -> SimResult<SimOutput> {
    let opts = SimOptions::from_source("<memory>.sv", src, max_time);
    simulate_with(&opts)
}

/// Runs one simulation configured by `options` and returns its [`SimOutput`].
pub fn simulate_with(options: &SimOptions) -> SimResult<SimOutput> {
    let mut sim = Simulator::from_options(options)?;
    sim.run(options.max_time)
}

/// Runs a batch of independent [`SimOptions`] in parallel across CPU cores via `rayon`.
///
/// Available when compiled with `--features parallel`. Results are returned in the
/// exact input order of `batch` regardless of thread completion order.
#[cfg(feature = "parallel")]
pub fn simulate_batch_parallel(batch: &[SimOptions]) -> Vec<SimResult<SimOutput>> {
    use rayon::prelude::*;
    batch.par_iter().map(simulate_with).collect()
}
