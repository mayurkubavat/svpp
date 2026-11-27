//! Immutable, format-neutral simulation intermediate representation (`SimDesign`).
//!
//! This module depends **only** on [`crate::value`] (zero dependency on `svlang`),
//! so it can be extracted cleanly into a standalone `svrun-ir` crate shared by
//! interpreters, multi-core partitioners, JIT/AOT compilers, GPU codegens, and
//! GUI/MCP debug browsers.

use std::collections::{BTreeMap, BTreeSet};

use crate::value::{Logic4, NetKind};

/// Dense identifier for a signal in [`SimDesign::signals`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SignalId(pub u32);

/// Dense identifier for a fixed-size unpacked array in [`SimDesign::arrays`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ArrayId(pub u32);

/// Dense identifier for a subroutine (`function` or `task`) in [`SimDesign::subroutines`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SubroutineId(pub u32);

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

/// Dense identifier for an elaborated statement or expression branch in [`SimDesign::stmt_table`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct StmtId(pub u32);

/// Compact source location span in an elaborated SystemVerilog design.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub struct SourceLoc {
    /// 1-based file index into [`SimDesign::files`] (`0` means unknown/synthetic).
    pub file: u32,
    /// 1-based line number (`0` when unknown).
    pub line: u32,
    /// 1-based byte column (`0` when unknown or macro-expanded).
    pub column: u32,
    /// Outermost macro expansion site `(file, line)` when originating from a macro.
    pub expansion: Option<(u32, u32)>,
}

impl SourceLoc {
    /// Sentinel unknown/synthetic source location (`file == 0`).
    pub const UNKNOWN: Self = Self {
        file: 0,
        line: 0,
        column: 0,
        expansion: None,
    };

    /// Returns `true` if this location has no associated source file (`file == 0`).
    #[must_use]
    pub const fn is_unknown(self) -> bool {
        self.file == 0
    }

    /// Formats this location against a [`SimDesign::files`] table as `<path>:<line>:<col>`.
    #[must_use]
    pub fn display_with(self, files: &[String]) -> String {
        if self.is_unknown() {
            return "<unknown>".to_string();
        }
        let path = files
            .get(self.file as usize)
            .filter(|s| !s.is_empty())
            .map_or("<unknown>", String::as_str);
        if self.column > 0 {
            format!("{path}:{}:{}", self.line, self.column)
        } else if self.line > 0 {
            format!("{path}:{}", self.line)
        } else {
            path.to_string()
        }
    }
}

/// Kind of conditional control-flow branch captured during simulation attribution.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum BranchKind {
    /// Procedural `if (...)` / `else` branch.
    If,
    /// Procedural `case` / `casez` / `casex` arm (or `default`).
    Case,
    /// Expression-level ternary `cond ? a : b` mux.
    Ternary,
}

impl BranchKind {
    /// Encodes `self` into the compact `u8` tag stored inside staging write logs.
    #[must_use]
    pub const fn as_u8(self) -> u8 {
        match self {
            Self::If => 0,
            Self::Case => 1,
            Self::Ternary => 2,
        }
    }

    /// Decodes a compact `u8` tag stored inside staging write logs.
    #[must_use]
    pub const fn from_u8(code: u8) -> Self {
        match code {
            0 => Self::If,
            1 => Self::Case,
            _ => Self::Ternary,
        }
    }
}

/// Source metadata for an elaborated statement or expression branch in [`SimDesign::stmt_table`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StmtMeta {
    /// Dense statement identifier.
    pub id: StmtId,
    /// Source file/line/column span.
    pub loc: SourceLoc,
    /// Compact human-readable condition, discriminant, or statement summary.
    pub summary: String,
}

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
    /// `true` for nets (`wire`, `tri`, `tri0`, `tri1`), `false` for variables (`logic`, `reg`, `bit`).
    pub is_net: bool,
    /// Net resolution kind when `is_net` is `true` (`None` for variables or unresolved legacy stubs).
    pub net_kind: Option<NetKind>,
    /// Time-0 default value (`'x` for 4-state vars, `'z` for nets, `'0` for 2-state, or declaration init).
    pub init: Logic4,
}

/// Static declaration metadata for one fixed-size unpacked array (IEEE 1800-2023 §7.4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ArrayDecl {
    /// Arena index in [`SimDesign::arrays`].
    pub id: ArrayId,
    /// Local array name (`"mem"`).
    pub name: String,
    /// Full hierarchical path (`"top.u_dut.mem"`).
    pub full_path: String,
    /// Owning scope.
    pub scope: ScopeId,
    /// Unpacked dimension bounds `(left, right)` from outermost to innermost.
    pub dims: Vec<(i128, i128)>,
    /// Packed bit width of each element (`>= 1`).
    pub elem_width: u32,
    /// Two's-complement signedness of each element.
    pub signed: bool,
    /// Four-state (`logic`/`reg`) vs two-state (`bit`/`int`) element type.
    pub four_state: bool,
}

impl ArrayDecl {
    /// Total number of elements across all unpacked dimensions (`0` if `dims` is empty).
    #[must_use]
    pub fn elem_count(&self) -> usize {
        if self.dims.is_empty() {
            return 0;
        }
        let mut total = 1usize;
        for &(left, right) in &self.dims {
            let len = usize::try_from(left.abs_diff(right).saturating_add(1)).unwrap_or(usize::MAX);
            total = total.saturating_mul(len);
        }
        total
    }

    /// Maps multi-dimensional `indices` in row-major order to a zero-based flat element index.
    ///
    /// Returns `None` if `indices.len() != self.dims.len()`, `self.dims` is empty, or any index
    /// falls outside `[min(left, right), max(left, right)]`.
    #[must_use]
    pub fn flat_index(&self, indices: &[i128]) -> Option<usize> {
        if self.dims.is_empty() || indices.len() != self.dims.len() {
            return None;
        }
        let mut flat = 0usize;
        for (&(left, right), &idx) in self.dims.iter().zip(indices.iter()) {
            let lo = left.min(right);
            let hi = left.max(right);
            if idx < lo || idx > hi {
                return None;
            }
            let dim_len = usize::try_from(left.abs_diff(right).saturating_add(1)).ok()?;
            let offset = usize::try_from(idx.abs_diff(left)).ok()?;
            flat = flat.checked_mul(dim_len)?.checked_add(offset)?;
        }
        Some(flat)
    }
}

/// Direction of a formal subroutine parameter (IEEE 1800-2023 §13.5).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ParamDir {
    /// `input` argument (copied in on call).
    Input,
    /// `output` argument (copied out on return).
    Output,
    /// `inout` argument (copied in on call and copied out on return).
    Inout,
    /// `ref` argument (aliased reference).
    Ref,
}

/// Formal parameter metadata for a [`SubroutineDecl`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SubroutineParam {
    /// Local frame slot bound to this parameter inside the subroutine body.
    pub slot: LocalSlot,
    /// Formal parameter name.
    pub name: String,
    /// Parameter passing direction.
    pub dir: ParamDir,
    /// Packed bit width (`>= 1`).
    pub width: u32,
    /// Two's-complement signedness.
    pub signed: bool,
    /// Four-state vs two-state flag.
    pub four_state: bool,
}

