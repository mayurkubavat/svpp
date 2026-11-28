//! Re-entrant simulation session API (`SimOptions`, `Simulator`, `simulate`, `simulate_with`).
//!
//! Zero process-global state: multiple [`Simulator`] instances may be constructed and
//! run concurrently on separate threads (including via [`simulate_batch_parallel`]
//! when `--features parallel` is enabled).

use std::fs::File;
use std::io::BufWriter;
use std::path::PathBuf;
use std::sync::Arc;
use std::time::Instant;

use crate::backend::{build_backend, ExecutionConfig};
use crate::debug::{DebugSession, SessionStatus};
#[cfg(not(feature = "fst"))]
use crate::error::SimError;
use crate::error::SimResult;
use crate::frontend::{compile_to_ir, FrontendInputs};
use crate::ir::{ArrayId, SignalId, SimDesign};
use crate::partition::PartitionPlan;
use crate::query::{
    build_live_wavedb, build_wavedb_with_event_counts, sync_ui_from_evidence, what_if_to_summary,
    why_changed, why_x, ActionEntry, ActionJournal, CausalReport, SharedWaveDbSink, SignalDiff,
    SimStats, TraceIndex, WhatIfReport,
};
use crate::scheduler::{DpiDispatcher, Kernel, KernelSnapshot, PhaseHook, StopReason};
#[cfg(feature = "fst")]
use crate::trace::FstSink;
use crate::trace::{NullSink, SharedMemorySink, TeeSink, TraceSink, VcdSink};
use crate::ui::{UiBridge, UiState};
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
    /// Optional FST waveform output file path (requires `--features fst`).
    ///
    /// Note: FST tracing has single-finalization semantics (`FstSink::on_finish`
    /// permanently finalizes and flushes the underlying `FstBodyWriter` stream).
    /// Interactive multi-run resumption after a `TimeLimit` stop (`run_until`
    /// followed by another `run_until` or `step`) is not supported when FST
    /// tracing is active.
    pub fst_path: Option<PathBuf>,
    /// Record signal transitions into an in-memory [`TraceIndex`] for live causality/MCP queries.
    pub record_trace_index: bool,
    /// Record runtime statement/branch write attributions into live [`SharedWaveDbSink`] / [`SharedMemorySink`].
    pub record_attribution: bool,
}

