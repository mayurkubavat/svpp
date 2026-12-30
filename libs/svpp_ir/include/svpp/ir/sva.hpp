// =============================================================================
// svpp/ir/sva.hpp — IEEE 1800-2023 §16 Concurrent SVA Sequence & Property IR
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Defines the immutable sequence (`SvaSeqNode`), property (`SvaPropNode`),
// multi-clock event (`SvaClockEvent`), local-variable match-item
// (`SvaLocalAssignIr`), and concurrent assertion (`SimConcurrentAssert`) IR
// consumed by `svpp_sim`'s SVA NFA/property evaluator.
//
// Re-exported by `svpp/ir/design.hpp`.
// =============================================================================

/// @file sva.hpp
/// @brief Concurrent SystemVerilog Assertions (SVA) sequence, property, and monitor IR.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/ir/stmt.hpp"

namespace svpp::ir {

/// @brief Sentinel upper bound representing unbounded `$` in SVA delay/repetition ranges.
inline constexpr uint32_t kIrSvaUnbounded = 0xFFFF'FFFFu;

/// @brief Top-level implication operator for simple linear SVA properties.
enum class SvaImplication : uint8_t {
  kNone = 0,    ///< Standalone sequence property without implication.
  kOverlap,     ///< Overlapping implication `|->`.
  kNonOverlap,  ///< Non-overlapping implication `|=>`.
};

/// @brief Single boolean step in a flattened linear SVA sequence.
struct SimSvaSeqStep {
  uint32_t min_delay = 0;  ///< Minimum cycle delay before this step (`##[min:max]`).
  uint32_t max_delay = 0;  ///< Maximum cycle delay before this step (`kIrSvaUnbounded` = `$`).
  IrExprPtr expr;          ///< Boolean step condition evaluated in the Observed region.
};

/// @brief Clocking event `(sig, edge)` driving an SVA sequence or property sub-tree.
struct SvaClockEvent {
  SignalId sig = SignalId::Invalid();  ///< Clock signal identifier.
  IrEdge edge = IrEdge::kPosedge;      ///< Triggering clock edge.

