// =============================================================================
// svpp/ir/stmt.hpp — Lvalues, Sensitivities & Procedural Statement IR (`IrStmt`)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Defines all assignable lvalue targets (`IrLvalue`), event sensitivities
// (`Sensitivity`, `DynamicSensitivity`), and procedural/behavioral statement IR
// nodes (`IrStmt`) shared between `svpp_frontend`, `svpp_ir`, and `svpp_sim`.
//
// Re-exported by `svpp/ir/design.hpp`.
// =============================================================================

/// @file stmt.hpp
/// @brief Lvalue targets, event sensitivity descriptors, and procedural statement IR nodes.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/ir/expr.hpp"

namespace svpp::ir {

// =============================================================================
// 1. Lvalues
// =============================================================================

/// @brief Bit-select, part-select, or packed struct field target slice on an lvalue.
struct BitSliceTarget {
  IrExprPtr lsb_expr;           ///< Dynamic 0-based/raw bit index (null = constant `const_lsb`).
  uint32_t const_lsb = 0;       ///< Constant bit LSB when `lsb_expr == nullptr`.
  uint32_t width = 1;           ///< Slice width in bits.
  int32_t base_lsb = 0;         ///< Target vector's declared LSB bound.
  bool base_descending = true;  ///< True when target vector range is descending (`[msb:lsb]`).
  bool raw_zero_based = false;  ///< True when `lsb_expr`/`const_lsb` is already 0-based.
};

/// @brief Assignment target referencing a statically elaborated `SimSignal`.
struct SignalLval {
  SignalId signal = SignalId::Invalid();      ///< Target packed signal or HVL handle signal.
  std::optional<BitSliceTarget> slice;        ///< Optional bit/part/struct-field sub-slice.
  uint64_t clocking_skew = 0;                 ///< Non-zero when driving via clocking `#N` skew.
  std::optional<uint32_t> clocking_block_id;  ///< Owning clocking block ID for direct drives.
};

/// @brief Assignment target referencing an element (and optional slice) of a fixed `SimArray`.
struct ArrayLval {
  ArrayId array = ArrayId::Invalid();   ///< Target unpacked array.
  std::vector<IrExprPtr> indices;       ///< One index expression per unpacked dimension.
  std::optional<BitSliceTarget> slice;  ///< Optional bit/part-select within the element.
};

/// @brief Assignment target referencing a local variable slot in the active execution frame.
struct LocalLval {
  uint32_t slot = 0;                    ///< Local frame slot index.
  uint32_t width = 32;                  ///< Full local variable bit width.
  bool is_signed = true;                ///< Signedness flag.
  bool four_state = false;              ///< 4-state storage flag.
  std::optional<BitSliceTarget> slice;  ///< Optional bit/part-select within the local variable.
};

/// @brief Concatenated assignment target `{a, b, c} = rhs` (MSB-first).
struct ConcatLval {
  std::vector<IrLvalue> parts;  ///< Target sub-lvalues ordered MSB-first.
};

/// @brief Indexed element target inside a dynamic HVL container (queue, dyn/assoc array, string).
struct HvlIndexLval {
  SignalId handle_sig = SignalId::Invalid();  ///< Static signal holding the container handle.
  std::optional<uint32_t> local_slot;         ///< Local slot holding the container handle.
  IrExprPtr handle_expr;                      ///< Dynamic base handle expression (`obj.arr[i]`).
  HvlKind kind = HvlKind::kQueue;             ///< Container handle category.
  bool elem_is_real = false;                  ///< True when container elements are `real`.
  IrExprPtr key_expr;                         ///< Subscript or associative key expression.
  std::optional<BitSliceTarget> slice;        ///< Optional bit/part/struct-field slice on element.
};

/// @brief Field or clocking-signal target on a class object or virtual interface handle.
struct ObjFieldLval {
  IrExprPtr obj_expr;                   ///< Receiver class object or virtual interface expression.
  std::string field_name;               ///< Member property or interface signal name.
  uint64_t clocking_skew = 0;           ///< Non-zero when driving through a `clocking` block.
  std::string clocking_name;            ///< Non-empty when driving through a named clocking block.
  std::optional<BitSliceTarget> slice;  ///< Optional bit/part/struct-field slice on target field.
};

/// @brief Whole fixed-size unpacked array passed as a `ref` argument (`ref int arr[4]`).
struct ArrayRefLval {
  ArrayId array = ArrayId::Invalid();  ///< Referenced fixed-size unpacked array.
};

/// @brief Single target item inside a streaming unpack LHS (`{>>{a, q}} = src;`).
struct StreamLvalItem {
  std::unique_ptr<IrLvalue> lval;            ///< Target lvalue receiving unpacked bits/elements.
  ArrayId fixed_array = ArrayId::Invalid();  ///< Non-invalid when unpacking into a fixed array.
  HvlKind hvl_kind = HvlKind::kNone;  ///< Container kind when unpacking into dyn array/queue.
  uint32_t elem_width = 0;            ///< Element width in bits for unpacked collections.
  bool elem_signed = false;           ///< Element signedness.
  bool elem_is_string = false;        ///< True when unpacking `string` elements.
};

/// @brief IEEE 1800-2023 §11.4.14 streaming unpack LHS (`{<<8{a, b, c, d}} = word;`).
struct StreamLval {
  bool is_left = false;               ///< True for `{<< ...}`, false for `{>> ...}`.
  uint32_t slice_size = 1;            ///< Static slice width in bits.
  IrExprPtr slice_size_expr;          ///< Optional dynamic slice-size expression.
  std::vector<StreamLvalItem> items;  ///< Ordered unpack target items.
};

/// @brief Assignable left-hand side target with resolved type metadata.
struct IrLvalue {
  /// Concrete lvalue target variant.
  std::variant<SignalLval, ArrayLval, LocalLval, ConcatLval, HvlIndexLval, ObjFieldLval,
               ArrayRefLval, StreamLval>
      target;
  uint32_t width = 1;                     ///< Target bit width.
  bool is_signed = false;                 ///< Target signedness.
  bool four_state = true;                 ///< True for 4-state targets.
  bool is_real = false;                   ///< True when target is `real`/`shortreal`.
  HvlKind hvl_kind = HvlKind::kNone;      ///< HVL handle category when assigning a handle.
  ClassId class_id = ClassId::Invalid();  ///< Target class ID for class-handle targets.
  std::optional<uint32_t> covergroup_id;  ///< Target covergroup ID.
  std::optional<uint32_t> enum_id;        ///< Target enum type ID.
};

// =============================================================================
// 2. Event Sensitivities & Procedural Statements
// =============================================================================

/// @brief Static event sensitivity item (`sig`, `posedge sig`, `negedge sig`, `edge sig`).
struct Sensitivity {
  SignalId signal = SignalId::Invalid();  ///< Observed signal identifier.
  IrEdge edge = IrEdge::kLevel;           ///< Edge or level transition trigger.
  std::shared_ptr<IrExpr> iff_expr;       ///< Optional IEEE §9.4.2.3 / §14.3 `iff` guard.
};

/// @brief Empty no-op statement (`;`).
struct NopStmt {};

/// @brief Sequential `begin ... end` statement block.
struct BlockIrStmt {
  std::string label;                       ///< Optional block name (for `disable label;`).
  std::vector<IrStmtPtr> stmts;            ///< Ordered child statements.
  std::vector<uint32_t> auto_local_slots;  ///< Automatic slots detached per activation (§9.3.2).
};

/// @brief Blocking (`=`) or non-blocking (`<=`) procedural assignment statement.
struct AssignIrStmt {
  bool non_blocking = false;    ///< True for NBA (`<=`), false for blocking.
  IrLvalue lhs;                 ///< Assignment target.
  IrExprPtr rhs;                ///< Assigned value expression.
  IrExprPtr intra_delay;        ///< Optional intra-assignment `#delay`.
  IrExprPtr intra_cycle_delay;  ///< Optional `##N` cycle delay (`cb.sig <= ##N`).
  SignalId intra_cycle_clk = SignalId::Invalid();  ///< Clock for intra-assignment `##N`.
  IrEdge intra_cycle_edge = IrEdge::kPosedge;      ///< Clock edge for intra-assignment `##N`.
};

/// @brief Procedural `force`/`release` (§10.6.2) or procedural `assign`/`deassign` (§10.6.1).
struct ForceReleaseIrStmt {
  /// @brief Procedural override operation kind.
  enum class Kind : uint8_t {
    kForce,     ///< `force lhs = rhs;`
    kRelease,   ///< `release lhs;`
    kAssign,    ///< Procedural continuous `assign lhs = rhs;`
    kDeassign,  ///< `deassign lhs;`
  };
  Kind kind = Kind::kForce;               ///< Override operation kind.
  SignalId signal = SignalId::Invalid();  ///< Target signal identifier.
  std::optional<BitSliceTarget> slice;    ///< Optional bit/part-select or struct-field slice.
  IrExprPtr rhs;                          ///< Driven expression for `kForce`/`kAssign`.
  std::vector<SignalId> rhs_reads;        ///< Signals read by `rhs` (for continuous re-eval).
};

/// @brief IEEE 1800-2023 §12.4.2 / §12.5.3 branch violation check qualifier.
enum class IrBranchQualifier : uint8_t {
  kNone = 0,  ///< Unqualified `if` / `case`.
  kUnique,    ///< `unique if` / `unique case` (overlap and no-match check).
  kUnique0,   ///< `unique0 if` / `unique0 case` (overlap check only).
  kPriority,  ///< `priority if` / `priority case` (no-match check only).
};

/// @brief Conditional `if (cond) then_branch [else else_branch]` statement.
struct IfIrStmt {
  IrBranchQualifier qualifier = IrBranchQualifier::kNone;  ///< Optional `unique`/`priority`.
  IrExprPtr cond;                                          ///< Condition expression.
  std::string cond_text;                                   ///< Pretty-printed source condition.
  IrStmtPtr then_branch;                                   ///< Taken branch statement.
  IrStmtPtr else_branch;                                   ///< Optional fallback branch statement.
};

/// @brief SystemVerilog `case` matching semantics (IEEE 1800-2023 §12.5).
enum class IrCaseKind : uint8_t {
  kCase,        ///< Exact 4-state `case` (`===`).
  kCasex,       ///< `casex` (`X` and `Z` bits are don't-cares on both sides).
  kCasez,       ///< `casez` (`Z` and `?` bits are don't-cares).
  kCaseInside,  ///< `case (...) inside` asymmetric wildcard / range matching.
};

/// @brief Single arm inside a `CaseIrStmt`.
struct CaseIrItem {
  bool is_default = false;          ///< True for the `default:` arm.
  std::vector<IrExprPtr> patterns;  ///< Comma-separated match expressions/ranges.
  IrStmtPtr body;                   ///< Arm body statement.
};

/// @brief Multi-way `case`/`casex`/`casez`/`case inside` statement.
struct CaseIrStmt {
  IrCaseKind kind = IrCaseKind::kCase;                     ///< Case matching semantics.
  IrBranchQualifier qualifier = IrBranchQualifier::kNone;  ///< Optional `unique`/`priority`.
  IrExprPtr selector;                                      ///< Selector expression.
  std::string selector_text;                               ///< Source selector text for evidence.
  std::vector<CaseIrItem> items;                           ///< Ordered case arms.
};

/// @brief Procedural `for (init; cond; step) body` loop.
struct ForIrStmt {
  std::vector<IrStmtPtr> init;  ///< Initialization statements.
  IrExprPtr cond;               ///< Loop continuation condition (null = always true).
  std::vector<IrStmtPtr> step;  ///< Per-iteration step statements.
  IrStmtPtr body;               ///< Loop body statement.
};

/// @brief Procedural `while (cond) body` or `do body while (cond);` loop.
struct WhileIrStmt {
  bool is_do_while = false;  ///< True for `do ... while`, false for `while`.
  IrExprPtr cond;            ///< Loop continuation predicate.
  IrStmtPtr body;            ///< Loop body statement.
};

/// @brief Procedural `repeat (count) body` loop.
struct RepeatIrStmt {
  IrExprPtr count;  ///< Iteration count evaluated once on entry.
  IrStmtPtr body;   ///< Loop body statement.
};

/// @brief Unbounded `forever body` loop.
struct ForeverIrStmt {
  IrStmtPtr body;  ///< Loop body statement.
};

/// @brief Time-delay control `#delay body` (or `#1step body`).
struct DelayIrStmt {
  IrExprPtr delay;       ///< Delay expression in scope time units (null when `is_step`).
  IrStmtPtr body;        ///< Statement executed after delay expires.
  bool is_step = false;  ///< True for IEEE 1800 §5.8 `#1step` (exact 1 global precision tick).
};

/// @brief Dynamic event sensitivity resolved at runtime (e.g. `@(vif.clk)`, `@(obj.ev)`).
struct DynamicSensitivity {
  IrExprPtr target_expr;             ///< Expression yielding signal/event/VIF handle.
  IrEdge edge = IrEdge::kLevel;      ///< Edge or level transition kind.
  std::string clocking_name;         ///< Non-empty for `@(vif.cb)` / `@(ifs[i].cb)` events.
  std::shared_ptr<IrExpr> iff_expr;  ///< Optional IEEE §9.4.2.3 `iff` guard expression.
};

/// @brief Procedural event control `@(...) body`.
struct EventWaitIrStmt {
  std::vector<Sensitivity> events;                 ///< Static signal event list.
  std::vector<DynamicSensitivity> dynamic_events;  ///< Dynamic handle/VIF event list.
  std::optional<uint32_t> sequence_monitor;        ///< IEEE §9.4.2.4 named sequence endpoint ID.
  IrStmtPtr body;                                  ///< Statement executed once an event fires.
};

/// @brief Level-sensitive `wait (cond) body` statement.
struct WaitCondIrStmt {
  IrExprPtr cond;  ///< Condition awaited until non-zero.
  IrStmtPtr body;  ///< Statement executed once `cond` holds.
};

/// @brief Procedural `task` or void `function` call statement.
struct TaskCallIrStmt {
  uint32_t subprogram_id = 0;                      ///< Target index into `SimDesign::subprograms`.
  bool preserve_this = false;                      ///< True for `super.new(...)`/`super.task(...)`.
  std::vector<IrExprPtr> args;                     ///< Positional arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Output/inout/ref writeback targets.
};

/// @brief Procedural `return [value];` statement.
struct ReturnIrStmt {
  IrExprPtr value;  ///< Optional return value expression (null for void/task return).
};

/// @brief Loop exit `break;` statement.
struct BreakIrStmt {};

/// @brief Loop next-iteration `continue;` statement.
struct ContinueIrStmt {};

/// @brief Built-in display, monitor, and severity system task kinds (IEEE 1800-2023 §20.10 / §21).
enum class DisplayKind : uint8_t {
  kDisplay,     ///< `$display`
  kWrite,       ///< `$write`
  kStrobe,      ///< `$strobe`
  kMonitor,     ///< `$monitor`
  kMonitorOn,   ///< `$monitoron`
  kMonitorOff,  ///< `$monitoroff`
  kInfo,        ///< `$info`
  kWarning,     ///< `$warning`
  kError,       ///< `$error`
  kFatal,       ///< `$fatal`
};

/// @brief Console output or severity messaging system task statement.
struct DisplayIrStmt {
  DisplayKind kind = DisplayKind::kDisplay;  ///< Task kind.
  std::vector<IrExprPtr> args;               ///< Format string and argument expressions.
};

/// @brief Memory file I/O task (`$readmemh`/`$readmemb`/`$writememh`/`$writememb`, §21.4).
struct ReadMemIrStmt {
  bool is_hex = true;                  ///< True for hex (`*memh`), false for binary (`*memb`).
  bool is_write = false;               ///< True for `$writemem*`, false for `$readmem*`.
  IrExprPtr filename_expr;             ///< File path string expression.
  ArrayId array = ArrayId::Invalid();  ///< Target/source unpacked memory array.
  IrExprPtr start_expr;                ///< Optional start address expression.
  IrExprPtr finish_expr;               ///< Optional end address expression.
};

/// @brief Simulation termination task (`$finish`, `$stop`, or `program` `$exit`).
struct FinishIrStmt {
  bool is_stop = false;  ///< True for `$stop`.
  bool is_exit = false;  ///< True for IEEE 1800 §24.7 `$exit` inside `program` blocks.
  IrExprPtr diag_level;  ///< Optional IEEE 1800 §20.2 diagnostic level expression (`0`/`1`/`2`).
};

/// @brief Assertion directive kind (IEEE 1800-2023 §16).
enum class AssertKind : uint8_t {
  kAssert,  ///< `assert`
  kAssume,  ///< `assume`
  kCover,   ///< `cover`
  kExpect,  ///< `expect`
};

/// @brief Immediate vs deferred assertion evaluation timing (IEEE 1800-2023 §16.4).
enum class AssertDeferKind : uint8_t {
  kImmediate = 0,  ///< Simple immediate assertion evaluated inline.
  kObserved,       ///< Observed deferred `assert #0` / `assume #0` / `cover #0`.
  kFinal,          ///< Final deferred `assert final` / `assume final` / `cover final`.
};

/// @brief Immediate or deferred procedural assertion statement.
struct AssertIrStmt {
  AssertKind kind = AssertKind::kAssert;                     ///< Directive kind.
  AssertDeferKind defer_kind = AssertDeferKind::kImmediate;  ///< Immediate vs deferred kind.
  ScopeId scope = ScopeId::Invalid();                        ///< Enclosing scope for reporting.
  std::string label;                                         ///< Optional assertion label.
  std::string cond_text;                                     ///< Source condition text.
  IrExprPtr cond;                                            ///< Boolean check expression.
  IrStmtPtr pass_stmt;                                       ///< Optional pass action block.
  IrStmtPtr fail_stmt;                                       ///< Optional `else` fail action block.
};

/// @brief IEEE 1800-2023 §20.11 Runtime Assertion Control Tasks (`$asserton`/`$assertoff`/etc.).
struct AssertControlIrStmt {
  IrExprPtr control_type;                 ///< IEEE Table 20-5 (1=Lock..11=VacuousOff).
  IrExprPtr assertion_type;               ///< IEEE Table 20-6 bitmask (Conc/Imm/ObsDef/FinDef/Exp).
  IrExprPtr directive_type;               ///< IEEE Table 20-7 bitmask (Assert/Cover/Assume/Expect).
  IrExprPtr levels;                       ///< Hierarchy depth (0=all, 1=target only, N=N levels).
  std::vector<std::string> target_paths;  ///< Resolved scope or assertion full paths (empty=all).
};

/// @brief IEEE 1800-2023 §16.17 procedural blocking `expect (property_spec) [pass] [else fail]`.
struct ExpectIrStmt {
  uint32_t assertion_id = 0;           ///< Index into `SimDesign::assertions` (`is_expect==true`).
  ScopeId scope = ScopeId::Invalid();  ///< Enclosing scope.
  std::string label;                   ///< Optional expect label.
  IrStmtPtr pass_stmt;                 ///< Optional pass action block.
  IrStmtPtr fail_stmt;                 ///< Optional fail action block.
};

/// @brief Concurrency join discipline for `fork ... join*` blocks (IEEE 1800-2023 §9.3.2).
enum class IrForkJoinKind : uint8_t {
  kJoin,      ///< `fork ... join` (wait for all branches).
  kJoinAny,   ///< `fork ... join_any` (wait for first completing branch).
  kJoinNone,  ///< `fork ... join_none` (spawn detached branches immediately).
};

/// @brief Parallel `fork ... join` / `join_any` / `join_none` block statement.
struct ForkIrStmt {
  IrForkJoinKind join_kind = IrForkJoinKind::kJoin;  ///< Join synchronization mode.
  std::vector<IrStmtPtr> branches;                   ///< Child branch statements.
};

/// @brief Procedural `wait fork;` synchronization statement.
struct WaitForkIrStmt {};

/// @brief Procedural `disable fork;` child-process termination statement.
struct DisableForkIrStmt {};

/// @brief Procedural `disable <block_name>;` named block termination statement.
struct DisableBlockIrStmt {
  std::string target_block;  ///< Name of the enclosing labeled block to exit.
};

/// @brief Task form of `$cast(dest, src)` dynamic type cast (IEEE 1800-2023 §6.24.2).
struct CastIrStmt {
  IrLvalue dest;                ///< Target lvalue receiving the cast value.
  IrExprPtr src;                ///< Source expression to check and convert.
  bool silent_on_fail = false;  ///< True for `void'($cast(dst, src))` (suppresses runtime error).
};

/// @brief File descriptor I/O system tasks (`$fclose`, `$fwrite`, `$fdisplay`, etc.).
struct FileIoIrStmt {
  /// @brief File I/O system task opcode.
  enum class Kind : uint8_t {
    kFclose,    ///< `$fclose(fd)`
    kFwrite,    ///< `$fwrite(fd, ...)`
    kFdisplay,  ///< `$fdisplay(fd, ...)`
    kFstrobe,   ///< `$fstrobe(fd, ...)`
    kFflush,    ///< `$fflush([fd])`
    kFscanf,    ///< `$fscanf(fd, ...)`
    kFgets,     ///< `$fgets(str, fd)`
    kFread,     ///< `$fread(mem, fd, ...)`
    kFerror,    ///< `$ferror(fd, str)`
  };
  Kind kind = Kind::kFdisplay;                     ///< File I/O operation kind.
  IrExprPtr fd_expr;                               ///< File descriptor / MCD expression.
  ArrayId array_target = ArrayId::Invalid();       ///< Target unpacked array for `$fread`.
  std::vector<IrExprPtr> args;                     ///< Positional arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Output targets for `$fscanf`/`$fgets`/etc.
};

/// @brief IEEE 1800-2023 §20.4.1 `$printtimescale`, §20.4.2 `$timeformat`, and `$sdf_annotate`.
struct TimeSysTaskIrStmt {
  /// @brief Timing / timescale utility system task opcode.
  enum class Kind : uint8_t {
    kPrintTimescale,  ///< `$printtimescale([scope])`
    kTimeFormat,      ///< `$timeformat(units, prec, suffix, min_width)`
    kSdfAnnotate,     ///< `$sdf_annotate(sdf_file, ...)`
  };
  Kind kind = Kind::kPrintTimescale;          ///< Utility task kind.
  ScopeId target_scope = ScopeId::Invalid();  ///< Resolved target scope (when applicable).
  std::vector<IrExprPtr> args;                ///< Positional arguments.
};

/// @brief Named event trigger statement (`-> ev;` or `->> [#delay] ev;`, §15.5.1).
struct TriggerEventIrStmt {
  bool non_blocking = false;                 ///< True for `->>`, false for immediate `->`.
  SignalId event_sig = SignalId::Invalid();  ///< Static event signal (`Invalid` if local/dynamic).
  std::optional<uint32_t> local_slot;        ///< Local variable slot holding event handle.
  IrExprPtr event_expr;                      ///< Dynamic event handle expression (`obj.ev`).
  IrExprPtr delay;                           ///< Optional delay for `->> #delay ev;`.
};

/// @brief Named event wait `@(ev) body` targeting a static or local event handle.
struct WaitEventHandleIrStmt {
  SignalId event_sig = SignalId::Invalid();  ///< Static event signal (`Invalid` if local).
  std::optional<uint32_t> local_slot;        ///< Local variable slot holding event handle.
  IrStmtPtr body;                            ///< Statement executed when the event triggers.
};

/// @brief IEEE 1800-2023 §15.5.4 `wait_order(e1, e2, ...) pass_stmt [else fail_stmt]`.
struct WaitOrderIrStmt {
  std::vector<IrExprPtr> events;  ///< Ordered list of event handle expressions.
  IrStmtPtr pass_stmt;            ///< Statement executed if events trigger strictly in order.
  IrStmtPtr fail_stmt;            ///< Statement executed if events trigger out of order.
};

/// @brief Statement form of an HVL handle method invocation (e.g. `q.push_back(v);`).
struct HvlMethodCallIrStmt {
  IrExprPtr receiver;                     ///< Receiver handle expression.
  std::optional<IrLvalue> receiver_lval;  ///< Receiver lvalue for mutating string/container.
  std::string method;                     ///< Method name to dispatch.
  std::vector<IrExprPtr> args;            ///< Positional arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Optional out/inout/ref lvalues.
};

/// @brief Clocking cycle delay statement `##cycles body` (IEEE 1800-2023 §14.11).
struct CycleDelayIrStmt {
  IrExprPtr cycles;                          ///< Number of clocking events to wait.
  SignalId clock_sig = SignalId::Invalid();  ///< Associated clocking signal.
  IrEdge clock_edge = IrEdge::kPosedge;      ///< Clocking event edge.
  IrStmtPtr body;                            ///< Statement executed after `cycles` edges.
};

/// @brief Statement form of `obj.randomize() [with { ... }]` / `std::randomize(...)`.
struct RandomizeIrStmt {
  RandomizeIrExpr expr;  ///< Underlying randomization expression payload.
};

/// @brief Setter form of `obj[.field].rand_mode(v)` / `obj[.cname].constraint_mode(v)`.
struct CrvModeIrStmt {
  bool is_constraint_mode = false;  ///< False for `rand_mode`, true for `constraint_mode`.
  IrExprPtr obj_expr;               ///< Target class object expression.
  std::string target_name;          ///< Empty = whole object; non-empty = field/constraint name.
  IrExprPtr value_expr;             ///< Boolean enable/disable expression.
};

/// @brief Coverage database system task (`$set_coverage_db_name` / `$load_coverage_db`).
struct CovDbIrStmt {
  bool is_load = false;  ///< `false` = `$set_coverage_db_name`, `true` = `$load_coverage_db`.
  IrExprPtr path_expr;   ///< Database file path string expression.
};

/// @brief IEEE 1800-2023 §7.12 in-place array ordering statement
/// (`sort`/`rsort`/`reverse`/`shuffle`).
struct ArrayMethodIrStmt {
  ArrayMethodKind kind = ArrayMethodKind::kSort;  ///< Ordering operation kind.
  ArrayId fixed_array = ArrayId::Invalid();       ///< Target fixed array (`Invalid` for HVL).
  IrExprPtr collection_expr;                      ///< Target HVL collection expression.
  HvlKind collection_kind = HvlKind::kNone;       ///< Kind of `collection_expr`.
  uint32_t elem_width = 32;                       ///< Element bit width.
  bool elem_signed = true;                        ///< Element signedness.
  bool elem_is_string = false;                    ///< True for `string` elements.
  uint32_t item_slot = 0;                         ///< Local slot bound to iterator `item`.
  uint32_t index_slot = 0;                        ///< Local slot bound to `item.index`.
  IrExprPtr with_expr;                            ///< Optional `with (key_expr)` projection.
};

/// @brief IEEE 1800-2023 §21.7 waveform dump control & transaction recording system tasks.
struct DumpControlIrStmt {
  /// @brief Dump control or transaction recording opcode.
  enum class Kind : uint8_t {
    kDumpFile,   ///< `$dumpfile(path)`
    kDumpVars,   ///< `$dumpvars([level[, scopes...]])`
    kDumpOff,    ///< `$dumpoff`
    kDumpOn,     ///< `$dumpon`
    kDumpLimit,  ///< `$dumplimit(bytes)`
    kDumpFlush,  ///< `$dumpflush`
    kTrBegin,    ///< `$svpp_tr_begin(stream, label)`
    kTrEnd,      ///< `$svpp_tr_end(id, status)`
  };
  Kind kind = Kind::kDumpVars;            ///< Dump control operation kind.
  IrExprPtr path_or_stream_expr;          ///< Filename (`$dumpfile`) or stream name (`$svpp_tr_*`).
  IrExprPtr level_or_limit_or_id_expr;    ///< Depth (`$dumpvars`), limit, or transaction ID.
  IrExprPtr label_or_status_expr;         ///< Label (`$svpp_tr_begin`) or status (`$svpp_tr_end`).
  std::vector<std::string> target_paths;  ///< Resolved scope or signal paths for `$dumpvars`.
};

/// @brief Discriminated union of all procedural statement IR node payloads.
using IrStmtVariant = std::variant<
    NopStmt, BlockIrStmt, AssignIrStmt, ForceReleaseIrStmt, IfIrStmt, CaseIrStmt, ForIrStmt,
    WhileIrStmt, RepeatIrStmt, ForeverIrStmt, DelayIrStmt, EventWaitIrStmt, WaitCondIrStmt,
    TaskCallIrStmt, ReturnIrStmt, BreakIrStmt, ContinueIrStmt, DisplayIrStmt, ReadMemIrStmt,
    FinishIrStmt, AssertIrStmt, AssertControlIrStmt, ExpectIrStmt, ForkIrStmt, WaitForkIrStmt,
    DisableForkIrStmt, DisableBlockIrStmt, CastIrStmt, FileIoIrStmt, TriggerEventIrStmt,
    WaitEventHandleIrStmt, WaitOrderIrStmt, HvlMethodCallIrStmt, CycleDelayIrStmt, RandomizeIrStmt,
    CrvModeIrStmt, CovDbIrStmt, ArrayMethodIrStmt, TimeSysTaskIrStmt, DumpControlIrStmt>;

/// @brief Immutable procedural statement IR node with source location.
struct IrStmt {
  IrStmtVariant node;                    ///< Concrete statement payload.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location for diagnostics/evidence/breakpoints.
};

}  // namespace svpp::ir
