// =============================================================================
// svpp/ir/design.hpp — Format-Neutral Immutable Simulation IR (`SimDesign`)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_ir` is the strict architectural seam between the compiler frontend
// (`svpp_lang` + `svpp_frontend`) and the simulation/debug backends (`svpp_sim`,
// `svpp_wavedb`, `svpp_query`, `svpp_sc`, `svpp_vpi`, `svpp_dpi`):
//
//   svpp_lang (AST/Elab) ──► svpp_frontend ──► svpp_ir::SimDesign ──► svpp_sim
//                                                 │
//                                                 ├── Zero dependency on svpp_lang!
//                                                 ├── Dense uint32_t IDs everywhere
//                                                 └── Immutable after elaboration
//
// Because `SimDesign` is completely immutable once constructed, Taskflow worker
// threads in `svpp_sim` read it concurrently with zero synchronization overhead.
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/cov.hpp"
#include "svpp/ir/crv.hpp"
#include "svpp/ir/gate_switch.hpp"
#include "svpp/ir/gls_timing.hpp"

namespace svpp::ir {

// =============================================================================
// 1. Metadata & Dense Structural Declarations
// =============================================================================

struct TimescaleInfo {
  int32_t unit_exp = -9;
  int32_t precision_exp = -9;

  /// Computes `10^{diff}` clamped to `[1, 10^{15}]` for non-negative `diff`.
  [[nodiscard]] static constexpr uint64_t Pow10(int32_t diff) noexcept {
    if (diff <= 0) {
      return 1u;
    }
    uint64_t scale = 1u;
    const int32_t clamped = diff > 15 ? 15 : diff;
    for (int32_t i = 0; i < clamped; ++i) {
      scale *= 10u;
    }
    return scale;
  }

  /// Number of local precision steps (`10^{precision_exp}` s) per timeunit (`10^{unit_exp}` s).
  [[nodiscard]] constexpr uint64_t TicksPerUnit() const noexcept {
    return Pow10(unit_exp - precision_exp);
  }

  /// Number of global simulation ticks (`10^{global_prec_exp}` s) per this scope's timeunit.
  [[nodiscard]] constexpr uint64_t GlobalTicksPerUnit(int32_t global_prec_exp) const noexcept {
    return Pow10(unit_exp - global_prec_exp);
  }

  /// Number of global simulation ticks (`10^{global_prec_exp}` s) per this scope's precision step.
  [[nodiscard]] constexpr uint64_t GlobalTicksPerPrecisionStep(
      int32_t global_prec_exp) const noexcept {
    return Pow10(precision_exp - global_prec_exp);
  }
};

struct SourceFileInfo {
  uint32_t id = 0;
  std::string path;
  bool ip_protected = false;
};

/// IEEE 1735-2014 error-handling policy for diagnostics inside protected envelopes.
enum class IpErrorHandling : uint8_t {
  kRedact = 0,     ///< Redact source snippets & sensitive identifiers (default for protected IP).
  kHide = 1,       ///< Emit generic opaque error without line/column/detail.
  kDelegated = 2,  ///< Emit only the delegated error status with redacted source lines.
  kPlain = 3,      ///< Unredacted diagnostics (only when explicitly permitted by rights block).
};

/// IEEE 1735-2014 parsed rights block governing visibility & introspection of a protected scope.
struct IpProtectionRights {
  bool allow_waveform = false;  ///< Permit VCD/FST/WaveDb dumping of internal signals.
  bool allow_vpi = false;       ///< Permit VPI handle/value/name introspection of internals.
  bool allow_debug = false;     ///< Permit breakpoints, force/deposit, source-loc trace.
  IpErrorHandling error_handling = IpErrorHandling::kRedact;
  /// Explicitly visible port/signal names granted via `viewport = (object = "...")`.
  std::vector<std::string> viewport_signals;

  [[nodiscard]] bool IsViewportSignal(std::string_view local_name) const noexcept {
    for (const std::string& vp : viewport_signals) {
      if (vp == local_name || vp == "*") {
        return true;
      }
    }
    return false;
  }
};

struct StructFieldInfo {
  std::string name;
  uint32_t lsb_offset = 0;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  bool is_real = false;
};

/// Dynamic HVL handle category for simulation-only IEEE 1800-2023 types.
enum class HvlKind : uint8_t {
  kNone = 0,
  kEvent,
  kSemaphore,
  kMailbox,
  kQueue,
  kDynArray,
  kAssocArray,
  kString,
  kClassObject,
  kVirtualInterface,
  kProcess,
  kCovergroup,
  kFixedArrayRef,
};

struct SimEnumDef {
  uint32_t id = 0;
  std::string name;
  uint32_t width = 32;
  bool is_signed = true;
  std::vector<std::pair<std::string, Logic4>> members;
};

struct SimSignal {
  SignalId id = SignalId::Invalid();
  ScopeId scope = ScopeId::Invalid();
  std::string name;
  std::string full_path;
  uint32_t width = 1;
  int32_t msb = 0;
  int32_t lsb = 0;
  bool is_signed = false;
  bool four_state = true;
  NetKind net_kind = NetKind::kVar;
  HvlKind hvl_kind = HvlKind::kNone;
  ClassId class_id = ClassId::Invalid();
  std::optional<uint32_t> covergroup_id;
  std::optional<uint32_t> enum_id;
  bool hvl_key_is_string = false;  ///< For `kAssocArray`: true if keyed by `string`.
  ClassId hvl_key_class_id =
      ClassId::Invalid();                   ///< For `kAssocArray`: class key type if class-keyed.
  std::optional<uint32_t> hvl_key_enum_id;  ///< For `kAssocArray`: enum key type if enum-keyed.
  bool hvl_elem_is_string = false;  ///< For `kQueue`/`kDynArray`: true if element type is `string`.
  bool hvl_elem_is_real = false;    ///< For `kQueue`/`kDynArray`: true if element type is `real`.
  HvlKind hvl_elem_kind =
      HvlKind::kNone;  ///< Inner collection kind for nested `T arr[N][$]` / `T aa[K][$]`.
  uint32_t hvl_elem_width = 32;
  bool hvl_elem_signed = true;
  bool hvl_elem_four_state = false;
  uint32_t queue_capacity = 0;       ///< Declared upper bound plus one, zero if unbounded.
  uint32_t elem_queue_capacity = 0;  ///< Inner queue bound plus one for nested `T a[...][$:N]`.
  uint32_t fixed_array_size = 0;
  int64_t fixed_array_lo = 0;
  bool fixed_array_descending = false;
  bool is_port = false;
  bool is_input_port = false;
  bool is_inout = false;
  Logic4 init_val = Logic4::AllX(1);
  NetId backing_net = NetId::Invalid();  ///< Non-invalid when driven via multi-driver `SimNet`.
  std::vector<StructFieldInfo> struct_fields;
  SourceLoc loc = SourceLoc::Unknown();
  bool is_real = false;          ///< True for IEEE-754 `real`/`shortreal`/`realtime` variables.
  bool is_shortreal = false;     ///< True for 32-bit IEEE-754 `shortreal`.
  bool is_user_nettype = false;  ///< True for IEEE 1800-2023 §6.6.7 user-defined `nettype`.
  bool is_const = false;         ///< True for `const` variables / static const class properties.
  bool ip_protected = false;     ///< True if declared inside an IEEE 1735-2014 protected scope.
};

struct ArrayDimInfo {
  int32_t left = 0;
  int32_t right = 0;
  uint32_t count = 0;
};

struct SimArray {
  ArrayId id = ArrayId::Invalid();
  ScopeId scope = ScopeId::Invalid();
  std::string name;
  std::string full_path;
  uint32_t elem_width = 1;
  bool elem_signed = false;
  bool elem_four_state = true;
  HvlKind hvl_elem_kind = HvlKind::kNone;
  std::vector<ArrayDimInfo> dims;
  uint32_t total_elems = 0;
  Logic4 elem_init = Logic4::AllX(1);
  SourceLoc loc = SourceLoc::Unknown();
  bool ip_protected = false;  ///< True if declared inside an IEEE 1735-2014 protected scope.

