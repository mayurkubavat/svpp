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
//   sv::syntax/sv::sema (AST) ──► svpp_frontend ──► svpp::ir::ConstraintClassIR
//                                                      │
//                                                      ├── ZERO CRAVE/Z3/CUDD/Boost deps
//                                                      ├── Pure C++23 (-fno-exceptions -fno-rtti)
//                                                      └── Shared by svpp_sim + any
//                                                      ConstraintSolver
//
// Expressions inside constraints use an immutable `std::shared_ptr<const ConstraintExpr>`
// DAG so inline `randomize() with { ... }` constraints can be passed by value across
// the `sim::ConstraintSolver` boundary and independently evaluated by `sv++`'s own
// IEEE 1800 differential soundness oracle.
// =============================================================================

/// @file crv.hpp
/// @brief Solver-agnostic IEEE 1800-2023 §18 constrained random verification (CRV) IR.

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

/// @brief Randomization qualifier on a class field (IEEE 1800-2023 §18.4).
enum class RandQualifier : uint8_t {
  kNone = 0,  ///< State variable (holds its current value during `randomize()`).
  kRand,      ///< Standard random variable (`rand`).
  kRandc,     ///< Cyclic-random variable (`randc`, IEEE §18.4.2, <= 16 bits).
};

/// @brief Descriptor for a single randomizable or state field in a `ConstraintClassIR`.
struct RandFieldDecl {
  std::string name;                           ///< Field name.
  uint32_t field_index = 0;                   ///< Zero-based class field slot index.
  uint32_t width = 32;                        ///< Scalar bit width.
  bool is_signed = true;                      ///< Scalar signedness.
  RandQualifier qual = RandQualifier::kNone;  ///< `rand`/`randc`/state qualifier.
  bool is_array = false;                      ///< True for fixed/dynamic/queue array fields.
  bool is_dynamic_array = false;              ///< True for dynamic/queue array fields.
  uint32_t fixed_array_size = 0;         ///< Element count when `is_array && !is_dynamic_array`.
  int64_t fixed_array_lo = 0;            ///< Lowest declared index for fixed array fields.
  bool fixed_array_descending = false;   ///< True when fixed array range is descending.
  uint32_t elem_width = 32;              ///< Element bit width for array fields.
  bool elem_signed = true;               ///< Element signedness for array fields.
  SourceLoc loc = SourceLoc::Unknown();  ///< Declaration source location.
};

/// @brief Distribution weight operator (IEEE 1800-2023 §18.5.4).
enum class DistWeightKind : uint8_t {
  kPerValue,  ///< `:=` — weight applied to every value in `[low:high]`.
  kPerRange,  ///< `:/` — weight divided evenly across `[low:high]`.
};

/// @brief Constraint expression unary operators.
enum class CUnaryOp : uint8_t {
  kPlus,     ///< Unary `+x`.
  kMinus,    ///< Unary `-x`.
  kBitNot,   ///< Bitwise complement `~x`.
  kLogNot,   ///< Logical negation `!x`.
  kRedAnd,   ///< Reduction AND `&x`.
  kRedNand,  ///< Reduction NAND `~&x`.
  kRedOr,    ///< Reduction OR `|x`.
  kRedNor,   ///< Reduction NOR `~|x`.
  kRedXor,   ///< Reduction XOR `^x`.
  kRedXnor,  ///< Reduction XNOR `~^x`.
};

/// @brief Constraint expression binary operators.
enum class CBinaryOp : uint8_t {
  kAdd,      ///< Addition `+`.
  kSub,      ///< Subtraction `-`.
  kMul,      ///< Multiplication `*`.
  kDiv,      ///< Division `/`.
  kMod,      ///< Modulo `%`.
  kBitAnd,   ///< Bitwise AND `&`.
  kBitOr,    ///< Bitwise OR `|`.
  kBitXor,   ///< Bitwise XOR `^`.
  kBitXnor,  ///< Bitwise XNOR `~^`.
  kLogAnd,   ///< Logical AND `&&`.
  kLogOr,    ///< Logical OR `||`.
  kImplies,  ///< Implication `a -> b` (IEEE §18.5.6).
  kIff,      ///< Equivalence `a <-> b` (IEEE §18.5.6).
  kEq,       ///< Equality `==`.
  kNeq,      ///< Inequality `!=`.
  kLt,       ///< Less than `<`.
  kLe,       ///< Less than or equal `<=`.
  kGt,       ///< Greater than `>`.
  kGe,       ///< Greater than or equal `>=`.
  kShl,      ///< Logical left shift `<<`.
  kShr,      ///< Logical right shift `>>`.
  kAShl,     ///< Arithmetic left shift `<<<`.
  kAShr,     ///< Arithmetic right shift `>>>`.
};