impl Default for SimOptions {
    fn default() -> Self {
        Self {
            frontend: FrontendInputs::default(),
            max_time: 1_000_000,
            execution: ExecutionConfig::default(),
            vcd_path: None,
            fst_path: None,
            record_trace_index: false,
            record_attribution: false,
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

    /// Enables streaming FST waveform dumping to `path` (requires `--features fst`).
    ///
    /// Note: FST tracing has single-finalization semantics (`FstSink::on_finish`
    /// permanently finalizes and flushes the underlying `FstBodyWriter` stream).
    /// Interactive multi-run resumption after a `TimeLimit` stop (`run_until`
    /// followed by another `run_until` or `step`) is not supported when FST
    /// tracing is active.
    #[must_use]
    pub fn with_fst(mut self, path: impl Into<PathBuf>) -> Self {
        self.fst_path = Some(path.into());
        self
    }

    /// Enables in-memory [`TraceIndex`] and live `WaveDb` attribution recording for causality/evidence queries.
    #[must_use]
    pub const fn with_trace_index(mut self, enabled: bool) -> Self {
        self.record_trace_index = enabled;
        self.record_attribution = enabled;
        self
    }

    /// Explicitly enables or disables runtime write/branch attribution recording.
    #[must_use]
    pub const fn with_attribution(mut self, enabled: bool) -> Self {
        self.record_attribution = enabled;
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
    wave_sink: Option<SharedWaveDbSink>,
    journal: ActionJournal,
}

impl Simulator {
    /// Compiles `options`, builds the static [`PartitionPlan`], and initializes a [`Simulator`].
    pub fn from_options(options: &SimOptions) -> SimResult<Self> {
        #[cfg(not(feature = "fst"))]
        if options.fst_path.is_some() {
            return Err(SimError::InvalidOption(
                "FST waveform output (`--fst`) requires building svrun with `--features fst`"
                    .to_string(),
            ));
        }

        let design = compile_to_ir(&options.frontend)?;
        let mem_trace = options
            .record_trace_index
            .then(|| SharedMemorySink::with_attribution(options.record_attribution));
        let wave_sink = (options.record_trace_index || options.record_attribution)
            .then(|| SharedWaveDbSink::with_attribution(options.record_attribution));

        let mut sinks: Vec<Box<dyn TraceSink>> = Vec::new();
        if let Some(path) = &options.vcd_path {
            let file = File::create(path)?;
            sinks.push(Box::new(VcdSink::new(BufWriter::new(file))));
        }
        #[cfg(feature = "fst")]
        if let Some(path) = &options.fst_path {
            sinks.push(Box::new(FstSink::create(path)?));
        }
        if let Some(mem) = &mem_trace {
            sinks.push(Box::new(mem.clone()));
        }
        if let Some(ws) = &wave_sink {
            sinks.push(Box::new(ws.clone()));
        }

        let mut iter = sinks.into_iter();
        let (sink, trace_enabled): (Box<dyn TraceSink>, bool) = match iter.next() {
            None => (Box::new(NullSink), false),
            Some(first) => (
                iter.fold(first, |acc, next| Box::new(TeeSink::new(acc, next))),
                true,
            ),
        };

        let mut sim = Self::from_design(design, options.execution, sink, trace_enabled)?;
        sim.mem_trace = mem_trace;
        sim.wave_sink = wave_sink;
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
            wave_sink: None,
            journal: ActionJournal::default(),
        })
    }

    /// Installs an optional [`PhaseHook`] (watchpoints or future IEEE 1666 SystemC interleaving).
    pub fn set_phase_hook(&mut self, hook: Option<Box<dyn PhaseHook>>) {
        self.kernel.set_phase_hook(hook);
    }

    /// Detaches and returns the currently installed [`PhaseHook`], if any.
    pub fn take_phase_hook(&mut self) -> Option<Box<dyn PhaseHook>> {
        self.kernel.take_phase_hook()
    }

    /// Installs an optional safe [`DpiDispatcher`] for IEEE 1800-2023 §35 DPI-C calls.
    pub fn set_dpi_dispatcher(&mut self, dispatcher: Option<Arc<dyn DpiDispatcher>>) {
        self.kernel.set_dpi_dispatcher(dispatcher);
    }

    /// Detaches and returns the currently installed [`DpiDispatcher`], if any.
    pub fn take_dpi_dispatcher(&mut self) -> Option<Arc<dyn DpiDispatcher>> {
        self.kernel.take_dpi_dispatcher()
    }

    /// Initializes time-0 state, trace headers, and initial process queuing (idempotent).
    pub fn initialize(&mut self) -> SimResult<()> {
        self.kernel.initialize(self.sink.as_mut())
    }

    /// Returns the current simulation timestamp in ticks.
    #[must_use]
    pub const fn current_time(&self) -> u64 {
        self.kernel.current_time()
    }

    /// Advances the active timestamp to `time` (`>= current_time`) and emits trace time.
    pub fn advance_time_to(&mut self, time: u64) -> SimResult<()> {
        self.kernel.advance_time_to(time, self.sink.as_mut())
    }

    /// Returns `true` if the event wheel currently has queued work at `current_time()`.
    #[must_use]
    pub fn has_events_at_current_time(&self) -> bool {
        self.kernel.has_events_at_current_time()
    }

    /// Runs a single IEEE 1800 Active/Inactive/NBA delta cycle at `current_time()` without
    /// entering Postponed (safe VPI host stepping seam).
    pub fn step_single_delta_at_current_time(&mut self) -> SimResult<StopReason> {
        self.kernel
            .step_single_delta_at_current_time(self.sink.as_mut())
    }

    /// Runs the IEEE 1800 Postponed region (`$strobe` & hooks) at `current_time()`.
    pub fn run_postponed_at_current_time(&mut self) -> SimResult<StopReason> {
        self.kernel.run_postponed_at_current_time()
    }

    /// Requests `$finish` termination from an external VPI or co-sim host.
    pub fn request_finish(&mut self) {
        self.kernel.request_finish();
    }

    /// Requests `$stop` pause from an external VPI or co-sim host.
    pub fn request_stop(&mut self) {
        self.kernel.request_stop();
    }

    /// Returns `true` if `$finish` (or external `request_finish`) has ended the simulation.
    #[must_use]
    pub const fn is_finished(&self) -> bool {
        self.kernel.is_finished()
    }

    /// Finalizes and flushes the attached [`TraceSink`] at `current_time()`.
    pub fn finish_trace(&mut self) -> SimResult<()> {
        self.kernel.finish_trace(self.sink.as_mut())
    }

    /// Deposits `value` onto `signal` from an external VPI/co-sim host (without setting `under_ai`).
    pub fn write_signal_external(&mut self, signal: SignalId, value: &Logic4) -> SimResult<bool> {
        self.kernel
            .commit_external_writes(&[(signal, value.clone())], self.sink.as_mut())
    }

    /// Forces `signal` to `value` from an external VPI/co-sim host (without setting `under_ai`).
    pub fn force_signal_external(&mut self, signal: SignalId, value: &Logic4) -> SimResult<()> {
        self.kernel
            .force_signal_external(signal, value, self.sink.as_mut())
    }

    /// Releases an active `force` on `signal` from an external VPI/co-sim host.
    pub fn release_signal_external(&mut self, signal: SignalId) -> SimResult<()> {
        self.kernel.release_signal(signal, self.sink.as_mut())
    }

    /// Writes one flattened element of unpacked array `array` from an external VPI/co-sim host.
    pub fn write_array_elem_external(
        &mut self,
        array: ArrayId,
        flat_idx: usize,
        value: &Logic4,
    ) -> SimResult<bool> {
        self.kernel
            .write_array_elem_external(array, flat_idx, value, self.sink.as_mut())
    }

    /// Returns the earliest pending simulation timestamp in the event wheel, if any.
    #[must_use]
    pub fn next_event_time(&self) -> Option<u64> {
        self.kernel.next_event_time()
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

    /// Returns a consistent [`svrun_wavedb::WaveDb`] snapshot of the session's recorded waveform
    /// and dynamic write/branch attributions, overlaid with live `force` flags.
    #[must_use]
    pub fn wavedb(&self) -> svrun_wavedb::WaveDb {
        let cur_time = self.kernel.current_time();
        if let Some(ws) = &self.wave_sink {
            return ws.snapshot_with_live_state(cur_time, self.kernel.state());
        }
        if let Some(mem) = &self.mem_trace {
            return build_wavedb_with_event_counts(
                self.kernel.design(),
                &mem.events_snapshot(),
                &mem.attributions_snapshot(),
                &mem.event_attr_counts_snapshot(),
                cur_time,
            );
        }
        build_live_wavedb(self.kernel.design(), self.kernel.state(), cur_time)
    }

    /// Seam 1: Inspects settled 4-state signal values at `time` (defaults to current time).
    #[must_use]
    pub fn inspect_state(
        &self,
        scope_or_glob: &str,
        time: Option<u64>,
        max_signals: usize,
    ) -> svrun_wavedb::EvidencePacket {
        let db = self.wavedb();
        db.inspect_state(
            scope_or_glob,
            time.unwrap_or_else(|| db.end_time()),
            max_signals,
        )
    }

    /// Seam 1 with an explicit `max_tokens` compaction budget.
    #[must_use]
    pub fn inspect_state_with_budget(
        &self,
        scope_or_glob: &str,
        time: Option<u64>,
        max_signals: usize,
        max_tokens: usize,
    ) -> svrun_wavedb::EvidencePacket {
        let db = self.wavedb();
        db.inspect_state_with_budget(
            scope_or_glob,
            time.unwrap_or_else(|| db.end_time()),
            max_signals,
            max_tokens,
        )
    }

    /// Seam 2: Walks the backward active driver cone of `signal` at `time` (defaults to current time).
    #[must_use]
    pub fn active_driver_cone(
        &self,
        signal: &str,
        time: Option<u64>,
        max_depth: usize,
        what_if: Option<&svrun_wavedb::WhatIfSummary>,
    ) -> svrun_wavedb::EvidencePacket {
        let db = self.wavedb();
        db.active_driver_cone(
            signal,
            time.unwrap_or_else(|| db.end_time()),
            max_depth,
            what_if,
        )
    }

    /// Seam 2 with an explicit `max_tokens` compaction budget.
    #[must_use]
    pub fn active_driver_cone_with_budget(
        &self,
        signal: &str,
        time: Option<u64>,
        max_depth: usize,
        what_if: Option<&svrun_wavedb::WhatIfSummary>,
        max_tokens: usize,
    ) -> svrun_wavedb::EvidencePacket {
        let db = self.wavedb();
        db.active_driver_cone_with_budget(
            signal,
            time.unwrap_or_else(|| db.end_time()),
            max_depth,
            what_if,
            max_tokens,
        )
    }

    /// Seam 2 paired with a zero-side-effect counterfactual `what_if` probe at current session state.
    pub fn active_driver_cone_with_what_if(
        &mut self,
        signal: &str,
        time: Option<u64>,
        max_depth: usize,
        forces: &[(SignalId, Logic4)],
        ticks: u64,
    ) -> SimResult<svrun_wavedb::EvidencePacket> {
        let report = self.what_if(forces, ticks)?;
        let summary = what_if_to_summary(&report);
        Ok(self.active_driver_cone(signal, time, max_depth, Some(&summary)))
    }

    /// Seam 3: Walks backward over planar `xz_words != 0` to pinpoint the exact cycle and
    /// statement that injected `X` into `signal`.
    #[must_use]
    pub fn find_x_origin(&self, signal: &str, time: Option<u64>) -> svrun_wavedb::EvidencePacket {
        let db = self.wavedb();
        db.find_x_origin(signal, time.unwrap_or_else(|| db.end_time()))
    }

    /// Seam 3 with an explicit `max_tokens` compaction budget.
    #[must_use]
    pub fn find_x_origin_with_budget(
        &self,
        signal: &str,
        time: Option<u64>,
        max_tokens: usize,
    ) -> svrun_wavedb::EvidencePacket {
        let db = self.wavedb();
        db.find_x_origin_with_budget(signal, time.unwrap_or_else(|| db.end_time()), max_tokens)
    }

    /// Seam 4: Summarizes transitions, stalls, FSM timelines, and protocol bursts in `[t_start, t_end]`.
    #[must_use]
    pub fn query_wave_window(
        &self,
        signals: &[String],
        t_start: u64,
        t_end: Option<u64>,
        options: &svrun_wavedb::WindowQueryOptions,
    ) -> svrun_wavedb::EvidencePacket {
        let db = self.wavedb();
        db.query_wave_window(
            signals,
            t_start,
            t_end.unwrap_or_else(|| db.end_time()),
            options,
        )
    }

    /// Seam 5: Compares `ref_trace` against this session's `WaveDb` across `mapping`.
    #[must_use]
    pub fn diff_traces(
        &self,
        ref_trace: &svrun_wavedb::WaveDb,
        mapping: &svrun_wavedb::TraceMapping,
    ) -> svrun_wavedb::EvidencePacket {
        let dut_db = self.wavedb();
        svrun_wavedb::diff_traces(ref_trace, &dut_db, mapping)
    }

    /// Synchronizes a [`UiBridge`] viewport, watched signals, cone highlights, and annotations
    /// from an [`svrun_wavedb::EvidencePacket`].
    pub fn sync_ui_evidence(
        &self,
        ui: &mut dyn UiBridge,
        packet: &svrun_wavedb::EvidencePacket,
    ) -> UiState {
        sync_ui_from_evidence(ui, packet)
    }

    /// Executes a zero-side-effect counterfactual `what_if` probe, then restores exact prior state.
    ///
    /// Applies `forces` temporarily, advances by `ticks` using a discard trace sink (so VCD/FST and
    /// [`TraceIndex`] stay unpolluted), temporarily detaches any installed [`PhaseHook`] so
    /// external co-simulation or watchpoint state is never observed or mutated, records all signal
    /// differences and stdout delta, and rolls back the entire [`KernelSnapshot`] (reattaching the
    /// untouched [`PhaseHook`] on both `Ok` and `Err` paths).
    pub fn what_if(
        &mut self,
        forces: &[(SignalId, Logic4)],
        ticks: u64,
    ) -> SimResult<WhatIfReport> {
        let snap = self.kernel.snapshot();
        let saved_hook = self.kernel.take_phase_hook();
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

        // Always restore exact baseline state and reattach any detached PhaseHook,
        // even if the counterfactual probe errored.
        self.kernel.restore(&snap);
        self.kernel.set_phase_hook(saved_hook);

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

    fn read_array_elem(&self, array: ArrayId, flat_idx: usize) -> Option<Logic4> {
        self.kernel.read_array_elem(array, flat_idx)
    }

    fn read_array_elem_by_path(&self, path: &str, flat_idx: usize) -> Option<Logic4> {
        self.kernel.read_array_elem_by_path(path, flat_idx)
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

#[cfg(test)]
mod tests {
    use super::*;
    use crate::error::SimError;

    #[test]
    fn simulator_debug_session_reads_unpacked_array_elements() -> SimResult<()> {
        let sv = r"
module top;
    logic signed [7:0] mem [0:1][0:1];
    initial begin
        mem[0][1] = 8'sd25;
        mem[1][0] = -8'sd12;
    end
endmodule
";
        let opts = SimOptions::from_source("arr_session.sv", sv, 10);
        let mut sim = Simulator::from_options(&opts)?;
        let _ = sim.run(10)?;

        let arr_id = sim
            .design()
            .array_by_path("top.mem")
            .ok_or_else(|| SimError::Runtime("missing top.mem array".to_string()))?;

        let elem_01 = sim
            .read_array_elem(arr_id, 1)
            .ok_or_else(|| SimError::Runtime("missing mem[0][1]".to_string()))?;
        assert_eq!(elem_01.to_i128(), Some(25));
        assert!(elem_01.is_signed());

        let elem_10 = sim
            .read_array_elem_by_path("top.mem", 2)
            .ok_or_else(|| SimError::Runtime("missing mem[1][0]".to_string()))?;
        assert_eq!(elem_10.to_i128(), Some(-12));
        assert!(elem_10.is_signed());

        assert_eq!(sim.read_array_elem(arr_id, 99), None);
        assert_eq!(sim.read_array_elem_by_path("top.missing", 0), None);
        Ok(())
    }

    #[test]
    fn simulator_next_event_time_tracks_wheel() -> SimResult<()> {
        let sv = r"
module top;
    logic a = 0;
    initial begin
        #5 a = 1;
        #10 a = 0;
    end
endmodule
";
        let opts = SimOptions::from_source("next_ev.sv", sv, 100);
        let mut sim = Simulator::from_options(&opts)?;
        assert_eq!(sim.next_event_time(), None);

        assert_eq!(sim.step_delta()?, StopReason::StepComplete);
        assert_eq!(sim.status().time, 0);
        assert_eq!(sim.next_event_time(), Some(5));

        assert_eq!(sim.step_time()?, StopReason::StepComplete);
        assert_eq!(sim.status().time, 5);
        assert_eq!(sim.next_event_time(), Some(15));

        assert_eq!(sim.run_until(100)?, StopReason::NoEvents);
        assert_eq!(sim.next_event_time(), None);
        Ok(())
    }
}