  /// Converts a user SV index `idx` along dimension `dim_idx` into a 0-based
  /// normalized offset (`std::nullopt` if out of bounds).
  [[nodiscard]] std::optional<uint32_t> NormalizeIndex(size_t dim_idx, int64_t idx) const noexcept {
    if (dim_idx >= dims.size()) {
      return std::nullopt;
    }
    const ArrayDimInfo& d = dims[dim_idx];
    if (d.left <= d.right) {
      if (idx < d.left || idx > d.right) {
        return std::nullopt;
      }
      return static_cast<uint32_t>(idx - d.left);
    }
    if (idx > d.left || idx < d.right) {
      return std::nullopt;
    }
    return static_cast<uint32_t>(d.left - idx);
  }
};

struct NetDriverSlot {
  DriverId id = DriverId::Invalid();
  uint32_t bit_lsb = 0;  ///< Slice LSB on target net (`0` for full-net driver).
  uint32_t width = 1;    ///< Slice width on target net.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Multi-driver resolved net (IEEE 1800-2023 §6.6: `wire`/`tri`/`tri0`/`tri1` & UDN `nettype`).
struct SimNet {
  NetId id = NetId::Invalid();
  SignalId signal = SignalId::Invalid();
  NetKind kind = NetKind::kWire;
  uint32_t width = 1;
  bool is_real = false;                   ///< True for `wreal` or `nettype real`.
  std::optional<uint32_t> resolution_fn;  ///< IEEE §6.6.7 UDN `with <resolve_fn>` subprogram.
  std::vector<NetDriverSlot> drivers;
};

struct SimScope {
  ScopeId id = ScopeId::Invalid();
  ScopeId parent = ScopeId::Invalid();
  std::string name;
  std::string full_path;
  std::string module_name;
  TimescaleInfo timescale{};
  bool has_timescale = false;
  bool is_program = false;
  bool is_checker = false;
  bool ip_protected = false;       ///< True if elaborated from an IEEE 1735-2014 protected region.
  IpProtectionRights ip_rights{};  ///< Active IEEE 1735-2014 rights block when `ip_protected`.
  std::vector<ScopeId> children;
  std::vector<SignalId> signals;
  std::vector<ArrayId> arrays;
  std::vector<std::pair<std::string, Logic4>> localparams;
  std::unordered_map<std::string, uint32_t> subprograms;
};

// =============================================================================
// 2. Expression IR
// =============================================================================

struct IrExpr;
struct IrStmt;
using IrExprPtr = std::unique_ptr<IrExpr>;
using IrStmtPtr = std::unique_ptr<IrStmt>;

enum class IrUnaryOp : uint8_t {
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
  kPostInc,
  kPreInc,
  kPostDec,
  kPreDec,
};

enum class IrBinaryOp : uint8_t {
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
  kImplies,
  kIff,
};

struct ConstExpr {
  Logic4 value;
  bool is_unsized_fill = false;  ///< True for `'0`, `'1`, `'x`, `'z` (adapts to context width).
  Bit4 fill_bit = Bit4::kZero;
  bool is_real = false;  ///< True for IEEE-754 `double` bit-pattern stored in 64-bit `value`.
};

struct StringConstExpr {
  std::string value;
};

struct SignalReadExpr {
  SignalId signal = SignalId::Invalid();
};

struct ArrayReadExpr {
  ArrayId array = ArrayId::Invalid();
  std::vector<IrExprPtr> indices;
};

struct LocalReadExpr {
  uint32_t slot = 0;  ///< Index into active function/task/block local frame.
  uint32_t width = 32;
  bool is_signed = true;
  bool four_state = false;
};

/// A procedural assignment that yields the value stored in the target (§11.3.6).
struct AssignmentIrExpr {
  std::unique_ptr<struct IrLvalue> lhs;
  IrExprPtr rhs;
};

struct UnaryIrExpr {
  IrUnaryOp op = IrUnaryOp::kPlus;
  IrExprPtr operand;
  std::unique_ptr<struct IrLvalue> incdec_lval;  ///< For `x++`, `++x`, `x--`, `--x` (§11.4.2).
};

struct BinaryIrExpr {
  IrBinaryOp op = IrBinaryOp::kAdd;
  IrExprPtr lhs;
  IrExprPtr rhs;
};

struct TernaryIrExpr {
  IrExprPtr cond;
  IrExprPtr then_expr;
  IrExprPtr else_expr;
};

struct ConcatIrExpr {
  std::vector<IrExprPtr> parts;
};

struct ReplicateIrExpr {
  uint32_t count = 1;
  IrExprPtr dyn_count;  ///< Optional runtime replication count (IEEE 1800 §6.16.1 `{n{str}}`).
  std::vector<IrExprPtr> parts;
};

/// IEEE 1800-2023 §11.9. A member read requires the corresponding active tag.
struct TaggedMemberCheck {
  uint32_t tag_lsb = 0;
  uint32_t tag_width = 0;
  uint32_t expected = 0;
  std::string member;
};

/// Bit-select or part-select on any expression (with optional dynamic LSB/index).
struct SliceIrExpr {
  IrExprPtr base;
  IrExprPtr lsb_expr;  ///< Normalized 0-based bit offset (if `raw_zero_based`) or raw index.
  uint32_t width = 1;  ///< Constant slice width.
  bool result_signed = false;
  int32_t base_lsb = 0;         ///< Base vector's declared LSB.
  bool base_descending = true;  ///< True for `[msb:lsb]` with `msb >= lsb`.
  bool raw_zero_based =
      false;               ///< True when `lsb_expr` is already 0-based (e.g. packed struct field).
  bool is_real = false;    ///< True when slicing a `real` field from a struct (e.g. `EEnet.V`).
  bool is_string = false;  ///< True when slicing a `string` field from an unpacked struct.
  int32_t index_offset = 0;  ///< Signed offset applied before LSB normalization (for `-:`/`+:`).
  std::unique_ptr<TaggedMemberCheck> tag_check;  ///< Absent on ordinary slices and pattern tests.
};

struct CastIrExpr {
  uint32_t target_width = 0;  ///< `0` means preserve width (e.g. `signed'(x)`).
  std::optional<bool> target_signed;
  bool to_real = false;
  bool to_string = false;     ///< IEEE 1800-2023 §6.16 `string'(x)` integral/string -> string cast.
  bool to_string_id = false;  ///< Intern a `string` operand into a 64-bit string pool ID.
  bool from_real_to_int = false;
  bool to_two_state = false;  ///< True for 2-state target types (`bit`, `byte`, `int`, etc.).
  IrExprPtr operand;
};

/// Single element or inclusive range `[low:high]` inside an `inside` expression (§11.4.13).
struct InsideIrRange {
  IrExprPtr low;
  IrExprPtr high;  ///< Null for single expression/wildcard; non-null for `[low:high]`.
};

/// IEEE 1800-2023 §11.4.13 set membership expression (`val inside { ... }`).
struct InsideIrExpr {
  IrExprPtr value;  ///< Null when embedded as a `[low:high]` pattern inside `case (...) inside`.
  std::vector<InsideIrRange> ranges;
};

enum class IrEdge : uint8_t {
  kLevel,
  kPosedge,
  kNegedge,
  kEdge,
};

enum class SysFuncKind : uint8_t {
  kTime,
  kStime,
  kSigned,
  kUnsigned,
  kClog2,
  kBits,
  kOneHot,
  kOneHot0,
  kCountOnes,
  kCountBits,
  kIsUnknown,
  kSformatf,
  kCast,
  kPast,
  kRose,
  kFell,
  kStable,
  kChanged,
  kProcessSelf,
  kFopen,
  kFeof,
  kFgets,
  kFscanf,
  kGetCoverage,
  kTestPlusargs,
  kValuePlusargs,
  kRandom,
  kUrandom,
  kUrandomRange,
  // IEEE 1800-2023 §20.3.1 / §20.5 / §20.8 / §20.15 Real-Number Modeling & Math functions.
  kRealtime,
  kItor,
  kRtoi,
  kRealToBits,
  kBitsToReal,
  kShortRealToBits,
  kBitsToShortReal,
  kSin,
  kCos,
  kTan,
  kAsin,
  kAcos,
  kAtan,
  kAtan2,
  kSinh,
  kCosh,
  kTanh,
  kAsinh,
  kAcosh,
  kAtanh,
  kExp,
  kLn,
  kLog10,
  kSqrt,
  kPow,
  kFloor,
  kCeil,
  kHypot,
  kDistUniform,
  kDistNormal,
  kDistExponential,
  kDistPoisson,
  kDistChiSquare,
  kDistT,
  kDistErlang,
  kSscanf,
  kFseek,
  kFtell,
  kRewind,
  kFgetc,
  kUngetc,
  kFread,
  kFerror,
  kCoverageControl,
  kCoverageGet,
  kCoverageGetMax,
  kCoverageMerge,
  kCoverageSave,
  kSeqTriggered,
  kTrBegin,
  kSampled,
};

struct SysFuncIrExpr {
  SysFuncKind kind = SysFuncKind::kTime;
  std::vector<IrExprPtr> args;
  std::vector<std::optional<struct IrLvalue>> arg_lvals;
  ArrayId array_target = ArrayId::Invalid();  ///< Unpacked array target for `$fread(mem, fd, ...)`.
  SignalId clock_sig = SignalId::Invalid();   ///< Explicit/inferred clock for `$past`/`$rose`/etc.
  IrEdge clock_edge = IrEdge::kPosedge;
};

struct FuncCallIrExpr {
  uint32_t subprogram_id = 0;
  bool preserve_this = false;  ///< True for `super.method(...)` direct base dispatch.
  std::vector<IrExprPtr> args;
  /// Optional out/inout/ref writeback targets matching `args` by index.
  std::vector<std::optional<struct IrLvalue>> arg_lvals;
};

struct HvlNewIrExpr {
  HvlKind kind = HvlKind::kNone;
  ClassId class_id = ClassId::Invalid();
  std::optional<uint32_t> covergroup_id;
  std::string inst_name;
  IrExprPtr size_or_bound;
  std::vector<IrExprPtr> args;
  uint32_t elem_width = 64;
  bool elem_signed = false;
  bool elem_is_string = false;
  bool elem_is_handle = false;
  uint32_t elem_max_bound = 0;
  bool is_shallow_copy = false;  ///< True for IEEE 1800-2023 §8.12 shallow copy (`b = new a;`).
};

struct HvlMethodCallIrExpr {
  IrExprPtr receiver;
  std::string method;
  std::vector<IrExprPtr> args;
  std::vector<std::optional<struct IrLvalue>> arg_lvals;
};

struct HvlIndexReadIrExpr {
  SignalId handle_sig = SignalId::Invalid();
  std::optional<uint32_t> local_slot;
  IrExprPtr handle_expr;  ///< Optional dynamic base expression (e.g. `obj.arr[i]`).
  HvlKind kind = HvlKind::kQueue;
  HvlKind elem_kind =
      HvlKind::kNone;         ///< Kind after indexing, including process handles and nested queues.
  bool elem_is_real = false;  ///< True when indexing a dynamic array/queue of `real`.
  IrExprPtr key_expr;
};

struct ObjFieldReadIrExpr {
  IrExprPtr obj_expr;
  std::string field_name;
  bool preponed_sample = false;  ///< True when reading via a `clocking` block (`#1step`).
  uint64_t input_skew = 0;       ///< Positive clocking input skew `#N` (0 = `#1step` / `#0`).
  std::string clocking_name;     ///< Non-empty when sampling through a named `clocking` block.
};

struct ThisIrExpr {};
struct NullIrExpr {};
struct DollarIrExpr {};

struct ScopeHandleIrExpr {
  ScopeId interface_scope = ScopeId::Invalid();
};

/// Dynamic runtime index into an elaborated module/interface instance array (`ifs[i]`).
struct ScopeArrayIndexIrExpr {
  int32_t left = 0;
  int32_t right = 0;
  std::vector<ScopeId> elem_scopes;
  IrExprPtr index_expr;
};

/// `obj.randomize() [with { ... }]` or `std::randomize(vars...) [with { ... }]` (IEEE 1800 §18).
struct RandomizeIrExpr {
  bool is_std_randomize = false;
  bool check_only = false;
  IrExprPtr receiver;
  std::vector<std::string> only_fields;
  std::vector<struct IrLvalue> std_targets;
  std::vector<std::string> std_target_names;
  std::vector<RandFieldDecl> std_target_decls;
  std::optional<ConstraintBlockIR> inline_constraint;
  std::vector<std::pair<std::string, IrExprPtr>> captured_state;
};

/// Query form of `obj.field.rand_mode()` / `obj.cname.constraint_mode()` (returns 0/1).
struct CrvModeIrExpr {
  bool is_constraint_mode = false;
  IrExprPtr obj_expr;
  std::string target_name;
};

/// Static `cg_type::get_coverage()` query (IEEE 1800 §19.8).
struct CovTypeQueryIrExpr {
  std::string covergroup_type;
};

/// Single item in an IEEE 1800-2023 §11.4.14 streaming concatenation expression.
struct StreamIrItem {
  IrExprPtr expr;
  ArrayId fixed_array = ArrayId::Invalid();
  HvlKind hvl_kind = HvlKind::kNone;
  uint32_t elem_width = 0;
  bool elem_is_string = false;
};

/// IEEE 1800-2023 §11.4.14 streaming pack expression (`{>>[S]{...}}` / `{<<[S]{...}}`).
struct StreamIrExpr {
  bool is_left = false;
  uint32_t slice_size = 1;
  IrExprPtr slice_size_expr;
  std::vector<StreamIrItem> items;
};

/// IEEE 1800-2023 §7.12 array locator, reduction, and ordering method kind.
enum class ArrayMethodKind : uint8_t {
  kFind,
  kFindIndex,
  kFindFirst,
  kFindFirstIndex,
  kFindLast,
  kFindLastIndex,
  kUnique,
  kUniqueIndex,
  kMin,
  kMax,
  kSum,
  kProduct,
  kAnd,
  kOr,
  kXor,
  kSort,
  kRsort,
  kReverse,
  kShuffle,
};

/// IEEE 1800-2023 §7.12 array locator or reduction expression (`arr.find(x) with (x > 5)`).
struct ArrayMethodIrExpr {
  ArrayMethodKind kind = ArrayMethodKind::kFind;
  ArrayId fixed_array = ArrayId::Invalid();
  IrExprPtr collection_expr;
  HvlKind collection_kind = HvlKind::kNone;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_is_string = false;
  bool index_is_string = false;  ///< True for string-keyed associative arrays (`int aa[string]`).
  uint32_t item_slot = 0;
  uint32_t index_slot = 0;
  IrExprPtr with_expr;
};

/// Queue / dynamic-array assignment pattern or unpacked array concatenation.
struct CollectionLitIrExpr {
  HvlKind kind = HvlKind::kQueue;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_is_string = false;
  bool key_is_string = false;
  std::vector<std::optional<int64_t>> assoc_keys;  ///< nullopt denotes default.
  bool is_concat = false;  ///< Only concatenations splice collection operands into the result.
  std::vector<IrExprPtr> elems;
};

using IrExprVariant =
    std::variant<ConstExpr, StringConstExpr, SignalReadExpr, ArrayReadExpr, LocalReadExpr,
                 UnaryIrExpr, BinaryIrExpr, TernaryIrExpr, ConcatIrExpr, ReplicateIrExpr,
                 SliceIrExpr, CastIrExpr, SysFuncIrExpr, FuncCallIrExpr, HvlNewIrExpr,
                 HvlMethodCallIrExpr, HvlIndexReadIrExpr, ObjFieldReadIrExpr, ThisIrExpr,
                 NullIrExpr, DollarIrExpr, ScopeHandleIrExpr, ScopeArrayIndexIrExpr,
                 RandomizeIrExpr, CrvModeIrExpr, CovTypeQueryIrExpr, StreamIrExpr,
                 ArrayMethodIrExpr, CollectionLitIrExpr, InsideIrExpr, AssignmentIrExpr>;

/// Recursive field layout retained for IEEE 1800-2023 §21.2.1.7 `%p` formatting.
struct PrintFieldInfo {
  std::string name;
  uint32_t lsb_offset = 0;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  bool is_real = false;
  bool is_string = false;
  bool is_void = false;
  std::optional<uint32_t> enum_id;
  std::vector<PrintFieldInfo> sub_fields;
};

/// Type metadata attached to `%p` format arguments (tagged unions, structs, enums, arrays).
struct FormatPrintInfo {
  enum class Kind : uint8_t {
    kTaggedUnion = 0,
    kStruct,
    kEnum,
    kFixedArray,
    kHvlContainer,
  };
  Kind kind = Kind::kTaggedUnion;
  uint32_t tag_lsb = 0;
  uint32_t tag_width = 0;
  std::optional<uint32_t> enum_id;
  ArrayId array_id = ArrayId::Invalid();
  HvlKind hvl_kind = HvlKind::kNone;
  bool elem_is_string = false;
  bool elem_is_real = false;
  std::optional<uint32_t> elem_enum_id;
  std::vector<PrintFieldInfo> members;
};

struct IrExpr {
  IrExprVariant node;
  SourceLoc loc = SourceLoc::Unknown();
  uint32_t cached_width = 0;   ///< Precomputed self-determined width (`0` = dynamic/uncached).
  bool cached_signed = false;  ///< Precomputed self-determined signedness.
  std::unique_ptr<FormatPrintInfo> format_print;  ///< Attached for `%p` format arguments.
};

// =============================================================================
// 3. Lvalues & Statements
// =============================================================================

struct BitSliceTarget {
  IrExprPtr lsb_expr;  ///< Normalized 0-based bit offset (null = constant `const_lsb`).
  uint32_t const_lsb = 0;
  uint32_t width = 1;
  int32_t base_lsb = 0;
  bool base_descending = true;
  bool raw_zero_based = false;
};

struct SignalLval {
  SignalId signal = SignalId::Invalid();
  std::optional<BitSliceTarget> slice;
  uint64_t clocking_skew = 0;  ///< Non-zero when driving through a `clocking` block with `#N`.
  std::optional<uint32_t> clocking_block_id;  ///< Set when driving a direct clocking output.
};

struct ArrayLval {
  ArrayId array = ArrayId::Invalid();
  std::vector<IrExprPtr> indices;
  std::optional<BitSliceTarget> slice;
};

struct LocalLval {
  uint32_t slot = 0;
  uint32_t width = 32;
  bool is_signed = true;
  bool four_state = false;
  std::optional<BitSliceTarget> slice;
};

struct ConcatLval {
  std::vector<struct IrLvalue> parts;  ///< MSB-first elements.
};

struct HvlIndexLval {
  SignalId handle_sig = SignalId::Invalid();
  std::optional<uint32_t> local_slot;
  IrExprPtr handle_expr;  ///< Optional dynamic base expression (e.g. `obj.arr[i]`).
  HvlKind kind = HvlKind::kQueue;
  bool elem_is_real = false;  ///< True when indexing a dynamic array/queue of `real`.
  IrExprPtr key_expr;
  std::optional<BitSliceTarget> slice;  ///< Optional bit/part/struct-field slice on element.
};

struct ObjFieldLval {
  IrExprPtr obj_expr;
  std::string field_name;
  uint64_t clocking_skew = 0;  ///< Non-zero when driving through a `clocking` block.
  std::string clocking_name;   ///< Non-empty when driving through a named `clocking` block.
  std::optional<BitSliceTarget>
      slice;  ///< Optional bit/part/struct-field slice on class/VIF field.
};

/// Whole fixed-size unpacked array passed as a `ref` argument (`ref int arr[4]`).
struct ArrayRefLval {
  ArrayId array = ArrayId::Invalid();
};

/// Single target item inside a streaming unpack LHS (`{>>{a, q}} = src;`).
struct StreamLvalItem {
  std::unique_ptr<struct IrLvalue> lval;
  ArrayId fixed_array = ArrayId::Invalid();
  HvlKind hvl_kind = HvlKind::kNone;
  uint32_t elem_width = 0;
  bool elem_signed = false;
  bool elem_is_string = false;
};

/// IEEE 1800-2023 §11.4.14 streaming unpack LHS (`{<<8{a, b, c, d}} = word;`).
struct StreamLval {
  bool is_left = false;
  uint32_t slice_size = 1;
  IrExprPtr slice_size_expr;
  std::vector<StreamLvalItem> items;
};

struct IrLvalue {
  std::variant<SignalLval, ArrayLval, LocalLval, ConcatLval, HvlIndexLval, ObjFieldLval,
               ArrayRefLval, StreamLval>
      target;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  bool is_real = false;  ///< True when target is a `real` signal, local, or struct field.
  HvlKind hvl_kind = HvlKind::kNone;
  ClassId class_id = ClassId::Invalid();
  std::optional<uint32_t> covergroup_id;
  std::optional<uint32_t> enum_id;
};

struct Sensitivity {
  SignalId signal = SignalId::Invalid();
  IrEdge edge = IrEdge::kLevel;
  std::shared_ptr<IrExpr> iff_expr;  ///< Optional IEEE §9.4.2.3 / §14.3 `iff` event guard.
};

struct NopStmt {};

struct BlockIrStmt {
  std::string label;
  std::vector<IrStmtPtr> stmts;
  /// Automatic local slots declared in this block (detached per activation for §9.3.2 fork
  /// capture).
  std::vector<uint32_t> auto_local_slots;
};

struct AssignIrStmt {
  bool non_blocking = false;
  IrLvalue lhs;
  IrExprPtr rhs;
  IrExprPtr intra_delay;
  IrExprPtr intra_cycle_delay;  ///< Optional `##N` in `cb.sig <= ##N val;`.
  SignalId intra_cycle_clk = SignalId::Invalid();
  IrEdge intra_cycle_edge = IrEdge::kPosedge;
};

struct ForceReleaseIrStmt {
  enum class Kind : uint8_t { kForce, kRelease, kAssign, kDeassign };
  Kind kind = Kind::kForce;
  SignalId signal = SignalId::Invalid();
  std::optional<BitSliceTarget> slice;  ///< Optional bit/part-select or packed struct field slice.
  IrExprPtr rhs;
  std::vector<SignalId> rhs_reads;
};

enum class IrBranchQualifier : uint8_t {
  kNone = 0,
  kUnique,
  kUnique0,
  kPriority,
};

struct IfIrStmt {
  IrBranchQualifier qualifier = IrBranchQualifier::kNone;
  IrExprPtr cond;
  std::string cond_text;  ///< Pretty-printed source condition for branch provenance.
  IrStmtPtr then_branch;
  IrStmtPtr else_branch;
};

enum class IrCaseKind : uint8_t {
  kCase,
  kCasex,
  kCasez,
  kCaseInside,
};

struct CaseIrItem {
  bool is_default = false;
  std::vector<IrExprPtr> patterns;
  IrStmtPtr body;
};

struct CaseIrStmt {
  IrCaseKind kind = IrCaseKind::kCase;
  IrBranchQualifier qualifier = IrBranchQualifier::kNone;
  IrExprPtr selector;
  std::string selector_text;  ///< Pretty-printed source selector for branch provenance.
  std::vector<CaseIrItem> items;
};

struct ForIrStmt {
  std::vector<IrStmtPtr> init;
  IrExprPtr cond;
  std::vector<IrStmtPtr> step;
  IrStmtPtr body;
};

struct WhileIrStmt {
  bool is_do_while = false;
  IrExprPtr cond;
  IrStmtPtr body;
};

struct RepeatIrStmt {
  IrExprPtr count;
  IrStmtPtr body;
};

struct ForeverIrStmt {
  IrStmtPtr body;
};

struct DelayIrStmt {
  IrExprPtr delay;
  IrStmtPtr body;
  bool is_step = false;  ///< True for IEEE 1800 §5.8 `#1step` (exact 1 global precision tick).
};

struct DynamicSensitivity {
  IrExprPtr target_expr;
  IrEdge edge = IrEdge::kLevel;
  std::string clocking_name;  ///< Non-empty for `@(vif.cb)` / `@(ifs[i].cb)` clocking events.
  std::shared_ptr<IrExpr> iff_expr;  ///< Optional IEEE §9.4.2.3 `iff` guard expression.
};

struct EventWaitIrStmt {
  std::vector<Sensitivity> events;
  std::vector<DynamicSensitivity> dynamic_events;
  std::optional<uint32_t> sequence_monitor;  ///< IEEE §9.4.2.4 named sequence endpoint.
  IrStmtPtr body;
};

struct WaitCondIrStmt {
  IrExprPtr cond;
  IrStmtPtr body;
};

struct TaskCallIrStmt {
  uint32_t subprogram_id = 0;
  bool preserve_this = false;  ///< True for `super.new(...)` / `super.task(...)`.
  std::vector<IrExprPtr> args;
  std::vector<std::optional<IrLvalue>> arg_lvals;
};

struct ReturnIrStmt {
  IrExprPtr value;
};
struct BreakIrStmt {};
struct ContinueIrStmt {};

enum class DisplayKind : uint8_t {
  kDisplay,
  kWrite,
  kStrobe,
  kMonitor,
  kMonitorOn,
  kMonitorOff,
  kInfo,
  kWarning,
  kError,
  kFatal,
};

struct DisplayIrStmt {
  DisplayKind kind = DisplayKind::kDisplay;
  std::vector<IrExprPtr> args;
};

struct ReadMemIrStmt {
  bool is_hex = true;
  bool is_write = false;  ///< True for `$writememh`/`$writememb` (IEEE 1800-2023 §21.4).
  IrExprPtr filename_expr;
  ArrayId array = ArrayId::Invalid();
  IrExprPtr start_expr;
  IrExprPtr finish_expr;
};

struct FinishIrStmt {
  bool is_stop = false;
  bool is_exit = false;  ///< True for IEEE 1800 §24.7 `$exit` inside `program` blocks.
};

enum class AssertKind : uint8_t {
  kAssert,
  kAssume,
  kCover,
  kExpect,
};

enum class AssertDeferKind : uint8_t {
  kImmediate = 0,
  kObserved,  ///< `assert #0` / `assume #0` / `cover #0` (IEEE 1800 §16.4)
  kFinal,     ///< `assert final` / `assume final` / `cover final` (IEEE 1800 §16.4)
};

struct AssertIrStmt {
  AssertKind kind = AssertKind::kAssert;
  AssertDeferKind defer_kind = AssertDeferKind::kImmediate;
  ScopeId scope = ScopeId::Invalid();
  std::string label;
  std::string cond_text;
  IrExprPtr cond;
  IrStmtPtr pass_stmt;
  IrStmtPtr fail_stmt;
};

/// IEEE 1800-2023 §20.11 Runtime Assertion Control Tasks
/// (`$asserton`, `$assertoff`, `$assertkill`, `$assertpasson`, `$assertpassoff`,
///  `$assertfailon`, `$assertfailoff`, `$assertnonvacuouson`, `$assertvacuousoff`,
///  `$assertcontrol`).
struct AssertControlIrStmt {
  IrExprPtr control_type;    ///< IEEE Table 20-5 (1=Lock..11=VacuousOff)
  IrExprPtr assertion_type;  ///< IEEE Table 20-6 bitmask (1=Conc,2=Imm,4=ObsDef,8=FinDef,16=Expect)
  IrExprPtr directive_type;  ///< IEEE Table 20-7 bitmask (1=Assert,2=Cover,4=Assume,8=Expect)
  IrExprPtr levels;          ///< Hierarchy depth (0=all descendants, 1=target only, N=N levels)
  std::vector<std::string> target_paths;  ///< Resolved scope or assertion full paths (empty=all)
};

/// IEEE 1800-2023 §16.17 Procedural blocking `expect (property_spec) [pass] [else fail]`.
struct ExpectIrStmt {
  uint32_t assertion_id = 0;  ///< Index into `SimDesign::assertions` (`is_expect == true`).
  ScopeId scope = ScopeId::Invalid();
  std::string label;
  IrStmtPtr pass_stmt;
  IrStmtPtr fail_stmt;
};

enum class IrForkJoinKind : uint8_t {
  kJoin,
  kJoinAny,
  kJoinNone,
};

struct ForkIrStmt {
  IrForkJoinKind join_kind = IrForkJoinKind::kJoin;
  std::vector<IrStmtPtr> branches;
};

struct WaitForkIrStmt {};
struct DisableForkIrStmt {};
struct DisableBlockIrStmt {
  std::string target_block;
};
struct CastIrStmt {
  IrLvalue dest;
  IrExprPtr src;
  bool silent_on_fail = false;  ///< True for `void'($cast(dst, src))` (IEEE 1800-2023 §6.24.2).
};
struct FileIoIrStmt {
  enum class Kind : uint8_t {
    kFclose,
    kFwrite,
    kFdisplay,
    kFstrobe,
    kFflush,
    kFscanf,
    kFgets,
    kFread,
    kFerror,
  };
  Kind kind = Kind::kFdisplay;
  IrExprPtr fd_expr;
  ArrayId array_target = ArrayId::Invalid();
  std::vector<IrExprPtr> args;
  std::vector<std::optional<IrLvalue>> arg_lvals;
};

/// IEEE 1800-2023 §20.4.1 `$printtimescale`, §20.4.2 `$timeformat`, and IEEE 1497 `$sdf_annotate`.
struct TimeSysTaskIrStmt {
  enum class Kind : uint8_t {
    kPrintTimescale,
    kTimeFormat,
    kSdfAnnotate,
  };
  Kind kind = Kind::kPrintTimescale;
  ScopeId target_scope = ScopeId::Invalid();
  std::vector<IrExprPtr> args;
};

struct TriggerEventIrStmt {
  bool non_blocking = false;
  SignalId event_sig = SignalId::Invalid();
  std::optional<uint32_t> local_slot;
  IrExprPtr event_expr;  ///< Dynamic event handle expression (e.g. `m_events[obj].all_dropped`).
  IrExprPtr delay;       ///< Optional delay expression for `->> #delay ev;` (IEEE §15.5.1).
};

struct WaitEventHandleIrStmt {
  SignalId event_sig = SignalId::Invalid();
  std::optional<uint32_t> local_slot;
  IrStmtPtr body;
};

/// IEEE 1800-2023 §15.5.4 `wait_order(e1, e2, ...) pass_stmt [else fail_stmt]`.
struct WaitOrderIrStmt {
  std::vector<IrExprPtr> events;
  IrStmtPtr pass_stmt;
  IrStmtPtr fail_stmt;
};

struct HvlMethodCallIrStmt {
  IrExprPtr receiver;
  std::optional<IrLvalue> receiver_lval;
  std::string method;
  std::vector<IrExprPtr> args;
  std::vector<std::optional<IrLvalue>> arg_lvals;
};

struct CycleDelayIrStmt {
  IrExprPtr cycles;
  SignalId clock_sig = SignalId::Invalid();
  IrEdge clock_edge = IrEdge::kPosedge;
  IrStmtPtr body;
};

/// Statement form of `obj.randomize() [with { ... }]` / `std::randomize(...) [with { ... }]`.
struct RandomizeIrStmt {
  RandomizeIrExpr expr;
};

/// Setter form of `obj[.field].rand_mode(v)` / `obj[.cname].constraint_mode(v)`.
struct CrvModeIrStmt {
  bool is_constraint_mode = false;
  IrExprPtr obj_expr;
  std::string target_name;  ///< Empty = whole object; non-empty = specific field/constraint.
  IrExprPtr value_expr;
};

/// Coverage database system task (`$set_coverage_db_name` / `$load_coverage_db`).
struct CovDbIrStmt {
  bool is_load = false;  ///< `false` = `$set_coverage_db_name`, `true` = `$load_coverage_db`.
  IrExprPtr path_expr;
};

/// IEEE 1800-2023 §7.12 in-place array ordering statement (`sort`, `rsort`, `reverse`, `shuffle`).
struct ArrayMethodIrStmt {
  ArrayMethodKind kind = ArrayMethodKind::kSort;
  ArrayId fixed_array = ArrayId::Invalid();
  IrExprPtr collection_expr;
  HvlKind collection_kind = HvlKind::kNone;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_is_string = false;
  uint32_t item_slot = 0;
  uint32_t index_slot = 0;
  IrExprPtr with_expr;
};

/// IEEE 1800-2023 §21.7 waveform dump control & transaction recording system tasks
/// (`$dumpfile`, `$dumpvars`, `$dumpoff`, `$dumpon`, `$dumplimit`, `$dumpflush`,
///  `$svpp_tr_begin`, `$svpp_tr_end`).
struct DumpControlIrStmt {
  enum class Kind : uint8_t {
    kDumpFile,
    kDumpVars,
    kDumpOff,
    kDumpOn,
    kDumpLimit,
    kDumpFlush,
    kTrBegin,
    kTrEnd,
  };
  Kind kind = Kind::kDumpVars;
  IrExprPtr path_or_stream_expr;        ///< Filename (`$dumpfile`), stream name (`$svpp_tr_begin`).
  IrExprPtr level_or_limit_or_id_expr;  ///< Depth (`$dumpvars`), bytes (`$dumplimit`), ID
                                        ///< (`$svpp_tr_end`).
  IrExprPtr label_or_status_expr;       ///< Label (`$svpp_tr_begin`) or status (`$svpp_tr_end`).
  std::vector<std::string> target_paths;  ///< Resolved scope or signal paths for `$dumpvars`.
};

using IrStmtVariant = std::variant<
    NopStmt, BlockIrStmt, AssignIrStmt, ForceReleaseIrStmt, IfIrStmt, CaseIrStmt, ForIrStmt,
    WhileIrStmt, RepeatIrStmt, ForeverIrStmt, DelayIrStmt, EventWaitIrStmt, WaitCondIrStmt,
    TaskCallIrStmt, ReturnIrStmt, BreakIrStmt, ContinueIrStmt, DisplayIrStmt, ReadMemIrStmt,
    FinishIrStmt, AssertIrStmt, AssertControlIrStmt, ExpectIrStmt, ForkIrStmt, WaitForkIrStmt,
    DisableForkIrStmt, DisableBlockIrStmt, CastIrStmt, FileIoIrStmt, TriggerEventIrStmt,
    WaitEventHandleIrStmt, WaitOrderIrStmt, HvlMethodCallIrStmt, CycleDelayIrStmt, RandomizeIrStmt,
    CrvModeIrStmt, CovDbIrStmt, ArrayMethodIrStmt, TimeSysTaskIrStmt, DumpControlIrStmt>;

struct IrStmt {
  IrStmtVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

// =============================================================================
// 4. Subprograms, Processes & Top-Level `SimDesign`
// =============================================================================

enum class ArgDir : uint8_t {
  kInput,
  kOutput,
  kInout,
  kRef,
};

enum class DpiTypeKind : uint8_t {
  kVoid = 0,
  kInt32,
  kUint32,
  kInt64,
  kReal,
  kShortReal,
  kString,
  kLogicVec,
  kBitVec,
  kChandle,
  kLogicScalar,
  kBitScalar,
};

struct SubprogramArgMeta {
  std::string name;
  ArgDir dir = ArgDir::kInput;
  bool is_const = false;
  uint32_t local_slot = 0;
  uint32_t width = 32;
  bool is_signed = false;
  bool four_state = true;
  bool is_real = false;
  bool is_shortreal = false;
  bool is_open_array = false;
  DpiTypeKind dpi_type = DpiTypeKind::kInt32;
};

struct LocalSlotMeta {
  std::string name;
  uint32_t width = 32;
  bool is_signed = true;
  bool four_state = false;
  bool is_real = false;
  HvlKind hvl_kind = HvlKind::kNone;
  ClassId class_id = ClassId::Invalid();
  std::optional<uint32_t> covergroup_id;
  std::optional<uint32_t> enum_id;
  uint32_t hvl_elem_width = 32;
  bool hvl_elem_signed = true;
  bool hvl_elem_four_state = false;
  bool hvl_key_is_string = false;
  ClassId hvl_key_class_id = ClassId::Invalid();
  std::optional<uint32_t> hvl_key_enum_id;
  bool hvl_elem_is_string = false;
  bool hvl_elem_is_real = false;
  HvlKind hvl_elem_kind = HvlKind::kNone;
  uint32_t queue_capacity = 0;
  uint32_t elem_queue_capacity = 0;
  uint32_t fixed_array_size = 0;
  int64_t fixed_array_lo = 0;
  bool fixed_array_descending = false;
  Logic4 init_val = Logic4::Zero(32, true);
  std::string init_str;
  std::vector<uint32_t>
      embedded_handle_offsets;  ///< Bit LSBs of 64-bit string/handle struct fields.
};

struct ClassMemberAccess {
  bool is_local = false;
  bool is_protected = false;
  bool is_const = false;        ///< True for IEEE 1800-2023 §8.19 `const` class property.
  bool has_const_init = false;  ///< True for global `const` with declaration initializer.
  ClassId owner_class = ClassId::Invalid();
};

struct ClassFieldMeta {
  std::string name;
  uint32_t field_index = 0;
  uint32_t width = 32;
  bool is_signed = true;
  bool four_state = false;
  bool is_real = false;
  HvlKind hvl_kind = HvlKind::kNone;
  ClassId class_id = ClassId::Invalid();
  std::optional<uint32_t> enum_id;
  std::optional<uint32_t> covergroup_id;
  RandQualifier rand_qual = RandQualifier::kNone;
  bool is_array = false;
  bool is_dynamic_array = false;
  uint32_t queue_capacity = 0;
  uint32_t elem_queue_capacity = 0;
  uint32_t fixed_array_size = 0;
  int64_t fixed_array_lo = 0;
  bool fixed_array_descending = false;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool hvl_key_is_string = false;
  ClassId hvl_key_class_id = ClassId::Invalid();
  std::optional<uint32_t> hvl_key_enum_id;
  bool hvl_elem_is_string = false;
  HvlKind hvl_elem_kind = HvlKind::kNone;
  bool is_local = false;
  bool is_protected = false;
  bool is_const = false;        ///< True for IEEE 1800-2023 §8.19 `const` class property.
  bool has_const_init = false;  ///< True for global `const` with declaration initializer.
  ClassId owner_class = ClassId::Invalid();
  Logic4 init_val = Logic4::Zero(32, true);
  std::string init_str;
  bool init_new =
      false;  ///< True for inline `= new(...)` class/semaphore/mailbox field initializers.
  std::vector<uint32_t>
      embedded_handle_offsets;  ///< Bit LSBs of 64-bit string/handle struct fields.
};

struct SimClassDef {
  ClassId id = ClassId::Invalid();
  std::string name;
  bool is_virtual = false;
  bool is_interface_class = false;
  ClassId base_class = ClassId::Invalid();
  std::vector<ClassId> implemented_interfaces;
  std::vector<ClassFieldMeta> fields;
  std::unordered_map<std::string, uint32_t> field_index;
  std::unordered_map<std::string, SignalId> static_fields;
  std::unordered_map<std::string, ClassMemberAccess> static_field_access;
  std::unordered_map<std::string, uint32_t> static_methods;
  std::unordered_map<std::string, ClassMemberAccess> static_method_access;
  std::unordered_map<std::string, uint32_t> vtable;  ///< Method name -> `SubprogramId`.
  std::unordered_map<std::string, ClassMemberAccess> method_access;
  std::vector<std::string> unimplemented_pure_virtuals;
  std::optional<uint32_t> constructor_id;
};

struct SimClockingBlock {
  std::string name;
  ScopeId owner_scope = ScopeId::Invalid();
  SignalId clock_sig = SignalId::Invalid();
  IrEdge clock_edge = IrEdge::kPosedge;
  std::shared_ptr<IrExpr> iff_expr;  ///< Optional `clocking cb @(edge clk iff cond)`.
  bool is_default = false;
  uint64_t input_skew = 0;             ///< Default positive input skew (0 = `#1step` or `#0`).
  bool default_input_is_zero = false;  ///< True if `default input #0;` (Observed region).
  uint64_t output_skew = 0;            ///< Default positive output skew (`#0` = 0).
  std::unordered_map<std::string, SignalId> signals;
  std::unordered_map<std::string, uint64_t> input_skews;
  std::unordered_map<std::string, bool> input_is_zero_skew;
  std::unordered_map<std::string, uint64_t> output_skews;
};

struct SimSubprogram {
  uint32_t id = 0;
  std::string full_path;
  TimescaleInfo timescale{};
  bool has_timescale = false;
  bool is_task = false;
  bool is_automatic = false;
  bool returns_void = true;
  uint32_t return_slot = 0;  ///< Slot `0` holds implicit function-name return value.
  uint32_t return_width = 1;
  bool return_signed = false;
  bool return_four_state = true;
  bool return_is_real = false;
  bool return_is_shortreal = false;
  bool is_dpi_import = false;
  bool dpi_is_context = false;
  std::string dpi_c_name;
  ScopeId dpi_scope = ScopeId::Invalid();
  ScopeId owner_scope = ScopeId::Invalid();
  DpiTypeKind return_dpi_type = DpiTypeKind::kVoid;
  std::vector<SubprogramArgMeta> args;
  std::vector<LocalSlotMeta> locals;
  std::vector<IrStmtPtr> body;
  SourceLoc loc = SourceLoc::Unknown();
};

struct SimDpiExport {
  std::string c_name;
  std::string sv_name;
  uint32_t subprogram_id = 0;
  ScopeId scope = ScopeId::Invalid();
};

enum class SimProcessKind : uint8_t {
  kInitial,
  kFinal,
  kAlways,
  kAlwaysComb,
  kAlwaysFf,
  kAlwaysLatch,
  kContinuousAssign,
  kGatePrimitive,
};

enum class SimGateKind : uint8_t {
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

/// Continuous-assign or tri-state gate driver target into a `SimNet`.
struct NetDriverTarget {
  NetId net = NetId::Invalid();
  DriverId driver = DriverId::Invalid();
  uint32_t slice_lsb = 0;
  uint32_t width = 1;
};

struct GateEvalSpec {
  SimGateKind kind = SimGateKind::kBufif1;
  uint32_t width = 1;
  IrExprPtr data_expr;
  IrExprPtr ctrl_expr;  ///< For `bufif*` / `notif*` (scalar broadcast or per-bit vector).
  std::vector<IrExprPtr> extra_inputs;  ///< For multi-input `and`/`or`/`xor`/etc.
  std::optional<NetDriverTarget> net_target;
  std::optional<IrLvalue> direct_target;
};

struct SimProcess {
  ProcessId id = ProcessId::Invalid();
  ScopeId scope = ScopeId::Invalid();
  SimProcessKind kind = SimProcessKind::kInitial;
  bool is_reactive = false;  ///< True for `program` block processes (IEEE 1800 §4.4 / §24).
  std::vector<Sensitivity> sensitivity;
  std::vector<LocalSlotMeta> locals;  ///< Block-local automatic variables (e.g. `for (int i = 0)`).
  IrStmtPtr body;                     ///< Used by procedural processes & direct continuous assigns.
  IrExprPtr cont_rhs;                 ///< Used by net-driving continuous assigns.
  std::optional<NetDriverTarget> cont_net_target;
  std::optional<GateEvalSpec> gate_spec;
  std::vector<SignalId> read_signals;
  std::vector<ArrayId> read_arrays;
  std::vector<SignalId> write_signals;
  SourceLoc loc = SourceLoc::Unknown();
};

inline constexpr uint32_t kIrSvaUnbounded = 0xFFFF'FFFFu;

enum class SvaImplication : uint8_t {
  kNone = 0,
  kOverlap,     ///< `|->`
  kNonOverlap,  ///< `|=>`
};

struct SimSvaSeqStep {
  uint32_t min_delay = 0;
  uint32_t max_delay = 0;
  IrExprPtr expr;
};

struct SvaClockEvent {
  SignalId sig = SignalId::Invalid();
  IrEdge edge = IrEdge::kPosedge;
  [[nodiscard]] bool IsValid() const noexcept { return sig.IsValid(); }
  bool operator==(const SvaClockEvent&) const noexcept = default;
};

struct SvaLocalAssignIr {
  uint32_t local_slot = 0;
  std::optional<IrBinaryOp> compound_op;
  IrExprPtr rhs;
  IrStmtPtr call_stmt;  ///< Non-null for §16.11 sequence match-item subroutine calls.
};

enum class IrSvaRepeatKind : uint8_t {
  kNone = 0,
  kConsecutive,
  kGoto,
  kNonConsecutive,
};

struct SvaSeqNode;
using SvaSeqNodePtr = std::unique_ptr<SvaSeqNode>;

struct SvaSeqNode {
  enum class Kind : uint8_t {
    kBool,
    kConcat,
    kRepeat,
    kThroughout,
    kIntersect,
    kWithin,
    kAnd,
    kOr,
    kMatchItem,
    kClocked,
  };
  Kind kind = Kind::kBool;
  IrExprPtr expr;
  SvaSeqNodePtr lhs;
  SvaSeqNodePtr rhs;
  uint32_t min_val = 0;
  uint32_t max_val = 0;
  IrSvaRepeatKind repeat_kind = IrSvaRepeatKind::kNone;
  SvaClockEvent clock;
  std::vector<SvaLocalAssignIr> match_items;
};

struct SvaPropNode;
using SvaPropNodePtr = std::unique_ptr<SvaPropNode>;

struct SvaPropNode {
  enum class Kind : uint8_t {
    kSequence,
    kOverlapImpl,
    kNonOverlapImpl,
    kNot,
    kAnd,
    kOr,
    kImplies,
    kIfElse,
    kAcceptOn,
    kRejectOn,
    kSyncAcceptOn,
    kSyncRejectOn,
    kAlways,
    kSEventually,
    kEventually,
    kUntil,
    kSUntil,
    kUntilWith,
    kSUntilWith,
    kClocked,
  };
  Kind kind = Kind::kSequence;
  bool is_strong = false;
  bool has_range = false;
  uint32_t range_min = 0;
  uint32_t range_max = kIrSvaUnbounded;
  SvaSeqNodePtr seq;
  IrExprPtr cond;
  SvaPropNodePtr lhs;
  SvaPropNodePtr rhs;
  SvaClockEvent clock;
};

struct SimConcurrentAssert {
  uint32_t id = 0;
  std::string label;
  ScopeId scope = ScopeId::Invalid();
  AssertKind kind = AssertKind::kAssert;
  bool is_expect = false;  ///< True for §16.17 procedural `expect` (no auto-start per clock).
  SignalId clock_sig = SignalId::Invalid();
  IrEdge clock_edge = IrEdge::kPosedge;
  std::vector<SvaClockEvent> extra_clocks;  ///< Additional §16.13 multi-clock events.
  IrExprPtr disable_iff;
  std::vector<SignalId> disable_signals;
  std::vector<SignalId> async_abort_signals;
  SvaImplication implication = SvaImplication::kNone;
  std::vector<SimSvaSeqStep> antecedent;
  std::vector<SimSvaSeqStep> consequent;
  SvaPropNodePtr root_prop;
  SvaSeqNodePtr event_sequence;  ///< §9.4.2.4 endpoint monitor, no assertion outcomes.
  std::vector<LocalSlotMeta> local_vars;
  IrStmtPtr pass_stmt;
  IrStmtPtr fail_stmt;
  SourceLoc loc = SourceLoc::Unknown();
};

struct SimCoverpointRuntime {
  std::string name;
  uint32_t width = 32;
  bool is_signed = false;
  IrExprPtr expr;
  IrExprPtr iff_expr;
  std::vector<IrExprPtr> bin_iff_exprs;
};

struct SimCrossRuntime {
  std::string name;
  IrExprPtr iff_expr;
  std::vector<IrExprPtr> bin_iff_exprs;
};

struct SimCovergroup {
  uint32_t id = 0;
  std::string name;
  ScopeId owner_scope = ScopeId::Invalid();
  ClassId owner_class = ClassId::Invalid();
  CovergroupIR spec;
  std::vector<Sensitivity> event_sensitivity;
  std::vector<LocalSlotMeta> sample_arg_slots;
  std::vector<SimCoverpointRuntime> runtime_coverpoints;
  std::vector<SimCrossRuntime> runtime_crosses;
};

/// Immutable, dense-indexed design representation consumed by `svpp_sim` & `svpp_wavedb`.
struct SimDesign {
  TimescaleInfo timescale{};
  std::vector<SourceFileInfo> files;
  std::vector<SimScope> scopes;
  std::vector<SimSignal> signals;
  std::vector<SimArray> arrays;
  std::vector<SimNet> nets;
  std::vector<SimEnumDef> enums;
  std::vector<SimClassDef> classes;
  std::vector<ConstraintClassIR> constraint_classes;
  std::vector<SimCovergroup> covergroups;
  std::vector<SimClockingBlock> clockings;
  std::vector<SimSubprogram> subprograms;
  std::vector<SimDpiExport> dpi_exports;
  std::vector<SimConcurrentAssert> assertions;
  std::vector<SimProcess> processes;
  GlsTimingIR gls;
  GateSwitchIR gate_switch;

