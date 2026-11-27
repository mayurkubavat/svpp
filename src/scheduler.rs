//! IEEE 1800-2023 §4.4 stratified event scheduler and procedural execution kernel.
//!
//! # Event Regions Implemented
//!
//! Each simulation time slot (`u64` tick) executes the IEEE 1800-2023 scheduling loop:
//!
//! 1. **Active**: behavioral processes, blocking assignments (`=`), `$display`/`$write`,
//!    and levelized [`crate::ir::ExecDomain::Dataflow`] partitions evaluated via the
//!    configured [`ExecutionBackend`].
//! 2. **Inactive**: zero-delay `#0` continuations promoted into Active when Active empties.
//! 3. **NBA**: non-blocking assignment (`<=`) commits, waking sensitive processes back into Active.
//! 4. **Observed / Reactive**: extension points reserved for concurrent SVA (v0.4) and program blocks.
//! 5. **Postponed**: `$strobe` read-only formatting and end-of-slot trace synchronization.

use std::collections::{BTreeMap, BTreeSet, VecDeque};

use crate::backend::{case_matches, eval_expr, lhs_width, ExecutionBackend};
use crate::error::{SimError, SimResult};
use crate::ir::{
    DisplayKind, EdgeKind, ExecDomain, FormatArg, LhsTarget, LocalSlot, ProcessId, ProcessKind,
    SensitivityItem, SignalId, SimDesign, SimExpr, Stmt,
};
use crate::partition::PartitionPlan;
use crate::trace::TraceSink;
use crate::value::{Bit4, Logic4, StateBuffer};

/// Maximum delta cycles allowed within a single simulation timestamp before aborting as a zero-delay loop.
const MAX_DELTA_CYCLES: u32 = 100_000;

/// IEEE 1800-2023 §4.4 scheduling region.
#[non_exhaustive]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum Region {
    /// Active region (processes, blocking assigns, dataflow updates, `$display`).
    Active,
    /// Inactive region (`#0` delayed resumes).
    Inactive,
    /// Non-blocking assignment update region (`<=`).
    Nba,
    /// Observed region (reserved for concurrent SVA evaluation).
    Observed,
    /// Reactive region (reserved for program blocks / testbench reactions).
    Reactive,
    /// Postponed region (`$strobe`, read-only inspection).
    Postponed,
}

/// Reason why a simulation run or debug step stopped.
#[non_exhaustive]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum StopReason {
    /// `$finish` was executed.
    Finished,
    /// `$stop` was executed (interactive pause).
    Stopped,
    /// Event queue became empty (no further scheduled activity).
    NoEvents,
    /// Reached the configured `max_time` horizon.
    TimeLimit,
    /// Single debug step (`step_delta` or `step_time`) completed cleanly.
    StepComplete,
}

#[derive(Clone, Debug)]
struct NbaUpdate {
    lhs: LhsTarget,
    value: Logic4,
}

#[derive(Clone, Debug)]
struct StrobeItem {
    args: Vec<FormatArg>,
    locals: BTreeMap<LocalSlot, Logic4>,
}

#[derive(Clone, Debug, Default)]
struct TimeSlot {
    active_procs: VecDeque<ProcessId>,
    active_dataflow: BTreeSet<ProcessId>,
    inactive_procs: VecDeque<ProcessId>,
    nba_updates: Vec<NbaUpdate>,
    strobes: Vec<StrobeItem>,
}

impl TimeSlot {
    fn is_empty(&self) -> bool {
        self.active_procs.is_empty()
            && self.active_dataflow.is_empty()
            && self.inactive_procs.is_empty()
            && self.nba_updates.is_empty()
            && self.strobes.is_empty()
    }
}

/// Continuation stack frame allowing arbitrary suspension on `#delay` and `@(event)`.
#[derive(Clone, Debug)]
enum Frame {
    /// Execute `stmts[idx..]` sequentially.
    Seq { stmts: Vec<Stmt>, idx: usize },
    /// Execute `body` `remaining` more times.
    Repeat { remaining: usize, body: Stmt },
    /// Re-check `cond` before running `body` again.
    While { cond: SimExpr, body: Stmt },
    /// `for` loop continuation: run `step` (if `run_step`), then test `cond`, then run `body`.
    For {
        cond: Option<SimExpr>,
        step: Option<Stmt>,
        body: Stmt,
        run_step: bool,
    },
    /// Restart an `always` / `always_ff` / `always_comb` / `always_latch` process body.
    AlwaysLoop { body: Stmt },
}

#[derive(Clone, Debug)]
struct ProcRuntime {
    domain: ExecDomain,
    stack: Vec<Frame>,
    locals: BTreeMap<LocalSlot, Logic4>,
    waiting: Vec<SensitivityItem>,
    queued: bool,
    done: bool,
}

