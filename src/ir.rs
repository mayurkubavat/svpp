//! Immutable, format-neutral simulation intermediate representation (`SimDesign`).
//!
//! This module depends **only** on [`crate::value`] (zero dependency on `svlang`),
//! so it can be extracted cleanly into a standalone `svrun-ir` crate shared by
//! interpreters, multi-core partitioners, JIT/AOT compilers, GPU codegens, and
//! GUI/MCP debug browsers.

use std::collections::BTreeMap;

use crate::value::Logic4;

/// Dense identifier for a signal in [`SimDesign::signals`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SignalId(pub u32);

/// Dense identifier for a process in [`SimDesign::processes`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ProcessId(pub u32);

/// Dense identifier for a hierarchical scope in [`SimDesign::scopes`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ScopeId(pub u32);

/// Dense identifier for a static execution partition in [`crate::partition::PartitionPlan`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct PartitionId(pub u32);

/// Dense slot index for a procedural local variable within a process frame.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct LocalSlot(pub u32);

/// One elaborated scope (module or interface instance) in the simulation hierarchy.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ScopeInfo {
    /// Arena index in [`SimDesign::scopes`].
    pub id: ScopeId,
    /// Local instance name (`"top"`, `"u_dut"`).
    pub name: String,
    /// Full hierarchical path (`"top.u_dut"`).
    pub full_path: String,
    /// Module or interface definition name.
    pub module: String,
    /// Enclosing parent scope (`None` for top-level roots).
    pub parent: Option<ScopeId>,
    /// Direct child scopes in elaboration order.
    pub children: Vec<ScopeId>,
    /// Signals declared directly in this scope.
    pub signals: Vec<SignalId>,
}

/// Static declaration metadata for one simulated net or variable.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SignalDecl {
    /// Arena index in [`SimDesign::signals`].
    pub id: SignalId,
    /// Local signal name (`"clk"`, `"count"`).
    pub name: String,
    /// Full hierarchical path (`"top.u_dut.count"`).
    pub full_path: String,
    /// Owning scope.
    pub scope: ScopeId,
    /// Packed bit width (`>= 1`).
    pub width: u32,
    /// Two's-complement signedness.
    pub signed: bool,
    /// Four-state (`logic`/`reg`/`wire`) vs two-state (`bit`/`int`).
    pub four_state: bool,
    /// `true` for nets (`wire`, `tri`), `false` for variables (`logic`, `reg`, `bit`).
    pub is_net: bool,
    /// Time-0 default value (`'x` for 4-state vars, `'z` for nets, `'0` for 2-state, or declaration init).
    pub init: Logic4,
}

/// Unary and reduction operators in [`SimExpr::Unary`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SimUnaryOp {
    /// Unary `+`
    Plus,
    /// Two's-complement negation `-`
    Neg,
    /// Bitwise negation `~`
    BitNot,
    /// Logical negation `!`
    LogNot,
    /// Reduction `&`
    RedAnd,
    /// Reduction `~&`
    RedNand,
    /// Reduction `|`
    RedOr,
    /// Reduction `~|`
    RedNor,
    /// Reduction `^`
    RedXor,
    /// Reduction `~^` / `^~`
    RedXnor,
}

/// Binary operators in [`SimExpr::Binary`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SimBinaryOp {
    /// `+`
    Add,
    /// `-`
    Sub,
    /// `*`
    Mul,
    /// `/`
    Div,
    /// `%`
    Mod,
    /// `&`
    BitAnd,
    /// `|`
    BitOr,
    /// `^`
    BitXor,
    /// `~^` / `^~`
    BitXnor,
    /// `&&`
    LogAnd,
    /// `||`
    LogOr,
    /// `<<` / `<<<`
    Shl,
    /// Logical right shift `>>`
    LShr,
    /// Arithmetic right shift `>>>`
    AShr,
    /// `==`
    Eq,
    /// `!=`
    Neq,
    /// `===`
    CaseEq,
    /// `!==`
    CaseNeq,
    /// `==?`
    WildEq,
    /// `!=?`
    WildNeq,
    /// `<`
    Lt,
    /// `<=`
    Le,
    /// `>`
    Gt,
    /// `>=`
    Ge,
}

