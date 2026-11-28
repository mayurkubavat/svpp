//! Immutable, format-neutral simulation intermediate representation (`SimDesign`).
//!
//! This module depends **only** on [`crate::value`] (zero dependency on `svlang`),
//! so it can be extracted cleanly into a standalone `svrun-ir` crate shared by
//! interpreters, multi-core partitioners, JIT/AOT compilers, GPU codegens, and
//! GUI/MCP debug browsers.

use std::collections::{BTreeMap, BTreeSet};

use crate::value::{Logic4, NetKind, SimValue};

/// Dense identifier for a signal in [`SimDesign::signals`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SignalId(pub u32);

/// Dense identifier for a fixed-size unpacked array in [`SimDesign::arrays`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ArrayId(pub u32);

/// Dense identifier for a module/interface/package-level HVL variable in [`SimDesign::hvl_vars`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct HvlVarId(pub u32);

/// Dense identifier for an elaborated/specialized class declaration in [`SimDesign::classes`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ClassId(pub u32);

/// Dense identifier for an elaborated clocking block in [`SimDesign::clockings`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ClockingId(pub u32);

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

/// Static HVL type descriptor for dynamic SystemVerilog variables, class fields, and containers.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum HvlType {
    /// Packed 2-state or 4-state bit-vector (`logic`, `bit`, `int`, `byte`, packed struct, enum).
    Packed {
        /// Bit width (`>= 1`).
        width: u32,
        /// Two's-complement signedness.
        signed: bool,
        /// Four-state (`logic`/`reg`/`integer`) vs two-state (`bit`/`int`).
        four_state: bool,
    },
    /// Dynamic IEEE 1800-2023 §6.16 `string`.
    String,
    /// Named IEEE 1800-2023 §15.5 `event`.
    Event,
    /// Built-in IEEE 1800-2023 §15.3 `semaphore`.
    Semaphore,
    /// Built-in IEEE 1800-2023 §15.4 `mailbox` (untyped or parameterized).
    Mailbox,
    /// Virtual interface handle (`virtual [interface] def_name[.modport]`).
    VirtualInterface {
        /// Interface definition name.
        def_name: String,
        /// Optional modport qualifier.
        modport: Option<String>,
    },
    /// Class object handle referencing [`SimDesign::classes`].
    Class(ClassId),
    /// Queue (`T q[$]`, IEEE 1800-2023 §7.10).
    Queue(Box<HvlType>),
    /// Dynamic array (`T arr[]`, IEEE 1800-2023 §7.5).
    DynArray(Box<HvlType>),
    /// Associative array (`T aa[K]`, IEEE 1800-2023 §7.8).
    AssocArray {
        /// `true` when the key type is `string`, `false` for integral/`*` keys.
        key_is_string: bool,
        /// Integral key bit width (ignored when `key_is_string`).
        key_width: u32,
        /// Integral key signedness (ignored when `key_is_string`).
        key_signed: bool,
        /// Element value type.
        elem: Box<HvlType>,
    },
    /// `void` return type.
    Void,
    /// IEEE 754 double-precision `real` / `realtime` / `shortreal`.
    Real,
    /// Opaque C pointer handle (`chandle`, IEEE 1800-2023 §6.14).
    Chandle,
}

impl HvlType {
    /// Default uninitialized value for this type per IEEE 1800-2023 Table 6-7.
    #[must_use]
    pub fn default_value(&self) -> SimValue {
        match self {
            Self::Packed {
                width,
                signed,
                four_state,
            } => {
                if *four_state {
                    SimValue::Logic(Logic4::all_x(*width, *signed))
                } else {
                    SimValue::Logic(Logic4::zero(*width, *signed))
                }
            }
            Self::String => SimValue::Str(String::new()),
            Self::Event => SimValue::Event(None),
            Self::Semaphore | Self::Mailbox | Self::Class(_) => SimValue::Handle(None),
            Self::VirtualInterface { .. } => SimValue::Vif(None),
            Self::Queue(_) | Self::DynArray(_) => SimValue::Seq(Vec::new()),
            Self::AssocArray { .. } => SimValue::Assoc(BTreeMap::new()),
            Self::Void => SimValue::Logic(Logic4::zero(1, false)),
            Self::Real => SimValue::from_f64(0.0),
            Self::Chandle => SimValue::Chandle(0),
        }
    }

    /// Returns `true` if `self` is a non-packed HVL type.
    #[must_use]
    pub const fn is_hvl(&self) -> bool {
        !matches!(self, Self::Packed { .. } | Self::Void)
    }
}

/// Static declaration metadata for one module/interface/package-level HVL variable.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HvlVarDecl {
    /// Arena index in [`SimDesign::hvl_vars`].
    pub id: HvlVarId,
    /// Local variable name.
    pub name: String,
    /// Full hierarchical path (`"top.mbx"`).
    pub full_path: String,
    /// Owning scope.
    pub scope: ScopeId,
    /// Declared HVL type.
    pub ty: HvlType,
    /// Optional declaration initializer expression evaluated at time 0.
    pub init: Option<SimExpr>,
}

/// Clocking block input or output skew specification (IEEE 1800-2023 §14.3 / §14.4).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ClockingSkew {
    /// `#1step` — Preponed-region sampling immediately prior to the clocking event (default input skew).
    Step1,
    /// `#0` — zero skew (default output skew, updates in NBA/Re-NBA region).
    Zero,
    /// Explicit positive tick delay `#N`.
    Ticks(u64),
}

/// One signal declaration inside a [`ClockingDecl`] (`input`/`output`/`inout`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClockingSignal {
    /// Clocking signal name (`cb.<name>`).
    pub name: String,
    /// Underlying design signal sampled and/or driven by this clocking signal.
    pub target: SignalId,
    /// `true` for `input` or `inout` clocking signals.
    pub is_input: bool,
    /// `true` for `output` or `inout` clocking signals.
    pub is_output: bool,
    /// Effective input skew.
    pub input_skew: ClockingSkew,
    /// Effective output skew.
    pub output_skew: ClockingSkew,
}

/// Elaborated SystemVerilog `clocking ... endclocking` block (IEEE 1800-2023 Clause 14).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClockingDecl {
    /// Arena index in [`SimDesign::clockings`].
    pub id: ClockingId,
    /// Clocking block name (`"cb"`).
    pub name: String,
    /// Full hierarchical path (`"top.bus_if.cb"`).
    pub full_path: String,
    /// Owning module or interface scope.
    pub scope: ScopeId,
    /// Clocking event sensitivity list (`@(posedge clk)`).
    pub event: Vec<SensitivityItem>,
    /// Default input skew (`ClockingSkew::Step1` per IEEE 1800-2023 §14.3).
    pub default_input_skew: ClockingSkew,
    /// Default output skew (`ClockingSkew::Zero` per IEEE 1800-2023 §14.3).
    pub default_output_skew: ClockingSkew,
    /// Clocking signals keyed by clocking member name.
    pub signals: BTreeMap<String, ClockingSignal>,
}

/// Elaborated interface instance metadata supporting `modport`s and `virtual interface` dispatch.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InterfaceInfo {
    /// Scope ID of this interface instance in [`SimDesign::scopes`].
    pub scope: ScopeId,
    /// Interface definition name.
    pub def_name: String,
    /// Member packed signals (`member_name -> SignalId`).
    pub signals: BTreeMap<String, SignalId>,
    /// Member unpacked arrays (`member_name -> ArrayId`).
    pub arrays: BTreeMap<String, ArrayId>,
    /// Member HVL variables (`member_name -> HvlVarId`).
    pub hvl_vars: BTreeMap<String, HvlVarId>,
    /// Member functions/tasks (`member_name -> SubroutineId`).
    pub subroutines: BTreeMap<String, SubroutineId>,
    /// Member clocking blocks (`cb_name -> ClockingId`).
    pub clockings: BTreeMap<String, ClockingId>,
    /// Modport declarations (`modport_name -> Vec<(signal_name, ParamDir)>`).
    pub modports: BTreeMap<String, Vec<(String, ParamDir)>>,
}

/// One instance or static property declared on a [`ClassDecl`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClassFieldDecl {
    /// Property name.
    pub name: String,
    /// Declared HVL/packed type.
    pub ty: HvlType,
    /// Optional declaration initializer expression.
    pub init: Option<SimExpr>,
}

/// One method entry declared on a [`ClassDecl`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClassMethodEntry {
    /// Lowered subroutine ID in [`SimDesign::subroutines`].
    pub sub: SubroutineId,
    /// `true` when virtual (explicitly declared `virtual` or overriding a base `virtual` method).
    pub is_virtual: bool,
    /// `true` for `static` class methods.
    pub is_static: bool,
}