/// @brief Constraint built-in system functions supported directly in solver IR.
enum class CSysFunc : uint8_t {
  kOneHot,     ///< `$onehot(x)`
  kOneHot0,    ///< `$onehot0(x)`
  kCountOnes,  ///< `$countones(x)`
  kClog2,      ///< `$clog2(x)`
  kSigned,     ///< `$signed(x)`
  kUnsigned,   ///< `$unsigned(x)`
};

struct ConstraintExpr;

/// @brief Shared immutable pointer to a constraint expression node.
using ConstraintExprPtr = std::shared_ptr<const ConstraintExpr>;

/// @brief One outer object-array indexing hop inside a nested CRV target path.
///
/// Models an indexed element selection `array_name[index]` (for example `obj_arr[i]` or flattened
/// multi-dimensional `grid[i * C + j]`) followed by an optional dotted member suffix
/// (`member_suffix`, for example `"sub.dyn_arr"` or `"cfg.vals"`).
struct CIndexedPathHop {
  std::string array_name;     ///< Array field name relative to the root or preceding hop.
  ConstraintExprPtr index;    ///< Normalized flat element index expression into `array_name`.
  std::string member_suffix;  ///< Optional dotted member path appended after indexing.
};

/// @brief Constant integral literal inside a constraint expression.
struct CConstExpr {
  Logic4 value = Logic4::Zero(32, true);  ///< Constant bit value.
};

/// @brief Variable or iterator reference inside a constraint expression.
struct CVarRefExpr {
  std::string name;       ///< Field name, local/signal capture name, or `foreach` iterator.
  uint32_t width = 32;    ///< Bit width of referenced variable.
  bool is_signed = true;  ///< Signedness of referenced variable.
};

/// @brief Array element access `arr[index]` (or `arr[index].field`) inside a constraint.
struct CArrayIndexExpr {
  std::string array_name;    ///< Array field name.
  ConstraintExprPtr index;   ///< Index expression.
  uint32_t elem_width = 32;  ///< Element (or member field) bit width.
  bool elem_signed = true;   ///< Element signedness.
  std::string field_suffix;  ///< Non-empty for object-array member access `arr[i].field`.
  std::vector<CIndexedPathHop> outer_hops = {};  ///< Optional outer object-array indexing hops.
};

/// @brief Dynamic array or queue length query `arr.size()` inside a constraint.
struct CArraySizeExpr {
  std::string array_name;                        ///< Target array field name.
  std::vector<CIndexedPathHop> outer_hops = {};  ///< Optional outer object-array indexing hops.
};

/// @brief Array reduction method inside a solver constraint (IEEE 1800-2023 §18.5.8.2).
enum class CArrayReduceOp : uint8_t {
  kSum,      ///< `arr.sum()`
  kProduct,  ///< `arr.product()`
  kAnd,      ///< `arr.and()`
  kOr,       ///< `arr.or()`
  kXor,      ///< `arr.xor()`
};

/// @brief Array reduction expression `arr.sum() [with (expr)]` inside a constraint.
struct CArrayReduceExpr {
  std::string array_name;                    ///< Target array field name.
  CArrayReduceOp op = CArrayReduceOp::kSum;  ///< Reduction operator.
  ConstraintExprPtr with_expr;  ///< Optional `with (expr)`; null reduces elements directly.
  std::string item_var;         ///< Iterator name (`"item"` or explicit `(x)`).
  std::string index_var;        ///< Synthetic iterator name bound to 0-based index `i`.
  uint32_t elem_width = 32;     ///< Element bit width.
  bool elem_signed = false;     ///< Element signedness.
  bool is_obj_array = false;    ///< True when `array_name` is an array of class handles.
};

/// @brief Unary operator constraint expression.
struct CUnaryExpr {
  CUnaryOp op = CUnaryOp::kPlus;  ///< Unary operator.
  ConstraintExprPtr operand;      ///< Operand expression.
};

/// @brief Binary operator constraint expression.
struct CBinaryExpr {
  CBinaryOp op = CBinaryOp::kAdd;  ///< Binary operator.
  ConstraintExprPtr lhs;           ///< Left operand expression.
  ConstraintExprPtr rhs;           ///< Right operand expression.
};

