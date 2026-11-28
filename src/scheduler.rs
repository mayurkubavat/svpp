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
use std::sync::Arc;

use crate::backend::{
    case_matches, eval_expr_with_effects_in_sub_attr, format_display_with_effects_in_sub_attr,
    format_strobe_with_design, lhs_width_with_design, ExecutionBackend, ExprSideEffects,
};
use crate::error::{SimError, SimResult};
use crate::ir::{
    ArrayId, BranchKind, BuiltinMethodOp, CallArg, CaseKind, ClassId, ClockingId, ClockingSkew,
    DisplayKind, DpiExportDecl, DpiImportDecl, DpiImportId, DpiType, DynWaitItem, EdgeKind,
    ExecDomain, ForkKind, FormatArg, HvlType, HvlVarId, LhsTarget, LocalSlot, ParamDir, ProcessId,
    ProcessKind, ScopeId, SensitivityItem, SignalId, SimBinaryOp, SimDesign, SimExpr, SimUnaryOp,
    SourceLoc, Stmt, StmtId, SubroutineId,
};
use crate::partition::PartitionPlan;
use crate::trace::{BranchDecision, TraceSink, WriteAttribution};
use crate::value::{AssocKey, Bit4, Logic4, SimValue, StagedBranch, StagedLoc, StateBuffer};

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
        sub: Option<SubroutineId>,
        call_id: Option<u64>,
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
    hvl_locals: BTreeMap<LocalSlot, SimValue>,
    local_cells: BTreeMap<LocalSlot, u32>,
    current_this: Option<u32>,
    caller_sub: Option<SubroutineId>,
}

#[derive(Clone, Debug, Default)]
struct TimeSlot {
    active_procs: VecDeque<ProcessId>,
    active_dataflow: BTreeSet<ProcessId>,
    inactive_procs: VecDeque<ProcessId>,
    nba_updates: Vec<NbaUpdate>,
    nba_events: Vec<u32>,
    delayed_clocking_drives: Vec<(SignalId, Logic4)>,
    strobes: Vec<StrobeItem>,
}

impl TimeSlot {
    fn is_empty(&self) -> bool {
        self.active_procs.is_empty()
            && self.active_dataflow.is_empty()
            && self.inactive_procs.is_empty()
            && self.nba_updates.is_empty()
            && self.nba_events.is_empty()
            && self.delayed_clocking_drives.is_empty()
            && self.strobes.is_empty()
    }
}

/// Heap-allocated dynamic HVL object stored inside [`HvlHeap`] (zero globals, snapshot-safe).
#[derive(Clone, Debug)]
enum HeapObject {
    Class {
        class_id: ClassId,
        fields: Vec<SimValue>,
    },
    Semaphore {
        keys: i64,
        waiters: VecDeque<(ProcessId, i64)>,
    },
    Mailbox {
        bound: usize,
        items: VecDeque<SimValue>,
        put_waiters: VecDeque<(ProcessId, SimValue)>,
        get_waiters: VecDeque<(ProcessId, bool)>,
    },
}

#[derive(Clone, Debug, Default)]
struct EventState {
    last_triggered: Option<u64>,
    edge_waiters: Vec<ProcessId>,
    triggered_waiters: Vec<ProcessId>,
}

#[derive(Clone, Debug)]
struct ForkGroupState {
    parent: ProcessId,
    kind: ForkKind,
    remaining: usize,
    parent_resumed: bool,
}

#[derive(Clone, Debug, Default)]
struct HvlHeap {
    vars: Vec<SimValue>,
    static_props: BTreeMap<(ClassId, u32), SimValue>,
    objects: Vec<HeapObject>,
    events: Vec<EventState>,
    cells: Vec<SimValue>,
    fork_groups: BTreeMap<u64, ForkGroupState>,
    next_fork_group: u64,
    clocking_preponed: Vec<BTreeMap<String, Logic4>>,
    clocking_sampled: Vec<BTreeMap<String, Logic4>>,
    clocking_history: Vec<BTreeMap<String, VecDeque<(u64, Logic4)>>>,
    clocking_waiters: Vec<Vec<ProcessId>>,
}

impl HvlHeap {
    fn alloc_event(&mut self) -> u32 {
        let id = self.events.len() as u32;
        self.events.push(EventState::default());
        id
    }

    fn alloc_object(&mut self, obj: HeapObject) -> u32 {
        self.objects.push(obj);
        self.objects.len() as u32 // 1-based handle
    }

    fn get_object(&self, handle: u32) -> Option<&HeapObject> {
        handle
            .checked_sub(1)
            .and_then(|idx| self.objects.get(idx as usize))
    }

    fn get_object_mut(&mut self, handle: u32) -> Option<&mut HeapObject> {
        handle
            .checked_sub(1)
            .and_then(|idx| self.objects.get_mut(idx as usize))
    }

    fn alloc_cell(&mut self, val: SimValue) -> u32 {
        let id = self.cells.len() as u32;
        self.cells.push(val);
        id
    }
}

/// Continuation stack frame allowing arbitrary suspension on `#delay` and `@(event)`.
#[derive(Clone, Debug)]
#[allow(clippy::large_enum_variant)]
enum Frame {
    /// Execute `stmts[idx..]` sequentially.
    Seq { stmts: Vec<Stmt>, idx: usize },
    /// Execute `body` `remaining` more times.
    Repeat { remaining: usize, body: Stmt },
    /// Re-check `cond` before running `body` again.
    While { cond: SimExpr, body: Stmt },
    /// `do body while (cond);` continuation.
    DoWhile { body: Stmt, cond: SimExpr },
    /// `for` loop continuation: run `step` (if `run_step`), then test `cond`, then run `body`.
    For {
        cond: Option<SimExpr>,
        step: Option<Stmt>,
        body: Stmt,
        run_step: bool,
    },
    /// `foreach` loop continuation over pre-snapshotted indices/keys.
    Foreach {
        iter_slot: LocalSlot,
        shared_cell: bool,
        items: Vec<SimValue>,
        idx: usize,
        body: Stmt,
    },
    /// Re-check level-sensitive `wait (cond) body` upon wakeup.
    WaitCond { cond: SimExpr, body: Stmt },
    /// Clocking cycle delay `##N body` continuation.
    CycleDelay {
        clocking: ClockingId,
        remaining: usize,
        body: Stmt,
    },
    /// Receive delivered mailbox item into `target` upon waking from `mbx.get`/`mbx.peek`.
    MailboxRecv { target: LhsTarget },
    /// Restart an `always` / `always_ff` / `always_comb` / `always_latch` process body.
    AlwaysLoop { body: Stmt },
    /// Restore caller local frame and apply `output`/`inout`/`ref` writebacks upon subroutine exit.
    CallReturn {
        sub: SubroutineId,
        caller_locals: BTreeMap<LocalSlot, Logic4>,
        caller_hvl_locals: BTreeMap<LocalSlot, SimValue>,
        caller_local_cells: BTreeMap<LocalSlot, u32>,
        caller_this: Option<u32>,
        caller_sub: Option<SubroutineId>,
        caller_call_id: Option<u64>,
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
    /// Resume `case` arm pattern matching after a mid-evaluation `$stop` / watchpoint pause.
    CaseMatch {
        kind: CaseKind,
        disc: Logic4,
        arms: Vec<(Vec<SimExpr>, Stmt)>,
        arm_idx: usize,
        pat_idx: usize,
        default: Option<Box<Stmt>>,
    },
    /// Resume `Stmt::Call` argument evaluation after a mid-argument `$stop` / watchpoint pause.
    CallEvalArgs {
        sub: SubroutineId,
        receiver_this: Option<u32>,
        args: Vec<CallArg>,
        in_vals: Vec<Option<SimValue>>,
        next_arg: usize,
    },
}

#[derive(Clone, Debug)]
struct ProcRuntime {
    domain: ExecDomain,
    stack: Vec<Frame>,
    locals: BTreeMap<LocalSlot, Logic4>,
    hvl_locals: BTreeMap<LocalSlot, SimValue>,
    local_cells: BTreeMap<LocalSlot, u32>,
    current_this: Option<u32>,
    waiting: Vec<SensitivityItem>,
    waiting_arrays: Vec<ArrayId>,
    waiting_events: Vec<(u32, bool)>,
    waiting_clockings: Vec<ClockingId>,
    waiting_sem: Option<u32>,
    waiting_mbx: Option<u32>,
    waiting_wait_fork: bool,
    mailbox_delivered: Option<SimValue>,
    parent_pid: Option<ProcessId>,
    fork_group: Option<u64>,
    active_children: Vec<ProcessId>,
    current_sub: Option<SubroutineId>,
    active_call_id: Option<u64>,
    next_call_id: u64,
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

    /// Called during [`Kernel::initialize`] after time-0 trace headers and process queuing.
    ///
    /// Implementations may append external initial signal updates into `writes` and optionally
    /// return a future wakeup timestamp (`>= 0`) to schedule onto the event wheel.
    fn on_initialize_with_state(
        &mut self,
        _design: &SimDesign,
        _state: &StateBuffer,
        _writes: &mut Vec<(SignalId, Logic4)>,
    ) -> Option<u64> {
        None
    }

    /// Called at the end of every delta iteration with read-only access to the live [`StateBuffer`].
    ///
    /// Implementations may append external signal updates into `writes` (committed at the
    /// current timestamp, waking `dataflow_fanout` and `waiters`) and optionally return a
    /// pending wakeup timestamp (`>= time`; returning `Some(time)` forces another delta cycle
    /// at the current timestamp).
    fn on_delta_end_with_state(
        &mut self,
        _time: u64,
        _delta: u64,
        _state: &StateBuffer,
        _writes: &mut Vec<(SignalId, Logic4)>,
    ) -> Option<u64> {
        None
    }

    /// Called in the Postponed region after all deltas at `time` have converged, with read-only
    /// access to the live [`StateBuffer`]. Return `true` to request an interactive stop.
    fn on_postponed_with_state(&mut self, _time: u64, _state: &StateBuffer) -> bool {
        false
    }

    /// Queries the earliest pending external event timestamp at or after `current_time`, if any.
    fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
        None
    }
}

/// Safe Rust representation of an IEEE 1800-2023 §35 DPI-C argument or return value.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DpiValue {
    /// `void` return value.
    Void,
    /// Scalar 2-state `bit` (`svBit`).
    Bit(bool),
    /// Scalar 4-state `logic` (`svLogic`).
    Logic(Bit4),
    /// Signed 8-bit `byte`.
    Byte(i8),
    /// Unsigned 8-bit `byte unsigned`.
    UByte(u8),
    /// Signed 16-bit `shortint`.
    ShortInt(i16),
    /// Unsigned 16-bit `shortint unsigned`.
    UShortInt(u16),
    /// Signed 32-bit `int`.
    Int(i32),
    /// Unsigned 32-bit `int unsigned`.
    UInt(u32),
    /// Signed 64-bit `longint`.
    LongInt(i64),
    /// Unsigned 64-bit `longint unsigned`.
    ULongInt(u64),
    /// IEEE 754 `real` (`double`), stored as `f64::to_bits()`.
    Real(u64),
    /// IEEE 754 `shortreal` (`float`), stored as `f32::to_bits()`.
    ShortReal(u32),
    /// Null-terminated UTF-8 / ASCII `string`.
    String(String),
    /// Opaque C pointer (`chandle`, `0` == `null`).
    Chandle(u64),
    /// Packed 2-state bit vector (`bit [N:0]`).
    BitVec(Logic4),
    /// Packed 4-state logic vector (`logic [N:0]`).
    LogicVec(Logic4),
}

impl DpiValue {
    /// Constructs a [`DpiValue::Real`] from an `f64`.
    #[must_use]
    pub const fn from_f64(value: f64) -> Self {
        Self::Real(value.to_bits())
    }

    /// Extracts an `f64` from [`DpiValue::Real`] or [`DpiValue::ShortReal`].
    #[must_use]
    pub const fn as_f64(&self) -> Option<f64> {
        match *self {
            Self::Real(bits) => Some(f64::from_bits(bits)),
            Self::ShortReal(bits) => Some(f32::from_bits(bits) as f64),
            _ => None,
        }
    }

    /// Constructs a [`DpiValue::ShortReal`] from an `f32`.
    #[must_use]
    pub const fn from_f32(value: f32) -> Self {
        Self::ShortReal(value.to_bits())
    }

    /// Default zero / `x` / `null` placeholder matching `ty` (used for `output` parameters).
    #[must_use]
    pub fn default_for(ty: &DpiType) -> Self {
        match *ty {
            DpiType::Void => Self::Void,
            DpiType::Byte { signed: true } => Self::Byte(0),
            DpiType::Byte { signed: false } => Self::UByte(0),
            DpiType::ShortInt { signed: true } => Self::ShortInt(0),
            DpiType::ShortInt { signed: false } => Self::UShortInt(0),
            DpiType::Int { signed: true } => Self::Int(0),
            DpiType::Int { signed: false } => Self::UInt(0),
            DpiType::LongInt { signed: true } => Self::LongInt(0),
            DpiType::LongInt { signed: false } => Self::ULongInt(0),
            DpiType::Real => Self::Real(0.0f64.to_bits()),
            DpiType::ShortReal => Self::ShortReal(0.0f32.to_bits()),
            DpiType::String => Self::String(String::new()),
            DpiType::Chandle => Self::Chandle(0),
            DpiType::BitScalar => Self::Bit(false),
            DpiType::LogicScalar => Self::Logic(Bit4::X),
            DpiType::BitVec { width, signed } => Self::BitVec(Logic4::zero(width, signed)),
            DpiType::LogicVec { width, signed } => Self::LogicVec(Logic4::all_x(width, signed)),
        }
    }

    /// Converts a [`SimValue`] into a canonical [`DpiValue`] matching `ty`.
    #[must_use]
    pub fn from_sim_value(val: &SimValue, ty: &DpiType) -> Self {
        match *ty {
            DpiType::Void => Self::Void,
            DpiType::Byte { signed: true } => {
                Self::Byte(val.to_logic().to_two_state().to_u64().unwrap_or(0) as i8)
            }
            DpiType::Byte { signed: false } => {
                Self::UByte(val.to_logic().to_two_state().to_u64().unwrap_or(0) as u8)
            }
            DpiType::ShortInt { signed: true } => {
                Self::ShortInt(val.to_logic().to_two_state().to_u64().unwrap_or(0) as i16)
            }
            DpiType::ShortInt { signed: false } => {
                Self::UShortInt(val.to_logic().to_two_state().to_u64().unwrap_or(0) as u16)
            }
            DpiType::Int { signed: true } => {
                Self::Int(val.to_logic().to_two_state().to_u64().unwrap_or(0) as i32)
            }
            DpiType::Int { signed: false } => {
                Self::UInt(val.to_logic().to_two_state().to_u64().unwrap_or(0) as u32)
            }
            DpiType::LongInt { signed: true } => {
                Self::LongInt(val.to_logic().to_two_state().to_u64().unwrap_or(0) as i64)
            }
            DpiType::LongInt { signed: false } => {
                Self::ULongInt(val.to_logic().to_two_state().to_u64().unwrap_or(0))
            }
            DpiType::Real => Self::Real(val.as_f64().to_bits()),
            DpiType::ShortReal => Self::ShortReal((val.as_f64() as f32).to_bits()),
            DpiType::String => Self::String(val.to_sv_string()),
            DpiType::Chandle => match *val {
                SimValue::Chandle(p) => Self::Chandle(p),
                SimValue::Handle(None) | SimValue::Vif(None) | SimValue::Event(None) => {
                    Self::Chandle(0)
                }
                _ => Self::Chandle(val.to_logic().to_two_state().to_u64().unwrap_or(0)),
            },
            DpiType::BitScalar => Self::Bit(val.to_logic().bit(0) == Bit4::One),
            DpiType::LogicScalar => Self::Logic(val.to_logic().bit(0)),
            DpiType::BitVec { width, signed } => {
                let l = val.to_logic();
                Self::BitVec(
                    l.resize(width, l.is_signed())
                        .with_signed(signed)
                        .to_two_state(),
                )
            }
            DpiType::LogicVec { width, signed } => {
                let l = val.to_logic();
                Self::LogicVec(l.resize(width, l.is_signed()).with_signed(signed))
            }
        }
    }

    /// Converts `self` back into a [`SimValue`] matching `ty`.
    #[must_use]
    pub fn to_sim_value(&self, ty: &DpiType) -> SimValue {
        match (self, *ty) {
            (Self::Void, _) | (_, DpiType::Void) => SimValue::Logic(Logic4::zero(1, false)),
            (Self::Bit(b), _) => SimValue::Logic(Logic4::from_bool(*b)),
            (Self::Logic(b), _) => SimValue::Logic(Logic4::filled(1, false, *b)),
            (Self::Byte(v), _) => SimValue::Logic(Logic4::from_i64(8, true, i64::from(*v))),
            (Self::UByte(v), _) => SimValue::Logic(Logic4::from_u64(8, false, u64::from(*v))),
            (Self::ShortInt(v), _) => SimValue::Logic(Logic4::from_i64(16, true, i64::from(*v))),
            (Self::UShortInt(v), _) => SimValue::Logic(Logic4::from_u64(16, false, u64::from(*v))),
            (Self::Int(v), _) => SimValue::Logic(Logic4::from_i64(32, true, i64::from(*v))),
            (Self::UInt(v), _) => SimValue::Logic(Logic4::from_u64(32, false, u64::from(*v))),
            (Self::LongInt(v), _) => SimValue::Logic(Logic4::from_i64(64, true, *v)),
            (Self::ULongInt(v), _) => SimValue::Logic(Logic4::from_u64(64, false, *v)),
            (Self::Real(bits), _) => SimValue::Real(*bits),
            (Self::ShortReal(bits), _) => SimValue::from_f64(f64::from(f32::from_bits(*bits))),
            (Self::String(s), _) => SimValue::Str(s.clone()),
            (Self::Chandle(p), _) => SimValue::Chandle(*p),
            (Self::BitVec(l), DpiType::BitVec { width, signed }) => SimValue::Logic(
                l.resize(width, l.is_signed())
                    .with_signed(signed)
                    .to_two_state(),
            ),
            (Self::LogicVec(l), DpiType::LogicVec { width, signed }) => {
                SimValue::Logic(l.resize(width, l.is_signed()).with_signed(signed))
            }
            (Self::BitVec(l) | Self::LogicVec(l), _) => SimValue::Logic(l.clone()),
        }
    }
}

/// Active simulation context passed to [`DpiDispatcher::call_import`] for IEEE 1800-2023 §35.5.3
/// `context` scope queries (`svGetScope`/`svSetScope`) and C→SV `export "DPI-C"` callbacks.
pub struct DpiContext<'a> {
    kernel: &'a mut Kernel,
    sink: &'a mut dyn TraceSink,
    current_scope: Option<ScopeId>,
    depth: usize,
}

impl DpiContext<'_> {
    /// Borrows the immutable elaborated [`SimDesign`].
    #[must_use]
    pub fn design(&self) -> &SimDesign {
        self.kernel.design()
    }

    /// Returns the active DPI scope ID (for `svGetScope`).
    #[must_use]
    pub const fn current_scope(&self) -> Option<ScopeId> {
        self.current_scope
    }

    /// Sets the active DPI scope ID and returns the previous scope (for `svSetScope`).
    pub fn set_current_scope(&mut self, scope: Option<ScopeId>) -> Option<ScopeId> {
        std::mem::replace(&mut self.current_scope, scope)
    }

    /// Resolves a full hierarchical scope path to its [`ScopeId`] (for `svGetScopeFromName`).
    #[must_use]
    pub fn scope_by_path(&self, path: &str) -> Option<ScopeId> {
        self.kernel.design().scope_by_path(path)
    }

    /// Returns the full hierarchical path of `scope` (for `svGetNameFromScope`).
    #[must_use]
    pub fn scope_path(&self, scope: ScopeId) -> Option<&str> {
        self.kernel
            .design()
            .scope(scope)
            .map(|sc| sc.full_path.as_str())
    }

    /// Returns the current simulation timestamp in ticks.
    #[must_use]
    pub const fn current_time(&self) -> u64 {
        self.kernel.current_time()
    }

    /// Invokes a SystemVerilog `export "DPI-C"` function by C symbol name on the active kernel.
    pub fn call_export(&mut self, c_name: &str, args: &mut [DpiValue]) -> SimResult<DpiValue> {
        self.kernel
            .eval_dpi_export(c_name, self.current_scope, args, self.depth + 1, self.sink)
    }

    /// Looks up a [`DpiExportDecl`] matching `c_name` in the current or global scope.
    #[must_use]
    pub fn find_export(&self, c_name: &str) -> Option<&DpiExportDecl> {
        self.kernel
            .design()
            .dpi_export_by_c_name(c_name, self.current_scope)
    }
}

/// Safe, `unsafe`-free DPI-C dispatcher seam installed on [`Kernel`] / [`crate::Simulator`].
///
/// External crates (such as `svrun-dpi`) implement this trait to load C/C++ shared libraries
/// and marshal [`DpiValue`] arguments while keeping `svrun` core `#![forbid(unsafe_code)]`.
pub trait DpiDispatcher: Send + Sync {
    /// Invokes an imported DPI-C function/task, mutating `output`/`inout` entries of `args` in place.
    fn call_import(
        &self,
        decl: &DpiImportDecl,
        args: &mut [DpiValue],
        ctx: &mut DpiContext<'_>,
    ) -> SimResult<DpiValue>;
}

/// Complete, restorable snapshot of [`Kernel`] runtime state for zero-side-effect `what_if` probing.
#[derive(Clone, Debug)]
pub struct KernelSnapshot {
    state: StateBuffer,
    hvl: HvlHeap,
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
    stopped_mid_delta: bool,
    stdout: String,
    dumpfile_override: Option<String>,
    trace_enabled: bool,
    last_trace_time: Option<u64>,
    under_ai: bool,
}