  std::unordered_map<std::string, SignalId> signal_by_path;
  std::unordered_map<std::string, ArrayId> array_by_path;
  std::unordered_map<std::string, ScopeId> scope_by_path;
  std::unordered_map<std::string, ClassId> class_by_name;
  std::unordered_map<std::string, uint32_t> covergroup_by_name;

  [[nodiscard]] std::optional<SignalId> FindSignal(std::string_view path) const {
    const auto it = signal_by_path.find(std::string(path));
    return it != signal_by_path.end() ? std::optional<SignalId>(it->second) : std::nullopt;
  }

  /// IEEE 1735-2014 visibility helpers (zero leakage when protected rights forbid access).
  [[nodiscard]] bool IsScopeProtected(ScopeId sc) const noexcept {
    return sc.IsValid() && sc.Index() < scopes.size() && scopes[sc.Index()].ip_protected;
  }
  [[nodiscard]] bool IsSignalWaveformAllowed(SignalId sid) const noexcept {
    if (!sid.IsValid() || sid.Index() >= signals.size()) {
      return false;
    }
    const SimSignal& s = signals[sid.Index()];
    if (!s.ip_protected || !s.scope.IsValid() || s.scope.Index() >= scopes.size()) {
      return true;
    }
    const SimScope& sc = scopes[s.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_waveform || sc.ip_rights.IsViewportSignal(s.name);
  }
  [[nodiscard]] bool IsSignalVpiAllowed(SignalId sid) const noexcept {
    if (!sid.IsValid() || sid.Index() >= signals.size()) {
      return false;
    }
    const SimSignal& s = signals[sid.Index()];
    if (!s.ip_protected || !s.scope.IsValid() || s.scope.Index() >= scopes.size()) {
      return true;
    }
    const SimScope& sc = scopes[s.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_vpi || sc.ip_rights.IsViewportSignal(s.name);
  }
  [[nodiscard]] bool IsSignalDebugAllowed(SignalId sid) const noexcept {
    if (!sid.IsValid() || sid.Index() >= signals.size()) {
      return false;
    }
    const SimSignal& s = signals[sid.Index()];
    if (!s.ip_protected || !s.scope.IsValid() || s.scope.Index() >= scopes.size()) {
      return true;
    }
    const SimScope& sc = scopes[s.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_debug || sc.ip_rights.IsViewportSignal(s.name);
  }
  [[nodiscard]] bool IsArrayWaveformAllowed(ArrayId aid) const noexcept {
    if (!aid.IsValid() || aid.Index() >= arrays.size()) {
      return false;
    }
    const SimArray& a = arrays[aid.Index()];
    if (!a.ip_protected || !a.scope.IsValid() || a.scope.Index() >= scopes.size()) {
      return true;
    }
    const SimScope& sc = scopes[a.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_waveform || sc.ip_rights.IsViewportSignal(a.name);
  }
  [[nodiscard]] bool IsArrayVpiAllowed(ArrayId aid) const noexcept {
    if (!aid.IsValid() || aid.Index() >= arrays.size()) {
      return false;
    }
    const SimArray& a = arrays[aid.Index()];
    if (!a.ip_protected || !a.scope.IsValid() || a.scope.Index() >= scopes.size()) {
      return true;
    }
    const SimScope& sc = scopes[a.scope.Index()];
    return !sc.ip_protected || sc.ip_rights.allow_vpi || sc.ip_rights.IsViewportSignal(a.name);
  }
  [[nodiscard]] bool IsScopeVpiAllowed(ScopeId sc) const noexcept {
    if (!sc.IsValid() || sc.Index() >= scopes.size()) {
      return true;
    }
    return !scopes[sc.Index()].ip_protected || scopes[sc.Index()].ip_rights.allow_vpi;
  }
  [[nodiscard]] bool IsScopeDebugAllowed(ScopeId sc) const noexcept {
    if (!sc.IsValid() || sc.Index() >= scopes.size()) {
      return true;
    }
    return !scopes[sc.Index()].ip_protected || scopes[sc.Index()].ip_rights.allow_debug;
  }
};

}  // namespace svpp::ir
