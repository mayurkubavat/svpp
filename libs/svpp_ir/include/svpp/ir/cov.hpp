// =============================================================================
// svpp/ir/cov.hpp — Format-Neutral IEEE 1800-2023 §19 Functional Coverage IR
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_ir/cov.hpp` defines a backend-agnostic, value-copyable intermediate
// representation for SystemVerilog functional coverage (IEEE 1800-2023 §19):
//
//   svpp_lang (AST) ──► svpp_frontend ──► svpp::ir::CovergroupIR
//                                              │
//                                              ├── ZERO FC4SC/SystemC/XML deps
//                                              ├── Pure C++23 (-fno-exceptions -fno-rtti)
//                                              └── Consumed by any sim::CoverageCollector
// =============================================================================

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

/// IEEE 1800-2023 §19.7 coverage instance/type options.
struct CoverageOptionsIR {
  std::optional<bool> per_instance;
  std::optional<bool> merge_instances;
  std::optional<uint32_t> weight;
  std::optional<uint32_t> goal;
  std::optional<uint32_t> at_least;
  std::optional<uint32_t> auto_bin_max;
  std::optional<uint32_t> cross_num_print_missing;
  std::optional<std::string> comment;
  std::optional<std::string> name;
};

/// Category of a coverpoint or cross bin specification (IEEE 1800-2023 §19.5.1–§19.5.4).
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

/// Single integer value or closed interval `[low:high]` in a bin range list.
struct BinRangeIR {
  int64_t low = 0;
  int64_t high = 0;
  bool is_range = false;
  bool is_open_low = false;          ///< `[$:hi]`
  bool is_open_high = false;         ///< `[lo:$]`
  std::optional<Logic4> low_logic;   ///< Exact arbitrary-width / 4-state lower bound.
  std::optional<Logic4> high_logic;  ///< Exact arbitrary-width / 4-state upper bound.
};

/// Repetition operator on a transition step (IEEE 1800-2023 §19.5.2).
enum class TransRepeatKind : uint8_t {
  kNone = 0,
  kConsecutive,     ///< `[* m]` or `[* m:n]`
  kGoto,            ///< `[-> m]` or `[-> m:n]`
  kNonConsecutive,  ///< `[= m]` or `[= m:n]`
};

/// Single step in a transition sequence `(v1 => v2 [* 2:3] => v3)`.
struct TransStepIR {
  std::vector<BinRangeIR> values;
  TransRepeatKind repeat = TransRepeatKind::kNone;
  uint32_t min_rep = 1;
  uint32_t max_rep = 1;
};

/// Bitmask pattern `(sample & mask) == (value & mask)` for sparse `wildcard bins`.
struct WildcardPatternIR {
  uint64_t value = 0;
  uint64_t mask = 0;
};

/// Coverpoint bin declaration.
struct BinSpecIR {
  std::string name;
  BinKind kind = BinKind::kExplicit;
  bool is_wildcard = false;
  bool has_iff = false;
  uint32_t fixed_count = 0;  ///< Non-zero for `bins b[N]`.
  std::vector<BinRangeIR> ranges;
  std::vector<WildcardPatternIR> wildcard_patterns;
  std::vector<std::vector<TransStepIR>> transitions;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Coverpoint specification (IEEE 1800-2023 §19.5).
struct CoverpointIR {
  std::string name;
  uint32_t width = 32;
  bool is_signed = false;
  bool has_iff = false;
  std::vector<BinSpecIR> bins;
  CoverageOptionsIR options;
  CoverageOptionsIR type_options;
  SourceLoc loc = SourceLoc::Unknown();
};

struct CrossSelectExpr;
using CrossSelectExprPtr = std::shared_ptr<const CrossSelectExpr>;

/// `binsof(cp[.bin]) [intersect { ranges }]` leaf (IEEE 1800-2023 §19.6.1).
struct CrossBinsofExpr {
  std::string coverpoint;
  std::string bin_name;  ///< Empty if targeting entire coverpoint.
  bool has_intersect = false;
  std::vector<BinRangeIR> intersect_ranges;
};

struct CrossSelectNot {
  CrossSelectExprPtr operand;
};

struct CrossSelectBinOp {
  enum class Op : uint8_t { kAnd, kOr };
  Op op = Op::kAnd;
  CrossSelectExprPtr lhs;
  CrossSelectExprPtr rhs;
};

struct CrossSelectExpr {
  std::variant<CrossBinsofExpr, CrossSelectNot, CrossSelectBinOp> node;
};

/// Cross bin declaration (`bins`/`ignore_bins`/`illegal_bins` inside `cross`).
struct CrossBinSpecIR {
  std::string name;
  BinKind kind = BinKind::kIgnore;  ///< `kExplicit`, `kIgnore`, or `kIllegal`.
  bool has_iff = false;
  CrossSelectExprPtr select;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Cross coverage specification (IEEE 1800-2023 §19.6).
struct CrossIR {
  std::string name;
  std::vector<std::string> coverpoints;
  bool has_iff = false;
  std::vector<CrossBinSpecIR> bins;
  CoverageOptionsIR options;
  CoverageOptionsIR type_options;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Complete covergroup type specification (IEEE 1800-2023 §19.3).
struct CovergroupIR {
  std::string name;
  CoverageOptionsIR options;
  CoverageOptionsIR type_options;
  std::vector<CoverpointIR> coverpoints;
  std::vector<CrossIR> crosses;
  SourceLoc loc = SourceLoc::Unknown();
};

}  // namespace svpp::ir
