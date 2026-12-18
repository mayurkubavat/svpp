// =============================================================================
// svpp/ir/crv.hpp — Format-Neutral IEEE 1800-2023 §18 Constrained Random IR
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_ir/crv.hpp` defines a solver-agnostic, value-copyable intermediate
// representation for SystemVerilog constrained random verification (IEEE
// 1800-2023 §18):
//
//   svpp_lang (AST) ──► svpp_frontend ──► svpp::ir::ConstraintClassIR
//                                               │
//                                               ├── ZERO CRAVE/Z3/CUDD/Boost deps
//                                               ├── Pure C++23 (-fno-exceptions -fno-rtti)
//                                               └── Shared by svpp_sim + any ConstraintSolver
//
// Expressions inside constraints use an immutable `std::shared_ptr<const ConstraintExpr>`
// DAG so inline `randomize() with { ... }` constraints can be passed by value across
// the `sim::ConstraintSolver` boundary and independently evaluated by `svl`'s own
// IEEE 1800 differential soundness oracle.
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"

namespace svpp::ir {

/// Randomization qualifier on a class field (IEEE 1800-2023 §18.4).
enum class RandQualifier : uint8_t {
  kNone = 0,  ///< State variable (holds its current value during `randomize()`).
  kRand,      ///< Standard random variable (`rand`).
  kRandc,     ///< Cyclic-random variable (`randc`, IEEE §18.4.2, <= 16 bits).
};

/// Descriptor for a single randomizable or state field in a `ConstraintClassIR`.
struct RandFieldDecl {
  std::string name;
  uint32_t field_index = 0;
  uint32_t width = 32;
  bool is_signed = true;
  RandQualifier qual = RandQualifier::kNone;
  bool is_array = false;
  bool is_dynamic_array = false;
  uint32_t fixed_array_size = 0;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Distribution weight operator (IEEE 1800-2023 §18.5.4).
enum class DistWeightKind : uint8_t {
  kPerValue,  ///< `:=` — weight applied to every value in `[low:high]`.
  kPerRange,  ///< `:/` — weight divided evenly across `[low:high]`.
};

/// Constraint expression unary operators.
enum class CUnaryOp : uint8_t {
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
};

/// Constraint expression binary operators.
enum class CBinaryOp : uint8_t {
  kAdd,
  kSub,
  kMul,
  kDiv,
  kMod,
  kBitAnd,
  kBitOr,
  kBitXor,
  kBitXnor,
  kLogAnd,
  kLogOr,
  kImplies,  ///< `a -> b` (IEEE §18.5.6)
  kIff,      ///< `a <-> b` (IEEE §18.5.6)
  kEq,
  kNeq,
  kLt,
  kLe,
  kGt,
  kGe,
  kShl,
  kShr,
  kAShl,
  kAShr,
};

/// Constraint built-in system functions supported directly in solver IR.
enum class CSysFunc : uint8_t {
  kOneHot,
  kOneHot0,
  kCountOnes,
  kClog2,
  kSigned,
  kUnsigned,
};

struct ConstraintExpr;
using ConstraintExprPtr = std::shared_ptr<const ConstraintExpr>;

struct CConstExpr {
  Logic4 value = Logic4::Zero(32, true);
};

struct CVarRefExpr {
  std::string name;  ///< Field name, local/signal capture name, or `foreach` iterator.
  uint32_t width = 32;
  bool is_signed = true;
};

struct CArrayIndexExpr {
  std::string array_name;
  ConstraintExprPtr index;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  std::string field_suffix;  ///< Non-empty for object-array member access `arr[i].field`.
};

struct CArraySizeExpr {
  std::string array_name;  ///< `arr.size()`
};

/// Array reduction method inside a solver constraint (IEEE 1800-2023 §18.5.8.2).
enum class CArrayReduceOp : uint8_t {
  kSum,
  kProduct,
  kAnd,
  kOr,
  kXor,
};

struct CArrayReduceExpr {
  std::string array_name;
  CArrayReduceOp op = CArrayReduceOp::kSum;
  ConstraintExprPtr with_expr;  ///< Optional `with (expr)`; null reduces elements directly.
  std::string item_var;         ///< Iterator name (`"item"` or explicit `(x)`).
  std::string index_var;        ///< Synthetic iterator name bound to 0-based index `i`.
  uint32_t elem_width = 32;
  bool elem_signed = false;
  bool is_obj_array = false;  ///< True when `array_name` is an array of class handles.
};

struct CUnaryExpr {
  CUnaryOp op = CUnaryOp::kPlus;
  ConstraintExprPtr operand;
};

struct CBinaryExpr {
  CBinaryOp op = CBinaryOp::kAdd;
  ConstraintExprPtr lhs;
  ConstraintExprPtr rhs;
};

struct CTernaryExpr {
  ConstraintExprPtr cond;
  ConstraintExprPtr then_expr;
  ConstraintExprPtr else_expr;
};

struct CSliceExpr {
  ConstraintExprPtr base;
  uint32_t msb = 0;  ///< 0-based inclusive high bit index.
  uint32_t lsb = 0;  ///< 0-based inclusive low bit index.
};

struct CCastExpr {
  uint32_t target_width = 0;  ///< `0` preserves operand width.
  std::optional<bool> target_signed;
  ConstraintExprPtr operand;
};

struct CSysFuncExpr {
  CSysFunc kind = CSysFunc::kCountOnes;
  ConstraintExprPtr arg;
};

struct CInsideRange {
  ConstraintExprPtr low;
  ConstraintExprPtr high;          ///< Null for single value; non-null for `[low:high]`.
  bool is_tol_plus_minus = false;  ///< `[val +:- tol]` (IEEE §11.4.13)
  bool is_tol_plus_pct = false;    ///< `[val +:% pct]` (IEEE §11.4.13)
};

struct CInsideExpr {
  ConstraintExprPtr value;
  std::vector<CInsideRange> ranges;
};

using ConstraintExprVariant = std::variant<CConstExpr, CVarRefExpr, CArrayIndexExpr, CArraySizeExpr,
                                           CArrayReduceExpr, CUnaryExpr, CBinaryExpr, CTernaryExpr,
                                           CSliceExpr, CCastExpr, CSysFuncExpr, CInsideExpr>;

struct ConstraintExpr {
  ConstraintExprVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single entry inside `x dist { v := w, [a:b] :/ w }`.
struct DistItemIR {
  ConstraintExprPtr low;
  ConstraintExprPtr high;  ///< Null for single value.
  ConstraintExprPtr weight;
  DistWeightKind kind = DistWeightKind::kPerValue;
};

struct ConstraintItem;

struct ConstraintExprItem {
  ConstraintExprPtr expr;
  bool is_soft = false;
  bool is_disable_soft = false;  ///< IEEE 1800-2023 §18.5.14.2 `disable soft <ref>;`
};

struct DistConstraintItem {
  ConstraintExprPtr target;
  std::vector<DistItemIR> items;
  bool is_soft = false;
};

struct SolveOrderItem {
  std::vector<std::string> before;
  std::vector<std::string> after;
};

struct ImplicationConstraintItem {
  ConstraintExprPtr cond;
  std::vector<ConstraintItem> body;
};

struct IfElseConstraintItem {
  ConstraintExprPtr cond;
  std::vector<ConstraintItem> then_body;
  std::vector<ConstraintItem> else_body;
};

struct UniqueConstraintItem {
  std::vector<ConstraintExprPtr> targets;
};

struct ForeachConstraintItem {
  std::string array_name;
  std::string iter_var;
  std::vector<ConstraintItem> body;
};

using ConstraintItemVariant =
    std::variant<ConstraintExprItem, DistConstraintItem, SolveOrderItem, ImplicationConstraintItem,
                 IfElseConstraintItem, UniqueConstraintItem, ForeachConstraintItem>;

struct ConstraintItem {
  ConstraintItemVariant node;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Named (or inline `with {}`) constraint block (IEEE 1800-2023 §18.5).
struct ConstraintBlockIR {
  std::string name;
  bool is_soft = false;
  bool enabled_by_default = true;
  std::vector<ConstraintItem> items;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Complete randomization metadata for an elaborated SystemVerilog `class`.
struct ConstraintClassIR {
  ClassId class_id = ClassId::Invalid();
  std::string name;
  std::vector<RandFieldDecl> fields;
  std::vector<ConstraintBlockIR> constraints;
};

}  // namespace svpp::ir