/// Elaborated SystemVerilog `class` declaration (IEEE 1800-2023 Clause 8, simulation-only subset).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClassDecl {
    /// Arena index in [`SimDesign::classes`].
    pub id: ClassId,
    /// Canonical class name (including specialization parameters when parameterized).
    pub name: String,
    /// Immediate base class (`extends`), if any.
    pub base: Option<ClassId>,
    /// `true` for `virtual class` (abstract base).
    pub is_virtual: bool,
    /// Flattened instance properties (base fields first, then derived fields).
    pub fields: Vec<ClassFieldDecl>,
    /// Lookup from property name to index in `fields` (derived shadows base).
    pub field_index: BTreeMap<String, u32>,
    /// Static properties declared directly on this class.
    pub static_fields: Vec<ClassFieldDecl>,
    /// Lookup from static property name to index in `static_fields`.
    pub static_field_index: BTreeMap<String, u32>,
    /// Constructor `new(...)` subroutine, if explicitly declared.
    pub constructor: Option<SubroutineId>,
    /// Methods declared directly in this class (keyed by method name).
    pub methods: BTreeMap<String, ClassMethodEntry>,
    /// Virtual dispatch table mapping virtual method names to this class's overriding [`SubroutineId`].
    pub vtable: BTreeMap<String, SubroutineId>,
}

/// Synchronization join policy for `fork ... join*` blocks (IEEE 1800-2023 §9.3.2).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ForkKind {
    /// `fork ... join` — parent resumes after ALL branches complete.
    Join,
    /// `fork ... join_any` — parent resumes after ANY ONE branch completes.
    JoinAny,
    /// `fork ... join_none` — parent continues immediately without waiting.
    JoinNone,
}

/// Built-in IEEE 1800-2023 method operations on `string`, queues, dynamic/associative arrays,
/// `semaphore`, and `mailbox`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum BuiltinMethodOp {
    // String methods (§6.16)
    /// `s.len()`
    StrLen,
    /// `s.toupper()`
    StrToUpper,
    /// `s.tolower()`
    StrToLower,
    /// `s.substr(i, j)`
    StrSubstr,
    /// `s.compare(t)`
    StrCompare,
    /// `s.icompare(t)`
    StrICompare,
    /// `s.itoa(n)`
    StrItoa,
    /// `s.hextoa(n)`
    StrHextoa,
    /// `s.bintoa(n)`
    StrBintoa,
    /// `s.octtoa(n)`
    StrOcttoa,
    /// `s.atoi()`
    StrAtoi,
    /// `s.atohex()`
    StrAtohex,
    /// `s.atobin()`
    StrAtobin,
    /// `s.atooct()`
    StrAtooct,
    /// `s.getc(i)`
    StrGetc,
    /// `s.putc(i, c)`
    StrPutc,
    // Queue / Dynamic / Associative array methods (§7.5, §7.9, §7.10)
    /// `c.size()` / `aa.num()`
    Size,
    /// `q.push_back(v)`
    PushBack,
    /// `q.push_front(v)`
    PushFront,
    /// `q.pop_back()`
    PopBack,
    /// `q.pop_front()`
    PopFront,
    /// `q.insert(i, v)`
    Insert,
    /// `c.delete()` / `q.delete(i)` / `aa.delete(k)`
    Delete,
    /// `aa.exists(k)`
    Exists,
    /// `aa.first(k)`
    First,
    /// `aa.last(k)`
    Last,
    /// `aa.next(k)`
    Next,
    /// `aa.prev(k)`
    Prev,
    // Semaphore methods (§15.3)
    /// `sem.put([n])`
    SemPut,
    /// `sem.get([n])` (blocking task)
    SemGet,
    /// `sem.try_get([n])`
    SemTryGet,
    // Mailbox methods (§15.4)
    /// `mbx.num()`
    MbxNum,
    /// `mbx.put(msg)` (blocking task when bounded & full)
    MbxPut,
    /// `mbx.try_put(msg)`
    MbxTryPut,
    /// `mbx.get(var)` (blocking task when empty)
    MbxGet,
    /// `mbx.try_get(var)`
    MbxTryGet,
    /// `mbx.peek(var)` (blocking task when empty)
    MbxPeek,
    /// `mbx.try_peek(var)`
    MbxTryPeek,
}

/// One event wait item inside [`Stmt::DynamicEventWait`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DynWaitItem {
    /// Static signal edge sensitivity (`@(posedge sig)`).
    Signal(SensitivityItem),
    /// Named `event` variable trigger wait (`@(e)`).
    NamedEvent(SimExpr),
    /// Static `clocking` block event (`@(cb)`).
    Clocking(ClockingId),
    /// Virtual interface clocking block event (`@(vif.cb)`).
    VifClocking {
        /// Virtual interface expression.
        vif: SimExpr,
        /// Clocking block name inside the interface.
        clocking: String,
    },
    /// Virtual interface signal edge event (`@(posedge vif.clk)`).
    VifSignal {
        /// Virtual interface expression.
        vif: SimExpr,
        /// Signal name inside the interface.
        member: String,
        /// Edge sensitivity qualifier.
        edge: EdgeKind,
    },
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
    /// Optional HVL type when this parameter is a `string`, class handle, `virtual interface`,
    /// `event`, `semaphore`, `mailbox`, queue, dynamic array, or associative array.
    pub hvl_ty: Option<HvlType>,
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
    /// Optional HVL return type for non-packed function return values.
    pub ret_hvl_ty: Option<HvlType>,
    /// Owning class when this subroutine is a class method.
    pub owner_class: Option<ClassId>,
    /// `true` when this subroutine is a class constructor (`function new(...)`).
    pub is_constructor: bool,
    /// Static local variable slots `(slot, width, signed, four_state)` retained across calls.
    pub static_locals: Vec<(LocalSlot, u32, bool, bool)>,
    /// Subroutine body statement.
    pub body: Stmt,
}

/// Dense identifier for an elaborated IEEE 1800-2023 §35 `import "DPI-C"` declaration.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct DpiImportId(pub u32);

/// Dense identifier for an elaborated IEEE 1800-2023 §35 `export "DPI-C"` declaration.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct DpiExportId(pub u32);

/// DPI-C import property qualifier (IEEE 1800-2023 §35.5.1).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum DpiSpecKind {
    /// Standard DPI-C import (no `pure` or `context` qualifier).
    Standard,
    /// `pure` DPI-C function (no side effects, no SV context access).
    Pure,
    /// `context` DPI-C function/task (may query `svGetScope` and invoke `export "DPI-C"` callbacks).
    Context,
}

/// IEEE 1800-2023 §35.5.6 DPI-C canonical argument/return type.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum DpiType {
    /// `void` return type.
    Void,
    /// 8-bit `byte` / `byte unsigned`.
    Byte {
        /// `true` for signed `byte`, `false` for `byte unsigned`.
        signed: bool,
    },
    /// 16-bit `shortint` / `shortint unsigned`.
    ShortInt {
        /// `true` for signed `shortint`, `false` for `shortint unsigned`.
        signed: bool,
    },
    /// 32-bit `int` / `int unsigned`.
    Int {
        /// `true` for signed `int`, `false` for `int unsigned`.
        signed: bool,
    },
    /// 64-bit `longint` / `longint unsigned`.
    LongInt {
        /// `true` for signed `longint`, `false` for `longint unsigned`.
        signed: bool,
    },
    /// 64-bit IEEE 754 `real` (`double`).
    Real,
    /// 32-bit IEEE 754 `shortreal` (`float`).
    ShortReal,
    /// Null-terminated C string (`const char*`).
    String,
    /// Opaque C pointer (`void*`).
    Chandle,
    /// Scalar 2-state `bit` (`svBit`).
    BitScalar,
    /// Scalar 4-state `logic` / `reg` (`svLogic`).
    LogicScalar,
    /// Packed 2-state bit vector `bit [N:0]` (`svBitVecVal*`).
    BitVec {
        /// Packed bit width (`>= 1`).
        width: u32,
        /// Two's-complement signedness.
        signed: bool,
    },
    /// Packed 4-state logic vector `logic [N:0]` (`svLogicVecVal*`).
    LogicVec {
        /// Packed bit width (`>= 1`).
        width: u32,
        /// Two's-complement signedness.
        signed: bool,
    },
}

impl DpiType {
    /// Converts this DPI-C type into the corresponding [`HvlType`] for SV expression lowering.
    #[must_use]
    pub const fn to_hvl_type(&self) -> HvlType {
        match *self {
            Self::Void => HvlType::Void,
            Self::Byte { signed } => HvlType::Packed {
                width: 8,
                signed,
                four_state: false,
            },
            Self::ShortInt { signed } => HvlType::Packed {
                width: 16,
                signed,
                four_state: false,
            },
            Self::Int { signed } => HvlType::Packed {
                width: 32,
                signed,
                four_state: false,
            },
            Self::LongInt { signed } => HvlType::Packed {
                width: 64,
                signed,
                four_state: false,
            },
            Self::Real | Self::ShortReal => HvlType::Real,
            Self::String => HvlType::String,
            Self::Chandle => HvlType::Chandle,
            Self::BitScalar => HvlType::Packed {
                width: 1,
                signed: false,
                four_state: false,
            },
            Self::LogicScalar => HvlType::Packed {
                width: 1,
                signed: false,
                four_state: true,
            },
            Self::BitVec { width, signed } => HvlType::Packed {
                width,
                signed,
                four_state: false,
            },
            Self::LogicVec { width, signed } => HvlType::Packed {
                width,
                signed,
                four_state: true,
            },
        }
    }
}