/// @brief Ternary conditional constraint expression `cond ? then_expr : else_expr`.
struct CTernaryExpr {
  ConstraintExprPtr cond;       ///< Predicate expression.
  ConstraintExprPtr then_expr;  ///< Value when `cond` is true.
  ConstraintExprPtr else_expr;  ///< Value when `cond` is false.
};

/// @brief Constant bit-range slice `base[msb:lsb]` inside a constraint expression.
struct CSliceExpr {
  ConstraintExprPtr base;  ///< Sliced base expression.
  uint32_t msb = 0;        ///< Zero-based inclusive high bit index.
  uint32_t lsb = 0;        ///< Zero-based inclusive low bit index.
};

/// @brief Static width or signedness cast inside a constraint expression.
struct CCastExpr {
  uint32_t target_width = 0;          ///< `0` preserves operand width.
  std::optional<bool> target_signed;  ///< Optional signedness override.
  ConstraintExprPtr operand;          ///< Operand expression.
};

/// @brief Built-in system function call inside a constraint expression.
struct CSysFuncExpr {
  CSysFunc kind = CSysFunc::kCountOnes;  ///< System function kind.
  ConstraintExprPtr arg;                 ///< Argument expression.
};

/// @brief Single value or interval `[low:high]` / tolerance range inside `CInsideExpr`.
struct CInsideRange {
  ConstraintExprPtr low;           ///< Value or lower bound expression.
  ConstraintExprPtr high;          ///< Null for single value; non-null for `[low:high]`.
  bool is_tol_plus_minus = false;  ///< `[val +:- tol]` (IEEE §11.4.13).
  bool is_tol_plus_pct = false;    ///< `[val +:% pct]` (IEEE §11.4.13).
};

/// @brief Set membership constraint expression `value inside { ranges... }`.
struct CInsideExpr {
  ConstraintExprPtr value;           ///< Tested expression.
  std::vector<CInsideRange> ranges;  ///< Allowed values and ranges.
};

/// @brief Runtime-bounded pure-function `for`-loop fold lowered for solver unrolling.
struct CLoopFoldExpr {
  std::string iter_var;          ///< Synthetic loop iterator variable name.
  uint32_t iter_width = 32;      ///< Bit width of the loop iterator variable.
  bool iter_signed = true;       ///< Signedness of the loop iterator variable.
  ConstraintExprPtr init_expr;   ///< Loop initializer expression.
  ConstraintExprPtr limit_expr;  ///< Loop termination bound expression.
  CBinaryOp cond_op =
      CBinaryOp::kLt;           ///< Canonical comparison (`kLt`, `kLe`, `kGt`, `kGe`, `kNeq`).
  bool cond_signed = true;      ///< Signedness of the loop termination comparison.
  uint32_t cmp_width = 32;      ///< Bit width of the loop termination comparison.
  ConstraintExprPtr step_expr;  ///< Signed additive step expression per iteration.
  std::string acc_var;          ///< Synthetic accumulator variable name for `body_expr`.
  uint32_t result_width = 32;   ///< Bit width of the folded accumulator result.
  bool result_signed = false;   ///< Signedness of the folded accumulator result.
  bool reverse_fold = false;    ///< True to fold right-to-left (first-match semantics).
  ConstraintExprPtr init_acc;   ///< Initial accumulator expression (0-iteration value).
  ConstraintExprPtr body_expr;  ///< Per-iteration expression referencing `iter_var`/`acc_var`.
  uint32_t max_iters = 1024;    ///< Maximum iteration count guard.
};

/// @brief Discriminated union of all constraint expression payloads.
using ConstraintExprVariant =
    std::variant<CConstExpr, CVarRefExpr, CArrayIndexExpr, CArraySizeExpr, CArrayReduceExpr,
                 CUnaryExpr, CBinaryExpr, CTernaryExpr, CSliceExpr, CCastExpr, CSysFuncExpr,
                 CInsideExpr, CLoopFoldExpr>;

/// @brief Immutable constraint expression node with source location.
struct ConstraintExpr {
  ConstraintExprVariant node;            ///< Concrete expression payload.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location for UNSAT diagnostics.
};

