// =============================================================================
// svpp/ir/expr.hpp — Immutable Expression IR Nodes (`IrExpr`)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Defines all value-producing expression IR nodes shared across `svpp_frontend`,
// `svpp_sim`, `svpp_wavedb`, and `svpp_query`, including packed/4-state
// arithmetic, slices, casts, system functions, HVL method/index reads, CRV
// `randomize()`, streaming pack, and `%p` format print descriptors.
//
// Re-exported by `svpp/ir/design.hpp`.
// =============================================================================

/// @file expr.hpp
/// @brief Expression IR operators, node variants, `%p` format metadata, and `IrExpr`.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/crv.hpp"
#include "svpp/ir/types.hpp"

namespace svpp::ir {

struct IrExpr;
struct IrStmt;
struct IrLvalue;

/// @brief Owning pointer to an immutable expression IR node.
using IrExprPtr = std::unique_ptr<IrExpr>;

/// @brief Owning pointer to an immutable statement IR node.
using IrStmtPtr = std::unique_ptr<IrStmt>;

/// @brief Unary expression operator kinds (IEEE 1800-2023 §11.4).
enum class IrUnaryOp : uint8_t {
  kPlus,     ///< Unary `+x`.
  kMinus,    ///< Unary `-x` (two's complement negation).
  kBitNot,   ///< Bitwise complement `~x`.
  kLogNot,   ///< Logical negation `!x`.
  kRedAnd,   ///< Reduction AND `&x`.
  kRedNand,  ///< Reduction NAND `~&x`.
  kRedOr,    ///< Reduction OR `|x`.
  kRedNor,   ///< Reduction NOR `~|x`.
  kRedXor,   ///< Reduction XOR `^x`.
  kRedXnor,  ///< Reduction XNOR `~^x` / `^~x`.
  kPostInc,  ///< Post-increment `x++`.
  kPreInc,   ///< Pre-increment `++x`.
  kPostDec,  ///< Post-decrement `x--`.
  kPreDec,   ///< Pre-decrement `--x`.
};

/// @brief Binary expression operator kinds (IEEE 1800-2023 §11.4).
enum class IrBinaryOp : uint8_t {
  kAdd,      ///< Addition `a + b`.
  kSub,      ///< Subtraction `a - b`.
  kMul,      ///< Multiplication `a * b`.
  kDiv,      ///< Division `a / b`.
  kMod,      ///< Modulo remainder `a % b`.
  kPow,      ///< Power `a ** b`.
  kBitAnd,   ///< Bitwise AND `a & b`.
  kBitOr,    ///< Bitwise OR `a | b`.
  kBitXor,   ///< Bitwise XOR `a ^ b`.
  kBitXnor,  ///< Bitwise XNOR `a ~^ b` / `a ^~ b`.
  kLogAnd,   ///< Short-circuit logical AND `a && b`.
  kLogOr,    ///< Short-circuit logical OR `a || b`.
  kEq,       ///< Logical equality `a == b` (4-state).
  kNeq,      ///< Logical inequality `a != b` (4-state).
  kCaseEq,   ///< Case equality `a === b` (2-state exact bit match).
  kCaseNeq,  ///< Case inequality `a !== b` (2-state).
  kWildEq,   ///< Wildcard equality `a ==? b`.
  kWildNeq,  ///< Wildcard inequality `a !=? b`.
  kLt,       ///< Less than `a < b`.
  kLe,       ///< Less than or equal `a <= b`.
  kGt,       ///< Greater than `a > b`.
  kGe,       ///< Greater than or equal `a >= b`.
  kShl,      ///< Logical left shift `a << b`.
  kShr,      ///< Logical right shift `a >> b`.
  kAShl,     ///< Arithmetic left shift `a <<< b`.
  kAShr,     ///< Arithmetic right shift `a >>> b`.
  kImplies,  ///< Logical implication `a -> b`.
  kIff,      ///< Logical equivalence `a <-> b`.
};

/// @brief Compile-time constant integral, unsized-fill, or IEEE-754 real literal.
struct ConstExpr {
  Logic4 value;                  ///< Constant bit value (or IEEE-754 `double` bits when `is_real`).
  bool is_unsized_fill = false;  ///< True for `'0`, `'1`, `'x`, `'z` (adapts to context width).
  Bit4 fill_bit = Bit4::kZero;   ///< Repeated bit value when `is_unsized_fill` is true.
  bool is_real = false;  ///< True for IEEE-754 `double` bit-pattern stored in 64-bit `value`.
};

/// @brief Compile-time string literal expression.
struct StringConstExpr {
  std::string value;  ///< Decoded UTF-8 / ASCII literal text.
};

/// @brief Read of a statically elaborated `SimSignal`.
struct SignalReadExpr {
  SignalId signal = SignalId::Invalid();  ///< Target packed signal or HVL handle signal.
};

/// @brief Indexed element read from a fixed-size unpacked `SimArray`.
struct ArrayReadExpr {
  ArrayId array = ArrayId::Invalid();  ///< Target unpacked array.
  std::vector<IrExprPtr> indices;      ///< One index expression per unpacked dimension.
};

/// @brief Read of an automatic/static local variable slot in the active execution frame.
struct LocalReadExpr {
  uint32_t slot = 0;        ///< Index into active function/task/block local frame.
  uint32_t width = 32;      ///< Bit width of the local variable.
  bool is_signed = true;    ///< True when local variable has signed semantics.
  bool four_state = false;  ///< True for 4-state local variables.
};

/// @brief Procedural assignment expression yielding the value stored in the target (§11.3.6).
struct AssignmentIrExpr {
  std::unique_ptr<IrLvalue> lhs;  ///< Target lvalue written as a side effect.
  IrExprPtr rhs;                  ///< Value expression assigned and yielded.
};

/// @brief Unary operator expression, including pre/post increment/decrement (§11.4.2).
struct UnaryIrExpr {
  IrUnaryOp op = IrUnaryOp::kPlus;        ///< Unary operator kind.
  IrExprPtr operand;                      ///< Operand expression.
  std::unique_ptr<IrLvalue> incdec_lval;  ///< Target lvalue for `x++`, `++x`, `x--`, `--x`.
};

/// @brief Binary operator expression.
struct BinaryIrExpr {
  IrBinaryOp op = IrBinaryOp::kAdd;  ///< Binary operator kind.
  IrExprPtr lhs;                     ///< Left-hand operand.
  IrExprPtr rhs;                     ///< Right-hand operand.
};

/// @brief Conditional ternary expression `cond ? then_expr : else_expr`.
struct TernaryIrExpr {
  IrExprPtr cond;       ///< Predicate expression.
  IrExprPtr then_expr;  ///< Expression evaluated when `cond` is true.
  IrExprPtr else_expr;  ///< Expression evaluated when `cond` is false.
};

/// @brief Bit-vector or string concatenation `{parts...}` (MSB-first).
struct ConcatIrExpr {
  std::vector<IrExprPtr> parts;  ///< Concatenated operand expressions from MSB to LSB.
};

/// @brief Replication expression `{count{parts...}}` (or dynamic `{dyn_count{str}}`).
struct ReplicateIrExpr {
  uint32_t count = 1;            ///< Static replication count.
  IrExprPtr dyn_count;           ///< Optional runtime replication count (IEEE 1800 §6.16.1).
  std::vector<IrExprPtr> parts;  ///< Inner concatenation elements repeated `count` times.
};

/// @brief IEEE 1800-2023 §11.9 tagged-union active tag check attached to a member slice.
struct TaggedMemberCheck {
  uint32_t tag_lsb = 0;    ///< Zero-based LSB of the union tag bits.
  uint32_t tag_width = 0;  ///< Bit width of the union tag field.
  uint32_t expected = 0;   ///< Expected tag value for the accessed union member.
  std::string member;      ///< Accessed member name for runtime error reporting.
};

/// @brief Bit-select or part-select on any expression (with optional dynamic LSB/index).
struct SliceIrExpr {
  IrExprPtr base;               ///< Base vector/struct expression being sliced.
  IrExprPtr lsb_expr;           ///< Normalized 0-based bit offset (if `raw_zero_based`) or raw idx.
  uint32_t width = 1;           ///< Constant slice width in bits.
  bool result_signed = false;   ///< True when the resulting slice is signed.
  int32_t base_lsb = 0;         ///< Base vector's declared LSB bound.
  bool base_descending = true;  ///< True for `[msb:lsb]` with `msb >= lsb`.
  bool raw_zero_based = false;  ///< True when `lsb_expr` is already 0-based (e.g. struct field).
  bool is_real = false;      ///< True when slicing a `real` field from a struct (e.g. `EEnet.V`).
  bool is_string = false;    ///< True when slicing a `string` field from an unpacked struct.
  int32_t index_offset = 0;  ///< Signed offset applied before LSB normalization (`-:`/`+:`).
  HvlKind hvl_kind = HvlKind::kNone;             ///< Container/handle kind for sliced struct field.
  bool four_state = true;                        ///< False for 2-state vectors (OOB/X yields 0).
  std::unique_ptr<TaggedMemberCheck> tag_check;  ///< Active tag check for tagged union reads.
};

/// @brief Static width, signedness, 2-state, real, or string cast expression.
struct CastIrExpr {
  uint32_t target_width = 0;          ///< Target width (`0` preserves operand width).
  std::optional<bool> target_signed;  ///< Optional target signedness override.
  bool to_real = false;               ///< Convert integral operand to IEEE-754 `real`.
  bool to_string = false;             ///< IEEE 1800-2023 §6.16 `string'(x)` cast.
  bool to_string_id = false;          ///< Intern a `string` operand into a 64-bit string pool ID.
  bool from_real_to_int = false;      ///< Round IEEE-754 `real` operand to integral value.
  bool to_two_state = false;          ///< Convert 4-state bits (`X`/`Z`) to 2-state `0`.
  bool self_determined_operand = false;  ///< Evaluate `operand` without `target_width` context.
  IrExprPtr operand;                     ///< Source operand expression.
};

/// @brief Single element or inclusive/tolerance range inside an `inside` expression (§11.4.13).
struct InsideIrRange {
  IrExprPtr low;   ///< Single value, inclusive range lower bound, or tolerance center.
  IrExprPtr high;  ///< Null for single value/wildcard; non-null for range or tolerance bound.
  bool is_tol_plus_minus = false;  ///< True for `[low +:- high]` absolute tolerance (§11.4.13.1).
  bool is_tol_plus_pct = false;    ///< True for `[low +:% high]` relative tolerance (§11.4.13.1).
};

/// @brief IEEE 1800-2023 §11.4.13 set membership expression (`val inside { ... }`).
struct InsideIrExpr {
  IrExprPtr value;                    ///< Value tested (null when used as a `case inside` pattern).
  std::vector<InsideIrRange> ranges;  ///< Set membership items and ranges.
};

/// @brief Event edge sensitivity qualifier (IEEE 1800-2023 §9.4.2).
enum class IrEdge : uint8_t {
  kLevel,    ///< Any value change (level-sensitive).
  kPosedge,  ///< Positive edge (`0->1`, `0->X/Z`, `X/Z->1`).
  kNegedge,  ///< Negative edge (`1->0`, `1->X/Z`, `X/Z->0`).
  kEdge,     ///< Either `posedge` or `negedge`.
};

/// @brief Built-in SystemVerilog system function kinds lowered to `SysFuncIrExpr`.
enum class SysFuncKind : uint8_t {
  kTime,             ///< `$time`
  kStime,            ///< `$stime`
  kSigned,           ///< `$signed(x)`
  kUnsigned,         ///< `$unsigned(x)`
  kClog2,            ///< `$clog2(x)`
  kBits,             ///< `$bits(x)`
  kOneHot,           ///< `$onehot(x)`
  kOneHot0,          ///< `$onehot0(x)`
  kCountOnes,        ///< `$countones(x)`
  kCountBits,        ///< `$countbits(x, ...)`
  kIsUnknown,        ///< `$isunknown(x)`
  kSformatf,         ///< `$sformatf(fmt, ...)`
  kCast,             ///< `$cast(dst, src)` function form
  kPast,             ///< `$past(x, ...)`
  kRose,             ///< `$rose(x, ...)`
  kFell,             ///< `$fell(x, ...)`
  kStable,           ///< `$stable(x, ...)`
  kChanged,          ///< `$changed(x, ...)`
  kProcessSelf,      ///< `process::self()`
  kFopen,            ///< `$fopen(path, mode)`
  kFeof,             ///< `$feof(fd)`
  kFgets,            ///< `$fgets(str, fd)`
  kFscanf,           ///< `$fscanf(fd, fmt, ...)`
  kGetCoverage,      ///< `$get_coverage()`
  kTestPlusargs,     ///< `$test$plusargs(prefix)`
  kValuePlusargs,    ///< `$value$plusargs(fmt, var)`
  kRandom,           ///< `$random([seed])`
  kUrandom,          ///< `$urandom([seed])`
  kUrandomRange,     ///< `$urandom_range(max[, min])`
  kRealtime,         ///< `$realtime`
  kItor,             ///< `$itor(n)`
  kRtoi,             ///< `$rtoi(r)`
  kRealToBits,       ///< `$realtobits(r)`
  kBitsToReal,       ///< `$bitstoreal(b)`
  kShortRealToBits,  ///< `$shortrealtobits(r)`
  kBitsToShortReal,  ///< `$bitstoshortreal(b)`
  kSin,              ///< `$sin(x)`
  kCos,              ///< `$cos(x)`
  kTan,              ///< `$tan(x)`
  kAsin,             ///< `$asin(x)`
  kAcos,             ///< `$acos(x)`
  kAtan,             ///< `$atan(x)`
  kAtan2,            ///< `$atan2(y, x)`
  kSinh,             ///< `$sinh(x)`
  kCosh,             ///< `$cosh(x)`
  kTanh,             ///< `$tanh(x)`
  kAsinh,            ///< `$asinh(x)`
  kAcosh,            ///< `$acosh(x)`
  kAtanh,            ///< `$atanh(x)`
  kExp,              ///< `$exp(x)`
  kLn,               ///< `$ln(x)`
  kLog10,            ///< `$log10(x)`
  kSqrt,             ///< `$sqrt(x)`
  kPow,              ///< `$pow(x, y)`
  kFloor,            ///< `$floor(x)`
  kCeil,             ///< `$ceil(x)`
  kHypot,            ///< `$hypot(x, y)`
  kDistUniform,      ///< `$dist_uniform(seed, start, end)`
  kDistNormal,       ///< `$dist_normal(seed, mean, std_dev)`
  kDistExponential,  ///< `$dist_exponential(seed, mean)`
  kDistPoisson,      ///< `$dist_poisson(seed, mean)`
  kDistChiSquare,    ///< `$dist_chi_square(seed, dof)`
  kDistT,            ///< `$dist_t(seed, dof)`
  kDistErlang,       ///< `$dist_erlang(seed, k, mean)`
  kSscanf,           ///< `$sscanf(str, fmt, ...)`
  kFseek,            ///< `$fseek(fd, offset, op)`
  kFtell,            ///< `$ftell(fd)`
  kRewind,           ///< `$rewind(fd)`
  kFgetc,            ///< `$fgetc(fd)`
  kUngetc,           ///< `$ungetc(c, fd)`
  kFread,            ///< `$fread(mem, fd, ...)`
  kFerror,           ///< `$ferror(fd, str)`
  kCoverageControl,  ///< `$coverage_control(...)`
  kCoverageGet,      ///< `$coverage_get(...)`
  kCoverageGetMax,   ///< `$coverage_get_max(...)`
  kCoverageMerge,    ///< `$coverage_merge(...)`
  kCoverageSave,     ///< `$coverage_save(...)`
  kSeqTriggered,     ///< `seq.triggered` endpoint query
  kTrBegin,          ///< `$svpp_tr_begin(...)` transaction start ID
  kSampled,          ///< `$sampled(x)`
  kSystem,           ///< `$system([cmd])` host shell command execution (IEEE 1800-2023 §20.18)
};

/// @brief Built-in system function call expression.
struct SysFuncIrExpr {
  SysFuncKind kind = SysFuncKind::kTime;           ///< System function opcode.
  std::vector<IrExprPtr> args;                     ///< Positional value arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Output/inout lvalue targets matching `args`.
  ArrayId array_target = ArrayId::Invalid();       ///< Unpacked array target for `$fread`.
  SignalId clock_sig = SignalId::Invalid();  ///< Clock for sampled-value functions (`$past`..).
  IrEdge clock_edge = IrEdge::kPosedge;      ///< Clock edge for sampled-value functions.
};

/// @brief User-defined SystemVerilog function or DPI-C import call expression.
struct FuncCallIrExpr {
  uint32_t subprogram_id = 0;                      ///< Index into `SimDesign::subprograms`.
  bool preserve_this = false;                      ///< True for `super.method(...)` base dispatch.
  std::vector<IrExprPtr> args;                     ///< Positional argument expressions.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Optional out/inout/ref writeback targets.
};

/// @brief Allocation expression (`new`, dynamic array `new[N]`,
/// class/mailbox/semaphore/covergroup).
struct HvlNewIrExpr {
  HvlKind kind = HvlKind::kNone;          ///< Handle kind being allocated.
  ClassId class_id = ClassId::Invalid();  ///< Target class ID for `kClassObject`.
  std::optional<uint32_t> covergroup_id;  ///< Target covergroup ID for `kCovergroup`.
  std::string inst_name;                  ///< Optional instance name metadata.
  IrExprPtr size_or_bound;                ///< Size/bound expression (`new[N]` or `mailbox(N)`).
  std::vector<IrExprPtr> args;            ///< Constructor or covergroup `new(...)` arguments.
  uint32_t elem_width = 64;               ///< Element bit width for dynamic arrays/queues.
  bool elem_signed = false;               ///< Element signedness for dynamic arrays/queues.
  bool elem_four_state = false;           ///< True if dynamic-array element type is 4-state (logic/integer/4-state packed struct).
  bool elem_is_string = false;            ///< True when dynamic array elements are `string`.
  bool elem_is_handle = false;            ///< True when dynamic array elements are HVL handles.
  HvlKind elem_kind = HvlKind::kNone;     ///< Nested container kind for multi-dim dynamic arrays.
  uint32_t elem_max_bound = 0;            ///< Inner queue bound + 1 for nested containers.
  std::vector<uint32_t> elem_handle_offsets;  ///< Embedded struct handle bit offsets per element.
  std::vector<HvlKind> elem_handle_kinds;     ///< Container kinds parallel to elem_handle_offsets.
  std::optional<Logic4> elem_default_val;     ///< Optional field-wise default element value.
  bool is_shallow_copy = false;               ///< True for IEEE 1800-2023 §8.12 `new src_obj`.
  uint64_t default_arg_mask = 0;              ///< Bit i set iff `args[i]` came from callee default.
  int32_t fixed_index_lo = 0;                 ///< Lowest declared index bound for fixed-dim arrays.
  bool fixed_index_descending = false;        ///< True when fixed-dim index range is descending.
};

/// @brief Method invocation expression on an HVL handle (class, string, queue, assoc array, etc.).
struct HvlMethodCallIrExpr {
  IrExprPtr receiver;                              ///< Receiver handle expression.
  std::string method;                              ///< Method name to dispatch.
  std::vector<IrExprPtr> args;                     ///< Positional arguments.
  std::vector<std::optional<IrLvalue>> arg_lvals;  ///< Optional out/inout/ref lvalues.
  uint64_t default_arg_mask = 0;  ///< Bit i set iff `args[i]` came from callee default.
  std::optional<uint32_t> static_subprogram_id;  ///< Non-virtual static dispatch target (§8.20).
};

/// @brief Indexed element read from a dynamic HVL container (queue, dyn array, assoc array,
/// string).
struct HvlIndexReadIrExpr {
  SignalId handle_sig = SignalId::Invalid();  ///< Static signal holding the container handle.
  std::optional<uint32_t> local_slot;         ///< Local variable slot holding the handle.
  IrExprPtr handle_expr;                      ///< Dynamic base handle expression (`obj.arr[i]`).
  HvlKind kind = HvlKind::kQueue;             ///< Container handle category.
  HvlKind elem_kind = HvlKind::kNone;         ///< Element handle kind after indexing.
  bool elem_is_real = false;                  ///< True when indexing a container of `real`.
  IrExprPtr key_expr;                         ///< Subscript/key expression.
};

/// @brief Field or clocking-signal read from a class object or virtual interface handle.
struct ObjFieldReadIrExpr {
  IrExprPtr obj_expr;            ///< Receiver class object or virtual interface expression.
  std::string field_name;        ///< Member property or interface signal name.
  bool preponed_sample = false;  ///< True when reading via a `clocking` block (`#1step`).
  uint64_t input_skew = 0;       ///< Positive clocking input skew `#N` (0 = `#1step` / `#0`).
  std::string clocking_name;     ///< Non-empty when sampling through a named `clocking` block.
};

/// @brief Reference to the current class instance handle (`this`).
struct ThisIrExpr {};

/// @brief Null handle literal (`null`).
struct NullIrExpr {};

/// @brief Queue end-index / unbounded sentinel (`$`).
struct DollarIrExpr {};

/// @brief Constant virtual-interface scope handle pointing to an elaborated interface instance.
struct ScopeHandleIrExpr {
  ScopeId interface_scope = ScopeId::Invalid();  ///< Target elaborated interface scope.
};

/// @brief Dynamic runtime index into an elaborated module/interface instance array (`ifs[i]`).
struct ScopeArrayIndexIrExpr {
  int32_t left = 0;                  ///< Declared left array bound.
  int32_t right = 0;                 ///< Declared right array bound.
  std::vector<ScopeId> elem_scopes;  ///< Elaborated scope IDs indexed by normalized offset.
  IrExprPtr index_expr;              ///< Runtime array index expression.
};

/// @brief `obj.randomize() [with { ... }]` or `std::randomize(vars...) [with { ... }]` (§18).
struct RandomizeIrExpr {
  bool is_std_randomize = false;                ///< True for scope `std::randomize(...)`.
  bool check_only = false;                      ///< True for `randomize(null)` check-only call.
  IrExprPtr receiver;                           ///< Target class object handle (null for `std::`).
  std::vector<std::string> only_fields;         ///< Explicit field subset for `randomize(a, b)`.
  std::vector<IrLvalue> std_targets;            ///< Target lvalues for `std::randomize(...)`.
  std::vector<std::string> std_target_names;    ///< Solver variable names matching `std_targets`.
  std::vector<RandFieldDecl> std_target_decls;  ///< Field descriptors for `std::randomize(...)`.
  std::optional<ConstraintBlockIR> inline_constraint;  ///< Optional `with { ... }` block.
  std::vector<std::pair<std::string, IrExprPtr>> captured_state;  ///< Captured outer variables.
};

/// @brief Query form of `obj.field.rand_mode()` / `obj.cname.constraint_mode()` (returns 0/1).
struct CrvModeIrExpr {
  bool is_constraint_mode = false;  ///< False for `rand_mode()`, true for `constraint_mode()`.
  IrExprPtr obj_expr;               ///< Target class object expression.
  std::string target_name;          ///< Target field or constraint block name.
};

/// @brief Static `cg_type::get_coverage()` query (IEEE 1800 §19.8).
struct CovTypeQueryIrExpr {
  std::string covergroup_type;  ///< Qualified covergroup type name.
};

/// @brief Single item in an IEEE 1800-2023 §11.4.14 streaming concatenation expression.
struct StreamIrItem {
  IrExprPtr expr;                            ///< Source value/collection expression.
  ArrayId fixed_array = ArrayId::Invalid();  ///< Non-invalid when streaming a fixed array.
  HvlKind hvl_kind = HvlKind::kNone;         ///< Container kind when streaming a dynamic array/q.
  uint32_t elem_width = 0;                   ///< Element bit width for streamed arrays.
  bool elem_is_string = false;               ///< True when streaming `string` elements.
};

/// @brief IEEE 1800-2023 §11.4.14 streaming pack expression (`{>>[S]{...}}` / `{<<[S]{...}}`).
struct StreamIrExpr {
  bool is_left = false;             ///< True for `{<< ...}` reverse slice order, false for `{>>}`.
  uint32_t slice_size = 1;          ///< Static slice width in bits (`1` when omitted).
  IrExprPtr slice_size_expr;        ///< Optional dynamic slice-size expression.
  std::vector<StreamIrItem> items;  ///< Ordered stream source items.
};

/// @brief IEEE 1800-2023 §7.12 array locator, reduction, and ordering method kind.
enum class ArrayMethodKind : uint8_t {
  kFind,            ///< `find`
  kFindIndex,       ///< `find_index`
  kFindFirst,       ///< `find_first`
  kFindFirstIndex,  ///< `find_first_index`
  kFindLast,        ///< `find_last`
  kFindLastIndex,   ///< `find_last_index`
  kUnique,          ///< `unique`
  kUniqueIndex,     ///< `unique_index`
  kMin,             ///< `min`
  kMax,             ///< `max`
  kSum,             ///< `sum`
  kProduct,         ///< `product`
  kAnd,             ///< `and`
  kOr,              ///< `or`
  kXor,             ///< `xor`
  kSort,            ///< `sort`
  kRsort,           ///< `rsort`
  kReverse,         ///< `reverse`
  kShuffle,         ///< `shuffle`
};

/// @brief IEEE 1800-2023 §7.12 array locator or reduction expression (`arr.find(x) with (...)`).
struct ArrayMethodIrExpr {
  ArrayMethodKind kind = ArrayMethodKind::kFind;  ///< Array method operation kind.
  ArrayId fixed_array = ArrayId::Invalid();       ///< Target fixed array (`Invalid` for HVL).
  IrExprPtr collection_expr;                      ///< Target HVL collection expression.
  HvlKind collection_kind = HvlKind::kNone;       ///< Kind of `collection_expr`.
  uint32_t elem_width = 32;                       ///< Element bit width.
  bool elem_signed = true;                        ///< Element signedness.
  bool elem_is_string = false;                    ///< True for `string` elements.
  bool index_is_string = false;                   ///< True for string-keyed associative arrays.
  uint32_t item_slot = 0;                         ///< Local slot bound to iterator `item`.
  uint32_t index_slot = 0;                        ///< Local slot bound to `item.index`.
  IrExprPtr with_expr;                            ///< Optional `with (expr)` predicate/key.
};

/// @brief Queue / dynamic-array assignment pattern or unpacked array concatenation.
struct CollectionLitIrExpr {
  HvlKind kind = HvlKind::kQueue;                  ///< Target collection kind.
  uint32_t elem_width = 32;                        ///< Element bit width.
  bool elem_signed = true;                         ///< Element signedness.
  bool elem_four_state = false;                    ///< Element 4-state flag.
  bool elem_is_string = false;                     ///< True for `string` elements.
  bool elem_is_handle = false;                     ///< True when elements store HVL handles.
  bool key_is_string = false;                      ///< True for string-keyed assoc literals.
  uint32_t key_width = 0;                          ///< Integral assoc key width (`0` = wildcard).
  bool key_signed = true;                          ///< Integral assoc key signedness.
  HvlKind elem_kind = HvlKind::kNone;              ///< Inner container kind for nested literals.
  std::vector<uint32_t> elem_handle_offsets;       ///< Embedded struct handle offsets per element.
  std::vector<HvlKind> elem_handle_kinds;          ///< Container kinds parallel to offsets.
  std::vector<std::optional<int64_t>> assoc_keys;  ///< Associative keys (`nullopt` = `default`).
  /// String associative keys (`nullopt` = `default`) used when `key_is_string` is true.
  std::vector<std::optional<std::string>> assoc_str_keys;
  bool is_concat = false;        ///< True when splicing collection operands.
  std::vector<IrExprPtr> elems;  ///< Element value expressions.
};

/// @brief Returns a non-owning pointer to `T` when @p v holds a non-null `std::unique_ptr<T>`.
/// @tparam T Boxed payload type stored as `std::unique_ptr<T>` inside @p Variant.
/// @tparam Variant `std::variant` type containing `std::unique_ptr<T>`.
/// @param v Variant instance to inspect.
/// @return Non-owning `const T*`, or `nullptr` if @p v holds another alternative or null.
template <typename T, typename Variant>
[[nodiscard]] const T* GetBoxedIf(const Variant& v) noexcept {
  if (const auto* p = std::get_if<std::unique_ptr<T>>(&v); p != nullptr) {
    return p->get();
  }
  return nullptr;
}

/// @brief Mutable overload returning `T*` when @p v holds a non-null `std::unique_ptr<T>`.
/// @tparam T Boxed payload type stored as `std::unique_ptr<T>` inside @p Variant.
/// @tparam Variant `std::variant` type containing `std::unique_ptr<T>`.
/// @param v Variant instance to inspect.
/// @return Non-owning `T*`, or `nullptr` if @p v holds another alternative or null.
template <typename T, typename Variant>
[[nodiscard]] T* GetBoxedIf(Variant& v) noexcept {
  if (auto* p = std::get_if<std::unique_ptr<T>>(&v); p != nullptr) {
    return p->get();
  }
  return nullptr;
}

/// @brief Discriminated union of all expression IR node payloads.
///
/// The four largest rare payloads (`RandomizeIrExpr`, `CollectionLitIrExpr`, `HvlNewIrExpr`,
/// `HvlMethodCallIrExpr`) are heap-boxed behind `std::unique_ptr` to keep `sizeof(IrExpr) <= 136`
/// on both libc++ (`sizeof(std::string) == 24`) and libstdc++ (`sizeof(std::string) == 32`).
using IrExprVariant =
    std::variant<ConstExpr, StringConstExpr, SignalReadExpr, ArrayReadExpr, LocalReadExpr,
                 UnaryIrExpr, BinaryIrExpr, TernaryIrExpr, ConcatIrExpr, ReplicateIrExpr,
                 SliceIrExpr, CastIrExpr, SysFuncIrExpr, FuncCallIrExpr,
                 std::unique_ptr<HvlNewIrExpr>, std::unique_ptr<HvlMethodCallIrExpr>,
                 HvlIndexReadIrExpr, ObjFieldReadIrExpr, ThisIrExpr, NullIrExpr, DollarIrExpr,
                 ScopeHandleIrExpr, ScopeArrayIndexIrExpr, std::unique_ptr<RandomizeIrExpr>,
                 CrvModeIrExpr, CovTypeQueryIrExpr, StreamIrExpr, ArrayMethodIrExpr,
                 std::unique_ptr<CollectionLitIrExpr>, InsideIrExpr, AssignmentIrExpr>;

/// @brief Recursive field layout retained for IEEE 1800-2023 §21.2.1.7 `%p` formatting.
struct PrintFieldInfo {
  std::string name;                        ///< Struct or tagged-union member name.
  uint32_t lsb_offset = 0;                 ///< Zero-based bit offset within packed payload.
  uint32_t width = 1;                      ///< Field width in bits.
  bool is_signed = false;                  ///< Signedness flag.
  bool four_state = true;                  ///< 4-state flag.
  bool is_real = false;                    ///< True for `real` fields.
  bool is_string = false;                  ///< True for `string` fields.
  bool is_void = false;                    ///< True for `void` tagged-union members.
  std::optional<uint32_t> enum_id;         ///< Optional enum type for symbolic name printing.
  std::vector<PrintFieldInfo> sub_fields;  ///< Nested struct/union field descriptors.
};

/// @brief Type metadata attached to `%p` format arguments (tagged unions, structs, enums, arrays).
struct FormatPrintInfo {
  /// @brief Aggregate/symbolic format category for `%p` rendering.
  enum class Kind : uint8_t {
    kTaggedUnion = 0,  ///< Tagged union (`tagged Member val`).
    kStruct,           ///< Packed or unpacked struct (`'{f1:v1, ...}`).
    kEnum,             ///< Enumerated value printed by member name.
    kFixedArray,       ///< Fixed-size unpacked array (`'{e0, e1, ...}`).
    kHvlContainer,     ///< Dynamic array, queue, or associative array.
  };
  Kind kind = Kind::kTaggedUnion;         ///< Aggregate kind.
  uint32_t tag_lsb = 0;                   ///< Bit LSB of tagged-union discriminator.
  uint32_t tag_width = 0;                 ///< Bit width of tagged-union discriminator.
  std::optional<uint32_t> enum_id;        ///< Enum definition ID for `kEnum`.
  ArrayId array_id = ArrayId::Invalid();  ///< Fixed array ID for `kFixedArray`.
  HvlKind hvl_kind = HvlKind::kNone;      ///< Container kind for `kHvlContainer`.
  bool elem_is_string = false;            ///< True when array/container elements are `string`.
  bool elem_is_real = false;              ///< True when array/container elements are `real`.
  std::optional<uint32_t> elem_enum_id;   ///< Enum type for array/container elements.
  std::vector<PrintFieldInfo> members;    ///< Ordered struct or tagged-union member metadata.
};

/// @brief Immutable expression IR node with source location and precomputed type hints.
struct IrExpr {
  IrExprVariant node;                             ///< Concrete expression payload.
  SourceLoc loc = SourceLoc::Unknown();           ///< Source location for diagnostics/evidence.
  uint32_t cached_width = 0;                      ///< Precomputed width (`0` = dynamic/uncached).
  bool cached_signed = false;                     ///< Precomputed self-determined signedness.
  std::unique_ptr<FormatPrintInfo> format_print;  ///< Attached metadata for `%p` formatting.
};

static_assert(sizeof(IrExpr) <= 136, "IrExpr size regression");
static constexpr size_t kLibstdcppStringDelta =
    (sizeof(std::string) < 32u) ? (32u - sizeof(std::string)) : 0u;
static_assert(sizeof(ObjFieldReadIrExpr) + 2u * kLibstdcppStringDelta <= 88u &&
                  sizeof(ConstExpr) <= 88u && sizeof(SysFuncIrExpr) <= 88u &&
                  sizeof(FuncCallIrExpr) <= 88u &&
                  sizeof(CrvModeIrExpr) + kLibstdcppStringDelta <= 88u &&
                  sizeof(CovTypeQueryIrExpr) + kLibstdcppStringDelta <= 88u &&
                  sizeof(StringConstExpr) + kLibstdcppStringDelta <= 88u,
              "IrExprVariant unboxed member exceeds 88B libstdc++ budget (IrExpr <= 136B)");

}  // namespace svpp::ir