/// One formal parameter of a DPI-C imported or exported subroutine.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DpiParam {
    /// Formal parameter name.
    pub name: String,
    /// Parameter direction (`input`, `output`, `inout`).
    pub dir: ParamDir,
    /// Canonical DPI-C argument type.
    pub ty: DpiType,
}

/// Elaborated `import "DPI-C"` declaration (IEEE 1800-2023 §35.5).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DpiImportDecl {
    /// Arena index in [`SimDesign::dpi_imports`].
    pub id: DpiImportId,
    /// SystemVerilog identifier used at call sites.
    pub sv_name: String,
    /// C symbol name resolved in loaded shared libraries (defaults to `sv_name`).
    pub c_name: String,
    /// Enclosing elaborated scope (`None` for `$unit` or package-level imports).
    pub scope: Option<ScopeId>,
    /// Full hierarchical scope or package name (`"top"`, `"top.u_dut"`, `"pkg"`, or `"$unit"`).
    pub scope_path: String,
    /// `pure`, `context`, or standard qualifier.
    pub kind: DpiSpecKind,
    /// `true` for `task`, `false` for `function`.
    pub is_task: bool,
    /// Ordered formal parameters.
    pub params: Vec<DpiParam>,
    /// Return type (`DpiType::Void` for `void` functions and tasks).
    pub ret_ty: DpiType,
}

/// Elaborated `export "DPI-C"` declaration (IEEE 1800-2023 §35.7).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DpiExportDecl {
    /// Arena index in [`SimDesign::dpi_exports`].
    pub id: DpiExportId,
    /// SystemVerilog subroutine name.
    pub sv_name: String,
    /// Exported C symbol name (defaults to `sv_name`).
    pub c_name: String,
    /// Enclosing elaborated scope (`None` for `$unit` or package-level exports).
    pub scope: Option<ScopeId>,
    /// Full hierarchical scope or package name (`"top"`, `"top.u_dut"`, etc.).
    pub scope_path: String,
    /// `true` for `task`, `false` for `function`.
    pub is_task: bool,
    /// Lowered SystemVerilog subroutine executed when C invokes this export.
    pub sub: SubroutineId,
    /// Ordered formal parameters matching `sub`.
    pub params: Vec<DpiParam>,
    /// Return type matching `sub`.
    pub ret_ty: DpiType,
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
    /// Value-returning `import "DPI-C" function` call expression (IEEE 1800-2023 §35.5).
    DpiCall {
        /// Target DPI-C import declaration ID.
        import: DpiImportId,
        /// Calling instance scope for `context` DPI calls (`svGetScope`).
        call_scope: Option<ScopeId>,
        /// Ordered actual arguments matching [`DpiImportDecl::params`].
        args: Vec<CallArg>,
    },
    /// IEEE 754 `real` literal stored as raw `f64::to_bits()`.
    RealConst(u64),
    /// Fixed-size unpacked array element read `mem[idx0][idx1]...`.
    ArrayRead {
        /// Target array ID.
        array: ArrayId,
        /// Index expressions from outermost to innermost dimension.
        indices: Vec<SimExpr>,
    },
    /// Dynamic `string` literal in HVL context.
    StrLit(String),
    /// `null` literal for class handles, virtual interfaces, and events.
    Null,
    /// `this` handle inside a non-static class method.
    This,
    /// Constant elaborated interface instance reference (for `virtual interface` binding).
    VifConst(ScopeId),
    /// Read of a module/interface/package-level HVL variable.
    HvlVar(HvlVarId),
    /// Read of a clocking block sampled input (`cb.sig`).
    ClockingRead {
        /// Target clocking block.
        clocking: ClockingId,
        /// Clocking signal name.
        signal: String,
    },
    /// Dynamic read of a `virtual interface` member (`vif.sig` or `vif.hvl_var`).
    VifMemberRead {
        /// Virtual interface expression.
        vif: Box<SimExpr>,
        /// Member name inside the interface.
        member: String,
    },
    /// Dynamic read of a `virtual interface` clocking signal (`vif.cb.sig`).
    VifClockingRead {
        /// Virtual interface expression.
        vif: Box<SimExpr>,
        /// Clocking block name inside the interface.
        clocking: String,
        /// Clocking signal name.
        signal: String,
    },
    /// Class instance field read (`obj.field`, `this.field`, or `super.field`).
    FieldRead {
        /// Object handle expression.
        obj: Box<SimExpr>,
        /// Static class containing the field.
        class_id: ClassId,
        /// Flattened field index in [`ClassDecl::fields`].
        field_idx: u32,
    },
    /// Static class property read (`C::prop` or `obj.static_prop`).
    StaticFieldRead {
        /// Declaring class ID.
        class_id: ClassId,
        /// Index into [`ClassDecl::static_fields`].
        field_idx: u32,
    },
    /// Value-returning class method call (supports `virtual` dispatch, `this`, `super`, `static`).
    MethodCall {
        /// Receiver object handle (`None` for `static` class methods).
        obj: Option<Box<SimExpr>>,
        /// Static receiver class ID.
        static_class: ClassId,
        /// Method name.
        method: String,
        /// `true` for `super.method(...)` static base dispatch.
        is_super: bool,
        /// Ordered actual arguments.
        args: Vec<CallArg>,
    },
    /// Value-returning interface function call via `virtual interface` (`vif.fn(args)`).
    VifMethodCall {
        /// Virtual interface expression.
        vif: Box<SimExpr>,
        /// Function name inside the interface.
        method: String,
        /// Ordered actual arguments.
        args: Vec<CallArg>,
    },
    /// Heap allocation and constructor invocation `new(...)` for a class.
    NewObject {
        /// Concrete class to instantiate.
        class_id: ClassId,
        /// Constructor arguments.
        args: Vec<CallArg>,
    },
    /// Shallow object copy `new src` (IEEE 1800-2023 §8.12).
    ShallowCopy(Box<SimExpr>),
    /// Dynamic array allocation `new[size]` or `new[size](init_from)` (IEEE 1800-2023 §7.5.1).
    NewDynArray {
        /// Requested element count expression.
        size: Box<SimExpr>,
        /// Optional source array to copy existing elements from.
        init_from: Option<Box<SimExpr>>,
        /// Element type for default-filling newly grown slots.
        elem_ty: HvlType,
    },
    /// Semaphore constructor `new([keyCount])` (IEEE 1800-2023 §15.3.1).
    NewSemaphore(Option<Box<SimExpr>>),
    /// Mailbox constructor `new([bound])` (IEEE 1800-2023 §15.4.1).
    NewMailbox(Option<Box<SimExpr>>),
    /// Queue or dynamic array assignment-pattern literal `'{e0, e1, ...}`.
    SeqLit {
        /// Element expressions in order.
        elems: Vec<SimExpr>,
        /// Element type for coercion.
        elem_ty: HvlType,
    },
    /// Queue concatenation `{q, elem}` / `{elem, q}` / `{q1, q2}`.
    QueueConcat {
        /// Concatenated parts (each either a queue or a single element).
        parts: Vec<SimExpr>,
        /// Queue element type.
        elem_ty: HvlType,
    },
    /// Dynamic container or string element read `q[i]`, `arr[i]`, `aa[k]`, `s[i]`.
    IndexRead {
        /// Container or string expression.
        target: Box<SimExpr>,
        /// Index or key expression.
        index: Box<SimExpr>,
        /// Element type (determines OOB / missing-key default value).
        elem_ty: HvlType,
        /// `true` when indexing a `string`-keyed associative array.
        key_is_string: bool,
    },
    /// Queue slice `q[lo:hi]` returning a sub-queue (IEEE 1800-2023 §7.10.1).
    SliceRead {
        /// Queue expression.
        target: Box<SimExpr>,
        /// Inclusive lower bound expression (may contain [`SimExpr::QueueEnd`]).
        lo: Box<SimExpr>,
        /// Inclusive upper bound expression (may contain [`SimExpr::QueueEnd`]).
        hi: Box<SimExpr>,
    },
    /// `$` last-element index inside a queue index or slice expression.
    QueueEnd,
    /// `e.triggered` level-sensitive event query (IEEE 1800-2023 §15.5.3).
    EventTriggered(Box<SimExpr>),
    /// Value-returning built-in HVL method (`s.len()`, `q.pop_front()`, `aa.first(k)`, `sem.try_get()`, ...).
    BuiltinCall {
        /// Receiver value expression.
        receiver: Box<SimExpr>,
        /// Optional mutable receiver target (for mutating methods like `pop_front`/`pop_back`).
        receiver_lhs: Option<Box<LhsTarget>>,
        /// Built-in method operation.
        op: BuiltinMethodOp,
        /// Ordered actual arguments.
        args: Vec<CallArg>,
    },
    /// `$sformatf(fmt, args...)` returning a dynamic `string`.
    Sformatf(Vec<FormatArg>),
    /// Function form of `$cast(dest, src)` returning `1` on success, `0` on failure (IEEE 1800-2023 §6.24.2).
    Cast {
        /// Destination LHS updated on successful cast.
        dest: Box<LhsTarget>,
        /// Static destination type.
        dest_ty: HvlType,
        /// Source expression.
        src: Box<SimExpr>,
    },
    /// String concatenation `{s1, s2, ...}` (IEEE 1800-2023 §6.16).
    StringConcat(Vec<SimExpr>),
    /// String replication `{count{expr}}` (IEEE 1800-2023 §6.16).
    StringReplicate {
        /// Repetition count expression.
        count: Box<SimExpr>,
        /// Repeated string expression.
        expr: Box<SimExpr>,
    },
    /// Dynamic HVL comparison (`==`, `!=`, `<`, `<=`, `>`, `>=`) on strings, handles, vifs, or events.
    HvlCmp {
        /// Comparison operator.
        op: SimBinaryOp,
        /// Left operand.
        lhs: Box<SimExpr>,
        /// Right operand.
        rhs: Box<SimExpr>,
    },
}