  /// @brief Returns true if `sig` refers to a valid signal.
  /// @return True iff `sig.IsValid()`.
  [[nodiscard]] bool IsValid() const noexcept { return sig.IsValid(); }

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff both `sig` and `edge` match.
  bool operator==(const SvaClockEvent&) const noexcept = default;
};

/// @brief IEEE 1800-2023 §16.10 / §16.11 sequence match-item local assignment or subroutine call.
struct SvaLocalAssignIr {
  uint32_t local_slot = 0;                ///< Target slot in `SimConcurrentAssert::local_vars`.
  std::optional<IrBinaryOp> compound_op;  ///< Optional compound operator (`+=`, `-=`, etc.).
  IrExprPtr rhs;                          ///< Assigned expression evaluated on sequence match.
  IrStmtPtr call_stmt;                    ///< Non-null for §16.11 match-item subroutine calls.
};

/// @brief SVA sequence repetition operator kind (IEEE 1800-2023 §16.9.2).
enum class IrSvaRepeatKind : uint8_t {
  kNone = 0,        ///< No repetition.
  kConsecutive,     ///< Consecutive repetition `[* m:n]`.
  kGoto,            ///< Goto repetition `[-> m:n]`.
  kNonConsecutive,  ///< Non-consecutive repetition `[= m:n]`.
};

struct SvaSeqNode;

/// @brief Owning pointer to an immutable SVA sequence AST node.
using SvaSeqNodePtr = std::unique_ptr<SvaSeqNode>;

/// @brief Compositional SVA sequence expression tree node (IEEE 1800-2023 §16.9).
struct SvaSeqNode {
  /// @brief Sequence operator discriminator.
  enum class Kind : uint8_t {
    kBool,        ///< Boolean expression leaf `expr`.
    kConcat,      ///< Cycle-delay concatenation `lhs ##[min_val:max_val] rhs`.
    kRepeat,      ///< Repetition `lhs [*|->|= min_val:max_val]`.
    kThroughout,  ///< `expr throughout rhs`.
    kIntersect,   ///< `lhs intersect rhs` (same start and end cycle).
    kWithin,      ///< `lhs within rhs`.
    kAnd,         ///< `lhs and rhs` (same start cycle).
    kOr,          ///< `lhs or rhs`.
    kMatchItem,   ///< Sequence `lhs` with attached `match_items`.
    kClocked,     ///< Multi-clock sub-sequence `@(clock) lhs`.
  };
  Kind kind = Kind::kBool;                               ///< Sequence node kind.
  IrExprPtr expr;                                        ///< Boolean leaf or `throughout` guard.
  SvaSeqNodePtr lhs;                                     ///< Left or primary child sequence.
  SvaSeqNodePtr rhs;                                     ///< Right child sequence.
  uint32_t min_val = 0;                                  ///< Minimum delay or repetition count.
  uint32_t max_val = 0;                                  ///< Maximum delay or repetition count.
  IrSvaRepeatKind repeat_kind = IrSvaRepeatKind::kNone;  ///< Repetition kind for `kRepeat`.
  SvaClockEvent clock;                                   ///< Explicit clock for `kClocked`.
  std::vector<SvaLocalAssignIr> match_items;             ///< Sequence match items for `kMatchItem`.
};

struct SvaPropNode;

/// @brief Owning pointer to an immutable SVA property AST node.
using SvaPropNodePtr = std::unique_ptr<SvaPropNode>;

/// @brief Compositional SVA property expression tree node (IEEE 1800-2023 §16.12).
struct SvaPropNode {
  /// @brief Property operator discriminator.
  enum class Kind : uint8_t {
    kSequence,        ///< Sequence property (`weak(seq)` / `strong(seq)`).
    kOverlapImpl,     ///< Overlapping implication `seq |-> rhs`.
    kNonOverlapImpl,  ///< Non-overlapping implication `seq |=> rhs`.
    kNot,             ///< Property negation `not lhs`.
    kAnd,             ///< Property conjunction `lhs and rhs`.
    kOr,              ///< Property disjunction `lhs or rhs`.
    kImplies,         ///< Property implication `lhs implies rhs`.
    kIfElse,          ///< Conditional `if (cond) lhs [else rhs]`.
    kAcceptOn,        ///< Asynchronous `accept_on (cond) lhs`.
    kRejectOn,        ///< Asynchronous `reject_on (cond) lhs`.
    kSyncAcceptOn,    ///< Synchronous `sync_accept_on (cond) lhs`.
    kSyncRejectOn,    ///< Synchronous `sync_reject_on (cond) lhs`.
    kAlways,          ///< LTL `always [range] lhs` / `s_always [range] lhs`.
    kSEventually,     ///< Strong LTL `s_eventually [range] lhs`.
    kEventually,      ///< Weak LTL `eventually [range] lhs`.
    kUntil,           ///< Weak `lhs until rhs`.
    kSUntil,          ///< Strong `lhs s_until rhs`.
    kUntilWith,       ///< Weak `lhs until_with rhs`.
    kSUntilWith,      ///< Strong `lhs s_until_with rhs`.
    kClocked,         ///< Multi-clock property `@(clock) lhs`.
  };
  Kind kind = Kind::kSequence;           ///< Property node kind.
  bool is_strong = false;                ///< True for strong variants (`strong`/`s_always`/etc.).
  bool has_range = false;                ///< True when `[range_min:range_max]` is specified.
  uint32_t range_min = 0;                ///< Temporal range lower bound.
  uint32_t range_max = kIrSvaUnbounded;  ///< Temporal range upper bound.
  SvaSeqNodePtr seq;                     ///< Sequence leaf or implication antecedent.
  IrExprPtr cond;                        ///< Condition for `if`/`accept_on`/`reject_on`.
  SvaPropNodePtr lhs;                    ///< Left or primary child property.
  SvaPropNodePtr rhs;                    ///< Right or `else` child property.
  SvaClockEvent clock;                   ///< Explicit clock for `kClocked`.
};

/// @brief Elaborated concurrent assertion, assumption, cover, expect, or sequence endpoint monitor.
struct SimConcurrentAssert {
  uint32_t id = 0;                            ///< Dense index in `SimDesign::assertions`.
  std::string label;                          ///< Assertion label or synthesized name.
  std::string hier_scope_path;                ///< Full hierarchical `%m` path of this assertion.
  ScopeId scope = ScopeId::Invalid();         ///< Owning hierarchical scope.
  AssertKind kind = AssertKind::kAssert;      ///< `assert`, `assume`, `cover`, or `expect`.
  bool is_expect = false;                     ///< True for §16.17 procedural `expect`.
  SignalId clock_sig = SignalId::Invalid();   ///< Primary leading clock signal.
  IrEdge clock_edge = IrEdge::kPosedge;       ///< Primary leading clock edge.
  std::vector<SvaClockEvent> extra_clocks;    ///< Additional §16.13 multi-clock events.
  IrExprPtr disable_iff;                      ///< Optional asynchronous `disable iff` expression.
  std::vector<SignalId> disable_signals;      ///< Signals referenced by `disable_iff`.
  std::vector<SignalId> async_abort_signals;  ///< Signals referenced by `accept_on`/`reject_on`.
  SvaImplication implication = SvaImplication::kNone;  ///< Linear-form implication kind.
  std::vector<SimSvaSeqStep> antecedent;               ///< Linear-form antecedent steps.
  std::vector<SimSvaSeqStep> consequent;               ///< Linear-form consequent steps.
  SvaPropNodePtr root_prop;                            ///< General compositional SVA property tree.
  SvaSeqNodePtr event_sequence;                        ///< §9.4.2.4 endpoint monitor (no outcomes).
  std::vector<LocalSlotMeta> local_vars;               ///< Sequence/property local variable slots.
  IrStmtPtr pass_stmt;                                 ///< Optional pass action statement.
  IrStmtPtr fail_stmt;                                 ///< Optional fail action statement.
  SourceLoc loc = SourceLoc::Unknown();                ///< Source location of the assertion.
};

}  // namespace svpp::ir
