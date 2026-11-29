// =============================================================================
// svpp/lang/ast.hpp — Self-Documenting IEEE 1800-2023 SystemVerilog AST
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Clean, readable AST nodes representing IEEE 1800-2023 synthesis + simulation-only
// HVL designs (modules, interfaces, modports, clocking blocks, packages, classes,
// functions/tasks, packed structs, enums, unpacked/dynamic/queue/assoc arrays,
// gate primitives, DPI-C imports/exports).
//
// Ownership model:
//   Expressions (`Expr`) and statements (`Stmt`) are heap-linked via
//   `std::unique_ptr` inside `CompilationUnit` so every node is value-semantic,
//   ASan/UBSan-verified, and trivial to traverse with `std::visit` — zero raw
//   owning pointers and zero RTTI (`-fno-rtti`).
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/lang/preprocessor.hpp"

namespace svpp::lang {

struct Expr;
struct Stmt;
struct DataType;
struct ModuleItem;
struct EventControl;

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;

// =============================================================================
// 1. Data Types & Dimensions (IEEE 1800-2023 §6, §7)
// =============================================================================

enum class NetKind : uint8_t {
  kNone = 0,  ///< Variable (`logic`, `reg`, `bit`, `int`, ...).
  kWire,
  kTri,
  kTri0,
  kTri1,
  kWand,
  kWor,
  kSupply0,
  kSupply1,
};

enum class PortDir : uint8_t {
  kNone = 0,
  kInput,
  kOutput,
  kInout,
  kRef,
};

enum class BaseTypeKind : uint8_t {
  kLogic,     ///< 4-state `logic` / `reg` / implicit net.
  kBit,       ///< 2-state `bit`.
  kInt,       ///< 32-bit 2-state signed.
  kInteger,   ///< 32-bit 4-state signed.
  kShortint,  ///< 16-bit 2-state signed.
  kLongint,   ///< 64-bit 2-state signed.
  kByte,      ///< 8-bit 2-state signed.
  kTime,      ///< 64-bit 4-state unsigned.
  kReal,      ///< 64-bit IEEE-754 double.
  kString,    ///< Dynamic UTF-8 string.
  kEvent,     ///< Named event handle (IEEE 1800 §15.5).
  kChandle,   ///< Opaque C pointer (DPI-C).
  kVoid,
  kStructPacked,
  kUnionPacked,
  kUnionTagged,
  kEnum,
  kNamed,  ///< User `typedef`, `class`, `interface`, `semaphore`, `mailbox`.
  kVirtualInterface,
};

/// Single packed or unpacked range dimension.
struct RangeDim {
  enum class Kind : uint8_t {
    kRange,        ///< `[msb:lsb]`
    kSize,         ///< `[size]` (equivalent to `[0:size-1]` for unpacked)
    kDynamic,      ///< `[]`
    kQueue,        ///< `[$]` or `[$:bound]`
    kAssociative,  ///< `[key_type]` or `[*]`
  };