impl SimExpr {
    /// Appends every [`SignalId`] read by `self` into `out`.
    #[allow(clippy::match_same_arms)]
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
            Self::Call { args, .. }
            | Self::DpiCall { args, .. }
            | Self::MethodCall { args, .. }
            | Self::VifMethodCall { args, .. }
            | Self::NewObject { args, .. } => {
                if let Self::MethodCall { obj: Some(o), .. } = self {
                    o.collect_reads(out);
                }
                if let Self::VifMethodCall { vif, .. } = self {
                    vif.collect_reads(out);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_reads(out);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_reads(out);
                    }
                }
            }
            Self::StrLit(_)
            | Self::RealConst(_)
            | Self::Null
            | Self::This
            | Self::VifConst(_)
            | Self::HvlVar(_)
            | Self::ClockingRead { .. }
            | Self::StaticFieldRead { .. }
            | Self::QueueEnd => {}
            Self::VifMemberRead { vif: e, .. }
            | Self::VifClockingRead { vif: e, .. }
            | Self::FieldRead { obj: e, .. }
            | Self::ShallowCopy(e)
            | Self::EventTriggered(e) => e.collect_reads(out),
            Self::NewSemaphore(opt) | Self::NewMailbox(opt) => {
                if let Some(e) = opt {
                    e.collect_reads(out);
                }
            }
            Self::NewDynArray {
                size, init_from, ..
            } => {
                size.collect_reads(out);
                if let Some(f) = init_from {
                    f.collect_reads(out);
                }
            }
            Self::SeqLit { elems: parts, .. }
            | Self::QueueConcat { parts, .. }
            | Self::StringConcat(parts) => {
                for p in parts {
                    p.collect_reads(out);
                }
            }
            Self::IndexRead { target, index, .. }
            | Self::StringReplicate {
                count: target,
                expr: index,
            }
            | Self::HvlCmp {
                lhs: target,
                rhs: index,
                ..
            } => {
                target.collect_reads(out);
                index.collect_reads(out);
            }
            Self::SliceRead { target, lo, hi } => {
                target.collect_reads(out);
                lo.collect_reads(out);
                hi.collect_reads(out);
            }
            Self::BuiltinCall {
                receiver,
                receiver_lhs,
                args,
                ..
            } => {
                receiver.collect_reads(out);
                if let Some(lhs) = receiver_lhs {
                    lhs.collect_reads(out);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_reads(out);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_reads(out);
                    }
                }
            }
            Self::Sformatf(args) => {
                for a in args {
                    if let FormatArg::Expr(e) = a {
                        e.collect_reads(out);
                    }
                }
            }
            Self::Cast { dest, src, .. } => {
                dest.collect_reads(out);
                src.collect_reads(out);
            }
        }
    }

    /// Returns `true` if `self` contains any dynamic HVL expression node.
    #[must_use]
    pub fn has_hvl(&self) -> bool {
        match self {
            Self::Const(_) | Self::Signal(_) | Self::Local(_) | Self::SysTime => false,
            Self::Unary { arg, .. }
            | Self::Replicate { expr: arg, .. }
            | Self::Slice { base: arg, .. }
            | Self::Resize { arg, .. }
            | Self::CastSign { arg, .. }
            | Self::CastFourState { arg, .. } => arg.has_hvl(),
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
            } => lhs.has_hvl() || rhs.has_hvl(),
            Self::Cond {
                cond,
                then_val,
                else_val,
                ..
            } => cond.has_hvl() || then_val.has_hvl() || else_val.has_hvl(),
            Self::Concat(parts) | Self::ArrayRead { indices: parts, .. } => {
                parts.iter().any(Self::has_hvl)
            }
            Self::Call { args, .. } => args.iter().any(|a| {
                a.expr.as_ref().is_some_and(Self::has_hvl)
                    || a.target.as_ref().is_some_and(LhsTarget::has_hvl)
            }),
            Self::StrLit(_)
            | Self::RealConst(_)
            | Self::DpiCall { .. }
            | Self::Null
            | Self::This
            | Self::VifConst(_)
            | Self::HvlVar(_)
            | Self::ClockingRead { .. }
            | Self::VifMemberRead { .. }
            | Self::VifClockingRead { .. }
            | Self::FieldRead { .. }
            | Self::StaticFieldRead { .. }
            | Self::MethodCall { .. }
            | Self::VifMethodCall { .. }
            | Self::NewObject { .. }
            | Self::ShallowCopy(_)
            | Self::NewDynArray { .. }
            | Self::NewSemaphore(_)
            | Self::NewMailbox(_)
            | Self::SeqLit { .. }
            | Self::QueueConcat { .. }
            | Self::IndexRead { .. }
            | Self::SliceRead { .. }
            | Self::QueueEnd
            | Self::EventTriggered(_)
            | Self::BuiltinCall { .. }
            | Self::Sformatf(_)
            | Self::Cast { .. }
            | Self::StringConcat(_)
            | Self::StringReplicate { .. }
            | Self::HvlCmp { .. } => true,
        }
    }

    /// Appends every [`ArrayId`] read by `self` into `out`.
    #[allow(clippy::match_same_arms)]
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
            Self::Call { args, .. }
            | Self::DpiCall { args, .. }
            | Self::MethodCall { args, .. }
            | Self::VifMethodCall { args, .. }
            | Self::NewObject { args, .. } => {
                if let Self::MethodCall { obj: Some(o), .. } = self {
                    o.collect_array_reads(out);
                }
                if let Self::VifMethodCall { vif, .. } = self {
                    vif.collect_array_reads(out);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_array_reads(out);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_array_reads(out);
                    }
                }
            }
            Self::StrLit(_)
            | Self::RealConst(_)
            | Self::Null
            | Self::This
            | Self::VifConst(_)
            | Self::HvlVar(_)
            | Self::ClockingRead { .. }
            | Self::StaticFieldRead { .. }
            | Self::QueueEnd => {}
            Self::VifMemberRead { vif: e, .. }
            | Self::VifClockingRead { vif: e, .. }
            | Self::FieldRead { obj: e, .. }
            | Self::ShallowCopy(e)
            | Self::EventTriggered(e) => e.collect_array_reads(out),
            Self::NewSemaphore(opt) | Self::NewMailbox(opt) => {
                if let Some(e) = opt {
                    e.collect_array_reads(out);
                }
            }
            Self::NewDynArray {
                size, init_from, ..
            } => {
                size.collect_array_reads(out);
                if let Some(f) = init_from {
                    f.collect_array_reads(out);
                }
            }
            Self::SeqLit { elems: parts, .. }
            | Self::QueueConcat { parts, .. }
            | Self::StringConcat(parts) => {
                for p in parts {
                    p.collect_array_reads(out);
                }
            }
            Self::IndexRead { target, index, .. }
            | Self::StringReplicate {
                count: target,
                expr: index,
            }
            | Self::HvlCmp {
                lhs: target,
                rhs: index,
                ..
            } => {
                target.collect_array_reads(out);
                index.collect_array_reads(out);
            }
            Self::SliceRead { target, lo, hi } => {
                target.collect_array_reads(out);
                lo.collect_array_reads(out);
                hi.collect_array_reads(out);
            }
            Self::BuiltinCall {
                receiver,
                receiver_lhs,
                args,
                ..
            } => {
                receiver.collect_array_reads(out);
                if let Some(lhs) = receiver_lhs {
                    lhs.collect_array_reads(out);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        e.collect_array_reads(out);
                    }
                    if let Some(t) = &arg.target {
                        t.collect_array_reads(out);
                    }
                }
            }
            Self::Sformatf(args) => {
                for a in args {
                    if let FormatArg::Expr(e) = a {
                        e.collect_array_reads(out);
                    }
                }
            }
            Self::Cast { dest, src, .. } => {
                dest.collect_array_reads(out);
                src.collect_array_reads(out);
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
            Self::StrLit(s) => format!("\"{s}\""),
            Self::Null => "null".to_string(),
            Self::This => "this".to_string(),
            Self::VifConst(sc) => design
                .and_then(|d| d.scope(*sc))
                .map_or_else(|| format!("vif#{}", sc.0), |s| s.name.clone()),
            Self::HvlVar(id) => design
                .and_then(|d| d.hvl_var(*id))
                .map_or_else(|| format!("hvl#{}", id.0), |v| v.name.clone()),
            Self::ClockingRead { clocking, signal } => {
                design.and_then(|d| d.clocking(*clocking)).map_or_else(
                    || format!("cb#{}.{signal}", clocking.0),
                    |c| format!("{}.{signal}", c.name),
                )
            }
            Self::VifMemberRead { vif, member } => {
                format!("{}.{member}", vif.format_compact_inner(design))
            }
            Self::VifClockingRead {
                vif,
                clocking,
                signal,
            } => format!("{}.{clocking}.{signal}", vif.format_compact_inner(design)),
            Self::FieldRead { obj, field_idx, .. } => {
                format!("{}.field#{field_idx}", obj.format_compact_inner(design))
            }
            Self::StaticFieldRead {
                class_id,
                field_idx,
            } => format!("class#{}::static#{field_idx}", class_id.0),
            Self::MethodCall { obj, method, .. } => match obj {
                Some(o) => format!("{}.{method}(...)", o.format_compact_inner(design)),
                None => format!("{method}(...)"),
            },
            Self::VifMethodCall { vif, method, .. } => {
                format!("{}.{method}(...)", vif.format_compact_inner(design))
            }
            Self::NewObject { class_id, .. } => {
                design.and_then(|d| d.class(*class_id)).map_or_else(
                    || format!("new class#{}", class_id.0),
                    |c| format!("new {}", c.name),
                )
            }
            Self::ShallowCopy(src) => format!("new {}", src.format_compact_inner(design)),
            Self::NewDynArray { size, .. } => {
                format!("new[{}]", size.format_compact_inner(design))
            }
            Self::NewSemaphore(_) => "new semaphore".to_string(),
            Self::NewMailbox(_) => "new mailbox".to_string(),
            Self::SeqLit { elems, .. } => format!("'{{{} items}}", elems.len()),
            Self::QueueConcat { parts, .. } => format!("{{{} queue parts}}", parts.len()),
            Self::IndexRead { target, index, .. } => format!(
                "{}[{}]",
                target.format_compact_inner(design),
                index.format_compact_inner(design)
            ),
            Self::SliceRead { target, lo, hi } => format!(
                "{}[{}:{}]",
                target.format_compact_inner(design),
                lo.format_compact_inner(design),
                hi.format_compact_inner(design)
            ),
            Self::QueueEnd => "$".to_string(),
            Self::EventTriggered(e) => format!("{}.triggered", e.format_compact_inner(design)),
            Self::BuiltinCall { receiver, op, .. } => {
                format!("{}.{op:?}(...)", receiver.format_compact_inner(design))
            }
            Self::Sformatf(_) => "$sformatf(...)".to_string(),
            Self::Cast { .. } => "$cast(...)".to_string(),
            Self::StringConcat(parts) => format!("{{{} str parts}}", parts.len()),
            Self::StringReplicate { count, expr } => format!(
                "{{{}{{{}}}}}",
                count.format_compact_inner(design),
                expr.format_compact_inner(design)
            ),
            Self::HvlCmp { lhs, rhs, .. } => format!(
                "{} cmp {}",
                lhs.format_compact_inner(design),
                rhs.format_compact_inner(design)
            ),
            Self::DpiCall { import, .. } => {
                let nm = design
                    .and_then(|d| d.dpi_import(*import))
                    .map_or("dpi", |d| d.sv_name.as_str());
                format!("{nm}(...)")
            }
            Self::RealConst(bits) => format!("{}", f64::from_bits(*bits)),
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
    /// Whole module/interface/package-level HVL variable.
    HvlVar(HvlVarId),
    /// Whole HVL local variable (or fork-captured shared cell local).
    HvlLocal(LocalSlot),
    /// Clocking block output drive (`cb.sig <= expr`).
    ClockingDrive {
        /// Target clocking block.
        clocking: ClockingId,
        /// Clocking output signal name.
        signal: String,
    },
    /// Virtual interface member target (`vif.sig`, `vif.sig[lo+:w]`, or `vif.hvl_var`).
    VifMember {
        /// Virtual interface expression.
        vif: Box<SimExpr>,
        /// Member name inside the interface.
        member: String,
        /// Optional packed bit-slice `(lo, width)`.
        slice: Option<(u32, u32)>,
    },
    /// Virtual interface clocking drive (`vif.cb.sig <= expr`).
    VifClockingDrive {
        /// Virtual interface expression.
        vif: Box<SimExpr>,
        /// Clocking block name inside the interface.
        clocking: String,
        /// Clocking output signal name.
        signal: String,
    },
    /// Class instance property target (`obj.field`, `this.field`, `super.field`).
    Field {
        /// Object handle expression.
        obj: Box<SimExpr>,
        /// Static class containing the field.
        class_id: ClassId,
        /// Flattened field index in [`ClassDecl::fields`].
        field_idx: u32,
        /// Optional packed bit-slice `(lo, width)`.
        slice: Option<(u32, u32)>,
    },
    /// Static class property target (`C::prop` or `obj.static_prop`).
    StaticField {
        /// Declaring class ID.
        class_id: ClassId,
        /// Index into [`ClassDecl::static_fields`].
        field_idx: u32,
        /// Optional packed bit-slice `(lo, width)`.
        slice: Option<(u32, u32)>,
    },
    /// Dynamic container element target (`q[i]`, `arr[i]`, `aa[k]`).
    ContainerElem {
        /// Enclosing container LHS.
        container: Box<LhsTarget>,
        /// Index or key expression.
        index: Box<SimExpr>,
        /// Element type for coercion.
        elem_ty: HvlType,
        /// `true` when indexing a `string`-keyed associative array.
        key_is_string: bool,
    },
}