/// Elaborated SystemVerilog `function` or `task` declaration (IEEE 1800-2023 §13).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SubroutineDecl {
    /// Arena index in [`SimDesign::subroutines`].
    pub id: SubroutineId,
    /// Hierarchical or module-scoped subroutine name.
    pub name: String,
    /// `true` for `task`, `false` for `function`.
    pub is_task: bool,
    /// `true` for `automatic` lifetime, `false` for `static` lifetime.
    pub is_automatic: bool,
    /// Ordered formal parameter list.
    pub params: Vec<SubroutineParam>,
    /// Implicit function-name return variable slot (`None` for tasks and `void` functions).
    pub ret_slot: Option<LocalSlot>,
    /// Return value bit width (`1` for `void` functions or tasks).
    pub ret_width: u32,
    /// Return value signedness.
    pub ret_signed: bool,
    /// Return value four-state flag.
    pub ret_four_state: bool,
    /// Static local variable slots `(slot, width, signed, four_state)` retained across calls.
    pub static_locals: Vec<(LocalSlot, u32, bool, bool)>,
    /// Subroutine body statement.
    pub body: Stmt,
}

/// One actual argument passed to a [`SimExpr::Call`] or [`Stmt::Call`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CallArg {
    /// Value expression evaluated for `input` / `inout` formals.
    pub expr: Option<SimExpr>,
    /// Target LHS updated on return for `output` / `inout` / `ref` formals.
    pub target: Option<LhsTarget>,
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
        /// Optional branch metadata ID in [`SimDesign::stmt_table`].
        meta: Option<StmtId>,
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
    /// Tri-state buffer gate (`bufif0` / `bufif1` / `notif0` / `notif1` per IEEE 1800-2023 §28.6).
    TriBuf {
        /// `true` for `notif0`/`notif1` (inverts data), `false` for `bufif0`/`bufif1`.
        invert_data: bool,
        /// `true` for `bufif0`/`notif0` (active when enable == 0), `false` for `bufif1`/`notif1`.
        active_low: bool,
        /// Data input expression.
        data: Box<SimExpr>,
        /// Enable control expression.
        enable: Box<SimExpr>,
    },
    /// Value-returning `function` call expression (IEEE 1800-2023 §13.4).
    Call {
        /// Target subroutine ID.
        sub: SubroutineId,
        /// Ordered actual arguments matching [`SubroutineDecl::params`].
        args: Vec<CallArg>,
    },
    /// Fixed-size unpacked array element read `mem[idx0][idx1]...`.
    ArrayRead {
        /// Target array ID.
        array: ArrayId,
        /// Index expressions from outermost to innermost dimension.
        indices: Vec<SimExpr>,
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
            }
            | Self::TriBuf {
                data: lhs,
                enable: rhs,
                ..
            } => {
                lhs.collect_reads(out);
                rhs.collect_reads(out);
            }
            Self::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => {
                cond.collect_reads(out);
                then_val.collect_reads(out);
                else_val.collect_reads(out);
            }
            Self::Concat(parts) | Self::ArrayRead { indices: parts, .. } => {
                for p in parts {
                    p.collect_reads(out);
                }
            }
            Self::Call { args, .. } => {
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_reads(out);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_reads(out);
                    }
                }
            }
        }
    }

    /// Appends every [`ArrayId`] read by `self` into `out`.
    pub fn collect_array_reads(&self, out: &mut Vec<ArrayId>) {
        match self {
            Self::Const(_) | Self::Signal(_) | Self::Local(_) | Self::SysTime => {}
            Self::Unary { arg, .. }
            | Self::Replicate { expr: arg, .. }
            | Self::Slice { base: arg, .. }
            | Self::Resize { arg, .. }
            | Self::CastSign { arg, .. }
            | Self::CastFourState { arg, .. } => arg.collect_array_reads(out),
            Self::Binary { lhs, rhs, .. }
            | Self::DynSelect {
                base: lhs,
                index: rhs,
                ..
            }
            | Self::TriBuf {
                data: lhs,
                enable: rhs,
                ..
            } => {
                lhs.collect_array_reads(out);
                rhs.collect_array_reads(out);
            }
            Self::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => {
                cond.collect_array_reads(out);
                then_val.collect_array_reads(out);
                else_val.collect_array_reads(out);
            }
            Self::Concat(parts) => {
                for p in parts {
                    p.collect_array_reads(out);
                }
            }
            Self::ArrayRead { array, indices } => {
                out.push(*array);
                for idx in indices {
                    idx.collect_array_reads(out);
                }
            }
            Self::Call { args, .. } => {
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_array_reads(out);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_array_reads(out);
                    }
                }
            }
        }
    }

    /// Formats `self` into a compact, single-line SystemVerilog-like expression string.
    #[must_use]
    pub fn display_compact(&self, design: Option<&SimDesign>) -> String {
        const MAX_LEN: usize = 96;
        let mut out = self.format_compact_inner(design);
        if out.chars().count() > MAX_LEN {
            out = out.chars().take(MAX_LEN - 3).collect();
            out.push_str("...");
        }
        out
    }

    fn format_compact_inner(&self, design: Option<&SimDesign>) -> String {
        match self {
            Self::Const(v) => v.format_compact(),
            Self::Signal(id) => design
                .and_then(|d| d.signal(*id))
                .map_or_else(|| format!("sig#{}", id.0), |s| s.name.clone()),
            Self::Local(slot) => format!("local#{}", slot.0),
            Self::SysTime => "$time".to_string(),
            Self::Unary { op, arg } => {
                let op_str = match op {
                    SimUnaryOp::Plus => "+",
                    SimUnaryOp::Neg => "-",
                    SimUnaryOp::BitNot => "~",
                    SimUnaryOp::LogNot => "!",
                    SimUnaryOp::RedAnd => "&",
                    SimUnaryOp::RedNand => "~&",
                    SimUnaryOp::RedOr => "|",
                    SimUnaryOp::RedNor => "~|",
                    SimUnaryOp::RedXor => "^",
                    SimUnaryOp::RedXnor => "~^",
                };
                let inner = arg.format_compact_inner(design);
                match arg.as_ref() {
                    Self::Binary { .. } | Self::Cond { .. } => format!("{op_str}({inner})"),
                    _ => format!("{op_str}{inner}"),
                }
            }
            Self::Binary { op, lhs, rhs } => {
                let op_str = match op {
                    SimBinaryOp::Add => "+",
                    SimBinaryOp::Sub => "-",
                    SimBinaryOp::Mul => "*",
                    SimBinaryOp::Div => "/",
                    SimBinaryOp::Mod => "%",
                    SimBinaryOp::BitAnd => "&",
                    SimBinaryOp::BitOr => "|",
                    SimBinaryOp::BitXor => "^",
                    SimBinaryOp::BitXnor => "~^",
                    SimBinaryOp::LogAnd => "&&",
                    SimBinaryOp::LogOr => "||",
                    SimBinaryOp::Shl => "<<",
                    SimBinaryOp::LShr => ">>",
                    SimBinaryOp::AShr => ">>>",
                    SimBinaryOp::Eq => "==",
                    SimBinaryOp::Neq => "!=",
                    SimBinaryOp::CaseEq => "===",
                    SimBinaryOp::CaseNeq => "!==",
                    SimBinaryOp::WildEq => "==?",
                    SimBinaryOp::WildNeq => "!=?",
                    SimBinaryOp::Lt => "<",
                    SimBinaryOp::Le => "<=",
                    SimBinaryOp::Gt => ">",
                    SimBinaryOp::Ge => ">=",
                };
                format!(
                    "{} {op_str} {}",
                    lhs.format_compact_inner(design),
                    rhs.format_compact_inner(design)
                )
            }
            Self::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => format!(
                "{} ? {} : {}",
                cond.format_compact_inner(design),
                then_val.format_compact_inner(design),
                else_val.format_compact_inner(design)
            ),
            Self::Concat(parts) => {
                let items: Vec<String> = parts
                    .iter()
                    .map(|p| p.format_compact_inner(design))
                    .collect();
                format!("{{{}}}", items.join(", "))
            }
            Self::Replicate { count, expr } => {
                format!("{{{count}{{{}}}}}", expr.format_compact_inner(design))
            }
            Self::Slice { base, lo, width } => {
                if *width == 1 {
                    format!("{}[{lo}]", base.format_compact_inner(design))
                } else {
                    format!("{}[{lo}+:{width}]", base.format_compact_inner(design))
                }
            }
            Self::DynSelect { base, index, .. } => {
                format!(
                    "{}[{}]",
                    base.format_compact_inner(design),
                    index.format_compact_inner(design)
                )
            }
            Self::Resize { arg, .. }
            | Self::CastSign { arg, .. }
            | Self::CastFourState { arg, .. } => arg.format_compact_inner(design),
            Self::TriBuf {
                invert_data,
                active_low,
                data,
                enable,
            } => {
                let gate = match (*invert_data, *active_low) {
                    (false, false) => "bufif1",
                    (false, true) => "bufif0",
                    (true, false) => "notif1",
                    (true, true) => "notif0",
                };
                format!(
                    "{gate}({}, {})",
                    data.format_compact_inner(design),
                    enable.format_compact_inner(design)
                )
            }
            Self::Call { sub, args } => {
                let name = design
                    .and_then(|d| d.subroutine(*sub))
                    .map_or_else(|| format!("sub#{}", sub.0), |s| s.name.clone());
                let arg_strs: Vec<String> = args
                    .iter()
                    .filter_map(|a| a.expr.as_ref().map(|e| e.format_compact_inner(design)))
                    .collect();
                format!("{name}({})", arg_strs.join(", "))
            }
            Self::ArrayRead { array, indices } => {
                let name = design
                    .and_then(|d| d.array(*array))
                    .map_or_else(|| format!("arr#{}", array.0), |a| a.name.clone());
                let idx_strs: Vec<String> = indices
                    .iter()
                    .map(|i| format!("[{}]", i.format_compact_inner(design)))
                    .collect();
                format!("{name}{}", idx_strs.join(""))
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
    /// Constant bit/part slice of a procedural local variable (`local_var[lo +: width]`).
    LocalSlice {
        /// Target local slot.
        slot: LocalSlot,
        /// 0-based LSB offset.
        lo: u32,
        /// Slice width in bits.
        width: u32,
        /// Whether the target local variable preserves 4-state (`X`/`Z`) bits.
        four_state: bool,
    },
    /// Fixed-size unpacked array element (with optional packed slice `mem[idx][lo +: width]`).
    ArrayElem {
        /// Target unpacked array.
        array: ArrayId,
        /// Index expressions from outermost to innermost dimension.
        indices: Vec<SimExpr>,
        /// Optional packed `(lo, width)` slice within the element.
        slice: Option<(u32, u32)>,
    },
    /// Concatenation LHS `{msb, ..., lsb}` (MSB first).
    Concat(Vec<LhsTarget>),
}

impl LhsTarget {
    /// Appends every [`SignalId`] read by index subexpressions inside `self` into `out`.
    pub fn collect_reads(&self, out: &mut Vec<SignalId>) {
        match self {
            Self::Signal(_)
            | Self::SignalSlice { .. }
            | Self::Local(_)
            | Self::LocalSlice { .. } => {}
            Self::ArrayElem { indices, .. } => {
                for idx in indices {
                    idx.collect_reads(out);
                }
            }
            Self::Concat(parts) => {
                for p in parts {
                    p.collect_reads(out);
                }
            }
        }
    }

    /// Appends every [`SignalId`] written by `self` into `out`.
    pub fn collect_writes(&self, out: &mut Vec<SignalId>) {
        match self {
            Self::Signal(id) | Self::SignalSlice { sig: id, .. } => out.push(*id),
            Self::Local(_) | Self::LocalSlice { .. } | Self::ArrayElem { .. } => {}
            Self::Concat(parts) => {
                for p in parts {
                    p.collect_writes(out);
                }
            }
        }
    }

    /// Appends every [`ArrayId`] read by index subexpressions inside `self` into `out`.
    pub fn collect_array_reads(&self, out: &mut Vec<ArrayId>) {
        match self {
            Self::Signal(_)
            | Self::SignalSlice { .. }
            | Self::Local(_)
            | Self::LocalSlice { .. } => {}
            Self::ArrayElem { indices, .. } => {
                for idx in indices {
                    idx.collect_array_reads(out);
                }
            }
            Self::Concat(parts) => {
                for p in parts {
                    p.collect_array_reads(out);
                }
            }
        }
    }

    /// Appends every [`ArrayId`] written by `self` into `out`.
    pub fn collect_array_writes(&self, out: &mut Vec<ArrayId>) {
        match self {
            Self::Signal(_)
            | Self::SignalSlice { .. }
            | Self::Local(_)
            | Self::LocalSlice { .. } => {}
            Self::ArrayElem { array, .. } => out.push(*array),
            Self::Concat(parts) => {
                for p in parts {
                    p.collect_array_writes(out);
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
    /// Procedural `task` or `void function` call statement (IEEE 1800-2023 §13).
    Call {
        /// Target subroutine ID.
        sub: SubroutineId,
        /// Ordered actual arguments matching [`SubroutineDecl::params`].
        args: Vec<CallArg>,
    },
    /// Early return from a `function` or `task` (`return [expr];`).
    Return(Option<SimExpr>),
    /// Memory file load (`$readmemh` / `$readmemb`, IEEE 1800-2023 §21.4).
    ReadMem {
        /// `true` for `$readmemh` (hex), `false` for `$readmemb` (binary).
        hex: bool,
        /// Path to memory initialization file.
        path: String,
        /// Target unpacked array.
        array: ArrayId,
        /// Optional starting address expression.
        start: Option<SimExpr>,
        /// Optional finishing address expression.
        finish: Option<SimExpr>,
    },
    /// Source attribution wrapper associating an inner statement with [`SimDesign::stmt_table`].
    Meta {
        /// Dense index into [`SimDesign::stmt_table`].
        id: StmtId,
        /// Wrapped statement.
        inner: Box<Stmt>,
    },
}

impl Stmt {
    /// Peels any [`Stmt::Meta`] wrappers to inspect the underlying statement node.
    #[must_use]
    pub fn unwrap_meta(&self) -> &Self {
        let mut cur = self;
        while let Self::Meta { inner, .. } = cur {
            cur = inner;
        }
        cur
    }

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
                lhs.collect_reads(reads);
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
            Self::Call { args, .. } => {
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_reads(reads);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_writes(writes);
                        t.collect_reads(reads);
                    }
                }
            }
            Self::Return(expr) => {
                if let Some(e) = expr {
                    e.collect_reads(reads);
                }
            }
            Self::ReadMem { start, finish, .. } => {
                if let Some(s) = start {
                    s.collect_reads(reads);
                }
                if let Some(f) = finish {
                    f.collect_reads(reads);
                }
            }
            Self::Meta { inner, .. } => inner.collect_io(reads, writes),
        }
    }

    /// Collects all statically referenced read and write [`ArrayId`]s inside `self`.
    pub fn collect_array_io(
        &self,
        array_reads: &mut Vec<ArrayId>,
        array_writes: &mut Vec<ArrayId>,
    ) {
        match self {
            Self::Noop | Self::Finish | Self::Stop | Self::DumpFile(_) | Self::DumpVars => {}
            Self::Block(stmts) => {
                for s in stmts {
                    s.collect_array_io(array_reads, array_writes);
                }
            }
            Self::LocalDecl { init, .. } => {
                if let Some(e) = init {
                    e.collect_array_reads(array_reads);
                }
            }
            Self::Assign { lhs, rhs, .. } => {
                lhs.collect_array_writes(array_writes);
                lhs.collect_array_reads(array_reads);
                rhs.collect_array_reads(array_reads);
            }
            Self::Delay { ticks, body } => {
                ticks.collect_array_reads(array_reads);
                body.collect_array_io(array_reads, array_writes);
            }
            Self::EventWait { body, .. } => {
                body.collect_array_io(array_reads, array_writes);
            }
            Self::If {
                cond,
                then_branch,
                else_branch,
            } => {
                cond.collect_array_reads(array_reads);
                then_branch.collect_array_io(array_reads, array_writes);
                if let Some(eb) = else_branch {
                    eb.collect_array_io(array_reads, array_writes);
                }
            }
            Self::Case {
                expr,
                arms,
                default,
                ..
            } => {
                expr.collect_array_reads(array_reads);
                for (pats, body) in arms {
                    for p in pats {
                        p.collect_array_reads(array_reads);
                    }
                    body.collect_array_io(array_reads, array_writes);
                }
                if let Some(def) = default {
                    def.collect_array_io(array_reads, array_writes);
                }
            }
            Self::Repeat { count, body } => {
                count.collect_array_reads(array_reads);
                body.collect_array_io(array_reads, array_writes);
            }
            Self::While { cond, body } => {
                cond.collect_array_reads(array_reads);
                body.collect_array_io(array_reads, array_writes);
            }
            Self::For {
                init,
                cond,
                step,
                body,
            } => {
                if let Some(i) = init {
                    i.collect_array_io(array_reads, array_writes);
                }
                if let Some(c) = cond {
                    c.collect_array_reads(array_reads);
                }
                if let Some(st) = step {
                    st.collect_array_io(array_reads, array_writes);
                }
                body.collect_array_io(array_reads, array_writes);
            }
            Self::Display { args, .. } => {
                for a in args {
                    if let FormatArg::Expr(e) = a {
                        e.collect_array_reads(array_reads);
                    }
                }
            }
            Self::Call { args, .. } => {
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_array_reads(array_reads);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_array_writes(array_writes);
                        t.collect_array_reads(array_reads);
                    }
                }
            }
            Self::Return(expr) => {
                if let Some(e) = expr {
                    e.collect_array_reads(array_reads);
                }
            }
            Self::ReadMem {
                array,
                start,
                finish,
                ..
            } => {
                array_writes.push(*array);
                if let Some(s) = start {
                    s.collect_array_reads(array_reads);
                }
                if let Some(f) = finish {
                    f.collect_array_reads(array_reads);
                }
            }
            Self::Meta { inner, .. } => inner.collect_array_io(array_reads, array_writes),
        }
    }

    /// Returns `true` if `self` contains timing controls, `$display`, `$finish`, `$stop`,
    /// `$readmem*`, or procedural `Call` statements (use [`SimDesign::stmt_has_behavioral_effects`]
    /// to resolve subroutine bodies transitively).
    #[must_use]
    pub fn has_behavioral_effects(&self) -> bool {
        match self {
            Self::Noop | Self::LocalDecl { .. } | Self::Assign { .. } | Self::Return(_) => false,
            Self::Delay { .. }
            | Self::EventWait { .. }
            | Self::Display { .. }
            | Self::Finish
            | Self::Stop
            | Self::DumpFile(_)
            | Self::DumpVars
            | Self::Call { .. }
            | Self::ReadMem { .. } => true,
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
            Self::Meta { inner, .. } => inner.has_behavioral_effects(),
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
    /// Deduplicated, sorted unpacked arrays read by this process.
    pub array_reads: Vec<ArrayId>,
    /// Deduplicated, sorted unpacked arrays written by this process.
    pub array_writes: Vec<ArrayId>,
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
    /// Elaborated fixed-size unpacked arrays.
    pub arrays: Vec<ArrayDecl>,
    /// Elaborated `function` and `task` subroutines.
    pub subroutines: Vec<SubroutineDecl>,
    /// Per-[`LocalSlot`] 4-state flag (`true` = 4-state `logic`/`reg`, `false` = 2-state `bit`/`int`).
    pub local_four_state: Vec<bool>,
    /// Elaborated processes and continuous assignments.
    pub processes: Vec<ProcessDecl>,
    /// Deterministic path lookup (`"top.u_dut.q"` -> [`SignalId`]).
    pub signal_by_path: BTreeMap<String, SignalId>,
    /// Deterministic path lookup (`"top.u_dut.mem"` -> [`ArrayId`]).
    pub array_by_path: BTreeMap<String, ArrayId>,
    /// Optional per-bit [`NetKind`] overrides for heterogeneous nets (e.g. partial-slice
    /// `pullup`/`pulldown` or mixed `alias` slices); absent entries use [`SignalDecl::net_kind`].
    pub per_bit_net_kind: BTreeMap<SignalId, Vec<NetKind>>,
    /// Deduplicated 1-based source file path table (`files[0] == ""`).
    pub files: Vec<String>,
    /// Elaborated statement and ternary expression source metadata indexed by [`StmtId`].
    pub stmt_table: Vec<StmtMeta>,
    /// Source locations and pattern strings for `case` arms indexed by the `case` statement's [`StmtId`].
    pub case_arms: BTreeMap<StmtId, Vec<(SourceLoc, String)>>,
    /// Source locations of `default:` keywords for `case` statements indexed by [`StmtId`].
    pub case_default_locs: BTreeMap<StmtId, SourceLoc>,
    /// Source locations for each scope indexed by [`ScopeId`].
    pub scope_locs: Vec<SourceLoc>,
    /// Source locations for each signal indexed by [`SignalId`].
    pub signal_locs: Vec<SourceLoc>,
    /// Source locations for each unpacked array indexed by [`ArrayId`].
    pub array_locs: Vec<SourceLoc>,
    /// Source locations for each subroutine indexed by [`SubroutineId`].
    pub subroutine_locs: Vec<SourceLoc>,
    /// Source locations for each process indexed by [`ProcessId`].
    pub process_locs: Vec<SourceLoc>,
}

impl SimDesign {
    /// Looks up a source file path by 1-based file index (`0` returns `None`).
    #[must_use]
    pub fn file_path(&self, file_id: u32) -> Option<&str> {
        if file_id == 0 {
            return None;
        }
        self.files
            .get(file_id as usize)
            .filter(|s| !s.is_empty())
            .map(String::as_str)
    }

    /// Formats a [`SourceLoc`] against [`Self::files`].
    #[must_use]
    pub fn format_loc(&self, loc: SourceLoc) -> String {
        loc.display_with(&self.files)
    }

    /// Returns elaborated metadata for `id`.
    #[must_use]
    pub fn stmt_meta(&self, id: StmtId) -> Option<&StmtMeta> {
        self.stmt_table.get(id.0 as usize)
    }

    /// Returns `(loc, pattern_summary)` for arm `arm_idx` of `case` statement `id`.
    #[must_use]
    pub fn case_arm_meta(&self, id: StmtId, arm_idx: usize) -> Option<(SourceLoc, &str)> {
        self.case_arms
            .get(&id)
            .and_then(|arms| arms.get(arm_idx))
            .map(|(loc, text)| (*loc, text.as_str()))
    }

    /// Returns the [`SourceLoc`] of the `default:` keyword for `case` statement `id`, if present.
    #[must_use]
    pub fn case_default_loc(&self, id: StmtId) -> Option<SourceLoc> {
        self.case_default_locs.get(&id).copied()
    }

    /// Returns the declaration [`SourceLoc`] for scope `id` (or [`SourceLoc::UNKNOWN`]).
    #[must_use]
    pub fn scope_loc(&self, id: ScopeId) -> SourceLoc {
        self.scope_locs
            .get(id.0 as usize)
            .copied()
            .unwrap_or(SourceLoc::UNKNOWN)
    }

    /// Returns the declaration [`SourceLoc`] for signal `id` (or [`SourceLoc::UNKNOWN`]).
    #[must_use]
    pub fn signal_loc(&self, id: SignalId) -> SourceLoc {
        self.signal_locs
            .get(id.0 as usize)
            .copied()
            .unwrap_or(SourceLoc::UNKNOWN)
    }

    /// Returns the declaration [`SourceLoc`] for array `id` (or [`SourceLoc::UNKNOWN`]).
    #[must_use]
    pub fn array_loc(&self, id: ArrayId) -> SourceLoc {
        self.array_locs
            .get(id.0 as usize)
            .copied()
            .unwrap_or(SourceLoc::UNKNOWN)
    }

    /// Returns the declaration [`SourceLoc`] for subroutine `id` (or [`SourceLoc::UNKNOWN`]).
    #[must_use]
    pub fn subroutine_loc(&self, id: SubroutineId) -> SourceLoc {
        self.subroutine_locs
            .get(id.0 as usize)
            .copied()
            .unwrap_or(SourceLoc::UNKNOWN)
    }

    /// Returns the declaration [`SourceLoc`] for process `id` (or [`SourceLoc::UNKNOWN`]).
    #[must_use]
    pub fn process_loc(&self, id: ProcessId) -> SourceLoc {
        self.process_locs
            .get(id.0 as usize)
            .copied()
            .unwrap_or(SourceLoc::UNKNOWN)
    }
    /// Looks up a signal by its full hierarchical path (`"top.count"`).
    #[must_use]
    pub fn signal_by_path(&self, path: &str) -> Option<SignalId> {
        self.signal_by_path.get(path).copied()
    }

    /// Looks up an unpacked array by its full hierarchical path (`"top.mem"`).
    #[must_use]
    pub fn array_by_path(&self, path: &str) -> Option<ArrayId> {
        self.array_by_path.get(path).copied()
    }

    /// Returns declaration metadata for `id`.
    #[must_use]
    pub fn signal(&self, id: SignalId) -> Option<&SignalDecl> {
        self.signals.get(id.0 as usize)
    }

    /// Returns optional per-bit [`NetKind`] overrides for heterogeneous net `id`.
    #[must_use]
    pub fn per_bit_net_kind(&self, id: SignalId) -> Option<&[NetKind]> {
        self.per_bit_net_kind.get(&id).map(Vec::as_slice)
    }

    /// Returns unpacked array metadata for `id`.
    #[must_use]
    pub fn array(&self, id: ArrayId) -> Option<&ArrayDecl> {
        self.arrays.get(id.0 as usize)
    }

    /// Returns subroutine metadata for `id`.
    #[must_use]
    pub fn subroutine(&self, id: SubroutineId) -> Option<&SubroutineDecl> {
        self.subroutines.get(id.0 as usize)
    }

    /// Returns `true` if `slot` holds a 4-state local variable (defaults to `true` for synthetic slots).
    #[must_use]
    pub fn local_four_state(&self, slot: LocalSlot) -> bool {
        self.local_four_state
            .get(slot.0 as usize)
            .copied()
            .unwrap_or(true)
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

    /// Transitively collects all signal and unpacked-array reads/writes reachable from `stmt`,
    /// including called [`SubroutineDecl`] bodies (guarded against recursive cycles).
    pub fn collect_io_transitive(
        &self,
        stmt: &Stmt,
        reads: &mut Vec<SignalId>,
        writes: &mut Vec<SignalId>,
        array_reads: &mut Vec<ArrayId>,
        array_writes: &mut Vec<ArrayId>,
    ) {
        let mut visited = BTreeSet::new();
        self.collect_io_stmt_rec(stmt, reads, writes, array_reads, array_writes, &mut visited);
    }

    /// Returns `true` if `stmt` (or any transitively called subroutine) contains behavioral
    /// effects such as tasks, timing controls, `$display`, `$finish`, `$stop`, or `$readmem*`.
    #[must_use]
    pub fn stmt_has_behavioral_effects(&self, stmt: &Stmt) -> bool {
        let mut visited = BTreeSet::new();
        self.stmt_has_effects_rec(stmt, &mut visited)
    }

    fn collect_io_stmt_rec(
        &self,
        stmt: &Stmt,
        reads: &mut Vec<SignalId>,
        writes: &mut Vec<SignalId>,
        array_reads: &mut Vec<ArrayId>,
        array_writes: &mut Vec<ArrayId>,
        visited: &mut BTreeSet<SubroutineId>,
    ) {
        match stmt {
            Stmt::Noop | Stmt::Finish | Stmt::Stop | Stmt::DumpFile(_) | Stmt::DumpVars => {}
            Stmt::Block(stmts) => {
                for s in stmts {
                    self.collect_io_stmt_rec(s, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::LocalDecl { init, .. } => {
                if let Some(e) = init {
                    self.collect_io_expr_rec(e, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::Assign { lhs, rhs, .. } => {
                self.collect_io_lhs_rec(lhs, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(rhs, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::Delay { ticks, body } => {
                self.collect_io_expr_rec(ticks, reads, writes, array_reads, array_writes, visited);
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::EventWait { events, body } => {
                for ev in events {
                    reads.push(ev.signal);
                }
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::If {
                cond,
                then_branch,
                else_branch,
            } => {
                self.collect_io_expr_rec(cond, reads, writes, array_reads, array_writes, visited);
                self.collect_io_stmt_rec(
                    then_branch,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
                if let Some(eb) = else_branch {
                    self.collect_io_stmt_rec(eb, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::Case {
                expr,
                arms,
                default,
                ..
            } => {
                self.collect_io_expr_rec(expr, reads, writes, array_reads, array_writes, visited);
                for (pats, body) in arms {
                    for p in pats {
                        self.collect_io_expr_rec(
                            p,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    self.collect_io_stmt_rec(
                        body,
                        reads,
                        writes,
                        array_reads,
                        array_writes,
                        visited,
                    );
                }
                if let Some(def) = default {
                    self.collect_io_stmt_rec(
                        def,
                        reads,
                        writes,
                        array_reads,
                        array_writes,
                        visited,
                    );
                }
            }
            Stmt::Repeat { count, body } => {
                self.collect_io_expr_rec(count, reads, writes, array_reads, array_writes, visited);
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::While { cond, body } => {
                self.collect_io_expr_rec(cond, reads, writes, array_reads, array_writes, visited);
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::For {
                init,
                cond,
                step,
                body,
            } => {
                if let Some(i) = init {
                    self.collect_io_stmt_rec(i, reads, writes, array_reads, array_writes, visited);
                }
                if let Some(c) = cond {
                    self.collect_io_expr_rec(c, reads, writes, array_reads, array_writes, visited);
                }
                if let Some(st) = step {
                    self.collect_io_stmt_rec(st, reads, writes, array_reads, array_writes, visited);
                }
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::Display { args, .. } => {
                for a in args {
                    if let FormatArg::Expr(e) = a {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            Stmt::Call { sub, args } => {
                self.collect_io_call_rec(
                    *sub,
                    args,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
            }
            Stmt::Return(expr) => {
                if let Some(e) = expr {
                    self.collect_io_expr_rec(e, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::ReadMem {
                array,
                start,
                finish,
                ..
            } => {
                array_writes.push(*array);
                if let Some(s) = start {
                    self.collect_io_expr_rec(s, reads, writes, array_reads, array_writes, visited);
                }
                if let Some(f) = finish {
                    self.collect_io_expr_rec(f, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::Meta { inner, .. } => {
                self.collect_io_stmt_rec(inner, reads, writes, array_reads, array_writes, visited);
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn collect_io_call_rec(
        &self,
        sub: SubroutineId,
        args: &[CallArg],
        reads: &mut Vec<SignalId>,
        writes: &mut Vec<SignalId>,
        array_reads: &mut Vec<ArrayId>,
        array_writes: &mut Vec<ArrayId>,
        visited: &mut BTreeSet<SubroutineId>,
    ) {
        for arg in args {
            if let Some(e) = &arg.expr {
                self.collect_io_expr_rec(e, reads, writes, array_reads, array_writes, visited);
            }
            if let Some(t) = &arg.target {
                self.collect_io_lhs_rec(t, reads, writes, array_reads, array_writes, visited);
            }
        }
        if visited.insert(sub) {
            if let Some(decl) = self.subroutine(sub) {
                self.collect_io_stmt_rec(
                    &decl.body,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
            }
        }
    }

    fn collect_io_lhs_rec(
        &self,
        lhs: &LhsTarget,
        reads: &mut Vec<SignalId>,
        writes: &mut Vec<SignalId>,
        array_reads: &mut Vec<ArrayId>,
        array_writes: &mut Vec<ArrayId>,
        visited: &mut BTreeSet<SubroutineId>,
    ) {
        match lhs {
            LhsTarget::Signal(id) | LhsTarget::SignalSlice { sig: id, .. } => writes.push(*id),
            LhsTarget::Local(_) | LhsTarget::LocalSlice { .. } => {}
            LhsTarget::ArrayElem { array, indices, .. } => {
                array_writes.push(*array);
                for idx in indices {
                    self.collect_io_expr_rec(
                        idx,
                        reads,
                        writes,
                        array_reads,
                        array_writes,
                        visited,
                    );
                }
            }
            LhsTarget::Concat(parts) => {
                for p in parts {
                    self.collect_io_lhs_rec(p, reads, writes, array_reads, array_writes, visited);
                }
            }
        }
    }

    fn collect_io_expr_rec(
        &self,
        expr: &SimExpr,
        reads: &mut Vec<SignalId>,
        writes: &mut Vec<SignalId>,
        array_reads: &mut Vec<ArrayId>,
        array_writes: &mut Vec<ArrayId>,
        visited: &mut BTreeSet<SubroutineId>,
    ) {
        match expr {
            SimExpr::Const(_) | SimExpr::Local(_) | SimExpr::SysTime => {}
            SimExpr::Signal(id) => reads.push(*id),
            SimExpr::Unary { arg, .. }
            | SimExpr::Replicate { expr: arg, .. }
            | SimExpr::Slice { base: arg, .. }
            | SimExpr::Resize { arg, .. }
            | SimExpr::CastSign { arg, .. }
            | SimExpr::CastFourState { arg, .. } => {
                self.collect_io_expr_rec(arg, reads, writes, array_reads, array_writes, visited);
            }
            SimExpr::Binary { lhs, rhs, .. }
            | SimExpr::DynSelect {
                base: lhs,
                index: rhs,
                ..
            }
            | SimExpr::TriBuf {
                data: lhs,
                enable: rhs,
                ..
            } => {
                self.collect_io_expr_rec(lhs, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(rhs, reads, writes, array_reads, array_writes, visited);
            }
            SimExpr::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => {
                self.collect_io_expr_rec(cond, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(
                    then_val,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
                self.collect_io_expr_rec(
                    else_val,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
            }
            SimExpr::Concat(parts) => {
                for p in parts {
                    self.collect_io_expr_rec(p, reads, writes, array_reads, array_writes, visited);
                }
            }
            SimExpr::ArrayRead { array, indices } => {
                array_reads.push(*array);
                for idx in indices {
                    self.collect_io_expr_rec(
                        idx,
                        reads,
                        writes,
                        array_reads,
                        array_writes,
                        visited,
                    );
                }
            }
            SimExpr::Call { sub, args } => {
                self.collect_io_call_rec(
                    *sub,
                    args,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
            }
        }
    }

    fn stmt_has_effects_rec(&self, stmt: &Stmt, visited: &mut BTreeSet<SubroutineId>) -> bool {
        match stmt {
            Stmt::Noop => false,
            Stmt::LocalDecl { init, .. } => init
                .as_ref()
                .is_some_and(|e| self.expr_has_effects_rec(e, visited)),
            Stmt::Assign { lhs, rhs, .. } => {
                self.lhs_has_effects_rec(lhs, visited) || self.expr_has_effects_rec(rhs, visited)
            }
            Stmt::Return(expr) => expr
                .as_ref()
                .is_some_and(|e| self.expr_has_effects_rec(e, visited)),
            Stmt::Delay { .. }
            | Stmt::EventWait { .. }
            | Stmt::Display { .. }
            | Stmt::Finish
            | Stmt::Stop
            | Stmt::DumpFile(_)
            | Stmt::DumpVars
            | Stmt::ReadMem { .. } => true,
            Stmt::Block(stmts) => stmts.iter().any(|s| self.stmt_has_effects_rec(s, visited)),
            Stmt::If {
                cond,
                then_branch,
                else_branch,
            } => {
                self.expr_has_effects_rec(cond, visited)
                    || self.stmt_has_effects_rec(then_branch, visited)
                    || else_branch
                        .as_deref()
                        .is_some_and(|b| self.stmt_has_effects_rec(b, visited))
            }
            Stmt::Case {
                expr,
                arms,
                default,
                ..
            } => {
                self.expr_has_effects_rec(expr, visited)
                    || arms.iter().any(|(pats, b)| {
                        pats.iter().any(|p| self.expr_has_effects_rec(p, visited))
                            || self.stmt_has_effects_rec(b, visited)
                    })
                    || default
                        .as_deref()
                        .is_some_and(|b| self.stmt_has_effects_rec(b, visited))
            }
            Stmt::Repeat { count, body } => {
                self.expr_has_effects_rec(count, visited)
                    || self.stmt_has_effects_rec(body, visited)
            }
            Stmt::While { cond, body } => {
                self.expr_has_effects_rec(cond, visited) || self.stmt_has_effects_rec(body, visited)
            }
            Stmt::For {
                init,
                cond,
                step,
                body,
            } => {
                init.as_deref()
                    .is_some_and(|i| self.stmt_has_effects_rec(i, visited))
                    || cond
                        .as_ref()
                        .is_some_and(|c| self.expr_has_effects_rec(c, visited))
                    || step
                        .as_deref()
                        .is_some_and(|s| self.stmt_has_effects_rec(s, visited))
                    || self.stmt_has_effects_rec(body, visited)
            }
            Stmt::Call { sub, args } => self.call_has_effects_rec(*sub, args, visited),
            Stmt::Meta { inner, .. } => self.stmt_has_effects_rec(inner, visited),
        }
    }

    fn call_has_effects_rec(
        &self,
        sub: SubroutineId,
        args: &[CallArg],
        visited: &mut BTreeSet<SubroutineId>,
    ) -> bool {
        for arg in args {
            if arg
                .expr
                .as_ref()
                .is_some_and(|e| self.expr_has_effects_rec(e, visited))
            {
                return true;
            }
            if arg
                .target
                .as_ref()
                .is_some_and(|t| self.lhs_has_effects_rec(t, visited))
            {
                return true;
            }
        }
        let Some(decl) = self.subroutine(sub) else {
            return true;
        };
        if decl.is_task || !decl.is_automatic || !decl.static_locals.is_empty() {
            return true;
        }
        if visited.insert(sub) {
            self.stmt_has_effects_rec(&decl.body, visited)
        } else {
            false
        }
    }

    fn lhs_has_effects_rec(&self, lhs: &LhsTarget, visited: &mut BTreeSet<SubroutineId>) -> bool {
        match lhs {
            LhsTarget::Signal(_)
            | LhsTarget::SignalSlice { .. }
            | LhsTarget::Local(_)
            | LhsTarget::LocalSlice { .. } => false,
            LhsTarget::ArrayElem { indices, .. } => indices
                .iter()
                .any(|idx| self.expr_has_effects_rec(idx, visited)),
            LhsTarget::Concat(parts) => parts.iter().any(|p| self.lhs_has_effects_rec(p, visited)),
        }
    }

    fn expr_has_effects_rec(&self, expr: &SimExpr, visited: &mut BTreeSet<SubroutineId>) -> bool {
        match expr {
            SimExpr::Const(_) | SimExpr::Signal(_) | SimExpr::Local(_) | SimExpr::SysTime => false,
            SimExpr::Unary { arg, .. }
            | SimExpr::Replicate { expr: arg, .. }
            | SimExpr::Slice { base: arg, .. }
            | SimExpr::Resize { arg, .. }
            | SimExpr::CastSign { arg, .. }
            | SimExpr::CastFourState { arg, .. } => self.expr_has_effects_rec(arg, visited),
            SimExpr::Binary { lhs, rhs, .. }
            | SimExpr::DynSelect {
                base: lhs,
                index: rhs,
                ..
            }
            | SimExpr::TriBuf {
                data: lhs,
                enable: rhs,
                ..
            } => self.expr_has_effects_rec(lhs, visited) || self.expr_has_effects_rec(rhs, visited),
            SimExpr::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => {
                self.expr_has_effects_rec(cond, visited)
                    || self.expr_has_effects_rec(then_val, visited)
                    || self.expr_has_effects_rec(else_val, visited)
            }
            SimExpr::Concat(parts) | SimExpr::ArrayRead { indices: parts, .. } => {
                parts.iter().any(|p| self.expr_has_effects_rec(p, visited))
            }
            SimExpr::Call { sub, args } => self.call_has_effects_rec(*sub, args, visited),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn array_decl_elem_count_and_flat_index() {
        let decl = ArrayDecl {
            id: ArrayId(0),
            name: "mem".to_string(),
            full_path: "top.mem".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 1), (3, 0)],
            elem_width: 8,
            signed: false,
            four_state: true,
        };
        assert_eq!(decl.elem_count(), 8);
        assert_eq!(decl.flat_index(&[0, 3]), Some(0));
        assert_eq!(decl.flat_index(&[0, 0]), Some(3));
        assert_eq!(decl.flat_index(&[1, 2]), Some(5));
        assert_eq!(decl.flat_index(&[1, 0]), Some(7));
        assert_eq!(decl.flat_index(&[2, 0]), None);
        assert_eq!(decl.flat_index(&[0, -1]), None);
        assert_eq!(decl.flat_index(&[0]), None);
    }

    #[test]
    fn transitive_io_and_behavioral_effects_with_recursion_guard() {
        // f0 (function) reads Signal(0), reads Array(0)[Signal(1)], and recursively calls f0.
        // t0 (task) contains Display.
        let f0 = SubroutineDecl {
            id: SubroutineId(0),
            name: "f0".to_string(),
            is_task: false,
            is_automatic: true,
            params: Vec::new(),
            ret_slot: Some(LocalSlot(0)),
            ret_width: 8,
            ret_signed: false,
            ret_four_state: true,
            static_locals: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::LocalSlice {
                        slot: LocalSlot(0),
                        lo: 0,
                        width: 8,
                        four_state: true,
                    },
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Signal(SignalId(0))),
                        rhs: Box::new(SimExpr::ArrayRead {
                            array: ArrayId(0),
                            indices: vec![SimExpr::Signal(SignalId(1))],
                        }),
                    },
                    nonblocking: false,
                },
                Stmt::Return(Some(SimExpr::Call {
                    sub: SubroutineId(0),
                    args: Vec::new(),
                })),
            ]),
        };
        let t0 = SubroutineDecl {
            id: SubroutineId(1),
            name: "t0".to_string(),
            is_task: true,
            is_automatic: false,
            params: Vec::new(),
            ret_slot: None,
            ret_width: 1,
            ret_signed: false,
            ret_four_state: false,
            static_locals: Vec::new(),
            body: Stmt::Noop,
        };
        let design = SimDesign {
            subroutines: vec![f0, t0],
            ..SimDesign::default()
        };

        // Calling f0 in an assign writing ArrayElem[Signal(2)] -> Signal(3) via output arg.
        let stmt_pure = Stmt::Assign {
            lhs: LhsTarget::ArrayElem {
                array: ArrayId(1),
                indices: vec![SimExpr::Signal(SignalId(2))],
                slice: None,
            },
            rhs: SimExpr::Call {
                sub: SubroutineId(0),
                args: vec![CallArg {
                    expr: None,
                    target: Some(LhsTarget::Signal(SignalId(3))),
                }],
            },
            nonblocking: false,
        };
        let mut reads = Vec::new();
        let mut writes = Vec::new();
        let mut arr_reads = Vec::new();
        let mut arr_writes = Vec::new();
        design.collect_io_transitive(
            &stmt_pure,
            &mut reads,
            &mut writes,
            &mut arr_reads,
            &mut arr_writes,
        );
        reads.sort_unstable();
        reads.dedup();
        assert_eq!(reads, vec![SignalId(0), SignalId(1), SignalId(2)]);
        assert_eq!(writes, vec![SignalId(3)]);
        assert_eq!(arr_reads, vec![ArrayId(0)]);
        assert_eq!(arr_writes, vec![ArrayId(1)]);
        assert!(!design.stmt_has_behavioral_effects(&stmt_pure));

        // Task call and ReadMem are behavioral; Return alone is non-behavioral.
        let task_stmt = Stmt::Call {
            sub: SubroutineId(1),
            args: Vec::new(),
        };
        assert!(design.stmt_has_behavioral_effects(&task_stmt));
        assert!(Stmt::ReadMem {
            hex: true,
            path: "mem.hex".to_string(),
            array: ArrayId(0),
            start: None,
            finish: None,
        }
        .has_behavioral_effects());
        assert!(!Stmt::Return(None).has_behavioral_effects());

        // Function with static_locals is treated as having behavioral effects (stateful across calls).
        let f_static = SubroutineDecl {
            id: SubroutineId(2),
            name: "f_static".to_string(),
            is_task: false,
            is_automatic: true,
            params: Vec::new(),
            ret_slot: Some(LocalSlot(0)),
            ret_width: 32,
            ret_signed: true,
            ret_four_state: false,
            static_locals: vec![(LocalSlot(1), 32, true, false)],
            body: Stmt::Return(Some(SimExpr::Local(LocalSlot(1)))),
        };
        let design2 = SimDesign {
            subroutines: vec![f_static],
            ..SimDesign::default()
        };
        let call_static = Stmt::Assign {
            lhs: LhsTarget::Signal(SignalId(0)),
            rhs: SimExpr::Call {
                sub: SubroutineId(0),
                args: Vec::new(),
            },
            nonblocking: false,
        };
        assert!(design2.stmt_has_behavioral_effects(&call_static));
    }

    #[test]
    fn source_loc_stmt_meta_and_display_compact() {
        assert!(SourceLoc::UNKNOWN.is_unknown());
        assert_eq!(SourceLoc::UNKNOWN.display_with(&[]), "<unknown>");
        let loc = SourceLoc {
            file: 1,
            line: 12,
            column: 5,
            expansion: Some((1, 4)),
        };
        let files = vec![String::new(), "rtl/alu.sv".to_string()];
        assert_eq!(loc.display_with(&files), "rtl/alu.sv:12:5");

        let meta = StmtMeta {
            id: StmtId(0),
            loc,
            summary: "en ? a : b".to_string(),
        };
        let mut design = SimDesign {
            files,
            stmt_table: vec![meta],
            scope_locs: vec![loc],
            signal_locs: vec![loc],
            ..SimDesign::default()
        };
        design
            .case_arms
            .insert(StmtId(0), vec![(loc, "2'b01".to_string())]);
        design.case_default_locs.insert(StmtId(0), loc);
        assert_eq!(design.file_path(0), None);
        assert_eq!(design.file_path(1), Some("rtl/alu.sv"));
        assert_eq!(design.format_loc(loc), "rtl/alu.sv:12:5");
        assert_eq!(design.scope_loc(ScopeId(0)), loc);
        assert_eq!(design.scope_loc(ScopeId(99)), SourceLoc::UNKNOWN);
        assert_eq!(design.signal_loc(SignalId(0)), loc);
        assert_eq!(design.case_arm_meta(StmtId(0), 0), Some((loc, "2'b01")));
        assert_eq!(design.case_default_loc(StmtId(0)), Some(loc));

        let wrapped = Stmt::Meta {
            id: StmtId(0),
            inner: Box::new(Stmt::Finish),
        };
        assert_eq!(wrapped.unwrap_meta(), &Stmt::Finish);
        assert!(wrapped.has_behavioral_effects());
        assert!(design.stmt_has_behavioral_effects(&wrapped));

        let cond_expr = SimExpr::Cond {
            cond: Box::new(SimExpr::Signal(SignalId(0))),
            then_val: Box::new(SimExpr::Const(Logic4::from_u64(4, false, 1))),
            else_val: Box::new(SimExpr::Const(Logic4::from_u64(4, false, 0))),
            meta: Some(StmtId(0)),
        };
        assert_eq!(cond_expr.display_compact(None), "sig#0 ? 4'b0001 : 4'b0000");
    }
}