/// Extension hook invoked at IEEE 1800-2023 §4.4 scheduling boundaries.
///
/// Powers zero-overhead runtime watchpoints (`stop_on_x`, signal watch) today and
/// deterministic IEEE 1666 SystemC phase interleaving (`Evaluate` ↔ `Active`,
/// `Update` ↔ `NBA`, `Delta-Notify` ↔ delta loop) in `svrun-sc`.
pub trait PhaseHook {
    /// Called whenever a signal's effective value changes; return `true` to request an interactive stop.
    fn on_signal_change(&mut self, _time: u64, _signal: SignalId, _value: &Logic4) -> bool {
        false
    }

    /// Called at the end of each delta cycle before advancing to the next delta or region.
    fn on_delta_end(&mut self, _time: u64, _delta: u64) {}

    /// Called in the Postponed region after all deltas at `time` have converged.
    fn on_postponed(&mut self, _time: u64) {}
}

/// Complete, restorable snapshot of [`Kernel`] runtime state for zero-side-effect `what_if` probing.
#[derive(Clone, Debug)]
pub struct KernelSnapshot {
    state: StateBuffer,
    procs: Vec<ProcRuntime>,
    waiters: Vec<Vec<(ProcessId, EdgeKind)>>,
    wheel: BTreeMap<u64, TimeSlot>,
    current_time: u64,
    delta_count: u64,
    initialized: bool,
    finished: bool,
    stopped: bool,
    stdout: String,
    dumpfile_override: Option<String>,
    under_ai: bool,
}

/// Core IEEE 1800 event-driven simulation engine.
pub struct Kernel {
    design: SimDesign,
    plan: PartitionPlan,
    backend: Box<dyn ExecutionBackend>,
    state: StateBuffer,
    procs: Vec<ProcRuntime>,
    /// Static sensitivity fanout for dataflow processes (`SignalId` -> `Vec<ProcessId>`).
    dataflow_fanout: Vec<Vec<ProcessId>>,
    /// Dynamic sensitivity waiters for suspended behavioral processes (`SignalId` -> `Vec<(ProcessId, EdgeKind)>`).
    waiters: Vec<Vec<(ProcessId, EdgeKind)>>,
    wheel: BTreeMap<u64, TimeSlot>,
    current_time: u64,
    delta_count: u64,
    initialized: bool,
    finished: bool,
    stopped: bool,
    stdout: String,
    dumpfile_override: Option<String>,
    trace_enabled: bool,
    under_ai: bool,
    phase_hook: Option<Box<dyn PhaseHook>>,
}

impl Kernel {
    /// Constructs a new [`Kernel`] from a lowered [`SimDesign`], [`PartitionPlan`], and [`ExecutionBackend`].
    #[must_use]
    pub fn new(
        design: SimDesign,
        plan: PartitionPlan,
        backend: Box<dyn ExecutionBackend>,
        trace_enabled: bool,
    ) -> Self {
        let init_specs: Vec<(u32, bool, bool, Logic4)> = design
            .signals
            .iter()
            .map(|s| (s.width, s.signed, s.four_state, s.init.clone()))
            .collect();
        let state = StateBuffer::from_inits(&init_specs);
        let sig_count = design.signals.len();

        let mut dataflow_fanout: Vec<Vec<ProcessId>> = vec![Vec::new(); sig_count];
        let mut procs = Vec::with_capacity(design.processes.len());

        for p in &design.processes {
            if p.domain == ExecDomain::Dataflow {
                for &sig in &p.reads {
                    if let Some(bucket) = dataflow_fanout.get_mut(sig.0 as usize) {
                        bucket.push(p.id);
                    }
                }
            }
            let mut stack = Vec::new();
            match p.kind {
                ProcessKind::Initial => {
                    stack.push(Frame::Seq {
                        stmts: vec![p.body.clone()],
                        idx: 0,
                    });
                }
                ProcessKind::Always | ProcessKind::AlwaysFf => {
                    stack.push(Frame::AlwaysLoop {
                        body: p.body.clone(),
                    });
                }
                ProcessKind::AlwaysComb
                | ProcessKind::AlwaysLatch
                | ProcessKind::ContinuousAssign => {}
            }
            procs.push(ProcRuntime {
                domain: p.domain,
                stack,
                locals: BTreeMap::new(),
                waiting: Vec::new(),
                queued: false,
                done: false,
            });
        }

        for bucket in &mut dataflow_fanout {
            bucket.sort_unstable();
            bucket.dedup();
        }

        Self {
            design,
            plan,
            backend,
            state,
            procs,
            dataflow_fanout,
            waiters: vec![Vec::new(); sig_count],
            wheel: BTreeMap::new(),
            current_time: 0,
            delta_count: 0,
            initialized: false,
            finished: false,
            stopped: false,
            stdout: String::new(),
            dumpfile_override: None,
            trace_enabled,
            under_ai: false,
            phase_hook: None,
        }
    }

    /// Borrows the immutable [`SimDesign`].
    #[must_use]
    pub fn design(&self) -> &SimDesign {
        &self.design
    }