impl LhsTarget {
    /// Returns `true` if `self` references any dynamic HVL target or expression.
    #[must_use]
    pub fn has_hvl(&self) -> bool {
        match self {
            Self::Signal(_)
            | Self::SignalSlice { .. }
            | Self::Local(_)
            | Self::LocalSlice { .. } => false,
            Self::ArrayElem { indices, .. } => indices.iter().any(SimExpr::has_hvl),
            Self::Concat(parts) => parts.iter().any(Self::has_hvl),
            Self::HvlVar(_)
            | Self::HvlLocal(_)
            | Self::ClockingDrive { .. }
            | Self::VifMember { .. }
            | Self::VifClockingDrive { .. }
            | Self::Field { .. }
            | Self::StaticField { .. }
            | Self::ContainerElem { .. } => true,
        }
    }

    /// Appends every [`SignalId`] read by index subexpressions inside `self` into `out`.
    pub fn collect_reads(&self, out: &mut Vec<SignalId>) {
        match self {
            Self::Signal(_)
            | Self::SignalSlice { .. }
            | Self::Local(_)
            | Self::LocalSlice { .. }
            | Self::HvlVar(_)
            | Self::HvlLocal(_)
            | Self::ClockingDrive { .. }
            | Self::StaticField { .. } => {}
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
            Self::VifMember { vif: e, .. }
            | Self::VifClockingDrive { vif: e, .. }
            | Self::Field { obj: e, .. } => e.collect_reads(out),
            Self::ContainerElem {
                container, index, ..
            } => {
                container.collect_reads(out);
                index.collect_reads(out);
            }
        }
    }

    /// Appends every [`SignalId`] written by `self` into `out`.
    pub fn collect_writes(&self, out: &mut Vec<SignalId>) {
        match self {
            Self::Signal(id) | Self::SignalSlice { sig: id, .. } => out.push(*id),
            Self::Local(_)
            | Self::LocalSlice { .. }
            | Self::ArrayElem { .. }
            | Self::HvlVar(_)
            | Self::HvlLocal(_)
            | Self::ClockingDrive { .. }
            | Self::VifMember { .. }
            | Self::VifClockingDrive { .. }
            | Self::Field { .. }
            | Self::StaticField { .. }
            | Self::ContainerElem { .. } => {}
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
            | Self::LocalSlice { .. }
            | Self::HvlVar(_)
            | Self::HvlLocal(_)
            | Self::ClockingDrive { .. }
            | Self::StaticField { .. } => {}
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
            Self::VifMember { vif: e, .. }
            | Self::VifClockingDrive { vif: e, .. }
            | Self::Field { obj: e, .. } => e.collect_array_reads(out),
            Self::ContainerElem {
                container, index, ..
            } => {
                container.collect_array_reads(out);
                index.collect_array_reads(out);
            }
        }
    }

