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

use crate::backend::{
    case_matches, eval_expr_with_effects_in_sub_attr, format_display_with_effects_in_sub_attr,
    format_strobe_with_design, lhs_width_with_design, ExecutionBackend, ExprSideEffects,
};
use crate::error::{SimError, SimResult};
use crate::ir::{
    ArrayId, BranchKind, DisplayKind, EdgeKind, ExecDomain, FormatArg, LhsTarget, LocalSlot,
    ParamDir, ProcessId, ProcessKind, SensitivityItem, SignalId, SimDesign, SimExpr, SourceLoc,
    Stmt, StmtId, SubroutineId,
};
use crate::partition::PartitionPlan;
use crate::trace::{BranchDecision, TraceSink, WriteAttribution};
use crate::value::{Bit4, Logic4, StagedBranch, StagedLoc, StateBuffer};

/// Maximum delta cycles allowed within a single simulation timestamp before aborting as a zero-delay loop.
const MAX_DELTA_CYCLES: u32 = 100_000;

/// Maximum nested subroutine call depth allowed before aborting with a runtime error.
const MAX_CALL_DEPTH: usize = 64;

/// Synthetic driver ID used for constant declaration net initializers (`wire w = 1'b1;`).
const DESIGN_INIT_DRIVER: u32 = u32::MAX;

#[inline]
fn default_logic4(width: u32, signed: bool, four_state: bool) -> Logic4 {
    if four_state {
        Logic4::all_x(width, signed)
    } else {
        Logic4::zero(width, signed)
    }
}

#[inline]
fn coerce_logic4(val: &Logic4, width: u32, signed: bool, four_state: bool) -> Logic4 {
    let coerced = val.resize(width, val.is_signed()).with_signed(signed);
    if four_state {
        coerced
    } else {
        coerced.to_two_state()
    }
}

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
enum NbaTarget {
    Signal {
        sig: SignalId,
        slice: Option<(u32, u32)>,
    },
    SignalSlices {
        sig: SignalId,
        ops: Vec<(Option<(u32, u32)>, Logic4)>,
    },
    ArrayElem {
        array: ArrayId,
        flat_idx: Option<usize>,
        slice: Option<(u32, u32)>,
    },
    Local {
        pid: ProcessId,
        slot: LocalSlot,
        slice: Option<(u32, u32)>,
        four_state: bool,
    },
}

#[derive(Clone, Debug, PartialEq, Eq)]
struct PendingWriteAttr {
    process: ProcessId,
    stmt_id: Option<StmtId>,
    loc: Option<SourceLoc>,
    branches: Vec<BranchDecision>,
}

fn push_unique_attr(
    map: &mut BTreeMap<SignalId, Vec<PendingWriteAttr>>,
    sig: SignalId,
    pa: PendingWriteAttr,
) {
    let list = map.entry(sig).or_default();
    if !list.contains(&pa) {
        list.push(pa);
    }
}

const fn from_staged_loc(loc: StagedLoc) -> SourceLoc {
    SourceLoc {
        file: loc.file,
        line: loc.line,
        column: loc.column,
        expansion: loc.expansion,
    }
}

fn from_staged_branch(b: &StagedBranch) -> BranchDecision {
    BranchDecision {
        loc: from_staged_loc(b.loc),
        kind: BranchKind::from_u8(b.kind),
        condition: b.condition.clone(),
        evaluated: b.evaluated.clone(),
        taken: b.taken,
    }
}

#[derive(Clone, Debug)]
struct NbaUpdate {
    driver: u32,
    target: NbaTarget,
    value: Logic4,
    attr: Option<Box<PendingWriteAttr>>,
}

#[derive(Clone, Debug)]
struct StrobeItem {
    args: Vec<FormatArg>,
    locals: BTreeMap<LocalSlot, Logic4>,
    caller_sub: Option<SubroutineId>,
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
    /// Restore caller local frame and apply `output`/`inout`/`ref` writebacks upon subroutine exit.
    CallReturn {
        sub: SubroutineId,
        caller_locals: BTreeMap<LocalSlot, Logic4>,
        caller_sub: Option<SubroutineId>,
        writebacks: Vec<(LocalSlot, LhsTarget)>,
        ret_slot: Option<LocalSlot>,
        call_site: Option<(Option<StmtId>, Option<SourceLoc>)>,
        call_branch_len: Option<usize>,
    },
    /// Restore `ProcRuntime::branch_stack` to `target_len` upon exiting an `if`/`case` arm.
    PopBranch { target_len: usize },
    /// Restore `ProcRuntime::current_stmt` upon exiting a wrapped statement.
    PopStmt {
        prev: Option<(Option<StmtId>, Option<SourceLoc>)>,
    },
}

#[derive(Clone, Debug)]
struct ProcRuntime {
    domain: ExecDomain,
    stack: Vec<Frame>,
    locals: BTreeMap<LocalSlot, Logic4>,
    waiting: Vec<SensitivityItem>,
    waiting_arrays: Vec<ArrayId>,
    current_sub: Option<SubroutineId>,
    queued: bool,
    done: bool,
    branch_stack: Vec<BranchDecision>,
    current_stmt: Option<(Option<StmtId>, Option<SourceLoc>)>,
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
    net_drivers: Vec<BTreeMap<u32, Logic4>>,
    waiters: Vec<Vec<(ProcessId, EdgeKind)>>,
    array_waiters: Vec<Vec<ProcessId>>,
    static_subroutine_locals: Vec<BTreeMap<LocalSlot, Logic4>>,
    static_locals_inited: Vec<BTreeSet<LocalSlot>>,
    wheel: BTreeMap<u64, TimeSlot>,
    current_time: u64,
    time_delta: u32,
    delta_count: u64,
    initialized: bool,
    finished: bool,
    stopped: bool,
    stdout: String,
    dumpfile_override: Option<String>,
    trace_enabled: bool,
    under_ai: bool,
}

/// Core IEEE 1800 event-driven simulation engine.
pub struct Kernel {
    design: SimDesign,
    plan: PartitionPlan,
    backend: Box<dyn ExecutionBackend>,
    state: StateBuffer,
    procs: Vec<ProcRuntime>,
    /// Per-net driver table (`SignalId` -> `driver_id -> contributed Logic4`), resolved via `Logic4::resolve_tri`.
    net_drivers: Vec<BTreeMap<u32, Logic4>>,
    /// Static sensitivity fanout for dataflow processes (`SignalId` -> `Vec<ProcessId>`).
    dataflow_fanout: Vec<Vec<ProcessId>>,
    /// Static sensitivity fanout for dataflow processes (`ArrayId` -> `Vec<ProcessId>`).
    array_fanout: Vec<Vec<ProcessId>>,
    /// Dynamic sensitivity waiters for suspended behavioral processes (`SignalId` -> `Vec<(ProcessId, EdgeKind)>`).
    waiters: Vec<Vec<(ProcessId, EdgeKind)>>,
    /// Dynamic sensitivity waiters for suspended behavioral processes reading unpacked arrays (`ArrayId` -> `Vec<ProcessId>`).
    array_waiters: Vec<Vec<ProcessId>>,
    /// Persistent local frames for `!is_automatic` subroutines (`SubroutineId` -> `LocalSlot -> Logic4`).
    static_subroutine_locals: Vec<BTreeMap<LocalSlot, Logic4>>,
    /// Tracks once-only initialization of static local declarations per subroutine.
    static_locals_inited: Vec<BTreeSet<LocalSlot>>,
    wheel: BTreeMap<u64, TimeSlot>,
    current_time: u64,
    time_delta: u32,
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
        let array_specs: Vec<(usize, u32, bool)> = design
            .arrays
            .iter()
            .map(|a| (a.elem_count(), a.elem_width, a.four_state))
            .collect();
        let mut state = StateBuffer::from_inits_and_arrays(&init_specs, &array_specs);
        let sig_count = design.signals.len();
        let arr_count = design.arrays.len();

        let mut net_drivers = vec![BTreeMap::new(); sig_count];
        for (sig_idx, s) in design.signals.iter().enumerate() {
            if let Some(nk) = s.net_kind {
                if s.init != Logic4::all_z(s.width, s.signed) {
                    net_drivers[sig_idx].insert(DESIGN_INIT_DRIVER, s.init.clone());
                }
                let settled = Logic4::resolve_tri_per_bit(
                    s.width,
                    net_drivers[sig_idx].values(),
                    nk,
                    design.per_bit_net_kind(s.id),
                )
                .with_signed(s.signed);
                let _ = state.write(sig_idx, &settled);
            }
        }

        let mut dataflow_fanout: Vec<Vec<ProcessId>> = vec![Vec::new(); sig_count];
        let mut array_fanout: Vec<Vec<ProcessId>> = vec![Vec::new(); arr_count];
        let mut procs = Vec::with_capacity(design.processes.len());