/// Self-contained simulation expression node.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SimExpr {
    /// Compile-time 4-state constant.
    Const(Logic4),
    /// Read of a design signal.
    Signal(SignalId),
    /// Read of a procedural local variable slot.
    Local(LocalSlot),
    /// Current 64-bit simulation time (`$time`).
    SysTime,
    /// Unary or reduction operation.
    Unary {
        /// Operator.
        op: SimUnaryOp,
        /// Operand.
        arg: Box<SimExpr>,
    },
    /// Binary operation.
    Binary {
        /// Operator.
        op: SimBinaryOp,
        /// Left operand.
        lhs: Box<SimExpr>,
        /// Right operand.
        rhs: Box<SimExpr>,
    },
    /// Conditional mux `cond ? then_val : else_val`.
    Cond {
        /// Condition expression.
        cond: Box<SimExpr>,
        /// True branch.
        then_val: Box<SimExpr>,
        /// False branch.
        else_val: Box<SimExpr>,
    },
    /// Bit concatenation `{parts[0], parts[1], ...}` (MSB first).
    Concat(Vec<SimExpr>),
    /// Replication `{count{expr}}`.
    Replicate {
        /// Repetition count.
        count: u32,
        /// Repeated subexpression.
        expr: Box<SimExpr>,
    },
    /// Constant bit/part slice `base[lo +: width]`.
    Slice {
        /// Base expression.
        base: Box<SimExpr>,
        /// Normalized 0-based LSB offset.
        lo: u32,
        /// Slice width in bits.
        width: u32,
    },
    /// Dynamic bit/element select `base[index]` with declared `(left, right)` bounds.
    DynSelect {
        /// Base expression.
        base: Box<SimExpr>,
        /// Index expression.
        index: Box<SimExpr>,
        /// Declared `(left, right)` bounds of `base`.
        bounds: (i128, i128),
        /// Width of one selected element in bits.
        elem_width: u32,
    },
    /// Explicit width resize (zero- or sign-extending on widen, truncating on narrow).
    Resize {
        /// Inner expression.
        arg: Box<SimExpr>,
        /// Target bit width.
        width: u32,
        /// Whether widening sign-extends.
        signed: bool,
    },
    /// Explicit signedness cast.
    CastSign {
        /// Inner expression.
        arg: Box<SimExpr>,
        /// Target signedness.
        signed: bool,
    },
    /// Explicit 2-state / 4-state cast.
    CastFourState {
        /// Inner expression.
        arg: Box<SimExpr>,
        /// Target 4-state flag.
        four_state: bool,
    },
}

impl SimExpr {
    /// Appends every [`SignalId`] read by `self` into `out`.
    pub fn collect_reads(&self, out: &mut Vec<SignalId>) {
        match self {
            Self::Const(_) | Self::Local(_) | Self::SysTime => {}
            Self::Signal(id) => out.push(*id),
            Self::Unary { arg, .. }
            | Self::Replicate { expr: arg, .. }
            | Self::Slice { base: arg, .. }
            | Self::Resize { arg, .. }
            | Self::CastSign { arg, .. }
            | Self::CastFourState { arg, .. } => arg.collect_reads(out),
            Self::Binary { lhs, rhs, .. }
            | Self::DynSelect {
                base: lhs,
                index: rhs,
                ..
            } => {
                lhs.collect_reads(out);
                rhs.collect_reads(out);
            }
            Self::Cond {
                cond,
                then_val,
                else_val,
            } => {
                cond.collect_reads(out);
                then_val.collect_reads(out);
                else_val.collect_reads(out);
            }
            Self::Concat(parts) => {
                for p in parts {
                    p.collect_reads(out);
                }
            }
        }
    }
}

/// Assignment target on the left-hand side of `=` or `<=`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum LhsTarget {
    /// Whole design signal.
    Signal(SignalId),
    /// Constant bit/part slice of a design signal (`sig[lo +: width]`).
    SignalSlice {
        /// Target signal.
        sig: SignalId,
        /// 0-based LSB offset.
        lo: u32,
        /// Slice width in bits.
        width: u32,
    },
    /// Procedural local variable.
    Local(LocalSlot),
    /// Concatenation LHS `{msb, ..., lsb}` (MSB first).
    Concat(Vec<LhsTarget>),
}