    /// Appends every [`ArrayId`] written by `self` into `out`.
    pub fn collect_array_writes(&self, out: &mut Vec<ArrayId>) {
        match self {
            Self::Signal(_)
            | Self::SignalSlice { .. }
            | Self::Local(_)
            | Self::LocalSlice { .. }
            | Self::HvlVar(_)
            | Self::HvlLocal(_)
            | Self::ClockingDrive { .. }
            | Self::VifMember { .. }
            | Self::VifClockingDrive { .. }
            | Self::Field { .. }
            | Self::StaticField { .. }
            | Self::ContainerElem { .. } => {}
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
    /// Procedural `import "DPI-C"` call statement (IEEE 1800-2023 §35.5).
    DpiCall {
        /// Target DPI-C import declaration ID.
        import: DpiImportId,
        /// Calling instance scope for `context` DPI calls (`svGetScope`).
        call_scope: Option<ScopeId>,
        /// Ordered actual arguments matching [`DpiImportDecl::params`].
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
    /// Procedural HVL or fork-captured local variable declaration.
    HvlLocalDecl {
        /// Local variable slot.
        slot: LocalSlot,
        /// Declared HVL/packed type.
        ty: HvlType,
        /// Optional initializer expression.
        init: Option<SimExpr>,
        /// `true` to allocate a fresh heap cell on each declaration (for `fork` lexical capture).
        shared_cell: bool,
    },
    /// Parallel `fork ... join` / `join_any` / `join_none` block (IEEE 1800-2023 §9.3.2).
    Fork {
        /// Join synchronization policy.
        kind: ForkKind,
        /// Child branch statements spawned concurrently.
        branches: Vec<Stmt>,
    },
    /// `wait fork;` — suspend until all active child processes complete (IEEE 1800-2023 §9.6.1).
    WaitFork,
    /// `disable fork;` — terminate all active child and descendant processes (IEEE 1800-2023 §9.6.3).
    DisableFork,
    /// Level-sensitive `wait (cond) body` (IEEE 1800-2023 §9.4.3 / §15.5.3 `wait(e.triggered)`).
    WaitCond {
        /// Condition expression polled until truthy.
        cond: SimExpr,
        /// Guarded statement executed once `cond` is truthy.
        body: Box<Stmt>,
    },
    /// Event trigger `-> e;` (blocking) or `->> [#delay] e;` (non-blocking, IEEE 1800-2023 §15.5.1).
    EventTrigger {
        /// Named `event` expression.
        target: SimExpr,
        /// `true` for `->>` (NBA region), `false` for `->` (Active region).
        nonblocking: bool,
        /// Optional intra-trigger delay expression (`->> #d e;`).
        delay: Option<SimExpr>,
    },
    /// Dynamic event wait (`@(e)`, `@(cb)`, `@(vif.cb)`, `@(posedge vif.clk)`).
    DynamicEventWait {
        /// Ordered wait items (wakes when any item triggers).
        items: Vec<DynWaitItem>,
        /// Statement executed after waking.
        body: Box<Stmt>,
    },
    /// Procedural class `task` or `void function` call (supports `virtual`, `this`, `super`, `static`).
    MethodCall {
        /// Receiver object handle (`None` for `static` class methods).
        obj: Option<Box<SimExpr>>,
        /// Static receiver class ID.
        static_class: ClassId,
        /// Method name.
        method: String,
        /// `true` for `super.method(...)`.
        is_super: bool,
        /// Ordered actual arguments.
        args: Vec<CallArg>,
    },
    /// Procedural interface `task` or `void function` call via `virtual interface` (`vif.task(args)`).
    VifMethodCall {
        /// Virtual interface expression.
        vif: Box<SimExpr>,
        /// Subroutine name inside the interface.
        method: String,
        /// Ordered actual arguments.
        args: Vec<CallArg>,
    },
    /// Procedural built-in HVL method (`q.push_back`, `sem.get`, `mbx.put`, `mbx.get`, `s.itoa`, ...).
    BuiltinStmt {
        /// Receiver value expression.
        receiver: SimExpr,
        /// Optional mutable receiver LHS (for `q.push_back`, `q.delete`, `aa.delete`, `s.itoa`, ...).
        receiver_lhs: Option<LhsTarget>,
        /// Built-in operation.
        op: BuiltinMethodOp,
        /// Ordered actual arguments.
        args: Vec<CallArg>,
    },
    /// Task form of `$cast(dest, src);` (raises runtime error on failure, IEEE 1800-2023 §6.24.2).
    CastStmt {
        /// Destination LHS.
        dest: LhsTarget,
        /// Static destination type.
        dest_ty: HvlType,
        /// Source expression.
        src: SimExpr,
    },
    /// `$sformat(dest, fmt, args...)` writing a formatted `string` into `dest`.
    Sformat {
        /// Target string LHS.
        dest: LhsTarget,
        /// Ordered format and value arguments.
        args: Vec<FormatArg>,
    },
    /// `foreach (container[iter]) body` over queues, dynamic arrays, or associative arrays.
    Foreach {
        /// Container expression evaluated once on entry.
        container: SimExpr,
        /// `true` for associative arrays (yields sorted keys), `false` for 0..len integer indices.
        is_assoc: bool,
        /// Key bit width when `is_assoc` with integral keys.
        key_width: u32,
        /// Key signedness when `is_assoc` with integral keys.
        key_signed: bool,
        /// Loop index/key local variable slot.
        iter_slot: LocalSlot,
        /// `true` to allocate a fresh cell per iteration when the loop contains `fork`.
        shared_cell: bool,
        /// Loop body statement.
        body: Box<Stmt>,
    },
    /// `do body while (cond);` loop (IEEE 1800-2023 §12.7.5).
    DoWhile {
        /// Loop body executed at least once.
        body: Box<Stmt>,
        /// Continuation condition tested after each iteration.
        cond: SimExpr,
    },
    /// Loop `break;` (IEEE 1800-2023 §12.8).
    Break,
    /// Loop `continue;` (IEEE 1800-2023 §12.8).
    Continue,
    /// Clocking cycle delay `##cycles body` against a clocking block (IEEE 1800-2023 §14.11).
    CycleDelay {
        /// Target clocking block.
        clocking: ClockingId,
        /// Cycle count expression.
        cycles: SimExpr,
        /// Guarded statement executed after `cycles` clocking events.
        body: Box<Stmt>,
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
    #[allow(clippy::match_same_arms)]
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
            Self::WaitFork | Self::DisableFork | Self::Break | Self::Continue => {}
            Self::HvlLocalDecl { init, .. } => {
                if let Some(e) = init {
                    e.collect_reads(reads);
                }
            }
            Self::Fork { branches, .. } => {
                for b in branches {
                    b.collect_io(reads, writes);
                }
            }
            Self::WaitCond { cond, body } => {
                cond.collect_reads(reads);
                body.collect_io(reads, writes);
            }
            Self::EventTrigger { target, delay, .. } => {
                target.collect_reads(reads);
                if let Some(d) = delay {
                    d.collect_reads(reads);
                }
            }
            Self::DynamicEventWait { items, body } => {
                for it in items {
                    match it {
                        DynWaitItem::Signal(s) => reads.push(s.signal),
                        DynWaitItem::NamedEvent(e)
                        | DynWaitItem::VifClocking { vif: e, .. }
                        | DynWaitItem::VifSignal { vif: e, .. } => e.collect_reads(reads),
                        DynWaitItem::Clocking(_) => {}
                    }
                }
                body.collect_io(reads, writes);
            }
            Self::MethodCall { obj, args, .. } => {
                if let Some(o) = obj {
                    o.collect_reads(reads);
                }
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
            Self::DpiCall { args, .. } => {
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
            Self::VifMethodCall { vif, args, .. } => {
                vif.collect_reads(reads);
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
            Self::BuiltinStmt {
                receiver,
                receiver_lhs,
                args,
                ..
            } => {
                receiver.collect_reads(reads);
                if let Some(lhs) = receiver_lhs {
                    lhs.collect_writes(writes);
                    lhs.collect_reads(reads);
                }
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
            Self::CastStmt { dest, src, .. } => {
                dest.collect_writes(writes);
                dest.collect_reads(reads);
                src.collect_reads(reads);
            }
            Self::Sformat { dest, args } => {
                dest.collect_writes(writes);
                dest.collect_reads(reads);
                for a in args {
                    if let FormatArg::Expr(e) = a {
                        e.collect_reads(reads);
                    }
                }
            }
            Self::Foreach {
                container, body, ..
            } => {
                container.collect_reads(reads);
                body.collect_io(reads, writes);
            }
            Self::DoWhile { body, cond } => {
                body.collect_io(reads, writes);
                cond.collect_reads(reads);
            }
            Self::CycleDelay { cycles, body, .. } => {
                cycles.collect_reads(reads);
                body.collect_io(reads, writes);
            }
        }
    }

    /// Collects all statically referenced read and write [`ArrayId`]s inside `self`.
    #[allow(clippy::match_same_arms)]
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
            Self::WaitFork | Self::DisableFork | Self::Break | Self::Continue => {}
            Self::HvlLocalDecl { init, .. } => {
                if let Some(e) = init {
                    e.collect_array_reads(array_reads);
                }
            }
            Self::Fork { branches, .. } => {
                for b in branches {
                    b.collect_array_io(array_reads, array_writes);
                }
            }
            Self::WaitCond { cond, body } => {
                cond.collect_array_reads(array_reads);
                body.collect_array_io(array_reads, array_writes);
            }
            Self::EventTrigger { target, delay, .. } => {
                target.collect_array_reads(array_reads);
                if let Some(d) = delay {
                    d.collect_array_reads(array_reads);
                }
            }
            Self::DynamicEventWait { items, body } => {
                for it in items {
                    match it {
                        DynWaitItem::NamedEvent(e)
                        | DynWaitItem::VifClocking { vif: e, .. }
                        | DynWaitItem::VifSignal { vif: e, .. } => {
                            e.collect_array_reads(array_reads);
                        }
                        DynWaitItem::Signal(_) | DynWaitItem::Clocking(_) => {}
                    }
                }
                body.collect_array_io(array_reads, array_writes);
            }
            Self::MethodCall { obj, args, .. } => {
                if let Some(o) = obj {
                    o.collect_array_reads(array_reads);
                }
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
            Self::DpiCall { args, .. } => {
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
            Self::VifMethodCall { vif, args, .. } => {
                vif.collect_array_reads(array_reads);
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
            Self::BuiltinStmt {
                receiver,
                receiver_lhs,
                args,
                ..
            } => {
                receiver.collect_array_reads(array_reads);
                if let Some(lhs) = receiver_lhs {
                    lhs.collect_array_writes(array_writes);
                    lhs.collect_array_reads(array_reads);
                }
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
            Self::CastStmt { dest, src, .. } => {
                dest.collect_array_writes(array_writes);
                dest.collect_array_reads(array_reads);
                src.collect_array_reads(array_reads);
            }
            Self::Sformat { dest, args } => {
                dest.collect_array_writes(array_writes);
                dest.collect_array_reads(array_reads);
                for a in args {
                    if let FormatArg::Expr(e) = a {
                        e.collect_array_reads(array_reads);
                    }
                }
            }
            Self::Foreach {
                container, body, ..
            } => {
                container.collect_array_reads(array_reads);
                body.collect_array_io(array_reads, array_writes);
            }
            Self::DoWhile { body, cond } => {
                body.collect_array_io(array_reads, array_writes);
                cond.collect_array_reads(array_reads);
            }
            Self::CycleDelay { cycles, body, .. } => {
                cycles.collect_array_reads(array_reads);
                body.collect_array_io(array_reads, array_writes);
            }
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
            | Self::DpiCall { .. }
            | Self::ReadMem { .. }
            | Self::HvlLocalDecl { .. }
            | Self::Fork { .. }
            | Self::WaitFork
            | Self::DisableFork
            | Self::WaitCond { .. }
            | Self::EventTrigger { .. }
            | Self::DynamicEventWait { .. }
            | Self::MethodCall { .. }
            | Self::VifMethodCall { .. }
            | Self::BuiltinStmt { .. }
            | Self::CastStmt { .. }
            | Self::Sformat { .. }
            | Self::Foreach { .. }
            | Self::DoWhile { .. }
            | Self::Break
            | Self::Continue
            | Self::CycleDelay { .. } => true,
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
    /// Elaborated module/interface/package-level HVL variables (`string`, `event`, `class`, containers).
    pub hvl_vars: Vec<HvlVarDecl>,
    /// Elaborated `class` declarations (including parameterized specializations).
    pub classes: Vec<ClassDecl>,
    /// Elaborated `clocking` blocks (IEEE 1800-2023 Clause 14).
    pub clockings: Vec<ClockingDecl>,
    /// Elaborated interface instance metadata keyed by interface [`ScopeId`].
    pub interfaces: BTreeMap<ScopeId, InterfaceInfo>,
    /// Elaborated `function` and `task` subroutines.
    pub subroutines: Vec<SubroutineDecl>,
    /// Elaborated IEEE 1800-2023 §35 `import "DPI-C"` declarations.
    pub dpi_imports: Vec<DpiImportDecl>,
    /// Elaborated IEEE 1800-2023 §35 `export "DPI-C"` declarations.
    pub dpi_exports: Vec<DpiExportDecl>,
    /// Optional module port direction for signals declared as module ports (for VPI introspection).
    pub signal_port_dirs: BTreeMap<SignalId, ParamDir>,
    /// Optional packed vector range `(left, right)` per signal (e.g. `[7:0]` -> `(7, 0)`).
    pub signal_ranges: BTreeMap<SignalId, (i32, i32)>,
    /// Optional simulation `(time_unit, time_precision)` log10 seconds (defaults to `(-9, -9)` = `1ns/1ns`).
    pub timescale: Option<(i8, i8)>,
    /// Per-[`LocalSlot`] 4-state flag (`true` = 4-state `logic`/`reg`, `false` = 2-state `bit`/`int`).
    pub local_four_state: Vec<bool>,
    /// Elaborated processes and continuous assignments.
    pub processes: Vec<ProcessDecl>,
    /// Deterministic path lookup (`"top.u_dut.q"` -> [`SignalId`]).
    pub signal_by_path: BTreeMap<String, SignalId>,
    /// Deterministic path lookup (`"top.u_dut.mem"` -> [`ArrayId`]).
    pub array_by_path: BTreeMap<String, ArrayId>,
    /// Deterministic path lookup (`"top.mbx"` -> [`HvlVarId`]).
    pub hvl_var_by_path: BTreeMap<String, HvlVarId>,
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
    /// Looks up a DPI-C import declaration by [`DpiImportId`].
    #[must_use]
    pub fn dpi_import(&self, id: DpiImportId) -> Option<&DpiImportDecl> {
        self.dpi_imports.get(id.0 as usize)
    }

    /// Looks up a DPI-C export declaration by [`DpiExportId`].
    #[must_use]
    pub fn dpi_export(&self, id: DpiExportId) -> Option<&DpiExportDecl> {
        self.dpi_exports.get(id.0 as usize)
    }

    /// Looks up a DPI-C export declaration by C symbol name, preferring `scope` when supplied.
    #[must_use]
    pub fn dpi_export_by_c_name(
        &self,
        c_name: &str,
        scope: Option<ScopeId>,
    ) -> Option<&DpiExportDecl> {
        if let Some(sc) = scope {
            if let Some(found) = self
                .dpi_exports
                .iter()
                .find(|e| e.c_name == c_name && e.scope == Some(sc))
            {
                return Some(found);
            }
        }
        self.dpi_exports.iter().find(|e| e.c_name == c_name)
    }

    /// Looks up an elaborated scope by full hierarchical path (`"top.u_dut"`).
    #[must_use]
    pub fn scope_by_path(&self, path: &str) -> Option<ScopeId> {
        self.scopes
            .iter()
            .find(|sc| sc.full_path == path)
            .map(|sc| sc.id)
    }

    /// Returns the module port direction of `signal`, if it is a module port.
    #[must_use]
    pub fn signal_port_dir(&self, signal: SignalId) -> Option<ParamDir> {
        self.signal_port_dirs.get(&signal).copied()
    }

    /// Returns the packed `(left, right)` range of `signal`, defaulting to `(width - 1, 0)`.
    #[must_use]
    pub fn signal_range(&self, signal: SignalId) -> Option<(i32, i32)> {
        if let Some(&r) = self.signal_ranges.get(&signal) {
            return Some(r);
        }
        let decl = self.signal(signal)?;
        Some((decl.width.saturating_sub(1) as i32, 0))
    }

    /// Returns the simulation time unit in log10 seconds (defaults to `-9` for `1ns`).
    #[must_use]
    pub const fn time_unit(&self) -> i8 {
        match self.timescale {
            Some((u, _)) => u,
            None => -9,
        }
    }

    /// Returns the simulation time precision in log10 seconds (defaults to `-9` for `1ns`).
    #[must_use]
    pub const fn time_precision(&self) -> i8 {
        match self.timescale {
            Some((_, p)) => p,
            None => -9,
        }
    }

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

    /// Returns HVL variable declaration metadata for `id`.
    #[must_use]
    pub fn hvl_var(&self, id: HvlVarId) -> Option<&HvlVarDecl> {
        self.hvl_vars.get(id.0 as usize)
    }

    /// Looks up an HVL variable by its full hierarchical path (`"top.mbx"`).
    #[must_use]
    pub fn hvl_var_by_path(&self, path: &str) -> Option<HvlVarId> {
        self.hvl_var_by_path.get(path).copied()
    }

    /// Returns class declaration metadata for `id`.
    #[must_use]
    pub fn class(&self, id: ClassId) -> Option<&ClassDecl> {
        self.classes.get(id.0 as usize)
    }

    /// Returns `true` if `derived` is equal to `base` or inherits from `base` via `extends`.
    #[must_use]
    pub fn is_subclass_of(&self, derived: ClassId, base: ClassId) -> bool {
        let mut cur = Some(derived);
        let mut hops = 0usize;
        while let Some(cid) = cur {
            if cid == base {
                return true;
            }
            hops += 1;
            if hops > self.classes.len() {
                break;
            }
            cur = self.class(cid).and_then(|c| c.base);
        }
        false
    }

    /// Returns clocking block metadata for `id`.
    #[must_use]
    pub fn clocking(&self, id: ClockingId) -> Option<&ClockingDecl> {
        self.clockings.get(id.0 as usize)
    }

    /// Returns interface instance metadata for interface scope `scope`.
    #[must_use]
    pub fn interface_info(&self, scope: ScopeId) -> Option<&InterfaceInfo> {
        self.interfaces.get(&scope)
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

    #[allow(clippy::match_same_arms)]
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
            Stmt::WaitFork | Stmt::DisableFork | Stmt::Break | Stmt::Continue => {}
            Stmt::HvlLocalDecl { init, .. } => {
                if let Some(e) = init {
                    self.collect_io_expr_rec(e, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::Fork { branches, .. } => {
                for b in branches {
                    self.collect_io_stmt_rec(b, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::WaitCond { cond, body } => {
                self.collect_io_expr_rec(cond, reads, writes, array_reads, array_writes, visited);
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::EventTrigger { target, delay, .. } => {
                self.collect_io_expr_rec(target, reads, writes, array_reads, array_writes, visited);
                if let Some(d) = delay {
                    self.collect_io_expr_rec(d, reads, writes, array_reads, array_writes, visited);
                }
            }
            Stmt::DynamicEventWait { items, body } => {
                for it in items {
                    match it {
                        DynWaitItem::Signal(s) => reads.push(s.signal),
                        DynWaitItem::NamedEvent(e)
                        | DynWaitItem::VifClocking { vif: e, .. }
                        | DynWaitItem::VifSignal { vif: e, .. } => {
                            self.collect_io_expr_rec(
                                e,
                                reads,
                                writes,
                                array_reads,
                                array_writes,
                                visited,
                            );
                        }
                        DynWaitItem::Clocking(_) => {}
                    }
                }
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::MethodCall { obj, args, .. } => {
                if let Some(o) = obj {
                    self.collect_io_expr_rec(o, reads, writes, array_reads, array_writes, visited);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            Stmt::DpiCall { args, .. } => {
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            Stmt::VifMethodCall { vif, args, .. } => {
                self.collect_io_expr_rec(vif, reads, writes, array_reads, array_writes, visited);
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            Stmt::BuiltinStmt {
                receiver,
                receiver_lhs,
                args,
                ..
            } => {
                self.collect_io_expr_rec(
                    receiver,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
                if let Some(lhs) = receiver_lhs {
                    self.collect_io_lhs_rec(lhs, reads, writes, array_reads, array_writes, visited);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            Stmt::CastStmt { dest, src, .. } => {
                self.collect_io_lhs_rec(dest, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(src, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::Sformat { dest, args } => {
                self.collect_io_lhs_rec(dest, reads, writes, array_reads, array_writes, visited);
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
            Stmt::Foreach {
                container, body, ..
            } => {
                self.collect_io_expr_rec(
                    container,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::DoWhile { body, cond } => {
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(cond, reads, writes, array_reads, array_writes, visited);
            }
            Stmt::CycleDelay { cycles, body, .. } => {
                self.collect_io_expr_rec(cycles, reads, writes, array_reads, array_writes, visited);
                self.collect_io_stmt_rec(body, reads, writes, array_reads, array_writes, visited);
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

    #[allow(clippy::match_same_arms)]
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
            LhsTarget::HvlVar(_)
            | LhsTarget::HvlLocal(_)
            | LhsTarget::ClockingDrive { .. }
            | LhsTarget::StaticField { .. } => {}
            LhsTarget::VifMember { vif: e, .. }
            | LhsTarget::VifClockingDrive { vif: e, .. }
            | LhsTarget::Field { obj: e, .. } => {
                self.collect_io_expr_rec(e, reads, writes, array_reads, array_writes, visited);
            }
            LhsTarget::ContainerElem {
                container, index, ..
            } => {
                self.collect_io_lhs_rec(
                    container,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
                self.collect_io_expr_rec(index, reads, writes, array_reads, array_writes, visited);
            }
        }
    }

    #[allow(clippy::match_same_arms)]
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
            SimExpr::DpiCall { args, .. } => {
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            SimExpr::StrLit(_)
            | SimExpr::RealConst(_)
            | SimExpr::Null
            | SimExpr::This
            | SimExpr::VifConst(_)
            | SimExpr::HvlVar(_)
            | SimExpr::ClockingRead { .. }
            | SimExpr::StaticFieldRead { .. }
            | SimExpr::QueueEnd => {}
            SimExpr::VifMemberRead { vif: e, .. }
            | SimExpr::VifClockingRead { vif: e, .. }
            | SimExpr::FieldRead { obj: e, .. }
            | SimExpr::ShallowCopy(e)
            | SimExpr::EventTriggered(e) => {
                self.collect_io_expr_rec(e, reads, writes, array_reads, array_writes, visited);
            }
            SimExpr::NewSemaphore(opt) | SimExpr::NewMailbox(opt) => {
                if let Some(e) = opt {
                    self.collect_io_expr_rec(e, reads, writes, array_reads, array_writes, visited);
                }
            }
            SimExpr::NewDynArray {
                size, init_from, ..
            } => {
                self.collect_io_expr_rec(size, reads, writes, array_reads, array_writes, visited);
                if let Some(f) = init_from {
                    self.collect_io_expr_rec(f, reads, writes, array_reads, array_writes, visited);
                }
            }
            SimExpr::SeqLit { elems: parts, .. }
            | SimExpr::QueueConcat { parts, .. }
            | SimExpr::StringConcat(parts) => {
                for p in parts {
                    self.collect_io_expr_rec(p, reads, writes, array_reads, array_writes, visited);
                }
            }
            SimExpr::IndexRead { target, index, .. }
            | SimExpr::StringReplicate {
                count: target,
                expr: index,
            }
            | SimExpr::HvlCmp {
                lhs: target,
                rhs: index,
                ..
            } => {
                self.collect_io_expr_rec(target, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(index, reads, writes, array_reads, array_writes, visited);
            }
            SimExpr::SliceRead { target, lo, hi } => {
                self.collect_io_expr_rec(target, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(lo, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(hi, reads, writes, array_reads, array_writes, visited);
            }
            SimExpr::MethodCall { obj, args, .. } => {
                if let Some(o) = obj {
                    self.collect_io_expr_rec(o, reads, writes, array_reads, array_writes, visited);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            SimExpr::VifMethodCall { vif, args, .. } => {
                self.collect_io_expr_rec(vif, reads, writes, array_reads, array_writes, visited);
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            SimExpr::NewObject { args, .. } => {
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            SimExpr::BuiltinCall {
                receiver,
                receiver_lhs,
                args,
                ..
            } => {
                self.collect_io_expr_rec(
                    receiver,
                    reads,
                    writes,
                    array_reads,
                    array_writes,
                    visited,
                );
                if let Some(lhs) = receiver_lhs {
                    self.collect_io_lhs_rec(lhs, reads, writes, array_reads, array_writes, visited);
                }
                for arg in args {
                    if let Some(e) = &arg.expr {
                        self.collect_io_expr_rec(
                            e,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                    if let Some(t) = &arg.target {
                        self.collect_io_lhs_rec(
                            t,
                            reads,
                            writes,
                            array_reads,
                            array_writes,
                            visited,
                        );
                    }
                }
            }
            SimExpr::Sformatf(args) => {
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
            SimExpr::Cast { dest, src, .. } => {
                self.collect_io_lhs_rec(dest, reads, writes, array_reads, array_writes, visited);
                self.collect_io_expr_rec(src, reads, writes, array_reads, array_writes, visited);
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
            | Stmt::ReadMem { .. }
            | Stmt::HvlLocalDecl { .. }
            | Stmt::Fork { .. }
            | Stmt::WaitFork
            | Stmt::DisableFork
            | Stmt::WaitCond { .. }
            | Stmt::EventTrigger { .. }
            | Stmt::DynamicEventWait { .. }
            | Stmt::MethodCall { .. }
            | Stmt::VifMethodCall { .. }
            | Stmt::DpiCall { .. }
            | Stmt::BuiltinStmt { .. }
            | Stmt::CastStmt { .. }
            | Stmt::Sformat { .. }
            | Stmt::Foreach { .. }
            | Stmt::DoWhile { .. }
            | Stmt::Break
            | Stmt::Continue
            | Stmt::CycleDelay { .. } => true,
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
            LhsTarget::HvlVar(_)
            | LhsTarget::HvlLocal(_)
            | LhsTarget::ClockingDrive { .. }
            | LhsTarget::VifMember { .. }
            | LhsTarget::VifClockingDrive { .. }
            | LhsTarget::Field { .. }
            | LhsTarget::StaticField { .. }
            | LhsTarget::ContainerElem { .. } => true,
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
            SimExpr::StrLit(_)
            | SimExpr::RealConst(_)
            | SimExpr::DpiCall { .. }
            | SimExpr::Null
            | SimExpr::This
            | SimExpr::VifConst(_)
            | SimExpr::HvlVar(_)
            | SimExpr::ClockingRead { .. }
            | SimExpr::VifMemberRead { .. }
            | SimExpr::VifClockingRead { .. }
            | SimExpr::FieldRead { .. }
            | SimExpr::StaticFieldRead { .. }
            | SimExpr::MethodCall { .. }
            | SimExpr::VifMethodCall { .. }
            | SimExpr::NewObject { .. }
            | SimExpr::ShallowCopy(_)
            | SimExpr::NewDynArray { .. }
            | SimExpr::NewSemaphore(_)
            | SimExpr::NewMailbox(_)
            | SimExpr::SeqLit { .. }
            | SimExpr::QueueConcat { .. }
            | SimExpr::IndexRead { .. }
            | SimExpr::SliceRead { .. }
            | SimExpr::QueueEnd
            | SimExpr::EventTriggered(_)
            | SimExpr::BuiltinCall { .. }
            | SimExpr::Sformatf(_)
            | SimExpr::Cast { .. }
            | SimExpr::StringConcat(_)
            | SimExpr::StringReplicate { .. }
            | SimExpr::HvlCmp { .. } => true,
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
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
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