        for p in &design.processes {
            if p.domain == ExecDomain::Dataflow {
                for &sig in &p.reads {
                    if let Some(bucket) = dataflow_fanout.get_mut(sig.0 as usize) {
                        bucket.push(p.id);
                    }
                }
                for &arr in &p.array_reads {
                    if let Some(bucket) = array_fanout.get_mut(arr.0 as usize) {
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
                | ProcessKind::ContinuousAssign => {
                    if p.domain == ExecDomain::Behavioral {
                        let wait_stmt = Stmt::EventWait {
                            events: p.sensitivity.clone(),
                            body: Box::new(p.body.clone()),
                        };
                        stack.push(Frame::AlwaysLoop { body: wait_stmt });
                        stack.push(Frame::Seq {
                            stmts: vec![p.body.clone()],
                            idx: 0,
                        });
                    }
                }
            }
            procs.push(ProcRuntime {
                domain: p.domain,
                stack,
                locals: BTreeMap::new(),
                waiting: Vec::new(),
                waiting_arrays: Vec::new(),
                current_sub: None,
                queued: false,
                done: false,
                branch_stack: Vec::new(),
                current_stmt: None,
            });
        }

        for bucket in &mut dataflow_fanout {
            bucket.sort_unstable();
            bucket.dedup();
        }
        for bucket in &mut array_fanout {
            bucket.sort_unstable();
            bucket.dedup();
        }

        let mut static_subroutine_locals = vec![BTreeMap::new(); design.subroutines.len()];
        let static_locals_inited = vec![BTreeSet::new(); design.subroutines.len()];
        for (sub_idx, sub) in design.subroutines.iter().enumerate() {
            if !sub.is_automatic || !sub.static_locals.is_empty() {
                let map = &mut static_subroutine_locals[sub_idx];
                if !sub.is_automatic {
                    for p in &sub.params {
                        map.insert(p.slot, default_logic4(p.width, p.signed, p.four_state));
                    }
                    if let Some(rs) = sub.ret_slot {
                        map.insert(
                            rs,
                            default_logic4(sub.ret_width, sub.ret_signed, sub.ret_four_state),
                        );
                    }
                }
                for &(slot, w, s, fs) in &sub.static_locals {
                    map.insert(slot, default_logic4(w, s, fs));
                }
            }
        }

        Self {
            design,
            plan,
            backend,
            state,
            procs,
            net_drivers,
            dataflow_fanout,
            array_fanout,
            waiters: vec![Vec::new(); sig_count],
            array_waiters: vec![Vec::new(); arr_count],
            static_subroutine_locals,
            static_locals_inited,
            wheel: BTreeMap::new(),
            current_time: 0,
            time_delta: 0,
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

    /// Reads one flattened element from unpacked array `array`, preserving declared signedness.
    #[must_use]
    pub fn read_array_elem(&self, array: ArrayId, flat_idx: usize) -> Option<Logic4> {
        let decl = self.design.array(array)?;
        self.state
            .read_array_elem(array.0, flat_idx)
            .map(|v| v.with_signed(decl.signed))
    }

    /// Looks up an unpacked array by hierarchical path (`"top.mem"`) and reads element `flat_idx`.
    #[must_use]
    pub fn read_array_elem_by_path(&self, path: &str, flat_idx: usize) -> Option<Logic4> {
        let id = self.design.array_by_path(path)?;
        self.read_array_elem(id, flat_idx)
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
            net_drivers: self.net_drivers.clone(),
            waiters: self.waiters.clone(),
            array_waiters: self.array_waiters.clone(),
            static_subroutine_locals: self.static_subroutine_locals.clone(),
            static_locals_inited: self.static_locals_inited.clone(),
            wheel: self.wheel.clone(),
            current_time: self.current_time,
            time_delta: self.time_delta,
            delta_count: self.delta_count,
            initialized: self.initialized,
            finished: self.finished,
            stopped: self.stopped,
            stdout: self.stdout.clone(),
            dumpfile_override: self.dumpfile_override.clone(),
            trace_enabled: self.trace_enabled,
            under_ai: self.under_ai,
        }
    }

    /// Restores the kernel to a previously captured [`KernelSnapshot`].
    pub fn restore(&mut self, snap: &KernelSnapshot) {
        self.state.clone_from(&snap.state);
        self.procs.clone_from(&snap.procs);
        self.net_drivers.clone_from(&snap.net_drivers);
        self.waiters.clone_from(&snap.waiters);
        self.array_waiters.clone_from(&snap.array_waiters);
        self.static_subroutine_locals
            .clone_from(&snap.static_subroutine_locals);
        self.static_locals_inited
            .clone_from(&snap.static_locals_inited);
        self.wheel.clone_from(&snap.wheel);
        self.current_time = snap.current_time;
        self.time_delta = snap.time_delta;
        self.delta_count = snap.delta_count;
        self.initialized = snap.initialized;
        self.finished = snap.finished;
        self.stopped = snap.stopped;
        self.stdout.clone_from(&snap.stdout);
        self.dumpfile_override.clone_from(&snap.dumpfile_override);
        self.trace_enabled = snap.trace_enabled;
        self.under_ai = snap.under_ai;
    }

    #[inline]
    fn wants_attr(&self, sink: &dyn TraceSink) -> bool {
        self.trace_enabled && sink.wants_attribution()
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
            let ext_attr;
            let attrs: &[PendingWriteAttr] = if self.wants_attr(sink) {
                ext_attr = [PendingWriteAttr {
                    process: ProcessId(u32::MAX),
                    stmt_id: None,
                    loc: None,
                    branches: Vec::new(),
                }];
                &ext_attr
            } else {
                &[]
            };
            self.notify_signal_change_attr(signal, &prev, &next, attrs, sink)?;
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
            let ext_attr;
            let attrs: &[PendingWriteAttr] = if self.wants_attr(sink) {
                ext_attr = [PendingWriteAttr {
                    process: ProcessId(u32::MAX),
                    stmt_id: None,
                    loc: None,
                    branches: Vec::new(),
                }];
                &ext_attr
            } else {
                &[]
            };
            self.notify_signal_change_attr(signal, &prev, &next, attrs, sink)?;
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
        let ext_attr;
        let attrs: &[PendingWriteAttr] = if self.wants_attr(sink) {
            ext_attr = [PendingWriteAttr {
                process: ProcessId(u32::MAX),
                stmt_id: None,
                loc: None,
                branches: Vec::new(),
            }];
            &ext_attr
        } else {
            &[]
        };
        self.commit_signal_write_attr(signal, value, attrs, sink)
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
        self.time_delta = 0;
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
        self.flush_postponed_strobes()?;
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

    fn flush_postponed_strobes(&mut self) -> SimResult<()> {
        let strobes = self
            .wheel
            .get_mut(&self.current_time)
            .map(|slot| std::mem::take(&mut slot.strobes))
            .unwrap_or_default();
        for st in strobes {
            let mut locals = st.locals;
            if let Some(sub) = st.caller_sub {
                if self.design.subroutine(sub).is_some_and(|d| !d.is_automatic) {
                    if let Some(static_map) = self.static_subroutine_locals.get(sub.0 as usize) {
                        for (slot, val) in static_map {
                            locals.insert(*slot, val.clone());
                        }
                    }
                }
            }
            let line = format_strobe_with_design(
                &st.args,
                &self.design,
                &self.state,
                &locals,
                &mut self.static_subroutine_locals,
                &mut self.static_locals_inited,
                self.current_time,
            )?;
            self.stdout.push_str(&line);
            self.stdout.push('\n');
        }
        Ok(())
    }

    /// Executes one delta cycle at the earliest pending timestamp (for GUI/debugger stepping).
    pub fn step_delta(&mut self, sink: &mut dyn TraceSink) -> SimResult<StopReason> {
        self.initialize(sink)?;
        let Some((&next_time, _)) = self.wheel.first_key_value() else {
            return Ok(StopReason::NoEvents);
        };
        if next_time != self.current_time {
            self.current_time = next_time;
            self.time_delta = 0;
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
            self.flush_postponed_strobes()?;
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
            let wants_attr = self.wants_attr(sink);
            let level_count = self.plan.dataflow_levels.len();
            for level_idx in 0..level_count {
                let logs = self.backend.eval_dataflow_level_attributed(
                    &self.design,
                    &self.plan.dataflow_levels[level_idx],
                    &active_df,
                    &self.state,
                    self.current_time,
                    wants_attr,
                )?;
                let mut dirty_nets = BTreeSet::<SignalId>::new();
                let mut dirty_vars = BTreeMap::<SignalId, Logic4>::new();
                let mut dirty_var_attrs = BTreeMap::<SignalId, Vec<PendingWriteAttr>>::new();
                let mut dirty_net_attrs = BTreeMap::<SignalId, Vec<PendingWriteAttr>>::new();
                let mut dirty_arrays = BTreeMap::<(ArrayId, usize), Logic4>::new();
                for log in logs {
                    for (w_idx, w) in log.writes.into_iter().enumerate() {
                        let sig = SignalId(w.signal);
                        let pending_attr = if wants_attr {
                            log.write_attrs.get(w_idx).map(|wa| {
                                let start = wa.branch_start as usize;
                                let end = start
                                    .saturating_add(wa.branch_len as usize)
                                    .min(log.branches.len());
                                let branches = log.branches[start..end]
                                    .iter()
                                    .map(from_staged_branch)
                                    .collect();
                                PendingWriteAttr {
                                    process: ProcessId(w.process),
                                    stmt_id: wa.stmt_id.map(StmtId),
                                    loc: wa.loc.map(from_staged_loc),
                                    branches,
                                }
                            })
                        } else {
                            None
                        };
                        if self
                            .design
                            .signal(sig)
                            .is_some_and(|s| s.net_kind.is_some())
                        {
                            if let Some(drv_map) = self.net_drivers.get_mut(sig.0 as usize) {
                                drv_map.insert(w.process, w.value);
                                dirty_nets.insert(sig);
                                if let Some(pa) = pending_attr {
                                    push_unique_attr(&mut dirty_net_attrs, sig, pa);
                                }
                            }
                        } else {
                            match w.slice {
                                None => {
                                    dirty_vars.insert(sig, w.value);
                                    if let Some(pa) = pending_attr {
                                        dirty_var_attrs.insert(sig, vec![pa]);
                                    }
                                }
                                Some((lo, width)) => {
                                    let entry = match dirty_vars.entry(sig) {
                                        std::collections::btree_map::Entry::Occupied(e) => {
                                            e.into_mut()
                                        }
                                        std::collections::btree_map::Entry::Vacant(e) => {
                                            let base = self
                                                .state
                                                .read_driven(sig.0 as usize)
                                                .ok_or_else(|| {
                                                    SimError::Runtime(format!(
                                                        "invalid signal id {}",
                                                        sig.0
                                                    ))
                                                })?;
                                            e.insert(base)
                                        }
                                    };
                                    entry.write_slice(lo, width, &w.value);
                                    if let Some(pa) = pending_attr {
                                        push_unique_attr(&mut dirty_var_attrs, sig, pa);
                                    }
                                }
                            }
                        }
                    }
                    for aw in log.array_writes {
                        let key = (ArrayId(aw.array), aw.elem_idx as usize);
                        match aw.slice {
                            None => {
                                dirty_arrays.insert(key, aw.value);
                            }
                            Some((lo, width)) => {
                                let entry = match dirty_arrays.entry(key) {
                                    std::collections::btree_map::Entry::Occupied(e) => e.into_mut(),
                                    std::collections::btree_map::Entry::Vacant(e) => {
                                        let Some(base) = self
                                            .state
                                            .read_array_elem(aw.array, aw.elem_idx as usize)
                                        else {
                                            continue;
                                        };
                                        e.insert(base)
                                    }
                                };
                                entry.write_slice(lo, width, &aw.value);
                            }
                        }
                    }
                }
                for (sig, val) in dirty_vars {
                    let attrs = dirty_var_attrs.remove(&sig).unwrap_or_default();
                    self.commit_signal_write_attr(sig, &val, &attrs, sink)?;
                }
                for ((arr, elem_idx), val) in dirty_arrays {
                    self.commit_array_write(arr, elem_idx, &val)?;
                }
                for sig in dirty_nets {
                    let attrs = dirty_net_attrs.remove(&sig).unwrap_or_default();
                    self.resolve_and_commit_net_attr(sig, &attrs, sink)?;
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
            self.time_delta = self.time_delta.saturating_add(1);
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
            self.time_delta = self.time_delta.saturating_add(1);
            return Ok(true);
        }

        // 4. NBA region (`<=` commits).
        let nbas = self
            .wheel
            .get_mut(&self.current_time)
            .map(|s| std::mem::take(&mut s.nba_updates))
            .unwrap_or_default();
        if !nbas.is_empty() {
            let mut dirty_nets = BTreeSet::<SignalId>::new();
            let mut dirty_net_attrs = BTreeMap::<SignalId, Vec<PendingWriteAttr>>::new();
            for upd in nbas {
                self.apply_nba_update(upd, &mut dirty_nets, &mut dirty_net_attrs, sink)?;
            }
            for sig in dirty_nets {
                let attrs = dirty_net_attrs.remove(&sig).unwrap_or_default();
                self.resolve_and_commit_net_attr(sig, &attrs, sink)?;
            }
            self.delta_count += 1;
            self.time_delta = self.time_delta.saturating_add(1);
            return Ok(true);
        }

        if did_work {
            self.delta_count += 1;
            self.time_delta = self.time_delta.saturating_add(1);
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
        if let Some(sub) = self.procs[idx].current_sub {
            for (slot, val) in &self.static_subroutine_locals[sub.0 as usize] {
                self.procs[idx].locals.insert(*slot, val.clone());
            }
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
                    if self.exec_stmt(pid, stmt, sink)? || self.finished || self.stopped {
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
                    let c = self.eval_stmt_expr(pid, &cond, sink)?;
                    if self.finished || self.stopped {
                        return Ok(());
                    }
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
                            let cv = self.eval_stmt_expr(pid, c, sink)?;
                            if self.finished || self.stopped {
                                return Ok(());
                            }
                            cv.is_truthy()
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
                Frame::CallReturn {
                    sub,
                    caller_locals,
                    caller_sub,
                    writebacks,
                    ret_slot: _,
                    call_site,
                    call_branch_len,
                } => {
                    self.finish_call_return(
                        pid,
                        sub,
                        caller_locals,
                        caller_sub,
                        &writebacks,
                        call_site,
                        call_branch_len,
                        sink,
                    )?;
                }
                Frame::PopBranch { target_len } => {
                    self.procs[idx].branch_stack.truncate(target_len);
                }
                Frame::PopStmt { prev } => {
                    self.procs[idx].current_stmt = prev;
                }
            }
        }
    }

    fn save_proc_static_locals(&mut self, pid: ProcessId, sub: SubroutineId) {
        let idx = pid.0 as usize;
        if let Some(decl) = self.design.subroutine(sub) {
            if !decl.is_automatic {
                self.static_subroutine_locals[sub.0 as usize] = self.procs[idx].locals.clone();
            } else if !decl.static_locals.is_empty() {
                let dst = &mut self.static_subroutine_locals[sub.0 as usize];
                for &(slot, _, _, _) in &decl.static_locals {
                    if let Some(v) = self.procs[idx].locals.get(&slot) {
                        dst.insert(slot, v.clone());
                    }
                }
            }
        }
    }

    fn eval_stmt_expr(
        &mut self,
        pid: ProcessId,
        expr: &SimExpr,
        sink: &mut dyn TraceSink,
    ) -> SimResult<Logic4> {
        let (val, _) = self.eval_stmt_expr_attr(pid, expr, sink)?;
        Ok(val)
    }

    fn eval_stmt_expr_attr(
        &mut self,
        pid: ProcessId,
        expr: &SimExpr,
        sink: &mut dyn TraceSink,
    ) -> SimResult<(Logic4, Vec<BranchDecision>)> {
        let idx = pid.0 as usize;
        let wants_attr = self.wants_attr(sink);
        let caller_sub = self.procs[idx].current_sub;
        if let Some(sub) = caller_sub {
            self.save_proc_static_locals(pid, sub);
        }
        let (val, effects) = eval_expr_with_effects_in_sub_attr(
            expr,
            &self.design,
            &self.state,
            &mut self.procs[idx].locals,
            caller_sub,
            &mut self.static_subroutine_locals,
            &mut self.static_locals_inited,
            self.current_time,
            wants_attr,
        )?;
        if let Some(sub) = caller_sub {
            self.save_proc_static_locals(pid, sub);
        }
        let eval_branches: Vec<BranchDecision> = if wants_attr {
            effects
                .eval_branches
                .iter()
                .map(from_staged_branch)
                .collect()
        } else {
            Vec::new()
        };
        self.apply_expr_side_effects(pid, effects, sink)?;
        Ok((val, eval_branches))
    }

    fn apply_expr_side_effects(
        &mut self,
        pid: ProcessId,
        effects: ExprSideEffects,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let wants_attr = self.wants_attr(sink);
        let idx = pid.0 as usize;
        let mut dirty_nets = BTreeSet::<SignalId>::new();
        let mut dirty_net_attrs = BTreeMap::<SignalId, Vec<PendingWriteAttr>>::new();
        for (w_idx, (sig, val)) in effects.signal_writes.into_iter().enumerate() {
            let pending_attr = if wants_attr {
                let mut branches = self.procs[idx].branch_stack.clone();
                let (stmt_id, loc) = if let Some(wa) = effects.signal_write_attrs.get(w_idx) {
                    branches.extend(wa.branches.iter().map(from_staged_branch));
                    (wa.stmt_id, wa.loc)
                } else {
                    (None, None)
                };
                Some(PendingWriteAttr {
                    process: pid,
                    stmt_id: stmt_id
                        .or_else(|| self.procs[idx].current_stmt.and_then(|(id, _)| id)),
                    loc: loc.or_else(|| self.procs[idx].current_stmt.and_then(|(_, l)| l)),
                    branches,
                })
            } else {
                None
            };
            if self
                .design
                .signal(sig)
                .is_some_and(|s| s.net_kind.is_some())
            {
                if let Some(drv_map) = self.net_drivers.get_mut(sig.0 as usize) {
                    drv_map.insert(pid.0, val);
                    dirty_nets.insert(sig);
                    if let Some(pa) = pending_attr {
                        push_unique_attr(&mut dirty_net_attrs, sig, pa);
                    }
                }
            } else {
                let attrs: &[PendingWriteAttr] = pending_attr.as_slice();
                self.commit_signal_write_attr(sig, &val, attrs, sink)?;
            }
        }
        for sig in dirty_nets {
            let attrs = dirty_net_attrs.remove(&sig).unwrap_or_default();
            self.resolve_and_commit_net_attr(sig, &attrs, sink)?;
        }
        for (array, flat_idx, val) in effects.array_writes {
            self.commit_array_write(array, flat_idx, &val)?;
        }
        for (newline, text) in effects.stdout_ops {
            self.stdout.push_str(&text);
            if newline {
                self.stdout.push('\n');
            }
        }
        if !effects.strobes.is_empty() {
            let slot = self.wheel.entry(self.current_time).or_default();
            for (args, locals) in effects.strobes {
                slot.strobes.push(StrobeItem {
                    args,
                    locals,
                    caller_sub: None,
                });
            }
        }
        if let Some(path) = effects.dumpfile {
            self.dumpfile_override = Some(path);
        }
        if effects.dumpvars {
            self.trace_enabled = true;
        }
        if effects.finish {
            self.finished = true;
        }
        if effects.stop {
            self.stopped = true;
        }
        Ok(())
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
            Stmt::Meta { id, inner } => {
                if self.wants_attr(sink) {
                    let prev = self.procs[idx].current_stmt;
                    let loc = self.design.stmt_meta(id).map(|m| m.loc);
                    self.procs[idx].current_stmt = Some((Some(id), loc));
                    self.procs[idx].stack.push(Frame::PopStmt { prev });
                }
                self.exec_stmt(pid, *inner, sink)
            }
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
                if let Some(sub) = self.procs[idx].current_sub {
                    let is_static_local = self
                        .design
                        .subroutine(sub)
                        .is_some_and(|d| d.static_locals.iter().any(|&(s, _, _, _)| s == slot));
                    if is_static_local && !self.static_locals_inited[sub.0 as usize].insert(slot) {
                        return Ok(false);
                    }
                }
                let val = if let Some(expr) = init {
                    let raw = self.eval_stmt_expr(pid, &expr, sink)?;
                    coerce_logic4(&raw, width, signed, four_state)
                } else {
                    default_logic4(width, signed, four_state)
                };
                self.procs[idx].locals.insert(slot, val);
                Ok(false)
            }
            Stmt::Assign {
                lhs,
                rhs,
                nonblocking,
            } => {
                let (val, rhs_branches) = self.eval_stmt_expr_attr(pid, &rhs, sink)?;
                if self.finished || self.stopped {
                    return Ok(true);
                }
                let pending = if self.wants_attr(sink) {
                    let mut branches = self.procs[idx].branch_stack.clone();
                    branches.extend(rhs_branches);
                    Some(PendingWriteAttr {
                        process: pid,
                        stmt_id: self.procs[idx].current_stmt.and_then(|(id, _)| id),
                        loc: self.procs[idx].current_stmt.and_then(|(_, l)| l),
                        branches,
                    })
                } else {
                    None
                };
                if nonblocking {
                    self.schedule_nba_lhs(pid, &lhs, &val, pending.as_ref(), sink)?;
                } else {
                    self.apply_blocking_lhs_attr(pid, &lhs, &val, pending.as_ref(), sink)?;
                }
                Ok(false)
            }
            Stmt::Delay { ticks, body } => {
                let tv = self.eval_stmt_expr(pid, &ticks, sink)?;
                if self.finished || self.stopped {
                    return Ok(true);
                }
                let delta = tv.to_u64().unwrap_or(0);
                self.procs[idx].stack.push(Frame::Seq {
                    stmts: vec![*body],
                    idx: 0,
                });
                self.procs[idx].queued = true;
                if let Some(sub) = self.procs[idx].current_sub {
                    self.save_proc_static_locals(pid, sub);
                }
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
                let mut waiting_arrays = Vec::new();
                if events.is_empty() || events.iter().all(|e| e.edge == EdgeKind::Any) {
                    let mut sig_reads = Vec::new();
                    let mut sig_writes = Vec::new();
                    let mut arr_writes = Vec::new();
                    self.design.collect_io_transitive(
                        &body,
                        &mut sig_reads,
                        &mut sig_writes,
                        &mut waiting_arrays,
                        &mut arr_writes,
                    );
                    waiting_arrays.sort_unstable();
                    waiting_arrays.dedup();
                }
                self.procs[idx].stack.push(Frame::Seq {
                    stmts: vec![*body],
                    idx: 0,
                });
                if let Some(sub) = self.procs[idx].current_sub {
                    self.save_proc_static_locals(pid, sub);
                }
                self.register_waiters(pid, events, waiting_arrays);
                Ok(true)
            }
            Stmt::If {
                cond,
                then_branch,
                else_branch,
            } => {
                let c = self.eval_stmt_expr(pid, &cond, sink)?;
                if self.finished || self.stopped {
                    return Ok(true);
                }
                let taken = c.is_truthy();
                let branch_stmt = if taken {
                    Some(*then_branch)
                } else {
                    else_branch.map(|eb| *eb)
                };
                if let Some(next_stmt) = branch_stmt {
                    if self.wants_attr(sink) {
                        let (loc, condition) = self.procs[idx]
                            .current_stmt
                            .and_then(|(id_opt, _)| id_opt)
                            .and_then(|id| self.design.stmt_meta(id))
                            .map_or_else(
                                || (SourceLoc::UNKNOWN, cond.display_compact(Some(&self.design))),
                                |m| (m.loc, m.summary.clone()),
                            );
                        let target_len = self.procs[idx].branch_stack.len();
                        self.procs[idx].stack.push(Frame::PopBranch { target_len });
                        self.procs[idx].branch_stack.push(BranchDecision {
                            loc,
                            kind: BranchKind::If,
                            condition,
                            evaluated: c.format_compact(),
                            taken,
                        });
                    }
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![next_stmt],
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
                let disc = self.eval_stmt_expr(pid, &expr, sink)?;
                if self.finished || self.stopped {
                    return Ok(true);
                }
                let wants_attr = self.wants_attr(sink);
                let case_stmt_id = self.procs[idx].current_stmt.and_then(|(id, _)| id);
                let case_fallback_loc = case_stmt_id
                    .and_then(|id| self.design.stmt_meta(id))
                    .map_or(SourceLoc::UNKNOWN, |m| m.loc);
                for (arm_idx, (pats, body)) in arms.into_iter().enumerate() {
                    for pat in &pats {
                        let (pv, pat_branches) = self.eval_stmt_expr_attr(pid, pat, sink)?;
                        if self.finished || self.stopped {
                            return Ok(true);
                        }
                        if case_matches(kind, &disc, &pv) {
                            if wants_attr {
                                let (loc, condition) = case_stmt_id
                                    .and_then(|cid| self.design.case_arm_meta(cid, arm_idx))
                                    .map_or_else(
                                        || {
                                            let cond_str = pats
                                                .iter()
                                                .map(|p| p.display_compact(Some(&self.design)))
                                                .collect::<Vec<_>>()
                                                .join(", ");
                                            (case_fallback_loc, cond_str)
                                        },
                                        |(l, s)| (l, s.to_string()),
                                    );
                                let target_len = self.procs[idx].branch_stack.len();
                                self.procs[idx].stack.push(Frame::PopBranch { target_len });
                                self.procs[idx].branch_stack.extend(pat_branches);
                                self.procs[idx].branch_stack.push(BranchDecision {
                                    loc,
                                    kind: BranchKind::Case,
                                    condition,
                                    evaluated: disc.format_compact(),
                                    taken: true,
                                });
                            }
                            self.procs[idx].stack.push(Frame::Seq {
                                stmts: vec![body],
                                idx: 0,
                            });
                            return Ok(false);
                        }
                    }
                }
                if let Some(def) = default {
                    if wants_attr {
                        let def_loc = case_stmt_id
                            .and_then(|cid| self.design.case_default_loc(cid))
                            .unwrap_or(case_fallback_loc);
                        let target_len = self.procs[idx].branch_stack.len();
                        self.procs[idx].stack.push(Frame::PopBranch { target_len });
                        self.procs[idx].branch_stack.push(BranchDecision {
                            loc: def_loc,
                            kind: BranchKind::Case,
                            condition: "default".to_string(),
                            evaluated: disc.format_compact(),
                            taken: true,
                        });
                    }
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![*def],
                        idx: 0,
                    });
                }
                Ok(false)
            }
            Stmt::Repeat { count, body } => {
                let cv = self.eval_stmt_expr(pid, &count, sink)?;
                if self.finished || self.stopped {
                    return Ok(true);
                }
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
                    DisplayKind::Display | DisplayKind::Write => {
                        let caller_sub = self.procs[idx].current_sub;
                        if let Some(sub) = caller_sub {
                            self.save_proc_static_locals(pid, sub);
                        }
                        let wants_attr = self.wants_attr(sink);
                        let (line, effects) = format_display_with_effects_in_sub_attr(
                            &args,
                            &self.design,
                            &self.state,
                            &mut self.procs[idx].locals,
                            caller_sub,
                            &mut self.static_subroutine_locals,
                            &mut self.static_locals_inited,
                            self.current_time,
                            wants_attr,
                        )?;
                        if let Some(sub) = caller_sub {
                            self.save_proc_static_locals(pid, sub);
                        }
                        self.apply_expr_side_effects(pid, effects, sink)?;
                        self.stdout.push_str(&line);
                        if matches!(kind, DisplayKind::Display) {
                            self.stdout.push('\n');
                        }
                    }
                    DisplayKind::Strobe => {
                        let locals = self.procs[idx].locals.clone();
                        let caller_sub = self.procs[idx].current_sub;
                        self.wheel
                            .entry(self.current_time)
                            .or_default()
                            .strobes
                            .push(StrobeItem {
                                args,
                                locals,
                                caller_sub,
                            });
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
            Stmt::Call { sub, args } => {
                let call_depth = self.procs[idx]
                    .stack
                    .iter()
                    .filter(|f| matches!(f, Frame::CallReturn { .. }))
                    .count();
                if call_depth >= MAX_CALL_DEPTH {
                    return Err(SimError::Runtime(format!(
                        "subroutine call depth exceeded {MAX_CALL_DEPTH}"
                    )));
                }
                let decl =
                    self.design.subroutine(sub).cloned().ok_or_else(|| {
                        SimError::Runtime(format!("invalid subroutine id {}", sub.0))
                    })?;

                // Evaluate `input`/`inout`/`ref` arguments in caller's frame before swapping locals.
                let mut in_vals = Vec::with_capacity(decl.params.len());
                for (param, arg) in decl.params.iter().zip(args.iter()) {
                    if matches!(param.dir, ParamDir::Input | ParamDir::Inout | ParamDir::Ref) {
                        let raw = if let Some(expr) = &arg.expr {
                            self.eval_stmt_expr(pid, expr, sink)?
                        } else if let Some(target) = &arg.target {
                            self.read_lhs_value(pid, target, sink)?
                        } else {
                            default_logic4(param.width, param.signed, param.four_state)
                        };
                        if self.finished || self.stopped {
                            return Ok(true);
                        }
                        in_vals.push(Some(coerce_logic4(
                            &raw,
                            param.width,
                            param.signed,
                            param.four_state,
                        )));
                    } else {
                        in_vals.push(None);
                    }
                }

                if let Some(prev_sub) = self.procs[idx].current_sub {
                    self.save_proc_static_locals(pid, prev_sub);
                }

                let caller_locals = std::mem::take(&mut self.procs[idx].locals);
                let caller_sub = self.procs[idx].current_sub.take();

                if decl.is_automatic {
                    for &(slot, _, _, _) in &decl.static_locals {
                        if let Some(v) = self.static_subroutine_locals[sub.0 as usize].get(&slot) {
                            self.procs[idx].locals.insert(slot, v.clone());
                        }
                    }
                    if let Some(rs) = decl.ret_slot {
                        self.procs[idx].locals.insert(
                            rs,
                            default_logic4(decl.ret_width, decl.ret_signed, decl.ret_four_state),
                        );
                    }
                    if !decl.static_locals.is_empty() {
                        self.procs[idx].current_sub = Some(sub);
                    }
                } else {
                    self.procs[idx].locals = self.static_subroutine_locals[sub.0 as usize].clone();
                    self.procs[idx].current_sub = Some(sub);
                }

                for (param, val_opt) in decl.params.iter().zip(in_vals) {
                    match val_opt {
                        Some(v) => {
                            self.procs[idx].locals.insert(param.slot, v);
                        }
                        None => {
                            if decl.is_automatic {
                                self.procs[idx].locals.insert(
                                    param.slot,
                                    default_logic4(param.width, param.signed, param.four_state),
                                );
                            }
                        }
                    }
                }

                let mut writebacks = Vec::new();
                for (param, arg) in decl.params.iter().zip(args.iter()) {
                    if matches!(
                        param.dir,
                        ParamDir::Output | ParamDir::Inout | ParamDir::Ref
                    ) {
                        if let Some(target) = &arg.target {
                            writebacks.push((param.slot, target.clone()));
                        }
                    }
                }

                let call_site = self.procs[idx].current_stmt;
                let call_branch_len = if self.wants_attr(sink) {
                    Some(self.procs[idx].branch_stack.len())
                } else {
                    None
                };
                self.procs[idx].stack.push(Frame::CallReturn {
                    sub,
                    caller_locals,
                    caller_sub,
                    writebacks,
                    ret_slot: decl.ret_slot,
                    call_site,
                    call_branch_len,
                });
                self.procs[idx].stack.push(Frame::Seq {
                    stmts: vec![decl.body],
                    idx: 0,
                });
                Ok(false)
            }
            Stmt::Return(opt_expr) => {
                let ret_val = if let Some(expr) = opt_expr {
                    let v = self.eval_stmt_expr(pid, &expr, sink)?;
                    if self.finished || self.stopped {
                        return Ok(true);
                    }
                    Some(v)
                } else {
                    None
                };
                while let Some(frame) = self.procs[idx].stack.pop() {
                    match frame {
                        Frame::PopBranch { target_len } => {
                            self.procs[idx].branch_stack.truncate(target_len);
                        }
                        Frame::PopStmt { prev } => {
                            self.procs[idx].current_stmt = prev;
                        }
                        Frame::CallReturn {
                            sub,
                            caller_locals,
                            caller_sub,
                            writebacks,
                            ret_slot,
                            call_site,
                            call_branch_len,
                        } => {
                            if let (Some(rv), Some(rs)) = (ret_val, ret_slot) {
                                if let Some(decl) = self.design.subroutine(sub) {
                                    let coerced = coerce_logic4(
                                        &rv,
                                        decl.ret_width,
                                        decl.ret_signed,
                                        decl.ret_four_state,
                                    );
                                    self.procs[idx].locals.insert(rs, coerced);
                                }
                            }
                            self.finish_call_return(
                                pid,
                                sub,
                                caller_locals,
                                caller_sub,
                                &writebacks,
                                call_site,
                                call_branch_len,
                                sink,
                            )?;
                            return Ok(false);
                        }
                        _ => {}
                    }
                }
                self.procs[idx].done = true;
                Ok(true)
            }
            Stmt::ReadMem {
                hex,
                path,
                array,
                start,
                finish,
            } => {
                self.exec_readmem(
                    pid,
                    hex,
                    &path,
                    array,
                    start.as_ref(),
                    finish.as_ref(),
                    sink,
                )?;
                Ok(false)
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn finish_call_return(
        &mut self,
        pid: ProcessId,
        sub: SubroutineId,
        caller_locals: BTreeMap<LocalSlot, Logic4>,
        caller_sub: Option<SubroutineId>,
        writebacks: &[(LocalSlot, LhsTarget)],
        call_site: Option<(Option<StmtId>, Option<SourceLoc>)>,
        call_branch_len: Option<usize>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let idx = pid.0 as usize;
        let wb_vals: Vec<(Logic4, &LhsTarget)> = writebacks
            .iter()
            .map(|(slot, target)| {
                let v = self.procs[idx]
                    .locals
                    .get(slot)
                    .cloned()
                    .unwrap_or_else(|| Logic4::all_x(1, false));
                (v, target)
            })
            .collect();

        self.save_proc_static_locals(pid, sub);

        self.procs[idx].locals = caller_locals;
        self.procs[idx].current_sub = caller_sub;
        if let Some(prev_sub) = caller_sub {
            for (slot, val) in &self.static_subroutine_locals[prev_sub.0 as usize] {
                self.procs[idx].locals.insert(*slot, val.clone());
            }
        }

        let pending = if self.wants_attr(sink) {
            if let Some(len) = call_branch_len {
                self.procs[idx].branch_stack.truncate(len);
            }
            self.procs[idx].current_stmt = call_site;
            Some(PendingWriteAttr {
                process: pid,
                stmt_id: call_site.and_then(|(id, _)| id),
                loc: call_site.and_then(|(_, l)| l),
                branches: self.procs[idx].branch_stack.clone(),
            })
        } else {
            None
        };

        let mut dirty_nets = BTreeSet::new();
        let mut dirty_net_attrs = BTreeMap::<SignalId, Vec<PendingWriteAttr>>::new();
        let wb_attrs: &[PendingWriteAttr] = pending.as_slice();
        for (val, target) in wb_vals {
            let mut dirty_vars = Vec::<(SignalId, Logic4)>::new();
            self.apply_blocking_lhs_inner(
                pid,
                target,
                &val,
                pending.as_ref(),
                &mut dirty_nets,
                &mut dirty_net_attrs,
                &mut dirty_vars,
                sink,
            )?;
            self.flush_dirty_vars(&mut dirty_vars, wb_attrs, sink)?;
        }
        for sig in dirty_nets {
            let attrs = dirty_net_attrs.remove(&sig).unwrap_or_default();
            self.resolve_and_commit_net_attr(sig, &attrs, sink)?;
        }
        if let Some(prev_sub) = caller_sub {
            self.save_proc_static_locals(pid, prev_sub);
        }
        Ok(())
    }

    fn read_lhs_value(
        &mut self,
        pid: ProcessId,
        target: &LhsTarget,
        sink: &mut dyn TraceSink,
    ) -> SimResult<Logic4> {
        let idx = pid.0 as usize;
        match target {
            LhsTarget::Signal(sig) => self
                .state
                .read(sig.0 as usize)
                .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0))),
            LhsTarget::SignalSlice { sig, lo, width } => {
                let base = self
                    .state
                    .read(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
                Ok(base.slice(*lo, *width))
            }
            LhsTarget::Local(slot) => {
                self.procs[idx].locals.get(slot).cloned().ok_or_else(|| {
                    SimError::Runtime(format!("uninitialized local slot {}", slot.0))
                })
            }
            LhsTarget::LocalSlice {
                slot, lo, width, ..
            } => {
                let base = self.procs[idx].locals.get(slot).ok_or_else(|| {
                    SimError::Runtime(format!("uninitialized local slot {}", slot.0))
                })?;
                Ok(base.slice(*lo, *width))
            }
            LhsTarget::ArrayElem {
                array,
                indices,
                slice,
            } => {
                let decl =
                    self.design.array(*array).cloned().ok_or_else(|| {
                        SimError::Runtime(format!("invalid array id {}", array.0))
                    })?;
                let mut idx_vals: Option<Vec<i128>> = Some(Vec::with_capacity(indices.len()));
                for idx_expr in indices {
                    let v = self.eval_stmt_expr(pid, idx_expr, sink)?;
                    if let (Some(vec), Some(n)) = (&mut idx_vals, v.to_i128()) {
                        vec.push(n);
                    } else {
                        idx_vals = None;
                    }
                }
                let elem = if let Some(fi) = idx_vals.and_then(|v| decl.flat_index(&v)) {
                    self.state.read_array_elem(array.0, fi).map_or_else(
                        || default_logic4(decl.elem_width, decl.signed, decl.four_state),
                        |v| v.with_signed(decl.signed),
                    )
                } else {
                    default_logic4(decl.elem_width, decl.signed, decl.four_state)
                };
                Ok(match slice {
                    Some((lo, width)) => elem.slice(*lo, *width),
                    None => elem,
                })
            }
            LhsTarget::Concat(parts) => {
                let mut vals = Vec::with_capacity(parts.len());
                for p in parts {
                    vals.push(self.read_lhs_value(pid, p, sink)?);
                }
                Ok(Logic4::concat(&vals))
            }
        }
    }

    fn schedule_nba_lhs(
        &mut self,
        pid: ProcessId,
        lhs: &LhsTarget,
        val: &Logic4,
        attr: Option<&PendingWriteAttr>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let boxed_attr = || attr.cloned().map(Box::new);
        match lhs {
            LhsTarget::Signal(sig) => {
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::Signal {
                            sig: *sig,
                            slice: None,
                        },
                        value: val.clone(),
                        attr: boxed_attr(),
                    });
                Ok(())
            }
            LhsTarget::SignalSlice { sig, lo, width } => {
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::Signal {
                            sig: *sig,
                            slice: Some((*lo, *width)),
                        },
                        value: val.clone(),
                        attr: boxed_attr(),
                    });
                Ok(())
            }
            LhsTarget::Local(slot) => {
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::Local {
                            pid,
                            slot: *slot,
                            slice: None,
                            four_state: self.design.local_four_state(*slot),
                        },
                        value: val.clone(),
                        attr: None,
                    });
                Ok(())
            }
            LhsTarget::LocalSlice {
                slot,
                lo,
                width,
                four_state,
            } => {
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::Local {
                            pid,
                            slot: *slot,
                            slice: Some((*lo, *width)),
                            four_state: *four_state,
                        },
                        value: val.clone(),
                        attr: None,
                    });
                Ok(())
            }
            LhsTarget::ArrayElem {
                array,
                indices,
                slice,
            } => {
                // IEEE 1800-2023 §10.4.2: evaluate array index expressions in the Active region,
                // while deferring element slice RMW to the NBA update region.
                let decl =
                    self.design.array(*array).cloned().ok_or_else(|| {
                        SimError::Runtime(format!("invalid array id {}", array.0))
                    })?;
                let mut idx_vals: Option<Vec<i128>> = Some(Vec::with_capacity(indices.len()));
                for idx_expr in indices {
                    let v = self.eval_stmt_expr(pid, idx_expr, sink)?;
                    if let (Some(vec), Some(n)) = (&mut idx_vals, v.to_i128()) {
                        vec.push(n);
                    } else {
                        idx_vals = None;
                    }
                }
                let flat_idx = idx_vals.and_then(|v| decl.flat_index(&v));
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::ArrayElem {
                            array: *array,
                            flat_idx,
                            slice: *slice,
                        },
                        value: val.clone(),
                        attr: None,
                    });
                Ok(())
            }
            LhsTarget::Concat(_) => {
                let mut staged = Vec::new();
                self.schedule_nba_concat_parts(pid, lhs, val, attr, &mut staged, sink)?;
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .extend(staged);
                Ok(())
            }
        }
    }

    fn push_nba_var_part(
        out: &mut Vec<NbaUpdate>,
        driver: u32,
        sig: SignalId,
        slice: Option<(u32, u32)>,
        value: Logic4,
        attr: Option<Box<PendingWriteAttr>>,
    ) {
        for existing in out.iter_mut() {
            match &mut existing.target {
                NbaTarget::Signal {
                    sig: prev_sig,
                    slice: prev_slice,
                } if *prev_sig == sig => {
                    let first_val = std::mem::replace(&mut existing.value, Logic4::zero(1, false));
                    let ops = vec![(*prev_slice, first_val), (slice, value)];
                    existing.target = NbaTarget::SignalSlices { sig, ops };
                    return;
                }
                NbaTarget::SignalSlices { sig: prev_sig, ops } if *prev_sig == sig => {
                    ops.push((slice, value));
                    return;
                }
                _ => {}
            }
        }
        out.push(NbaUpdate {
            driver,
            target: NbaTarget::Signal { sig, slice },
            value,
            attr,
        });
    }

    fn schedule_nba_concat_parts(
        &mut self,
        pid: ProcessId,
        lhs: &LhsTarget,
        val: &Logic4,
        attr: Option<&PendingWriteAttr>,
        out: &mut Vec<NbaUpdate>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let boxed_attr = || attr.cloned().map(Box::new);
        match lhs {
            LhsTarget::Signal(sig) => {
                let is_net = self
                    .design
                    .signal(*sig)
                    .is_some_and(|s| s.net_kind.is_some());
                if is_net {
                    out.push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::Signal {
                            sig: *sig,
                            slice: None,
                        },
                        value: val.clone(),
                        attr: boxed_attr(),
                    });
                } else {
                    Self::push_nba_var_part(out, pid.0, *sig, None, val.clone(), boxed_attr());
                }
                Ok(())
            }
            LhsTarget::SignalSlice { sig, lo, width } => {
                let is_net = self
                    .design
                    .signal(*sig)
                    .is_some_and(|s| s.net_kind.is_some());
                if is_net {
                    out.push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::Signal {
                            sig: *sig,
                            slice: Some((*lo, *width)),
                        },
                        value: val.clone(),
                        attr: boxed_attr(),
                    });
                } else {
                    Self::push_nba_var_part(
                        out,
                        pid.0,
                        *sig,
                        Some((*lo, *width)),
                        val.clone(),
                        boxed_attr(),
                    );
                }
                Ok(())
            }
            LhsTarget::Local(slot) => {
                out.push(NbaUpdate {
                    driver: pid.0,
                    target: NbaTarget::Local {
                        pid,
                        slot: *slot,
                        slice: None,
                        four_state: self.design.local_four_state(*slot),
                    },
                    value: val.clone(),
                    attr: None,
                });
                Ok(())
            }
            LhsTarget::LocalSlice {
                slot,
                lo,
                width,
                four_state,
            } => {
                out.push(NbaUpdate {
                    driver: pid.0,
                    target: NbaTarget::Local {
                        pid,
                        slot: *slot,
                        slice: Some((*lo, *width)),
                        four_state: *four_state,
                    },
                    value: val.clone(),
                    attr: None,
                });
                Ok(())
            }
            LhsTarget::ArrayElem {
                array,
                indices,
                slice,
            } => {
                let decl =
                    self.design.array(*array).cloned().ok_or_else(|| {
                        SimError::Runtime(format!("invalid array id {}", array.0))
                    })?;
                let mut idx_vals: Option<Vec<i128>> = Some(Vec::with_capacity(indices.len()));
                for idx_expr in indices {
                    let v = self.eval_stmt_expr(pid, idx_expr, sink)?;
                    if let (Some(vec), Some(n)) = (&mut idx_vals, v.to_i128()) {
                        vec.push(n);
                    } else {
                        idx_vals = None;
                    }
                }
                let flat_idx = idx_vals.and_then(|v| decl.flat_index(&v));
                out.push(NbaUpdate {
                    driver: pid.0,
                    target: NbaTarget::ArrayElem {
                        array: *array,
                        flat_idx,
                        slice: *slice,
                    },
                    value: val.clone(),
                    attr: None,
                });
                Ok(())
            }
            LhsTarget::Concat(parts) => {
                let mut widths = Vec::with_capacity(parts.len());
                for p in parts {
                    widths.push(lhs_width_with_design(
                        p,
                        Some(&self.design),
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
                    self.schedule_nba_concat_parts(pid, part, &slice, attr, out, sink)?;
                }
                Ok(())
            }
        }
    }

    fn apply_nba_update(
        &mut self,
        upd: NbaUpdate,
        dirty_nets: &mut BTreeSet<SignalId>,
        dirty_net_attrs: &mut BTreeMap<SignalId, Vec<PendingWriteAttr>>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let NbaUpdate {
            driver,
            target,
            value,
            attr,
        } = upd;
        match target {
            NbaTarget::Signal { sig, slice } => {
                if let Some((is_net, width, signed, four_state)) = self
                    .design
                    .signal(sig)
                    .map(|s| (s.net_kind.is_some(), s.width, s.signed, s.four_state))
                {
                    if is_net {
                        let driver_val = match slice {
                            Some((lo, w)) => {
                                let mut d = self
                                    .net_drivers
                                    .get(sig.0 as usize)
                                    .and_then(|m| m.get(&driver))
                                    .cloned()
                                    .unwrap_or_else(|| Logic4::all_z(width, signed));
                                d.write_slice(lo, w, &value);
                                d
                            }
                            None => coerce_logic4(&value, width, signed, four_state),
                        };
                        if let Some(drv_map) = self.net_drivers.get_mut(sig.0 as usize) {
                            drv_map.insert(driver, driver_val);
                            dirty_nets.insert(sig);
                            if let Some(pa) = attr {
                                push_unique_attr(dirty_net_attrs, sig, *pa);
                            }
                        }
                        return Ok(());
                    }
                }
                let attrs: Vec<PendingWriteAttr> = attr.map(|pa| vec![*pa]).unwrap_or_default();
                match slice {
                    Some((lo, w)) => {
                        let mut cur = self.state.read_driven(sig.0 as usize).ok_or_else(|| {
                            SimError::Runtime(format!("invalid signal id {}", sig.0))
                        })?;
                        cur.write_slice(lo, w, &value);
                        self.commit_signal_write_attr(sig, &cur, &attrs, sink)
                    }
                    None => self.commit_signal_write_attr(sig, &value, &attrs, sink),
                }
            }
            NbaTarget::SignalSlices { sig, ops } => {
                let Some((width, signed, four_state)) = self
                    .design
                    .signal(sig)
                    .map(|s| (s.width, s.signed, s.four_state))
                else {
                    return Err(SimError::Runtime(format!("invalid signal id {}", sig.0)));
                };
                let mut cur = self
                    .state
                    .read_driven(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
                for (slice, part_val) in ops {
                    match slice {
                        Some((lo, w)) => cur.write_slice(lo, w, &part_val),
                        None => cur = coerce_logic4(&part_val, width, signed, four_state),
                    }
                }
                let attrs: Vec<PendingWriteAttr> = attr.map(|pa| vec![*pa]).unwrap_or_default();
                self.commit_signal_write_attr(sig, &cur, &attrs, sink)
            }
            NbaTarget::ArrayElem {
                array,
                flat_idx,
                slice,
            } => {
                let Some(fi) = flat_idx else {
                    return Ok(());
                };
                let decl =
                    self.design.array(array).cloned().ok_or_else(|| {
                        SimError::Runtime(format!("invalid array id {}", array.0))
                    })?;
                let elem_val = if let Some((lo, w)) = slice {
                    let Some(mut cur) = self.state.read_array_elem(array.0, fi) else {
                        return Ok(());
                    };
                    cur.write_slice(lo, w, &value);
                    let mut coerced = cur.with_signed(decl.signed);
                    if !decl.four_state {
                        coerced = coerced.to_two_state();
                    }
                    coerced
                } else {
                    coerce_logic4(&value, decl.elem_width, decl.signed, decl.four_state)
                };
                self.commit_array_write(array, fi, &elem_val)
            }
            NbaTarget::Local {
                pid,
                slot,
                slice,
                four_state,
            } => {
                let locals = &mut self.procs[pid.0 as usize].locals;
                if let Some((lo, w)) = slice {
                    if let Some(cur) = locals.get_mut(&slot) {
                        cur.write_slice(lo, w, &value);
                        if !four_state {
                            *cur = cur.to_two_state();
                        }
                    }
                } else {
                    let mut updated = if let Some(prev) = locals.get(&slot) {
                        value
                            .resize(prev.width(), value.is_signed())
                            .with_signed(prev.is_signed())
                    } else {
                        value
                    };
                    if !four_state {
                        updated = updated.to_two_state();
                    }
                    locals.insert(slot, updated);
                }
                Ok(())
            }
        }
    }

    fn flush_dirty_vars(
        &mut self,
        dirty_vars: &mut Vec<(SignalId, Logic4)>,
        attrs: &[PendingWriteAttr],
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        for (sig, val) in dirty_vars.drain(..) {
            self.commit_signal_write_attr(sig, &val, attrs, sink)?;
        }
        Ok(())
    }

    fn apply_blocking_lhs_attr(
        &mut self,
        pid: ProcessId,
        lhs: &LhsTarget,
        val: &Logic4,
        attr: Option<&PendingWriteAttr>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let mut dirty_nets = BTreeSet::new();
        let mut dirty_net_attrs = BTreeMap::<SignalId, Vec<PendingWriteAttr>>::new();
        let mut dirty_vars = Vec::<(SignalId, Logic4)>::new();
        self.apply_blocking_lhs_inner(
            pid,
            lhs,
            val,
            attr,
            &mut dirty_nets,
            &mut dirty_net_attrs,
            &mut dirty_vars,
            sink,
        )?;
        let var_attrs: &[PendingWriteAttr] = match attr {
            Some(pa) => std::slice::from_ref(pa),
            None => &[],
        };
        self.flush_dirty_vars(&mut dirty_vars, var_attrs, sink)?;
        for sig in dirty_nets {
            let attrs = dirty_net_attrs.remove(&sig).unwrap_or_default();
            self.resolve_and_commit_net_attr(sig, &attrs, sink)?;
        }
        Ok(())
    }

    #[allow(clippy::too_many_arguments)]
    fn apply_blocking_lhs_inner(
        &mut self,
        pid: ProcessId,
        lhs: &LhsTarget,
        val: &Logic4,
        attr: Option<&PendingWriteAttr>,
        dirty_nets: &mut BTreeSet<SignalId>,
        dirty_net_attrs: &mut BTreeMap<SignalId, Vec<PendingWriteAttr>>,
        dirty_vars: &mut Vec<(SignalId, Logic4)>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        match lhs {
            LhsTarget::Local(slot) => {
                let four_state = self.design.local_four_state(*slot);
                let locals = &mut self.procs[pid.0 as usize].locals;
                let mut updated = if let Some(prev) = locals.get(slot) {
                    val.resize(prev.width(), val.is_signed())
                        .with_signed(prev.is_signed())
                } else {
                    val.clone()
                };
                if !four_state {
                    updated = updated.to_two_state();
                }
                locals.insert(*slot, updated);
                Ok(())
            }
            LhsTarget::LocalSlice {
                slot,
                lo,
                width,
                four_state,
            } => {
                let locals = &mut self.procs[pid.0 as usize].locals;
                let cur = locals.get_mut(slot).ok_or_else(|| {
                    SimError::Runtime(format!("uninitialized local slot {}", slot.0))
                })?;
                cur.write_slice(*lo, *width, val);
                if !*four_state {
                    *cur = cur.to_two_state();
                }
                Ok(())
            }
            LhsTarget::Signal(sig) => {
                if let Some((is_net, width, signed, four_state)) = self
                    .design
                    .signal(*sig)
                    .map(|s| (s.net_kind.is_some(), s.width, s.signed, s.four_state))
                {
                    if is_net {
                        let driver_val = coerce_logic4(val, width, signed, four_state);
                        if let Some(drv_map) = self.net_drivers.get_mut(sig.0 as usize) {
                            drv_map.insert(pid.0, driver_val);
                            dirty_nets.insert(*sig);
                            if let Some(pa) = attr {
                                push_unique_attr(dirty_net_attrs, *sig, pa.clone());
                            }
                        }
                        return Ok(());
                    }
                    let coerced = coerce_logic4(val, width, signed, four_state);
                    if let Some((_, existing)) = dirty_vars.iter_mut().find(|(s, _)| *s == *sig) {
                        *existing = coerced;
                    } else {
                        dirty_vars.push((*sig, coerced));
                    }
                    return Ok(());
                }
                Err(SimError::Runtime(format!("invalid signal id {}", sig.0)))
            }
            LhsTarget::SignalSlice { sig, lo, width } => {
                if let Some((true, net_w, signed, _)) = self
                    .design
                    .signal(*sig)
                    .map(|s| (s.net_kind.is_some(), s.width, s.signed, s.four_state))
                {
                    let mut driver_val = self
                        .net_drivers
                        .get(sig.0 as usize)
                        .and_then(|m| m.get(&pid.0))
                        .cloned()
                        .unwrap_or_else(|| Logic4::all_z(net_w, signed));
                    driver_val.write_slice(*lo, *width, val);
                    if let Some(drv_map) = self.net_drivers.get_mut(sig.0 as usize) {
                        drv_map.insert(pid.0, driver_val);
                        dirty_nets.insert(*sig);
                        if let Some(pa) = attr {
                            push_unique_attr(dirty_net_attrs, *sig, pa.clone());
                        }
                    }
                    return Ok(());
                }
                if let Some((_, existing)) = dirty_vars.iter_mut().find(|(s, _)| *s == *sig) {
                    existing.write_slice(*lo, *width, val);
                } else {
                    let mut cur = self
                        .state
                        .read_driven(sig.0 as usize)
                        .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
                    cur.write_slice(*lo, *width, val);
                    dirty_vars.push((*sig, cur));
                }
                Ok(())
            }
            LhsTarget::ArrayElem {
                array,
                indices,
                slice,
            } => {
                let var_attrs: &[PendingWriteAttr] = match attr {
                    Some(pa) => std::slice::from_ref(pa),
                    None => &[],
                };
                self.flush_dirty_vars(dirty_vars, var_attrs, sink)?;
                let decl =
                    self.design.array(*array).cloned().ok_or_else(|| {
                        SimError::Runtime(format!("invalid array id {}", array.0))
                    })?;
                let mut idx_vals: Option<Vec<i128>> = Some(Vec::with_capacity(indices.len()));
                for idx_expr in indices {
                    let v = self.eval_stmt_expr(pid, idx_expr, sink)?;
                    if let (Some(vec), Some(n)) = (&mut idx_vals, v.to_i128()) {
                        vec.push(n);
                    } else {
                        idx_vals = None;
                    }
                }
                let Some(fi) = idx_vals.and_then(|v| decl.flat_index(&v)) else {
                    // IEEE 1800-2023 §7.4.6: OOB or X/Z index write is silently ignored.
                    return Ok(());
                };
                let elem_val = if let Some((lo, w)) = *slice {
                    let Some(mut cur) = self.state.read_array_elem(array.0, fi) else {
                        return Ok(());
                    };
                    cur.write_slice(lo, w, val);
                    let mut coerced = cur.with_signed(decl.signed);
                    if !decl.four_state {
                        coerced = coerced.to_two_state();
                    }
                    coerced
                } else {
                    coerce_logic4(val, decl.elem_width, decl.signed, decl.four_state)
                };
                self.commit_array_write(*array, fi, &elem_val)
            }
            LhsTarget::Concat(parts) => {
                let mut widths = Vec::with_capacity(parts.len());
                for p in parts {
                    widths.push(lhs_width_with_design(
                        p,
                        Some(&self.design),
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
                    self.apply_blocking_lhs_inner(
                        pid,
                        part,
                        &slice,
                        attr,
                        dirty_nets,
                        dirty_net_attrs,
                        dirty_vars,
                        sink,
                    )?;
                }
                Ok(())
            }
        }
    }

    fn resolve_and_commit_net_attr(
        &mut self,
        sig: SignalId,
        attrs: &[PendingWriteAttr],
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let Some((width, signed, net_kind)) = self
            .design
            .signal(sig)
            .and_then(|s| s.net_kind.map(|nk| (s.width, s.signed, nk)))
        else {
            return Ok(());
        };
        let resolved = Logic4::resolve_tri_per_bit(
            width,
            self.net_drivers[sig.0 as usize].values(),
            net_kind,
            self.design.per_bit_net_kind(sig),
        )
        .with_signed(signed);
        self.commit_signal_write_attr(sig, &resolved, attrs, sink)
    }

    fn commit_signal_write_attr(
        &mut self,
        sig: SignalId,
        val: &Logic4,
        attrs: &[PendingWriteAttr],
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
        self.notify_signal_change_attr(sig, &prev, &next, attrs, sink)
    }

    fn commit_array_write(
        &mut self,
        array: ArrayId,
        flat_idx: usize,
        val: &Logic4,
    ) -> SimResult<()> {
        if self.design.array(array).is_none() {
            return Err(SimError::Runtime(format!("invalid array id {}", array.0)));
        }
        if self.state.write_array_elem(array.0, flat_idx, val) {
            self.notify_array_change(array);
        }
        Ok(())
    }

    fn notify_array_change(&mut self, array: ArrayId) {
        if let Some(df_procs) = self.array_fanout.get(array.0 as usize) {
            if !df_procs.is_empty() {
                let slot = self.wheel.entry(self.current_time).or_default();
                for &pid in df_procs {
                    slot.active_dataflow.insert(pid);
                }
            }
        }
        let to_wake: Vec<ProcessId> = self
            .array_waiters
            .get(array.0 as usize)
            .cloned()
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
    }

    fn notify_signal_change_attr(
        &mut self,
        sig: SignalId,
        prev: &Logic4,
        next: &Logic4,
        attrs: &[PendingWriteAttr],
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        if self.trace_enabled {
            sink.on_time(self.current_time)?;
            sink.on_change(sig, next)?;
            if sink.wants_attribution() {
                for pa in attrs {
                    let wa = WriteAttribution {
                        time: self.current_time,
                        delta: self.time_delta,
                        signal: sig,
                        process: pa.process,
                        stmt_id: pa.stmt_id,
                        loc: pa.loc,
                        branches: pa.branches.clone(),
                    };
                    sink.on_write_attribution(&wa);
                }
            }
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

    fn register_waiters(
        &mut self,
        pid: ProcessId,
        events: Vec<SensitivityItem>,
        waiting_arrays: Vec<ArrayId>,
    ) {
        self.clear_waiters(pid);
        for ev in &events {
            if let Some(bucket) = self.waiters.get_mut(ev.signal.0 as usize) {
                bucket.push((pid, ev.edge));
            }
        }
        for &arr in &waiting_arrays {
            if let Some(bucket) = self.array_waiters.get_mut(arr.0 as usize) {
                bucket.push(pid);
            }
        }
        self.procs[pid.0 as usize].waiting = events;
        self.procs[pid.0 as usize].waiting_arrays = waiting_arrays;
    }

    fn clear_waiters(&mut self, pid: ProcessId) {
        let old = std::mem::take(&mut self.procs[pid.0 as usize].waiting);
        for ev in old {
            if let Some(bucket) = self.waiters.get_mut(ev.signal.0 as usize) {
                bucket.retain(|&(p, _)| p != pid);
            }
        }
        let old_arrs = std::mem::take(&mut self.procs[pid.0 as usize].waiting_arrays);
        for arr in old_arrs {
            if let Some(bucket) = self.array_waiters.get_mut(arr.0 as usize) {
                bucket.retain(|&p| p != pid);
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn exec_readmem(
        &mut self,
        pid: ProcessId,
        hex: bool,
        path: &str,
        array: ArrayId,
        start: Option<&SimExpr>,
        finish: Option<&SimExpr>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let content = std::fs::read_to_string(path)?;
        let decl = self
            .design
            .array(array)
            .cloned()
            .ok_or_else(|| SimError::Runtime(format!("invalid array id {}", array.0)))?;
        let elem_count = decl.elem_count();
        if elem_count == 0 || decl.dims.is_empty() {
            return Ok(());
        }

        let lo = decl.dims[0].0.min(decl.dims[0].1);
        let hi = if decl.dims.len() == 1 {
            decl.dims[0].0.max(decl.dims[0].1)
        } else {
            lo + (elem_count as i128) - 1
        };

        let start_addr = if let Some(s) = start {
            let Some(v) = self.eval_stmt_expr(pid, s, sink)?.to_i128() else {
                return Ok(());
            };
            v
        } else {
            lo
        };
        let finish_addr = if let Some(f) = finish {
            let Some(v) = self.eval_stmt_expr(pid, f, sink)?.to_i128() else {
                return Ok(());
            };
            v
        } else {
            hi
        };

        let step: i128 = if start_addr <= finish_addr { 1 } else { -1 };
        let tokens = tokenize_readmem(&content, path)?;

        let mut cur_addr = start_addr;
        let mut any_changed = false;
        let mut indices = vec![0i128; decl.dims.len()];

        for tok in tokens {
            if let Some(addr_str) = tok.strip_prefix('@') {
                let clean: String = addr_str.chars().filter(|&c| c != '_').collect();
                let hex_digits = clean
                    .strip_prefix("0x")
                    .or_else(|| clean.strip_prefix("0X"))
                    .unwrap_or(&clean);
                if hex_digits.is_empty() {
                    return Err(SimError::Runtime(format!(
                        "empty @address directive in $readmem file '{path}'"
                    )));
                }
                let raw = u128::from_str_radix(hex_digits, 16).map_err(|_| {
                    SimError::Runtime(format!(
                        "invalid @address '{tok}' in $readmem file '{path}'"
                    ))
                })?;
                cur_addr = if (raw >> 64) == 0 && (raw >> 63) == 1 && lo < 0 {
                    i128::from(raw as u64 as i64)
                } else {
                    raw as i128
                };
                continue;
            }

            let val = parse_readmem_word(
                &tok,
                hex,
                decl.elem_width,
                decl.signed,
                decl.four_state,
                path,
            )?;
            let in_bounds = if step > 0 {
                cur_addr >= start_addr && cur_addr <= finish_addr
            } else {
                cur_addr <= start_addr && cur_addr >= finish_addr
            };

            if in_bounds {
                if decl.dims.len() == 1 {
                    indices[0] = cur_addr;
                    if let Some(fi) = decl.flat_index(&indices) {
                        any_changed |= self.state.write_array_elem(array.0, fi, &val);
                    }
                } else if let Some(rel_start) = cur_addr.checked_sub(lo) {
                    if rel_start >= 0 {
                        let mut rem = rel_start;
                        let mut valid = true;
                        for (dim_idx, &(left, right)) in decl.dims.iter().enumerate().rev() {
                            let d_lo = left.min(right);
                            let d_len = (left.abs_diff(right) as i128) + 1;
                            if d_len <= 0 {
                                valid = false;
                                break;
                            }
                            indices[dim_idx] = d_lo + (rem % d_len);
                            rem /= d_len;
                        }
                        if valid && rem == 0 {
                            if let Some(fi) = decl.flat_index(&indices) {
                                any_changed |= self.state.write_array_elem(array.0, fi, &val);
                            }
                        }
                    }
                }
            }

            cur_addr = cur_addr.saturating_add(step);
        }

        if any_changed {
            self.notify_array_change(array);
        }
        Ok(())
    }
}

fn tokenize_readmem(content: &str, path: &str) -> SimResult<Vec<String>> {
    let mut stripped = String::with_capacity(content.len());
    let mut chars = content.chars().peekable();
    while let Some(c) = chars.next() {
        if c == '/' {
            match chars.peek().copied() {
                Some('/') => {
                    chars.next();
                    for nc in chars.by_ref() {
                        if nc == '\n' {
                            stripped.push('\n');
                            break;
                        }
                    }
                    continue;
                }
                Some('*') => {
                    chars.next();
                    let mut closed = false;
                    while let Some(bc) = chars.next() {
                        if bc == '*' && chars.peek() == Some(&'/') {
                            chars.next();
                            closed = true;
                            break;
                        }
                    }
                    if !closed {
                        return Err(SimError::Runtime(format!(
                            "unclosed block comment in $readmem file '{path}'"
                        )));
                    }
                    stripped.push(' ');
                    continue;
                }
                _ => {}
            }
        }
        stripped.push(c);
    }
    Ok(stripped
        .split_ascii_whitespace()
        .map(str::to_string)
        .collect())
}

fn parse_readmem_word(
    tok: &str,
    hex: bool,
    width: u32,
    signed: bool,
    four_state: bool,
    path: &str,
) -> SimResult<Logic4> {
    let clean: String = tok.chars().filter(|&c| c != '_').collect();
    let Some(msb_char) = clean.chars().next() else {
        return Err(SimError::Runtime(format!(
            "empty data token '{tok}' in $readmem file '{path}'"
        )));
    };
    let msb_fill = match msb_char {
        'x' | 'X' => Bit4::X,
        'z' | 'Z' | '?' => Bit4::Z,
        _ => Bit4::Zero,
    };

    let mut out = Logic4::filled(width, signed, msb_fill);
    let mut bit_idx = 0u32;

    if hex {
        for ch in clean.chars().rev() {
            let bits = match ch {
                '0'..='9' | 'a'..='f' | 'A'..='F' => {
                    let nib = ch.to_digit(16).ok_or_else(|| {
                        SimError::Runtime(format!("invalid hex digit '{ch}' in '{path}'"))
                    })?;
                    [
                        if (nib & 1) != 0 {
                            Bit4::One
                        } else {
                            Bit4::Zero
                        },
                        if (nib & 2) != 0 {
                            Bit4::One
                        } else {
                            Bit4::Zero
                        },
                        if (nib & 4) != 0 {
                            Bit4::One
                        } else {
                            Bit4::Zero
                        },
                        if (nib & 8) != 0 {
                            Bit4::One
                        } else {
                            Bit4::Zero
                        },
                    ]
                }
                'x' | 'X' => [Bit4::X; 4],
                'z' | 'Z' | '?' => [Bit4::Z; 4],
                _ => {
                    return Err(SimError::Runtime(format!(
                        "invalid $readmemh token '{tok}' in '{path}'"
                    )));
                }
            };
            for b in bits {
                if bit_idx < width {
                    out.set_bit(bit_idx, b);
                }
                bit_idx = bit_idx.saturating_add(1);
            }
        }
    } else {
        for ch in clean.chars().rev() {
            let b = match ch {
                '0' => Bit4::Zero,
                '1' => Bit4::One,
                'x' | 'X' => Bit4::X,
                'z' | 'Z' | '?' => Bit4::Z,
                _ => {
                    return Err(SimError::Runtime(format!(
                        "invalid $readmemb token '{tok}' in '{path}'"
                    )));
                }
            };
            if bit_idx < width {
                out.set_bit(bit_idx, b);
            }
            bit_idx = bit_idx.saturating_add(1);
        }
    }

    if !four_state {
        out = out.to_two_state();
    }
    Ok(out)
}

fn edge_matches(edge: EdgeKind, prev: Bit4, next: Bit4) -> bool {
    match edge {
        EdgeKind::Any => true,
        EdgeKind::Posedge => Bit4::is_posedge(prev, next),
        EdgeKind::Negedge => Bit4::is_negedge(prev, next),
        EdgeKind::Edge => Bit4::is_posedge(prev, next) || Bit4::is_negedge(prev, next),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::backend::{build_backend, BackendKind, CpuScalarBackend, ExecutionConfig};
    use crate::ir::{
        ArrayDecl, CallArg, ProcessDecl, ScopeId, ScopeInfo, SignalDecl, SimBinaryOp,
        SubroutineDecl, SubroutineParam,
    };
    use crate::trace::MemoryTraceSink;
    use crate::value::NetKind;

    fn mk_design() -> SimDesign {
        SimDesign {
            top: "top".to_string(),
            scopes: vec![ScopeInfo {
                id: ScopeId(0),
                name: "top".to_string(),
                full_path: "top".to_string(),
                module: "top".to_string(),
                parent: None,
                children: Vec::new(),
                signals: Vec::new(),
            }],
            ..SimDesign::default()
        }
    }

    fn mk_sig(
        id: u32,
        name: &str,
        width: u32,
        signed: bool,
        four_state: bool,
        net_kind: Option<NetKind>,
        init: Logic4,
    ) -> SignalDecl {
        SignalDecl {
            id: SignalId(id),
            name: name.to_string(),
            full_path: format!("top.{name}"),
            scope: ScopeId(0),
            width,
            signed,
            four_state,
            is_net: net_kind.is_some(),
            net_kind,
            init,
        }
    }

    fn run_design(design: SimDesign, max_time: u64) -> SimResult<(Kernel, StopReason)> {
        let plan = PartitionPlan::build(&design);
        let mut kernel = Kernel::new(design, plan, Box::new(CpuScalarBackend), false);
        let mut sink = MemoryTraceSink::default();
        let reason = kernel.run_until(max_time, &mut sink)?;
        Ok((kernel, reason))
    }

    #[test]
    fn tri_nets_init_and_glitch_free_same_level_contention() -> SimResult<()> {
        let mut design = mk_design();
        // sig 0: tri0 (undriven -> 0)
        design.signals.push(mk_sig(
            0,
            "n_tri0",
            4,
            false,
            true,
            Some(NetKind::Tri0),
            Logic4::all_z(4, false),
        ));
        // sig 1: tri1 (undriven -> 1)
        design.signals.push(mk_sig(
            1,
            "n_tri1",
            4,
            false,
            true,
            Some(NetKind::Tri1),
            Logic4::all_z(4, false),
        ));
        // sig 2: wire const init = 1'b1
        design.signals.push(mk_sig(
            2,
            "n_const",
            1,
            false,
            true,
            Some(NetKind::Wire),
            Logic4::from_u64(1, false, 1),
        ));
        // sig 3: multi-driver wire `w` driven by p0=1 and p1=0 at level 0 -> resolves directly z -> x (NO posedge!)
        design.signals.push(mk_sig(
            3,
            "w",
            1,
            false,
            true,
            Some(NetKind::Wire),
            Logic4::all_z(1, false),
        ));
        // sig 4: posedge_seen counter
        design.signals.push(mk_sig(
            4,
            "posedge_seen",
            8,
            false,
            false,
            None,
            Logic4::zero(8, false),
        ));
        // sig 5: bus[7:0] wire driven by two Z-padded slice drivers + force/release check
        design.signals.push(mk_sig(
            5,
            "bus",
            8,
            false,
            true,
            Some(NetKind::Wire),
            Logic4::all_z(8, false),
        ));

        // p0 drives w = 1
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "p0".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(3)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::Signal(SignalId(3)),
                rhs: SimExpr::Const(Logic4::from_u64(1, false, 1)),
                nonblocking: false,
            },
        });
        // p1 drives w = 0
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "p1".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(3)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::Signal(SignalId(3)),
                rhs: SimExpr::Const(Logic4::from_u64(1, false, 0)),
                nonblocking: false,
            },
        });
        // p2 waits @(posedge w): z->x is posedge? Wait: IEEE Table 9-2 z->x is NOT posedge!
        // z->1 IS posedge! If p0 resolved before p1, z->1 would falsely fire @(posedge w)!
        design.processes.push(ProcessDecl {
            id: ProcessId(2),
            name: "watch_posedge".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Always,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: vec![SignalId(3)],
            writes: vec![SignalId(4)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: vec![SensitivityItem {
                    signal: SignalId(3),
                    edge: EdgeKind::Posedge,
                }],
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(4)),
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Signal(SignalId(4))),
                        rhs: Box::new(SimExpr::Const(Logic4::from_u64(8, false, 1))),
                    },
                    nonblocking: false,
                }),
            },
        });
        // p3 drives bus[3:0] = 4'hA, p4 drives bus[7:4] = 4'h5
        design.processes.push(ProcessDecl {
            id: ProcessId(3),
            name: "bus_lo".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(5)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(5),
                    lo: 0,
                    width: 4,
                },
                rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(4),
            name: "bus_hi".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(5)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(5),
                    lo: 4,
                    width: 4,
                },
                rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x5)),
                nonblocking: false,
            },
        });

        let (mut kernel, _) = run_design(design.clone(), 10)?;
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(0)
        );
        assert_eq!(
            kernel.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(0xF)
        );
        assert_eq!(
            kernel.read_signal(SignalId(2)).and_then(|v| v.to_u64()),
            Some(1)
        );
        assert_eq!(
            kernel.read_signal(SignalId(3)).map(|v| v.bit(0)),
            Some(Bit4::X)
        );
        assert_eq!(
            kernel.read_signal(SignalId(4)).and_then(|v| v.to_u64()),
            Some(0),
            "same-level contention must not emit phantom z->1->x posedge"
        );
        assert_eq!(
            kernel.read_signal(SignalId(5)).and_then(|v| v.to_u64()),
            Some(0x5A)
        );

        // Force & release bus keeps net_drivers intact.
        let mut sink = MemoryTraceSink::default();
        kernel.force_signal(SignalId(5), &Logic4::from_u64(8, false, 0xFF), &mut sink)?;
        assert_eq!(
            kernel.read_signal(SignalId(5)).and_then(|v| v.to_u64()),
            Some(0xFF)
        );
        kernel.release_signal(SignalId(5), &mut sink)?;
        assert_eq!(
            kernel.read_signal(SignalId(5)).and_then(|v| v.to_u64()),
            Some(0x5A)
        );

        // Parity check against CpuParallel when compiled with `--features parallel`.
        if cfg!(feature = "parallel") {
            let par_cfg = ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            };
            let par_plan = PartitionPlan::build(&design);
            let par_be = build_backend(&par_cfg)?;
            let mut par_kernel = Kernel::new(design, par_plan, par_be, false);
            par_kernel.run_until(10, &mut sink)?;
            for s in 0..=5 {
                assert_eq!(
                    par_kernel.read_signal(SignalId(s)),
                    kernel.read_signal(SignalId(s))
                );
            }
        }
        Ok(())
    }

    #[test]
    fn procedural_tasks_with_delays_static_vs_automatic_and_return() -> SimResult<()> {
        let mut design = mk_design();
        design.signals.push(mk_sig(
            0,
            "res_auto",
            32,
            false,
            true,
            None,
            Logic4::zero(32, false),
        ));
        design.signals.push(mk_sig(
            1,
            "res_stat",
            32,
            false,
            true,
            None,
            Logic4::zero(32, false),
        ));

        // Subroutine 0: automatic recursive task `sum_down(input int n, inout int acc)`:
        //   if (n == 0) return;
        //   #2 acc = acc + n;
        //   sum_down(n - 1, acc);
        let n_slot = LocalSlot(0);
        let acc_slot = LocalSlot(1);
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "sum_down".to_string(),
            is_task: true,
            is_automatic: true,
            params: vec![
                SubroutineParam {
                    slot: n_slot,
                    name: "n".to_string(),
                    dir: ParamDir::Input,
                    width: 32,
                    signed: false,
                    four_state: true,
                },
                SubroutineParam {
                    slot: acc_slot,
                    name: "acc".to_string(),
                    dir: ParamDir::Inout,
                    width: 32,
                    signed: false,
                    four_state: true,
                },
            ],
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            static_locals: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::If {
                    cond: SimExpr::Binary {
                        op: SimBinaryOp::Eq,
                        lhs: Box::new(SimExpr::Local(n_slot)),
                        rhs: Box::new(SimExpr::Const(Logic4::zero(32, false))),
                    },
                    then_branch: Box::new(Stmt::Return(None)),
                    else_branch: None,
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 2)),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::Local(acc_slot),
                        rhs: SimExpr::Binary {
                            op: SimBinaryOp::Add,
                            lhs: Box::new(SimExpr::Local(acc_slot)),
                            rhs: Box::new(SimExpr::Local(n_slot)),
                        },
                        nonblocking: false,
                    }),
                },
                Stmt::Call {
                    sub: SubroutineId(0),
                    args: vec![
                        CallArg {
                            expr: Some(SimExpr::Binary {
                                op: SimBinaryOp::Sub,
                                lhs: Box::new(SimExpr::Local(n_slot)),
                                rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, false, 1))),
                            }),
                            target: None,
                        },
                        CallArg {
                            expr: Some(SimExpr::Local(acc_slot)),
                            target: Some(LhsTarget::Local(acc_slot)),
                        },
                    ],
                },
            ]),
        });

        // Subroutine 1: static task `bump_static(output int out)`:
        //   static int c = 10;
        //   #1 c = c + 1;
        //   out = c;
        let out_slot = LocalSlot(0);
        let c_slot = LocalSlot(1);
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(1),
            name: "bump_static".to_string(),
            is_task: true,
            is_automatic: false,
            params: vec![SubroutineParam {
                slot: out_slot,
                name: "out".to_string(),
                dir: ParamDir::Output,
                width: 32,
                signed: false,
                four_state: true,
            }],
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            static_locals: vec![(c_slot, 32, false, true)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: c_slot,
                    width: 32,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(32, false, 10))),
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 1)),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::Local(c_slot),
                        rhs: SimExpr::Binary {
                            op: SimBinaryOp::Add,
                            lhs: Box::new(SimExpr::Local(c_slot)),
                            rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, false, 1))),
                        },
                        nonblocking: false,
                    }),
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(out_slot),
                    rhs: SimExpr::Local(c_slot),
                    nonblocking: false,
                },
            ]),
        });

        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "tb".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Call {
                    sub: SubroutineId(0),
                    args: vec![
                        CallArg {
                            expr: Some(SimExpr::Const(Logic4::from_u64(32, false, 4))),
                            target: None,
                        },
                        CallArg {
                            expr: Some(SimExpr::Signal(SignalId(0))),
                            target: Some(LhsTarget::Signal(SignalId(0))),
                        },
                    ],
                },
                Stmt::Call {
                    sub: SubroutineId(1),
                    args: vec![CallArg {
                        expr: None,
                        target: Some(LhsTarget::Signal(SignalId(1))),
                    }],
                },
                Stmt::Call {
                    sub: SubroutineId(1),
                    args: vec![CallArg {
                        expr: None,
                        target: Some(LhsTarget::Signal(SignalId(1))),
                    }],
                },
                Stmt::Finish,
            ]),
        });

        let (kernel, reason) = run_design(design, 100)?;
        assert_eq!(reason, StopReason::Finished);
        // sum_down(4): 4+3+2+1 = 10, taking 4 * 2 = 8 ticks; bump_static twice: 10->11->12 (+2 ticks = t=10).
        assert_eq!(kernel.current_time(), 10);
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(10)
        );
        assert_eq!(
            kernel.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(12)
        );
        Ok(())
    }

    #[test]
    fn nba_local_slice_and_array_elem_active_index_semantics() -> SimResult<()> {
        let mut design = mk_design();
        design.arrays.push(ArrayDecl {
            id: ArrayId(0),
            name: "mem".to_string(),
            full_path: "top.mem".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 3)],
            elem_width: 16,
            signed: true,
            four_state: true,
        });
        design
            .array_by_path
            .insert("top.mem".to_string(), ArrayId(0));
        design.signals.push(mk_sig(
            0,
            "df_obs",
            16,
            true,
            true,
            None,
            Logic4::zero(16, true),
        ));
        design.signals.push(mk_sig(
            1,
            "beh_obs",
            16,
            true,
            true,
            None,
            Logic4::zero(16, true),
        ));
        design.signals.push(mk_sig(
            2,
            "local_obs",
            16,
            false,
            true,
            None,
            Logic4::zero(16, false),
        ));

        let i_slot = LocalSlot(0);
        let st_slot = LocalSlot(1);
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "writer".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(2)],
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: st_slot,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::zero(16, false))),
                },
                Stmt::For {
                    init: Some(Box::new(Stmt::LocalDecl {
                        slot: i_slot,
                        width: 32,
                        signed: true,
                        four_state: false,
                        init: Some(SimExpr::Const(Logic4::zero(32, true))),
                    })),
                    cond: Some(SimExpr::Binary {
                        op: SimBinaryOp::Lt,
                        lhs: Box::new(SimExpr::Local(i_slot)),
                        rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, true, 4))),
                    }),
                    step: Some(Box::new(Stmt::Assign {
                        lhs: LhsTarget::Local(i_slot),
                        rhs: SimExpr::Binary {
                            op: SimBinaryOp::Add,
                            lhs: Box::new(SimExpr::Local(i_slot)),
                            rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, true, 1))),
                        },
                        nonblocking: false,
                    })),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::ArrayElem {
                            array: ArrayId(0),
                            indices: vec![SimExpr::Local(i_slot)],
                            slice: None,
                        },
                        rhs: SimExpr::Binary {
                            op: SimBinaryOp::Mul,
                            lhs: Box::new(SimExpr::Local(i_slot)),
                            rhs: Box::new(SimExpr::Const(Logic4::from_u64(16, true, 10))),
                        },
                        nonblocking: true,
                    }),
                },
                // Two NBA packed-struct/slice writes to mem[0] in the same time slot compose in NBA!
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                    body: Box::new(Stmt::Block(vec![
                        Stmt::Assign {
                            lhs: LhsTarget::ArrayElem {
                                array: ArrayId(0),
                                indices: vec![SimExpr::Const(Logic4::zero(32, false))],
                                slice: Some((0, 8)),
                            },
                            rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xAB)),
                            nonblocking: true,
                        },
                        Stmt::Assign {
                            lhs: LhsTarget::ArrayElem {
                                array: ArrayId(0),
                                indices: vec![SimExpr::Const(Logic4::zero(32, false))],
                                slice: Some((8, 8)),
                            },
                            rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xCD)),
                            nonblocking: true,
                        },
                        Stmt::Assign {
                            lhs: LhsTarget::LocalSlice {
                                slot: st_slot,
                                lo: 0,
                                width: 8,
                                four_state: true,
                            },
                            rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x34)),
                            nonblocking: false,
                        },
                        Stmt::Assign {
                            lhs: LhsTarget::LocalSlice {
                                slot: st_slot,
                                lo: 8,
                                width: 8,
                                four_state: true,
                            },
                            rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x12)),
                            nonblocking: true,
                        },
                        Stmt::Delay {
                            ticks: SimExpr::Const(Logic4::from_u64(32, false, 1)),
                            body: Box::new(Stmt::Block(vec![
                                Stmt::Assign {
                                    lhs: LhsTarget::Signal(SignalId(2)),
                                    rhs: SimExpr::Local(st_slot),
                                    nonblocking: false,
                                },
                                Stmt::Finish,
                            ])),
                        },
                    ])),
                },
            ]),
        });

        // Dataflow observer reading mem[2] via array_fanout
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "df_obs".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: vec![ArrayId(0)],
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::Signal(SignalId(0)),
                rhs: SimExpr::ArrayRead {
                    array: ArrayId(0),
                    indices: vec![SimExpr::Const(Logic4::from_u64(32, false, 2))],
                },
                nonblocking: false,
            },
        });

        // `always @*` behavioral observer reading mem[0] via array_waiters
        design.processes.push(ProcessDecl {
            id: ProcessId(2),
            name: "beh_obs".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Always,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(1)],
            array_reads: vec![ArrayId(0)],
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: Vec::new(),
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::ArrayRead {
                        array: ArrayId(0),
                        indices: vec![SimExpr::Const(Logic4::zero(32, false))],
                    },
                    nonblocking: false,
                }),
            },
        });

        let (kernel, reason) = run_design(design, 50)?;
        assert_eq!(reason, StopReason::Finished);
        assert_eq!(
            kernel
                .read_array_elem_by_path("top.mem", 0)
                .and_then(|v| v.to_u64()),
            Some(0xCDAB)
        );
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 1)
                .and_then(|v| v.to_i128()),
            Some(10)
        );
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 2)
                .and_then(|v| v.to_i128()),
            Some(20)
        );
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 3)
                .and_then(|v| v.to_i128()),
            Some(30)
        );
        assert!(kernel
            .read_array_elem(ArrayId(0), 0)
            .is_some_and(|v| v.is_signed()));
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_i128()),
            Some(20)
        );
        assert_eq!(
            kernel.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(0xCDAB)
        );
        assert_eq!(
            kernel.read_signal(SignalId(2)).and_then(|v| v.to_u64()),
            Some(0x1234)
        );
        Ok(())
    }

    #[test]
    fn readmem_hex_bin_comments_wildcards_bounds_and_descending() -> SimResult<()> {
        let dir = std::env::temp_dir();
        let pid = std::process::id();
        let hex_path = dir.join(format!("svrun_m3_test_{pid}.hex"));
        let bin_path = dir.join(format!("svrun_m3_test_{pid}.bin"));

        // Hex file with //, /* */, _, @addr, ?->Z, and MSB x/z extension
        std::fs::write(
            &hex_path,
            "// header comment\n\
             A_5 /* inline */ x5\n\
             @06 z_?\n",
        )?;
        // Bin file for descending [7:0] bounds with start > finish
        std::fs::write(
            &bin_path,
            "1010_0101\n\
             x1?0\n",
        )?;

        let mut design = mk_design();
        // array 0: [7:0] descending 1D array
        design.arrays.push(ArrayDecl {
            id: ArrayId(0),
            name: "rom".to_string(),
            full_path: "top.rom".to_string(),
            scope: ScopeId(0),
            dims: vec![(7, 0)],
            elem_width: 8,
            signed: false,
            four_state: true,
        });
        // array 1: [0:3] 1D array loaded via $readmemb descending start=3, finish=0
        design.arrays.push(ArrayDecl {
            id: ArrayId(1),
            name: "brom".to_string(),
            full_path: "top.brom".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 3)],
            elem_width: 8,
            signed: false,
            four_state: true,
        });

        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "loader".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0), ArrayId(1)],
            body: Stmt::Block(vec![
                Stmt::ReadMem {
                    hex: true,
                    path: hex_path.to_string_lossy().into_owned(),
                    array: ArrayId(0),
                    start: None,
                    finish: None,
                },
                Stmt::ReadMem {
                    hex: false,
                    path: bin_path.to_string_lossy().into_owned(),
                    array: ArrayId(1),
                    start: Some(SimExpr::Const(Logic4::from_u64(32, false, 3))),
                    finish: Some(SimExpr::Const(Logic4::from_u64(32, false, 0))),
                },
                Stmt::Finish,
            ]),
        });

        let res = run_design(design, 10);
        let _ = std::fs::remove_file(&hex_path);
        let _ = std::fs::remove_file(&bin_path);
        let (kernel, _) = res?;

        // `rom` has dims [(7, 0)]. 2-arg $readmemh loads lowest addr 0 -> highest addr 7:
        // rom[0] -> flat_idx 7 = 0xA5
        // rom[1] -> flat_idx 6 = xxxx_0101
        // rom[6] -> flat_idx 1 = zzzz_zzzz (from `z_?`)
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 7)
                .and_then(|v| v.to_u64()),
            Some(0xA5)
        );
        let rom1 = kernel
            .read_array_elem(ArrayId(0), 6)
            .ok_or_else(|| SimError::Runtime("missing".to_string()))?;
        assert_eq!(rom1.slice(0, 4).to_u64(), Some(0x5));
        for b in 4..8 {
            assert_eq!(rom1.bit(b), Bit4::X);
        }
        let rom6 = kernel
            .read_array_elem(ArrayId(0), 1)
            .ok_or_else(|| SimError::Runtime("missing".to_string()))?;
        for b in 0..8 {
            assert_eq!(rom6.bit(b), Bit4::Z);
        }

        // `brom` has start=3, finish=0 -> word 0 goes to brom[3], word 1 (`x1?0`) goes to brom[2]
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(1), 3)
                .and_then(|v| v.to_u64()),
            Some(0b1010_0101)
        );
        let b2 = kernel
            .read_array_elem(ArrayId(1), 2)
            .ok_or_else(|| SimError::Runtime("missing".to_string()))?;
        assert_eq!(b2.bit(0), Bit4::Zero);
        assert_eq!(b2.bit(1), Bit4::Z);
        assert_eq!(b2.bit(2), Bit4::One);
        for b in 3..8 {
            assert_eq!(b2.bit(b), Bit4::X);
        }

        // Missing file returns SimError::Io cleanly.
        let mut missing_design = mk_design();
        missing_design.arrays.push(ArrayDecl {
            id: ArrayId(0),
            name: "rom".to_string(),
            full_path: "top.rom".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 3)],
            elem_width: 8,
            signed: false,
            four_state: true,
        });
        missing_design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "bad_loader".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::ReadMem {
                hex: true,
                path: "/nonexistent/svrun_missing_readmem_file.hex".to_string(),
                array: ArrayId(0),
                start: None,
                finish: None,
            },
        });
        let Err(err) = run_design(missing_design, 10) else {
            return Err(SimError::Runtime(
                "expected SimError::Io for missing readmem file".to_string(),
            ));
        };
        assert!(matches!(err, SimError::Io(_)));
        Ok(())
    }

    #[test]
    fn kernel_snapshot_rolls_back_nets_arrays_waiters_and_static_locals() -> SimResult<()> {
        let mut design = mk_design();
        design.signals.push(mk_sig(
            0,
            "w",
            4,
            false,
            true,
            Some(NetKind::Tri0),
            Logic4::all_z(4, false),
        ));
        design.arrays.push(ArrayDecl {
            id: ArrayId(0),
            name: "mem".to_string(),
            full_path: "top.mem".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 1)],
            elem_width: 8,
            signed: false,
            four_state: true,
        });
        let s_slot = LocalSlot(0);
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "bump".to_string(),
            is_task: true,
            is_automatic: false,
            params: Vec::new(),
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            static_locals: vec![(s_slot, 8, false, true)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: s_slot,
                    width: 8,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(8, false, 1))),
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(s_slot),
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Local(s_slot)),
                        rhs: Box::new(SimExpr::Const(Logic4::from_u64(8, false, 1))),
                    },
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::ArrayElem {
                        array: ArrayId(0),
                        indices: vec![SimExpr::Const(Logic4::zero(32, false))],
                        slice: None,
                    },
                    rhs: SimExpr::Local(s_slot),
                    nonblocking: false,
                },
            ]),
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "p".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Block(vec![
                Stmt::Call {
                    sub: SubroutineId(0),
                    args: Vec::new(),
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                    body: Box::new(Stmt::Block(vec![
                        Stmt::Call {
                            sub: SubroutineId(0),
                            args: Vec::new(),
                        },
                        Stmt::Assign {
                            lhs: LhsTarget::Signal(SignalId(0)),
                            rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x9)),
                            nonblocking: false,
                        },
                    ])),
                },
            ]),
        });

        let plan = PartitionPlan::build(&design);
        let mut kernel = Kernel::new(design, plan, Box::new(CpuScalarBackend), false);
        let mut sink = MemoryTraceSink::default();
        let _ = kernel.run_until(2, &mut sink)?;
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 0)
                .and_then(|v| v.to_u64()),
            Some(2)
        );
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(0)
        );

        let snap = kernel.snapshot();
        let _ = kernel.run_until(10, &mut sink)?;
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 0)
                .and_then(|v| v.to_u64()),
            Some(3)
        );
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(9)
        );

        kernel.restore(&snap);
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 0)
                .and_then(|v| v.to_u64()),
            Some(2)
        );
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(0)
        );
        // Re-running after restore produces identical deterministic result (`static` local was rolled back to 2).
        let _ = kernel.run_until(10, &mut sink)?;
        assert_eq!(
            kernel
                .read_array_elem(ArrayId(0), 0)
                .and_then(|v| v.to_u64()),
            Some(3)
        );
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(9)
        );
        Ok(())
    }

    #[test]
    fn static_task_eval_stmt_expr_output_writeback_preserved() -> SimResult<()> {
        let mut design = mk_design();
        // sig 0: out_z, sig 1: out_slice
        design.signals.push(mk_sig(
            0,
            "out_z",
            16,
            false,
            true,
            None,
            Logic4::zero(16, false),
        ));
        design.signals.push(mk_sig(
            1,
            "out_slice",
            16,
            false,
            true,
            None,
            Logic4::zero(16, false),
        ));

        // Sub 0 (`helper`): function with output `o = 99`, inout `io = io + 1`, ref `r = 0xAB`.
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "helper".to_string(),
            is_task: false,
            is_automatic: true,
            params: vec![
                SubroutineParam {
                    slot: LocalSlot(0),
                    name: "o".to_string(),
                    dir: ParamDir::Output,
                    width: 16,
                    signed: false,
                    four_state: true,
                },
                SubroutineParam {
                    slot: LocalSlot(1),
                    name: "io".to_string(),
                    dir: ParamDir::Inout,
                    width: 16,
                    signed: false,
                    four_state: true,
                },
                SubroutineParam {
                    slot: LocalSlot(2),
                    name: "r".to_string(),
                    dir: ParamDir::Ref,
                    width: 8,
                    signed: false,
                    four_state: true,
                },
            ],
            ret_slot: None,
            ret_width: 16,
            ret_signed: false,
            ret_four_state: true,
            static_locals: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(16, false, 99)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(1)),
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Local(LocalSlot(1))),
                        rhs: Box::new(SimExpr::Const(Logic4::from_u64(16, false, 1))),
                    },
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(2)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xAB)),
                    nonblocking: false,
                },
                Stmt::Return(Some(SimExpr::Const(Logic4::from_u64(16, false, 7)))),
            ]),
        });

        // Sub 1 (`t_static`): static task with static locals `t_z` (10), `t_io` (20), `t_packed` (0x1234), `tmp`.
        let t_z = LocalSlot(10);
        let t_io = LocalSlot(11);
        let t_packed = LocalSlot(12);
        let t_tmp = LocalSlot(13);
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(1),
            name: "t_static".to_string(),
            is_task: true,
            is_automatic: false,
            params: Vec::new(),
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            static_locals: vec![
                (t_z, 16, false, true),
                (t_io, 16, false, true),
                (t_packed, 16, false, true),
                (t_tmp, 16, false, true),
            ],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: t_z,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(16, false, 10))),
                },
                Stmt::LocalDecl {
                    slot: t_io,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(16, false, 20))),
                },
                Stmt::LocalDecl {
                    slot: t_packed,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(16, false, 0x1234))),
                },
                // Invokes `helper` via `eval_stmt_expr` inside `Stmt::Assign`.
                Stmt::Assign {
                    lhs: LhsTarget::Local(t_tmp),
                    rhs: SimExpr::Call {
                        sub: SubroutineId(0),
                        args: vec![
                            CallArg {
                                expr: None,
                                target: Some(LhsTarget::Local(t_z)),
                            },
                            CallArg {
                                expr: Some(SimExpr::Local(t_io)),
                                target: Some(LhsTarget::Local(t_io)),
                            },
                            CallArg {
                                expr: Some(SimExpr::Slice {
                                    base: Box::new(SimExpr::Local(t_packed)),
                                    lo: 8,
                                    width: 8,
                                }),
                                target: Some(LhsTarget::LocalSlice {
                                    slot: t_packed,
                                    lo: 8,
                                    width: 8,
                                    four_state: true,
                                }),
                            },
                        ],
                    },
                    nonblocking: false,
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                    body: Box::new(Stmt::Block(vec![
                        Stmt::Display {
                            kind: DisplayKind::Display,
                            args: vec![
                                FormatArg::Literal("ret=%0d z=%0d io=%0d".to_string()),
                                FormatArg::Expr(SimExpr::Call {
                                    sub: SubroutineId(0),
                                    args: vec![
                                        CallArg {
                                            expr: None,
                                            target: Some(LhsTarget::Local(t_z)),
                                        },
                                        CallArg {
                                            expr: Some(SimExpr::Local(t_io)),
                                            target: Some(LhsTarget::Local(t_io)),
                                        },
                                        CallArg {
                                            expr: Some(SimExpr::Slice {
                                                base: Box::new(SimExpr::Local(t_packed)),
                                                lo: 8,
                                                width: 8,
                                            }),
                                            target: Some(LhsTarget::LocalSlice {
                                                slot: t_packed,
                                                lo: 8,
                                                width: 8,
                                                four_state: true,
                                            }),
                                        },
                                    ],
                                }),
                                FormatArg::Expr(SimExpr::Local(t_z)),
                                FormatArg::Expr(SimExpr::Local(t_io)),
                            ],
                        },
                        Stmt::Assign {
                            lhs: LhsTarget::Signal(SignalId(0)),
                            rhs: SimExpr::Local(t_z),
                            nonblocking: false,
                        },
                        Stmt::Assign {
                            lhs: LhsTarget::Signal(SignalId(1)),
                            rhs: SimExpr::Local(t_packed),
                            nonblocking: false,
                        },
                    ])),
                },
            ]),
        });

        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "p".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Call {
                sub: SubroutineId(1),
                args: Vec::new(),
            },
        });

        let (kernel, _) = run_design(design, 20)?;
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(99)
        );
        assert_eq!(
            kernel.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(0xAB34)
        );
        assert_eq!(kernel.stdout().trim(), "ret=7 z=99 io=22");
        Ok(())
    }

    #[test]
    fn behavioral_and_nba_multi_slice_net_drivers_and_concat_atomic() -> SimResult<()> {
        let mut design = mk_design();
        for (idx, name) in [
            (0, "bus_blk"),
            (1, "bus_cat"),
            (2, "bus_nba"),
            (3, "bus_cnba"),
            (4, "bus_tsk"),
            (5, "bus_cont"),
        ] {
            design.signals.push(mk_sig(
                idx,
                name,
                8,
                false,
                true,
                Some(NetKind::Wire),
                Logic4::all_z(8, false),
            ));
        }

        // Sub 0 (`drive_pair`): task with two 4-bit outputs targeting disjoint slices of `bus_tsk`.
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "drive_pair".to_string(),
            is_task: true,
            is_automatic: true,
            params: vec![
                SubroutineParam {
                    slot: LocalSlot(0),
                    name: "hi".to_string(),
                    dir: ParamDir::Output,
                    width: 4,
                    signed: false,
                    four_state: true,
                },
                SubroutineParam {
                    slot: LocalSlot(1),
                    name: "lo".to_string(),
                    dir: ParamDir::Output,
                    width: 4,
                    signed: false,
                    four_state: true,
                },
            ],
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            static_locals: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x5)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(1)),
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                    nonblocking: false,
                },
            ]),
        });

        // Proc 0: observer on `bus_cat` verifying atomic Concat transition (`8'h5A`, never `8'h5z`).
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "obs_cat".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Always,
            domain: ExecDomain::Behavioral,
            sensitivity: vec![SensitivityItem {
                signal: SignalId(1),
                edge: EdgeKind::Any,
            }],
            reads: vec![SignalId(1)],
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: vec![SensitivityItem {
                    signal: SignalId(1),
                    edge: EdgeKind::Any,
                }],
                body: Box::new(Stmt::Display {
                    kind: DisplayKind::Display,
                    args: vec![
                        FormatArg::Literal("cat=%02h".to_string()),
                        FormatArg::Expr(SimExpr::Signal(SignalId(1))),
                    ],
                }),
            },
        });

        // Proc 1: drives sequential blocking slices, Concat blocking, NBA slices, Concat NBA,
        //   multi-output task writeback, and lower/upper slices of `bus_cont`.
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "drv0".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![
                SignalId(0),
                SignalId(1),
                SignalId(2),
                SignalId(3),
                SignalId(4),
                SignalId(5),
            ],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(0),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(0),
                        lo: 4,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x5)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Concat(vec![
                        LhsTarget::SignalSlice {
                            sig: SignalId(1),
                            lo: 4,
                            width: 4,
                        },
                        LhsTarget::SignalSlice {
                            sig: SignalId(1),
                            lo: 0,
                            width: 4,
                        },
                    ]),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x5A)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(2),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                    nonblocking: true,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(2),
                        lo: 4,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x5)),
                    nonblocking: true,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Concat(vec![
                        LhsTarget::SignalSlice {
                            sig: SignalId(3),
                            lo: 4,
                            width: 4,
                        },
                        LhsTarget::SignalSlice {
                            sig: SignalId(3),
                            lo: 0,
                            width: 4,
                        },
                    ]),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x5A)),
                    nonblocking: true,
                },
                Stmt::Call {
                    sub: SubroutineId(0),
                    args: vec![
                        CallArg {
                            expr: None,
                            target: Some(LhsTarget::SignalSlice {
                                sig: SignalId(4),
                                lo: 4,
                                width: 4,
                            }),
                        },
                        CallArg {
                            expr: None,
                            target: Some(LhsTarget::SignalSlice {
                                sig: SignalId(4),
                                lo: 0,
                                width: 4,
                            }),
                        },
                    ],
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(5),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(5),
                        lo: 4,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x5)),
                    nonblocking: false,
                },
            ]),
        });

        // Proc 2: contends only on `bus_cont[3:0] = 4'hF` (leaves [7:4] at `Z` from Proc 2's view).
        design.processes.push(ProcessDecl {
            id: ProcessId(2),
            name: "drv1".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(5)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(5),
                    lo: 0,
                    width: 4,
                },
                rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xF)),
                nonblocking: false,
            },
        });

        let (scalar_k, _) = run_design(design.clone(), 10)?;
        for sig_idx in 0..5 {
            assert_eq!(
                scalar_k
                    .read_signal(SignalId(sig_idx))
                    .and_then(|v| v.to_u64()),
                Some(0x5A),
                "net signal {sig_idx} expected 0x5A"
            );
        }
        // `bus_cont`: Proc 0 drives `0101_1010`, Proc 1 drives `zzzz_1111` -> `0101_x1x1` (`5` on [7:4], `0101`/`x` on [3:0]).
        let cont_v = scalar_k
            .read_signal(SignalId(5))
            .ok_or_else(|| SimError::Runtime("missing bus_cont".to_string()))?;
        assert_eq!(cont_v.slice(4, 4).to_u64(), Some(0x5));
        assert_eq!(cont_v.bit(0), Bit4::X);
        assert_eq!(cont_v.bit(1), Bit4::One);
        assert_eq!(cont_v.bit(2), Bit4::X);
        assert_eq!(cont_v.bit(3), Bit4::One);
        assert_eq!(scalar_k.stdout().trim(), "cat=5a");

        if cfg!(feature = "parallel") {
            let plan = PartitionPlan::build(&design);
            let backend = build_backend(&ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                ..ExecutionConfig::default()
            })?;
            let mut par_k = Kernel::new(design, plan, backend, false);
            let mut sink = MemoryTraceSink::default();
            let _ = par_k.run_until(10, &mut sink)?;
            for sig_idx in 0..6 {
                assert_eq!(
                    par_k.read_signal(SignalId(sig_idx)),
                    scalar_k.read_signal(SignalId(sig_idx))
                );
            }
            assert_eq!(par_k.stdout(), scalar_k.stdout());
        }
        Ok(())
    }

    #[test]
    fn always_star_behavioral_wakes_on_transitive_array_read() -> SimResult<()> {
        let mut design = mk_design();
        design
            .signals
            .push(mk_sig(0, "y", 16, true, true, None, Logic4::zero(16, true)));
        design.arrays.push(ArrayDecl {
            id: ArrayId(0),
            name: "mem".to_string(),
            full_path: "top.mem".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 3)],
            elem_width: 16,
            signed: true,
            four_state: true,
        });
        // Sub 0 (`read_mem`): reads `mem[idx]`.
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "read_mem".to_string(),
            is_task: false,
            is_automatic: true,
            params: vec![SubroutineParam {
                slot: LocalSlot(0),
                name: "idx".to_string(),
                dir: ParamDir::Input,
                width: 32,
                signed: true,
                four_state: true,
            }],
            ret_slot: None,
            ret_width: 16,
            ret_signed: true,
            ret_four_state: true,
            static_locals: Vec::new(),
            body: Stmt::Return(Some(SimExpr::ArrayRead {
                array: ArrayId(0),
                indices: vec![SimExpr::Local(LocalSlot(0))],
            })),
        });

        // Proc 0: behavioral `always @*` (`events: []` + `$display` + `y = read_mem(0)`).
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "star_proc".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Always,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: vec![ArrayId(0)],
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: Vec::new(),
                body: Box::new(Stmt::Block(vec![
                    Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(0)),
                        rhs: SimExpr::Call {
                            sub: SubroutineId(0),
                            args: vec![CallArg {
                                expr: Some(SimExpr::Const(Logic4::zero(32, true))),
                                target: None,
                            }],
                        },
                        nonblocking: false,
                    },
                    Stmt::Display {
                        kind: DisplayKind::Display,
                        args: vec![
                            FormatArg::Literal("y=%0d".to_string()),
                            FormatArg::Expr(SimExpr::Signal(SignalId(0))),
                        ],
                    },
                ])),
            },
        });

        // Proc 1: writes `mem[0] = 10` at #0, then `mem[0] = -42` at #5.
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "writer".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::ArrayElem {
                        array: ArrayId(0),
                        indices: vec![SimExpr::Const(Logic4::zero(32, true))],
                        slice: None,
                    },
                    rhs: SimExpr::Const(Logic4::from_i64(16, true, 10)),
                    nonblocking: false,
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::ArrayElem {
                            array: ArrayId(0),
                            indices: vec![SimExpr::Const(Logic4::zero(32, true))],
                            slice: None,
                        },
                        rhs: SimExpr::Const(Logic4::from_i64(16, true, -42)),
                        nonblocking: false,
                    }),
                },
            ]),
        });

        let (kernel, _) = run_design(design, 20)?;
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_i128()),
            Some(-42)
        );
        assert!(
            kernel.stdout().contains("y=-42"),
            "stdout was: {}",
            kernel.stdout()
        );
        Ok(())
    }

    #[test]
    fn dataflow_signal_multi_write_self_read_converges_scalar_and_parallel() -> SimResult<()> {
        let mut design = mk_design();
        // sig 0: `a`, sig 1: `s` (8-bit, self-read & multi-written), sig 2: `y`
        design.signals.push(mk_sig(
            0,
            "a",
            4,
            false,
            true,
            None,
            Logic4::from_u64(4, false, 0x5),
        ));
        design.signals.push(mk_sig(
            1,
            "s",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));
        design.signals.push(mk_sig(
            2,
            "y",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));

        // Proc 0: Dataflow `always_comb` doing `s = 8'h00; s[3:0] = a; y = s;` with `s` in reads & writes.
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "comb_multi_sig".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: vec![SignalId(0), SignalId(1)],
            writes: vec![SignalId(1), SignalId(2)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Const(Logic4::zero(8, false)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(1),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Signal(SignalId(0)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(2)),
                    rhs: SimExpr::Signal(SignalId(1)),
                    nonblocking: false,
                },
            ]),
        });
        // Proc 1: Behavioral stimulus toggling `a = 4'h9` at #5.
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "stim".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Delay {
                ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x9)),
                    nonblocking: false,
                }),
            },
        });

        let (scalar_k, _) = run_design(design.clone(), 10)?;
        assert_eq!(
            scalar_k.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(0x09)
        );
        assert_eq!(
            scalar_k.read_signal(SignalId(2)).and_then(|v| v.to_u64()),
            Some(0x09)
        );

        if cfg!(feature = "parallel") {
            let plan = PartitionPlan::build(&design);
            let backend = build_backend(&ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            })?;
            let mut par_k = Kernel::new(design, plan, backend, false);
            let mut sink = MemoryTraceSink::default();
            let _ = par_k.run_until(10, &mut sink)?;
            assert_eq!(
                par_k.read_signal(SignalId(1)),
                scalar_k.read_signal(SignalId(1))
            );
            assert_eq!(
                par_k.read_signal(SignalId(2)),
                scalar_k.read_signal(SignalId(2))
            );
        }
        Ok(())
    }

    #[test]
    fn dataflow_array_multi_write_self_read_converges_scalar_and_parallel() -> SimResult<()> {
        let mut design = mk_design();
        // sig 0: `lo_byte` (8-bit), sig 1: `obs` (16-bit), arr 0: `mem[0:1]` (16-bit)
        design.signals.push(mk_sig(
            0,
            "lo_byte",
            8,
            false,
            true,
            None,
            Logic4::from_u64(8, false, 0x22),
        ));
        design.signals.push(mk_sig(
            1,
            "obs",
            16,
            false,
            true,
            None,
            Logic4::all_x(16, false),
        ));
        design.arrays.push(ArrayDecl {
            id: ArrayId(0),
            name: "mem".to_string(),
            full_path: "top.mem".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 1)],
            elem_width: 16,
            signed: false,
            four_state: true,
        });

        // Proc 0: Dataflow `always_comb` writing `mem[0] = 16'h1100; mem[0][7:0] = lo_byte; obs = mem[1];`
        // while `ArrayId(0)` is in both `array_reads` and `array_writes`.
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "comb_multi_arr".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: vec![SignalId(0)],
            writes: vec![SignalId(1)],
            array_reads: vec![ArrayId(0)],
            array_writes: vec![ArrayId(0)],
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::ArrayElem {
                        array: ArrayId(0),
                        indices: vec![SimExpr::Const(Logic4::zero(32, true))],
                        slice: None,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(16, false, 0x1100)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::ArrayElem {
                        array: ArrayId(0),
                        indices: vec![SimExpr::Const(Logic4::zero(32, true))],
                        slice: Some((0, 8)),
                    },
                    rhs: SimExpr::Signal(SignalId(0)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::ArrayRead {
                        array: ArrayId(0),
                        indices: vec![SimExpr::Const(Logic4::from_i64(32, true, 1))],
                    },
                    nonblocking: false,
                },
            ]),
        });
        // Proc 1: Behavioral stimulus writing `mem[1] = 16'hBEEF` and `lo_byte = 8'h77` at #5.
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "stim".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Delay {
                ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                body: Box::new(Stmt::Block(vec![
                    Stmt::Assign {
                        lhs: LhsTarget::ArrayElem {
                            array: ArrayId(0),
                            indices: vec![SimExpr::Const(Logic4::from_i64(32, true, 1))],
                            slice: None,
                        },
                        rhs: SimExpr::Const(Logic4::from_u64(16, false, 0xBEEF)),
                        nonblocking: false,
                    },
                    Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(0)),
                        rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x77)),
                        nonblocking: false,
                    },
                ])),
            },
        });

        let (scalar_k, _) = run_design(design.clone(), 10)?;
        assert_eq!(
            scalar_k
                .read_array_elem(ArrayId(0), 0)
                .and_then(|v| v.to_u64()),
            Some(0x1177)
        );
        assert_eq!(
            scalar_k.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(0xBEEF)
        );

        if cfg!(feature = "parallel") {
            let plan = PartitionPlan::build(&design);
            let backend = build_backend(&ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            })?;
            let mut par_k = Kernel::new(design, plan, backend, false);
            let mut sink = MemoryTraceSink::default();
            let _ = par_k.run_until(10, &mut sink)?;
            assert_eq!(
                par_k.read_array_elem(ArrayId(0), 0),
                scalar_k.read_array_elem(ArrayId(0), 0)
            );
            assert_eq!(
                par_k.read_signal(SignalId(1)),
                scalar_k.read_signal(SignalId(1))
            );
        }
        Ok(())
    }

    #[test]
    fn dataflow_multi_write_no_phantom_glitch_in_trace_or_waiter() -> SimResult<()> {
        let mut design = mk_design();
        // sig 0: `trig` (toggles 0 -> 1 at #5)
        // sig 1: `s` (initialized to 8'hA5, overwritten 8'h00 then s[7:0] = 8'hA5 in Dataflow)
        // sig 2: `wake_cnt` (incremented if `@(s)` ever wakes!)
        design.signals.push(mk_sig(
            0,
            "trig",
            1,
            false,
            true,
            None,
            Logic4::zero(1, false),
        ));
        design.signals.push(mk_sig(
            1,
            "s",
            8,
            false,
            true,
            None,
            Logic4::from_u64(8, false, 0xA5),
        ));
        design.signals.push(mk_sig(
            2,
            "wake_cnt",
            32,
            false,
            false,
            None,
            Logic4::zero(32, false),
        ));

        // Proc 0: Dataflow `always_comb` reading `trig`, doing `s = 8'h00; s[7:0] = 8'hA5;`.
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "comb_glitch_guard".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: vec![SignalId(0)],
            writes: vec![SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::If {
                cond: SimExpr::Binary {
                    op: SimBinaryOp::Eq,
                    lhs: Box::new(SimExpr::Signal(SignalId(0))),
                    rhs: Box::new(SimExpr::Const(Logic4::from_u64(1, false, 1))),
                },
                then_branch: Box::new(Stmt::Block(vec![
                    Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(1)),
                        rhs: SimExpr::Const(Logic4::zero(8, false)),
                        nonblocking: false,
                    },
                    Stmt::Assign {
                        lhs: LhsTarget::SignalSlice {
                            sig: SignalId(1),
                            lo: 0,
                            width: 8,
                        },
                        rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xA5)),
                        nonblocking: false,
                    },
                ])),
                else_branch: Some(Box::new(Stmt::Block(vec![
                    Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(1)),
                        rhs: SimExpr::Const(Logic4::zero(8, false)),
                        nonblocking: false,
                    },
                    Stmt::Assign {
                        lhs: LhsTarget::SignalSlice {
                            sig: SignalId(1),
                            lo: 0,
                            width: 8,
                        },
                        rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xA5)),
                        nonblocking: false,
                    },
                ]))),
            },
        });
        // Proc 1: Behavioral `@(s)` observer incrementing `wake_cnt`.
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "observer".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Always,
            domain: ExecDomain::Behavioral,
            sensitivity: vec![SensitivityItem {
                signal: SignalId(1),
                edge: EdgeKind::Any,
            }],
            reads: vec![SignalId(1), SignalId(2)],
            writes: vec![SignalId(2)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: vec![SensitivityItem {
                    signal: SignalId(1),
                    edge: EdgeKind::Any,
                }],
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(2)),
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Signal(SignalId(2))),
                        rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, false, 1))),
                    },
                    nonblocking: false,
                }),
            },
        });
        // Proc 2: Toggles `trig = 1` at #5.
        design.processes.push(ProcessDecl {
            id: ProcessId(2),
            name: "stim".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Delay {
                ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(1, false, 1)),
                    nonblocking: false,
                }),
            },
        });

        let plan = PartitionPlan::build(&design);
        let mut scalar_k = Kernel::new(design.clone(), plan, Box::new(CpuScalarBackend), true);
        let mut scalar_sink = MemoryTraceSink::default();
        let _ = scalar_k.run_until(10, &mut scalar_sink)?;

        assert_eq!(
            scalar_k.read_signal(SignalId(2)).and_then(|v| v.to_u64()),
            Some(0),
            "phantom glitch woke @(s)!"
        );
        let s_changes: Vec<_> = scalar_sink
            .events
            .iter()
            .filter(|ev| ev.signal == SignalId(1))
            .collect();
        // Only the time-0 `on_initial` entry for `s = 8'hA5`; zero transient `0x00 -> 0xA5` glitches!
        assert_eq!(
            s_changes.len(),
            1,
            "trace saw unexpected glitch on s: {s_changes:?}"
        );

        if cfg!(feature = "parallel") {
            let plan = PartitionPlan::build(&design);
            let backend = build_backend(&ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            })?;
            let mut par_k = Kernel::new(design, plan, backend, true);
            let mut par_sink = MemoryTraceSink::default();
            let _ = par_k.run_until(10, &mut par_sink)?;
            assert_eq!(
                par_k.read_signal(SignalId(2)),
                scalar_k.read_signal(SignalId(2))
            );
            assert_eq!(par_sink.events, scalar_sink.events);
        }
        Ok(())
    }

    #[test]
    fn strobe_reads_and_persists_static_subroutine_locals() -> SimResult<()> {
        let mut design = mk_design();
        // Sub 0 (`static int next_cnt()`): static local slot 0 initialized once to 10, returns ++slot0.
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "next_cnt".to_string(),
            is_task: false,
            is_automatic: false,
            params: Vec::new(),
            ret_slot: None,
            ret_width: 32,
            ret_signed: true,
            ret_four_state: false,
            static_locals: vec![(LocalSlot(0), 32, true, false)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: LocalSlot(0),
                    width: 32,
                    signed: true,
                    four_state: false,
                    init: Some(SimExpr::Const(Logic4::from_i64(32, true, 10))),
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(0)),
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Local(LocalSlot(0))),
                        rhs: Box::new(SimExpr::Const(Logic4::from_i64(32, true, 1))),
                    },
                    nonblocking: false,
                },
                Stmt::Return(Some(SimExpr::Local(LocalSlot(0)))),
            ]),
        });
        // Sub 1 (`static task strobe_task()`): static local slot 0 initialized once to 100;
        // calls `$strobe("task_s=%0d", slot0)` and then updates `slot0 = 200` before returning.
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(1),
            name: "strobe_task".to_string(),
            is_task: true,
            is_automatic: false,
            params: Vec::new(),
            ret_slot: None,
            ret_width: 32,
            ret_signed: true,
            ret_four_state: false,
            static_locals: vec![(LocalSlot(0), 32, true, false)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: LocalSlot(0),
                    width: 32,
                    signed: true,
                    four_state: false,
                    init: Some(SimExpr::Const(Logic4::from_i64(32, true, 100))),
                },
                Stmt::Display {
                    kind: DisplayKind::Strobe,
                    args: vec![
                        FormatArg::Literal("task_s=%0d".to_string()),
                        FormatArg::Expr(SimExpr::Local(LocalSlot(0))),
                    ],
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(0)),
                    rhs: SimExpr::Const(Logic4::from_i64(32, true, 200)),
                    nonblocking: false,
                },
            ]),
        });
        // sig 0: `res` (captures `next_cnt()` at #5 after time-0 `$strobe`)
        design.signals.push(mk_sig(
            0,
            "res",
            32,
            true,
            false,
            None,
            Logic4::zero(32, true),
        ));

        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "tb".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                // Active at t=0: `next_cnt()` -> 11
                Stmt::Display {
                    kind: DisplayKind::Display,
                    args: vec![
                        FormatArg::Literal("disp=%0d".to_string()),
                        FormatArg::Expr(SimExpr::Call {
                            sub: SubroutineId(0),
                            args: Vec::new(),
                        }),
                    ],
                },
                // Postponed at t=0: `next_cnt()` must see 11 and increment to 12 (not re-init to 10!)
                Stmt::Display {
                    kind: DisplayKind::Strobe,
                    args: vec![
                        FormatArg::Literal("strobe=%0d".to_string()),
                        FormatArg::Expr(SimExpr::Call {
                            sub: SubroutineId(0),
                            args: Vec::new(),
                        }),
                    ],
                },
                // Static task `$strobe` at t=0 must observe postponed static value 200
                Stmt::Call {
                    sub: SubroutineId(1),
                    args: Vec::new(),
                },
                // At t=5: `next_cnt()` must observe persisted 12 and return 13
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 5)),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(0)),
                        rhs: SimExpr::Call {
                            sub: SubroutineId(0),
                            args: Vec::new(),
                        },
                        nonblocking: false,
                    }),
                },
            ]),
        });

        let (kernel, _) = run_design(design, 10)?;
        assert_eq!(
            kernel.read_signal(SignalId(0)).and_then(|v| v.to_i128()),
            Some(13)
        );
        assert_eq!(kernel.stdout(), "disp=11\nstrobe=12\ntask_s=200\n");
        Ok(())
    }

    #[test]
    fn dataflow_disjoint_overlapping_and_array_slice_rmw_parity() -> SimResult<()> {
        let mut design = mk_design();
        // sig 0: 8-bit 4-state `disjoint` (driven by P0 [3:0] and P1 [7:4])
        design.signals.push(mk_sig(
            0,
            "disjoint",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));
        // sig 1: 8-bit 4-state `comb` (default-then-override in P2: comb = 8'h50; comb[3:0] = 4'hC)
        design.signals.push(mk_sig(
            1,
            "comb",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));
        // sig 2: 8-bit 4-state `overlap` (P3 writes [5:0] = 6'h15, P4 writes [7:2] = 6'b10_1101 -> 8'b1011_0101 = 0xB5)
        design.signals.push(mk_sig(
            2,
            "overlap",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));
        // sig 3: 8-bit 2-state `bits2` (P5 writes [3:0] = 4'b1x0z -> 4'b1000 -> 0x08)
        design.signals.push(mk_sig(
            3,
            "bits2",
            8,
            false,
            false,
            None,
            Logic4::zero(8, false),
        ));
        // arr 0: 2 elements of 16-bit signed (`logic signed [15:0] arr [0:1]`), initialized to 'x
        design.arrays.push(crate::ir::ArrayDecl {
            id: ArrayId(0),
            name: "arr".to_string(),
            full_path: "top.arr".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 1)],
            elem_width: 16,
            signed: true,
            four_state: true,
        });
        design
            .array_by_path
            .insert("top.arr".to_string(), ArrayId(0));

        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "df_lo".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(0),
                    lo: 0,
                    width: 4,
                },
                rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "df_hi".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(0),
                    lo: 4,
                    width: 4,
                },
                rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x3)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(2),
            name: "df_comb".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x50)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(1),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xC)),
                    nonblocking: false,
                },
            ]),
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(3),
            name: "df_ov0".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(2)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(2),
                    lo: 0,
                    width: 6,
                },
                rhs: SimExpr::Const(Logic4::from_u64(6, false, 0x15)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(4),
            name: "df_ov1".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(2)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(2),
                    lo: 2,
                    width: 6,
                },
                rhs: SimExpr::Const(Logic4::from_u64(6, false, 0b10_1101)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(5),
            name: "df_bit2".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(3)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(3),
                    lo: 0,
                    width: 4,
                },
                rhs: SimExpr::Const(
                    Logic4::parse_sv_literal("4'b1x0z")
                        .ok_or_else(|| SimError::Runtime("bad literal".to_string()))?,
                ),
                nonblocking: false,
            },
        });
        // P6 writes full arr[0] = -5 (16'hFFFB), P7 writes disjoint slice arr[0][7:0] = 8'hFE -> -2 (16'hFFFE)
        // P8 writes arr[1][15:8] = 8'hA5, P9 writes arr[1][7:0] = 8'h3C -> 16'hA53C
        design.processes.push(ProcessDecl {
            id: ProcessId(6),
            name: "df_arr0_full".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Assign {
                lhs: LhsTarget::ArrayElem {
                    array: ArrayId(0),
                    indices: vec![SimExpr::Const(Logic4::zero(32, false))],
                    slice: None,
                },
                rhs: SimExpr::Const(Logic4::from_i64(16, true, -5)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(7),
            name: "df_arr0_lo".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Assign {
                lhs: LhsTarget::ArrayElem {
                    array: ArrayId(0),
                    indices: vec![SimExpr::Const(Logic4::zero(32, false))],
                    slice: Some((0, 8)),
                },
                rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xFE)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(8),
            name: "df_arr1_hi".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Assign {
                lhs: LhsTarget::ArrayElem {
                    array: ArrayId(0),
                    indices: vec![SimExpr::Const(Logic4::from_u64(32, false, 1))],
                    slice: Some((8, 8)),
                },
                rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xA5)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(9),
            name: "df_arr1_lo".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0)],
            body: Stmt::Assign {
                lhs: LhsTarget::ArrayElem {
                    array: ArrayId(0),
                    indices: vec![SimExpr::Const(Logic4::from_u64(32, false, 1))],
                    slice: Some((0, 8)),
                },
                rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x3C)),
                nonblocking: false,
            },
        });

        let plan = PartitionPlan::build(&design);
        let mut scalar_k = Kernel::new(design.clone(), plan, Box::new(CpuScalarBackend), true);
        let mut scalar_sink = MemoryTraceSink::default();
        let _ = scalar_k.run_until(5, &mut scalar_sink)?;

        assert_eq!(
            scalar_k.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(0x3A)
        );
        assert_eq!(
            scalar_k.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(0x5C)
        );
        assert_eq!(
            scalar_k.read_signal(SignalId(2)).and_then(|v| v.to_u64()),
            Some(0xB5)
        );
        assert_eq!(
            scalar_k.read_signal(SignalId(3)).and_then(|v| v.to_u64()),
            Some(0x08)
        );
        assert_eq!(
            scalar_k
                .read_array_elem(ArrayId(0), 0)
                .and_then(|v| v.to_i128()),
            Some(-2)
        );
        assert!(scalar_k
            .read_array_elem(ArrayId(0), 0)
            .is_some_and(|v| v.is_signed()));
        assert_eq!(
            scalar_k
                .read_array_elem(ArrayId(0), 1)
                .map(|v| (v.val_words()[0] & 0xFFFF, v.xz_words()[0] & 0xFFFF)),
            Some((0xA53C, 0))
        );

        if cfg!(feature = "parallel") {
            let plan = PartitionPlan::build(&design);
            let backend = build_backend(&ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            })?;
            let mut par_k = Kernel::new(design, plan, backend, true);
            let mut par_sink = MemoryTraceSink::default();
            let _ = par_k.run_until(5, &mut par_sink)?;
            for id in 0..4 {
                assert_eq!(
                    par_k.read_signal(SignalId(id)),
                    scalar_k.read_signal(SignalId(id))
                );
            }
            for idx in 0..2 {
                assert_eq!(
                    par_k.read_array_elem(ArrayId(0), idx),
                    scalar_k.read_array_elem(ArrayId(0), idx)
                );
            }
            assert_eq!(par_sink.events, scalar_sink.events);
        }
        Ok(())
    }
}