impl LhsTarget {
    /// Appends every [`SignalId`] written by `self` into `out`.
    pub fn collect_writes(&self, out: &mut Vec<SignalId>) {
        match self {
            Self::Signal(id) | Self::SignalSlice { sig: id, .. } => out.push(*id),
            Self::Local(_) => {}
            Self::Concat(parts) => {
                for p in parts {
                    p.collect_writes(out);
                }
            }
        }
    }
}

/// Edge sensitivity qualifier for `@(...)` event controls (IEEE 1800-2023 §9.4.2).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum EdgeKind {
    /// Any value change on the signal.
    Any,
    /// Positive edge (`0->1/X/Z`, `X/Z->1`) on bit 0.
    Posedge,
    /// Negative edge (`1->0/X/Z`, `X/Z->0`) on bit 0.
    Negedge,
    /// Either positive or negative edge on bit 0.
    Edge,
}

/// One sensitivity trigger item in an event control `@(posedge clk or negedge rst_n)`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct SensitivityItem {
    /// Watched signal.
    pub signal: SignalId,
    /// Trigger condition.
    pub edge: EdgeKind,
}

/// Case-statement comparison mode (IEEE 1800-2023 §12.5).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum CaseKind {
    /// Standard `case` (`===` exact 4-state match).
    Case,
    /// `casez` (`z` and `?` act as don't-care on either side).
    CaseZ,
    /// `casex` (`x`, `z`, and `?` act as don't-care on either side).
    CaseX,
}

/// Display-task scheduling/newline mode.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum DisplayKind {
    /// `$display` — Active region, appends `\n`.
    Display,
    /// `$write` — Active region, no trailing `\n`.
    Write,
    /// `$strobe` — Postponed region, appends `\n`.
    Strobe,
}

/// One argument to `$display` / `$write` / `$strobe`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FormatArg {
    /// String literal (may contain `%d`, `%0d`, `%h`, `%0h`, `%b`, `%0b`, `%t`, `%0t`, `%%`).
    Literal(String),
    /// Expression argument formatted according to format specifier or default decimal.
    Expr(SimExpr),
}

/// Procedural statement IR.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Stmt {
    /// No-op (`;`).
    Noop,
    /// Sequential `begin ... end` block.
    Block(Vec<Stmt>),
    /// Procedural local variable declaration (`int i = 0;`).
    LocalDecl {
        /// Local variable slot.
        slot: LocalSlot,
        /// Bit width.
        width: u32,
        /// Signedness.
        signed: bool,
        /// Four-state flag.
        four_state: bool,
        /// Optional initializer expression.
        init: Option<SimExpr>,
    },
    /// Blocking (`nonblocking = false`) or non-blocking (`nonblocking = true`) assignment.
    Assign {
        /// Target LHS.
        lhs: LhsTarget,
        /// Right-hand-side expression.
        rhs: SimExpr,
        /// `true` for `<=` (NBA region), `false` for `=` (Active region).
        nonblocking: bool,
    },
    /// Delay control `#ticks stmt`.
    Delay {
        /// Delay duration in simulation ticks (`0` schedules into Inactive region).
        ticks: SimExpr,
        /// Guarded statement executed after the delay elapses.
        body: Box<Stmt>,
    },
    /// Event control `@(events) stmt`.
    EventWait {
        /// Trigger sensitivity list.
        events: Vec<SensitivityItem>,
        /// Statement executed after a matching event fires.
        body: Box<Stmt>,
    },
    /// Conditional `if (cond) then_branch [else else_branch]`.
    If {
        /// Condition expression.
        cond: SimExpr,
        /// Branch executed when `cond` is truthy.
        then_branch: Box<Stmt>,
        /// Optional `else` branch.
        else_branch: Option<Box<Stmt>>,
    },
    /// Multi-way `case` / `casez` / `casex` statement.
    Case {
        /// Matching semantics.
        kind: CaseKind,
        /// Discriminant expression.
        expr: SimExpr,
        /// Ordered `(match_exprs, body)` arms.
        arms: Vec<(Vec<SimExpr>, Stmt)>,
        /// Optional `default` arm.
        default: Option<Box<Stmt>>,
    },
    /// `repeat (count) body`.
    Repeat {
        /// Iteration count evaluated once on loop entry.
        count: SimExpr,
        /// Loop body.
        body: Box<Stmt>,
    },
    /// `while (cond) body`.
    While {
        /// Loop continuation condition.
        cond: SimExpr,
        /// Loop body.
        body: Box<Stmt>,
    },
    /// `for (init; cond; step) body`.
    For {
        /// Optional initializer statement.
        init: Option<Box<Stmt>>,
        /// Optional loop condition (`None` means always true).
        cond: Option<SimExpr>,
        /// Optional step statement executed after each iteration.
        step: Option<Box<Stmt>>,
        /// Loop body.
        body: Box<Stmt>,
    },
    /// `$display` / `$write` / `$strobe`.
    Display {
        /// Output mode and scheduling region.
        kind: DisplayKind,
        /// Ordered format and value arguments.
        args: Vec<FormatArg>,
    },
    /// `$finish` — terminate simulation cleanly.
    Finish,
    /// `$stop` — pause simulation (for interactive `DebugSession` / GUI).
    Stop,
    /// `$dumpfile("path.vcd")` — override VCD trace output file.
    DumpFile(String),
    /// `$dumpvars` — enable trace capture.
    DumpVars,
}

