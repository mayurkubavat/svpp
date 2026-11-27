//! Re-entrant simulation session API (`SimOptions`, `Simulator`, `simulate`, `simulate_with`).
//!
//! Zero process-global state: multiple [`Simulator`] instances may be constructed and
//! run concurrently on separate threads (including via [`simulate_batch_parallel`]
//! when `--features parallel` is enabled).

use std::fs::File;
use std::io::BufWriter;
use std::path::PathBuf;
use std::time::Instant;

use crate::backend::{build_backend, ExecutionConfig};
use crate::debug::{DebugSession, SessionStatus};
use crate::error::SimResult;
use crate::frontend::{compile_to_ir, FrontendInputs};
use crate::ir::{SignalId, SimDesign};
use crate::partition::PartitionPlan;
use crate::query::{
    why_changed, why_x, ActionEntry, ActionJournal, CausalReport, SignalDiff, SimStats, TraceIndex,
    WhatIfReport,
};
use crate::scheduler::{Kernel, KernelSnapshot, PhaseHook, StopReason};
use crate::trace::{NullSink, SharedMemorySink, TeeSink, TraceSink, VcdSink};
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
    /// Record signal transitions into an in-memory [`TraceIndex`] for live causality/MCP queries.
    pub record_trace_index: bool,
}

