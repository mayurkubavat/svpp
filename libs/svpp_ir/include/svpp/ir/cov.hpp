// =============================================================================
// svpp/ir/cov.hpp — Format-Neutral IEEE 1800-2023 §19 Functional Coverage IR
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_ir/cov.hpp` defines a backend-agnostic, value-copyable intermediate
// representation for SystemVerilog functional coverage (IEEE 1800-2023 §19):
//
//   sv::syntax/sv::sema (AST) ──► svpp_frontend ──► svpp::ir::CovergroupIR
//                                                      │
//                                                      ├── ZERO FC4SC/SystemC/XML deps
//                                                      ├── Pure C++23 (-fno-exceptions -fno-rtti)
//                                                      └── Consumed by any sim::CoverageCollector
// =============================================================================

/// @file cov.hpp
/// @brief Backend-neutral IEEE 1800-2023 §19 functional coverage IR (`CovergroupIR`,
///        `CoverpointIR`, `BinSpecIR`, `CrossIR`).

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"

namespace svpp::ir {

/// @brief IEEE 1800-2023 §19.7 coverage instance/type options.
struct CoverageOptionsIR {
  std::optional<bool> per_instance;                 ///< `option.per_instance`
  std::optional<bool> merge_instances;              ///< `type_option.merge_instances`
  std::optional<uint32_t> weight;                   ///< `option.weight` / `type_option.weight`
  std::optional<uint32_t> goal;                     ///< `option.goal` / `type_option.goal`
  std::optional<uint32_t> at_least;                 ///< `option.at_least`
  std::optional<uint32_t> auto_bin_max;             ///< `option.auto_bin_max`
  std::optional<uint32_t> cross_num_print_missing;  ///< `option.cross_num_print_missing`
  std::optional<std::string> comment;               ///< `option.comment` / `type_option.comment`
  std::optional<std::string> name;                  ///< `option.name`
};

/// @brief Category of a coverpoint or cross bin specification (IEEE 1800-2023 §19.5.1–§19.5.4).
enum class BinKind : uint8_t {
  kExplicit,           ///< `bins b = { ... };`
  kArray,              ///< `bins b[] = { ... };`
  kFixedArray,         ///< `bins b[N] = { ... };`
  kDefault,            ///< `bins d = default;`
  kIgnore,             ///< `ignore_bins ig = { ... };`
  kIllegal,            ///< `illegal_bins il = { ... };`
  kTransition,         ///< `bins t = (a => b);`
  kTransitionArray,    ///< `bins t[] = (a => b);`
  kIgnoreTransition,   ///< `ignore_bins t = (a => b);`
  kIllegalTransition,  ///< `illegal_bins t = (a => b);`
  kDefaultSequence,    ///< `bins ds = default sequence;`
};

/// @brief Single integer value or closed interval `[low:high]` in a bin range list.
struct BinRangeIR {
  int64_t low = 0;                   ///< Lower bound (or single value when `!is_range`).
  int64_t high = 0;                  ///< Upper bound (inclusive when `is_range`).
  bool is_range = false;             ///< True for `[low:high]` range, false for single value.
  bool is_open_low = false;          ///< `[$:hi]` open lower bound.
  bool is_open_high = false;         ///< `[lo:$]` open upper bound.
  std::optional<Logic4> low_logic;   ///< Exact arbitrary-width / 4-state lower bound.
  std::optional<Logic4> high_logic;  ///< Exact arbitrary-width / 4-state upper bound.
};

/// @brief Repetition operator on a transition step (IEEE 1800-2023 §19.5.2).
enum class TransRepeatKind : uint8_t {
  kNone = 0,        ///< Single step occurrence.
  kConsecutive,     ///< `[* m]` or `[* m:n]` consecutive repetition.
  kGoto,            ///< `[-> m]` or `[-> m:n]` goto repetition.
  kNonConsecutive,  ///< `[= m]` or `[= m:n]` non-consecutive repetition.
};

/// @brief Single step in a transition sequence `(v1 => v2 [* 2:3] => v3)`.
struct TransStepIR {
  std::vector<BinRangeIR> values;                   ///< Matching value ranges for this step.
  TransRepeatKind repeat = TransRepeatKind::kNone;  ///< Optional repetition operator.
  uint32_t min_rep = 1;                             ///< Minimum repetition count.
  uint32_t max_rep = 1;                             ///< Maximum repetition count.
};

/// @brief Bitmask pattern `(sample & mask) == (value & mask)` for sparse `wildcard bins`.
struct WildcardPatternIR {
  uint64_t value = 0;  ///< Expected non-don't-care bit values.
  uint64_t mask = 0;   ///< Mask with `1` in care bit positions and `0` in `?`/`x`/`z` positions.
};

/// @brief Coverpoint bin declaration.
struct BinSpecIR {
  std::string name;                                   ///< Bin identifier.
  BinKind kind = BinKind::kExplicit;                  ///< Bin category.
  bool is_wildcard = false;                           ///< True for `wildcard bins`.
  bool has_iff = false;                               ///< True when a bin-level `iff` guard exists.
  uint32_t fixed_count = 0;                           ///< Non-zero for `bins b[N]`.
  std::vector<BinRangeIR> ranges;                     ///< Value ranges for non-transition bins.
  std::vector<WildcardPatternIR> wildcard_patterns;   ///< Bitmask patterns for `wildcard bins`.
  std::vector<std::vector<TransStepIR>> transitions;  ///< Transition sequences for `=>` bins.
  SourceLoc loc = SourceLoc::Unknown();               ///< Source location of the bin declaration.
};

/// @brief Coverpoint specification (IEEE 1800-2023 §19.5).
struct CoverpointIR {
  std::string name;                      ///< Coverpoint label or synthesized name.
  uint32_t width = 32;                   ///< Sample expression bit width.
  bool is_signed = false;                ///< Sample expression signedness.
  bool has_iff = false;                  ///< True when a coverpoint-level `iff` guard exists.
  std::vector<BinSpecIR> bins;           ///< Explicit, array, transition, ignore, and illegal bins.
  CoverageOptionsIR options;             ///< Instance-level options.
  CoverageOptionsIR type_options;        ///< Type-level options.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the coverpoint.
};

struct CrossSelectExpr;

/// @brief Shared immutable pointer to a cross bin select expression tree.
using CrossSelectExprPtr = std::shared_ptr<const CrossSelectExpr>;

/// @brief `binsof(cp[.bin]) [intersect { ranges }]` leaf (IEEE 1800-2023 §19.6.1).
struct CrossBinsofExpr {
  std::string coverpoint;                    ///< Referenced coverpoint name.
  std::string bin_name;                      ///< Specific bin name, or empty for entire coverpoint.
  bool has_intersect = false;                ///< True when `intersect { ... }` restricts values.
  std::vector<BinRangeIR> intersect_ranges;  ///< Ranges inside `intersect { ... }`.
};

/// @brief Logical negation `!operand` in a cross bin select expression.
struct CrossSelectNot {
  CrossSelectExprPtr operand;  ///< Negated child select expression.
};

/// @brief Binary `&&` or `||` combination in a cross bin select expression.
struct CrossSelectBinOp {
  /// @brief Cross select boolean operator.
  enum class Op : uint8_t {
    kAnd,  ///< Intersection `&&`.
    kOr,   ///< Union `||`.
  };
  Op op = Op::kAnd;        ///< Operator kind.
  CrossSelectExprPtr lhs;  ///< Left child select expression.
  CrossSelectExprPtr rhs;  ///< Right child select expression.
};

/// @brief Cross bin select expression node (`binsof`, `!`, `&&`, `||`).
struct CrossSelectExpr {
  /// Concrete select expression payload.
  std::variant<CrossBinsofExpr, CrossSelectNot, CrossSelectBinOp> node;
};

/// @brief Cross bin declaration (`bins`/`ignore_bins`/`illegal_bins` inside `cross`).
struct CrossBinSpecIR {
  std::string name;                      ///< Cross bin identifier.
  BinKind kind = BinKind::kIgnore;       ///< `kExplicit`, `kIgnore`, or `kIllegal`.
  bool has_iff = false;                  ///< True when a bin-level `iff` guard exists.
  CrossSelectExprPtr select;             ///< Boolean `binsof(...)` select expression tree.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the cross bin.
};

/// @brief Cross coverage specification (IEEE 1800-2023 §19.6).
struct CrossIR {
  std::string name;                      ///< Cross identifier.
  std::vector<std::string> coverpoints;  ///< Ordered participating coverpoint names.
  bool has_iff = false;                  ///< True when a cross-level `iff` guard exists.
  std::vector<CrossBinSpecIR> bins;      ///< Cross bin select specifications.
  CoverageOptionsIR options;             ///< Instance-level options.
  CoverageOptionsIR type_options;        ///< Type-level options.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the cross.
};

/// @brief Complete covergroup type specification (IEEE 1800-2023 §19.3).
struct CovergroupIR {
  std::string name;                       ///< Covergroup type name.
  CoverageOptionsIR options;              ///< Covergroup instance options.
  CoverageOptionsIR type_options;         ///< Covergroup type options.
  std::vector<CoverpointIR> coverpoints;  ///< Declared coverpoints.
  std::vector<CrossIR> crosses;           ///< Declared crosses.
  SourceLoc loc = SourceLoc::Unknown();   ///< Source location of the covergroup.
};

}  // namespace svpp::ir