impl Stmt {
    /// Collects all statically referenced read and write [`SignalId`]s inside `self`.
    pub fn collect_io(&self, reads: &mut Vec<SignalId>, writes: &mut Vec<SignalId>) {
        match self {
            Self::Noop | Self::Finish | Self::Stop | Self::DumpFile(_) | Self::DumpVars => {}
            Self::Block(stmts) => {
                for s in stmts {
                    s.collect_io(reads, writes);
                }
            }
            Self::LocalDecl { init, .. } => {
                if let Some(e) = init {
                    e.collect_reads(reads);
                }
            }
            Self::Assign { lhs, rhs, .. } => {
                lhs.collect_writes(writes);
                rhs.collect_reads(reads);
            }
            Self::Delay { ticks, body } => {
                ticks.collect_reads(reads);
                body.collect_io(reads, writes);
            }
            Self::EventWait { events, body } => {
                for ev in events {
                    reads.push(ev.signal);
                }
                body.collect_io(reads, writes);
            }
            Self::If {
                cond,
                then_branch,
                else_branch,
            } => {
                cond.collect_reads(reads);
                then_branch.collect_io(reads, writes);
                if let Some(eb) = else_branch {
                    eb.collect_io(reads, writes);
                }
            }
            Self::Case {
                expr,
                arms,
                default,
                ..
            } => {
                expr.collect_reads(reads);
                for (pats, body) in arms {
                    for p in pats {
                        p.collect_reads(reads);
                    }
                    body.collect_io(reads, writes);
                }
                if let Some(def) = default {
                    def.collect_io(reads, writes);
                }
            }
            Self::Repeat { count, body } => {
                count.collect_reads(reads);
                body.collect_io(reads, writes);
            }
            Self::While { cond, body } => {
                cond.collect_reads(reads);
                body.collect_io(reads, writes);
            }
            Self::For {
                init,
                cond,
                step,
                body,
            } => {
                if let Some(i) = init {
                    i.collect_io(reads, writes);
                }
                if let Some(c) = cond {
                    c.collect_reads(reads);
                }
                if let Some(st) = step {
                    st.collect_io(reads, writes);
                }
                body.collect_io(reads, writes);
            }
            Self::Display { args, .. } => {
                for a in args {
                    if let FormatArg::Expr(e) = a {
                        e.collect_reads(reads);
                    }
                }
            }
        }
    }

    /// Returns `true` if `self` contains timing controls, `$display`, `$finish`, or `$stop`.
    #[must_use]
    pub fn has_behavioral_effects(&self) -> bool {
        match self {
            Self::Noop | Self::LocalDecl { .. } | Self::Assign { .. } => false,
            Self::Delay { .. }
            | Self::EventWait { .. }
            | Self::Display { .. }
            | Self::Finish
            | Self::Stop
            | Self::DumpFile(_)
            | Self::DumpVars => true,
            Self::Block(stmts) => stmts.iter().any(Self::has_behavioral_effects),
            Self::If {
                then_branch,
                else_branch,
                ..
            } => {
                then_branch.has_behavioral_effects()
                    || else_branch
                        .as_deref()
                        .is_some_and(Self::has_behavioral_effects)
            }
            Self::Case { arms, default, .. } => {
                arms.iter().any(|(_, b)| b.has_behavioral_effects())
                    || default.as_deref().is_some_and(Self::has_behavioral_effects)
            }
            Self::Repeat { body, .. } | Self::While { body, .. } => body.has_behavioral_effects(),
            Self::For {
                init, step, body, ..
            } => {
                init.as_deref().is_some_and(Self::has_behavioral_effects)
                    || step.as_deref().is_some_and(Self::has_behavioral_effects)
                    || body.has_behavioral_effects()
            }
        }
    }
}