impl Default for SimOptions {
    fn default() -> Self {
        Self {
            frontend: FrontendInputs::default(),
            max_time: 1_000_000,
            execution: ExecutionConfig::default(),
            vcd_path: None,
            record_trace_index: false,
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

    /// Enables in-memory [`TraceIndex`] recording for `why_changed`, `why_x`, and `trace_query`.
    #[must_use]
    pub const fn with_trace_index(mut self, enabled: bool) -> Self {
        self.record_trace_index = enabled;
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
    /// Structured runtime & structural telemetry (wall time, partitions, `under_ai`).
    pub stats: SimStats,
}

/// Owned, interactive simulation session implementing [`DebugSession`].
pub struct Simulator {
    kernel: Kernel,
    sink: Box<dyn TraceSink>,
    mem_trace: Option<SharedMemorySink>,
    journal: ActionJournal,
}

impl Simulator {
    /// Compiles `options`, builds the static [`PartitionPlan`], and initializes a [`Simulator`].
    pub fn from_options(options: &SimOptions) -> SimResult<Self> {
        let design = compile_to_ir(&options.frontend)?;
        let mem_trace = options.record_trace_index.then(SharedMemorySink::new);

        let vcd_sink: Option<Box<dyn TraceSink>> = if let Some(path) = &options.vcd_path {
            let file = File::create(path)?;
            Some(Box::new(VcdSink::new(BufWriter::new(file))))
        } else {
            None
        };

        let (sink, trace_enabled): (Box<dyn TraceSink>, bool) = match (vcd_sink, &mem_trace) {
            (Some(vcd), Some(mem)) => (Box::new(TeeSink::new(vcd, Box::new(mem.clone()))), true),
            (Some(vcd), None) => (vcd, true),
            (None, Some(mem)) => (Box::new(mem.clone()), true),
            (None, None) => (Box::new(NullSink), false),
        };

        let mut sim = Self::from_design(design, options.execution, sink, trace_enabled)?;
        sim.mem_trace = mem_trace;
        Ok(sim)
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
        Ok(Self {
            kernel,
            sink,
            mem_trace: None,
            journal: ActionJournal::default(),
        })
    }

    /// Installs an optional [`PhaseHook`] (watchpoints or future IEEE 1666 SystemC interleaving).
    pub fn set_phase_hook(&mut self, hook: Option<Box<dyn PhaseHook>>) {
        self.kernel.set_phase_hook(hook);
    }

    /// Runs the simulation up to `max_time` and returns a [`SimOutput`] with [`SimStats`].
    pub fn run(&mut self, max_time: u64) -> SimResult<SimOutput> {
        let started = Instant::now();
        let stop_reason = self.run_until(max_time)?;
        let wall_us = started.elapsed().as_micros() as u64;
        let stats = self.stats(wall_us);
        Ok(SimOutput {
            stdout: self.kernel.stdout().to_string(),
            end_time: self.kernel.current_time(),
            delta_count: self.kernel.delta_count(),
            stop_reason,
            backend: self.kernel.backend_name(),
            stats,
        })
    }

    /// Builds a [`SimStats`] telemetry snapshot with the supplied wall duration (`wall_us`).
    #[must_use]
    pub fn stats(&self, wall_us: u64) -> SimStats {
        SimStats {
            wall_us,
            end_time: self.kernel.current_time(),
            delta_count: self.kernel.delta_count(),
            signal_count: self.kernel.design().signals.len(),
            process_count: self.kernel.design().processes.len(),
            partition_count: self.kernel.partition_plan().partition_count(),
            trace_events: self
                .mem_trace
                .as_ref()
                .map_or(0, SharedMemorySink::event_count),
            backend: self.kernel.backend_name(),
            under_ai: self.kernel.under_ai(),
        }
    }

    /// Captured `$display` / `$write` / `$strobe` output so far.
    #[must_use]
    pub fn stdout(&self) -> &str {
        self.kernel.stdout()
    }

    /// Returns a [`TraceIndex`] snapshot over recorded transitions (empty if trace indexing was disabled).
    #[must_use]
    pub fn trace_index(&self) -> TraceIndex {
        let events = self
            .mem_trace
            .as_ref()
            .map(SharedMemorySink::events_snapshot)
            .unwrap_or_default();
        TraceIndex::from_events(events)
    }

    /// Explains why `signal` changed at or before `time` using static drivers + [`TraceIndex`].
    #[must_use]
    pub fn why_changed(&self, signal: SignalId, time: u64, max_depth: u32) -> CausalReport {
        let index = self.trace_index();
        why_changed(self.kernel.design(), &index, signal, time, max_depth)
    }

    /// Traces the root cause of an `X`/`Z` value on `signal` at `time` back to its origin.
    #[must_use]
    pub fn why_x(&self, signal: SignalId, time: u64, max_depth: u32) -> CausalReport {
        let index = self.trace_index();
        why_x(self.kernel.design(), &index, signal, time, max_depth)
    }

    /// Executes a zero-side-effect counterfactual `what_if` probe, then restores exact prior state.
    ///
    /// Applies `forces` temporarily, advances by `ticks` using a discard trace sink (so VCD and
    /// [`TraceIndex`] stay unpolluted), records all signal differences and stdout delta, and rolls
    /// back the entire [`KernelSnapshot`].
    pub fn what_if(
        &mut self,
        forces: &[(SignalId, Logic4)],
        ticks: u64,
    ) -> SimResult<WhatIfReport> {
        let snap = self.kernel.snapshot();
        let start_time = self.kernel.current_time();
        let before_stdout_len = self.kernel.stdout().len();
        let before_vals: Vec<(SignalId, Logic4)> = self
            .kernel
            .design()
            .signals
            .iter()
            .filter_map(|s| self.kernel.read_signal(s.id).map(|v| (s.id, v)))
            .collect();

        let mut scratch_sink = NullSink;
        let probe_result = (|| -> SimResult<(StopReason, u64, String, Vec<SignalDiff>)> {
            self.kernel.initialize(&mut scratch_sink)?;
            for (sig, val) in forces {
                self.kernel.force_signal(*sig, val, &mut scratch_sink)?;
            }
            let target_time = start_time.saturating_add(ticks);
            let stop_reason = self.kernel.run_until(target_time, &mut scratch_sink)?;
            let end_time = self.kernel.current_time();
            let stdout_delta = self.kernel.stdout()[before_stdout_len..].to_string();
            let mut changed_signals = Vec::new();
            for (sig, before) in &before_vals {
                if let Some(after) = self.kernel.read_signal(*sig) {
                    if &after != before {
                        let full_path = self
                            .kernel
                            .design()
                            .signal(*sig)
                            .map(|d| d.full_path.clone())
                            .unwrap_or_default();
                        changed_signals.push(SignalDiff {
                            signal: *sig,
                            full_path,
                            before: before.clone(),
                            after,
                        });
                    }
                }
            }
            Ok((stop_reason, end_time, stdout_delta, changed_signals))
        })();

        // Always restore exact baseline state, even if the counterfactual probe errored.
        self.kernel.restore(&snap);

        let (stop_reason, end_time, stdout_delta, changed_signals) = probe_result?;
        self.journal.push(ActionEntry::WhatIf {
            time: start_time,
            ticks,
            force_count: forces.len(),
        });
        Ok(WhatIfReport {
            under_ai: true,
            start_time,
            end_time,
            stop_reason,
            stdout_delta,
            changed_signals,
        })
    }

    /// Captures a restorable [`KernelSnapshot`].
    #[must_use]
    pub fn snapshot(&self) -> KernelSnapshot {
        self.kernel.snapshot()
    }

    /// Restores the simulator to a previously captured [`KernelSnapshot`].
    pub fn restore(&mut self, snap: &KernelSnapshot) {
        self.kernel.restore(snap);
    }

    /// Borrows the immutable-append [`ActionJournal`] for deterministic replay and audit.
    #[must_use]
    pub fn journal(&self) -> &ActionJournal {
        &self.journal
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
            under_ai: self.kernel.under_ai(),
            forced_count: self.kernel.state().forced_signal_count(),
        }
    }

    fn design(&self) -> &SimDesign {
        self.kernel.design()
    }

    fn step_delta(&mut self) -> SimResult<StopReason> {
        let reason = self.kernel.step_delta(self.sink.as_mut())?;
        self.journal.push(ActionEntry::StepDelta {
            time: self.kernel.current_time(),
            stop_reason: reason,
        });
        Ok(reason)
    }

    fn step_time(&mut self) -> SimResult<StopReason> {
        let reason = self.kernel.step_time(self.sink.as_mut())?;
        self.journal.push(ActionEntry::StepTime {
            time: self.kernel.current_time(),
            stop_reason: reason,
        });
        Ok(reason)
    }

    fn run_until(&mut self, max_time: u64) -> SimResult<StopReason> {
        let reason = self.kernel.run_until(max_time, self.sink.as_mut())?;
        self.journal.push(ActionEntry::RunUntil {
            max_time,
            end_time: self.kernel.current_time(),
            stop_reason: reason,
        });
        Ok(reason)
    }

    fn read_signal(&self, signal: SignalId) -> Option<Logic4> {
        self.kernel.read_signal(signal)
    }

    fn force_signal(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        let path = self
            .kernel
            .design()
            .signal(signal)
            .map(|d| d.full_path.clone())
            .unwrap_or_default();
        self.kernel
            .force_signal(signal, value, self.sink.as_mut())?;
        self.journal.push(ActionEntry::Force {
            time: self.kernel.current_time(),
            path,
            value: value.to_string(),
        });
        Ok(())
    }

    fn release_signal(&mut self, signal: SignalId) -> SimResult<()> {
        let path = self
            .kernel
            .design()
            .signal(signal)
            .map(|d| d.full_path.clone())
            .unwrap_or_default();
        self.kernel.release_signal(signal, self.sink.as_mut())?;
        self.journal.push(ActionEntry::Release {
            time: self.kernel.current_time(),
            path,
        });
        Ok(())
    }

    fn deposit_signal(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        let path = self
            .kernel
            .design()
            .signal(signal)
            .map(|d| d.full_path.clone())
            .unwrap_or_default();
        self.kernel
            .deposit_signal(signal, value, self.sink.as_mut())?;
        self.journal.push(ActionEntry::Deposit {
            time: self.kernel.current_time(),
            path,
            value: value.to_string(),
        });
        Ok(())
    }

    fn is_forced(&self, signal: SignalId) -> bool {
        self.kernel.state().is_forced(signal.0 as usize)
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