    /// Borrows the static [`PartitionPlan`].
    #[must_use]
    pub fn partition_plan(&self) -> &PartitionPlan {
        &self.plan
    }

    /// Name of the active [`ExecutionBackend`].
    #[must_use]
    pub fn backend_name(&self) -> &'static str {
        self.backend.name()
    }

    /// Current simulation timestamp in ticks.
    #[must_use]
    pub const fn current_time(&self) -> u64 {
        self.current_time
    }

    /// Total delta cycles executed since time 0.
    #[must_use]
    pub const fn delta_count(&self) -> u64 {
        self.delta_count
    }

    /// Captured `$display` / `$write` / `$strobe` output.
    #[must_use]
    pub fn stdout(&self) -> &str {
        &self.stdout
    }

    /// Optional VCD path requested by `$dumpfile("...")`.
    #[must_use]
    pub fn dumpfile_override(&self) -> Option<&str> {
        self.dumpfile_override.as_deref()
    }

    /// Borrows the flat [`StateBuffer`].
    #[must_use]
    pub fn state(&self) -> &StateBuffer {
        &self.state
    }

    /// Reads the current 4-state value of `signal`.
    #[must_use]
    pub fn read_signal(&self, signal: SignalId) -> Option<Logic4> {
        self.state.read(signal.0 as usize)
    }

    /// Installs an optional [`PhaseHook`] (for watchpoints or future IEEE 1666 interleaving).
    pub fn set_phase_hook(&mut self, hook: Option<Box<dyn PhaseHook>>) {
        self.phase_hook = hook;
    }

    /// Returns `true` if any AI/interactive force or deposit has touched this session (D17 taint flag).
    #[must_use]
    pub const fn under_ai(&self) -> bool {
        self.under_ai
    }

    /// Captures a complete, bit-exact [`KernelSnapshot`] for zero-side-effect rollback.
    #[must_use]
    pub fn snapshot(&self) -> KernelSnapshot {
        KernelSnapshot {
            state: self.state.clone(),
            procs: self.procs.clone(),
            waiters: self.waiters.clone(),
            wheel: self.wheel.clone(),
            current_time: self.current_time,
            delta_count: self.delta_count,
            initialized: self.initialized,
            finished: self.finished,
            stopped: self.stopped,
            stdout: self.stdout.clone(),
            dumpfile_override: self.dumpfile_override.clone(),
            under_ai: self.under_ai,
        }
    }

    /// Restores the kernel to a previously captured [`KernelSnapshot`].
    pub fn restore(&mut self, snap: &KernelSnapshot) {
        self.state.clone_from(&snap.state);
        self.procs.clone_from(&snap.procs);
        self.waiters.clone_from(&snap.waiters);
        self.wheel.clone_from(&snap.wheel);
        self.current_time = snap.current_time;
        self.delta_count = snap.delta_count;
        self.initialized = snap.initialized;
        self.finished = snap.finished;
        self.stopped = snap.stopped;
        self.stdout.clone_from(&snap.stdout);
        self.dumpfile_override.clone_from(&snap.dumpfile_override);
        self.under_ai = snap.under_ai;
    }

    /// Forces `signal` to `value` (overriding drivers until [`Self::release_signal`]) and wakes fanout.
    pub fn force_signal(
        &mut self,
        signal: SignalId,
        value: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        self.under_ai = true;
        let prev = self
            .state
            .read(signal.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", signal.0)))?;
        let changed = self
            .state
            .force(signal.0 as usize, value)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", signal.0)))?;
        if changed {
            let next = self
                .state
                .read(signal.0 as usize)
                .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", signal.0)))?;
            self.notify_signal_change(signal, &prev, &next, sink)?;
        }
        Ok(())
    }

    /// Releases an active `force` on `signal`, restoring its underlying driven value and waking fanout.
    pub fn release_signal(&mut self, signal: SignalId, sink: &mut dyn TraceSink) -> SimResult<()> {
        let prev = self
            .state
            .read(signal.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", signal.0)))?;
        let changed = self
            .state
            .release(signal.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", signal.0)))?;
        if changed {
            let next = self
                .state
                .read(signal.0 as usize)
                .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", signal.0)))?;
            self.notify_signal_change(signal, &prev, &next, sink)?;
        }
        Ok(())
    }

    /// Deposits `value` onto `signal` (overridable by future driver writes) and wakes fanout.
    pub fn deposit_signal(
        &mut self,
        signal: SignalId,
        value: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        self.under_ai = true;
        self.commit_signal_write(signal, value, sink)
    }

    /// Initializes time-0 processes, emits the trace header, and schedules initial evaluations.
    pub fn initialize(&mut self, sink: &mut dyn TraceSink) -> SimResult<()> {
        if self.initialized {
            return Ok(());
        }
        if self.trace_enabled {
            sink.on_header(&self.design)?;
            let mut inits = Vec::with_capacity(self.design.signals.len());
            for s in &self.design.signals {
                if let Some(v) = self.state.read(s.id.0 as usize) {
                    inits.push((s.id, v));
                }
            }
            sink.on_initial(&inits)?;
        }

        let slot = self.wheel.entry(0).or_default();
        for (idx, p) in self.procs.iter_mut().enumerate() {
            let pid = ProcessId(idx as u32);
            if p.domain == ExecDomain::Dataflow {
                slot.active_dataflow.insert(pid);
            } else {
                p.queued = true;
                slot.active_procs.push_back(pid);
            }
        }
        self.initialized = true;
        Ok(())
    }

    /// Runs the simulation until `$finish`, `$stop`, empty queue, or `max_time`.
    pub fn run_until(&mut self, max_time: u64, sink: &mut dyn TraceSink) -> SimResult<StopReason> {
        self.initialize(sink)?;
        self.stopped = false;

        loop {
            if self.finished {
                if self.trace_enabled {
                    sink.on_finish(self.current_time)?;
                }
                return Ok(StopReason::Finished);
            }
            let Some((&next_time, _)) = self.wheel.first_key_value() else {
                if self.trace_enabled {
                    sink.on_finish(self.current_time)?;
                }
                return Ok(StopReason::NoEvents);
            };
            if next_time > max_time {
                if self.trace_enabled {
                    sink.on_finish(max_time)?;
                }
                return Ok(StopReason::TimeLimit);
            }
            let reason = self.step_time(sink)?;
            if matches!(reason, StopReason::Finished | StopReason::Stopped) {
                if reason == StopReason::Finished && self.trace_enabled {
                    sink.on_finish(self.current_time)?;
                }
                return Ok(reason);
            }
        }
    }

    /// Executes one full simulation timestamp (all delta cycles and Postponed region).
    pub fn step_time(&mut self, sink: &mut dyn TraceSink) -> SimResult<StopReason> {
        self.initialize(sink)?;
        let Some((&next_time, _)) = self.wheel.first_key_value() else {
            return Ok(StopReason::NoEvents);
        };
        self.current_time = next_time;
        if self.trace_enabled {
            sink.on_time(next_time)?;
        }

        let mut deltas_here = 0u32;
        loop {
            deltas_here += 1;
            if deltas_here > MAX_DELTA_CYCLES {
                return Err(SimError::Runtime(format!(
                    "zero-delay combinational/event loop exceeded {MAX_DELTA_CYCLES} delta cycles at time {}",
                    self.current_time
                )));
            }
            let progressed = self.step_delta_inner(sink)?;
            if progressed {
                if let Some(hook) = &mut self.phase_hook {
                    hook.on_delta_end(self.current_time, self.delta_count);
                }
            }
            if self.finished {
                return Ok(StopReason::Finished);
            }
            if self.stopped {
                return Ok(StopReason::Stopped);
            }
            if !progressed {
                break;
            }
        }

        // Postponed region: evaluate `$strobe` after all Active/Inactive/NBA deltas settle.
        let strobes = self
            .wheel
            .get_mut(&self.current_time)
            .map(|slot| std::mem::take(&mut slot.strobes))
            .unwrap_or_default();
        for st in strobes {
            let line = format_display(&st.args, &self.state, &st.locals, self.current_time)?;
            self.stdout.push_str(&line);
            self.stdout.push('\n');
        }
        if let Some(hook) = &mut self.phase_hook {
            hook.on_postponed(self.current_time);
        }

        // Clean up empty time slot.
        if self
            .wheel
            .get(&self.current_time)
            .is_some_and(TimeSlot::is_empty)
        {
            self.wheel.remove(&self.current_time);
        }

        Ok(StopReason::StepComplete)
    }

    /// Executes one delta cycle at the earliest pending timestamp (for GUI/debugger stepping).
    pub fn step_delta(&mut self, sink: &mut dyn TraceSink) -> SimResult<StopReason> {
        self.initialize(sink)?;
        let Some((&next_time, _)) = self.wheel.first_key_value() else {
            return Ok(StopReason::NoEvents);
        };
        if next_time != self.current_time {
            self.current_time = next_time;
            if self.trace_enabled {
                sink.on_time(next_time)?;
            }
        }
        let _ = self.step_delta_inner(sink)?;
        if self.finished {
            return Ok(StopReason::Finished);
        }
        if self.stopped {
            return Ok(StopReason::Stopped);
        }
        if self.wheel.get(&self.current_time).is_some_and(|s| {
            s.active_procs.is_empty()
                && s.active_dataflow.is_empty()
                && s.inactive_procs.is_empty()
                && s.nba_updates.is_empty()
        }) {
            let strobes = self
                .wheel
                .get_mut(&self.current_time)
                .map(|slot| std::mem::take(&mut slot.strobes))
                .unwrap_or_default();
            for st in strobes {
                let line = format_display(&st.args, &self.state, &st.locals, self.current_time)?;
                self.stdout.push_str(&line);
                self.stdout.push('\n');
            }
            if self
                .wheel
                .get(&self.current_time)
                .is_some_and(TimeSlot::is_empty)
            {
                self.wheel.remove(&self.current_time);
            }
        }
        Ok(StopReason::StepComplete)
    }

    fn step_delta_inner(&mut self, sink: &mut dyn TraceSink) -> SimResult<bool> {
        let mut did_work = false;

        // 1. Active behavioral processes.
        while let Some(pid) = self
            .wheel
            .get_mut(&self.current_time)
            .and_then(|slot| slot.active_procs.pop_front())
        {
            did_work = true;
            self.procs[pid.0 as usize].queued = false;
            self.run_behavioral_process(pid, sink)?;
            if self.finished || self.stopped {
                return Ok(true);
            }
        }

        // 2. Active dataflow partitions (levelized, dispatched through `ExecutionBackend`).
        let active_df: Vec<ProcessId> = self
            .wheel
            .get_mut(&self.current_time)
            .map(|slot| {
                let v: Vec<ProcessId> = slot.active_dataflow.iter().copied().collect();
                slot.active_dataflow.clear();
                v
            })
            .unwrap_or_default();
        if !active_df.is_empty() {
            did_work = true;
            let level_count = self.plan.dataflow_levels.len();
            for level_idx in 0..level_count {
                let logs = self.backend.eval_dataflow_level(
                    &self.design,
                    &self.plan.dataflow_levels[level_idx],
                    &active_df,
                    &self.state,
                    self.current_time,
                )?;
                for log in logs {
                    for w in log.writes {
                        self.commit_signal_write(SignalId(w.signal), &w.value, sink)?;
                    }
                }
            }
        }

        // If dataflow writes re-populated Active, finish Active before Inactive/NBA.
        if self
            .wheel
            .get(&self.current_time)
            .is_some_and(|s| !s.active_procs.is_empty() || !s.active_dataflow.is_empty())
        {
            self.delta_count += 1;
            return Ok(true);
        }

        // 3. Inactive region (`#0` resumes promoted to Active).
        let inactive: VecDeque<ProcessId> = self
            .wheel
            .get_mut(&self.current_time)
            .map(|s| std::mem::take(&mut s.inactive_procs))
            .unwrap_or_default();
        if !inactive.is_empty() {
            let slot = self.wheel.entry(self.current_time).or_default();
            for pid in inactive {
                slot.active_procs.push_back(pid);
            }
            self.delta_count += 1;
            return Ok(true);
        }

        // 4. NBA region (`<=` commits).
        let nbas = self
            .wheel
            .get_mut(&self.current_time)
            .map(|s| std::mem::take(&mut s.nba_updates))
            .unwrap_or_default();
        if !nbas.is_empty() {
            for upd in nbas {
                self.apply_lhs_signal_write(&upd.lhs, &upd.value, sink)?;
            }
            self.delta_count += 1;
            return Ok(true);
        }

        if did_work {
            self.delta_count += 1;
        }
        Ok(false)
    }

    fn run_behavioral_process(
        &mut self,
        pid: ProcessId,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let idx = pid.0 as usize;
        if self.procs[idx].done {
            return Ok(());
        }

        loop {
            let Some(frame) = self.procs[idx].stack.pop() else {
                self.procs[idx].done = true;
                return Ok(());
            };
            match frame {
                Frame::AlwaysLoop { body } => {
                    self.procs[idx]
                        .stack
                        .push(Frame::AlwaysLoop { body: body.clone() });
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![body],
                        idx: 0,
                    });
                }
                Frame::Seq {
                    stmts,
                    idx: stmt_idx,
                } => {
                    if stmt_idx >= stmts.len() {
                        continue;
                    }
                    let stmt = stmts[stmt_idx].clone();
                    if stmt_idx + 1 < stmts.len() {
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts,
                            idx: stmt_idx + 1,
                        });
                    }
                    if self.exec_stmt(pid, stmt, sink)? {
                        // Process suspended on `#delay`, `@(event)`, `$finish`, or `$stop`.
                        return Ok(());
                    }
                }
                Frame::Repeat { remaining, body } => {
                    if remaining > 0 {
                        if remaining > 1 {
                            self.procs[idx].stack.push(Frame::Repeat {
                                remaining: remaining - 1,
                                body: body.clone(),
                            });
                        }
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts: vec![body],
                            idx: 0,
                        });
                    }
                }
                Frame::While { cond, body } => {
                    let c = eval_expr(
                        &cond,
                        &self.state,
                        &self.procs[idx].locals,
                        self.current_time,
                    )?;
                    if c.is_truthy() {
                        self.procs[idx].stack.push(Frame::While {
                            cond,
                            body: body.clone(),
                        });
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts: vec![body],
                            idx: 0,
                        });
                    }
                }
                Frame::For {
                    cond,
                    step,
                    body,
                    run_step,
                } => {
                    if run_step {
                        if let Some(st) = step.clone() {
                            self.procs[idx].stack.push(Frame::For {
                                cond,
                                step,
                                body,
                                run_step: false,
                            });
                            self.procs[idx].stack.push(Frame::Seq {
                                stmts: vec![st],
                                idx: 0,
                            });
                            continue;
                        }
                    }
                    let cont = match &cond {
                        Some(c) => {
                            eval_expr(c, &self.state, &self.procs[idx].locals, self.current_time)?
                                .is_truthy()
                        }
                        None => true,
                    };
                    if cont {
                        self.procs[idx].stack.push(Frame::For {
                            cond,
                            step,
                            body: body.clone(),
                            run_step: true,
                        });
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts: vec![body],
                            idx: 0,
                        });
                    }
                }
            }
        }
    }

    /// Executes one statement; returns `Ok(true)` if the process suspended or terminated.
    fn exec_stmt(
        &mut self,
        pid: ProcessId,
        stmt: Stmt,
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        let idx = pid.0 as usize;
        match stmt {
            Stmt::Noop => Ok(false),
            Stmt::Block(stmts) => {
                if !stmts.is_empty() {
                    self.procs[idx].stack.push(Frame::Seq { stmts, idx: 0 });
                }
                Ok(false)
            }
            Stmt::LocalDecl {
                slot,
                width,
                signed,
                four_state,
                init,
            } => {
                let val = if let Some(expr) = init {
                    let raw = eval_expr(
                        &expr,
                        &self.state,
                        &self.procs[idx].locals,
                        self.current_time,
                    )?;
                    let r = raw.resize(width, raw.is_signed()).with_signed(signed);
                    if four_state {
                        r
                    } else {
                        r.to_two_state()
                    }
                } else if four_state {
                    Logic4::all_x(width, signed)
                } else {
                    Logic4::zero(width, signed)
                };
                self.procs[idx].locals.insert(slot, val);
                Ok(false)
            }
            Stmt::Assign {
                lhs,
                rhs,
                nonblocking,
            } => {
                let val = eval_expr(
                    &rhs,
                    &self.state,
                    &self.procs[idx].locals,
                    self.current_time,
                )?;
                if nonblocking {
                    if let LhsTarget::Local(slot) = lhs {
                        // Local variables in NBA still update on NBA; for simplicity update local immediately only if blocking.
                        self.procs[idx].locals.insert(slot, val);
                    } else {
                        self.wheel
                            .entry(self.current_time)
                            .or_default()
                            .nba_updates
                            .push(NbaUpdate { lhs, value: val });
                    }
                } else {
                    self.apply_blocking_lhs(pid, &lhs, &val, sink)?;
                }
                Ok(false)
            }
            Stmt::Delay { ticks, body } => {
                let tv = eval_expr(
                    &ticks,
                    &self.state,
                    &self.procs[idx].locals,
                    self.current_time,
                )?;
                let delta = tv.to_u64().unwrap_or(0);
                self.procs[idx].stack.push(Frame::Seq {
                    stmts: vec![*body],
                    idx: 0,
                });
                self.procs[idx].queued = true;
                if delta == 0 {
                    // IEEE 1800-2023 §4.4.2.2: `#0` suspends to Inactive region of the current slot.
                    self.wheel
                        .entry(self.current_time)
                        .or_default()
                        .inactive_procs
                        .push_back(pid);
                } else {
                    let wake_time = self.current_time.saturating_add(delta);
                    self.wheel
                        .entry(wake_time)
                        .or_default()
                        .active_procs
                        .push_back(pid);
                }
                Ok(true)
            }
            Stmt::EventWait { events, body } => {
                self.procs[idx].stack.push(Frame::Seq {
                    stmts: vec![*body],
                    idx: 0,
                });
                self.register_waiters(pid, events);
                Ok(true)
            }
            Stmt::If {
                cond,
                then_branch,
                else_branch,
            } => {
                let c = eval_expr(
                    &cond,
                    &self.state,
                    &self.procs[idx].locals,
                    self.current_time,
                )?;
                if c.is_truthy() {
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![*then_branch],
                        idx: 0,
                    });
                } else if let Some(eb) = else_branch {
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![*eb],
                        idx: 0,
                    });
                }
                Ok(false)
            }
            Stmt::Case {
                kind,
                expr,
                arms,
                default,
            } => {
                let disc = eval_expr(
                    &expr,
                    &self.state,
                    &self.procs[idx].locals,
                    self.current_time,
                )?;
                for (pats, body) in arms {
                    for pat in pats {
                        let pv = eval_expr(
                            &pat,
                            &self.state,
                            &self.procs[idx].locals,
                            self.current_time,
                        )?;
                        if case_matches(kind, &disc, &pv) {
                            self.procs[idx].stack.push(Frame::Seq {
                                stmts: vec![body],
                                idx: 0,
                            });
                            return Ok(false);
                        }
                    }
                }
                if let Some(def) = default {
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![*def],
                        idx: 0,
                    });
                }
                Ok(false)
            }
            Stmt::Repeat { count, body } => {
                let cv = eval_expr(
                    &count,
                    &self.state,
                    &self.procs[idx].locals,
                    self.current_time,
                )?;
                let remaining = cv.to_i128().unwrap_or(0).max(0) as usize;
                if remaining > 0 {
                    self.procs[idx].stack.push(Frame::Repeat {
                        remaining,
                        body: *body,
                    });
                }
                Ok(false)
            }
            Stmt::While { cond, body } => {
                self.procs[idx]
                    .stack
                    .push(Frame::While { cond, body: *body });
                Ok(false)
            }
            Stmt::For {
                init,
                cond,
                step,
                body,
            } => {
                self.procs[idx].stack.push(Frame::For {
                    cond,
                    step: step.map(|s| *s),
                    body: *body,
                    run_step: false,
                });
                if let Some(i) = init {
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![*i],
                        idx: 0,
                    });
                }
                Ok(false)
            }
            Stmt::Display { kind, args } => {
                match kind {
                    DisplayKind::Display => {
                        let line = format_display(
                            &args,
                            &self.state,
                            &self.procs[idx].locals,
                            self.current_time,
                        )?;
                        self.stdout.push_str(&line);
                        self.stdout.push('\n');
                    }
                    DisplayKind::Write => {
                        let line = format_display(
                            &args,
                            &self.state,
                            &self.procs[idx].locals,
                            self.current_time,
                        )?;
                        self.stdout.push_str(&line);
                    }
                    DisplayKind::Strobe => {
                        let locals = self.procs[idx].locals.clone();
                        self.wheel
                            .entry(self.current_time)
                            .or_default()
                            .strobes
                            .push(StrobeItem { args, locals });
                    }
                }
                Ok(false)
            }
            Stmt::Finish => {
                self.finished = true;
                Ok(true)
            }
            Stmt::Stop => {
                self.stopped = true;
                Ok(true)
            }
            Stmt::DumpFile(path) => {
                self.dumpfile_override = Some(path);
                Ok(false)
            }
            Stmt::DumpVars => {
                self.trace_enabled = true;
                Ok(false)
            }
        }
    }

    fn apply_blocking_lhs(
        &mut self,
        pid: ProcessId,
        lhs: &LhsTarget,
        val: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        match lhs {
            LhsTarget::Local(slot) => {
                let locals = &mut self.procs[pid.0 as usize].locals;
                let updated = if let Some(prev) = locals.get(slot) {
                    val.resize(prev.width(), val.is_signed())
                        .with_signed(prev.is_signed())
                } else {
                    val.clone()
                };
                locals.insert(*slot, updated);
                Ok(())
            }
            LhsTarget::Signal(_) | LhsTarget::SignalSlice { .. } => {
                self.apply_lhs_signal_write(lhs, val, sink)
            }
            LhsTarget::Concat(parts) => {
                let mut widths = Vec::with_capacity(parts.len());
                for p in parts {
                    widths.push(lhs_width(
                        p,
                        &self.state,
                        &self.procs[pid.0 as usize].locals,
                    )?);
                }
                let total: u32 = widths.iter().sum();
                let wide = val.resize(total.max(1), false);
                let mut cursor = total;
                for (part, w) in parts.iter().zip(widths) {
                    cursor -= w;
                    let slice = wide.slice(cursor, w);
                    self.apply_blocking_lhs(pid, part, &slice, sink)?;
                }
                Ok(())
            }
        }
    }

    fn apply_lhs_signal_write(
        &mut self,
        lhs: &LhsTarget,
        val: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        match lhs {
            LhsTarget::Signal(sig) => self.commit_signal_write(*sig, val, sink),
            LhsTarget::SignalSlice { sig, lo, width } => {
                let mut cur = self
                    .state
                    .read(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
                cur.write_slice(*lo, *width, val);
                self.commit_signal_write(*sig, &cur, sink)
            }
            LhsTarget::Local(_) => Ok(()),
            LhsTarget::Concat(parts) => {
                let empty_locals = BTreeMap::new();
                let mut widths = Vec::with_capacity(parts.len());
                for p in parts {
                    widths.push(lhs_width(p, &self.state, &empty_locals)?);
                }
                let total: u32 = widths.iter().sum();
                let wide = val.resize(total.max(1), false);
                let mut cursor = total;
                for (part, w) in parts.iter().zip(widths) {
                    cursor -= w;
                    let slice = wide.slice(cursor, w);
                    self.apply_lhs_signal_write(part, &slice, sink)?;
                }
                Ok(())
            }
        }
    }

    fn commit_signal_write(
        &mut self,
        sig: SignalId,
        val: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let prev = self
            .state
            .read(sig.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
        let changed = self
            .state
            .write(sig.0 as usize, val)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
        if !changed {
            return Ok(());
        }
        let next = self
            .state
            .read(sig.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
        self.notify_signal_change(sig, &prev, &next, sink)
    }

    fn notify_signal_change(
        &mut self,
        sig: SignalId,
        prev: &Logic4,
        next: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        if self.trace_enabled {
            sink.on_time(self.current_time)?;
            sink.on_change(sig, next)?;
        }

        if let Some(hook) = &mut self.phase_hook {
            if hook.on_signal_change(self.current_time, sig, next) {
                self.stopped = true;
            }
        }

        // Wake static dataflow fanout processes.
        if let Some(df_procs) = self.dataflow_fanout.get(sig.0 as usize) {
            if !df_procs.is_empty() {
                let slot = self.wheel.entry(self.current_time).or_default();
                for &pid in df_procs {
                    slot.active_dataflow.insert(pid);
                }
            }
        }

        // Wake matching dynamic behavioral waiters.
        let prev_lsb = prev.bit(0);
        let next_lsb = next.bit(0);
        let to_wake: Vec<ProcessId> = self
            .waiters
            .get(sig.0 as usize)
            .map(|list| {
                list.iter()
                    .filter(|&&(_, edge)| edge_matches(edge, prev_lsb, next_lsb))
                    .map(|&(pid, _)| pid)
                    .collect()
            })
            .unwrap_or_default();

        for pid in to_wake {
            self.clear_waiters(pid);
            let p = &mut self.procs[pid.0 as usize];
            if !p.queued && !p.done {
                p.queued = true;
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .active_procs
                    .push_back(pid);
            }
        }

        Ok(())
    }

    fn register_waiters(&mut self, pid: ProcessId, events: Vec<SensitivityItem>) {
        self.clear_waiters(pid);
        for ev in &events {
            if let Some(bucket) = self.waiters.get_mut(ev.signal.0 as usize) {
                bucket.push((pid, ev.edge));
            }
        }
        self.procs[pid.0 as usize].waiting = events;
    }

    fn clear_waiters(&mut self, pid: ProcessId) {
        let old = std::mem::take(&mut self.procs[pid.0 as usize].waiting);
        for ev in old {
            if let Some(bucket) = self.waiters.get_mut(ev.signal.0 as usize) {
                bucket.retain(|&(p, _)| p != pid);
            }
        }
    }
}

fn edge_matches(edge: EdgeKind, prev: Bit4, next: Bit4) -> bool {
    match edge {
        EdgeKind::Any => true,
        EdgeKind::Posedge => Bit4::is_posedge(prev, next),
        EdgeKind::Negedge => Bit4::is_negedge(prev, next),
        EdgeKind::Edge => Bit4::is_posedge(prev, next) || Bit4::is_negedge(prev, next),
    }
}

fn format_display(
    args: &[FormatArg],
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
    current_time: u64,
) -> SimResult<String> {
    let mut out = String::new();
    let mut i = 0;
    while i < args.len() {
        match &args[i] {
            FormatArg::Literal(fmt_str) => {
                i += 1;
                let mut chars = fmt_str.chars().peekable();
                while let Some(c) = chars.next() {
                    if c != '%' {
                        out.push(c);
                        continue;
                    }
                    if chars.peek() == Some(&'%') {
                        chars.next();
                        out.push('%');
                        continue;
                    }
                    // Consume optional width/zero specifier (e.g. `%0d`, `%0t`, `%04h`).
                    let mut min_width = String::new();
                    while let Some(&d) = chars.peek() {
                        if d.is_ascii_digit() {
                            min_width.push(d);
                            chars.next();
                        } else {
                            break;
                        }
                    }
                    let spec = chars.next().unwrap_or('d');
                    let Some(val_arg) = args.get(i) else {
                        continue;
                    };
                    i += 1;
                    let val = match val_arg {
                        FormatArg::Expr(e) => eval_expr(e, state, locals, current_time)?,
                        FormatArg::Literal(s) => {
                            out.push_str(s);
                            continue;
                        }
                    };
                    let mut formatted = match spec.to_ascii_lowercase() {
                        'b' => val.format_bin(),
                        'h' | 'x' => val.format_hex(),
                        't' => val
                            .to_u64()
                            .map_or_else(|| val.format_dec(), |t| t.to_string()),
                        _ => val.format_dec(),
                    };
                    // IEEE 1800-2023 §21.2.1.3: `%0h`/`%0b` prints minimum width (no leading zeros).
                    if min_width == "0" && matches!(spec.to_ascii_lowercase(), 'b' | 'h' | 'x') {
                        let trimmed = formatted.trim_start_matches('0');
                        formatted = if trimmed.is_empty() {
                            "0".to_string()
                        } else {
                            trimmed.to_string()
                        };
                    } else if let Ok(pad) = min_width.parse::<usize>() {
                        if pad > formatted.len() {
                            let fill = if min_width.starts_with('0') { '0' } else { ' ' };
                            for _ in 0..(pad - formatted.len()) {
                                out.push(fill);
                            }
                        }
                    }
                    out.push_str(&formatted);
                }
            }
            FormatArg::Expr(e) => {
                let v = eval_expr(e, state, locals, current_time)?;
                out.push_str(&v.format_dec());
                i += 1;
            }
        }
    }
    Ok(out)
}