  Kind kind = Kind::kRange;
  ExprPtr msb;  ///< Or size / queue bound.
  ExprPtr lsb;
  std::string
      assoc_key_type;  ///< Key type name for associative arrays (`"int"`, `"string"`, `"*"`).
};

struct StructFieldDecl {
  std::unique_ptr<DataType> type;
  std::string name;
  SourceLoc loc = SourceLoc::Unknown();
};

struct EnumMemberDecl {
  std::string name;
  ExprPtr value;  ///< Optional explicit initializer.
  SourceLoc loc = SourceLoc::Unknown();
};

struct ClassParamArg {
  std::string param_name;  ///< Empty for positional `#(int, 8)`, set for `.T(int)`.
  bool is_type = false;
  std::unique_ptr<DataType> type_val;
  ExprPtr expr_val;
};

struct DataType {
  BaseTypeKind kind = BaseTypeKind::kLogic;
  NetKind net_kind = NetKind::kNone;
  bool is_signed = false;
  bool explicit_unsigned = false;
  std::string type_name;     ///< For `kNamed` or `kVirtualInterface` (interface name).
  std::string modport_name;  ///< Optional `.modport` on `virtual interface` or interface port.
  std::string package_name;  ///< Optional `pkg::type_name`.
  std::vector<ClassParamArg> class_param_args;  ///< Parameterized class args `#(T, N)`.
  std::vector<RangeDim> packed_dims;
  std::vector<StructFieldDecl> struct_fields;
  std::vector<EnumMemberDecl> enum_members;
  std::unique_ptr<DataType> enum_base;  ///< Optional base type for `enum logic [1:0] { ... }`.
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// 2. Expressions (IEEE 1800-2023 §11)
// =============================================================================

enum class UnaryOp : uint8_t {
  kPlus,
  kMinus,
  kBitNot,
  kLogNot,
  kRedAnd,
  kRedNand,
  kRedOr,
  kRedNor,
  kRedXor,
  kRedXnor,
  kPreInc,
  kPreDec,
  kPostInc,
  kPostDec,
};

enum class BinaryOp : uint8_t {
  kAdd,
  kSub,
  kMul,
  kDiv,
  kMod,
  kPow,
  kBitAnd,
  kBitOr,
  kBitXor,
  kBitXnor,
  kLogAnd,
  kLogOr,
  kEq,
  kNeq,
  kCaseEq,
  kCaseNeq,
  kWildEq,
  kWildNeq,
  kLt,
  kLe,
  kGt,
  kGe,
  kShl,
  kShr,
  kAShl,
  kAShr,
  kImplies,  ///< `->` (IEEE 1800 §11.4.7 / §18.5.6)
  kIff,      ///< `<->` (IEEE 1800 §11.4.7 / §18.5.6)
};

struct IntLiteralExpr {
  std::string raw;  ///< Preserved IEEE literal text (e.g., `"8'hA5"`, `"'0"`, `"42"`).
};
struct RealLiteralExpr {
  double value = 0.0;
};
struct TimeLiteralExpr {
  std::string raw;  ///< e.g., `"10ns"`, `"1step"`.
};
struct StringLiteralExpr {
  std::string value;
};
struct DollarExpr {};
struct NullExpr {};
struct ThisExpr {};
struct SuperExpr {};

struct ScopeSegment {
  std::string name;
  std::vector<ClassParamArg> param_args;
};

struct IdentExpr {
  std::string package_scope;              ///< Optional simple `pkg::` qualifier.
  std::vector<ScopeSegment> scope_chain;  ///< Full `A#(T)::B::` chain when parameterized or nested.
  std::string name;
};

struct MemberExpr {
  ExprPtr base;
  std::string member;
};

struct IndexExpr {
  ExprPtr base;
  ExprPtr index;
};

enum class SliceKind : uint8_t {
  kConstRange,    ///< `a[hi:lo]`
  kIndexedPlus,   ///< `a[base+:width]`
  kIndexedMinus,  ///< `a[base-:width]`
};

struct SliceExpr {
  ExprPtr base;
  SliceKind kind = SliceKind::kConstRange;
  ExprPtr lhs;  ///< `hi` or `base`.
  ExprPtr rhs;  ///< `lo` or `width`.
};

struct ConcatExpr {
  std::vector<ExprPtr> elements;
};

struct ReplicateExpr {
  ExprPtr count;
  std::vector<ExprPtr> elements;
};

struct PatternItem {
  std::optional<std::string> key;  ///< `std::nullopt` = positional, `"default"` = default key.
  ExprPtr value;
};

struct AssignPatternExpr {
  std::vector<PatternItem> items;
};

struct UnaryExpr {
  UnaryOp op = UnaryOp::kPlus;
  ExprPtr operand;
};

struct BinaryExpr {
  BinaryOp op = BinaryOp::kAdd;
  ExprPtr lhs;
  ExprPtr rhs;
};

struct TernaryExpr {
  ExprPtr cond;
  ExprPtr then_expr;
  ExprPtr else_expr;
};

struct InsideRange {
  ExprPtr low;
  ExprPtr high;                    ///< Non-null for `[low:high]` range inside `inside { ... }`.
  bool is_tol_plus_minus = false;  ///< `[val +:- tol]`
  bool is_tol_plus_pct = false;    ///< `[val +:% pct]`
};

struct InsideExpr {
  ExprPtr value;
  std::vector<InsideRange> ranges;
};

struct AstConstraintItem;

struct CallExpr {
  ExprPtr callee;  ///< `IdentExpr` (func/system task) or `MemberExpr` (`obj.method`).
  std::vector<ExprPtr> args;
  std::vector<std::string> arg_names;  ///< Parallel to `args`; non-empty for `.arg(val)` calls.
  std::unique_ptr<EventControl> clocking_arg;  ///< Optional `@(event)` arg for `$past`/`$rose`/etc.
  bool has_with_clause = false;
  std::vector<AstConstraintItem> with_constraints;
  bool has_array_with = false;
  std::string array_with_iter;  ///< Iterator name (`"item"` or explicit `(x)`).
  ExprPtr array_with_expr;      ///< `with (expr)` predicate/key for §7.12 array methods.
};

struct CastExpr {
  std::string target_type;  ///< Type name, `"signed"`, `"unsigned"`, or empty for width cast.
  ExprPtr width_expr;       ///< Non-null for `N'(expr)`.
  ExprPtr operand;
};

struct NewExpr {
  ExprPtr array_size;  ///< Non-null for `new[n]` dynamic array allocation.
  std::vector<ExprPtr> args;
  std::vector<std::string> arg_names;  ///< Parallel to `args`; non-empty for `new(.field(val))`.
};

/// Explicit data-type argument expression (e.g. `$bits(byte)`, `$bits(logic [15:0])`).
struct TypeArgExpr {
  std::unique_ptr<DataType> type;
};

/// IEEE 1800-2023 §11.9 tagged union expression (`tagged Invalid`, `tagged Valid 42`).
struct TaggedExpr {
  std::string member;
  ExprPtr value;  ///< Null for `void` members (e.g. `tagged Invalid`).
};

/// IEEE 1800-2023 §12.6 pattern-match expression (`u matches tagged Valid .v`).
struct MatchesExpr {
  ExprPtr expr;
  std::string member;
  std::string bind_var;                      ///< Non-empty for `.v` pattern binding.
  std::vector<std::string> extra_bind_vars;  ///< Additional `.v2` bindings in struct patterns.
  bool is_wildcard = false;                  ///< True for `.*` or omitted sub-pattern.
  ExprPtr literal_pat;                       ///< Non-null for constant/expression sub-pattern.
};

/// IEEE 1800-2023 §11.4.14 streaming concatenation (`{>>{...}}`, `{<<8{...}}`, `{<<byte{...}}`).
struct StreamExpr {
  bool is_left = false;                  ///< `false` = `>>`, `true` = `<<`.
  std::unique_ptr<DataType> slice_type;  ///< Optional type slice size (`byte`, `int`, ...).
  ExprPtr slice_expr;                    ///< Optional integer slice size (`8`, `4`, ...).
  std::vector<ExprPtr> elements;
};

using ExprVariant =
    std::variant<IntLiteralExpr, RealLiteralExpr, TimeLiteralExpr, StringLiteralExpr, DollarExpr,
                 NullExpr, ThisExpr, SuperExpr, IdentExpr, MemberExpr, IndexExpr, SliceExpr,
                 ConcatExpr, ReplicateExpr, AssignPatternExpr, UnaryExpr, BinaryExpr, TernaryExpr,
                 InsideExpr, CallExpr, CastExpr, NewExpr, TypeArgExpr, TaggedExpr, MatchesExpr,
                 StreamExpr>;

struct Expr {
  ExprVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// 3. Event Controls & Statements (IEEE 1800-2023 §9, §10, §12)
// =============================================================================

enum class EdgeKind : uint8_t {
  kLevel,
  kPosedge,
  kNegedge,
  kEdge,
};

struct EventTerm {
  EdgeKind edge = EdgeKind::kLevel;
  ExprPtr expr;
};

struct EventControl {
  bool is_star = false;  ///< `@*` or `@(*)`
  std::vector<EventTerm> terms;
};

enum class AstRandQual : uint8_t {
  kNone = 0,
  kRand,
  kRandc,
};

struct VarDecl {
  DataType type;
  std::string name;
  std::vector<RangeDim> unpacked_dims;
  ExprPtr init;
  AstRandQual rand_qual = AstRandQual::kNone;
  bool is_static = false;
  bool is_automatic = false;
  bool is_const = false;
  bool is_local = false;
  bool is_protected = false;
  SourceLoc loc = SourceLoc::Unknown();
};

enum class AssignKind : uint8_t {
  kBlocking,     ///< `=`
  kNonBlocking,  ///< `<=`
};

enum class ForkJoinKind : uint8_t {
  kJoin,
  kJoinAny,
  kJoinNone,
};

enum class CaseKind : uint8_t {
  kCase,
  kCasex,
  kCasez,
  kCaseInside,
  kCaseMatches,
};

struct EmptyStmt {};

struct TypedefDecl;

struct BlockStmt {
  std::string label;
  std::vector<std::unique_ptr<TypedefDecl>> local_typedefs;
  std::vector<VarDecl> local_vars;
  std::vector<StmtPtr> stmts;
};

struct ForkStmt {
  std::string label;
  ForkJoinKind join_kind = ForkJoinKind::kJoin;
  std::vector<VarDecl> locals;
  std::vector<StmtPtr> branches;
};

struct AssignStmt {
  AssignKind kind = AssignKind::kBlocking;
  std::optional<BinaryOp> compound_op;  ///< Set for `+=`, `-=`, `&=`, etc.
  ExprPtr lhs;
  ExprPtr rhs;
  ExprPtr intra_delay;                   ///< Optional `#d` in `a = #5 b;`.
  ExprPtr intra_cycle_delay;             ///< Optional `##N` in `cb.a <= ##2 b;`.
  std::optional<EventControl> intra_ev;  ///< Optional `@(...)` in `a <= @(posedge clk) b;`.
};

struct ForceReleaseStmt {
  enum class Kind : uint8_t { kForce, kRelease, kAssign, kDeassign };
  Kind kind = Kind::kForce;
  ExprPtr lhs;
  ExprPtr rhs;
};

struct ExprStmt {
  ExprPtr expr;  ///< Task/function/system call or `i++`.
};

struct IfStmt {
  ExprPtr cond;
  StmtPtr then_branch;
  StmtPtr else_branch;
};

struct CaseItem {
  bool is_default = false;
  std::vector<ExprPtr> patterns;
  StmtPtr body;
};

struct CaseStmt {
  CaseKind kind = CaseKind::kCase;
  ExprPtr selector;
  std::vector<CaseItem> items;
};

struct ForStmt {
  std::vector<VarDecl> init_vars;
  std::vector<StmtPtr> init_stmts;
  ExprPtr cond;
  std::vector<StmtPtr> step_stmts;
  StmtPtr body;
};

struct ForeachStmt {
  ExprPtr array_expr;
  std::vector<std::string> loop_vars;
  StmtPtr body;
};

struct WhileStmt {
  bool is_do_while = false;
  ExprPtr cond;
  StmtPtr body;
};

struct RepeatStmt {
  ExprPtr count;
  StmtPtr body;
};

struct ForeverStmt {
  StmtPtr body;
};

struct DelayStmt {
  ExprPtr delay;
  StmtPtr body;  ///< May be empty (`#5;`).
};

struct EventCtrlStmt {
  EventControl control;
  StmtPtr body;
};

struct WaitStmt {
  bool is_wait_fork = false;
  ExprPtr cond;
  StmtPtr body;
};

struct DisableStmt {
  bool is_disable_fork = false;
  std::string target_block;
};

struct TriggerStmt {
  bool non_blocking = false;  ///< `->` vs `->>`
  ExprPtr event_expr;
};

struct CycleDelayStmt {
  ExprPtr cycles;  ///< `##N`
  StmtPtr body;
};

struct ReturnStmt {
  ExprPtr value;
};
struct BreakStmt {};
struct ContinueStmt {};

struct ImmediateAssertStmt {
  enum class Kind : uint8_t { kAssert, kAssume, kCover };
  enum class DeferKind : uint8_t { kImmediate, kObserved, kFinal };
  Kind kind = Kind::kAssert;
  DeferKind defer_kind = DeferKind::kImmediate;
  std::string label;
  ExprPtr cond;
  StmtPtr pass_stmt;
  StmtPtr fail_stmt;
};

using StmtVariant =
    std::variant<EmptyStmt, BlockStmt, ForkStmt, AssignStmt, ForceReleaseStmt, ExprStmt, IfStmt,
                 CaseStmt, ForStmt, ForeachStmt, WhileStmt, RepeatStmt, ForeverStmt, DelayStmt,
                 EventCtrlStmt, WaitStmt, DisableStmt, TriggerStmt, CycleDelayStmt, ReturnStmt,
                 BreakStmt, ContinueStmt, ImmediateAssertStmt>;

struct Stmt {
  StmtVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// 4. Module / Interface / Package / Class Items
// =============================================================================

struct ParamDecl {
  bool is_localparam = false;
  bool is_type_param = false;
  DataType type;
  std::string name;
  std::vector<RangeDim> unpacked_dims;
  ExprPtr default_value;
  SourceLoc loc = SourceLoc::Unknown();
};

struct PortDecl {
  PortDir dir = PortDir::kNone;
  DataType type;
  std::string name;
  std::vector<RangeDim> unpacked_dims;
  ExprPtr default_value;
  bool is_untyped = false;  ///< True for untyped `checker` formal arguments.
  SourceLoc loc = SourceLoc::Unknown();
};

struct TypedefDecl {
  DataType type;
  std::string name;
  std::vector<RangeDim> unpacked_dims;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ImportDecl {
  std::string package_name;
  std::string symbol_name;  ///< `"*"` for wildcard `import pkg::*;`.
  SourceLoc loc = SourceLoc::Unknown();
};

struct SubprogramArg {
  PortDir dir = PortDir::kInput;
  bool is_const = false;
  DataType type;
  std::string name;
  std::vector<RangeDim> unpacked_dims;
  ExprPtr default_value;
  SourceLoc loc = SourceLoc::Unknown();
};

struct SubprogramDecl {
  bool is_task = false;
  bool is_automatic = false;
  bool is_virtual = false;
  bool is_static = false;
  bool is_extern = false;
  bool is_pure = false;
  bool is_local = false;
  bool is_protected = false;
  DataType return_type;
  std::string name;
  std::vector<SubprogramArg> args;
  std::vector<TypedefDecl> local_typedefs;
  std::vector<VarDecl> local_vars;
  std::vector<StmtPtr> body;
  SourceLoc loc = SourceLoc::Unknown();
};

struct DpiImportDecl {
  bool is_export = false;
  bool is_task = false;
  bool is_context = false;
  bool is_pure = false;
  std::string c_name;
  std::string sv_name;
  DataType return_type;
  std::vector<SubprogramArg> args;
  SourceLoc loc = SourceLoc::Unknown();
};

enum class ProcessKind : uint8_t {
  kInitial,
  kFinal,
  kAlways,
  kAlwaysComb,
  kAlwaysFf,
  kAlwaysLatch,
};

struct ProcessDecl {
  ProcessKind kind = ProcessKind::kInitial;
  StmtPtr body;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ContinuousAssignDecl {
  ExprPtr lhs;
  ExprPtr rhs;
  ExprPtr delay;
  SourceLoc loc = SourceLoc::Unknown();
};

enum class GateKind : uint8_t {
  kAnd,
  kNand,
  kOr,
  kNor,
  kXor,
  kXnor,
  kBuf,
  kNot,
  kBufif0,
  kBufif1,
  kNotif0,
  kNotif1,
};

struct GateInstDecl {
  GateKind kind = GateKind::kBufif1;
  std::string inst_name;
  std::optional<RangeDim> array_range;  ///< e.g. `bufif1 drv [3:0] (bus, din, oe);`
  std::vector<ExprPtr> terminals;       ///< `[output, input, (control)]`
  SourceLoc loc = SourceLoc::Unknown();
};

struct NamedConn {
  bool is_wildcard = false;     ///< `.*`
  bool is_unconnected = false;  ///< Explicit empty connection `.port()`.
  std::string port_name;        ///< Empty for positional connections.
  ExprPtr expr;                 ///< Null for `.name` implicit connection, `.port()`, or `.*`.
};

struct ModuleInstDecl {
  std::string module_type;
  std::string inst_name;
  std::optional<RangeDim> array_range;
  std::vector<NamedConn> param_overrides;
  std::vector<NamedConn> port_conns;
  SourceLoc loc = SourceLoc::Unknown();
};

struct GenvarDecl {
  std::vector<std::string> names;
  SourceLoc loc = SourceLoc::Unknown();
};

struct GenerateIfDecl {
  ExprPtr cond;
  std::string then_label;
  std::vector<ModuleItem> then_items;
  std::string else_label;
  std::vector<ModuleItem> else_items;
  SourceLoc loc = SourceLoc::Unknown();
};

struct GenerateForDecl {
  std::string var_name;
  ExprPtr init_expr;
  ExprPtr cond_expr;
  ExprPtr step_expr;
  std::string block_label;
  std::vector<ModuleItem> body_items;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ModportPort {
  PortDir dir = PortDir::kInput;
  bool is_clocking = false;  ///< True for `modport tb(clocking cb, ...)`.
  std::string name;
};

struct ModportDecl {
  std::string name;
  std::vector<ModportPort> ports;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ClockingSignalDecl {
  PortDir dir = PortDir::kInput;
  std::string skew_text;      ///< Input skew (or output skew when `dir == kOutput`).
  std::string out_skew_text;  ///< Optional output skew for `inout #in_skew #out_skew sig;`.
  std::string name;
  ExprPtr target_expr;  ///< Optional hierarchical alias `input sig = dut.sig;`.
};

struct ClockingDecl {
  bool is_default = false;        ///< True for `default clocking ...`.
  bool is_default_ref = false;    ///< True for `default clocking [scope.]cb;` reference.
  std::string default_ref_scope;  ///< Optional scope prefix in `default clocking bus.cb;`.
  std::string name;
  EventControl event;
  std::string default_input_skew = "1step";
  std::string default_output_skew = "0";
  std::vector<ClockingSignalDecl> signals;
  SourceLoc loc = SourceLoc::Unknown();
};

/// IEEE 1800-2023 §23.11 `bind target [: inst_list] mod_type [#(params)] inst_name (ports);`.
struct BindDecl {
  std::string target_scope;                   ///< Module name or hierarchical instance path.
  std::vector<std::string> target_instances;  ///< Optional `: u0, u1` filter for module targets.
  ModuleInstDecl inst;                        ///< Bound module/checker/interface instantiation.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single weighted value or range inside `x dist { v := w, [lo:hi] :/ w }`.
struct AstDistItem {
  ExprPtr low;
  ExprPtr high;  ///< Null for single value.
  ExprPtr weight;
  bool is_per_range = false;  ///< `false` for `:=`, `true` for `:/`.
};

struct AstConstraintExpr {
  ExprPtr expr;
  bool is_soft = false;
};

struct AstDistConstraint {
  ExprPtr target;
  std::vector<AstDistItem> items;
  bool is_soft = false;
};

struct AstSolveOrder {
  std::vector<std::string> before;
  std::vector<std::string> after;
};

struct AstImplicationConstraint {
  ExprPtr cond;
  std::vector<AstConstraintItem> body;
};

struct AstIfElseConstraint {
  ExprPtr cond;
  std::vector<AstConstraintItem> then_body;
  std::vector<AstConstraintItem> else_body;
};

struct AstUniqueConstraint {
  std::vector<ExprPtr> targets;
};

struct AstForeachConstraint {
  std::string array_name;
  std::string iter_var;
  std::vector<AstConstraintItem> body;
};

using AstConstraintItemVariant =
    std::variant<AstConstraintExpr, AstDistConstraint, AstSolveOrder, AstImplicationConstraint,
                 AstIfElseConstraint, AstUniqueConstraint, AstForeachConstraint>;

struct AstConstraintItem {
  AstConstraintItemVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ConstraintDecl {
  std::string class_scope;  ///< Non-empty for out-of-block `constraint Cls::cname { ... }`.
  std::string name;
  bool is_static = false;
  bool is_extern = false;
  bool is_soft = false;
  std::vector<AstConstraintItem> items;
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// IEEE 1800-2023 §19 Functional Coverage AST (`covergroup`, `coverpoint`, `cross`)
// =============================================================================

struct AstBinRange {
  ExprPtr low;
  ExprPtr high;  ///< Non-null for `[low:high]`.
  bool is_range = false;
  bool is_open_low = false;   ///< `[$:hi]`
  bool is_open_high = false;  ///< `[lo:$]`
};

struct AstTransStep {
  std::vector<AstBinRange> values;
  uint8_t repeat_kind = 0;  ///< `0`=none, `1`=`*`, `2`=`->`, `3`=`=`.
  ExprPtr min_rep;
  ExprPtr max_rep;
};

struct AstBinDecl {
  std::string name;
  uint8_t kind = 0;  ///< Maps 1:1 to `ir::BinKind`.
  bool is_wildcard = false;
  ExprPtr fixed_count;
  std::vector<AstBinRange> ranges;
  std::vector<std::vector<AstTransStep>> transitions;
  ExprPtr with_expr;
  ExprPtr iff_expr;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCovOptionAssign {
  bool is_type_option = false;
  std::string name;
  ExprPtr value;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCoverpointDecl {
  std::string name;
  ExprPtr expr;
  ExprPtr iff_expr;
  std::vector<AstBinDecl> bins;
  std::vector<AstCovOptionAssign> options;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCrossSelectExpr;
using AstCrossSelectExprPtr = std::unique_ptr<AstCrossSelectExpr>;

struct AstCrossBinsof {
  std::string coverpoint;
  std::string bin_name;
  bool has_intersect = false;
  std::vector<AstBinRange> intersect_ranges;
};

struct AstCrossNot {
  AstCrossSelectExprPtr operand;
};

struct AstCrossBinOp {
  bool is_or = false;  ///< `false` = `&&`, `true` = `||`.
  AstCrossSelectExprPtr lhs;
  AstCrossSelectExprPtr rhs;
};

struct AstCrossSelectExpr {
  std::variant<AstCrossBinsof, AstCrossNot, AstCrossBinOp> node;
};

struct AstCrossBinDecl {
  std::string name;
  uint8_t kind = 0;  ///< `0`=explicit, `4`=ignore, `5`=illegal (matches `ir::BinKind`).
  AstCrossSelectExprPtr select;
  ExprPtr iff_expr;
  SourceLoc loc = SourceLoc::Unknown();
};

struct AstCrossDecl {
  std::string name;
  std::vector<std::string> coverpoints;
  ExprPtr iff_expr;
  std::vector<AstCrossBinDecl> bins;
  std::vector<AstCovOptionAssign> options;
  SourceLoc loc = SourceLoc::Unknown();
};

struct CovergroupDecl {
  std::string name;
  std::vector<SubprogramArg> args;
  std::vector<SubprogramArg> sample_args;
  std::optional<EventControl> event;
  std::vector<AstCovOptionAssign> options;
  std::vector<AstCoverpointDecl> coverpoints;
  std::vector<AstCrossDecl> crosses;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ClassDecl {
  std::string name;
  std::string base_name;
  std::vector<ClassParamArg> base_param_args;
  bool is_virtual = false;
  std::vector<ParamDecl> params;
  std::vector<ParamDecl> local_params;
  std::vector<TypedefDecl> typedefs;
  std::vector<VarDecl> fields;
  std::vector<SubprogramDecl> methods;
  std::vector<ConstraintDecl> constraints;
  std::vector<CovergroupDecl> covergroups;
  SourceLoc loc = SourceLoc::Unknown();
};

inline constexpr uint32_t kSvaUnbounded = 0xFFFF'FFFFu;

/// Local variable assignment inside a sequence match item `(expr, v = data)`.
struct SvaLocalAssignAst {
  std::string var_name;
  std::optional<BinaryOp> compound_op;
  ExprPtr rhs;
  SourceLoc loc = SourceLoc::Unknown();
};

enum class SvaRepeatKind : uint8_t {
  kNone = 0,
  kConsecutive,     ///< `[*m:n]` / `[*m:$]`
  kGoto,            ///< `[->m:n]`
  kNonConsecutive,  ///< `[=m:n]`
};

struct SvaSeqExpr;
using SvaSeqExprPtr = std::unique_ptr<SvaSeqExpr>;

/// Full IEEE 1800-2023 §16.9 sequence expression AST.
struct SvaSeqExpr {
  enum class Kind : uint8_t {
    kBool,        ///< Boolean expression or named sequence call.
    kConcat,      ///< `lhs ##[min:max] rhs` (`lhs` may be null for leading delay).
    kRepeat,      ///< `lhs [*m:n]` / `[->m:n]` / `[=m:n]`.
    kThroughout,  ///< `expr throughout rhs`.
    kIntersect,   ///< `lhs intersect rhs`.
    kWithin,      ///< `lhs within rhs`.
    kAnd,         ///< `lhs and rhs`.
    kOr,          ///< `lhs or rhs`.
    kMatchItem,   ///< `(lhs, local_assigns...)`.
  };
  Kind kind = Kind::kBool;
  ExprPtr expr;
  SvaSeqExprPtr lhs;
  SvaSeqExprPtr rhs;
  uint32_t min_val = 0;
  uint32_t max_val = 0;
  SvaRepeatKind repeat_kind = SvaRepeatKind::kNone;
  std::vector<SvaLocalAssignAst> match_items;
  SourceLoc loc = SourceLoc::Unknown();
};

struct SvaPropExpr;
using SvaPropExprPtr = std::unique_ptr<SvaPropExpr>;

/// Full IEEE 1800-2023 §16.12 property expression AST.
struct SvaPropExpr {
  enum class Kind : uint8_t {
    kSequence,        ///< Sequence promoted to property.
    kOverlapImpl,     ///< `seq |-> rhs`
    kNonOverlapImpl,  ///< `seq |=> rhs`
    kNot,             ///< `not lhs`
    kAnd,             ///< `lhs and rhs`
    kOr,              ///< `lhs or rhs`
    kIfElse,          ///< `if (cond) lhs [else rhs]`
    kAcceptOn,        ///< `accept_on (cond) lhs` (async)
    kRejectOn,        ///< `reject_on (cond) lhs` (async)
    kSyncAcceptOn,    ///< `sync_accept_on (cond) lhs` (sync)
    kSyncRejectOn,    ///< `sync_reject_on (cond) lhs` (sync)
    kAlways,          ///< `always [[m:n]] lhs`
    kSEventually,     ///< `s_eventually [[m:n]] lhs` (strong)
    kEventually,      ///< `eventually [m:n] lhs` (weak bounded)
    kUntil,           ///< `lhs until rhs` (weak non-overlapping)
    kSUntil,          ///< `lhs s_until rhs` (strong non-overlapping)
    kUntilWith,       ///< `lhs until_with rhs` (weak overlapping)
    kSUntilWith,      ///< `lhs s_until_with rhs` (strong overlapping)
  };
  Kind kind = Kind::kSequence;
  bool is_strong = false;
  bool has_range = false;
  uint32_t range_min = 0;
  uint32_t range_max = kSvaUnbounded;
  SvaSeqExprPtr seq;
  ExprPtr cond;
  SvaPropExprPtr lhs;
  SvaPropExprPtr rhs;
  SourceLoc loc = SourceLoc::Unknown();
};

/// One step in an SVA sequence expression (`expr`, `##N expr`, `##[m:n] expr`).
struct SvaSeqStep {
  uint32_t min_delay = 0;  ///< Cycle delay from previous step (`0` for first step).
  uint32_t max_delay = 0;  ///< Equal to `min_delay` for fixed `##N`.
  ExprPtr expr;
  std::string seq_ref;  ///< Non-empty when referencing a named `sequence`.
  std::vector<ExprPtr> seq_args;
};

enum class SvaImplicationKind : uint8_t {
  kNone = 0,
  kOverlap,     ///< `|->`
  kNonOverlap,  ///< `|=>`
};

struct SvaPropertyExpr {
  std::optional<EventControl> clock_event;
  ExprPtr disable_iff;
  std::string ref_name;  ///< Non-empty when invoking a named `property` / `sequence`.
  std::vector<ExprPtr> ref_args;
  SvaImplicationKind implication = SvaImplicationKind::kNone;
  std::vector<SvaSeqStep> antecedent;
  std::vector<SvaSeqStep> consequent;
  SvaPropExprPtr root_prop;  ///< Full recursive IEEE 1800 §16.12 property AST.
  SvaSeqExprPtr root_seq;    ///< Full recursive IEEE 1800 §16.9 sequence AST (for `sequence`).
};

struct SvaNamedDecl {
  bool is_sequence = false;  ///< `true` = `sequence`, `false` = `property`.
  std::string name;
  std::vector<std::string> formal_args;
  std::vector<VarDecl> local_vars;  ///< Sequence/property local variables (§16.10).
  SvaPropertyExpr body;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ConcurrentAssertDecl {
  enum class Kind : uint8_t { kAssert, kAssume, kCover };
  Kind kind = Kind::kAssert;
  std::string label;
  SvaPropertyExpr prop;
  StmtPtr pass_stmt;
  StmtPtr fail_stmt;
  SourceLoc loc = SourceLoc::Unknown();
};

using ModuleItemVariant =
    std::variant<ParamDecl, VarDecl, TypedefDecl, ImportDecl, SubprogramDecl, DpiImportDecl,
                 ProcessDecl, ContinuousAssignDecl, GateInstDecl, ModuleInstDecl, BindDecl,
                 GenvarDecl, GenerateIfDecl, GenerateForDecl, ModportDecl, ClockingDecl, ClassDecl,
                 ConstraintDecl, CovergroupDecl, SvaNamedDecl, ConcurrentAssertDecl>;

struct ModuleItem {
  ModuleItemVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ModuleDecl {
  bool is_interface = false;
  bool is_program = false;
  bool is_checker = false;
  std::string name;
  std::vector<ParamDecl> params;
  std::vector<PortDecl> ports;
  std::vector<ModuleItem> items;
  SourceLoc loc = SourceLoc::Unknown();
};

struct PackageDecl {
  std::string name;
  std::vector<ModuleItem> items;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Top-level parsed compilation unit.
struct CompilationUnit {
  Timescale timescale{};
  std::vector<PackageDecl> packages;
  std::vector<ModuleDecl> modules;     ///< Includes `module`, `interface`, and `program`.
  std::vector<ModuleItem> unit_items;  ///< `$unit` typedefs, classes, imports, DPI decls.
};

}  // namespace svpp::lang