/// Core IEEE 1800 event-driven simulation engine.
pub struct Kernel {
    design: SimDesign,
    plan: PartitionPlan,
    backend: Box<dyn ExecutionBackend>,
    state: StateBuffer,
    hvl: HvlHeap,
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
    stopped_mid_delta: bool,
    stdout: String,
    dumpfile_override: Option<String>,
    trace_enabled: bool,
    last_trace_time: Option<u64>,
    under_ai: bool,
    phase_hook: Option<Box<dyn PhaseHook>>,
    dpi_dispatcher: Option<Arc<dyn DpiDispatcher>>,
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
                hvl_locals: BTreeMap::new(),
                local_cells: BTreeMap::new(),
                current_this: None,
                waiting: Vec::new(),
                waiting_arrays: Vec::new(),
                waiting_events: Vec::new(),
                waiting_clockings: Vec::new(),
                waiting_sem: None,
                waiting_mbx: None,
                waiting_wait_fork: false,
                mailbox_delivered: None,
                parent_pid: None,
                fork_group: None,
                active_children: Vec::new(),
                current_sub: None,
                active_call_id: None,
                next_call_id: 1,
                queued: false,
                done: false,
                branch_stack: Vec::new(),
                current_stmt: None,
            });
        }

        let mut hvl = HvlHeap::default();
        for hv in &design.hvl_vars {
            let val = if matches!(hv.ty, HvlType::Event) {
                SimValue::Event(Some(hvl.alloc_event()))
            } else {
                hv.ty.default_value()
            };
            hvl.vars.push(val);
        }
        for cls in &design.classes {
            for (fidx, sf) in cls.static_fields.iter().enumerate() {
                let val = if matches!(sf.ty, HvlType::Event) {
                    SimValue::Event(Some(hvl.alloc_event()))
                } else {
                    sf.ty.default_value()
                };
                hvl.static_props.insert((cls.id, fidx as u32), val);
            }
        }
        for cb in &design.clockings {
            let mut preponed = BTreeMap::new();
            let mut sampled = BTreeMap::new();
            let mut history = BTreeMap::new();
            for (name, cs) in &cb.signals {
                if cs.is_input {
                    let init_v = state
                        .read(cs.target.0 as usize)
                        .unwrap_or_else(|| Logic4::all_x(1, false));
                    preponed.insert(name.clone(), init_v.clone());
                    sampled.insert(name.clone(), init_v.clone());
                    let mut dq = VecDeque::new();
                    dq.push_back((0u64, init_v));
                    history.insert(name.clone(), dq);
                }
            }
            hvl.clocking_preponed.push(preponed);
            hvl.clocking_sampled.push(sampled);
            hvl.clocking_history.push(history);
            hvl.clocking_waiters.push(Vec::new());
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
            hvl,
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
            stopped_mid_delta: false,
            stdout: String::new(),
            dumpfile_override: None,
            trace_enabled,
            last_trace_time: None,
            under_ai: false,
            phase_hook: None,
            dpi_dispatcher: None,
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

    /// Detaches and returns the currently installed [`PhaseHook`], if any.
    pub fn take_phase_hook(&mut self) -> Option<Box<dyn PhaseHook>> {
        self.phase_hook.take()
    }

    /// Installs an optional safe [`DpiDispatcher`] for IEEE 1800-2023 §35 DPI-C calls.
    pub fn set_dpi_dispatcher(&mut self, dispatcher: Option<Arc<dyn DpiDispatcher>>) {
        self.dpi_dispatcher = dispatcher;
    }

    /// Detaches and returns the currently installed [`DpiDispatcher`], if any.
    pub fn take_dpi_dispatcher(&mut self) -> Option<Arc<dyn DpiDispatcher>> {
        self.dpi_dispatcher.take()
    }

    /// Requests `$finish` termination from an external host (e.g., VPI `vpi_control(vpiFinish)`).
    pub fn request_finish(&mut self) {
        self.finished = true;
    }

    /// Requests `$stop` pause from an external host (e.g., VPI `vpi_control(vpiStop)`).
    pub fn request_stop(&mut self) {
        self.stopped = true;
    }

    /// Returns `true` if `$finish` (or external `request_finish`) has ended the simulation.
    #[must_use]
    pub const fn is_finished(&self) -> bool {
        self.finished
    }

    /// Returns `true` if the event wheel currently has queued work at `self.current_time`.
    #[must_use]
    pub fn has_events_at_current_time(&self) -> bool {
        self.slot_has_work(self.current_time)
    }

    /// Advances the kernel's active timestamp to `time` (`>= current_time`), resetting the
    /// per-timestamp delta counter, snapshotting clocking preponed values, and emitting trace time.
    pub fn advance_time_to(&mut self, time: u64, sink: &mut dyn TraceSink) -> SimResult<()> {
        self.initialize(sink)?;
        if time < self.current_time {
            return Err(SimError::Runtime(format!(
                "cannot move simulation time backward from {} to {time}",
                self.current_time
            )));
        }
        if time != self.current_time {
            self.current_time = time;
            self.time_delta = 0;
            self.snapshot_clocking_preponed();
        }
        self.emit_trace_time(time, sink)?;
        Ok(())
    }

    /// Executes a single IEEE 1800 delta cycle (Active/Inactive/NBA) at `self.current_time`
    /// without advancing time or entering the Postponed region.
    ///
    /// Designed for VPI hosts (`svrun-vpi` / `cocotb`) that interleave `cbValueChange`,
    /// `cbReadWriteSynch`, and `cbReadOnlySynch` callbacks between deltas and Postponed.
    pub fn step_single_delta_at_current_time(
        &mut self,
        sink: &mut dyn TraceSink,
    ) -> SimResult<StopReason> {
        self.stopped = false;
        self.initialize(sink)?;
        if self.finished {
            return Ok(StopReason::Finished);
        }
        if self.time_delta >= MAX_DELTA_CYCLES {
            return Err(SimError::Runtime(format!(
                "zero-delay combinational/event loop exceeded {MAX_DELTA_CYCLES} delta cycles at time {}",
                self.current_time
            )));
        }
        self.emit_trace_time(self.current_time, sink)?;
        let progressed = self.step_delta_inner(sink)?;
        if self.finished {
            return Ok(StopReason::Finished);
        }
        if self.stopped {
            return Ok(StopReason::Stopped);
        }
        if progressed {
            if let Some(hook) = &mut self.phase_hook {
                hook.on_delta_end(self.current_time, self.delta_count);
            }
        }
        Ok(StopReason::StepComplete)
    }

    /// Runs the IEEE 1800 Postponed region (`$strobe` and postponed hooks) at `self.current_time`.
    pub fn run_postponed_at_current_time(&mut self) -> SimResult<StopReason> {
        self.run_postponed_region()
    }

    /// Finalizes and flushes the attached [`TraceSink`] at `self.current_time`.
    pub fn finish_trace(&mut self, sink: &mut dyn TraceSink) -> SimResult<()> {
        if self.trace_enabled {
            sink.on_finish(self.current_time)?;
        }
        Ok(())
    }

    /// Forces `signal` to `value` from an external VPI/co-sim host without setting `under_ai`.
    pub fn force_signal_external(
        &mut self,
        signal: SignalId,
        value: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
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

    /// Writes one flattened element of unpacked array `array` from an external VPI/co-sim host
    /// and wakes sensitive dataflow/behavioral readers.
    pub fn write_array_elem_external(
        &mut self,
        array: ArrayId,
        flat_idx: usize,
        value: &Logic4,
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        let _ = sink;
        let decl = self
            .design
            .array(array)
            .ok_or_else(|| SimError::Runtime(format!("invalid array id {}", array.0)))?;
        if flat_idx >= decl.elem_count() {
            return Err(SimError::Runtime(format!(
                "invalid array element ({}, {flat_idx})",
                array.0
            )));
        }
        let coerced = coerce_logic4(value, decl.elem_width, decl.signed, decl.four_state);
        let changed = self.state.write_array_elem(array.0, flat_idx, &coerced);
        if changed {
            self.notify_array_change(array);
        }
        Ok(changed)
    }

    /// Returns the earliest pending timestamp in the event wheel, if any.
    #[must_use]
    pub fn next_event_time(&self) -> Option<u64> {
        self.wheel.first_key_value().map(|(&t, _)| t)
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
            hvl: self.hvl.clone(),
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
            stopped_mid_delta: self.stopped_mid_delta,
            stdout: self.stdout.clone(),
            dumpfile_override: self.dumpfile_override.clone(),
            trace_enabled: self.trace_enabled,
            last_trace_time: self.last_trace_time,
            under_ai: self.under_ai,
        }
    }

    /// Restores the kernel to a previously captured [`KernelSnapshot`].
    pub fn restore(&mut self, snap: &KernelSnapshot) {
        self.state.clone_from(&snap.state);
        self.hvl.clone_from(&snap.hvl);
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
        self.stopped_mid_delta = snap.stopped_mid_delta;
        self.stdout.clone_from(&snap.stdout);
        self.dumpfile_override.clone_from(&snap.dumpfile_override);
        self.trace_enabled = snap.trace_enabled;
        self.last_trace_time = snap.last_trace_time;
        self.under_ai = snap.under_ai;
    }

    #[inline]
    fn emit_trace_time(&mut self, time: u64, sink: &mut dyn TraceSink) -> SimResult<()> {
        if self.trace_enabled && self.last_trace_time != Some(time) {
            sink.on_time(time)?;
            self.last_trace_time = Some(time);
        }
        Ok(())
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

    /// Commits a batch of external co-simulation writes onto [`StateBuffer`] without setting `under_ai`.
    ///
    /// Pre-validates every [`SignalId`] before mutating state so invalid batches fail atomically.
    /// Emits `TraceSink::on_change` and external [`WriteAttribution`] (`ProcessId(u32::MAX)`),
    /// invokes [`PhaseHook::on_signal_change`], and wakes `dataflow_fanout` and `waiters` at
    /// `self.current_time`. Returns `Ok(true)` if any signal's effective value changed.
    ///
    /// Writes directly to [`StateBuffer`] (deposit semantics matching [`Self::deposit_signal`])
    /// without mutating `net_drivers`. Consequently, if a batch targets a `wire`/`tri` net that
    /// also has an active internal SystemVerilog driver, `StateBuffer` holds the deposited value
    /// only until an internal SV driver on that net next updates and re-resolves from `net_drivers`.
    pub fn commit_external_writes(
        &mut self,
        writes: &[(SignalId, Logic4)],
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        for (sig, _) in writes {
            if self.state.layout(sig.0 as usize).is_none() {
                return Err(SimError::Runtime(format!("invalid signal id {}", sig.0)));
            }
        }
        if writes.is_empty() {
            return Ok(false);
        }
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
        let mut any_changed = false;
        for (sig, val) in writes {
            any_changed |= self.commit_signal_write_attr_changed(*sig, val, attrs, sink)?;
        }
        Ok(any_changed)
    }

    fn slot_has_work(&self, time: u64) -> bool {
        self.wheel.get(&time).is_some_and(|s| {
            !s.active_procs.is_empty()
                || !s.active_dataflow.is_empty()
                || !s.inactive_procs.is_empty()
                || !s.nba_updates.is_empty()
                || !s.nba_events.is_empty()
                || !s.delayed_clocking_drives.is_empty()
        })
    }

    fn schedule_external_wakeup(&mut self, wakeup: Option<u64>) {
        if let Some(t) = wakeup {
            if t >= self.current_time {
                self.wheel.entry(t).or_default();
            }
        }
    }

    fn sync_external_pending_time(&mut self, max_time: Option<u64>) -> Option<u64> {
        let pending = self
            .phase_hook
            .as_mut()
            .and_then(|hook| hook.next_pending_time(self.current_time))
            .filter(|&t| t > self.current_time);
        if let Some(t) = pending {
            if max_time.is_none_or(|m| t <= m) {
                self.wheel.entry(t).or_default();
            }
        }
        pending
    }

    fn invoke_delta_end_with_state(&mut self, sink: &mut dyn TraceSink) -> SimResult<(bool, bool)> {
        let mut writes = Vec::new();
        let wakeup = if let Some(hook) = &mut self.phase_hook {
            hook.on_delta_end_with_state(
                self.current_time,
                self.delta_count,
                &self.state,
                &mut writes,
            )
        } else {
            None
        };
        self.schedule_external_wakeup(wakeup);
        let sc_same_time = wakeup == Some(self.current_time);
        let ext_changed = if writes.is_empty() {
            false
        } else {
            self.commit_external_writes(&writes, sink)?
        };
        Ok((ext_changed, sc_same_time))
    }

    fn run_postponed_region(&mut self) -> SimResult<StopReason> {
        self.flush_postponed_strobes()?;
        let stop_requested = if let Some(hook) = &mut self.phase_hook {
            hook.on_postponed(self.current_time);
            hook.on_postponed_with_state(self.current_time, &self.state)
        } else {
            false
        };
        if stop_requested {
            self.stopped = true;
        }
        if self
            .wheel
            .get(&self.current_time)
            .is_some_and(TimeSlot::is_empty)
        {
            self.wheel.remove(&self.current_time);
        }
        if self.stopped {
            Ok(StopReason::Stopped)
        } else {
            Ok(StopReason::StepComplete)
        }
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

        let mut init_writes = Vec::new();
        let wakeup = if let Some(hook) = &mut self.phase_hook {
            hook.on_initialize_with_state(&self.design, &self.state, &mut init_writes)
        } else {
            None
        };
        self.schedule_external_wakeup(wakeup);
        if !init_writes.is_empty() {
            let _ = self.commit_external_writes(&init_writes, sink)?;
        }

        self.init_hvl_declarations(sink)?;
        self.snapshot_clocking_preponed();

        self.initialized = true;
        Ok(())
    }

    /// Runs the simulation until `$finish`, `$stop`, empty queue, or `max_time`.
    pub fn run_until(&mut self, max_time: u64, sink: &mut dyn TraceSink) -> SimResult<StopReason> {
        self.stopped = false;
        self.initialize(sink)?;
        if self.stopped {
            return Ok(StopReason::Stopped);
        }

        loop {
            if self.finished {
                if self.trace_enabled {
                    sink.on_finish(self.current_time)?;
                }
                return Ok(StopReason::Finished);
            }
            let ext_next = self.sync_external_pending_time(Some(max_time));
            let Some((&next_time, _)) = self.wheel.first_key_value() else {
                if ext_next.is_some_and(|t| t > max_time) {
                    if self.trace_enabled {
                        sink.on_finish(max_time)?;
                    }
                    return Ok(StopReason::TimeLimit);
                }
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
            let reason = self.step_time_inner(sink, Some(max_time))?;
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
        self.step_time_inner(sink, None)
    }

    fn step_time_inner(
        &mut self,
        sink: &mut dyn TraceSink,
        max_pending_time: Option<u64>,
    ) -> SimResult<StopReason> {
        self.stopped = false;
        let resume_empty_mid_delta = std::mem::take(&mut self.stopped_mid_delta);
        self.initialize(sink)?;
        if self.finished {
            return Ok(StopReason::Finished);
        }
        if self.stopped {
            return Ok(StopReason::Stopped);
        }
        let _ = self.sync_external_pending_time(max_pending_time);
        let Some((&next_time, _)) = self.wheel.first_key_value() else {
            return Ok(StopReason::NoEvents);
        };
        if next_time != self.current_time {
            self.current_time = next_time;
            self.time_delta = 0;
            self.snapshot_clocking_preponed();
        }
        self.emit_trace_time(next_time, sink)?;

        let mut deltas_here = 0u32;
        loop {
            deltas_here += 1;
            let allow_mid_delta_drain = deltas_here == 1
                && resume_empty_mid_delta
                && !self.slot_has_work(self.current_time);
            if deltas_here > MAX_DELTA_CYCLES
                || (self.time_delta >= MAX_DELTA_CYCLES && !allow_mid_delta_drain)
            {
                return Err(SimError::Runtime(format!(
                    "zero-delay combinational/event loop exceeded {MAX_DELTA_CYCLES} delta cycles at time {}",
                    self.current_time
                )));
            }
            let prev_delta = self.delta_count;
            let progressed = self.step_delta_inner(sink)?;
            if self.finished {
                return Ok(StopReason::Finished);
            }
            if self.stopped {
                self.stopped_mid_delta = !self.slot_has_work(self.current_time);
                return Ok(StopReason::Stopped);
            }
            if progressed {
                if let Some(hook) = &mut self.phase_hook {
                    hook.on_delta_end(self.current_time, self.delta_count);
                }
            }
            let (ext_changed, sc_same_time) = self.invoke_delta_end_with_state(sink)?;
            if self.delta_count == prev_delta && (ext_changed || sc_same_time) {
                self.delta_count += 1;
                self.time_delta = self.time_delta.saturating_add(1);
            }
            if self.finished {
                return Ok(StopReason::Finished);
            }
            if self.stopped {
                if !sc_same_time
                    && !self.slot_has_work(self.current_time)
                    && (!ext_changed || self.time_delta >= MAX_DELTA_CYCLES)
                {
                    return self.run_postponed_region();
                }
                return Ok(StopReason::Stopped);
            }
            if !ext_changed && !sc_same_time && !self.slot_has_work(self.current_time) {
                break;
            }
        }

        // Postponed region: evaluate `$strobe` and hooks after all Active/Inactive/NBA deltas settle.
        self.run_postponed_region()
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
            let line = if !st.hvl_locals.is_empty()
                || !st.local_cells.is_empty()
                || st.current_this.is_some()
                || self.format_args_need_hvl(&st.args)
            {
                self.format_strobe_hvl(
                    &st.args,
                    &locals,
                    &st.hvl_locals,
                    &st.local_cells,
                    st.current_this,
                )?
            } else {
                format_strobe_with_design(
                    &st.args,
                    &self.design,
                    &self.state,
                    &locals,
                    &mut self.static_subroutine_locals,
                    &mut self.static_locals_inited,
                    self.current_time,
                )?
            };
            self.stdout.push_str(&line);
            self.stdout.push('\n');
        }
        Ok(())
    }

    /// Executes one delta cycle at the earliest pending timestamp (for GUI/debugger stepping).
    pub fn step_delta(&mut self, sink: &mut dyn TraceSink) -> SimResult<StopReason> {
        self.stopped = false;
        let resume_empty_mid_delta = std::mem::take(&mut self.stopped_mid_delta);
        self.initialize(sink)?;
        if self.finished {
            return Ok(StopReason::Finished);
        }
        if self.stopped {
            return Ok(StopReason::Stopped);
        }
        let _ = self.sync_external_pending_time(None);
        let Some((&next_time, _)) = self.wheel.first_key_value() else {
            return Ok(StopReason::NoEvents);
        };
        if next_time != self.current_time {
            self.current_time = next_time;
            self.time_delta = 0;
            self.snapshot_clocking_preponed();
        }
        let allow_mid_delta_drain =
            resume_empty_mid_delta && !self.slot_has_work(self.current_time);
        if self.time_delta >= MAX_DELTA_CYCLES && !allow_mid_delta_drain {
            return Err(SimError::Runtime(format!(
                "zero-delay combinational/event loop exceeded {MAX_DELTA_CYCLES} delta cycles at time {}",
                self.current_time
            )));
        }
        self.emit_trace_time(next_time, sink)?;
        let prev_delta = self.delta_count;
        let progressed = self.step_delta_inner(sink)?;
        if self.finished {
            return Ok(StopReason::Finished);
        }
        if self.stopped {
            self.stopped_mid_delta = !self.slot_has_work(self.current_time);
            return Ok(StopReason::Stopped);
        }
        if progressed {
            if let Some(hook) = &mut self.phase_hook {
                hook.on_delta_end(self.current_time, self.delta_count);
            }
        }
        let (ext_changed, sc_same_time) = self.invoke_delta_end_with_state(sink)?;
        if self.delta_count == prev_delta && (ext_changed || sc_same_time) {
            self.delta_count += 1;
            self.time_delta = self.time_delta.saturating_add(1);
        }
        if self.finished {
            return Ok(StopReason::Finished);
        }
        if self.stopped {
            if !sc_same_time
                && !self.slot_has_work(self.current_time)
                && (!ext_changed || self.time_delta >= MAX_DELTA_CYCLES)
            {
                return self.run_postponed_region();
            }
            return Ok(StopReason::Stopped);
        }
        if !ext_changed && !sc_same_time && !self.slot_has_work(self.current_time) {
            return self.run_postponed_region();
        }
        Ok(StopReason::StepComplete)
    }

    fn step_delta_inner(&mut self, sink: &mut dyn TraceSink) -> SimResult<bool> {
        let mut did_work = false;

        // 0. Commit any delayed clocking output drives scheduled for `current_time`.
        let delayed_drives: Vec<(SignalId, Logic4)> = self
            .wheel
            .get_mut(&self.current_time)
            .map(|slot| std::mem::take(&mut slot.delayed_clocking_drives))
            .unwrap_or_default();
        if !delayed_drives.is_empty() {
            did_work = true;
            for (sig, val) in delayed_drives {
                self.commit_signal_write_attr(sig, &val, &[], sink)?;
            }
        }

        // 1. Active behavioral processes.
        while let Some(pid) = self
            .wheel
            .get_mut(&self.current_time)
            .and_then(|slot| slot.active_procs.pop_front())
        {
            did_work = true;
            self.procs[pid.0 as usize].queued = false;
            self.run_behavioral_process(pid, sink)?;
            if self.stopped && !self.finished {
                let p = &mut self.procs[pid.0 as usize];
                let is_waiting = !p.waiting.is_empty()
                    || !p.waiting_arrays.is_empty()
                    || !p.waiting_events.is_empty()
                    || !p.waiting_clockings.is_empty()
                    || p.waiting_sem.is_some()
                    || p.waiting_mbx.is_some()
                    || p.waiting_wait_fork;
                if !p.done && !p.queued && !is_waiting {
                    if p.stack.is_empty() {
                        p.done = true;
                        self.on_process_done(pid);
                    } else {
                        p.queued = true;
                        self.wheel
                            .entry(self.current_time)
                            .or_default()
                            .active_procs
                            .push_front(pid);
                    }
                }
            }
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

        // 4. NBA region (`<=` commits and `->> e` non-blocking event triggers).
        let (nbas, nba_events) = self
            .wheel
            .get_mut(&self.current_time)
            .map(|s| {
                (
                    std::mem::take(&mut s.nba_updates),
                    std::mem::take(&mut s.nba_events),
                )
            })
            .unwrap_or_default();
        if !nbas.is_empty() || !nba_events.is_empty() {
            let mut dirty_nets = BTreeSet::<SignalId>::new();
            let mut dirty_net_attrs = BTreeMap::<SignalId, Vec<PendingWriteAttr>>::new();
            for upd in nbas {
                self.apply_nba_update(upd, &mut dirty_nets, &mut dirty_net_attrs, sink)?;
            }
            for sig in dirty_nets {
                let attrs = dirty_net_attrs.remove(&sig).unwrap_or_default();
                self.resolve_and_commit_net_attr(sig, &attrs, sink)?;
            }
            for ev_id in nba_events {
                self.trigger_event_id(ev_id);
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
        self.run_behavioral_loop(pid, sink)?;
        if self.stopped && !self.finished {
            if let Some(sub) = self.procs[idx].current_sub {
                self.save_proc_static_locals(pid, sub);
            }
        }
        Ok(())
    }

    fn run_behavioral_loop(&mut self, pid: ProcessId, sink: &mut dyn TraceSink) -> SimResult<()> {
        let idx = pid.0 as usize;
        loop {
            let Some(frame) = self.procs[idx].stack.pop() else {
                self.procs[idx].done = true;
                self.on_process_done(pid);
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
                    if self.finished {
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
                    if self.stopped {
                        return Ok(());
                    }
                }
                Frame::DoWhile { body, cond } => {
                    let c = self.eval_stmt_expr(pid, &cond, sink)?;
                    if self.finished {
                        return Ok(());
                    }
                    if c.is_truthy() {
                        self.procs[idx].stack.push(Frame::DoWhile {
                            body: body.clone(),
                            cond,
                        });
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts: vec![body],
                            idx: 0,
                        });
                    }
                    if self.stopped {
                        return Ok(());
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
                            if self.finished {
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
                    if self.stopped {
                        return Ok(());
                    }
                }
                Frame::Foreach {
                    iter_slot,
                    shared_cell,
                    items,
                    idx: item_idx,
                    body,
                } => {
                    if item_idx < items.len() {
                        let cur_val = items[item_idx].clone();
                        self.write_local_sim_value(pid, iter_slot, cur_val, shared_cell);
                        self.procs[idx].stack.push(Frame::Foreach {
                            iter_slot,
                            shared_cell,
                            items,
                            idx: item_idx + 1,
                            body: body.clone(),
                        });
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts: vec![body],
                            idx: 0,
                        });
                    }
                }
                Frame::WaitCond { cond, body } => {
                    let cv = self.eval_hvl_expr(pid, &cond, None, sink)?;
                    if self.finished {
                        return Ok(());
                    }
                    if cv.is_truthy() {
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts: vec![body],
                            idx: 0,
                        });
                    } else {
                        self.suspend_on_wait_cond(pid, cond, body, sink)?;
                        return Ok(());
                    }
                }
                Frame::CycleDelay {
                    clocking,
                    remaining,
                    body,
                } => {
                    if remaining == 0 {
                        self.procs[idx].stack.push(Frame::Seq {
                            stmts: vec![body],
                            idx: 0,
                        });
                    } else {
                        self.procs[idx].stack.push(Frame::CycleDelay {
                            clocking,
                            remaining: remaining - 1,
                            body,
                        });
                        self.register_clocking_waiter(pid, clocking);
                        return Ok(());
                    }
                }
                Frame::MailboxRecv { target } => {
                    if let Some(val) = self.procs[idx].mailbox_delivered.take() {
                        self.apply_blocking_hvl_lhs(pid, &target, val, None, sink)?;
                        if self.finished || self.stopped {
                            return Ok(());
                        }
                    }
                }
                Frame::CallReturn {
                    sub,
                    caller_locals,
                    caller_hvl_locals,
                    caller_local_cells,
                    caller_this,
                    caller_sub,
                    caller_call_id,
                    writebacks,
                    ret_slot: _,
                    call_site,
                    call_branch_len,
                } => {
                    self.finish_call_return(
                        pid,
                        sub,
                        caller_locals,
                        caller_hvl_locals,
                        caller_local_cells,
                        caller_this,
                        caller_sub,
                        caller_call_id,
                        &writebacks,
                        call_site,
                        call_branch_len,
                        sink,
                    )?;
                    if self.finished || self.stopped {
                        return Ok(());
                    }
                }
                Frame::PopBranch { target_len } => {
                    self.procs[idx].branch_stack.truncate(target_len);
                }
                Frame::PopStmt { prev } => {
                    self.procs[idx].current_stmt = prev;
                }
                Frame::CaseMatch {
                    kind,
                    disc,
                    arms,
                    arm_idx,
                    pat_idx,
                    default,
                } => {
                    if self
                        .step_case_match(pid, kind, disc, arms, arm_idx, pat_idx, default, sink)?
                        || self.finished
                        || self.stopped
                    {
                        return Ok(());
                    }
                }
                Frame::CallEvalArgs {
                    sub,
                    receiver_this,
                    args,
                    in_vals,
                    next_arg,
                } => {
                    if self.step_call_eval_args(
                        pid,
                        sub,
                        receiver_this,
                        args,
                        in_vals,
                        next_arg,
                        sink,
                    )? || self.finished
                        || self.stopped
                    {
                        return Ok(());
                    }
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

    fn proc_needs_hvl_eval(&self, pid: ProcessId) -> bool {
        let p = &self.procs[pid.0 as usize];
        !p.hvl_locals.is_empty() || !p.local_cells.is_empty() || p.current_this.is_some()
    }

    fn eval_stmt_expr_attr(
        &mut self,
        pid: ProcessId,
        expr: &SimExpr,
        sink: &mut dyn TraceSink,
    ) -> SimResult<(Logic4, Vec<BranchDecision>)> {
        if expr.has_hvl() || self.proc_needs_hvl_eval(pid) {
            let val = self.eval_hvl_expr(pid, expr, None, sink)?;
            return Ok((val.to_logic(), Vec::new()));
        }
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
                    hvl_locals: BTreeMap::new(),
                    local_cells: BTreeMap::new(),
                    current_this: None,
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
                    if self.finished {
                        return Ok(true);
                    }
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
                if lhs.has_hvl() || rhs.has_hvl() || self.proc_needs_hvl_eval(pid) {
                    let val = self.eval_hvl_expr(pid, &rhs, None, sink)?;
                    if self.finished {
                        return Ok(true);
                    }
                    let pending = if self.wants_attr(sink) {
                        Some(PendingWriteAttr {
                            process: pid,
                            stmt_id: self.procs[idx].current_stmt.and_then(|(id, _)| id),
                            loc: self.procs[idx].current_stmt.and_then(|(_, l)| l),
                            branches: self.procs[idx].branch_stack.clone(),
                        })
                    } else {
                        None
                    };
                    if nonblocking {
                        self.schedule_nba_hvl_lhs(pid, &lhs, val, pending.as_ref(), sink)?;
                    } else {
                        self.apply_blocking_hvl_lhs(pid, &lhs, val, pending.as_ref(), sink)?;
                    }
                    return Ok(false);
                }
                let (val, rhs_branches) = self.eval_stmt_expr_attr(pid, &rhs, sink)?;
                if self.finished {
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
                if self.finished {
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
                if self.finished {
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
                if self.finished {
                    return Ok(true);
                }
                if self.stopped {
                    self.procs[idx].stack.push(Frame::CaseMatch {
                        kind,
                        disc,
                        arms,
                        arm_idx: 0,
                        pat_idx: 0,
                        default,
                    });
                    return Ok(true);
                }
                self.step_case_match(pid, kind, disc, arms, 0, 0, default, sink)
            }
            Stmt::Repeat { count, body } => {
                let cv = self.eval_stmt_expr(pid, &count, sink)?;
                if self.finished {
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
                        if self.proc_needs_hvl_eval(pid) || self.format_args_need_hvl(&args) {
                            let line = self.format_hvl_display(pid, &args, sink)?;
                            if self.finished {
                                return Ok(true);
                            }
                            self.stdout.push_str(&line);
                            if matches!(kind, DisplayKind::Display) {
                                self.stdout.push('\n');
                            }
                        } else {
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
                            if self.finished {
                                return Ok(true);
                            }
                            self.stdout.push_str(&line);
                            if matches!(kind, DisplayKind::Display) {
                                self.stdout.push('\n');
                            }
                        }
                    }
                    DisplayKind::Strobe => {
                        let locals = self.procs[idx].locals.clone();
                        let hvl_locals = self.procs[idx].hvl_locals.clone();
                        let local_cells = self.procs[idx].local_cells.clone();
                        let current_this = self.procs[idx].current_this;
                        let caller_sub = self.procs[idx].current_sub;
                        self.wheel
                            .entry(self.current_time)
                            .or_default()
                            .strobes
                            .push(StrobeItem {
                                args,
                                locals,
                                hvl_locals,
                                local_cells,
                                current_this,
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
            Stmt::Call { sub, args } => self.start_subroutine_call(pid, sub, None, args, sink),
            Stmt::DpiCall {
                import,
                call_scope,
                args,
            } => {
                let _ = self.eval_dpi_call(pid, import, call_scope, &args, 0, sink)?;
                Ok(false)
            }
            Stmt::Return(opt_expr) => {
                let ret_val = if let Some(expr) = opt_expr {
                    let v = self.eval_hvl_expr(pid, &expr, None, sink)?;
                    if self.finished {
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
                            caller_hvl_locals,
                            caller_local_cells,
                            caller_this,
                            caller_sub,
                            caller_call_id,
                            writebacks,
                            ret_slot,
                            call_site,
                            call_branch_len,
                        } => {
                            if let (Some(rv), Some(rs)) = (ret_val, ret_slot) {
                                if let Some(decl) = self.design.subroutine(sub).cloned() {
                                    if decl.ret_hvl_ty.is_some() {
                                        self.procs[idx].hvl_locals.insert(rs, rv);
                                    } else {
                                        let coerced = coerce_logic4(
                                            &rv.to_logic(),
                                            decl.ret_width,
                                            decl.ret_signed,
                                            decl.ret_four_state,
                                        );
                                        self.procs[idx].locals.insert(rs, coerced);
                                    }
                                }
                            }
                            self.finish_call_return(
                                pid,
                                sub,
                                caller_locals,
                                caller_hvl_locals,
                                caller_local_cells,
                                caller_this,
                                caller_sub,
                                caller_call_id,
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
                self.on_process_done(pid);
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
            Stmt::HvlLocalDecl {
                slot,
                ty,
                init,
                shared_cell,
            } => {
                let val = if let Some(expr) = init {
                    let raw = self.eval_hvl_expr(pid, &expr, None, sink)?;
                    if self.finished {
                        return Ok(true);
                    }
                    Self::coerce_sim_value(raw, &ty)
                } else if matches!(ty, HvlType::Event) {
                    SimValue::Event(Some(self.hvl.alloc_event()))
                } else {
                    ty.default_value()
                };
                self.write_local_sim_value(pid, slot, val, shared_cell);
                Ok(false)
            }
            Stmt::Fork { kind, branches } => {
                self.exec_fork(pid, kind, branches);
                Ok(matches!(kind, ForkKind::Join | ForkKind::JoinAny)
                    && !self.procs[idx].done
                    && !self.procs[idx].queued
                    && self.fork_parent_should_suspend(pid))
            }
            Stmt::WaitFork => {
                if self.procs[idx].active_children.is_empty() {
                    Ok(false)
                } else {
                    self.procs[idx].waiting_wait_fork = true;
                    Ok(true)
                }
            }
            Stmt::DisableFork => {
                self.disable_fork_children(pid);
                Ok(false)
            }
            Stmt::WaitCond { cond, body } => {
                let cv = self.eval_hvl_expr(pid, &cond, None, sink)?;
                if self.finished {
                    return Ok(true);
                }
                if cv.is_truthy() {
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![*body],
                        idx: 0,
                    });
                    Ok(false)
                } else {
                    self.suspend_on_wait_cond(pid, cond, *body, sink)?;
                    Ok(true)
                }
            }
            Stmt::EventTrigger {
                target,
                nonblocking,
                delay,
            } => {
                let tv = self.eval_hvl_expr(pid, &target, None, sink)?;
                if self.finished {
                    return Ok(true);
                }
                let SimValue::Event(Some(ev_id)) = tv else {
                    return Err(SimError::Runtime(
                        "attempted to trigger a null or non-event handle".to_string(),
                    ));
                };
                if nonblocking {
                    let delta = if let Some(d_expr) = delay {
                        let dv = self.eval_hvl_expr(pid, &d_expr, None, sink)?;
                        if self.finished {
                            return Ok(true);
                        }
                        dv.to_logic().to_u64().unwrap_or(0)
                    } else {
                        0
                    };
                    let target_time = self.current_time.saturating_add(delta);
                    self.wheel
                        .entry(target_time)
                        .or_default()
                        .nba_events
                        .push(ev_id);
                } else {
                    self.trigger_event_id(ev_id);
                }
                Ok(false)
            }
            Stmt::DynamicEventWait { items, body } => {
                self.exec_dynamic_event_wait(pid, items, *body, sink)
            }
            Stmt::MethodCall {
                obj,
                static_class,
                method,
                is_super,
                args,
            } => {
                let receiver_this = if let Some(obj_expr) = obj {
                    let ov = self.eval_hvl_expr(pid, &obj_expr, None, sink)?;
                    if self.finished {
                        return Ok(true);
                    }
                    let SimValue::Handle(Some(h)) = ov else {
                        return Err(SimError::Runtime(format!(
                            "null object handle dereference calling method '{method}'"
                        )));
                    };
                    Some(h)
                } else {
                    None
                };
                let sub =
                    self.resolve_class_method(receiver_this, static_class, &method, is_super)?;
                self.start_subroutine_call(pid, sub, receiver_this, args, sink)
            }
            Stmt::VifMethodCall { vif, method, args } => {
                let vv = self.eval_hvl_expr(pid, &vif, None, sink)?;
                if self.finished {
                    return Ok(true);
                }
                let SimValue::Vif(Some(scope_raw)) = vv else {
                    return Err(SimError::Runtime(format!(
                        "null virtual interface dereference calling '{method}'"
                    )));
                };
                let scope_id = crate::ir::ScopeId(scope_raw);
                let sub = self
                    .design
                    .interface_info(scope_id)
                    .and_then(|info| info.subroutines.get(&method).copied())
                    .ok_or_else(|| {
                        SimError::Runtime(format!(
                            "interface method '{method}' not found on virtual interface scope {scope_raw}"
                        ))
                    })?;
                self.start_subroutine_call(pid, sub, None, args, sink)
            }
            Stmt::BuiltinStmt {
                receiver,
                receiver_lhs,
                op,
                args,
            } => self.exec_builtin_stmt(pid, &receiver, receiver_lhs.as_ref(), op, &args, sink),
            Stmt::CastStmt { dest, dest_ty, src } => {
                let sv = self.eval_hvl_expr(pid, &src, None, sink)?;
                if self.finished {
                    return Ok(true);
                }
                if let Some(casted) = self.try_cast_value(&sv, &dest_ty) {
                    self.apply_blocking_hvl_lhs(pid, &dest, casted, None, sink)?;
                    Ok(false)
                } else {
                    Err(SimError::Runtime(format!(
                        "$cast failed: incompatible runtime type for target {dest_ty:?}"
                    )))
                }
            }
            Stmt::Sformat { dest, args } => {
                let formatted = self.format_hvl_display(pid, &args, sink)?;
                if self.finished {
                    return Ok(true);
                }
                self.apply_blocking_hvl_lhs(pid, &dest, SimValue::Str(formatted), None, sink)?;
                Ok(false)
            }
            Stmt::Foreach {
                container,
                is_assoc,
                key_width,
                key_signed,
                iter_slot,
                shared_cell,
                body,
            } => {
                let cv = self.eval_hvl_expr(pid, &container, None, sink)?;
                if self.finished {
                    return Ok(true);
                }
                let items: Vec<SimValue> = if is_assoc {
                    match cv {
                        SimValue::Assoc(map) => map
                            .keys()
                            .map(|k| k.to_sim_value(key_width, key_signed))
                            .collect(),
                        _ => Vec::new(),
                    }
                } else {
                    match cv {
                        SimValue::Seq(vec) => (0..vec.len())
                            .map(|i| SimValue::Logic(Logic4::from_i64(32, true, i as i64)))
                            .collect(),
                        SimValue::Str(s) => (0..s.len())
                            .map(|i| SimValue::Logic(Logic4::from_i64(32, true, i as i64)))
                            .collect(),
                        _ => Vec::new(),
                    }
                };
                if !items.is_empty() {
                    self.procs[idx].stack.push(Frame::Foreach {
                        iter_slot,
                        shared_cell,
                        items,
                        idx: 0,
                        body: *body,
                    });
                }
                Ok(false)
            }
            Stmt::DoWhile { body, cond } => {
                self.procs[idx].stack.push(Frame::DoWhile {
                    body: (*body).clone(),
                    cond,
                });
                self.procs[idx].stack.push(Frame::Seq {
                    stmts: vec![*body],
                    idx: 0,
                });
                Ok(false)
            }
            Stmt::Break => {
                while let Some(frame) = self.procs[idx].stack.pop() {
                    match frame {
                        Frame::PopBranch { target_len } => {
                            self.procs[idx].branch_stack.truncate(target_len);
                        }
                        Frame::PopStmt { prev } => {
                            self.procs[idx].current_stmt = prev;
                        }
                        Frame::Repeat { .. }
                        | Frame::While { .. }
                        | Frame::DoWhile { .. }
                        | Frame::For { .. }
                        | Frame::Foreach { .. } => break,
                        _ => {}
                    }
                }
                Ok(false)
            }
            Stmt::Continue => {
                while let Some(frame) = self.procs[idx].stack.pop() {
                    match frame {
                        Frame::PopBranch { target_len } => {
                            self.procs[idx].branch_stack.truncate(target_len);
                        }
                        Frame::PopStmt { prev } => {
                            self.procs[idx].current_stmt = prev;
                        }
                        f @ (Frame::Repeat { .. }
                        | Frame::While { .. }
                        | Frame::DoWhile { .. }
                        | Frame::For { .. }
                        | Frame::Foreach { .. }) => {
                            self.procs[idx].stack.push(f);
                            break;
                        }
                        _ => {}
                    }
                }
                Ok(false)
            }
            Stmt::CycleDelay {
                clocking,
                cycles,
                body,
            } => {
                let cv = self.eval_hvl_expr(pid, &cycles, None, sink)?;
                if self.finished {
                    return Ok(true);
                }
                let n = cv.to_logic().to_i128().unwrap_or(0).max(0) as usize;
                if n == 0 {
                    self.procs[idx].stack.push(Frame::Seq {
                        stmts: vec![*body],
                        idx: 0,
                    });
                    Ok(false)
                } else {
                    self.procs[idx].stack.push(Frame::CycleDelay {
                        clocking,
                        remaining: n - 1,
                        body: *body,
                    });
                    self.register_clocking_waiter(pid, clocking);
                    Ok(true)
                }
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn step_case_match(
        &mut self,
        pid: ProcessId,
        kind: CaseKind,
        disc: Logic4,
        arms: Vec<(Vec<SimExpr>, Stmt)>,
        mut arm_idx: usize,
        mut pat_idx: usize,
        default: Option<Box<Stmt>>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        let idx = pid.0 as usize;
        let wants_attr = self.wants_attr(sink);
        let case_stmt_id = self.procs[idx].current_stmt.and_then(|(id, _)| id);
        let case_fallback_loc = case_stmt_id
            .and_then(|id| self.design.stmt_meta(id))
            .map_or(SourceLoc::UNKNOWN, |m| m.loc);
        while arm_idx < arms.len() {
            if pat_idx >= arms[arm_idx].0.len() {
                arm_idx += 1;
                pat_idx = 0;
                continue;
            }
            let (pv, pat_branches) =
                self.eval_stmt_expr_attr(pid, &arms[arm_idx].0[pat_idx], sink)?;
            if self.finished {
                return Ok(true);
            }
            if case_matches(kind, &disc, &pv) {
                if wants_attr {
                    let (loc, condition) = case_stmt_id
                        .and_then(|cid| self.design.case_arm_meta(cid, arm_idx))
                        .map_or_else(
                            || {
                                let cond_str = arms[arm_idx]
                                    .0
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
                let body = arms[arm_idx].1.clone();
                self.procs[idx].stack.push(Frame::Seq {
                    stmts: vec![body],
                    idx: 0,
                });
                return Ok(self.stopped);
            }
            pat_idx += 1;
            if pat_idx >= arms[arm_idx].0.len() {
                arm_idx += 1;
                pat_idx = 0;
            }
            if self.stopped {
                if arm_idx < arms.len() {
                    self.procs[idx].stack.push(Frame::CaseMatch {
                        kind,
                        disc,
                        arms,
                        arm_idx,
                        pat_idx,
                        default,
                    });
                    return Ok(true);
                }
                break;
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
        Ok(self.stopped)
    }

    fn start_subroutine_call(
        &mut self,
        pid: ProcessId,
        sub: SubroutineId,
        receiver_this: Option<u32>,
        args: Vec<CallArg>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        let idx = pid.0 as usize;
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
        let arg_count = self
            .design
            .subroutine(sub)
            .map(|d| d.params.len().min(args.len()))
            .ok_or_else(|| SimError::Runtime(format!("invalid subroutine id {}", sub.0)))?;
        let in_vals = Vec::with_capacity(arg_count);
        self.step_call_eval_args(pid, sub, receiver_this, args, in_vals, 0, sink)
    }

    #[allow(clippy::too_many_arguments)]
    fn step_call_eval_args(
        &mut self,
        pid: ProcessId,
        sub: SubroutineId,
        receiver_this: Option<u32>,
        args: Vec<CallArg>,
        mut in_vals: Vec<Option<SimValue>>,
        mut next_arg: usize,
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        let idx = pid.0 as usize;
        let decl = self
            .design
            .subroutine(sub)
            .cloned()
            .ok_or_else(|| SimError::Runtime(format!("invalid subroutine id {}", sub.0)))?;
        let arg_count = decl.params.len().min(args.len());
        while next_arg < arg_count {
            let param = &decl.params[next_arg];
            let arg = &args[next_arg];
            let val_opt = if matches!(param.dir, ParamDir::Input | ParamDir::Inout | ParamDir::Ref)
            {
                let raw = if let Some(expr) = &arg.expr {
                    if param.hvl_ty.is_some() || expr.has_hvl() || self.proc_needs_hvl_eval(pid) {
                        self.eval_hvl_expr(pid, expr, None, sink)?
                    } else {
                        SimValue::Logic(self.eval_stmt_expr(pid, expr, sink)?)
                    }
                } else if let Some(target) = &arg.target {
                    self.read_hvl_lhs(pid, target, sink)?
                } else if let Some(ht) = &param.hvl_ty {
                    ht.default_value()
                } else {
                    SimValue::Logic(default_logic4(param.width, param.signed, param.four_state))
                };
                if self.finished {
                    return Ok(true);
                }
                let coerced = if let Some(ht) = &param.hvl_ty {
                    Self::coerce_sim_value(raw, ht)
                } else {
                    SimValue::Logic(coerce_logic4(
                        &raw.to_logic(),
                        param.width,
                        param.signed,
                        param.four_state,
                    ))
                };
                Some(coerced)
            } else {
                None
            };
            in_vals.push(val_opt);
            next_arg += 1;
            if self.stopped && next_arg < arg_count {
                self.procs[idx].stack.push(Frame::CallEvalArgs {
                    sub,
                    receiver_this,
                    args,
                    in_vals,
                    next_arg,
                });
                return Ok(true);
            }
        }

        if let Some(prev_sub) = self.procs[idx].current_sub {
            self.save_proc_static_locals(pid, prev_sub);
        }

        let caller_locals = std::mem::take(&mut self.procs[idx].locals);
        let caller_hvl_locals = std::mem::take(&mut self.procs[idx].hvl_locals);
        let caller_local_cells = std::mem::take(&mut self.procs[idx].local_cells);
        let caller_this = self.procs[idx].current_this;
        let caller_sub = self.procs[idx].current_sub.take();
        let caller_call_id = self.procs[idx].active_call_id.take();
        let call_id = self.procs[idx].next_call_id;
        self.procs[idx].next_call_id = call_id.wrapping_add(1);
        self.procs[idx].active_call_id = Some(call_id);
        self.procs[idx].current_this = receiver_this;

        if decl.is_automatic {
            for &(slot, _, _, _) in &decl.static_locals {
                if let Some(v) = self.static_subroutine_locals[sub.0 as usize].get(&slot) {
                    self.procs[idx].locals.insert(slot, v.clone());
                }
            }
            if let Some(rs) = decl.ret_slot {
                if let Some(ht) = &decl.ret_hvl_ty {
                    self.procs[idx].hvl_locals.insert(rs, ht.default_value());
                } else {
                    self.procs[idx].locals.insert(
                        rs,
                        default_logic4(decl.ret_width, decl.ret_signed, decl.ret_four_state),
                    );
                }
            }
            self.procs[idx].current_sub = Some(sub);
        } else {
            self.procs[idx].locals = self.static_subroutine_locals[sub.0 as usize].clone();
            self.procs[idx].current_sub = Some(sub);
        }

        for (param, val_opt) in decl.params.iter().zip(in_vals) {
            match val_opt {
                Some(v) => {
                    if param.hvl_ty.is_some() {
                        self.procs[idx].hvl_locals.insert(param.slot, v);
                    } else {
                        self.procs[idx].locals.insert(param.slot, v.to_logic());
                    }
                }
                None => {
                    if decl.is_automatic {
                        if let Some(ht) = &param.hvl_ty {
                            self.procs[idx]
                                .hvl_locals
                                .insert(param.slot, ht.default_value());
                        } else {
                            self.procs[idx].locals.insert(
                                param.slot,
                                default_logic4(param.width, param.signed, param.four_state),
                            );
                        }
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
            caller_hvl_locals,
            caller_local_cells,
            caller_this,
            caller_sub,
            caller_call_id,
            writebacks,
            ret_slot: decl.ret_slot,
            call_site,
            call_branch_len,
        });
        self.procs[idx].stack.push(Frame::Seq {
            stmts: vec![decl.body],
            idx: 0,
        });
        Ok(self.stopped)
    }

    #[allow(clippy::too_many_arguments)]
    fn finish_call_return(
        &mut self,
        pid: ProcessId,
        sub: SubroutineId,
        caller_locals: BTreeMap<LocalSlot, Logic4>,
        caller_hvl_locals: BTreeMap<LocalSlot, SimValue>,
        caller_local_cells: BTreeMap<LocalSlot, u32>,
        caller_this: Option<u32>,
        caller_sub: Option<SubroutineId>,
        caller_call_id: Option<u64>,
        writebacks: &[(LocalSlot, LhsTarget)],
        call_site: Option<(Option<StmtId>, Option<SourceLoc>)>,
        call_branch_len: Option<usize>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let idx = pid.0 as usize;
        let wb_vals: Vec<(SimValue, &LhsTarget)> = writebacks
            .iter()
            .map(|(slot, target)| {
                let v = self
                    .read_local_sim_value(pid, *slot)
                    .unwrap_or_else(|| SimValue::Logic(Logic4::all_x(1, false)));
                (v, target)
            })
            .collect();

        self.save_proc_static_locals(pid, sub);

        self.procs[idx].locals = caller_locals;
        self.procs[idx].hvl_locals = caller_hvl_locals;
        self.procs[idx].local_cells = caller_local_cells;
        self.procs[idx].current_this = caller_this;
        self.procs[idx].current_sub = caller_sub;
        self.procs[idx].active_call_id = caller_call_id;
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

        for (val, target) in wb_vals {
            if target.has_hvl()
                || !matches!(val, SimValue::Logic(_))
                || self.proc_needs_hvl_eval(pid)
            {
                self.apply_blocking_hvl_lhs(pid, target, val, pending.as_ref(), sink)?;
                if self.finished {
                    return Ok(());
                }
            } else {
                self.apply_blocking_lhs_attr(pid, target, &val.to_logic(), pending.as_ref(), sink)?;
                if self.finished {
                    return Ok(());
                }
            }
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
                    if self.finished {
                        return Ok(Logic4::zero(1, false));
                    }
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
                    if self.finished {
                        return Ok(Logic4::zero(1, false));
                    }
                }
                Ok(Logic4::concat(&vals))
            }
            _ => Ok(self.read_hvl_lhs(pid, target, sink)?.to_logic()),
        }
    }

    fn make_nba_local_target(
        &self,
        pid: ProcessId,
        slot: LocalSlot,
        slice: Option<(u32, u32)>,
        four_state: bool,
    ) -> NbaTarget {
        let p = &self.procs[pid.0 as usize];
        NbaTarget::Local {
            pid,
            sub: p.current_sub,
            call_id: p.active_call_id,
            slot,
            slice,
            four_state,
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
                let target = self.make_nba_local_target(
                    pid,
                    *slot,
                    None,
                    self.design.local_four_state(*slot),
                );
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target,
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
                let target =
                    self.make_nba_local_target(pid, *slot, Some((*lo, *width)), *four_state);
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target,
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
                    if self.finished {
                        return Ok(());
                    }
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
                if self.finished {
                    return Ok(());
                }
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .extend(staged);
                Ok(())
            }
            _ => self.schedule_nba_hvl_lhs(pid, lhs, SimValue::Logic(val.clone()), attr, sink),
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
                let target = self.make_nba_local_target(
                    pid,
                    *slot,
                    None,
                    self.design.local_four_state(*slot),
                );
                out.push(NbaUpdate {
                    driver: pid.0,
                    target,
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
                let target =
                    self.make_nba_local_target(pid, *slot, Some((*lo, *width)), *four_state);
                out.push(NbaUpdate {
                    driver: pid.0,
                    target,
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
                    if self.finished {
                        return Ok(());
                    }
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
                    if self.finished {
                        return Ok(());
                    }
                }
                Ok(())
            }
            _ => self.schedule_nba_hvl_lhs(pid, lhs, SimValue::Logic(val.clone()), attr, sink),
        }
    }

    fn apply_local_nba_to_map(
        locals: &mut BTreeMap<LocalSlot, Logic4>,
        slot: LocalSlot,
        slice: Option<(u32, u32)>,
        four_state: bool,
        value: &Logic4,
    ) {
        if let Some((lo, w)) = slice {
            if let Some(cur) = locals.get_mut(&slot) {
                cur.write_slice(lo, w, value);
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
                value.clone()
            };
            if !four_state {
                updated = updated.to_two_state();
            }
            locals.insert(slot, updated);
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
                sub,
                call_id,
                slot,
                slice,
                four_state,
            } => {
                let static_sub = sub.filter(|&s| {
                    self.design.subroutine(s).is_some_and(|d| {
                        (!d.is_automatic
                            && (self.static_subroutine_locals[s.0 as usize].contains_key(&slot)
                                || d.params.iter().any(|p| p.slot == slot)
                                || d.ret_slot == Some(slot)))
                            || d.static_locals.iter().any(|&(st, _, _, _)| st == slot)
                    })
                });
                if let Some(s) = static_sub {
                    if let Some(static_map) = self.static_subroutine_locals.get_mut(s.0 as usize) {
                        Self::apply_local_nba_to_map(static_map, slot, slice, four_state, &value);
                    }
                    for proc_rt in &mut self.procs {
                        if proc_rt.current_sub == Some(s) {
                            Self::apply_local_nba_to_map(
                                &mut proc_rt.locals,
                                slot,
                                slice,
                                four_state,
                                &value,
                            );
                        }
                        for frame in &mut proc_rt.stack {
                            if let Frame::CallReturn {
                                caller_sub,
                                caller_locals,
                                ..
                            } = frame
                            {
                                if *caller_sub == Some(s) {
                                    Self::apply_local_nba_to_map(
                                        caller_locals,
                                        slot,
                                        slice,
                                        four_state,
                                        &value,
                                    );
                                }
                            }
                        }
                    }
                } else {
                    let proc_rt = &mut self.procs[pid.0 as usize];
                    if proc_rt.active_call_id == call_id {
                        Self::apply_local_nba_to_map(
                            &mut proc_rt.locals,
                            slot,
                            slice,
                            four_state,
                            &value,
                        );
                    } else {
                        for frame in proc_rt.stack.iter_mut().rev() {
                            if let Frame::CallReturn {
                                caller_call_id,
                                caller_locals,
                                ..
                            } = frame
                            {
                                if *caller_call_id == call_id {
                                    Self::apply_local_nba_to_map(
                                        caller_locals,
                                        slot,
                                        slice,
                                        four_state,
                                        &value,
                                    );
                                    break;
                                }
                            }
                        }
                    }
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
        if self.finished {
            return Ok(());
        }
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
                    if self.finished {
                        return Ok(());
                    }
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
                    if self.finished {
                        return Ok(());
                    }
                }
                Ok(())
            }
            _ => self.apply_blocking_hvl_lhs(pid, lhs, SimValue::Logic(val.clone()), attr, sink),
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
        let _ = self.commit_signal_write_attr_changed(sig, val, attrs, sink)?;
        Ok(())
    }

    fn commit_signal_write_attr_changed(
        &mut self,
        sig: SignalId,
        val: &Logic4,
        attrs: &[PendingWriteAttr],
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        let prev = self
            .state
            .read(sig.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
        let changed = self
            .state
            .write(sig.0 as usize, val)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
        if !changed {
            return Ok(false);
        }
        let next = self
            .state
            .read(sig.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
        self.notify_signal_change_attr(sig, &prev, &next, attrs, sink)?;
        Ok(true)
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
            self.emit_trace_time(self.current_time, sink)?;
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

        // Update clocking block input histories and fire matching clocking block events.
        if !self.design.clockings.is_empty() {
            self.on_signal_change_clockings(sig, prev_lsb, next_lsb, next);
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
        let old_evs = std::mem::take(&mut self.procs[pid.0 as usize].waiting_events);
        for (ev_id, is_trig) in old_evs {
            if let Some(ev) = self.hvl.events.get_mut(ev_id as usize) {
                if is_trig {
                    ev.triggered_waiters.retain(|&p| p != pid);
                } else {
                    ev.edge_waiters.retain(|&p| p != pid);
                }
            }
        }
        let old_cbs = std::mem::take(&mut self.procs[pid.0 as usize].waiting_clockings);
        for cb in old_cbs {
            if let Some(bucket) = self.hvl.clocking_waiters.get_mut(cb.0 as usize) {
                bucket.retain(|&p| p != pid);
            }
        }
        if let Some(sem_h) = self.procs[pid.0 as usize].waiting_sem.take() {
            if let Some(HeapObject::Semaphore { waiters, .. }) = self.hvl.get_object_mut(sem_h) {
                waiters.retain(|&(p, _)| p != pid);
            }
        }
        if let Some(mbx_h) = self.procs[pid.0 as usize].waiting_mbx.take() {
            if let Some(HeapObject::Mailbox {
                put_waiters,
                get_waiters,
                ..
            }) = self.hvl.get_object_mut(mbx_h)
            {
                put_waiters.retain(|(p, _)| *p != pid);
                get_waiters.retain(|&(p, _)| p != pid);
            }
        }
        self.procs[pid.0 as usize].waiting_wait_fork = false;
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
            let raw = self.eval_stmt_expr(pid, s, sink)?;
            if self.finished {
                return Ok(());
            }
            let Some(v) = raw.to_i128() else {
                return Ok(());
            };
            v
        } else {
            lo
        };
        let finish_addr = if let Some(f) = finish {
            let raw = self.eval_stmt_expr(pid, f, sink)?;
            if self.finished {
                return Ok(());
            }
            let Some(v) = raw.to_i128() else {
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

    // -------------------------------------------------------------------------
    // v0.4.0 Simulation-Only SV/HVL Runtime
    // -------------------------------------------------------------------------

    fn init_hvl_declarations(&mut self, sink: &mut dyn TraceSink) -> SimResult<()> {
        // Use a temporary scratch process if needed when design has no processes.
        let scratch_needed = self.procs.is_empty()
            && (self.design.hvl_vars.iter().any(|v| v.init.is_some())
                || self
                    .design
                    .classes
                    .iter()
                    .any(|c| c.static_fields.iter().any(|f| f.init.is_some())));
        if scratch_needed {
            self.procs.push(ProcRuntime {
                domain: ExecDomain::Behavioral,
                stack: Vec::new(),
                locals: BTreeMap::new(),
                hvl_locals: BTreeMap::new(),
                local_cells: BTreeMap::new(),
                current_this: None,
                waiting: Vec::new(),
                waiting_arrays: Vec::new(),
                waiting_events: Vec::new(),
                waiting_clockings: Vec::new(),
                waiting_sem: None,
                waiting_mbx: None,
                waiting_wait_fork: false,
                mailbox_delivered: None,
                parent_pid: None,
                fork_group: None,
                active_children: Vec::new(),
                current_sub: None,
                active_call_id: None,
                next_call_id: 1,
                queued: false,
                done: true,
                branch_stack: Vec::new(),
                current_stmt: None,
            });
        }
        let pid = ProcessId(0);
        let static_inits: Vec<(ClassId, u32, HvlType, SimExpr)> = self
            .design
            .classes
            .iter()
            .flat_map(|cls| {
                cls.static_fields
                    .iter()
                    .enumerate()
                    .filter_map(move |(i, f)| {
                        f.init
                            .as_ref()
                            .map(|e| (cls.id, i as u32, f.ty.clone(), e.clone()))
                    })
            })
            .collect();
        for (cid, fidx, ty, expr) in static_inits {
            let val = self.eval_hvl_expr(pid, &expr, None, sink)?;
            let coerced = Self::coerce_sim_value(val, &ty);
            self.hvl.static_props.insert((cid, fidx), coerced);
        }
        let var_inits: Vec<(HvlVarId, HvlType, SimExpr)> = self
            .design
            .hvl_vars
            .iter()
            .filter_map(|v| v.init.as_ref().map(|e| (v.id, v.ty.clone(), e.clone())))
            .collect();
        for (vid, ty, expr) in var_inits {
            let val = self.eval_hvl_expr(pid, &expr, None, sink)?;
            let coerced = Self::coerce_sim_value(val, &ty);
            if let Some(slot) = self.hvl.vars.get_mut(vid.0 as usize) {
                *slot = coerced;
            }
        }
        Ok(())
    }

    fn snapshot_clocking_preponed(&mut self) {
        for (cb_idx, cb) in self.design.clockings.iter().enumerate() {
            let Some(preponed) = self.hvl.clocking_preponed.get_mut(cb_idx) else {
                continue;
            };
            for (name, cs) in &cb.signals {
                if cs.is_input {
                    if let Some(v) = self.state.read(cs.target.0 as usize) {
                        preponed.insert(name.clone(), v);
                    }
                }
            }
        }
    }

    fn on_signal_change_clockings(
        &mut self,
        sig: SignalId,
        prev_lsb: Bit4,
        next_lsb: Bit4,
        next: &Logic4,
    ) {
        let cb_count = self.design.clockings.len();
        let mut fired_cbs = Vec::new();
        for cb_idx in 0..cb_count {
            let cb = &self.design.clockings[cb_idx];
            // Record history for any clocking input bound to `sig`.
            for (name, cs) in &cb.signals {
                if cs.is_input && cs.target == sig {
                    if let Some(hist_map) = self.hvl.clocking_history.get_mut(cb_idx) {
                        let dq = hist_map.entry(name.clone()).or_default();
                        if dq.back().is_some_and(|(t, _)| *t == self.current_time) {
                            if let Some(last) = dq.back_mut() {
                                last.1 = next.clone();
                            }
                        } else {
                            dq.push_back((self.current_time, next.clone()));
                            while dq.len() > 64 {
                                let _ = dq.pop_front();
                            }
                        }
                    }
                }
            }
            // Check whether this signal transition triggers the clocking event.
            if cb
                .event
                .iter()
                .any(|ev| ev.signal == sig && edge_matches(ev.edge, prev_lsb, next_lsb))
            {
                fired_cbs.push(ClockingId(cb_idx as u32));
            }
        }

        for cb_id in fired_cbs {
            let cb_idx = cb_id.0 as usize;
            let sig_specs: Vec<(String, SignalId, ClockingSkew)> = self.design.clockings[cb_idx]
                .signals
                .iter()
                .filter(|(_, cs)| cs.is_input)
                .map(|(n, cs)| (n.clone(), cs.target, cs.input_skew))
                .collect();
            for (name, target, skew) in sig_specs {
                let sampled_val = match skew {
                    ClockingSkew::Step1 => self
                        .hvl
                        .clocking_preponed
                        .get(cb_idx)
                        .and_then(|m| m.get(&name))
                        .cloned()
                        .or_else(|| self.state.read(target.0 as usize))
                        .unwrap_or_else(|| Logic4::all_x(1, false)),
                    ClockingSkew::Zero => self
                        .state
                        .read(target.0 as usize)
                        .unwrap_or_else(|| Logic4::all_x(1, false)),
                    ClockingSkew::Ticks(n) => {
                        let sample_t = self.current_time.saturating_sub(n);
                        self.hvl
                            .clocking_history
                            .get(cb_idx)
                            .and_then(|m| m.get(&name))
                            .and_then(|dq| {
                                dq.iter()
                                    .rev()
                                    .find(|(t, _)| *t <= sample_t)
                                    .or_else(|| dq.front())
                                    .map(|(_, v)| v.clone())
                            })
                            .or_else(|| self.state.read(target.0 as usize))
                            .unwrap_or_else(|| Logic4::all_x(1, false))
                    }
                };
                if let Some(sampled_map) = self.hvl.clocking_sampled.get_mut(cb_idx) {
                    sampled_map.insert(name, sampled_val);
                }
            }
            let waiters = self
                .hvl
                .clocking_waiters
                .get_mut(cb_idx)
                .map(std::mem::take)
                .unwrap_or_default();
            for wpid in waiters {
                self.clear_waiters(wpid);
                self.wake_process_now(wpid);
            }
        }
    }

    fn register_clocking_waiter(&mut self, pid: ProcessId, cb: ClockingId) {
        self.clear_waiters(pid);
        if let Some(bucket) = self.hvl.clocking_waiters.get_mut(cb.0 as usize) {
            bucket.push(pid);
        }
        self.procs[pid.0 as usize].waiting_clockings.push(cb);
    }

    fn wake_process_now(&mut self, pid: ProcessId) {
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

    fn schedule_clocking_drive(
        &mut self,
        pid: ProcessId,
        cb_id: ClockingId,
        sig_name: &str,
        val: &Logic4,
        attr: Option<&PendingWriteAttr>,
    ) -> SimResult<()> {
        let cs = self
            .design
            .clocking(cb_id)
            .and_then(|cb| cb.signals.get(sig_name))
            .cloned()
            .ok_or_else(|| {
                SimError::Runtime(format!(
                    "unknown clocking output signal '{sig_name}' on clocking block {}",
                    cb_id.0
                ))
            })?;
        if !cs.is_output {
            return Err(SimError::Runtime(format!(
                "cannot drive input-only clocking signal '{sig_name}'"
            )));
        }
        let target_sig = cs.target;
        let coerced = self.design.signal(target_sig).map_or_else(
            || val.clone(),
            |decl| coerce_logic4(val, decl.width, decl.signed, decl.four_state),
        );
        match cs.output_skew {
            ClockingSkew::Zero | ClockingSkew::Step1 => {
                // IEEE 1800-2023 §14.16: default #0 clocking drive updates in NBA/Re-NBA region.
                self.wheel
                    .entry(self.current_time)
                    .or_default()
                    .nba_updates
                    .push(NbaUpdate {
                        driver: pid.0,
                        target: NbaTarget::Signal {
                            sig: target_sig,
                            slice: None,
                        },
                        value: coerced,
                        attr: attr.cloned().map(Box::new),
                    });
            }
            ClockingSkew::Ticks(d) => {
                let target_t = self.current_time.saturating_add(d);
                self.wheel
                    .entry(target_t)
                    .or_default()
                    .delayed_clocking_drives
                    .push((target_sig, coerced));
            }
        }
        Ok(())
    }

    fn exec_fork(&mut self, parent: ProcessId, kind: ForkKind, branches: Vec<Stmt>) {
        if branches.is_empty() {
            return;
        }
        let fg_id = self.hvl.next_fork_group;
        self.hvl.next_fork_group = self.hvl.next_fork_group.wrapping_add(1);
        let parent_idx = parent.0 as usize;
        let parent_locals = self.procs[parent_idx].locals.clone();
        let parent_hvl_locals = self.procs[parent_idx].hvl_locals.clone();
        let parent_local_cells = self.procs[parent_idx].local_cells.clone();
        let parent_this = self.procs[parent_idx].current_this;
        let parent_sub = self.procs[parent_idx].current_sub;
        let parent_call_id = self.procs[parent_idx].active_call_id;

        let count = branches.len();
        let mut child_pids = Vec::with_capacity(count);
        for branch in branches {
            let child_pid = ProcessId(self.procs.len() as u32);
            self.procs.push(ProcRuntime {
                domain: ExecDomain::Behavioral,
                stack: vec![Frame::Seq {
                    stmts: vec![branch],
                    idx: 0,
                }],
                locals: parent_locals.clone(),
                hvl_locals: parent_hvl_locals.clone(),
                local_cells: parent_local_cells.clone(),
                current_this: parent_this,
                waiting: Vec::new(),
                waiting_arrays: Vec::new(),
                waiting_events: Vec::new(),
                waiting_clockings: Vec::new(),
                waiting_sem: None,
                waiting_mbx: None,
                waiting_wait_fork: false,
                mailbox_delivered: None,
                parent_pid: Some(parent),
                fork_group: Some(fg_id),
                active_children: Vec::new(),
                current_sub: parent_sub,
                active_call_id: parent_call_id,
                next_call_id: 1,
                queued: true,
                done: false,
                branch_stack: Vec::new(),
                current_stmt: None,
            });
            child_pids.push(child_pid);
            self.wheel
                .entry(self.current_time)
                .or_default()
                .active_procs
                .push_back(child_pid);
        }
        self.procs[parent_idx].active_children.extend(child_pids);
        self.hvl.fork_groups.insert(
            fg_id,
            ForkGroupState {
                parent,
                kind,
                remaining: count,
                parent_resumed: kind == ForkKind::JoinNone,
            },
        );
    }

    fn fork_parent_should_suspend(&self, parent: ProcessId) -> bool {
        self.hvl
            .fork_groups
            .values()
            .any(|fg| fg.parent == parent && !fg.parent_resumed)
    }

    fn on_process_done(&mut self, pid: ProcessId) {
        let idx = pid.0 as usize;
        let fg_opt = self.procs[idx].fork_group.take();
        let parent_opt = self.procs[idx].parent_pid;
        if let Some(fg_id) = fg_opt {
            let wake_parent = if let Some(fg) = self.hvl.fork_groups.get_mut(&fg_id) {
                fg.remaining = fg.remaining.saturating_sub(1);
                let should_resume = !fg.parent_resumed
                    && match fg.kind {
                        ForkKind::Join => fg.remaining == 0,
                        ForkKind::JoinAny => true,
                        ForkKind::JoinNone => false,
                    };
                if should_resume {
                    fg.parent_resumed = true;
                    Some(fg.parent)
                } else {
                    None
                }
            } else {
                None
            };
            if let Some(parent) = wake_parent {
                self.wake_process_now(parent);
            }
            if self
                .hvl
                .fork_groups
                .get(&fg_id)
                .is_some_and(|fg| fg.remaining == 0)
            {
                self.hvl.fork_groups.remove(&fg_id);
            }
        }
        if let Some(parent) = parent_opt {
            let pidx = parent.0 as usize;
            self.procs[pidx].active_children.retain(|&c| c != pid);
            if self.procs[pidx].waiting_wait_fork && self.procs[pidx].active_children.is_empty() {
                self.procs[pidx].waiting_wait_fork = false;
                self.wake_process_now(parent);
            }
        }
    }

    fn disable_fork_children(&mut self, parent: ProcessId) {
        let children = std::mem::take(&mut self.procs[parent.0 as usize].active_children);
        for child in children {
            self.disable_process_recursive(child);
        }
        if self.procs[parent.0 as usize].waiting_wait_fork {
            self.procs[parent.0 as usize].waiting_wait_fork = false;
            self.wake_process_now(parent);
        }
    }

    fn disable_process_recursive(&mut self, pid: ProcessId) {
        let idx = pid.0 as usize;
        if self.procs[idx].done {
            return;
        }
        let grand_children = std::mem::take(&mut self.procs[idx].active_children);
        for gc in grand_children {
            self.disable_process_recursive(gc);
        }
        self.clear_waiters(pid);
        self.procs[idx].done = true;
        self.procs[idx].queued = false;
        self.procs[idx].stack.clear();
        for slot in self.wheel.values_mut() {
            slot.active_procs.retain(|&p| p != pid);
            slot.inactive_procs.retain(|&p| p != pid);
        }
        self.on_process_done(pid);
    }

    fn trigger_event_id(&mut self, ev_id: u32) {
        let (edge_w, trig_w) = if let Some(ev) = self.hvl.events.get_mut(ev_id as usize) {
            ev.last_triggered = Some(self.current_time);
            (
                std::mem::take(&mut ev.edge_waiters),
                std::mem::take(&mut ev.triggered_waiters),
            )
        } else {
            return;
        };
        for wpid in edge_w.into_iter().chain(trig_w) {
            self.clear_waiters(wpid);
            self.wake_process_now(wpid);
        }
    }

    fn exec_dynamic_event_wait(
        &mut self,
        pid: ProcessId,
        items: Vec<DynWaitItem>,
        body: Stmt,
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        let mut sig_events = Vec::new();
        let mut named_events = Vec::new();
        let mut clockings = Vec::new();
        for item in items {
            match item {
                DynWaitItem::Signal(s) => sig_events.push(s),
                DynWaitItem::NamedEvent(ev_expr) => {
                    let ev_val = self.eval_hvl_expr(pid, &ev_expr, None, sink)?;
                    if self.finished {
                        return Ok(true);
                    }
                    if let SimValue::Event(Some(ev_id)) = ev_val {
                        named_events.push(ev_id);
                    } else {
                        return Err(SimError::Runtime(
                            "attempted to wait on a null event handle".to_string(),
                        ));
                    }
                }
                DynWaitItem::Clocking(cb) => clockings.push(cb),
                DynWaitItem::VifClocking { vif, clocking } => {
                    let vv = self.eval_hvl_expr(pid, &vif, None, sink)?;
                    if self.finished {
                        return Ok(true);
                    }
                    let SimValue::Vif(Some(scope_raw)) = vv else {
                        return Err(SimError::Runtime(format!(
                            "null virtual interface dereference waiting on '@(vif.{clocking})'"
                        )));
                    };
                    let cb_id = self
                        .design
                        .interface_info(crate::ir::ScopeId(scope_raw))
                        .and_then(|info| info.clockings.get(&clocking).copied())
                        .ok_or_else(|| {
                            SimError::Runtime(format!(
                                "clocking block '{clocking}' not found on virtual interface"
                            ))
                        })?;
                    clockings.push(cb_id);
                }
                DynWaitItem::VifSignal { vif, member, edge } => {
                    let vv = self.eval_hvl_expr(pid, &vif, None, sink)?;
                    if self.finished {
                        return Ok(true);
                    }
                    let SimValue::Vif(Some(scope_raw)) = vv else {
                        return Err(SimError::Runtime(format!(
                            "null virtual interface dereference waiting on 'vif.{member}'"
                        )));
                    };
                    let scope_id = crate::ir::ScopeId(scope_raw);
                    if let Some(sig_id) = self
                        .design
                        .interface_info(scope_id)
                        .and_then(|info| info.signals.get(&member).copied())
                    {
                        sig_events.push(SensitivityItem {
                            signal: sig_id,
                            edge,
                        });
                    } else if let Some(hvl_id) = self
                        .design
                        .interface_info(scope_id)
                        .and_then(|info| info.hvl_vars.get(&member).copied())
                    {
                        if let Some(SimValue::Event(Some(ev_id))) =
                            self.hvl.vars.get(hvl_id.0 as usize).copied_event()
                        {
                            named_events.push(ev_id);
                        }
                    } else {
                        return Err(SimError::Runtime(format!(
                            "signal or event '{member}' not found on virtual interface"
                        )));
                    }
                }
            }
        }
        let idx = pid.0 as usize;
        self.procs[idx].stack.push(Frame::Seq {
            stmts: vec![body],
            idx: 0,
        });
        if let Some(sub) = self.procs[idx].current_sub {
            self.save_proc_static_locals(pid, sub);
        }
        self.clear_waiters(pid);
        for ev in &sig_events {
            if let Some(bucket) = self.waiters.get_mut(ev.signal.0 as usize) {
                bucket.push((pid, ev.edge));
            }
        }
        self.procs[idx].waiting = sig_events;
        for ev_id in named_events {
            if let Some(ev) = self.hvl.events.get_mut(ev_id as usize) {
                ev.edge_waiters.push(pid);
            }
            self.procs[idx].waiting_events.push((ev_id, false));
        }
        for cb_id in clockings {
            if let Some(bucket) = self.hvl.clocking_waiters.get_mut(cb_id.0 as usize) {
                bucket.push(pid);
            }
            self.procs[idx].waiting_clockings.push(cb_id);
        }
        Ok(true)
    }

    fn suspend_on_wait_cond(
        &mut self,
        pid: ProcessId,
        cond: SimExpr,
        body: Stmt,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        let mut sig_reads = Vec::new();
        cond.collect_reads(&mut sig_reads);
        sig_reads.sort_unstable();
        sig_reads.dedup();
        let mut arr_reads = Vec::new();
        cond.collect_array_reads(&mut arr_reads);
        arr_reads.sort_unstable();
        arr_reads.dedup();
        let mut trig_events = Vec::new();
        self.collect_triggered_events(pid, &cond, &mut trig_events, sink)?;
        let mut vif_sigs = Vec::new();
        self.collect_vif_read_signals(pid, &cond, &mut vif_sigs, sink)?;
        for s in vif_sigs {
            if !sig_reads.contains(&s) {
                sig_reads.push(s);
            }
        }

        let idx = pid.0 as usize;
        self.procs[idx].stack.push(Frame::WaitCond { cond, body });
        if let Some(sub) = self.procs[idx].current_sub {
            self.save_proc_static_locals(pid, sub);
        }
        let events: Vec<SensitivityItem> = sig_reads
            .into_iter()
            .map(|signal| SensitivityItem {
                signal,
                edge: EdgeKind::Any,
            })
            .collect();
        self.register_waiters(pid, events, arr_reads);
        for ev_id in trig_events {
            if let Some(ev) = self.hvl.events.get_mut(ev_id as usize) {
                ev.triggered_waiters.push(pid);
            }
            self.procs[idx].waiting_events.push((ev_id, true));
        }
        Ok(())
    }

    fn collect_triggered_events(
        &mut self,
        pid: ProcessId,
        expr: &SimExpr,
        out: &mut Vec<u32>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        match expr {
            SimExpr::EventTriggered(inner) => {
                if let SimValue::Event(Some(ev_id)) = self.eval_hvl_expr(pid, inner, None, sink)? {
                    if !out.contains(&ev_id) {
                        out.push(ev_id);
                    }
                }
            }
            SimExpr::Unary { arg, .. }
            | SimExpr::Resize { arg, .. }
            | SimExpr::CastSign { arg, .. }
            | SimExpr::CastFourState { arg, .. } => {
                self.collect_triggered_events(pid, arg, out, sink)?;
            }
            SimExpr::Binary { lhs, rhs, .. } | SimExpr::HvlCmp { lhs, rhs, .. } => {
                self.collect_triggered_events(pid, lhs, out, sink)?;
                self.collect_triggered_events(pid, rhs, out, sink)?;
            }
            SimExpr::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => {
                self.collect_triggered_events(pid, cond, out, sink)?;
                self.collect_triggered_events(pid, then_val, out, sink)?;
                self.collect_triggered_events(pid, else_val, out, sink)?;
            }
            _ => {}
        }
        Ok(())
    }

    fn collect_vif_read_signals(
        &mut self,
        pid: ProcessId,
        expr: &SimExpr,
        out: &mut Vec<SignalId>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        match expr {
            SimExpr::VifMemberRead { vif, member } => {
                if let SimValue::Vif(Some(sc)) = self.eval_hvl_expr(pid, vif, None, sink)? {
                    if let Some(sig) = self
                        .design
                        .interface_info(crate::ir::ScopeId(sc))
                        .and_then(|info| info.signals.get(member).copied())
                    {
                        out.push(sig);
                    }
                }
            }
            SimExpr::Unary { arg, .. }
            | SimExpr::Slice { base: arg, .. }
            | SimExpr::Resize { arg, .. }
            | SimExpr::CastSign { arg, .. }
            | SimExpr::CastFourState { arg, .. } => {
                self.collect_vif_read_signals(pid, arg, out, sink)?;
            }
            SimExpr::Binary { lhs, rhs, .. } | SimExpr::HvlCmp { lhs, rhs, .. } => {
                self.collect_vif_read_signals(pid, lhs, out, sink)?;
                self.collect_vif_read_signals(pid, rhs, out, sink)?;
            }
            SimExpr::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => {
                self.collect_vif_read_signals(pid, cond, out, sink)?;
                self.collect_vif_read_signals(pid, then_val, out, sink)?;
                self.collect_vif_read_signals(pid, else_val, out, sink)?;
            }
            _ => {}
        }
        Ok(())
    }

    fn read_local_sim_value(&self, pid: ProcessId, slot: LocalSlot) -> Option<SimValue> {
        let p = &self.procs[pid.0 as usize];
        if let Some(&cell_id) = p.local_cells.get(&slot) {
            return self.hvl.cells.get(cell_id as usize).cloned();
        }
        if let Some(v) = p.hvl_locals.get(&slot) {
            return Some(v.clone());
        }
        p.locals.get(&slot).cloned().map(SimValue::Logic)
    }

    fn write_local_sim_value(
        &mut self,
        pid: ProcessId,
        slot: LocalSlot,
        val: SimValue,
        alloc_fresh_cell: bool,
    ) {
        let idx = pid.0 as usize;
        if alloc_fresh_cell {
            let cell_id = self.hvl.alloc_cell(val);
            self.procs[idx].local_cells.insert(slot, cell_id);
            return;
        }
        if let Some(&cell_id) = self.procs[idx].local_cells.get(&slot) {
            if let Some(c) = self.hvl.cells.get_mut(cell_id as usize) {
                *c = val;
            }
            return;
        }
        if matches!(val, SimValue::Logic(_)) && !self.procs[idx].hvl_locals.contains_key(&slot) {
            self.procs[idx].locals.insert(slot, val.to_logic());
        } else {
            self.procs[idx].hvl_locals.insert(slot, val);
        }
    }

    fn coerce_sim_value(val: SimValue, ty: &HvlType) -> SimValue {
        match ty {
            HvlType::Packed {
                width,
                signed,
                four_state,
            } => {
                let l = val.to_logic();
                SimValue::Logic(coerce_logic4(&l, *width, *signed, *four_state))
            }
            HvlType::String => SimValue::Str(val.to_sv_string()),
            HvlType::Event => match val {
                SimValue::Event(_) => val,
                _ => SimValue::Event(None),
            },
            HvlType::VirtualInterface { .. } => match val {
                SimValue::Vif(_) => val,
                _ => SimValue::Vif(None),
            },
            HvlType::Semaphore | HvlType::Mailbox | HvlType::Class(_) => match val {
                SimValue::Handle(_) => val,
                _ => SimValue::Handle(None),
            },
            HvlType::Queue(elem_ty) | HvlType::DynArray(elem_ty) => match val {
                SimValue::Seq(items) => SimValue::Seq(
                    items
                        .into_iter()
                        .map(|v| Self::coerce_sim_value(v, elem_ty))
                        .collect(),
                ),
                _ => SimValue::Seq(Vec::new()),
            },
            HvlType::AssocArray { elem, .. } => match val {
                SimValue::Assoc(map) => SimValue::Assoc(
                    map.into_iter()
                        .map(|(k, v)| (k, Self::coerce_sim_value(v, elem)))
                        .collect(),
                ),
                _ => SimValue::Assoc(BTreeMap::new()),
            },
            HvlType::Void => val,
            HvlType::Real => SimValue::from_f64(val.as_f64()),
            HvlType::Chandle => match val {
                SimValue::Chandle(_) => val,
                SimValue::Handle(None) | SimValue::Vif(None) | SimValue::Event(None) => {
                    SimValue::Chandle(0)
                }
                _ => SimValue::Chandle(val.to_logic().to_two_state().to_u64().unwrap_or(0)),
            },
        }
    }

    fn read_hvl_lhs(
        &mut self,
        pid: ProcessId,
        target: &LhsTarget,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        match target {
            LhsTarget::Signal(_)
            | LhsTarget::SignalSlice { .. }
            | LhsTarget::ArrayElem { .. }
            | LhsTarget::Concat(_) => Ok(SimValue::Logic(self.read_lhs_value(pid, target, sink)?)),
            LhsTarget::Local(slot) | LhsTarget::HvlLocal(slot) => self
                .read_local_sim_value(pid, *slot)
                .ok_or_else(|| SimError::Runtime(format!("uninitialized local slot {}", slot.0))),
            LhsTarget::LocalSlice {
                slot, lo, width, ..
            } => {
                let base = self
                    .read_local_sim_value(pid, *slot)
                    .ok_or_else(|| {
                        SimError::Runtime(format!("uninitialized local slot {}", slot.0))
                    })?
                    .to_logic();
                Ok(SimValue::Logic(base.slice(*lo, *width)))
            }
            LhsTarget::HvlVar(vid) => self
                .hvl
                .vars
                .get(vid.0 as usize)
                .cloned()
                .ok_or_else(|| SimError::Runtime(format!("invalid HVL variable id {}", vid.0))),
            LhsTarget::ClockingDrive { clocking, signal } => self
                .hvl
                .clocking_sampled
                .get(clocking.0 as usize)
                .and_then(|m| m.get(signal))
                .cloned()
                .map(SimValue::Logic)
                .ok_or_else(|| {
                    SimError::Runtime(format!(
                        "unknown clocking signal '{signal}' on clocking block {}",
                        clocking.0
                    ))
                }),
            LhsTarget::VifMember { vif, member, slice } => {
                let val = self.eval_vif_member_read(pid, vif, member, sink)?;
                if let Some((lo, w)) = *slice {
                    Ok(SimValue::Logic(val.to_logic().slice(lo, w)))
                } else {
                    Ok(val)
                }
            }
            LhsTarget::VifClockingDrive {
                vif,
                clocking,
                signal,
            } => self.eval_vif_clocking_read(pid, vif, clocking, signal, sink),
            LhsTarget::Field {
                obj,
                field_idx,
                slice,
                ..
            } => {
                let ov = self.eval_hvl_expr(pid, obj, None, sink)?;
                let SimValue::Handle(Some(h)) = ov else {
                    return Err(SimError::Runtime(
                        "null object handle dereference reading class property".to_string(),
                    ));
                };
                let field_val = match self.hvl.get_object(h) {
                    Some(HeapObject::Class { fields, .. }) => {
                        fields.get(*field_idx as usize).cloned().ok_or_else(|| {
                            SimError::Runtime(format!("invalid class field index {field_idx}"))
                        })?
                    }
                    _ => {
                        return Err(SimError::Runtime(format!(
                            "handle {h} is not a class instance"
                        )));
                    }
                };
                if let Some((lo, w)) = *slice {
                    Ok(SimValue::Logic(field_val.to_logic().slice(lo, w)))
                } else {
                    Ok(field_val)
                }
            }
            LhsTarget::StaticField {
                class_id,
                field_idx,
                slice,
            } => {
                let val = self
                    .hvl
                    .static_props
                    .get(&(*class_id, *field_idx))
                    .cloned()
                    .ok_or_else(|| {
                        SimError::Runtime(format!(
                            "invalid static property ({}, {})",
                            class_id.0, field_idx
                        ))
                    })?;
                if let Some((lo, w)) = *slice {
                    Ok(SimValue::Logic(val.to_logic().slice(lo, w)))
                } else {
                    Ok(val)
                }
            }
            LhsTarget::ContainerElem {
                container,
                index,
                elem_ty,
                key_is_string,
            } => {
                let cont = self.read_hvl_lhs(pid, container, sink)?;
                let q_len = match &cont {
                    SimValue::Seq(v) => Some(v.len()),
                    _ => None,
                };
                let idx_val = self.eval_hvl_expr(pid, index, q_len, sink)?;
                Ok(Self::index_container_read(
                    &cont,
                    &idx_val,
                    elem_ty,
                    *key_is_string,
                ))
            }
        }
    }

    fn apply_blocking_hvl_lhs(
        &mut self,
        pid: ProcessId,
        lhs: &LhsTarget,
        val: SimValue,
        attr: Option<&PendingWriteAttr>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        match lhs {
            LhsTarget::Signal(_)
            | LhsTarget::SignalSlice { .. }
            | LhsTarget::ArrayElem { .. }
            | LhsTarget::Concat(_) => {
                self.apply_blocking_lhs_attr(pid, lhs, &val.to_logic(), attr, sink)
            }
            LhsTarget::Local(slot) => {
                let idx = pid.0 as usize;
                let four_state = self.design.local_four_state(*slot);
                let lval = val.to_logic();
                if let Some(&cell_id) = self.procs[idx].local_cells.get(slot) {
                    let prev_logic = self.hvl.cells.get(cell_id as usize).map(SimValue::to_logic);
                    let mut updated = if let Some(prev) = prev_logic {
                        lval.resize(prev.width(), lval.is_signed())
                            .with_signed(prev.is_signed())
                    } else {
                        lval
                    };
                    if !four_state {
                        updated = updated.to_two_state();
                    }
                    if let Some(c) = self.hvl.cells.get_mut(cell_id as usize) {
                        *c = SimValue::Logic(updated);
                    }
                    Ok(())
                } else {
                    self.apply_blocking_lhs_attr(pid, lhs, &lval, attr, sink)
                }
            }
            LhsTarget::LocalSlice {
                slot,
                lo,
                width,
                four_state,
            } => {
                let idx = pid.0 as usize;
                let lval = val.to_logic();
                if let Some(&cell_id) = self.procs[idx].local_cells.get(slot) {
                    if let Some(cell) = self.hvl.cells.get_mut(cell_id as usize) {
                        let mut cur = cell.to_logic();
                        cur.write_slice(*lo, *width, &lval);
                        if !*four_state {
                            cur = cur.to_two_state();
                        }
                        *cell = SimValue::Logic(cur);
                        return Ok(());
                    }
                }
                self.apply_blocking_lhs_attr(pid, lhs, &lval, attr, sink)
            }
            LhsTarget::HvlLocal(slot) => {
                self.write_local_sim_value(pid, *slot, val, false);
                Ok(())
            }
            LhsTarget::HvlVar(vid) => {
                let ty = self
                    .design
                    .hvl_var(*vid)
                    .map(|d| d.ty.clone())
                    .ok_or_else(|| {
                        SimError::Runtime(format!("invalid HVL variable id {}", vid.0))
                    })?;
                let coerced = Self::coerce_sim_value(val, &ty);
                if let Some(slot) = self.hvl.vars.get_mut(vid.0 as usize) {
                    *slot = coerced;
                }
                Ok(())
            }
            LhsTarget::ClockingDrive { clocking, signal } => {
                self.schedule_clocking_drive(pid, *clocking, signal, &val.to_logic(), attr)
            }
            LhsTarget::VifMember { vif, member, slice } => {
                let vv = self.eval_hvl_expr(pid, vif, None, sink)?;
                if self.finished {
                    return Ok(());
                }
                let SimValue::Vif(Some(scope_raw)) = vv else {
                    return Err(SimError::Runtime(format!(
                        "null virtual interface dereference writing 'vif.{member}'"
                    )));
                };
                let scope_id = crate::ir::ScopeId(scope_raw);
                if let Some(sig) = self
                    .design
                    .interface_info(scope_id)
                    .and_then(|info| info.signals.get(member).copied())
                {
                    let target = match *slice {
                        Some((lo, width)) => LhsTarget::SignalSlice { sig, lo, width },
                        None => LhsTarget::Signal(sig),
                    };
                    self.apply_blocking_lhs_attr(pid, &target, &val.to_logic(), attr, sink)
                } else if let Some(vid) = self
                    .design
                    .interface_info(scope_id)
                    .and_then(|info| info.hvl_vars.get(member).copied())
                {
                    self.apply_blocking_hvl_lhs(pid, &LhsTarget::HvlVar(vid), val, attr, sink)
                } else {
                    Err(SimError::Runtime(format!(
                        "member '{member}' not found on virtual interface"
                    )))
                }
            }
            LhsTarget::VifClockingDrive {
                vif,
                clocking,
                signal,
            } => {
                let vv = self.eval_hvl_expr(pid, vif, None, sink)?;
                if self.finished {
                    return Ok(());
                }
                let SimValue::Vif(Some(scope_raw)) = vv else {
                    return Err(SimError::Runtime(format!(
                        "null virtual interface dereference driving 'vif.{clocking}.{signal}'"
                    )));
                };
                let cb_id = self
                    .design
                    .interface_info(crate::ir::ScopeId(scope_raw))
                    .and_then(|info| info.clockings.get(clocking).copied())
                    .ok_or_else(|| {
                        SimError::Runtime(format!(
                            "clocking block '{clocking}' not found on virtual interface"
                        ))
                    })?;
                self.schedule_clocking_drive(pid, cb_id, signal, &val.to_logic(), attr)
            }
            LhsTarget::Field {
                obj,
                class_id,
                field_idx,
                slice,
            } => {
                let ov = self.eval_hvl_expr(pid, obj, None, sink)?;
                if self.finished {
                    return Ok(());
                }
                let SimValue::Handle(Some(h)) = ov else {
                    return Err(SimError::Runtime(
                        "null object handle dereference writing class property".to_string(),
                    ));
                };
                let fty = self
                    .design
                    .class(*class_id)
                    .and_then(|c| c.fields.get(*field_idx as usize))
                    .map(|f| f.ty.clone());
                let coerced = match &fty {
                    Some(ty) if slice.is_none() => Self::coerce_sim_value(val, ty),
                    _ => val,
                };
                match self.hvl.get_object_mut(h) {
                    Some(HeapObject::Class { fields, .. }) => {
                        let slot = fields.get_mut(*field_idx as usize).ok_or_else(|| {
                            SimError::Runtime(format!("invalid class field index {field_idx}"))
                        })?;
                        if let Some((lo, w)) = *slice {
                            let mut cur = slot.to_logic();
                            cur.write_slice(lo, w, &coerced.to_logic());
                            if let Some(HvlType::Packed {
                                four_state: false, ..
                            }) = fty
                            {
                                cur = cur.to_two_state();
                            }
                            *slot = SimValue::Logic(cur);
                        } else {
                            *slot = coerced;
                        }
                        Ok(())
                    }
                    _ => Err(SimError::Runtime(format!(
                        "handle {h} is not a class instance"
                    ))),
                }
            }
            LhsTarget::StaticField {
                class_id,
                field_idx,
                slice,
            } => {
                let fty = self
                    .design
                    .class(*class_id)
                    .and_then(|c| c.static_fields.get(*field_idx as usize))
                    .map(|f| f.ty.clone());
                let coerced = match &fty {
                    Some(ty) if slice.is_none() => Self::coerce_sim_value(val, ty),
                    _ => val,
                };
                let slot = self
                    .hvl
                    .static_props
                    .entry((*class_id, *field_idx))
                    .or_insert_with(|| {
                        fty.as_ref()
                            .map_or_else(|| coerced.clone(), HvlType::default_value)
                    });
                if let Some((lo, w)) = *slice {
                    let mut cur = slot.to_logic();
                    cur.write_slice(lo, w, &coerced.to_logic());
                    if let Some(HvlType::Packed {
                        four_state: false, ..
                    }) = fty
                    {
                        cur = cur.to_two_state();
                    }
                    *slot = SimValue::Logic(cur);
                } else {
                    *slot = coerced;
                }
                Ok(())
            }
            LhsTarget::ContainerElem {
                container,
                index,
                elem_ty,
                key_is_string,
            } => {
                let mut cont = self.read_hvl_lhs(pid, container, sink)?;
                if self.finished {
                    return Ok(());
                }
                let q_len = match &cont {
                    SimValue::Seq(v) => Some(v.len()),
                    _ => None,
                };
                let idx_val = self.eval_hvl_expr(pid, index, q_len, sink)?;
                if self.finished {
                    return Ok(());
                }
                let coerced = Self::coerce_sim_value(val, elem_ty);
                match &mut cont {
                    SimValue::Seq(vec) => {
                        if let Some(i) = idx_val.to_logic().to_i128() {
                            if let Ok(u) = usize::try_from(i) {
                                if u < vec.len() {
                                    vec[u] = coerced;
                                }
                            }
                        }
                    }
                    SimValue::Assoc(map) => {
                        if let Some(k) = AssocKey::from_sim_value(&idx_val, *key_is_string) {
                            map.insert(k, coerced);
                        }
                    }
                    SimValue::Str(s) => {
                        if let Some(i) = idx_val.to_logic().to_i128() {
                            if let Ok(u) = usize::try_from(i) {
                                let ch = coerced.to_logic().to_u64().unwrap_or(0) as u8;
                                let mut bytes = s.as_bytes().to_vec();
                                if u < bytes.len() && ch != 0 {
                                    bytes[u] = ch;
                                    *s = String::from_utf8_lossy(&bytes).into_owned();
                                }
                            }
                        }
                    }
                    _ => {}
                }
                self.apply_blocking_hvl_lhs(pid, container, cont, attr, sink)
            }
        }
    }

    fn schedule_nba_hvl_lhs(
        &mut self,
        pid: ProcessId,
        lhs: &LhsTarget,
        val: SimValue,
        attr: Option<&PendingWriteAttr>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<()> {
        match lhs {
            LhsTarget::ClockingDrive { clocking, signal } => {
                self.schedule_clocking_drive(pid, *clocking, signal, &val.to_logic(), attr)
            }
            LhsTarget::VifClockingDrive {
                vif,
                clocking,
                signal,
            } => {
                let vv = self.eval_hvl_expr(pid, vif, None, sink)?;
                if self.finished {
                    return Ok(());
                }
                let SimValue::Vif(Some(scope_raw)) = vv else {
                    return Err(SimError::Runtime(format!(
                        "null virtual interface dereference driving 'vif.{clocking}.{signal}'"
                    )));
                };
                let cb_id = self
                    .design
                    .interface_info(crate::ir::ScopeId(scope_raw))
                    .and_then(|info| info.clockings.get(clocking).copied())
                    .ok_or_else(|| {
                        SimError::Runtime(format!(
                            "clocking block '{clocking}' not found on virtual interface"
                        ))
                    })?;
                self.schedule_clocking_drive(pid, cb_id, signal, &val.to_logic(), attr)
            }
            LhsTarget::VifMember { vif, member, slice } => {
                let vv = self.eval_hvl_expr(pid, vif, None, sink)?;
                if self.finished {
                    return Ok(());
                }
                let SimValue::Vif(Some(scope_raw)) = vv else {
                    return Err(SimError::Runtime(format!(
                        "null virtual interface dereference writing 'vif.{member}'"
                    )));
                };
                let scope_id = crate::ir::ScopeId(scope_raw);
                if let Some(sig) = self
                    .design
                    .interface_info(scope_id)
                    .and_then(|info| info.signals.get(member).copied())
                {
                    let target = match *slice {
                        Some((lo, width)) => LhsTarget::SignalSlice { sig, lo, width },
                        None => LhsTarget::Signal(sig),
                    };
                    self.schedule_nba_lhs(pid, &target, &val.to_logic(), attr, sink)
                } else {
                    self.apply_blocking_hvl_lhs(pid, lhs, val, attr, sink)
                }
            }
            LhsTarget::Signal(_)
            | LhsTarget::SignalSlice { .. }
            | LhsTarget::ArrayElem { .. }
            | LhsTarget::Concat(_) => self.schedule_nba_lhs(pid, lhs, &val.to_logic(), attr, sink),
            _ => self.apply_blocking_hvl_lhs(pid, lhs, val, attr, sink),
        }
    }

    fn eval_vif_member_read(
        &mut self,
        pid: ProcessId,
        vif: &SimExpr,
        member: &str,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        let vv = self.eval_hvl_expr(pid, vif, None, sink)?;
        let SimValue::Vif(Some(scope_raw)) = vv else {
            return Err(SimError::Runtime(format!(
                "null virtual interface dereference reading 'vif.{member}'"
            )));
        };
        let scope_id = crate::ir::ScopeId(scope_raw);
        let info = self.design.interface_info(scope_id).ok_or_else(|| {
            SimError::Runtime(format!("invalid virtual interface scope {scope_raw}"))
        })?;
        if let Some(&sig) = info.signals.get(member) {
            self.state
                .read(sig.0 as usize)
                .map(SimValue::Logic)
                .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))
        } else if let Some(&vid) = info.hvl_vars.get(member) {
            self.hvl
                .vars
                .get(vid.0 as usize)
                .cloned()
                .ok_or_else(|| SimError::Runtime(format!("invalid HVL variable id {}", vid.0)))
        } else {
            Err(SimError::Runtime(format!(
                "member '{member}' not found on virtual interface '{}'",
                info.def_name
            )))
        }
    }

    fn eval_vif_clocking_read(
        &mut self,
        pid: ProcessId,
        vif: &SimExpr,
        clocking: &str,
        signal: &str,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        let vv = self.eval_hvl_expr(pid, vif, None, sink)?;
        let SimValue::Vif(Some(scope_raw)) = vv else {
            return Err(SimError::Runtime(format!(
                "null virtual interface dereference reading 'vif.{clocking}.{signal}'"
            )));
        };
        let cb_id = self
            .design
            .interface_info(crate::ir::ScopeId(scope_raw))
            .and_then(|info| info.clockings.get(clocking).copied())
            .ok_or_else(|| {
                SimError::Runtime(format!(
                    "clocking block '{clocking}' not found on virtual interface"
                ))
            })?;
        self.hvl
            .clocking_sampled
            .get(cb_id.0 as usize)
            .and_then(|m| m.get(signal))
            .cloned()
            .map(SimValue::Logic)
            .ok_or_else(|| {
                SimError::Runtime(format!(
                    "clocking input signal '{signal}' not found on '{clocking}'"
                ))
            })
    }

    fn index_container_read(
        cont: &SimValue,
        idx_val: &SimValue,
        elem_ty: &HvlType,
        key_is_string: bool,
    ) -> SimValue {
        match cont {
            SimValue::Seq(vec) => {
                if let Some(i) = idx_val.to_logic().to_i128() {
                    if let Ok(u) = usize::try_from(i) {
                        if let Some(v) = vec.get(u) {
                            return v.clone();
                        }
                    }
                }
                elem_ty.default_value()
            }
            SimValue::Assoc(map) => AssocKey::from_sim_value(idx_val, key_is_string)
                .and_then(|k| map.get(&k).cloned())
                .unwrap_or_else(|| elem_ty.default_value()),
            SimValue::Str(s) => {
                let b = idx_val
                    .to_logic()
                    .to_i128()
                    .and_then(|i| usize::try_from(i).ok())
                    .and_then(|u| s.as_bytes().get(u).copied())
                    .unwrap_or(0);
                SimValue::Logic(Logic4::from_u64(8, false, u64::from(b)))
            }
            _ => elem_ty.default_value(),
        }
    }

    fn eval_hvl_expr(
        &mut self,
        pid: ProcessId,
        expr: &SimExpr,
        queue_len_ctx: Option<usize>,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        match expr {
            SimExpr::Const(v) => Ok(SimValue::Logic(v.clone())),
            SimExpr::Signal(id) => self
                .state
                .read(id.0 as usize)
                .map(SimValue::Logic)
                .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", id.0))),
            SimExpr::Local(slot) => self
                .read_local_sim_value(pid, *slot)
                .ok_or_else(|| SimError::Runtime(format!("uninitialized local slot {}", slot.0))),
            SimExpr::SysTime => Ok(SimValue::Logic(Logic4::from_u64(
                64,
                false,
                self.current_time,
            ))),
            SimExpr::StrLit(s) => Ok(SimValue::Str(s.clone())),
            SimExpr::RealConst(bits) => Ok(SimValue::Real(*bits)),
            SimExpr::Null => Ok(SimValue::Handle(None)),
            SimExpr::This => Ok(SimValue::Handle(self.procs[pid.0 as usize].current_this)),
            SimExpr::VifConst(scope) => Ok(SimValue::Vif(Some(scope.0))),
            SimExpr::HvlVar(vid) => self
                .hvl
                .vars
                .get(vid.0 as usize)
                .cloned()
                .ok_or_else(|| SimError::Runtime(format!("invalid HVL variable id {}", vid.0))),
            SimExpr::ClockingRead { clocking, signal } => self
                .hvl
                .clocking_sampled
                .get(clocking.0 as usize)
                .and_then(|m| m.get(signal))
                .cloned()
                .map(SimValue::Logic)
                .ok_or_else(|| {
                    SimError::Runtime(format!(
                        "clocking input signal '{signal}' not found on clocking block {}",
                        clocking.0
                    ))
                }),
            SimExpr::VifMemberRead { vif, member } => {
                self.eval_vif_member_read(pid, vif, member, sink)
            }
            SimExpr::VifClockingRead {
                vif,
                clocking,
                signal,
            } => self.eval_vif_clocking_read(pid, vif, clocking, signal, sink),
            SimExpr::FieldRead { obj, field_idx, .. } => {
                let ov = self.eval_hvl_expr(pid, obj, queue_len_ctx, sink)?;
                let SimValue::Handle(Some(h)) = ov else {
                    return Err(SimError::Runtime(
                        "null object handle dereference reading class property".to_string(),
                    ));
                };
                match self.hvl.get_object(h) {
                    Some(HeapObject::Class { fields, .. }) => {
                        fields.get(*field_idx as usize).cloned().ok_or_else(|| {
                            SimError::Runtime(format!("invalid class field index {field_idx}"))
                        })
                    }
                    _ => Err(SimError::Runtime(format!(
                        "handle {h} is not a class instance"
                    ))),
                }
            }
            SimExpr::StaticFieldRead {
                class_id,
                field_idx,
            } => self
                .hvl
                .static_props
                .get(&(*class_id, *field_idx))
                .cloned()
                .ok_or_else(|| {
                    SimError::Runtime(format!(
                        "invalid static property ({}, {})",
                        class_id.0, field_idx
                    ))
                }),
            SimExpr::Unary { op, arg } => {
                let raw = self.eval_hvl_expr(pid, arg, queue_len_ctx, sink)?;
                if let SimValue::Real(bits) = raw {
                    let f = f64::from_bits(bits);
                    return match *op {
                        SimUnaryOp::Plus => Ok(SimValue::from_f64(f)),
                        SimUnaryOp::Neg => Ok(SimValue::from_f64(-f)),
                        SimUnaryOp::LogNot => Ok(SimValue::Logic(Logic4::from_bool(f == 0.0))),
                        _ => Ok(SimValue::Logic(eval_unary_logic(*op, raw.to_logic()))),
                    };
                }
                Ok(SimValue::Logic(eval_unary_logic(*op, raw.to_logic())))
            }
            SimExpr::Binary { op, lhs, rhs } => {
                let a = self.eval_hvl_expr(pid, lhs, queue_len_ctx, sink)?;
                let b = self.eval_hvl_expr(pid, rhs, queue_len_ctx, sink)?;
                if matches!(a, SimValue::Real(_)) || matches!(b, SimValue::Real(_)) {
                    let fa = a.as_f64();
                    let fb = b.as_f64();
                    return match *op {
                        SimBinaryOp::Add => Ok(SimValue::from_f64(fa + fb)),
                        SimBinaryOp::Sub => Ok(SimValue::from_f64(fa - fb)),
                        SimBinaryOp::Mul => Ok(SimValue::from_f64(fa * fb)),
                        SimBinaryOp::Div => Ok(SimValue::from_f64(fa / fb)),
                        SimBinaryOp::Eq | SimBinaryOp::CaseEq => {
                            Ok(SimValue::Logic(Logic4::from_bool((fa - fb).abs() == 0.0)))
                        }
                        SimBinaryOp::Neq | SimBinaryOp::CaseNeq => {
                            Ok(SimValue::Logic(Logic4::from_bool((fa - fb).abs() != 0.0)))
                        }
                        SimBinaryOp::Lt => Ok(SimValue::Logic(Logic4::from_bool(fa < fb))),
                        SimBinaryOp::Le => Ok(SimValue::Logic(Logic4::from_bool(fa <= fb))),
                        SimBinaryOp::Gt => Ok(SimValue::Logic(Logic4::from_bool(fa > fb))),
                        SimBinaryOp::Ge => Ok(SimValue::Logic(Logic4::from_bool(fa >= fb))),
                        SimBinaryOp::LogAnd => {
                            Ok(SimValue::Logic(Logic4::from_bool(fa != 0.0 && fb != 0.0)))
                        }
                        SimBinaryOp::LogOr => {
                            Ok(SimValue::Logic(Logic4::from_bool(fa != 0.0 || fb != 0.0)))
                        }
                        _ => Ok(SimValue::Logic(eval_binary_logic(
                            *op,
                            &a.to_logic(),
                            &b.to_logic(),
                        ))),
                    };
                }
                if matches!(
                    a,
                    SimValue::Str(_)
                        | SimValue::Handle(_)
                        | SimValue::Vif(_)
                        | SimValue::Event(_)
                        | SimValue::Chandle(_)
                ) || matches!(
                    b,
                    SimValue::Str(_)
                        | SimValue::Handle(_)
                        | SimValue::Vif(_)
                        | SimValue::Event(_)
                        | SimValue::Chandle(_)
                ) {
                    return Ok(SimValue::Logic(eval_hvl_cmp(*op, &a, &b)));
                }
                Ok(SimValue::Logic(eval_binary_logic(
                    *op,
                    &a.to_logic(),
                    &b.to_logic(),
                )))
            }
            SimExpr::HvlCmp { op, lhs, rhs } => {
                let a = self.eval_hvl_expr(pid, lhs, queue_len_ctx, sink)?;
                let b = self.eval_hvl_expr(pid, rhs, queue_len_ctx, sink)?;
                Ok(SimValue::Logic(eval_hvl_cmp(*op, &a, &b)))
            }
            SimExpr::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => {
                let cv = self.eval_hvl_expr(pid, cond, queue_len_ctx, sink)?;
                if cv.is_truthy() {
                    self.eval_hvl_expr(pid, then_val, queue_len_ctx, sink)
                } else {
                    self.eval_hvl_expr(pid, else_val, queue_len_ctx, sink)
                }
            }
            SimExpr::Concat(parts) => {
                let mut vals = Vec::with_capacity(parts.len());
                for p in parts {
                    vals.push(self.eval_hvl_expr(pid, p, queue_len_ctx, sink)?.to_logic());
                }
                Ok(SimValue::Logic(Logic4::concat(&vals)))
            }
            SimExpr::StringConcat(parts) => {
                let mut out = String::new();
                for p in parts {
                    let v = self.eval_hvl_expr(pid, p, queue_len_ctx, sink)?;
                    out.push_str(&v.to_sv_string());
                }
                Ok(SimValue::Str(out))
            }
            SimExpr::Replicate { count, expr } => {
                let v = self
                    .eval_hvl_expr(pid, expr, queue_len_ctx, sink)?
                    .to_logic();
                Ok(SimValue::Logic(v.replicate(*count)))
            }
            SimExpr::StringReplicate { count, expr } => {
                let cv = self
                    .eval_hvl_expr(pid, count, queue_len_ctx, sink)?
                    .to_logic();
                let sv = self
                    .eval_hvl_expr(pid, expr, queue_len_ctx, sink)?
                    .to_sv_string();
                let n = cv.to_i128().unwrap_or(0).max(0) as usize;
                Ok(SimValue::Str(sv.repeat(n)))
            }
            SimExpr::Slice { base, lo, width } => {
                let v = self
                    .eval_hvl_expr(pid, base, queue_len_ctx, sink)?
                    .to_logic();
                Ok(SimValue::Logic(v.slice(*lo, *width)))
            }
            SimExpr::DynSelect {
                base,
                index,
                bounds,
                elem_width,
            } => {
                let b = self
                    .eval_hvl_expr(pid, base, queue_len_ctx, sink)?
                    .to_logic();
                let idx_v = self
                    .eval_hvl_expr(pid, index, queue_len_ctx, sink)?
                    .to_logic();
                let Some(idx) = idx_v.to_i128() else {
                    return Ok(SimValue::Logic(Logic4::all_x(*elem_width, false)));
                };
                let (left, right) = *bounds;
                let offset = if left >= right {
                    if idx < right || idx > left {
                        return Ok(SimValue::Logic(Logic4::all_x(*elem_width, false)));
                    }
                    (idx - right) as u32 * *elem_width
                } else {
                    if idx < left || idx > right {
                        return Ok(SimValue::Logic(Logic4::all_x(*elem_width, false)));
                    }
                    (right - idx) as u32 * *elem_width
                };
                Ok(SimValue::Logic(b.slice(offset, *elem_width)))
            }
            SimExpr::Resize { arg, width, signed } => {
                let v = self.eval_hvl_expr(pid, arg, queue_len_ctx, sink)?;
                if matches!(v, SimValue::Logic(_)) {
                    Ok(SimValue::Logic(v.to_logic().resize(*width, *signed)))
                } else {
                    Ok(v)
                }
            }
            SimExpr::CastSign { arg, signed } => {
                let v = self
                    .eval_hvl_expr(pid, arg, queue_len_ctx, sink)?
                    .to_logic();
                Ok(SimValue::Logic(v.with_signed(*signed)))
            }
            SimExpr::CastFourState { arg, four_state } => {
                let v = self
                    .eval_hvl_expr(pid, arg, queue_len_ctx, sink)?
                    .to_logic();
                Ok(SimValue::Logic(if *four_state {
                    v
                } else {
                    v.to_two_state()
                }))
            }
            SimExpr::TriBuf {
                invert_data,
                active_low,
                data,
                enable,
            } => {
                let d = self
                    .eval_hvl_expr(pid, data, queue_len_ctx, sink)?
                    .to_logic();
                let en = self
                    .eval_hvl_expr(pid, enable, queue_len_ctx, sink)?
                    .to_logic();
                let w = d.width();
                let per_bit = en.width() == w;
                let mut out = Logic4::zero(w, false);
                for i in 0..w {
                    let eb = if per_bit { en.bit(i) } else { en.bit(0) };
                    let active = match (*active_low, eb) {
                        (false, Bit4::One) | (true, Bit4::Zero) => Some(true),
                        (false, Bit4::Zero) | (true, Bit4::One) => Some(false),
                        _ => None,
                    };
                    let bit = match active {
                        Some(false) => Bit4::Z,
                        None => Bit4::X,
                        Some(true) => match (d.bit(i), *invert_data) {
                            (Bit4::Zero, false) | (Bit4::One, true) => Bit4::Zero,
                            (Bit4::One, false) | (Bit4::Zero, true) => Bit4::One,
                            (Bit4::X | Bit4::Z, _) => Bit4::X,
                        },
                    };
                    out.set_bit(i, bit);
                }
                Ok(SimValue::Logic(out))
            }
            SimExpr::ArrayRead { array, indices } => {
                let decl =
                    self.design.array(*array).cloned().ok_or_else(|| {
                        SimError::Runtime(format!("invalid array id {}", array.0))
                    })?;
                let mut idx_vals: Option<Vec<i128>> = Some(Vec::with_capacity(indices.len()));
                for idx_e in indices {
                    let v = self
                        .eval_hvl_expr(pid, idx_e, queue_len_ctx, sink)?
                        .to_logic();
                    if let (Some(vec), Some(n)) = (&mut idx_vals, v.to_i128()) {
                        vec.push(n);
                    } else {
                        idx_vals = None;
                    }
                }
                let val = idx_vals
                    .and_then(|v| decl.flat_index(&v))
                    .and_then(|fi| self.state.read_array_elem(array.0, fi))
                    .map_or_else(
                        || default_logic4(decl.elem_width, decl.signed, decl.four_state),
                        |v| v.with_signed(decl.signed),
                    );
                Ok(SimValue::Logic(val))
            }
            SimExpr::Call { sub, args } => {
                self.eval_sync_subroutine(pid, *sub, None, args, 0, sink)
            }
            SimExpr::DpiCall {
                import,
                call_scope,
                args,
            } => self.eval_dpi_call(pid, *import, *call_scope, args, 0, sink),
            SimExpr::MethodCall {
                obj,
                static_class,
                method,
                is_super,
                args,
            } => {
                let receiver_this = if let Some(obj_expr) = obj {
                    let ov = self.eval_hvl_expr(pid, obj_expr, queue_len_ctx, sink)?;
                    let SimValue::Handle(Some(h)) = ov else {
                        return Err(SimError::Runtime(format!(
                            "null object handle dereference calling method '{method}'"
                        )));
                    };
                    Some(h)
                } else {
                    None
                };
                let sub =
                    self.resolve_class_method(receiver_this, *static_class, method, *is_super)?;
                self.eval_sync_subroutine(pid, sub, receiver_this, args, 0, sink)
            }
            SimExpr::VifMethodCall { vif, method, args } => {
                let vv = self.eval_hvl_expr(pid, vif, queue_len_ctx, sink)?;
                let SimValue::Vif(Some(scope_raw)) = vv else {
                    return Err(SimError::Runtime(format!(
                        "null virtual interface dereference calling '{method}'"
                    )));
                };
                let sub = self
                    .design
                    .interface_info(crate::ir::ScopeId(scope_raw))
                    .and_then(|info| info.subroutines.get(method).copied())
                    .ok_or_else(|| {
                        SimError::Runtime(format!(
                            "interface method '{method}' not found on virtual interface"
                        ))
                    })?;
                self.eval_sync_subroutine(pid, sub, None, args, 0, sink)
            }
            SimExpr::NewObject { class_id, args } => {
                self.alloc_and_construct_class(pid, *class_id, args, 0, sink)
            }
            SimExpr::ShallowCopy(src) => {
                let sv = self.eval_hvl_expr(pid, src, queue_len_ctx, sink)?;
                let SimValue::Handle(Some(src_h)) = sv else {
                    return Err(SimError::Runtime(
                        "shallow copy 'new src' requires a non-null class handle".to_string(),
                    ));
                };
                let cloned = self
                    .hvl
                    .get_object(src_h)
                    .cloned()
                    .ok_or_else(|| SimError::Runtime(format!("invalid handle {src_h}")))?;
                let new_h = self.hvl.alloc_object(cloned);
                Ok(SimValue::Handle(Some(new_h)))
            }
            SimExpr::NewDynArray {
                size,
                init_from,
                elem_ty,
            } => {
                let sv = self
                    .eval_hvl_expr(pid, size, queue_len_ctx, sink)?
                    .to_logic();
                let n = sv.to_i128().unwrap_or(0).max(0) as usize;
                let mut vec = vec![elem_ty.default_value(); n];
                if let Some(src_expr) = init_from {
                    let src_val = self.eval_hvl_expr(pid, src_expr, queue_len_ctx, sink)?;
                    if let SimValue::Seq(src_items) = src_val {
                        for (dst, item) in vec.iter_mut().zip(src_items) {
                            *dst = Self::coerce_sim_value(item, elem_ty);
                        }
                    }
                }
                Ok(SimValue::Seq(vec))
            }
            SimExpr::NewSemaphore(key_expr) => {
                let keys = if let Some(ke) = key_expr {
                    self.eval_hvl_expr(pid, ke, queue_len_ctx, sink)?
                        .to_logic()
                        .to_i128()
                        .unwrap_or(0)
                        .max(0) as i64
                } else {
                    0
                };
                let h = self.hvl.alloc_object(HeapObject::Semaphore {
                    keys,
                    waiters: VecDeque::new(),
                });
                Ok(SimValue::Handle(Some(h)))
            }
            SimExpr::NewMailbox(bound_expr) => {
                let bound = if let Some(be) = bound_expr {
                    self.eval_hvl_expr(pid, be, queue_len_ctx, sink)?
                        .to_logic()
                        .to_i128()
                        .unwrap_or(0)
                        .max(0) as usize
                } else {
                    0
                };
                let h = self.hvl.alloc_object(HeapObject::Mailbox {
                    bound,
                    items: VecDeque::new(),
                    put_waiters: VecDeque::new(),
                    get_waiters: VecDeque::new(),
                });
                Ok(SimValue::Handle(Some(h)))
            }
            SimExpr::SeqLit { elems, elem_ty } => {
                let mut out = Vec::with_capacity(elems.len());
                for e in elems {
                    let v = self.eval_hvl_expr(pid, e, queue_len_ctx, sink)?;
                    out.push(Self::coerce_sim_value(v, elem_ty));
                }
                Ok(SimValue::Seq(out))
            }
            SimExpr::QueueConcat { parts, elem_ty } => {
                let mut out = Vec::new();
                for p in parts {
                    let v = self.eval_hvl_expr(pid, p, queue_len_ctx, sink)?;
                    match v {
                        SimValue::Seq(items) => {
                            for item in items {
                                out.push(Self::coerce_sim_value(item, elem_ty));
                            }
                        }
                        single => out.push(Self::coerce_sim_value(single, elem_ty)),
                    }
                }
                Ok(SimValue::Seq(out))
            }
            SimExpr::IndexRead {
                target,
                index,
                elem_ty,
                key_is_string,
            } => {
                let cont = self.eval_hvl_expr(pid, target, queue_len_ctx, sink)?;
                let q_len = match &cont {
                    SimValue::Seq(v) => Some(v.len()),
                    _ => queue_len_ctx,
                };
                let idx_val = self.eval_hvl_expr(pid, index, q_len, sink)?;
                Ok(Self::index_container_read(
                    &cont,
                    &idx_val,
                    elem_ty,
                    *key_is_string,
                ))
            }
            SimExpr::SliceRead { target, lo, hi } => {
                let cont = self.eval_hvl_expr(pid, target, queue_len_ctx, sink)?;
                let SimValue::Seq(vec) = cont else {
                    return Ok(SimValue::Seq(Vec::new()));
                };
                let q_len = Some(vec.len());
                let lo_i = self
                    .eval_hvl_expr(pid, lo, q_len, sink)?
                    .to_logic()
                    .to_i128()
                    .unwrap_or(0);
                let hi_i = self
                    .eval_hvl_expr(pid, hi, q_len, sink)?
                    .to_logic()
                    .to_i128()
                    .unwrap_or(-1);
                if vec.is_empty() || lo_i > hi_i || hi_i < 0 || lo_i >= vec.len() as i128 {
                    return Ok(SimValue::Seq(Vec::new()));
                }
                let start = lo_i.max(0) as usize;
                let end = (hi_i as usize).min(vec.len() - 1);
                Ok(SimValue::Seq(vec[start..=end].to_vec()))
            }
            SimExpr::QueueEnd => {
                let last = queue_len_ctx.map_or(-1i64, |len| (len as i64) - 1);
                Ok(SimValue::Logic(Logic4::from_i64(32, true, last)))
            }
            SimExpr::EventTriggered(inner) => {
                let ev_val = self.eval_hvl_expr(pid, inner, queue_len_ctx, sink)?;
                let triggered = match ev_val {
                    SimValue::Event(Some(ev_id)) => self
                        .hvl
                        .events
                        .get(ev_id as usize)
                        .is_some_and(|e| e.last_triggered == Some(self.current_time)),
                    _ => false,
                };
                Ok(SimValue::Logic(Logic4::from_bool(triggered)))
            }
            SimExpr::BuiltinCall {
                receiver,
                receiver_lhs,
                op,
                args,
            } => self.eval_builtin_call(pid, receiver, receiver_lhs.as_deref(), *op, args, sink),
            SimExpr::Sformatf(args) => {
                let s = self.format_hvl_display(pid, args, sink)?;
                Ok(SimValue::Str(s))
            }
            SimExpr::Cast { dest, dest_ty, src } => {
                let sv = self.eval_hvl_expr(pid, src, queue_len_ctx, sink)?;
                if let Some(casted) = self.try_cast_value(&sv, dest_ty) {
                    self.apply_blocking_hvl_lhs(pid, dest, casted, None, sink)?;
                    Ok(SimValue::Logic(Logic4::from_i64(32, true, 1)))
                } else {
                    Ok(SimValue::Logic(Logic4::from_i64(32, true, 0)))
                }
            }
        }
    }

    fn resolve_class_method(
        &self,
        receiver_this: Option<u32>,
        static_class: ClassId,
        method: &str,
        is_super: bool,
    ) -> SimResult<SubroutineId> {
        if is_super {
            // `frontend` sets `static_class` to the immediate base class of the caller.
            let mut cur = Some(static_class);
            while let Some(cid) = cur {
                if let Some(cdecl) = self.design.class(cid) {
                    if method == "new" {
                        if let Some(ctor) = cdecl.constructor {
                            return Ok(ctor);
                        }
                    } else if let Some(entry) = cdecl.methods.get(method) {
                        return Ok(entry.sub);
                    }
                    cur = cdecl.base;
                } else {
                    break;
                }
            }
            return Err(SimError::Runtime(format!(
                "super method '{method}' not found in base chain of class {}",
                static_class.0
            )));
        }

        // Determine if static_class (or any ancestor) declares `method` as virtual.
        let mut is_virtual = false;
        let mut static_sub: Option<SubroutineId> = None;
        let mut cur = Some(static_class);
        while let Some(cid) = cur {
            if let Some(cdecl) = self.design.class(cid) {
                if let Some(entry) = cdecl.methods.get(method) {
                    if static_sub.is_none() {
                        static_sub = Some(entry.sub);
                    }
                    if entry.is_virtual {
                        is_virtual = true;
                        break;
                    }
                }
                if cdecl.vtable.contains_key(method) {
                    is_virtual = true;
                    break;
                }
                cur = cdecl.base;
            } else {
                break;
            }
        }

        if is_virtual {
            if let Some(h) = receiver_this {
                if let Some(HeapObject::Class { class_id, .. }) = self.hvl.get_object(h) {
                    if let Some(&vsub) = self
                        .design
                        .class(*class_id)
                        .and_then(|c| c.vtable.get(method))
                    {
                        return Ok(vsub);
                    }
                }
            }
        }

        static_sub.ok_or_else(|| {
            SimError::Runtime(format!(
                "method '{method}' not found on class {}",
                static_class.0
            ))
        })
    }

    fn alloc_and_construct_class(
        &mut self,
        pid: ProcessId,
        class_id: ClassId,
        args: &[CallArg],
        depth: usize,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        let cls = self
            .design
            .class(class_id)
            .cloned()
            .ok_or_else(|| SimError::Runtime(format!("invalid class id {}", class_id.0)))?;
        let mut fields = Vec::with_capacity(cls.fields.len());
        for f in &cls.fields {
            let val = if matches!(f.ty, HvlType::Event) {
                SimValue::Event(Some(self.hvl.alloc_event()))
            } else {
                f.ty.default_value()
            };
            fields.push(val);
        }
        let handle = self
            .hvl
            .alloc_object(HeapObject::Class { class_id, fields });

        // Initialize fields with declaration initializers in base-to-derived order.
        let idx = pid.0 as usize;
        let saved_this = self.procs[idx].current_this;
        self.procs[idx].current_this = Some(handle);
        for (fidx, f) in cls.fields.iter().enumerate() {
            if let Some(init_expr) = &f.init {
                let raw = self.eval_hvl_expr(pid, init_expr, None, sink)?;
                let coerced = Self::coerce_sim_value(raw, &f.ty);
                if let Some(HeapObject::Class { fields, .. }) = self.hvl.get_object_mut(handle) {
                    if let Some(slot) = fields.get_mut(fidx) {
                        *slot = coerced;
                    }
                }
            }
        }
        self.procs[idx].current_this = saved_this;

        if let Some(ctor) = cls.constructor {
            let _ = self.eval_sync_subroutine(pid, ctor, Some(handle), args, depth + 1, sink)?;
        } else if let Some(base_id) = cls.base {
            // Walk up to run inherited constructor when derived has no explicit `new`.
            let mut cur = Some(base_id);
            while let Some(bid) = cur {
                if let Some(bcls) = self.design.class(bid).cloned() {
                    if let Some(bctor) = bcls.constructor {
                        let _ = self.eval_sync_subroutine(
                            pid,
                            bctor,
                            Some(handle),
                            args,
                            depth + 1,
                            sink,
                        )?;
                        break;
                    }
                    cur = bcls.base;
                } else {
                    break;
                }
            }
        }
        Ok(SimValue::Handle(Some(handle)))
    }

    fn try_cast_value(&self, src: &SimValue, dest_ty: &HvlType) -> Option<SimValue> {
        match dest_ty {
            HvlType::Class(dest_cls) => match src {
                SimValue::Handle(None) => Some(SimValue::Handle(None)),
                SimValue::Handle(Some(h)) => match self.hvl.get_object(*h) {
                    Some(HeapObject::Class { class_id, .. })
                        if self.design.is_subclass_of(*class_id, *dest_cls) =>
                    {
                        Some(SimValue::Handle(Some(*h)))
                    }
                    _ => None,
                },
                _ => None,
            },
            HvlType::VirtualInterface { .. } => match src {
                SimValue::Vif(_) => Some(src.clone()),
                SimValue::Handle(None) => Some(SimValue::Vif(None)),
                _ => None,
            },
            _ => Some(Self::coerce_sim_value(src.clone(), dest_ty)),
        }
    }

    fn eval_dpi_call(
        &mut self,
        pid: ProcessId,
        import: DpiImportId,
        call_scope: Option<ScopeId>,
        args: &[CallArg],
        depth: usize,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        if depth >= MAX_CALL_DEPTH {
            return Err(SimError::Runtime(format!(
                "DPI-C call depth exceeded {MAX_CALL_DEPTH}"
            )));
        }
        let decl =
            self.design.dpi_import(import).cloned().ok_or_else(|| {
                SimError::Runtime(format!("invalid DPI-C import id {}", import.0))
            })?;
        let dispatcher = self.dpi_dispatcher.clone().ok_or_else(|| {
            SimError::Runtime(format!(
                "DPI-C import '{}' ('{}') invoked with no DPI dispatcher installed; attach a DPI dispatcher via Simulator::set_dpi_dispatcher",
                decl.sv_name, decl.c_name
            ))
        })?;

        let mut dpi_args = Vec::with_capacity(decl.params.len());
        for (p_idx, param) in decl.params.iter().enumerate() {
            let arg_opt = args.get(p_idx);
            let val = match param.dir {
                ParamDir::Input | ParamDir::Inout | ParamDir::Ref => {
                    let sv_val = match arg_opt {
                        Some(arg) if arg.expr.is_some() => {
                            if let Some(e) = &arg.expr {
                                self.eval_hvl_expr(pid, e, None, sink)?
                            } else {
                                param.ty.to_hvl_type().default_value()
                            }
                        }
                        Some(arg) if arg.target.is_some() => {
                            if let Some(t) = &arg.target {
                                self.read_hvl_lhs(pid, t, sink)?
                            } else {
                                param.ty.to_hvl_type().default_value()
                            }
                        }
                        _ => param.ty.to_hvl_type().default_value(),
                    };
                    DpiValue::from_sim_value(&sv_val, &param.ty)
                }
                ParamDir::Output => DpiValue::default_for(&param.ty),
            };
            dpi_args.push(val);
        }

        let effective_scope = decl.scope.or(call_scope);
        let ret_dpi = {
            let mut ctx = DpiContext {
                kernel: self,
                sink,
                current_scope: effective_scope,
                depth,
            };
            dispatcher.call_import(&decl, &mut dpi_args, &mut ctx)?
        };

        for (p_idx, param) in decl.params.iter().enumerate() {
            if matches!(
                param.dir,
                ParamDir::Output | ParamDir::Inout | ParamDir::Ref
            ) {
                if let Some(target) = args.get(p_idx).and_then(|a| a.target.as_ref()) {
                    if let Some(out_dpi) = dpi_args.get(p_idx) {
                        let sv_val = out_dpi.to_sim_value(&param.ty);
                        self.apply_blocking_hvl_lhs(pid, target, sv_val, None, sink)?;
                    }
                }
            }
        }

        Ok(ret_dpi.to_sim_value(&decl.ret_ty))
    }

    fn eval_dpi_export(
        &mut self,
        c_name: &str,
        scope_override: Option<ScopeId>,
        args: &mut [DpiValue],
        depth: usize,
        sink: &mut dyn TraceSink,
    ) -> SimResult<DpiValue> {
        if depth >= MAX_CALL_DEPTH {
            return Err(SimError::Runtime(format!(
                "DPI-C export call depth exceeded {MAX_CALL_DEPTH}"
            )));
        }
        let export_decl = self
            .design
            .dpi_export_by_c_name(c_name, scope_override)
            .cloned()
            .ok_or_else(|| {
                SimError::Runtime(format!(
                    "DPI-C exported function '{c_name}' not found in design"
                ))
            })?;
        let sub_decl = self
            .design
            .subroutine(export_decl.sub)
            .cloned()
            .ok_or_else(|| {
                SimError::Runtime(format!(
                    "DPI-C export '{c_name}' targets invalid subroutine id {}",
                    export_decl.sub.0
                ))
            })?;

        let tmp_pid = ProcessId(self.procs.len() as u32);
        let mut arg_slots = Vec::with_capacity(export_decl.params.len());
        let mut init_locals = BTreeMap::new();
        let mut init_hvl_locals = BTreeMap::new();
        let base_slot = (self.design.local_four_state.len() as u32).saturating_add(10_000);
        for (i, param) in export_decl.params.iter().enumerate() {
            let slot = LocalSlot(base_slot.saturating_add(i as u32));
            let sv_val = args.get(i).map_or_else(
                || param.ty.to_hvl_type().default_value(),
                |dv| dv.to_sim_value(&param.ty),
            );
            if matches!(sv_val, SimValue::Logic(_)) && !param.ty.to_hvl_type().is_hvl() {
                init_locals.insert(slot, sv_val.to_logic());
            } else {
                init_hvl_locals.insert(slot, sv_val);
            }
            arg_slots.push((slot, param.dir, param.ty));
        }

        self.procs.push(ProcRuntime {
            domain: ExecDomain::Behavioral,
            stack: Vec::new(),
            locals: init_locals,
            hvl_locals: init_hvl_locals,
            local_cells: BTreeMap::new(),
            current_this: None,
            waiting: Vec::new(),
            waiting_arrays: Vec::new(),
            waiting_events: Vec::new(),
            waiting_clockings: Vec::new(),
            waiting_sem: None,
            waiting_mbx: None,
            waiting_wait_fork: false,
            mailbox_delivered: None,
            parent_pid: None,
            fork_group: None,
            active_children: Vec::new(),
            current_sub: None,
            active_call_id: None,
            next_call_id: 1,
            queued: false,
            done: true,
            branch_stack: Vec::new(),
            current_stmt: None,
        });

        let call_args: Vec<CallArg> = arg_slots
            .iter()
            .map(|(slot, dir, ty)| {
                let is_hvl = ty.to_hvl_type().is_hvl();
                let target_lhs = if is_hvl {
                    LhsTarget::HvlLocal(*slot)
                } else {
                    LhsTarget::Local(*slot)
                };
                match dir {
                    ParamDir::Input => CallArg {
                        expr: Some(SimExpr::Local(*slot)),
                        target: None,
                    },
                    ParamDir::Output => CallArg {
                        expr: None,
                        target: Some(target_lhs),
                    },
                    ParamDir::Inout | ParamDir::Ref => CallArg {
                        expr: Some(SimExpr::Local(*slot)),
                        target: Some(target_lhs),
                    },
                }
            })
            .collect();

        let res = self.eval_sync_subroutine(tmp_pid, sub_decl.id, None, &call_args, depth, sink);

        let proc_after = self.procs.pop();
        let ret_sv = res?;

        if let Some(p) = proc_after {
            for (i, (slot, dir, ty)) in arg_slots.iter().enumerate() {
                if matches!(dir, ParamDir::Output | ParamDir::Inout | ParamDir::Ref) {
                    if let Some(out_slot) = args.get_mut(i) {
                        let updated = p
                            .hvl_locals
                            .get(slot)
                            .cloned()
                            .or_else(|| p.locals.get(slot).cloned().map(SimValue::Logic))
                            .unwrap_or_else(|| ty.to_hvl_type().default_value());
                        *out_slot = DpiValue::from_sim_value(&updated, ty);
                    }
                }
            }
        }

        Ok(DpiValue::from_sim_value(&ret_sv, &export_decl.ret_ty))
    }

    fn eval_sync_subroutine(
        &mut self,
        pid: ProcessId,
        sub: SubroutineId,
        receiver_this: Option<u32>,
        args: &[CallArg],
        depth: usize,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        if depth >= MAX_CALL_DEPTH {
            return Err(SimError::Runtime(format!(
                "subroutine call depth exceeded {MAX_CALL_DEPTH}"
            )));
        }
        let decl = self
            .design
            .subroutine(sub)
            .cloned()
            .ok_or_else(|| SimError::Runtime(format!("invalid subroutine id {}", sub.0)))?;
        let mut in_vals = Vec::with_capacity(decl.params.len());
        for (p_idx, param) in decl.params.iter().enumerate() {
            let arg_opt = args.get(p_idx);
            let val = if matches!(param.dir, ParamDir::Input | ParamDir::Inout | ParamDir::Ref) {
                let raw = match arg_opt {
                    Some(arg) if arg.expr.is_some() => {
                        if let Some(e) = &arg.expr {
                            self.eval_hvl_expr(pid, e, None, sink)?
                        } else {
                            SimValue::Logic(Logic4::zero(1, false))
                        }
                    }
                    Some(arg) if arg.target.is_some() => {
                        if let Some(t) = &arg.target {
                            self.read_hvl_lhs(pid, t, sink)?
                        } else {
                            SimValue::Logic(Logic4::zero(1, false))
                        }
                    }
                    _ => {
                        if let Some(ht) = &param.hvl_ty {
                            ht.default_value()
                        } else {
                            SimValue::Logic(default_logic4(
                                param.width,
                                param.signed,
                                param.four_state,
                            ))
                        }
                    }
                };
                if let Some(ht) = &param.hvl_ty {
                    Self::coerce_sim_value(raw, ht)
                } else {
                    SimValue::Logic(coerce_logic4(
                        &raw.to_logic(),
                        param.width,
                        param.signed,
                        param.four_state,
                    ))
                }
            } else if let Some(ht) = &param.hvl_ty {
                ht.default_value()
            } else {
                SimValue::Logic(default_logic4(param.width, param.signed, param.four_state))
            };
            in_vals.push(val);
        }

        let idx = pid.0 as usize;
        if let Some(prev_sub) = self.procs[idx].current_sub {
            self.save_proc_static_locals(pid, prev_sub);
        }
        let saved_locals = std::mem::take(&mut self.procs[idx].locals);
        let saved_hvl_locals = std::mem::take(&mut self.procs[idx].hvl_locals);
        let saved_local_cells = std::mem::take(&mut self.procs[idx].local_cells);
        let saved_this = self.procs[idx].current_this;
        let saved_sub = self.procs[idx].current_sub;

        self.procs[idx].current_this = receiver_this;
        self.procs[idx].current_sub = Some(sub);
        if decl.is_automatic {
            for &(slot, _, _, _) in &decl.static_locals {
                if let Some(v) = self.static_subroutine_locals[sub.0 as usize].get(&slot) {
                    self.procs[idx].locals.insert(slot, v.clone());
                }
            }
        } else {
            self.procs[idx].locals = self.static_subroutine_locals[sub.0 as usize].clone();
        }
        if let Some(rs) = decl.ret_slot {
            if let Some(ht) = &decl.ret_hvl_ty {
                self.procs[idx].hvl_locals.insert(rs, ht.default_value());
            } else {
                self.procs[idx].locals.insert(
                    rs,
                    default_logic4(decl.ret_width, decl.ret_signed, decl.ret_four_state),
                );
            }
        }
        for (param, val) in decl.params.iter().zip(in_vals) {
            if param.hvl_ty.is_some() {
                self.procs[idx].hvl_locals.insert(param.slot, val);
            } else {
                self.procs[idx].locals.insert(param.slot, val.to_logic());
            }
        }

        let flow = self.exec_sync_stmt(pid, &decl.body, depth + 1, sink);

        let ret_val = match &flow {
            Ok(SyncFlow::Return(Some(v))) => {
                if let Some(ht) = &decl.ret_hvl_ty {
                    Self::coerce_sim_value(v.clone(), ht)
                } else {
                    SimValue::Logic(coerce_logic4(
                        &v.to_logic(),
                        decl.ret_width,
                        decl.ret_signed,
                        decl.ret_four_state,
                    ))
                }
            }
            _ => decl.ret_slot.map_or_else(
                || SimValue::Logic(Logic4::zero(1, false)),
                |rs| {
                    self.read_local_sim_value(pid, rs).unwrap_or_else(|| {
                        decl.ret_hvl_ty.as_ref().map_or_else(
                            || {
                                SimValue::Logic(default_logic4(
                                    decl.ret_width,
                                    decl.ret_signed,
                                    decl.ret_four_state,
                                ))
                            },
                            HvlType::default_value,
                        )
                    })
                },
            ),
        };

        let mut wb_vals = Vec::new();
        for (param, arg) in decl.params.iter().zip(args.iter()) {
            if matches!(
                param.dir,
                ParamDir::Output | ParamDir::Inout | ParamDir::Ref
            ) {
                if let Some(target) = &arg.target {
                    let v = self
                        .read_local_sim_value(pid, param.slot)
                        .unwrap_or_else(|| SimValue::Logic(Logic4::all_x(1, false)));
                    wb_vals.push((v, target.clone()));
                }
            }
        }

        self.save_proc_static_locals(pid, sub);
        self.procs[idx].locals = saved_locals;
        self.procs[idx].hvl_locals = saved_hvl_locals;
        self.procs[idx].local_cells = saved_local_cells;
        self.procs[idx].current_this = saved_this;
        self.procs[idx].current_sub = saved_sub;

        let _ = flow?;
        for (v, target) in wb_vals {
            self.apply_blocking_hvl_lhs(pid, &target, v, None, sink)?;
        }
        Ok(ret_val)
    }

    fn exec_sync_stmt(
        &mut self,
        pid: ProcessId,
        stmt: &Stmt,
        depth: usize,
        sink: &mut dyn TraceSink,
    ) -> SimResult<SyncFlow> {
        let idx = pid.0 as usize;
        match stmt {
            Stmt::Noop => Ok(SyncFlow::Continue),
            Stmt::Meta { inner, .. } => self.exec_sync_stmt(pid, inner, depth, sink),
            Stmt::Block(stmts) => {
                for s in stmts {
                    let f = self.exec_sync_stmt(pid, s, depth, sink)?;
                    if !matches!(f, SyncFlow::Continue) {
                        return Ok(f);
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::LocalDecl {
                slot,
                width,
                signed,
                four_state,
                init,
            } => {
                let val = if let Some(e) = init {
                    let raw = self.eval_hvl_expr(pid, e, None, sink)?.to_logic();
                    coerce_logic4(&raw, *width, *signed, *four_state)
                } else {
                    default_logic4(*width, *signed, *four_state)
                };
                self.procs[idx].locals.insert(*slot, val);
                Ok(SyncFlow::Continue)
            }
            Stmt::HvlLocalDecl {
                slot,
                ty,
                init,
                shared_cell,
            } => {
                let val = if let Some(e) = init {
                    let raw = self.eval_hvl_expr(pid, e, None, sink)?;
                    Self::coerce_sim_value(raw, ty)
                } else if matches!(ty, HvlType::Event) {
                    SimValue::Event(Some(self.hvl.alloc_event()))
                } else {
                    ty.default_value()
                };
                self.write_local_sim_value(pid, *slot, val, *shared_cell);
                Ok(SyncFlow::Continue)
            }
            Stmt::Assign {
                lhs,
                rhs,
                nonblocking,
            } => {
                let val = self.eval_hvl_expr(pid, rhs, None, sink)?;
                if *nonblocking {
                    self.schedule_nba_hvl_lhs(pid, lhs, val, None, sink)?;
                } else {
                    self.apply_blocking_hvl_lhs(pid, lhs, val, None, sink)?;
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::If {
                cond,
                then_branch,
                else_branch,
            } => {
                let c = self.eval_hvl_expr(pid, cond, None, sink)?;
                if c.is_truthy() {
                    self.exec_sync_stmt(pid, then_branch, depth, sink)
                } else if let Some(eb) = else_branch {
                    self.exec_sync_stmt(pid, eb, depth, sink)
                } else {
                    Ok(SyncFlow::Continue)
                }
            }
            Stmt::Case {
                kind,
                expr,
                arms,
                default,
            } => {
                let disc = self.eval_hvl_expr(pid, expr, None, sink)?.to_logic();
                for (pats, body) in arms {
                    for p in pats {
                        let pv = self.eval_hvl_expr(pid, p, None, sink)?.to_logic();
                        if case_matches(*kind, &disc, &pv) {
                            return self.exec_sync_stmt(pid, body, depth, sink);
                        }
                    }
                }
                if let Some(def) = default {
                    self.exec_sync_stmt(pid, def, depth, sink)
                } else {
                    Ok(SyncFlow::Continue)
                }
            }
            Stmt::Repeat { count, body } => {
                let n = self
                    .eval_hvl_expr(pid, count, None, sink)?
                    .to_logic()
                    .to_i128()
                    .unwrap_or(0)
                    .max(0) as usize;
                for _ in 0..n {
                    match self.exec_sync_stmt(pid, body, depth, sink)? {
                        SyncFlow::Continue | SyncFlow::LoopContinue => {}
                        SyncFlow::LoopBreak => break,
                        SyncFlow::Return(v) => return Ok(SyncFlow::Return(v)),
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::While { cond, body } => {
                let mut iters = 0u32;
                while self.eval_hvl_expr(pid, cond, None, sink)?.is_truthy() {
                    iters += 1;
                    if iters > 1_000_000 {
                        return Err(SimError::Runtime(
                            "function while loop exceeded iteration limit".to_string(),
                        ));
                    }
                    match self.exec_sync_stmt(pid, body, depth, sink)? {
                        SyncFlow::Continue | SyncFlow::LoopContinue => {}
                        SyncFlow::LoopBreak => break,
                        SyncFlow::Return(v) => return Ok(SyncFlow::Return(v)),
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::DoWhile { body, cond } => {
                let mut iters = 0u32;
                loop {
                    iters += 1;
                    if iters > 1_000_000 {
                        return Err(SimError::Runtime(
                            "function do-while loop exceeded iteration limit".to_string(),
                        ));
                    }
                    match self.exec_sync_stmt(pid, body, depth, sink)? {
                        SyncFlow::Continue | SyncFlow::LoopContinue => {}
                        SyncFlow::LoopBreak => break,
                        SyncFlow::Return(v) => return Ok(SyncFlow::Return(v)),
                    }
                    if !self.eval_hvl_expr(pid, cond, None, sink)?.is_truthy() {
                        break;
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::For {
                init,
                cond,
                step,
                body,
            } => {
                if let Some(i) = init {
                    let f = self.exec_sync_stmt(pid, i, depth, sink)?;
                    if !matches!(f, SyncFlow::Continue) {
                        return Ok(f);
                    }
                }
                let mut iters = 0u32;
                loop {
                    if let Some(c) = cond {
                        if !self.eval_hvl_expr(pid, c, None, sink)?.is_truthy() {
                            break;
                        }
                    }
                    iters += 1;
                    if iters > 1_000_000 {
                        return Err(SimError::Runtime(
                            "function for loop exceeded iteration limit".to_string(),
                        ));
                    }
                    match self.exec_sync_stmt(pid, body, depth, sink)? {
                        SyncFlow::Continue | SyncFlow::LoopContinue => {}
                        SyncFlow::LoopBreak => break,
                        SyncFlow::Return(v) => return Ok(SyncFlow::Return(v)),
                    }
                    if let Some(st) = step {
                        let f = self.exec_sync_stmt(pid, st, depth, sink)?;
                        if !matches!(f, SyncFlow::Continue) {
                            return Ok(f);
                        }
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::Foreach {
                container,
                is_assoc,
                key_width,
                key_signed,
                iter_slot,
                shared_cell,
                body,
            } => {
                let cv = self.eval_hvl_expr(pid, container, None, sink)?;
                let items: Vec<SimValue> = if *is_assoc {
                    match cv {
                        SimValue::Assoc(map) => map
                            .keys()
                            .map(|k| k.to_sim_value(*key_width, *key_signed))
                            .collect(),
                        _ => Vec::new(),
                    }
                } else {
                    match cv {
                        SimValue::Seq(vec) => (0..vec.len())
                            .map(|i| SimValue::Logic(Logic4::from_i64(32, true, i as i64)))
                            .collect(),
                        _ => Vec::new(),
                    }
                };
                for item in items {
                    self.write_local_sim_value(pid, *iter_slot, item, *shared_cell);
                    match self.exec_sync_stmt(pid, body, depth, sink)? {
                        SyncFlow::Continue | SyncFlow::LoopContinue => {}
                        SyncFlow::LoopBreak => break,
                        SyncFlow::Return(v) => return Ok(SyncFlow::Return(v)),
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::Break => Ok(SyncFlow::LoopBreak),
            Stmt::Continue => Ok(SyncFlow::LoopContinue),
            Stmt::Return(opt_e) => {
                let val = match opt_e {
                    Some(e) => Some(self.eval_hvl_expr(pid, e, None, sink)?),
                    None => None,
                };
                Ok(SyncFlow::Return(val))
            }
            Stmt::Call { sub, args } => {
                let _ = self.eval_sync_subroutine(pid, *sub, None, args, depth + 1, sink)?;
                Ok(SyncFlow::Continue)
            }
            Stmt::DpiCall {
                import,
                call_scope,
                args,
            } => {
                let _ = self.eval_dpi_call(pid, *import, *call_scope, args, depth + 1, sink)?;
                Ok(SyncFlow::Continue)
            }
            Stmt::MethodCall {
                obj,
                static_class,
                method,
                is_super,
                args,
            } => {
                let receiver_this = if let Some(obj_expr) = obj {
                    let ov = self.eval_hvl_expr(pid, obj_expr, None, sink)?;
                    let SimValue::Handle(Some(h)) = ov else {
                        return Err(SimError::Runtime(format!(
                            "null object handle dereference calling method '{method}'"
                        )));
                    };
                    Some(h)
                } else {
                    None
                };
                let sub =
                    self.resolve_class_method(receiver_this, *static_class, method, *is_super)?;
                let _ =
                    self.eval_sync_subroutine(pid, sub, receiver_this, args, depth + 1, sink)?;
                Ok(SyncFlow::Continue)
            }
            Stmt::VifMethodCall { vif, method, args } => {
                let vv = self.eval_hvl_expr(pid, vif, None, sink)?;
                let SimValue::Vif(Some(scope_raw)) = vv else {
                    return Err(SimError::Runtime(format!(
                        "null virtual interface dereference calling '{method}'"
                    )));
                };
                let sub = self
                    .design
                    .interface_info(crate::ir::ScopeId(scope_raw))
                    .and_then(|info| info.subroutines.get(method).copied())
                    .ok_or_else(|| {
                        SimError::Runtime(format!(
                            "interface method '{method}' not found on virtual interface"
                        ))
                    })?;
                let _ = self.eval_sync_subroutine(pid, sub, None, args, depth + 1, sink)?;
                Ok(SyncFlow::Continue)
            }
            Stmt::BuiltinStmt {
                receiver,
                receiver_lhs,
                op,
                args,
            } => {
                let _ =
                    self.eval_builtin_call(pid, receiver, receiver_lhs.as_ref(), *op, args, sink)?;
                Ok(SyncFlow::Continue)
            }
            Stmt::CastStmt { dest, dest_ty, src } => {
                let sv = self.eval_hvl_expr(pid, src, None, sink)?;
                if let Some(casted) = self.try_cast_value(&sv, dest_ty) {
                    self.apply_blocking_hvl_lhs(pid, dest, casted, None, sink)?;
                    Ok(SyncFlow::Continue)
                } else {
                    Err(SimError::Runtime(format!(
                        "$cast failed: incompatible runtime type for target {dest_ty:?}"
                    )))
                }
            }
            Stmt::Sformat { dest, args } => {
                let formatted = self.format_hvl_display(pid, args, sink)?;
                self.apply_blocking_hvl_lhs(pid, dest, SimValue::Str(formatted), None, sink)?;
                Ok(SyncFlow::Continue)
            }
            Stmt::Display { kind, args } => {
                match kind {
                    DisplayKind::Display | DisplayKind::Write => {
                        let line = self.format_hvl_display(pid, args, sink)?;
                        self.stdout.push_str(&line);
                        if matches!(kind, DisplayKind::Display) {
                            self.stdout.push('\n');
                        }
                    }
                    DisplayKind::Strobe => {
                        let locals = self.procs[idx].locals.clone();
                        let hvl_locals = self.procs[idx].hvl_locals.clone();
                        let local_cells = self.procs[idx].local_cells.clone();
                        let current_this = self.procs[idx].current_this;
                        let caller_sub = self.procs[idx].current_sub;
                        self.wheel
                            .entry(self.current_time)
                            .or_default()
                            .strobes
                            .push(StrobeItem {
                                args: args.clone(),
                                locals,
                                hvl_locals,
                                local_cells,
                                current_this,
                                caller_sub,
                            });
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::EventTrigger {
                target,
                nonblocking,
                delay,
            } => {
                let tv = self.eval_hvl_expr(pid, target, None, sink)?;
                if let SimValue::Event(Some(ev_id)) = tv {
                    if *nonblocking {
                        let d = match delay {
                            Some(de) => self
                                .eval_hvl_expr(pid, de, None, sink)?
                                .to_logic()
                                .to_u64()
                                .unwrap_or(0),
                            None => 0,
                        };
                        self.wheel
                            .entry(self.current_time.saturating_add(d))
                            .or_default()
                            .nba_events
                            .push(ev_id);
                    } else {
                        self.trigger_event_id(ev_id);
                    }
                }
                Ok(SyncFlow::Continue)
            }
            Stmt::Finish => {
                self.finished = true;
                Ok(SyncFlow::Return(None))
            }
            Stmt::Stop => {
                self.stopped = true;
                Ok(SyncFlow::Return(None))
            }
            Stmt::DumpFile(p) => {
                self.dumpfile_override = Some(p.clone());
                Ok(SyncFlow::Continue)
            }
            Stmt::DumpVars => {
                self.trace_enabled = true;
                Ok(SyncFlow::Continue)
            }
            _ => Err(SimError::Runtime(
                "blocking timing or concurrency statement is not allowed inside a function"
                    .to_string(),
            )),
        }
    }

    fn eval_builtin_call(
        &mut self,
        pid: ProcessId,
        receiver: &SimExpr,
        receiver_lhs: Option<&LhsTarget>,
        op: BuiltinMethodOp,
        args: &[CallArg],
        sink: &mut dyn TraceSink,
    ) -> SimResult<SimValue> {
        let mut recv = self.eval_hvl_expr(pid, receiver, None, sink)?;
        match op {
            BuiltinMethodOp::StrLen => {
                let len = recv.to_sv_string().len() as i64;
                Ok(SimValue::Logic(Logic4::from_i64(32, true, len)))
            }
            BuiltinMethodOp::StrToUpper => {
                Ok(SimValue::Str(recv.to_sv_string().to_ascii_uppercase()))
            }
            BuiltinMethodOp::StrToLower => {
                Ok(SimValue::Str(recv.to_sv_string().to_ascii_lowercase()))
            }
            BuiltinMethodOp::StrSubstr => {
                let s = recv.to_sv_string();
                let i = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(0);
                let j = args
                    .get(1)
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(-1);
                let bytes = s.as_bytes();
                if i < 0 || j < i || j >= bytes.len() as i128 {
                    Ok(SimValue::Str(String::new()))
                } else {
                    let sub = String::from_utf8_lossy(&bytes[i as usize..=j as usize]).into_owned();
                    Ok(SimValue::Str(sub))
                }
            }
            BuiltinMethodOp::StrCompare | BuiltinMethodOp::StrICompare => {
                let a = recv.to_sv_string();
                let b = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .map(|v| v.to_sv_string())
                    .unwrap_or_default();
                let ord = if op == BuiltinMethodOp::StrICompare {
                    a.to_ascii_lowercase().cmp(&b.to_ascii_lowercase())
                } else {
                    a.cmp(&b)
                };
                let res = match ord {
                    std::cmp::Ordering::Less => -1i64,
                    std::cmp::Ordering::Equal => 0,
                    std::cmp::Ordering::Greater => 1,
                };
                Ok(SimValue::Logic(Logic4::from_i64(32, true, res)))
            }
            BuiltinMethodOp::StrItoa
            | BuiltinMethodOp::StrHextoa
            | BuiltinMethodOp::StrBintoa
            | BuiltinMethodOp::StrOcttoa => {
                let val = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .map_or_else(|| Logic4::zero(32, true), |v| v.to_logic());
                let formatted = match op {
                    BuiltinMethodOp::StrItoa => val
                        .to_i128()
                        .map_or_else(|| "0".to_string(), |n| n.to_string()),
                    BuiltinMethodOp::StrHextoa => trim_leading_zero_digits(&val.format_hex()),
                    BuiltinMethodOp::StrBintoa => trim_leading_zero_digits(&val.format_bin()),
                    BuiltinMethodOp::StrOcttoa => {
                        format!("{:o}", val.to_u64().unwrap_or(0))
                    }
                    _ => String::new(),
                };
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, SimValue::Str(formatted), None, sink)?;
                }
                Ok(SimValue::Logic(Logic4::zero(1, false)))
            }
            BuiltinMethodOp::StrAtoi
            | BuiltinMethodOp::StrAtohex
            | BuiltinMethodOp::StrAtobin
            | BuiltinMethodOp::StrAtooct => {
                let s = recv.to_sv_string();
                let radix = match op {
                    BuiltinMethodOp::StrAtohex => 16,
                    BuiltinMethodOp::StrAtobin => 2,
                    BuiltinMethodOp::StrAtooct => 8,
                    _ => 10,
                };
                let n = parse_sv_atoi(&s, radix);
                Ok(SimValue::Logic(Logic4::from_i64(32, true, n)))
            }
            BuiltinMethodOp::StrGetc => {
                let s = recv.to_sv_string();
                let idx_i = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(-1);
                let byte = usize::try_from(idx_i)
                    .ok()
                    .and_then(|u| s.as_bytes().get(u).copied())
                    .unwrap_or(0);
                Ok(SimValue::Logic(Logic4::from_u64(8, false, u64::from(byte))))
            }
            BuiltinMethodOp::StrPutc => {
                let mut s = recv.to_sv_string();
                let idx_i = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(-1);
                let ch = args
                    .get(1)
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_u64())
                    .unwrap_or(0) as u8;
                if let Ok(u) = usize::try_from(idx_i) {
                    let mut bytes = s.as_bytes().to_vec();
                    if u < bytes.len() && ch != 0 {
                        bytes[u] = ch;
                        s = String::from_utf8_lossy(&bytes).into_owned();
                    }
                }
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, SimValue::Str(s), None, sink)?;
                }
                Ok(SimValue::Logic(Logic4::zero(1, false)))
            }
            BuiltinMethodOp::Size => {
                let n = match &recv {
                    SimValue::Seq(v) => v.len() as i64,
                    SimValue::Assoc(m) => m.len() as i64,
                    SimValue::Str(s) => s.len() as i64,
                    SimValue::Handle(Some(h)) => match self.hvl.get_object(*h) {
                        Some(HeapObject::Mailbox { items, .. }) => items.len() as i64,
                        _ => 0,
                    },
                    _ => 0,
                };
                Ok(SimValue::Logic(Logic4::from_i64(32, true, n)))
            }
            BuiltinMethodOp::PushBack => {
                let item = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .unwrap_or_else(|| SimValue::Logic(Logic4::zero(32, true)));
                if let SimValue::Seq(vec) = &mut recv {
                    vec.push(item);
                }
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, recv, None, sink)?;
                }
                Ok(SimValue::Logic(Logic4::zero(1, false)))
            }
            BuiltinMethodOp::PushFront => {
                let item = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .unwrap_or_else(|| SimValue::Logic(Logic4::zero(32, true)));
                if let SimValue::Seq(vec) = &mut recv {
                    vec.insert(0, item);
                }
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, recv, None, sink)?;
                }
                Ok(SimValue::Logic(Logic4::zero(1, false)))
            }
            BuiltinMethodOp::PopBack => {
                let popped = match &mut recv {
                    SimValue::Seq(vec) => vec
                        .pop()
                        .unwrap_or_else(|| SimValue::Logic(Logic4::zero(32, true))),
                    _ => SimValue::Logic(Logic4::zero(32, true)),
                };
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, recv, None, sink)?;
                }
                Ok(popped)
            }
            BuiltinMethodOp::PopFront => {
                let popped = match &mut recv {
                    SimValue::Seq(vec) if !vec.is_empty() => vec.remove(0),
                    _ => SimValue::Logic(Logic4::zero(32, true)),
                };
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, recv, None, sink)?;
                }
                Ok(popped)
            }
            BuiltinMethodOp::Insert => {
                let q_len = match &recv {
                    SimValue::Seq(v) => Some(v.len()),
                    _ => None,
                };
                let idx_i = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, q_len, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(-1);
                let item = args
                    .get(1)
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, q_len, sink))
                    .transpose()?
                    .unwrap_or_else(|| SimValue::Logic(Logic4::zero(32, true)));
                if let SimValue::Seq(vec) = &mut recv {
                    if let Ok(u) = usize::try_from(idx_i) {
                        if u <= vec.len() {
                            vec.insert(u, item);
                        }
                    }
                }
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, recv, None, sink)?;
                }
                Ok(SimValue::Logic(Logic4::zero(1, false)))
            }
            BuiltinMethodOp::Delete => {
                let arg_val = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| {
                        let q_len = match &recv {
                            SimValue::Seq(v) => Some(v.len()),
                            _ => None,
                        };
                        self.eval_hvl_expr(pid, e, q_len, sink)
                    })
                    .transpose()?;
                match (&mut recv, arg_val) {
                    (SimValue::Seq(vec), None) => vec.clear(),
                    (SimValue::Seq(vec), Some(iv)) => {
                        if let Some(i) = iv.to_logic().to_i128() {
                            if let Ok(u) = usize::try_from(i) {
                                if u < vec.len() {
                                    vec.remove(u);
                                }
                            }
                        }
                    }
                    (SimValue::Assoc(map), None) => map.clear(),
                    (SimValue::Assoc(map), Some(kv)) => {
                        let is_str = matches!(kv, SimValue::Str(_))
                            || map
                                .keys()
                                .next()
                                .is_some_and(|k| matches!(k, AssocKey::Str(_)));
                        if let Some(k) = AssocKey::from_sim_value(&kv, is_str) {
                            map.remove(&k);
                        }
                    }
                    _ => {}
                }
                if let Some(lhs) = receiver_lhs {
                    self.apply_blocking_hvl_lhs(pid, lhs, recv, None, sink)?;
                }
                Ok(SimValue::Logic(Logic4::zero(1, false)))
            }
            BuiltinMethodOp::Exists => {
                let kv = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .unwrap_or_else(|| SimValue::Logic(Logic4::zero(32, true)));
                let found = if let SimValue::Assoc(map) = &recv {
                    let is_str = matches!(kv, SimValue::Str(_))
                        || map
                            .keys()
                            .next()
                            .is_some_and(|k| matches!(k, AssocKey::Str(_)));
                    AssocKey::from_sim_value(&kv, is_str).is_some_and(|k| map.contains_key(&k))
                } else {
                    false
                };
                Ok(SimValue::Logic(Logic4::from_i64(
                    32,
                    true,
                    i64::from(found),
                )))
            }
            BuiltinMethodOp::First
            | BuiltinMethodOp::Last
            | BuiltinMethodOp::Next
            | BuiltinMethodOp::Prev => {
                let target_lhs = args.first().and_then(|a| a.target.as_ref());
                let SimValue::Assoc(map) = &recv else {
                    return Ok(SimValue::Logic(Logic4::from_i64(32, true, 0)));
                };
                let found_key = match op {
                    BuiltinMethodOp::First => map.keys().next().cloned(),
                    BuiltinMethodOp::Last => map.keys().next_back().cloned(),
                    BuiltinMethodOp::Next => {
                        let cur_val = if let Some(t) = target_lhs {
                            self.read_hvl_lhs(pid, t, sink)?
                        } else {
                            SimValue::Logic(Logic4::zero(32, true))
                        };
                        let is_str = matches!(cur_val, SimValue::Str(_))
                            || map
                                .keys()
                                .next()
                                .is_some_and(|k| matches!(k, AssocKey::Str(_)));
                        AssocKey::from_sim_value(&cur_val, is_str).and_then(|ck| {
                            map.range((std::ops::Bound::Excluded(ck), std::ops::Bound::Unbounded))
                                .next()
                                .map(|(k, _)| k.clone())
                        })
                    }
                    BuiltinMethodOp::Prev => {
                        let cur_val = if let Some(t) = target_lhs {
                            self.read_hvl_lhs(pid, t, sink)?
                        } else {
                            SimValue::Logic(Logic4::zero(32, true))
                        };
                        let is_str = matches!(cur_val, SimValue::Str(_))
                            || map
                                .keys()
                                .next()
                                .is_some_and(|k| matches!(k, AssocKey::Str(_)));
                        AssocKey::from_sim_value(&cur_val, is_str).and_then(|ck| {
                            map.range((std::ops::Bound::Unbounded, std::ops::Bound::Excluded(ck)))
                                .next_back()
                                .map(|(k, _)| k.clone())
                        })
                    }
                    _ => None,
                };
                if let Some(k) = found_key {
                    if let Some(t) = target_lhs {
                        let key_sv = k.to_sim_value(32, true);
                        self.apply_blocking_hvl_lhs(pid, t, key_sv, None, sink)?;
                    }
                    Ok(SimValue::Logic(Logic4::from_i64(32, true, 1)))
                } else {
                    Ok(SimValue::Logic(Logic4::from_i64(32, true, 0)))
                }
            }
            BuiltinMethodOp::SemPut => {
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null semaphore handle on put()".to_string(),
                    ));
                };
                let n = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(1)
                    .max(0) as i64;
                if let Some(HeapObject::Semaphore { keys, .. }) = self.hvl.get_object_mut(h) {
                    *keys = keys.saturating_add(n);
                } else {
                    return Err(SimError::Runtime(format!("handle {h} is not a semaphore")));
                }
                self.wake_semaphore_waiters(h);
                Ok(SimValue::Logic(Logic4::zero(1, false)))
            }
            BuiltinMethodOp::SemTryGet => {
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null semaphore handle on try_get()".to_string(),
                    ));
                };
                let n = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(1)
                    .max(0) as i64;
                let ok = match self.hvl.get_object_mut(h) {
                    Some(HeapObject::Semaphore { keys, waiters }) => {
                        if waiters.is_empty() && *keys >= n {
                            *keys -= n;
                            true
                        } else {
                            false
                        }
                    }
                    _ => {
                        return Err(SimError::Runtime(format!("handle {h} is not a semaphore")));
                    }
                };
                Ok(SimValue::Logic(Logic4::from_i64(32, true, i64::from(ok))))
            }
            BuiltinMethodOp::MbxNum => {
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null mailbox handle on num()".to_string(),
                    ));
                };
                let n = match self.hvl.get_object(h) {
                    Some(HeapObject::Mailbox { items, .. }) => items.len() as i64,
                    _ => return Err(SimError::Runtime(format!("handle {h} is not a mailbox"))),
                };
                Ok(SimValue::Logic(Logic4::from_i64(32, true, n)))
            }
            BuiltinMethodOp::MbxTryPut => {
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null mailbox handle on try_put()".to_string(),
                    ));
                };
                let msg = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .unwrap_or_else(|| SimValue::Logic(Logic4::zero(32, true)));
                let ok = match self.hvl.get_object_mut(h) {
                    Some(HeapObject::Mailbox { bound, items, .. }) => {
                        if *bound == 0 || items.len() < *bound {
                            items.push_back(msg);
                            true
                        } else {
                            false
                        }
                    }
                    _ => return Err(SimError::Runtime(format!("handle {h} is not a mailbox"))),
                };
                if ok {
                    self.drain_mailbox_waiters(h);
                }
                Ok(SimValue::Logic(Logic4::from_i64(32, true, i64::from(ok))))
            }
            BuiltinMethodOp::MbxTryGet | BuiltinMethodOp::MbxTryPeek => {
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null mailbox handle on try_get/try_peek()".to_string(),
                    ));
                };
                let is_peek = op == BuiltinMethodOp::MbxTryPeek;
                let item_opt = match self.hvl.get_object_mut(h) {
                    Some(HeapObject::Mailbox { items, .. }) => {
                        if is_peek {
                            items.front().cloned()
                        } else {
                            items.pop_front()
                        }
                    }
                    _ => return Err(SimError::Runtime(format!("handle {h} is not a mailbox"))),
                };
                if let Some(item) = item_opt {
                    if let Some(target) = args.first().and_then(|a| a.target.as_ref()) {
                        self.apply_blocking_hvl_lhs(pid, target, item, None, sink)?;
                    }
                    if !is_peek {
                        self.drain_mailbox_waiters(h);
                    }
                    Ok(SimValue::Logic(Logic4::from_i64(32, true, 1)))
                } else {
                    Ok(SimValue::Logic(Logic4::from_i64(32, true, 0)))
                }
            }
            BuiltinMethodOp::SemGet
            | BuiltinMethodOp::MbxPut
            | BuiltinMethodOp::MbxGet
            | BuiltinMethodOp::MbxPeek => Err(SimError::Runtime(format!(
                "blocking task method {op:?} cannot be called inside an expression"
            ))),
        }
    }

    fn exec_builtin_stmt(
        &mut self,
        pid: ProcessId,
        receiver: &SimExpr,
        receiver_lhs: Option<&LhsTarget>,
        op: BuiltinMethodOp,
        args: &[CallArg],
        sink: &mut dyn TraceSink,
    ) -> SimResult<bool> {
        match op {
            BuiltinMethodOp::SemGet => {
                let recv = self.eval_hvl_expr(pid, receiver, None, sink)?;
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null semaphore handle on get()".to_string(),
                    ));
                };
                let n = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .and_then(|v| v.to_logic().to_i128())
                    .unwrap_or(1)
                    .max(0) as i64;
                let acquired = match self.hvl.get_object_mut(h) {
                    Some(HeapObject::Semaphore { keys, waiters }) => {
                        if waiters.is_empty() && *keys >= n {
                            *keys -= n;
                            true
                        } else {
                            waiters.push_back((pid, n));
                            false
                        }
                    }
                    _ => return Err(SimError::Runtime(format!("handle {h} is not a semaphore"))),
                };
                if acquired {
                    Ok(false)
                } else {
                    self.procs[pid.0 as usize].waiting_sem = Some(h);
                    Ok(true)
                }
            }
            BuiltinMethodOp::MbxPut => {
                let recv = self.eval_hvl_expr(pid, receiver, None, sink)?;
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null mailbox handle on put()".to_string(),
                    ));
                };
                let msg = args
                    .first()
                    .and_then(|a| a.expr.as_ref())
                    .map(|e| self.eval_hvl_expr(pid, e, None, sink))
                    .transpose()?
                    .unwrap_or_else(|| SimValue::Logic(Logic4::zero(32, true)));
                let pushed = match self.hvl.get_object_mut(h) {
                    Some(HeapObject::Mailbox {
                        bound,
                        items,
                        put_waiters,
                        ..
                    }) => {
                        if *bound == 0 || items.len() < *bound {
                            items.push_back(msg);
                            true
                        } else {
                            put_waiters.push_back((pid, msg));
                            false
                        }
                    }
                    _ => return Err(SimError::Runtime(format!("handle {h} is not a mailbox"))),
                };
                if pushed {
                    self.drain_mailbox_waiters(h);
                    Ok(false)
                } else {
                    self.procs[pid.0 as usize].waiting_mbx = Some(h);
                    Ok(true)
                }
            }
            BuiltinMethodOp::MbxGet | BuiltinMethodOp::MbxPeek => {
                let recv = self.eval_hvl_expr(pid, receiver, None, sink)?;
                let SimValue::Handle(Some(h)) = recv else {
                    return Err(SimError::Runtime(
                        "null mailbox handle on get()/peek()".to_string(),
                    ));
                };
                let is_peek = op == BuiltinMethodOp::MbxPeek;
                let item_opt = match self.hvl.get_object_mut(h) {
                    Some(HeapObject::Mailbox {
                        items, get_waiters, ..
                    }) => {
                        if let Some(v) = if is_peek {
                            items.front().cloned()
                        } else {
                            items.pop_front()
                        } {
                            Some(v)
                        } else {
                            get_waiters.push_back((pid, is_peek));
                            None
                        }
                    }
                    _ => return Err(SimError::Runtime(format!("handle {h} is not a mailbox"))),
                };
                if let Some(item) = item_opt {
                    if let Some(target) = args.first().and_then(|a| a.target.as_ref()) {
                        self.apply_blocking_hvl_lhs(pid, target, item, None, sink)?;
                    }
                    if !is_peek {
                        self.drain_mailbox_waiters(h);
                    }
                    Ok(false)
                } else {
                    if let Some(target) = args.first().and_then(|a| a.target.clone()) {
                        self.procs[pid.0 as usize]
                            .stack
                            .push(Frame::MailboxRecv { target });
                    }
                    self.procs[pid.0 as usize].waiting_mbx = Some(h);
                    Ok(true)
                }
            }
            _ => {
                let _ = self.eval_builtin_call(pid, receiver, receiver_lhs, op, args, sink)?;
                Ok(false)
            }
        }
    }

    fn wake_semaphore_waiters(&mut self, handle: u32) {
        let mut to_wake = Vec::new();
        if let Some(HeapObject::Semaphore { keys, waiters }) = self.hvl.get_object_mut(handle) {
            while let Some(&(wpid, req)) = waiters.front() {
                if *keys >= req {
                    *keys -= req;
                    let _ = waiters.pop_front();
                    to_wake.push(wpid);
                } else {
                    break;
                }
            }
        }
        for wpid in to_wake {
            self.procs[wpid.0 as usize].waiting_sem = None;
            self.wake_process_now(wpid);
        }
    }

    fn drain_mailbox_waiters(&mut self, handle: u32) {
        let mut wake_getters: Vec<(ProcessId, SimValue)> = Vec::new();
        let mut wake_putters: Vec<ProcessId> = Vec::new();
        if let Some(HeapObject::Mailbox {
            bound,
            items,
            put_waiters,
            get_waiters,
        }) = self.hvl.get_object_mut(handle)
        {
            loop {
                let mut progressed = false;
                while let Some(&(wpid, is_peek)) = get_waiters.front() {
                    if let Some(val) = if is_peek {
                        items.front().cloned()
                    } else {
                        items.pop_front()
                    } {
                        let _ = get_waiters.pop_front();
                        wake_getters.push((wpid, val));
                        progressed = true;
                    } else {
                        break;
                    }
                }
                while (*bound == 0 || items.len() < *bound) && !put_waiters.is_empty() {
                    if let Some((ppid, pmsg)) = put_waiters.pop_front() {
                        items.push_back(pmsg);
                        wake_putters.push(ppid);
                        progressed = true;
                    }
                }
                if !progressed {
                    break;
                }
            }
        }
        for (wpid, val) in wake_getters {
            let p = &mut self.procs[wpid.0 as usize];
            p.waiting_mbx = None;
            p.mailbox_delivered = Some(val);
            self.wake_process_now(wpid);
        }
        for ppid in wake_putters {
            self.procs[ppid.0 as usize].waiting_mbx = None;
            self.wake_process_now(ppid);
        }
    }

    fn format_args_need_hvl(&self, args: &[FormatArg]) -> bool {
        let _ = self;
        for a in args {
            match a {
                FormatArg::Literal(s) => {
                    if s.contains("%s")
                        || s.contains("%S")
                        || s.contains("%p")
                        || s.contains("%P")
                        || s.contains("%c")
                        || s.contains("%C")
                        || s.contains("%f")
                        || s.contains("%F")
                        || s.contains("%g")
                        || s.contains("%G")
                        || s.contains("%e")
                        || s.contains("%E")
                        || s.contains("%x")
                        || s.contains("%X")
                        || s.contains("%o")
                        || s.contains("%O")
                    {
                        return true;
                    }
                }
                FormatArg::Expr(e) => {
                    if e.has_hvl() {
                        return true;
                    }
                }
            }
        }
        false
    }

    fn format_hvl_display(
        &mut self,
        pid: ProcessId,
        args: &[FormatArg],
        sink: &mut dyn TraceSink,
    ) -> SimResult<String> {
        let mut evaluated = Vec::with_capacity(args.len());
        for a in args {
            match a {
                FormatArg::Literal(s) => evaluated.push(EvalFormatItem::Literal(s.clone())),
                FormatArg::Expr(e) => {
                    let v = self.eval_hvl_expr(pid, e, None, sink)?;
                    evaluated.push(EvalFormatItem::Value(v));
                }
            }
        }
        Ok(format_evaluated_items(&evaluated, self.current_time))
    }

    fn format_strobe_hvl(
        &mut self,
        args: &[FormatArg],
        locals: &BTreeMap<LocalSlot, Logic4>,
        hvl_locals: &BTreeMap<LocalSlot, SimValue>,
        local_cells: &BTreeMap<LocalSlot, u32>,
        current_this: Option<u32>,
    ) -> SimResult<String> {
        let tmp_pid = ProcessId(self.procs.len() as u32);
        self.procs.push(ProcRuntime {
            domain: ExecDomain::Behavioral,
            stack: Vec::new(),
            locals: locals.clone(),
            hvl_locals: hvl_locals.clone(),
            local_cells: local_cells.clone(),
            current_this,
            waiting: Vec::new(),
            waiting_arrays: Vec::new(),
            waiting_events: Vec::new(),
            waiting_clockings: Vec::new(),
            waiting_sem: None,
            waiting_mbx: None,
            waiting_wait_fork: false,
            mailbox_delivered: None,
            parent_pid: None,
            fork_group: None,
            active_children: Vec::new(),
            current_sub: None,
            active_call_id: None,
            next_call_id: 1,
            queued: false,
            done: true,
            branch_stack: Vec::new(),
            current_stmt: None,
        });
        let mut null_sink = crate::trace::NullSink;
        let res = self.format_hvl_display(tmp_pid, args, &mut null_sink);
        self.procs.pop();
        res
    }
}

enum SyncFlow {
    Continue,
    LoopBreak,
    LoopContinue,
    Return(Option<SimValue>),
}

enum EvalFormatItem {
    Literal(String),
    Value(SimValue),
}

trait SimValueEventExt {
    fn copied_event(&self) -> Option<SimValue>;
}

impl SimValueEventExt for Option<&SimValue> {
    fn copied_event(&self) -> Option<SimValue> {
        match self {
            Some(SimValue::Event(e)) => Some(SimValue::Event(*e)),
            _ => None,
        }
    }
}

fn eval_unary_logic(op: SimUnaryOp, v: Logic4) -> Logic4 {
    match op {
        SimUnaryOp::Plus => v,
        SimUnaryOp::Neg => v.neg(),
        SimUnaryOp::BitNot => v.bit_not(),
        SimUnaryOp::LogNot => v.log_not(),
        SimUnaryOp::RedAnd => v.red_and(),
        SimUnaryOp::RedNand => v.red_and().log_not(),
        SimUnaryOp::RedOr => v.red_or(),
        SimUnaryOp::RedNor => v.red_or().log_not(),
        SimUnaryOp::RedXor => v.red_xor(),
        SimUnaryOp::RedXnor => v.red_xor().log_not(),
    }
}

fn eval_binary_logic(op: SimBinaryOp, a: &Logic4, b: &Logic4) -> Logic4 {
    match op {
        SimBinaryOp::Add => a.add(b),
        SimBinaryOp::Sub => a.sub(b),
        SimBinaryOp::Mul => a.mul(b),
        SimBinaryOp::Div => a.div(b),
        SimBinaryOp::Mod => a.rem(b),
        SimBinaryOp::BitAnd => a.bit_and(b),
        SimBinaryOp::BitOr => a.bit_or(b),
        SimBinaryOp::BitXor => a.bit_xor(b),
        SimBinaryOp::BitXnor => a.bit_xnor(b),
        SimBinaryOp::LogAnd => a.log_and(b),
        SimBinaryOp::LogOr => a.log_or(b),
        SimBinaryOp::Shl => a.shl(b),
        SimBinaryOp::LShr => a.lshr(b),
        SimBinaryOp::AShr => a.ashr(b),
        SimBinaryOp::Eq => a.log_eq(b),
        SimBinaryOp::Neq => a.log_eq(b).log_not(),
        SimBinaryOp::CaseEq => a.case_eq(b),
        SimBinaryOp::CaseNeq => a.case_eq(b).log_not(),
        SimBinaryOp::WildEq => a.wild_eq(b),
        SimBinaryOp::WildNeq => a.wild_eq(b).log_not(),
        SimBinaryOp::Lt => match a.cmp_ord(b) {
            Some(o) => Logic4::from_bool(o.is_lt()),
            None => Logic4::all_x(1, false),
        },
        SimBinaryOp::Le => match a.cmp_ord(b) {
            Some(o) => Logic4::from_bool(o.is_le()),
            None => Logic4::all_x(1, false),
        },
        SimBinaryOp::Gt => match a.cmp_ord(b) {
            Some(o) => Logic4::from_bool(o.is_gt()),
            None => Logic4::all_x(1, false),
        },
        SimBinaryOp::Ge => match a.cmp_ord(b) {
            Some(o) => Logic4::from_bool(o.is_ge()),
            None => Logic4::all_x(1, false),
        },
    }
}

fn eval_hvl_cmp(op: SimBinaryOp, a: &SimValue, b: &SimValue) -> Logic4 {
    // Handle null / handle / vif / event equality.
    if a.is_null() || b.is_null() {
        let eq = match (a, b) {
            (SimValue::Handle(x), SimValue::Handle(y))
            | (SimValue::Vif(x), SimValue::Vif(y))
            | (SimValue::Event(x), SimValue::Event(y)) => x == y,
            _ => a.is_null() && b.is_null(),
        };
        return match op {
            SimBinaryOp::Eq | SimBinaryOp::CaseEq => Logic4::from_bool(eq),
            SimBinaryOp::Neq | SimBinaryOp::CaseNeq => Logic4::from_bool(!eq),
            _ => Logic4::from_bool(false),
        };
    }
    match (a, b) {
        (SimValue::Handle(x), SimValue::Handle(y))
        | (SimValue::Vif(x), SimValue::Vif(y))
        | (SimValue::Event(x), SimValue::Event(y)) => {
            let eq = x == y;
            match op {
                SimBinaryOp::Eq | SimBinaryOp::CaseEq => Logic4::from_bool(eq),
                SimBinaryOp::Neq | SimBinaryOp::CaseNeq => Logic4::from_bool(!eq),
                _ => Logic4::from_bool(false),
            }
        }
        (SimValue::Chandle(x), SimValue::Chandle(y)) => {
            let eq = x == y;
            match op {
                SimBinaryOp::Eq | SimBinaryOp::CaseEq => Logic4::from_bool(eq),
                SimBinaryOp::Neq | SimBinaryOp::CaseNeq => Logic4::from_bool(!eq),
                _ => Logic4::from_bool(false),
            }
        }
        (SimValue::Str(_), _) | (_, SimValue::Str(_)) => {
            let sa = a.to_sv_string();
            let sb = b.to_sv_string();
            let res = match op {
                SimBinaryOp::Eq | SimBinaryOp::CaseEq => sa == sb,
                SimBinaryOp::Neq | SimBinaryOp::CaseNeq => sa != sb,
                SimBinaryOp::Lt => sa < sb,
                SimBinaryOp::Le => sa <= sb,
                SimBinaryOp::Gt => sa > sb,
                SimBinaryOp::Ge => sa >= sb,
                _ => false,
            };
            Logic4::from_bool(res)
        }
        _ => eval_binary_logic(op, &a.to_logic(), &b.to_logic()),
    }
}

fn parse_sv_atoi(s: &str, radix: u32) -> i64 {
    let trimmed = s.trim_start();
    let (neg, rest) = if let Some(r) = trimmed.strip_prefix('-') {
        (true, r)
    } else if let Some(r) = trimmed.strip_prefix('+') {
        (false, r)
    } else {
        (false, trimmed)
    };
    let mut digits = String::new();
    for ch in rest.chars() {
        if ch == '_' {
            continue;
        }
        if ch.is_digit(radix) {
            digits.push(ch);
        } else {
            break;
        }
    }
    if digits.is_empty() {
        return 0;
    }
    let val = u64::from_str_radix(&digits, radix).unwrap_or(0) as i64;
    if neg {
        val.wrapping_neg()
    } else {
        val
    }
}

fn format_evaluated_items(items: &[EvalFormatItem], current_time: u64) -> String {
    let mut out = String::new();
    let mut i = 0usize;
    while i < items.len() {
        match &items[i] {
            EvalFormatItem::Literal(fmt_str) => {
                let mut chars = fmt_str.chars().peekable();
                while let Some(ch) = chars.next() {
                    if ch != '%' {
                        out.push(ch);
                        continue;
                    }
                    if chars.peek() == Some(&'%') {
                        chars.next();
                        out.push('%');
                        continue;
                    }
                    // Parse optional width / precision prefix (e.g., `0`, `02`, `4`, `0.2`, `.3`).
                    let mut width_str = String::new();
                    let mut prec_str: Option<String> = None;
                    while let Some(&d) = chars.peek() {
                        if d.is_ascii_digit() {
                            if let Some(p) = &mut prec_str {
                                p.push(d);
                            } else {
                                width_str.push(d);
                            }
                            chars.next();
                        } else if d == '.' && prec_str.is_none() {
                            prec_str = Some(String::new());
                            chars.next();
                        } else {
                            break;
                        }
                    }
                    let compact = width_str == "0" && prec_str.is_none();
                    let pad_zero = width_str.starts_with('0') && width_str.len() > 1;
                    let min_width = width_str.parse::<usize>().unwrap_or(0);
                    let precision = prec_str.as_deref().and_then(|s| s.parse::<usize>().ok());
                    let spec = chars.next().unwrap_or('d');
                    let next_val = if i + 1 < items.len() {
                        i += 1;
                        match &items[i] {
                            EvalFormatItem::Value(v) => Some(v),
                            EvalFormatItem::Literal(s) => {
                                out.push_str(s);
                                None
                            }
                        }
                    } else {
                        None
                    };
                    if let Some(val) = next_val {
                        let rendered = match spec {
                            's' | 'S' => val.to_sv_string(),
                            'f' | 'F' => {
                                let v = val.as_f64();
                                let p = precision.unwrap_or(6);
                                format!("{v:.p$}")
                            }
                            'g' | 'G' => {
                                let v = val.as_f64();
                                if let Some(p) = precision {
                                    format!("{v:.p$}")
                                } else {
                                    format!("{v}")
                                }
                            }
                            'e' | 'E' => {
                                let v = val.as_f64();
                                let p = precision.unwrap_or(6);
                                if spec == 'E' {
                                    format!("{v:.p$E}")
                                } else {
                                    format!("{v:.p$e}")
                                }
                            }
                            'h' | 'H' | 'x' | 'X' => {
                                let raw = val.to_logic().format_hex();
                                let raw = if compact {
                                    trim_leading_zero_digits(&raw)
                                } else {
                                    raw
                                };
                                if spec.is_ascii_uppercase() {
                                    raw.to_ascii_uppercase()
                                } else {
                                    raw
                                }
                            }
                            'b' | 'B' => {
                                let raw = val.to_logic().format_bin();
                                if compact {
                                    trim_leading_zero_digits(&raw)
                                } else {
                                    raw
                                }
                            }
                            'o' | 'O' => {
                                let l = val.to_logic();
                                if l.is_known() {
                                    format!("{:o}", l.to_u64().unwrap_or(0))
                                } else {
                                    "x".to_string()
                                }
                            }
                            't' | 'T' => {
                                let t = val.to_logic().to_u64().unwrap_or(current_time);
                                if compact {
                                    t.to_string()
                                } else {
                                    format!("{t:>20}")
                                }
                            }
                            'c' | 'C' => {
                                let byte = val.to_logic().to_u64().unwrap_or(0) as u8;
                                (byte as char).to_string()
                            }
                            'p' | 'P' => val.format_pattern_elem(),
                            _ => val.to_logic().format_dec(),
                        };
                        if min_width > 0 && rendered.len() < min_width {
                            let pad_ch = if pad_zero { '0' } else { ' ' };
                            for _ in 0..(min_width - rendered.len()) {
                                out.push(pad_ch);
                            }
                        }
                        out.push_str(&rendered);
                    }
                }
            }
            EvalFormatItem::Value(val) => match val {
                SimValue::Str(s) => out.push_str(s),
                _ => out.push_str(&val.to_logic().format_dec()),
            },
        }
        i += 1;
    }
    out
}

fn trim_leading_zero_digits(s: &str) -> String {
    let trimmed = s.trim_start_matches('0');
    if trimmed.is_empty() {
        "0".to_string()
    } else {
        trimmed.to_string()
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
                    hvl_ty: None,
                },
                SubroutineParam {
                    slot: acc_slot,
                    name: "acc".to_string(),
                    dir: ParamDir::Inout,
                    width: 32,
                    signed: false,
                    four_state: true,
                    hvl_ty: None,
                },
            ],
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
                hvl_ty: None,
            }],
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
                    hvl_ty: None,
                },
                SubroutineParam {
                    slot: LocalSlot(1),
                    name: "io".to_string(),
                    dir: ParamDir::Inout,
                    width: 16,
                    signed: false,
                    four_state: true,
                    hvl_ty: None,
                },
                SubroutineParam {
                    slot: LocalSlot(2),
                    name: "r".to_string(),
                    dir: ParamDir::Ref,
                    width: 8,
                    signed: false,
                    four_state: true,
                    hvl_ty: None,
                },
            ],
            ret_slot: None,
            ret_width: 16,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
                    hvl_ty: None,
                },
                SubroutineParam {
                    slot: LocalSlot(1),
                    name: "lo".to_string(),
                    dir: ParamDir::Output,
                    width: 4,
                    signed: false,
                    four_state: true,
                    hvl_ty: None,
                },
            ],
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
                hvl_ty: None,
            }],
            ret_slot: None,
            ret_width: 16,
            ret_signed: true,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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

    #[test]
    fn commit_external_writes_wakes_fanout_without_under_ai_and_validates_atomically(
    ) -> SimResult<()> {
        let mut design = mk_design();
        // sig 0: ext_clk, sig 1: ext_d, sig 2: comb_y (= ext_d), sig 3: ff_q (<= ext_d on posedge ext_clk)
        design.signals.push(mk_sig(
            0,
            "ext_clk",
            1,
            false,
            true,
            None,
            Logic4::zero(1, false),
        ));
        design.signals.push(mk_sig(
            1,
            "ext_d",
            8,
            false,
            true,
            None,
            Logic4::zero(8, false),
        ));
        design.signals.push(mk_sig(
            2,
            "comb_y",
            8,
            false,
            true,
            None,
            Logic4::zero(8, false),
        ));
        design.signals.push(mk_sig(
            3,
            "ff_q",
            8,
            false,
            true,
            None,
            Logic4::zero(8, false),
        ));

        // P0: Dataflow `assign comb_y = ext_d`
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "df_comb".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: vec![SignalId(1)],
            writes: vec![SignalId(2)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::Signal(SignalId(2)),
                rhs: SimExpr::Signal(SignalId(1)),
                nonblocking: false,
            },
        });
        // P1: Behavioral `always_ff @(posedge ext_clk) ff_q <= ext_d`
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "ff_proc".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysFf,
            domain: ExecDomain::Behavioral,
            sensitivity: vec![SensitivityItem {
                signal: SignalId(0),
                edge: EdgeKind::Posedge,
            }],
            reads: vec![SignalId(1)],
            writes: vec![SignalId(3)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: vec![SensitivityItem {
                    signal: SignalId(0),
                    edge: EdgeKind::Posedge,
                }],
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(3)),
                    rhs: SimExpr::Signal(SignalId(1)),
                    nonblocking: true,
                }),
            },
        });

        let build_kernel = |backend: Box<dyn ExecutionBackend>| -> Kernel {
            let plan = PartitionPlan::build(&design);
            Kernel::new(design.clone(), plan, backend, true)
        };

        let mut scalar_k = build_kernel(Box::new(CpuScalarBackend));
        let mut scalar_sink = MemoryTraceSink::with_attribution(true);
        scalar_k.initialize(&mut scalar_sink)?;
        assert_eq!(scalar_k.next_event_time(), Some(0));

        // Let time-0 initial processes suspend on `@(posedge ext_clk)`.
        assert_eq!(
            scalar_k.step_time(&mut scalar_sink)?,
            StopReason::StepComplete
        );
        assert_eq!(scalar_k.next_event_time(), None);

        // Pre-validation failure on invalid SignalId leaves earlier writes in the batch untouched.
        let bad_err = scalar_k
            .commit_external_writes(
                &[
                    (SignalId(1), Logic4::from_u64(8, false, 0x77)),
                    (SignalId(99), Logic4::from_bool(true)),
                ],
                &mut scalar_sink,
            )
            .unwrap_err();
        assert!(matches!(bad_err, SimError::Runtime(_)));
        assert_eq!(
            scalar_k.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(0)
        );
        assert!(!scalar_k.under_ai());

        // Commit valid external writes: must NOT taint under_ai, must emit ProcessId(u32::MAX),
        // and must wake both dataflow (comb_y) and behavioral waiter (ff_q) at current_time.
        let changed = scalar_k.commit_external_writes(
            &[
                (SignalId(1), Logic4::from_u64(8, false, 0x5A)),
                (SignalId(0), Logic4::from_bool(true)),
            ],
            &mut scalar_sink,
        )?;
        assert!(changed);
        assert!(!scalar_k.under_ai());
        assert_eq!(scalar_k.next_event_time(), Some(0));
        assert_eq!(
            scalar_k.step_time(&mut scalar_sink)?,
            StopReason::StepComplete
        );
        assert_eq!(
            scalar_k.read_signal(SignalId(2)).and_then(|v| v.to_u64()),
            Some(0x5A)
        );
        assert_eq!(
            scalar_k.read_signal(SignalId(3)).and_then(|v| v.to_u64()),
            Some(0x5A)
        );
        assert!(scalar_sink
            .attributions
            .iter()
            .any(|a| a.signal == SignalId(1)
                && a.process == ProcessId(u32::MAX)
                && a.stmt_id.is_none()));
        assert!(!scalar_k.under_ai());

        if cfg!(feature = "parallel") {
            let backend = build_backend(&ExecutionConfig {
                backend: BackendKind::CpuParallel { threads: Some(2) },
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            })?;
            let mut par_k = build_kernel(backend);
            let mut par_sink = MemoryTraceSink::with_attribution(true);
            par_k.initialize(&mut par_sink)?;
            let _ = par_k.step_time(&mut par_sink)?;
            let _ = par_k.commit_external_writes(
                &[
                    (SignalId(1), Logic4::from_u64(8, false, 0x5A)),
                    (SignalId(0), Logic4::from_bool(true)),
                ],
                &mut par_sink,
            )?;
            let _ = par_k.step_time(&mut par_sink)?;
            assert_eq!(
                par_k.read_signal(SignalId(2)),
                scalar_k.read_signal(SignalId(2))
            );
            assert_eq!(
                par_k.read_signal(SignalId(3)),
                scalar_k.read_signal(SignalId(3))
            );
            assert_eq!(par_sink.events, scalar_sink.events);
            assert_eq!(par_sink.attributions, scalar_sink.attributions);
        }
        Ok(())
    }

    #[test]
    fn phase_hook_cosim_lifecycle_step_time_and_step_delta_parity() -> SimResult<()> {
        use std::cell::RefCell;
        use std::rc::Rc;

        #[derive(Default)]
        struct HookLog {
            inits: usize,
            delta_ends: Vec<(u64, u64)>,
            delta_states: Vec<(u64, u64)>,
            postponed: Vec<u64>,
            postponed_q: Vec<(u64, Option<u64>)>,
            stop_at_time: Option<u64>,
            pending_time: Option<u64>,
            same_time_extra_delta_done: bool,
        }

        struct MockCosimHook {
            log: Rc<RefCell<HookLog>>,
        }

        impl PhaseHook for MockCosimHook {
            fn on_initialize_with_state(
                &mut self,
                _design: &SimDesign,
                _state: &StateBuffer,
                writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                let mut g = self.log.borrow_mut();
                g.inits += 1;
                g.pending_time = Some(10);
                // Initialize `d` (sig 1) = 4 at t=0.
                writes.push((SignalId(1), Logic4::from_u64(8, false, 4)));
                Some(10)
            }

            fn on_delta_end(&mut self, time: u64, delta: u64) {
                self.log.borrow_mut().delta_ends.push((time, delta));
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                delta: u64,
                state: &StateBuffer,
                writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                let mut g = self.log.borrow_mut();
                g.delta_states.push((time, delta));
                if time == 10 && !g.same_time_extra_delta_done {
                    g.same_time_extra_delta_done = true;
                    // First delta at empty t=10 slot: force an extra external delta at t=10 before driving clk/d.
                    return Some(10);
                }
                if time == 10 && state.read(0).and_then(|v| v.to_u64()) == Some(0) {
                    writes.push((SignalId(1), Logic4::from_u64(8, false, 7)));
                    writes.push((SignalId(0), Logic4::from_bool(true)));
                    g.pending_time = None;
                }
                None
            }

            fn on_postponed(&mut self, time: u64) {
                self.log.borrow_mut().postponed.push(time);
            }

            fn on_postponed_with_state(&mut self, time: u64, state: &StateBuffer) -> bool {
                let mut g = self.log.borrow_mut();
                let q_val = state.read(2).and_then(|v| v.to_u64());
                g.postponed_q.push((time, q_val));
                g.stop_at_time == Some(time)
            }

            fn next_pending_time(&mut self, _current_time: u64) -> Option<u64> {
                self.log.borrow().pending_time
            }
        }

        let mut design = mk_design();
        design.signals.push(mk_sig(
            0,
            "clk",
            1,
            false,
            true,
            None,
            Logic4::zero(1, false),
        ));
        design
            .signals
            .push(mk_sig(1, "d", 8, false, true, None, Logic4::zero(8, false)));
        design
            .signals
            .push(mk_sig(2, "q", 8, false, true, None, Logic4::zero(8, false)));
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "ff".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysFf,
            domain: ExecDomain::Behavioral,
            sensitivity: vec![SensitivityItem {
                signal: SignalId(0),
                edge: EdgeKind::Posedge,
            }],
            reads: vec![SignalId(1)],
            writes: vec![SignalId(2)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: vec![SensitivityItem {
                    signal: SignalId(0),
                    edge: EdgeKind::Posedge,
                }],
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(2)),
                    rhs: SimExpr::Signal(SignalId(1)),
                    nonblocking: true,
                }),
            },
        });

        // 1. Run via run_until (step_time_inner).
        let log_time = Rc::new(RefCell::new(HookLog::default()));
        let mut k_time = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        k_time.set_phase_hook(Some(Box::new(MockCosimHook {
            log: Rc::clone(&log_time),
        })));
        let mut sink_time = MemoryTraceSink::default();
        assert_eq!(k_time.run_until(20, &mut sink_time)?, StopReason::NoEvents);
        assert_eq!(
            k_time.read_signal(SignalId(2)).and_then(|v| v.to_u64()),
            Some(7)
        );
        assert!(!k_time.under_ai());

        // 2. Run via step_delta loop and verify bit-exact parity of state, trace, and hooks.
        let log_delta = Rc::new(RefCell::new(HookLog::default()));
        let mut k_delta = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        k_delta.set_phase_hook(Some(Box::new(MockCosimHook {
            log: Rc::clone(&log_delta),
        })));
        let mut sink_delta = MemoryTraceSink::default();
        loop {
            match k_delta.step_delta(&mut sink_delta)? {
                StopReason::StepComplete => {}
                StopReason::NoEvents => break,
                other => return Err(SimError::Runtime(format!("unexpected stop {other:?}"))),
            }
        }
        assert_eq!(k_delta.current_time(), k_time.current_time());
        assert_eq!(k_delta.delta_count(), k_time.delta_count());
        assert_eq!(
            k_delta.read_signal(SignalId(2)),
            k_time.read_signal(SignalId(2))
        );
        assert_eq!(sink_delta.events, sink_time.events);

        let lt = log_time.borrow();
        let ld = log_delta.borrow();
        assert_eq!(lt.inits, 1);
        assert_eq!(ld.inits, 1);
        assert_eq!(lt.delta_ends, ld.delta_ends);
        assert_eq!(lt.delta_states, ld.delta_states);
        assert_eq!(lt.postponed, vec![0, 10]);
        assert_eq!(ld.postponed, vec![0, 10]);
        assert_eq!(lt.postponed_q, vec![(0, Some(0)), (10, Some(7))]);
        assert_eq!(ld.postponed_q, vec![(0, Some(0)), (10, Some(7))]);

        // 3. Verify on_postponed_with_state returning true produces StopReason::Stopped in both modes.
        let log_stop_t = Rc::new(RefCell::new(HookLog {
            stop_at_time: Some(10),
            ..HookLog::default()
        }));
        let mut k_stop_t = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_stop_t.set_phase_hook(Some(Box::new(MockCosimHook { log: log_stop_t })));
        let mut null_sink = crate::trace::NullSink;
        assert_eq!(k_stop_t.run_until(20, &mut null_sink)?, StopReason::Stopped);
        assert_eq!(k_stop_t.current_time(), 10);

        let log_stop_d = Rc::new(RefCell::new(HookLog {
            stop_at_time: Some(10),
            ..HookLog::default()
        }));
        let mut k_stop_d = Kernel::new(
            design,
            PartitionPlan::build(&mk_design()),
            Box::new(CpuScalarBackend),
            false,
        );
        k_stop_d.set_phase_hook(Some(Box::new(MockCosimHook { log: log_stop_d })));
        let mut stop_reason = StopReason::StepComplete;
        while stop_reason == StopReason::StepComplete {
            stop_reason = k_stop_d.step_delta(&mut null_sink)?;
        }
        assert_eq!(stop_reason, StopReason::Stopped);
        assert_eq!(k_stop_d.current_time(), 10);
        Ok(())
    }

    #[test]
    fn phase_hook_run_until_pending_time_boundaries_and_loop_guard() -> SimResult<()> {
        struct PendingOnlyHook {
            pending_after_10: Option<u64>,
            pending_always: Option<u64>,
            loop_same_time: bool,
            stop_on_init_change: bool,
        }

        impl PhaseHook for PendingOnlyHook {
            fn on_signal_change(&mut self, _time: u64, _signal: SignalId, _value: &Logic4) -> bool {
                self.stop_on_init_change
            }

            fn on_initialize_with_state(
                &mut self,
                _design: &SimDesign,
                _state: &StateBuffer,
                writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                if self.stop_on_init_change {
                    writes.push((SignalId(0), Logic4::from_bool(true)));
                }
                None
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                _delta: u64,
                _state: &StateBuffer,
                _writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                if self.loop_same_time {
                    Some(time)
                } else {
                    None
                }
            }

            fn next_pending_time(&mut self, current_time: u64) -> Option<u64> {
                if current_time >= 10 && self.pending_after_10.is_some() {
                    self.pending_after_10
                } else {
                    self.pending_always
                }
            }
        }

        let mut design = mk_design();
        design
            .signals
            .push(mk_sig(0, "a", 1, false, true, None, Logic4::zero(1, false)));

        // 1. next_pending_time > max_time on empty wheel -> TimeLimit without mutating wheel.
        let mut k = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            false,
        );
        k.set_phase_hook(Some(Box::new(PendingOnlyHook {
            pending_after_10: None,
            pending_always: Some(50),
            loop_same_time: false,
            stop_on_init_change: false,
        })));
        let mut null_sink = crate::trace::NullSink;
        assert_eq!(k.run_until(20, &mut null_sink)?, StopReason::TimeLimit);
        assert_eq!(k.next_event_time(), None);

        // 2. next_pending_time <= current_time (both < and ==) is ignored -> NoEvents.
        let mut design_t10 = design.clone();
        design_t10.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "p".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Delay {
                ticks: SimExpr::Const(Logic4::from_u64(32, false, 10)),
                body: Box::new(Stmt::Block(Vec::new())),
            },
        });
        for stale_t in [5u64, 10u64] {
            let mut k_past = Kernel::new(
                design_t10.clone(),
                PartitionPlan::build(&design_t10),
                Box::new(CpuScalarBackend),
                false,
            );
            k_past.set_phase_hook(Some(Box::new(PendingOnlyHook {
                pending_after_10: Some(stale_t),
                pending_always: None,
                loop_same_time: false,
                stop_on_init_change: false,
            })));
            assert_eq!(k_past.run_until(20, &mut null_sink)?, StopReason::NoEvents);
            assert_eq!(k_past.current_time(), 10);
        }

        // 3. on_initialize_with_state triggering on_signal_change stop returns StopReason::Stopped.
        let mut k_init_stop = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_init_stop.set_phase_hook(Some(Box::new(PendingOnlyHook {
            pending_after_10: None,
            pending_always: None,
            loop_same_time: false,
            stop_on_init_change: true,
        })));
        assert_eq!(
            k_init_stop.run_until(20, &mut null_sink)?,
            StopReason::Stopped
        );

        // 4. Infinite Some(current_time) delta loop hits MAX_DELTA_CYCLES error.
        let mut k_loop = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_loop.set_phase_hook(Some(Box::new(PendingOnlyHook {
            pending_after_10: None,
            pending_always: None,
            loop_same_time: true,
            stop_on_init_change: false,
        })));
        let err = k_loop.step_time(&mut null_sink).unwrap_err();
        assert!(matches!(err, SimError::Runtime(_)));
        Ok(())
    }

    #[test]
    fn step_delta_max_delta_cycles_enforced_and_consistent() -> SimResult<()> {
        use std::cell::Cell;
        use std::rc::Rc;

        #[derive(Default)]
        struct HookCounts {
            delta_end: Cell<u32>,
            delta_end_with_state: Cell<u32>,
            postponed: Cell<u32>,
        }

        struct SameTimeLoopHook {
            counts: Rc<HookCounts>,
            loop_same_time: bool,
        }

        impl PhaseHook for SameTimeLoopHook {
            fn on_delta_end(&mut self, _time: u64, _delta: u64) {
                self.counts.delta_end.set(self.counts.delta_end.get() + 1);
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                _delta: u64,
                _state: &StateBuffer,
                _writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                self.counts
                    .delta_end_with_state
                    .set(self.counts.delta_end_with_state.get() + 1);
                if self.loop_same_time {
                    Some(time)
                } else {
                    None
                }
            }

            fn on_postponed(&mut self, _time: u64) {
                self.counts.postponed.set(self.counts.postponed.get() + 1);
            }
        }

        let mut null_sink = crate::trace::NullSink;

        // (a) + (b) `PendingOnlyHook { loop_same_time: true }` aborts in `step_delta` at MAX_DELTA_CYCLES,
        // matches `step_time` parity, and repeated `step_delta` calls stay `Err` without calling hooks again.
        let mut empty_design = mk_design();
        empty_design
            .signals
            .push(mk_sig(0, "a", 1, false, true, None, Logic4::zero(1, false)));

        let counts_time = Rc::new(HookCounts::default());
        let mut k_time = Kernel::new(
            empty_design.clone(),
            PartitionPlan::build(&empty_design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_time.set_phase_hook(Some(Box::new(SameTimeLoopHook {
            counts: Rc::clone(&counts_time),
            loop_same_time: true,
        })));
        let err_time = k_time.step_time(&mut null_sink).unwrap_err();
        assert_eq!(err_time.code(), "E_RUNTIME");
        assert_eq!(counts_time.delta_end_with_state.get(), MAX_DELTA_CYCLES);
        assert_eq!(counts_time.postponed.get(), 0);

        let counts_delta = Rc::new(HookCounts::default());
        let mut k_delta = Kernel::new(
            empty_design.clone(),
            PartitionPlan::build(&empty_design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_delta.set_phase_hook(Some(Box::new(SameTimeLoopHook {
            counts: Rc::clone(&counts_delta),
            loop_same_time: true,
        })));
        for _ in 0..MAX_DELTA_CYCLES {
            assert_eq!(
                k_delta.step_delta(&mut null_sink)?,
                StopReason::StepComplete
            );
        }
        assert_eq!(k_delta.time_delta, MAX_DELTA_CYCLES);
        let err_delta = k_delta.step_delta(&mut null_sink).unwrap_err();
        assert_eq!(err_delta.code(), err_time.code());
        assert_eq!(
            counts_delta.delta_end_with_state.get(),
            counts_time.delta_end_with_state.get()
        );
        assert_eq!(counts_delta.postponed.get(), 0);

        // (b) Repeated `step_delta` calls stay `Err` without invoking delta/postponed hooks again.
        for _ in 0..3 {
            let err_repeat = k_delta.step_delta(&mut null_sink).unwrap_err();
            assert_eq!(err_repeat.code(), "E_RUNTIME");
            assert_eq!(counts_delta.delta_end_with_state.get(), MAX_DELTA_CYCLES);
            assert_eq!(counts_delta.delta_end.get(), 0);
            assert_eq!(counts_delta.postponed.get(), 0);
        }

        // (a) + (b) Zero-delay NBA loop (`always @(a) a <= ~a; initial #1 a = 1'b1;`).
        let mut nba_design = mk_design();
        nba_design
            .signals
            .push(mk_sig(0, "a", 1, false, true, None, Logic4::zero(1, false)));
        nba_design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "nba_loop".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Always,
            domain: ExecDomain::Behavioral,
            sensitivity: vec![SensitivityItem {
                signal: SignalId(0),
                edge: EdgeKind::Any,
            }],
            reads: vec![SignalId(0)],
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: vec![SensitivityItem {
                    signal: SignalId(0),
                    edge: EdgeKind::Any,
                }],
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Unary {
                        op: crate::ir::SimUnaryOp::BitNot,
                        arg: Box::new(SimExpr::Signal(SignalId(0))),
                    },
                    nonblocking: true,
                }),
            },
        });
        nba_design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "kick".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Delay {
                ticks: SimExpr::Const(Logic4::from_u64(32, false, 1)),
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Const(Logic4::from_bool(true)),
                    nonblocking: false,
                }),
            },
        });

        let nba_counts_t = Rc::new(HookCounts::default());
        let mut k_nba_t = Kernel::new(
            nba_design.clone(),
            PartitionPlan::build(&nba_design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_nba_t.set_phase_hook(Some(Box::new(SameTimeLoopHook {
            counts: Rc::clone(&nba_counts_t),
            loop_same_time: false,
        })));
        assert_eq!(k_nba_t.step_time(&mut null_sink)?, StopReason::StepComplete);
        let err_nba_t = k_nba_t.step_time(&mut null_sink).unwrap_err();
        assert_eq!(err_nba_t.code(), "E_RUNTIME");

        let nba_counts_d = Rc::new(HookCounts::default());
        let mut k_nba_d = Kernel::new(
            nba_design.clone(),
            PartitionPlan::build(&nba_design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_nba_d.set_phase_hook(Some(Box::new(SameTimeLoopHook {
            counts: Rc::clone(&nba_counts_d),
            loop_same_time: false,
        })));
        // t=0 takes 1 delta, t=1 takes MAX_DELTA_CYCLES deltas before aborting.
        let mut ok_steps = 0u32;
        let err_nba_d = loop {
            match k_nba_d.step_delta(&mut null_sink) {
                Ok(StopReason::StepComplete) => ok_steps += 1,
                Ok(other) => panic!("expected StepComplete or Runtime error, got {other:?}"),
                Err(e) => break e,
            }
        };
        assert_eq!(ok_steps, MAX_DELTA_CYCLES + 1);
        assert_eq!(err_nba_d.code(), err_nba_t.code());
        assert_eq!(
            nba_counts_d.delta_end_with_state.get(),
            nba_counts_t.delta_end_with_state.get()
        );
        assert_eq!(nba_counts_d.delta_end.get(), nba_counts_t.delta_end.get());
        let saved_de = nba_counts_d.delta_end.get();
        let saved_des = nba_counts_d.delta_end_with_state.get();
        let saved_pp = nba_counts_d.postponed.get();
        for _ in 0..2 {
            assert_eq!(
                k_nba_d.step_delta(&mut null_sink).unwrap_err().code(),
                "E_RUNTIME"
            );
            assert_eq!(nba_counts_d.delta_end.get(), saved_de);
            assert_eq!(nba_counts_d.delta_end_with_state.get(), saved_des);
            assert_eq!(nba_counts_d.postponed.get(), saved_pp);
        }

        // (c) Mixed `step_delta` -> `step_time` shares the per-timestamp `MAX_DELTA_CYCLES` cap.
        let mixed_counts = Rc::new(HookCounts::default());
        let mut k_mixed = Kernel::new(
            empty_design.clone(),
            PartitionPlan::build(&empty_design),
            Box::new(CpuScalarBackend),
            false,
        );
        k_mixed.set_phase_hook(Some(Box::new(SameTimeLoopHook {
            counts: Rc::clone(&mixed_counts),
            loop_same_time: true,
        })));
        let half = 60_000u32;
        for _ in 0..half {
            assert_eq!(
                k_mixed.step_delta(&mut null_sink)?,
                StopReason::StepComplete
            );
        }
        assert_eq!(k_mixed.time_delta, half);
        let err_mixed = k_mixed.step_time(&mut null_sink).unwrap_err();
        assert_eq!(err_mixed.code(), "E_RUNTIME");
        assert_eq!(mixed_counts.delta_end_with_state.get(), MAX_DELTA_CYCLES);
        assert_eq!(k_mixed.time_delta, MAX_DELTA_CYCLES);
        // Immediate `step_time` after full `step_delta` budget also aborts with 0 extra hook calls.
        assert_eq!(
            k_mixed.step_time(&mut null_sink).unwrap_err().code(),
            "E_RUNTIME"
        );
        assert_eq!(mixed_counts.delta_end_with_state.get(), MAX_DELTA_CYCLES);

        // (d) Slot finishing cleanly at exact `MAX_DELTA_CYCLES` (`100_000`) deltas:
        // (d1) empty wheel afterwards -> `NoEvents`
        // (d2) future timestamp afterwards -> resets `time_delta` and completes cleanly.
        let make_exact_max_design = |with_t10: bool| -> SimDesign {
            let mut d = mk_design();
            d.signals.push(mk_sig(
                0,
                "cnt",
                32,
                false,
                false,
                None,
                Logic4::zero(32, false),
            ));
            if with_t10 {
                d.signals.push(mk_sig(
                    1,
                    "done",
                    1,
                    false,
                    false,
                    None,
                    Logic4::zero(1, false),
                ));
            }
            d.processes.push(ProcessDecl {
                id: ProcessId(0),
                name: "inc_to_max".to_string(),
                scope: ScopeId(0),
                kind: ProcessKind::Always,
                domain: ExecDomain::Behavioral,
                sensitivity: vec![SensitivityItem {
                    signal: SignalId(0),
                    edge: EdgeKind::Any,
                }],
                reads: vec![SignalId(0)],
                writes: vec![SignalId(0)],
                array_reads: Vec::new(),
                array_writes: Vec::new(),
                body: Stmt::EventWait {
                    events: vec![SensitivityItem {
                        signal: SignalId(0),
                        edge: EdgeKind::Any,
                    }],
                    body: Box::new(Stmt::If {
                        cond: SimExpr::Binary {
                            op: SimBinaryOp::Lt,
                            lhs: Box::new(SimExpr::Signal(SignalId(0))),
                            rhs: Box::new(SimExpr::Const(Logic4::from_u64(
                                32,
                                false,
                                u64::from(MAX_DELTA_CYCLES - 1),
                            ))),
                        },
                        then_branch: Box::new(Stmt::Assign {
                            lhs: LhsTarget::Signal(SignalId(0)),
                            rhs: SimExpr::Binary {
                                op: SimBinaryOp::Add,
                                lhs: Box::new(SimExpr::Signal(SignalId(0))),
                                rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, false, 1))),
                            },
                            nonblocking: true,
                        }),
                        else_branch: None,
                    }),
                },
            });
            d.processes.push(ProcessDecl {
                id: ProcessId(1),
                name: "init_cnt".to_string(),
                scope: ScopeId(0),
                kind: ProcessKind::Initial,
                domain: ExecDomain::Behavioral,
                sensitivity: Vec::new(),
                reads: Vec::new(),
                writes: vec![SignalId(0)],
                array_reads: Vec::new(),
                array_writes: Vec::new(),
                body: Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(32, false, 1)),
                    nonblocking: true,
                },
            });
            if with_t10 {
                d.processes.push(ProcessDecl {
                    id: ProcessId(2),
                    name: "later".to_string(),
                    scope: ScopeId(0),
                    kind: ProcessKind::Initial,
                    domain: ExecDomain::Behavioral,
                    sensitivity: Vec::new(),
                    reads: Vec::new(),
                    writes: vec![SignalId(1)],
                    array_reads: Vec::new(),
                    array_writes: Vec::new(),
                    body: Stmt::Delay {
                        ticks: SimExpr::Const(Logic4::from_u64(32, false, 10)),
                        body: Box::new(Stmt::Assign {
                            lhs: LhsTarget::Signal(SignalId(1)),
                            rhs: SimExpr::Const(Logic4::from_bool(true)),
                            nonblocking: false,
                        }),
                    },
                });
            }
            d
        };

        // (d1) Clean `MAX_DELTA_CYCLES` slot followed by `NoEvents`.
        let d_empty_after = make_exact_max_design(false);
        let mut k_d1 = Kernel::new(
            d_empty_after.clone(),
            PartitionPlan::build(&d_empty_after),
            Box::new(CpuScalarBackend),
            false,
        );
        for _ in 0..MAX_DELTA_CYCLES {
            assert_eq!(k_d1.step_delta(&mut null_sink)?, StopReason::StepComplete);
        }
        assert_eq!(k_d1.time_delta, MAX_DELTA_CYCLES);
        assert_eq!(
            k_d1.read_signal(SignalId(0)).and_then(|v| v.to_u64()),
            Some(u64::from(MAX_DELTA_CYCLES - 1))
        );
        assert_eq!(k_d1.step_delta(&mut null_sink)?, StopReason::NoEvents);

        // (d2) Clean `MAX_DELTA_CYCLES` slot at t=0 followed by t=10 resets `time_delta`.
        let d_with_t10 = make_exact_max_design(true);
        let mut k_d2 = Kernel::new(
            d_with_t10.clone(),
            PartitionPlan::build(&d_with_t10),
            Box::new(CpuScalarBackend),
            false,
        );
        for _ in 0..MAX_DELTA_CYCLES {
            assert_eq!(k_d2.step_delta(&mut null_sink)?, StopReason::StepComplete);
        }
        assert_eq!(k_d2.current_time(), 0);
        assert_eq!(k_d2.time_delta, MAX_DELTA_CYCLES);
        assert_eq!(k_d2.step_delta(&mut null_sink)?, StopReason::StepComplete);
        assert_eq!(k_d2.current_time(), 10);
        assert_eq!(k_d2.time_delta, 1);
        assert_eq!(
            k_d2.read_signal(SignalId(1)).and_then(|v| v.to_u64()),
            Some(1)
        );
        assert_eq!(k_d2.step_delta(&mut null_sink)?, StopReason::NoEvents);

        // Parity check for `step_time` on the exact `MAX_DELTA_CYCLES` slot + next timestamp.
        let mut k_d2_t = Kernel::new(
            d_with_t10.clone(),
            PartitionPlan::build(&d_with_t10),
            Box::new(CpuScalarBackend),
            false,
        );
        assert_eq!(k_d2_t.step_time(&mut null_sink)?, StopReason::StepComplete);
        assert_eq!(k_d2_t.current_time(), 0);
        assert_eq!(k_d2_t.time_delta, MAX_DELTA_CYCLES);
        assert_eq!(k_d2_t.step_time(&mut null_sink)?, StopReason::StepComplete);
        assert_eq!(k_d2_t.current_time(), 10);
        assert_eq!(k_d2_t.time_delta, 1);
        assert_eq!(k_d2_t.step_time(&mut null_sink)?, StopReason::NoEvents);
        Ok(())
    }

    #[test]
    fn mid_slot_stop_resume_preserves_time_delta_and_attribution_parity() -> SimResult<()> {
        #[derive(Clone, Copy)]
        enum Mode {
            RunUntil,
            StepTime,
            StepDelta,
        }

        struct MidSlotStopHook {
            driven_t10: bool,
            stopped_once: bool,
        }

        impl PhaseHook for MidSlotStopHook {
            fn on_signal_change(&mut self, time: u64, signal: SignalId, value: &Logic4) -> bool {
                if time == 10
                    && signal == SignalId(2)
                    && value.to_u64() == Some(15)
                    && !self.stopped_once
                {
                    self.stopped_once = true;
                    return true;
                }
                false
            }

            fn on_initialize_with_state(
                &mut self,
                _design: &SimDesign,
                _state: &StateBuffer,
                _writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                Some(10)
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                _delta: u64,
                _state: &StateBuffer,
                writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                if time == 10 && !self.driven_t10 {
                    self.driven_t10 = true;
                    writes.push((SignalId(1), Logic4::from_u64(8, false, 5)));
                    writes.push((SignalId(0), Logic4::from_bool(true)));
                }
                None
            }
        }

        let mut design = mk_design();
        design.signals.push(mk_sig(
            0,
            "clk",
            1,
            false,
            true,
            None,
            Logic4::zero(1, false),
        ));
        design
            .signals
            .push(mk_sig(1, "a", 8, false, true, None, Logic4::zero(8, false)));
        design
            .signals
            .push(mk_sig(2, "b", 8, false, true, None, Logic4::zero(8, false)));

        // Process 0: always_ff @(posedge clk) a <= 8'd2;
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "ff_a".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysFf,
            domain: ExecDomain::Behavioral,
            sensitivity: vec![SensitivityItem {
                signal: SignalId(0),
                edge: EdgeKind::Posedge,
            }],
            reads: Vec::new(),
            writes: vec![SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::EventWait {
                events: vec![SensitivityItem {
                    signal: SignalId(0),
                    edge: EdgeKind::Posedge,
                }],
                body: Box::new(Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 2)),
                    nonblocking: true,
                }),
            },
        });
        // Process 1: always @(a) b = a + 8'd10;
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "comb_b".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Always,
            domain: ExecDomain::Behavioral,
            sensitivity: vec![SensitivityItem {
                signal: SignalId(1),
                edge: EdgeKind::Any,
            }],
            reads: vec![SignalId(1)],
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
                        lhs: Box::new(SimExpr::Signal(SignalId(1))),
                        rhs: Box::new(SimExpr::Const(Logic4::from_u64(8, false, 10))),
                    },
                    nonblocking: false,
                }),
            },
        });

        let run_mode = |mode: Mode| -> SimResult<(u64, u64, MemoryTraceSink, Logic4, Logic4)> {
            let mut k = Kernel::new(
                design.clone(),
                PartitionPlan::build(&design),
                Box::new(CpuScalarBackend),
                true,
            );
            k.set_phase_hook(Some(Box::new(MidSlotStopHook {
                driven_t10: false,
                stopped_once: false,
            })));
            let mut sink = MemoryTraceSink::with_attribution(true);
            let mut saw_stop = false;
            match mode {
                Mode::RunUntil => {
                    assert_eq!(k.run_until(50, &mut sink)?, StopReason::Stopped);
                    assert_eq!(k.current_time(), 10);
                    saw_stop = true;
                    assert_eq!(k.run_until(50, &mut sink)?, StopReason::NoEvents);
                }
                Mode::StepTime => loop {
                    match k.step_time(&mut sink)? {
                        StopReason::StepComplete => {}
                        StopReason::Stopped => {
                            assert_eq!(k.current_time(), 10);
                            assert!(!saw_stop);
                            saw_stop = true;
                        }
                        StopReason::NoEvents => break,
                        other => {
                            return Err(SimError::Runtime(format!("unexpected stop {other:?}")))
                        }
                    }
                },
                Mode::StepDelta => loop {
                    match k.step_delta(&mut sink)? {
                        StopReason::StepComplete => {}
                        StopReason::Stopped => {
                            assert_eq!(k.current_time(), 10);
                            assert!(!saw_stop);
                            saw_stop = true;
                        }
                        StopReason::NoEvents => break,
                        other => {
                            return Err(SimError::Runtime(format!("unexpected stop {other:?}")))
                        }
                    }
                },
            }
            assert!(saw_stop);
            let a_val = k
                .read_signal(SignalId(1))
                .ok_or_else(|| SimError::Runtime("missing a".to_string()))?;
            let b_val = k
                .read_signal(SignalId(2))
                .ok_or_else(|| SimError::Runtime("missing b".to_string()))?;
            Ok((k.current_time(), k.delta_count(), sink, a_val, b_val))
        };

        let (t_run, dc_run, s_run, a_run, b_run) = run_mode(Mode::RunUntil)?;
        let (t_time, dc_time, s_time, a_time, b_time) = run_mode(Mode::StepTime)?;
        let (t_delta, dc_delta, s_delta, a_delta, b_delta) = run_mode(Mode::StepDelta)?;

        assert_eq!(a_run.to_u64(), Some(2));
        assert_eq!(b_run.to_u64(), Some(12));
        assert_eq!((t_run, dc_run), (t_time, dc_time));
        assert_eq!((t_run, dc_run), (t_delta, dc_delta));
        assert_eq!((&a_run, &b_run), (&a_time, &b_time));
        assert_eq!((&a_run, &b_run), (&a_delta, &b_delta));
        assert_eq!(s_run.events, s_time.events);
        assert_eq!(s_run.events, s_delta.events);
        assert_eq!(s_run.attributions, s_time.attributions);
        assert_eq!(s_run.attributions, s_delta.attributions);

        // Verify strictly increasing delta indices at t=10 for `a` (external at delta 0, NBA at delta 1)
        // and `b` (15 at delta 1, 12 at delta 2).
        let a_t10_deltas: Vec<(u32, ProcessId)> = s_run
            .attributions
            .iter()
            .filter(|attr| attr.time == 10 && attr.signal == SignalId(1))
            .map(|attr| (attr.delta, attr.process))
            .collect();
        assert_eq!(
            a_t10_deltas,
            vec![(0, ProcessId(u32::MAX)), (1, ProcessId(0))]
        );
        let b_t10_deltas: Vec<u32> = s_run
            .attributions
            .iter()
            .filter(|attr| attr.time == 10 && attr.signal == SignalId(2))
            .map(|attr| attr.delta)
            .collect();
        assert_eq!(b_t10_deltas, vec![1, 2]);
        Ok(())
    }

    #[test]
    fn step_time_and_step_delta_emit_on_time_zero_once() -> SimResult<()> {
        #[derive(Default)]
        struct LoggingTraceSink {
            calls: Vec<String>,
        }

        impl TraceSink for LoggingTraceSink {
            fn on_header(&mut self, _design: &SimDesign) -> SimResult<()> {
                self.calls.push("header".to_string());
                Ok(())
            }

            fn on_initial(&mut self, _values: &[(SignalId, Logic4)]) -> SimResult<()> {
                self.calls.push("initial".to_string());
                Ok(())
            }

            fn on_time(&mut self, time: u64) -> SimResult<()> {
                self.calls.push(format!("time({time})"));
                Ok(())
            }

            fn on_change(&mut self, signal: SignalId, _value: &Logic4) -> SimResult<()> {
                self.calls.push(format!("change({})", signal.0));
                Ok(())
            }

            fn on_finish(&mut self, end_time: u64) -> SimResult<()> {
                self.calls.push(format!("finish({end_time})"));
                Ok(())
            }
        }

        struct InitWriteHook;
        impl PhaseHook for InitWriteHook {
            fn on_initialize_with_state(
                &mut self,
                _design: &SimDesign,
                _state: &StateBuffer,
                writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                writes.push((SignalId(1), Logic4::from_u64(8, false, 9)));
                None
            }
        }

        let mut design = mk_design();
        design
            .signals
            .push(mk_sig(0, "a", 8, false, true, None, Logic4::zero(8, false)));
        design
            .signals
            .push(mk_sig(1, "b", 8, false, true, None, Logic4::zero(8, false)));
        design.scopes[0].signals = vec![SignalId(0), SignalId(1)];
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "p0".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 1)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 2)),
                    nonblocking: true,
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 10)),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(0)),
                        rhs: SimExpr::Const(Logic4::from_u64(8, false, 3)),
                        nonblocking: false,
                    }),
                },
            ]),
        });

        // 1. step_time vs step_delta emit identical trace sequences with single time(0) & time(10).
        let mut k_time = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        let mut log_time = LoggingTraceSink::default();
        while k_time.step_time(&mut log_time)? != StopReason::NoEvents {}

        let mut k_delta = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        let mut log_delta = LoggingTraceSink::default();
        assert_eq!(
            k_delta.step_delta(&mut log_delta)?,
            StopReason::StepComplete
        );
        assert_eq!(
            log_delta.calls.get(0..3),
            Some(
                &[
                    "header".to_string(),
                    "initial".to_string(),
                    "time(0)".to_string()
                ][..]
            )
        );
        while k_delta.step_delta(&mut log_delta)? != StopReason::NoEvents {}

        assert_eq!(log_delta.calls, log_time.calls);
        assert_eq!(
            log_delta
                .calls
                .iter()
                .filter(|c| c.as_str() == "time(0)")
                .count(),
            1
        );
        assert_eq!(
            log_delta
                .calls
                .iter()
                .filter(|c| c.as_str() == "time(10)")
                .count(),
            1
        );

        // 2. With on_initialize_with_state writing at t=0, time(0) is still emitted exactly once.
        let mut k_init_t = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        k_init_t.set_phase_hook(Some(Box::new(InitWriteHook)));
        let mut log_init_t = LoggingTraceSink::default();
        while k_init_t.step_time(&mut log_init_t)? != StopReason::NoEvents {}

        let mut k_init_d = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        k_init_d.set_phase_hook(Some(Box::new(InitWriteHook)));
        let mut log_init_d = LoggingTraceSink::default();
        while k_init_d.step_delta(&mut log_init_d)? != StopReason::NoEvents {}

        assert_eq!(log_init_d.calls, log_init_t.calls);
        assert_eq!(
            log_init_d
                .calls
                .iter()
                .filter(|c| c.as_str() == "time(0)")
                .count(),
            1
        );

        // 3. Kernel::snapshot / restore preserves last_trace_time across NullSink probes.
        let mut k_snap = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        let mut log_real = LoggingTraceSink::default();
        assert_eq!(k_snap.step_time(&mut log_real)?, StopReason::StepComplete);
        assert!(log_real.calls.iter().any(|c| c == "time(0)"));
        let snap = k_snap.snapshot();
        let mut null_sink = crate::trace::NullSink;
        assert_eq!(k_snap.run_until(20, &mut null_sink)?, StopReason::NoEvents);
        k_snap.restore(&snap);
        assert_eq!(k_snap.step_time(&mut log_real)?, StopReason::StepComplete);
        assert_eq!(
            log_real
                .calls
                .iter()
                .filter(|c| c.as_str() == "time(10)")
                .count(),
            1
        );

        // 4. VcdSink timestamps remain strictly monotonic across TimeLimit -> resume.
        let mut vcd_design = mk_design();
        vcd_design
            .signals
            .push(mk_sig(0, "a", 1, false, true, None, Logic4::zero(1, false)));
        vcd_design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "vcd_p".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::Initial,
            domain: ExecDomain::Behavioral,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 10)),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(0)),
                        rhs: SimExpr::Const(Logic4::from_bool(true)),
                        nonblocking: false,
                    }),
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 10)),
                    body: Box::new(Stmt::Assign {
                        lhs: LhsTarget::Signal(SignalId(0)),
                        rhs: SimExpr::Const(Logic4::from_bool(false)),
                        nonblocking: false,
                    }),
                },
            ]),
        });
        let mut k_vcd = Kernel::new(
            vcd_design,
            PartitionPlan::build(&mk_design()),
            Box::new(CpuScalarBackend),
            true,
        );
        let vcd_buf = Vec::<u8>::new();
        let mut vcd_sink = crate::trace::VcdSink::new(vcd_buf);
        assert_eq!(k_vcd.run_until(10, &mut vcd_sink)?, StopReason::TimeLimit);
        assert_eq!(k_vcd.run_until(30, &mut vcd_sink)?, StopReason::NoEvents);
        let vcd_text = String::from_utf8(vcd_sink.into_inner())
            .map_err(|e| SimError::Runtime(format!("invalid vcd utf8: {e}")))?;
        let timestamps: Vec<u64> = vcd_text
            .lines()
            .filter_map(|line| line.strip_prefix('#')?.parse::<u64>().ok())
            .collect();
        assert_eq!(timestamps, vec![0, 10, 20]);
        Ok(())
    }

    #[cfg(feature = "fst")]
    #[test]
    fn fst_resumes_cleanly_after_mid_slot_stop_at_t0_and_nonzero() -> SimResult<()> {
        use fst_reader::{FstFilter, FstReader, FstSignalValue};
        use std::io::Cursor;

        struct StopOnASeqHook {
            stops: Vec<(u64, u64)>,
        }

        impl PhaseHook for StopOnASeqHook {
            fn on_signal_change(&mut self, time: u64, signal: SignalId, value: &Logic4) -> bool {
                if signal == SignalId(0) {
                    if let Some(v) = value.to_u64() {
                        if (time == 0 && v == 1) || (time == 10 && v == 3) {
                            self.stops.push((time, v));
                            return true;
                        }
                    }
                }
                false
            }
        }

        let mut design = mk_design();
        design
            .signals
            .push(mk_sig(0, "a", 8, false, true, None, Logic4::zero(8, false)));
        design
            .signals
            .push(mk_sig(1, "b", 8, false, true, None, Logic4::zero(8, false)));
        design.scopes[0].signals = vec![SignalId(0), SignalId(1)];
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
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 1)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 2)),
                    nonblocking: true,
                },
                Stmt::Delay {
                    ticks: SimExpr::Const(Logic4::from_u64(32, false, 10)),
                    body: Box::new(Stmt::Block(vec![
                        Stmt::Assign {
                            lhs: LhsTarget::Signal(SignalId(0)),
                            rhs: SimExpr::Const(Logic4::from_u64(8, false, 3)),
                            nonblocking: false,
                        },
                        Stmt::Assign {
                            lhs: LhsTarget::Signal(SignalId(1)),
                            rhs: SimExpr::Const(Logic4::from_u64(8, false, 4)),
                            nonblocking: true,
                        },
                    ])),
                },
            ]),
        });

        let mut k = Kernel::new(
            design.clone(),
            PartitionPlan::build(&design),
            Box::new(CpuScalarBackend),
            true,
        );
        k.set_phase_hook(Some(Box::new(StopOnASeqHook { stops: Vec::new() })));
        let mut sink = crate::trace::FstSink::new(Cursor::new(Vec::<u8>::new()));

        assert_eq!(k.run_until(50, &mut sink)?, StopReason::Stopped);
        assert_eq!(k.current_time(), 0);
        assert_eq!(k.run_until(50, &mut sink)?, StopReason::Stopped);
        assert_eq!(k.current_time(), 10);
        assert_eq!(k.run_until(50, &mut sink)?, StopReason::NoEvents);
        assert_eq!(k.current_time(), 10);

        let raw = sink
            .into_inner()
            .ok_or_else(|| SimError::Runtime("missing finalized FST cursor".to_string()))?
            .into_inner();
        let mut reader = FstReader::open(Cursor::new(raw))
            .map_err(|e| SimError::Runtime(format!("fst reader open failed: {e}")))?;
        let header = reader.get_header();
        assert_eq!(header.start_time, 0);
        assert_eq!(header.end_time, 10);

        let mut recorded = Vec::new();
        reader
            .read_signals(&FstFilter::all(), |time, handle, val| {
                if let FstSignalValue::String(bytes) = val {
                    recorded.push((
                        time,
                        handle.get_index(),
                        String::from_utf8_lossy(bytes).into_owned(),
                    ));
                }
                Ok::<(), std::convert::Infallible>(())
            })
            .map_err(|e| SimError::Runtime(format!("fst read_signals failed: {e}")))?;

        assert!(recorded.contains(&(0, 0, "00000001".to_string())));
        assert!(recorded.contains(&(0, 1, "00000010".to_string())));
        assert!(recorded.contains(&(10, 0, "00000011".to_string())));
        assert!(recorded.contains(&(10, 1, "00000100".to_string())));
        Ok(())
    }

    #[test]
    fn on_delta_end_not_called_mid_delta_on_stopped_and_fires_once_on_completion() -> SimResult<()>
    {
        use std::cell::RefCell;
        use std::rc::Rc;

        #[derive(Clone, Debug, Default, PartialEq, Eq)]
        struct DeltaLog {
            on_delta_end: Vec<(u64, u64)>,
            on_delta_end_with_state: Vec<(u64, u64)>,
        }

        struct DeltaHook {
            stop_on_a_sig: Option<SignalId>,
            stopped_once: bool,
            log: Rc<RefCell<DeltaLog>>,
        }

        impl PhaseHook for DeltaHook {
            fn on_signal_change(&mut self, _time: u64, signal: SignalId, value: &Logic4) -> bool {
                if self.stop_on_a_sig == Some(signal)
                    && value.to_u64() == Some(1)
                    && !self.stopped_once
                {
                    self.stopped_once = true;
                    return true;
                }
                false
            }

            fn on_delta_end(&mut self, time: u64, delta: u64) {
                self.log.borrow_mut().on_delta_end.push((time, delta));
            }

            fn on_delta_end_with_state(
                &mut self,
                time: u64,
                delta: u64,
                _state: &StateBuffer,
                _writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                self.log
                    .borrow_mut()
                    .on_delta_end_with_state
                    .push((time, delta));
                None
            }
        }

        #[derive(Clone, Copy)]
        enum StepMode {
            RunUntil,
            StepTime,
            StepDelta,
        }

        let build_design = |use_stop_stmt: bool| {
            let mut design = mk_design();
            design
                .signals
                .push(mk_sig(0, "a", 8, false, true, None, Logic4::zero(8, false)));
            design
                .signals
                .push(mk_sig(1, "b", 8, false, true, None, Logic4::zero(8, false)));
            design
                .signals
                .push(mk_sig(2, "c", 8, false, true, None, Logic4::zero(8, false)));
            design.scopes[0].signals = vec![SignalId(0), SignalId(1), SignalId(2)];
            let mut p0_stmts = vec![Stmt::Assign {
                lhs: LhsTarget::Signal(SignalId(0)),
                rhs: SimExpr::Const(Logic4::from_u64(8, false, 1)),
                nonblocking: false,
            }];
            if use_stop_stmt {
                p0_stmts.push(Stmt::Stop);
            }
            p0_stmts.push(Stmt::Assign {
                lhs: LhsTarget::Signal(SignalId(0)),
                rhs: SimExpr::Const(Logic4::from_u64(8, false, 2)),
                nonblocking: false,
            });
            design.processes.push(ProcessDecl {
                id: ProcessId(0),
                name: "p0".to_string(),
                scope: ScopeId(0),
                kind: ProcessKind::Initial,
                domain: ExecDomain::Behavioral,
                sensitivity: Vec::new(),
                reads: Vec::new(),
                writes: vec![SignalId(0)],
                array_reads: Vec::new(),
                array_writes: Vec::new(),
                body: Stmt::Block(p0_stmts),
            });
            design.processes.push(ProcessDecl {
                id: ProcessId(1),
                name: "p1".to_string(),
                scope: ScopeId(0),
                kind: ProcessKind::Initial,
                domain: ExecDomain::Behavioral,
                sensitivity: Vec::new(),
                reads: Vec::new(),
                writes: vec![SignalId(1)],
                array_reads: Vec::new(),
                array_writes: Vec::new(),
                body: Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 3)),
                    nonblocking: true,
                },
            });
            design.processes.push(ProcessDecl {
                id: ProcessId(2),
                name: "p2".to_string(),
                scope: ScopeId(0),
                kind: ProcessKind::Always,
                domain: ExecDomain::Behavioral,
                sensitivity: vec![SensitivityItem {
                    signal: SignalId(1),
                    edge: EdgeKind::Any,
                }],
                reads: vec![SignalId(1)],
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
                        rhs: SimExpr::Const(Logic4::from_u64(8, false, 4)),
                        nonblocking: true,
                    }),
                },
            });
            design
        };

        let run_case = |use_stop_stmt: bool, mode: StepMode| -> SimResult<DeltaLog> {
            let design = build_design(use_stop_stmt);
            let mut k = Kernel::new(
                design.clone(),
                PartitionPlan::build(&design),
                Box::new(CpuScalarBackend),
                false,
            );
            let log = Rc::new(RefCell::new(DeltaLog::default()));
            k.set_phase_hook(Some(Box::new(DeltaHook {
                stop_on_a_sig: if use_stop_stmt {
                    None
                } else {
                    Some(SignalId(0))
                },
                stopped_once: false,
                log: Rc::clone(&log),
            })));
            let mut sink = crate::trace::NullSink;

            let first_reason = match mode {
                StepMode::RunUntil => k.run_until(10, &mut sink)?,
                StepMode::StepTime => k.step_time(&mut sink)?,
                StepMode::StepDelta => k.step_delta(&mut sink)?,
            };
            assert_eq!(first_reason, StopReason::Stopped);
            assert_eq!(k.delta_count(), 0);
            assert!(
                log.borrow().on_delta_end.is_empty(),
                "on_delta_end must not fire mid-delta on StopReason::Stopped"
            );
            assert!(
                log.borrow().on_delta_end_with_state.is_empty(),
                "on_delta_end_with_state must not fire mid-delta on StopReason::Stopped"
            );

            match mode {
                StepMode::RunUntil => {
                    assert_eq!(k.run_until(10, &mut sink)?, StopReason::NoEvents);
                }
                StepMode::StepTime => {
                    assert_eq!(k.step_time(&mut sink)?, StopReason::StepComplete);
                    assert_eq!(k.step_time(&mut sink)?, StopReason::NoEvents);
                }
                StepMode::StepDelta => {
                    assert_eq!(k.step_delta(&mut sink)?, StopReason::StepComplete);
                    assert_eq!(log.borrow().on_delta_end, vec![(0, 1)]);
                    assert_eq!(log.borrow().on_delta_end_with_state, vec![(0, 1)]);
                    assert_eq!(k.step_delta(&mut sink)?, StopReason::StepComplete);
                    assert_eq!(k.step_delta(&mut sink)?, StopReason::NoEvents);
                }
            }

            assert_eq!(
                k.state().read(0).and_then(|v| v.to_u64()),
                Some(2),
                "a should finish as 2"
            );
            assert_eq!(
                k.state().read(1).and_then(|v| v.to_u64()),
                Some(3),
                "b should finish as 3"
            );
            assert_eq!(
                k.state().read(2).and_then(|v| v.to_u64()),
                Some(4),
                "c should finish as 4"
            );
            assert_eq!(k.delta_count(), 2);
            let out = log.borrow().clone();
            Ok(out)
        };

        for use_stop_stmt in [true, false] {
            let r = run_case(use_stop_stmt, StepMode::RunUntil)?;
            let t = run_case(use_stop_stmt, StepMode::StepTime)?;
            let d = run_case(use_stop_stmt, StepMode::StepDelta)?;
            assert_eq!(r.on_delta_end, vec![(0, 1), (0, 2)]);
            assert_eq!(r.on_delta_end_with_state, vec![(0, 1), (0, 2)]);
            assert_eq!(t, r);
            assert_eq!(d, r);
        }
        Ok(())
    }

    #[test]
    fn test_scheduler_stop_on_exact_100000th_delta_empty_slot_resume() -> SimResult<()> {
        use std::cell::Cell;
        use std::rc::Rc;

        struct ExactMaxDeltaStopHook {
            sig: SignalId,
            calls: Cell<u32>,
            postponed_calls: Rc<Cell<u32>>,
        }

        impl PhaseHook for ExactMaxDeltaStopHook {
            fn on_delta_end_with_state(
                &mut self,
                _time: u64,
                _delta: u64,
                _state: &StateBuffer,
                writes: &mut Vec<(SignalId, Logic4)>,
            ) -> Option<u64> {
                let n = self.calls.get() + 1;
                self.calls.set(n);
                if n <= MAX_DELTA_CYCLES {
                    writes.push((self.sig, Logic4::from_bool(n % 2 == 1)));
                }
                None
            }

            fn on_signal_change(&mut self, _time: u64, signal: SignalId, _value: &Logic4) -> bool {
                signal == self.sig && self.calls.get() == MAX_DELTA_CYCLES
            }

            fn on_postponed_with_state(&mut self, _time: u64, _state: &StateBuffer) -> bool {
                self.postponed_calls.set(self.postponed_calls.get() + 1);
                false
            }
        }

        #[derive(Clone, Copy)]
        enum ResumeMode {
            RunUntil,
            StepTime,
            StepDelta,
        }

        for mode in [
            ResumeMode::RunUntil,
            ResumeMode::StepTime,
            ResumeMode::StepDelta,
        ] {
            let mut design = mk_design();
            design.signals.push(mk_sig(
                0,
                "top.s",
                1,
                false,
                true,
                None,
                Logic4::zero(1, false),
            ));
            let mut k = Kernel::new(
                design.clone(),
                PartitionPlan::build(&design),
                Box::new(CpuScalarBackend),
                false,
            );
            let postponed_calls = Rc::new(Cell::new(0));
            k.set_phase_hook(Some(Box::new(ExactMaxDeltaStopHook {
                sig: SignalId(0),
                calls: Cell::new(0),
                postponed_calls: Rc::clone(&postponed_calls),
            })));
            let mut sink = crate::trace::NullSink;

            let first = match mode {
                ResumeMode::RunUntil => k.run_until(10, &mut sink)?,
                ResumeMode::StepTime => k.step_time(&mut sink)?,
                ResumeMode::StepDelta => {
                    let mut stopped = None;
                    for _ in 0..MAX_DELTA_CYCLES {
                        let r = k.step_delta(&mut sink)?;
                        if r == StopReason::Stopped {
                            stopped = Some(r);
                            break;
                        }
                        assert_eq!(r, StopReason::StepComplete);
                    }
                    stopped.expect("expected StopReason::Stopped on 100000th step_delta")
                }
            };
            assert_eq!(first, StopReason::Stopped);
            assert_eq!(k.current_time(), 0);
            assert_eq!(k.delta_count(), u64::from(MAX_DELTA_CYCLES));
            assert_eq!(postponed_calls.get(), 1);

            let resumed = match mode {
                ResumeMode::RunUntil => k.run_until(10, &mut sink)?,
                ResumeMode::StepTime => k.step_time(&mut sink)?,
                ResumeMode::StepDelta => k.step_delta(&mut sink)?,
            };
            assert_eq!(resumed, StopReason::NoEvents);
        }
        Ok(())
    }
}