/// Classification of a simulation process.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ProcessKind {
    /// `initial` — runs once at time 0 and terminates.
    Initial,
    /// `always` — loops indefinitely from time 0.
    Always,
    /// `always_comb` — re-evaluates whenever any read signal changes (and once at time 0).
    AlwaysComb,
    /// `always_ff` — edge-triggered sequential process.
    AlwaysFf,
    /// `always_latch` — level-sensitive combinational/latch process.
    AlwaysLatch,
    /// Continuous `assign lhs = rhs;` — pure dataflow evaluation on any RHS signal change.
    ContinuousAssign,
}

/// Execution domain classification separating parallel/GPU-offloadable RTL from CPU behavioral code.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ExecDomain {
    /// Pure side-effect-free combinational/dataflow process (safe for CPU-parallel and GPU offload).
    Dataflow,
    /// Process with timing controls, `$display`/`$finish`, loops, or stateful procedural execution (CPU).
    Behavioral,
}

/// One elaborated process or continuous assignment in [`SimDesign`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ProcessDecl {
    /// Arena index in [`SimDesign::processes`].
    pub id: ProcessId,
    /// Human-readable diagnostic name (`"top.always_ff#0"`).
    pub name: String,
    /// Owning scope.
    pub scope: ScopeId,
    /// Process classification.
    pub kind: ProcessKind,
    /// Static execution domain (`Dataflow` vs `Behavioral`).
    pub domain: ExecDomain,
    /// Static sensitivity list (non-empty for `ContinuousAssign`, `AlwaysComb`, `AlwaysLatch`).
    pub sensitivity: Vec<SensitivityItem>,
    /// Deduplicated, sorted signals read by this process.
    pub reads: Vec<SignalId>,
    /// Deduplicated, sorted signals written by this process.
    pub writes: Vec<SignalId>,
    /// Process body.
    pub body: Stmt,
}

/// Complete, immutable, self-contained simulation design lowered from SystemVerilog.
#[derive(Clone, Debug, Default)]
pub struct SimDesign {
    /// Name of the primary top module.
    pub top: String,
    /// Elaborated hierarchical scopes.
    pub scopes: Vec<ScopeInfo>,
    /// Elaborated signals (nets and variables).
    pub signals: Vec<SignalDecl>,
    /// Elaborated processes and continuous assignments.
    pub processes: Vec<ProcessDecl>,
    /// Deterministic path lookup (`"top.u_dut.q"` -> [`SignalId`]).
    pub signal_by_path: BTreeMap<String, SignalId>,
}

impl SimDesign {
    /// Looks up a signal by its full hierarchical path (`"top.count"`).
    #[must_use]
    pub fn signal_by_path(&self, path: &str) -> Option<SignalId> {
        self.signal_by_path.get(path).copied()
    }

    /// Returns declaration metadata for `id`.
    #[must_use]
    pub fn signal(&self, id: SignalId) -> Option<&SignalDecl> {
        self.signals.get(id.0 as usize)
    }

    /// Returns process declaration metadata for `id`.
    #[must_use]
    pub fn process(&self, id: ProcessId) -> Option<&ProcessDecl> {
        self.processes.get(id.0 as usize)
    }

    /// Returns scope metadata for `id`.
    #[must_use]
    pub fn scope(&self, id: ScopeId) -> Option<&ScopeInfo> {
        self.scopes.get(id.0 as usize)
    }

    /// Returns all processes that statically write `signal` (driver query for debug/GUI).
    #[must_use]
    pub fn drivers_of(&self, signal: SignalId) -> Vec<ProcessId> {
        self.processes
            .iter()
            .filter(|p| p.writes.binary_search(&signal).is_ok())
            .map(|p| p.id)
            .collect()
    }

    /// Returns all processes that statically read `signal` (fanout query for debug/GUI).
    #[must_use]
    pub fn loads_of(&self, signal: SignalId) -> Vec<ProcessId> {
        self.processes
            .iter()
            .filter(|p| p.reads.binary_search(&signal).is_ok())
            .map(|p| p.id)
            .collect()
    }
}