/// @brief Single entry inside `x dist { v := w, [a:b] :/ w }`.
struct DistItemIR {
  ConstraintExprPtr low;                            ///< Value or range lower bound.
  ConstraintExprPtr high;                           ///< Null for single value.
  ConstraintExprPtr weight;                         ///< Non-negative weight expression.
  DistWeightKind kind = DistWeightKind::kPerValue;  ///< `:=` or `:/`.
};

struct ConstraintItem;

/// @brief Boolean constraint expression item (hard, `soft`, or `disable soft`).
struct ConstraintExprItem {
  ConstraintExprPtr expr;        ///< Boolean constraint expression (or target for `disable soft`).
  bool is_soft = false;          ///< True for `soft expr;`.
  bool is_disable_soft = false;  ///< IEEE 1800-2023 §18.5.14.2 `disable soft <ref>;`.
};

/// @brief Weighted distribution constraint `target dist { items... };`.
struct DistConstraintItem {
  ConstraintExprPtr target;       ///< Constrained variable expression.
  std::vector<DistItemIR> items;  ///< Distribution weight entries.
  bool is_soft = false;           ///< True for `soft x dist { ... };`.
};

/// @brief Solve-ordering directive `solve before... before after...;` (§18.5.10).
struct SolveOrderItem {
  std::vector<std::string> before;  ///< Legacy variable names solved first.
  std::vector<std::string> after;   ///< Legacy variable names solved after `before`.
  std::vector<ConstraintExprPtr>
      before_exprs;  ///< Expression-bearing targets solved first (preferred when non-empty).
  std::vector<ConstraintExprPtr>
      after_exprs;  ///< Expression-bearing targets solved after `before_exprs`.
};

/// @brief Implication constraint block `cond -> { body... }` (§18.5.6).
struct ImplicationConstraintItem {
  ConstraintExprPtr cond;            ///< Guard condition expression.
  std::vector<ConstraintItem> body;  ///< Constraints active when `cond` holds.
};

/// @brief Conditional constraint block `if (cond) { then_body } [else { else_body }]` (§18.5.7).
struct IfElseConstraintItem {
  ConstraintExprPtr cond;                 ///< Guard condition expression.
  std::vector<ConstraintItem> then_body;  ///< Constraints active when `cond` holds.
  std::vector<ConstraintItem> else_body;  ///< Constraints active when `cond` is false.
};

/// @brief Uniqueness constraint `unique { targets... };` (§18.5.5).
struct UniqueConstraintItem {
  std::vector<ConstraintExprPtr> targets;  ///< Expressions required to take pairwise distinct vals.
};

/// @brief Iterative constraint `foreach (array_name[iter_var]) { body... }` (§18.5.8.1).
struct ForeachConstraintItem {
  std::string array_name;                   ///< Target array name (or `__fixed:<lo>:<sz>:<desc>`).
  std::string iter_var;                     ///< Loop index variable name.
  std::vector<ConstraintItem> body;              ///< Body constraints instantiated per element.
  std::vector<CIndexedPathHop> outer_hops = {};  ///< Optional outer object-array indexing hops.
};

/// @brief Discriminated union of all constraint block statement payloads.
using ConstraintItemVariant =
    std::variant<ConstraintExprItem, DistConstraintItem, SolveOrderItem, ImplicationConstraintItem,
                 IfElseConstraintItem, UniqueConstraintItem, ForeachConstraintItem>;

/// @brief Single statement inside a `ConstraintBlockIR` with source location.
struct ConstraintItem {
  ConstraintItemVariant node;            ///< Concrete constraint item payload.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location for UNSAT diagnostics.
};

/// @brief Named (or inline `with {}`) constraint block (IEEE 1800-2023 §18.5).
struct ConstraintBlockIR {
  std::string name;                      ///< Constraint block name (empty for inline `with {}`).
  bool is_soft = false;                  ///< True when entire block defaults to soft constraints.
  bool enabled_by_default = true;        ///< Initial `constraint_mode` state.
  std::vector<ConstraintItem> items;     ///< Ordered constraint items.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the constraint block.
};

/// @brief Complete randomization metadata for an elaborated SystemVerilog `class`.
struct ConstraintClassIR {
  ClassId class_id = ClassId::Invalid();       ///< Owning elaborated class identifier.
  std::string name;                            ///< Class name.
  std::vector<RandFieldDecl> fields;           ///< Randomizable and state field declarations.
  std::vector<ConstraintBlockIR> constraints;  ///< Member constraint blocks.
};

}  // namespace svpp::ir
