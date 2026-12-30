// =============================================================================
// kernel_sva_internal.hpp — Shared Internal Helpers for SVA Runtime Units
// =============================================================================

/// @file kernel_sva_internal.hpp
/// @brief Private helper functions, runtime structs, and engine entry points
///        shared across the IEEE 1800-2023 §16 SVA runtime translation units:
///        - `kernel_sva.cpp`              — single-clock §16.9 sequence engine
///        - `kernel_sva_sampled.cpp`      — §16.9.3 sampled-value functions & actions
///        - `kernel_sva_prop.cpp`         — single-clock §16.12 property & liveness
///        - `kernel_sva_ext.cpp`          — tick orchestration, async abort & dispatch
///        - `kernel_sva_multiclk_seq.cpp` — multi-clock §16.10–§16.13 sequence engine
///        - `kernel_sva_multiclk.cpp`     — multi-clock §16.10–§16.13 property engine
///        - `kernel_sva_control.cpp`      — §20.11 `$assertcontrol` & §16.17 `expect`
///
/// Architectural invariants:
///   - All local-variable vectors are compared with 4-state case equality (`===`)
///     so X/Z bits participate in thread deduplication and sibling-branch merge.
///   - Unbounded upper bounds use the sentinel `ir::kIrSvaUnbounded` and must
///     never be decremented below that sentinel.
///   - Property evaluation uses `SvaPropEvalStatus` to preserve IEEE 1800 §16.14.8
///     vacuity distinctions across `not`, `and`, `or`, `implies`, and implications.

#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

/// Evaluation outcome of an SVA property tree node (IEEE 1800-2023 §16.14.8).
enum class SvaPropEvalStatus : uint8_t {
  kPending,
  kPass,
  kVacuousPass,
  kFail,
  kVacuousFail,
};

[[nodiscard]] inline bool IsSvaPropFail(SvaPropEvalStatus s) noexcept {
  return s == SvaPropEvalStatus::kFail || s == SvaPropEvalStatus::kVacuousFail;
}

/// Packs `(sig, edge)` into a dense 64-bit map key for per-clock sampled-value rings.
[[nodiscard]] inline uint64_t MakeSampleClockKey(SignalId sig, ir::IrEdge edge) noexcept {
  return (static_cast<uint64_t>(sig.raw) << 2u) | static_cast<uint64_t>(edge);
}

/// Decrements a finite cycle bound while leaving `ir::kIrSvaUnbounded` (`$`) sticky.
[[nodiscard]] inline uint32_t DecSvaBound(uint32_t v) noexcept {
  if (v == ir::kIrSvaUnbounded) {
    return ir::kIrSvaUnbounded;
  }
  return (v > 0u) ? (v - 1u) : 0u;
}

/// Returns true iff two SVA local-variable snapshots are 4-state case-equal (`===`).
[[nodiscard]] inline bool SvaLocalsEqual(const std::vector<Logic4>& a,
                                         const std::vector<Logic4>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (!EvalCaseEq(a[i], b[i], false).IsTrue()) {
      return false;
    }
  }
  return true;
}

/// Appends `cand` to `out` unless an identical local-variable snapshot is already present.
inline void PushUniqueSvaLocals(std::vector<std::vector<Logic4>>& out, std::vector<Logic4> cand) {
  for (const auto& existing : out) {
    if (SvaLocalsEqual(existing, cand)) {
      return;
    }
  }
  out.push_back(std::move(cand));
}

/// Merges sibling local-variable mutations from both branches of `and` / `intersect`
/// (IEEE 1800-2023 §16.10).
///
/// Each local slot modified relative to the fork snapshot `base` by either `lhs` or
/// `rhs` is propagated into the merged snapshot. IEEE §16.10 guarantees disjoint flow
/// out of sibling branches for any legal variable read downstream; if both sides write
/// the same slot, `rhs` deterministically overlays `lhs`.
[[nodiscard]] inline std::vector<Logic4> MergeSiblingSvaLocals(const std::vector<Logic4>& base,
                                                               const std::vector<Logic4>& lhs,
                                                               const std::vector<Logic4>& rhs) {
  const size_t n = std::max({base.size(), lhs.size(), rhs.size()});
  std::vector<Logic4> merged;
  merged.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const bool has_base = i < base.size();
    const bool has_lhs = i < lhs.size();
    const bool has_rhs = i < rhs.size();
    const bool lhs_changed = has_lhs && (!has_base || !EvalCaseEq(lhs[i], base[i], false).IsTrue());
    const bool rhs_changed = has_rhs && (!has_base || !EvalCaseEq(rhs[i], base[i], false).IsTrue());
    if (rhs_changed) {
      merged.push_back(rhs[i]);
    } else if (lhs_changed) {
      merged.push_back(lhs[i]);
    } else if (has_base) {
      merged.push_back(base[i]);
    } else if (has_lhs) {
      merged.push_back(lhs[i]);
    } else {
      merged.push_back(rhs[i]);
    }
  }
  return merged;
}

/// Maps `ir::AssertKind` to its canonical directive label for events and stats.
[[nodiscard]] inline const char* SvaAssertKindStr(ir::AssertKind k) noexcept {
  if (k == ir::AssertKind::kAssume) {
    return "assume";
  }
  if (k == ir::AssertKind::kCover) {
    return "cover";
  }
  if (k == ir::AssertKind::kExpect) {
    return "expect";
  }
  return "assert";
}

/// Returns true iff `clk` is valid and fired in the current simulation time slot.
[[nodiscard]] inline bool SvaClockFired(const std::vector<ir::SvaClockEvent>& fired,
                                        const ir::SvaClockEvent& clk) noexcept {
  return clk.IsValid() && std::ranges::find(fired, clk) != fired.end();
}

/// Per-attempt runtime tree for a single-clock `ir::SvaPropNode` hierarchy.
struct SvaPropRuntimeState {
  /// Sub-attempt of `until*` tagged with the logical tick at which it was spawned.
  struct UntilSub {
    uint32_t tick = 0;
    std::unique_ptr<SvaPropRuntimeState> prop;
  };

  const ir::SvaPropNode* node = nullptr;
  std::vector<Logic4> locals;

  SvaSeqRuntimePtr seq_inst;
  bool ante_ever_matched = false;
  bool any_conseq_passed = false;
  std::vector<std::vector<Logic4>> pending_next_conseq;
  std::vector<std::unique_ptr<SvaPropRuntimeState>> subs;
  std::unique_ptr<SvaPropRuntimeState> sub_l;
  std::unique_ptr<SvaPropRuntimeState> sub_r;
  bool l_done = false;
  bool r_done = false;
  bool l_vac = false;
  bool r_vac = false;
  bool initialized_ifelse = false;
  uint32_t offset = 0;  ///< Tick counter for `always`, `eventually`, and `until*`.
  std::optional<uint32_t> until_matched_tick;
  std::vector<UntilSub> until_lhs_subs;
  std::vector<UntilSub> until_rhs_subs;
};

/// Returns true if an `until*` LHS sub-attempt at `tick` is still required to hold.
[[nodiscard]] inline bool IsUntilLhsRequired(const SvaPropRuntimeState& p, bool is_with,
                                             uint32_t tick) noexcept {
  if (!p.until_matched_tick.has_value()) {
    return true;
  }
  return is_with ? (tick <= *p.until_matched_tick) : (tick < *p.until_matched_tick);
}

/// Returns true when an unresolved property node carries a strong end-of-sim liveness obligation.
[[nodiscard]] inline bool IsPropNodeStrongUnresolved(const ir::SvaPropNode* n) noexcept {
  while (n != nullptr) {
    switch (n->kind) {
      case ir::SvaPropNode::Kind::kSEventually:
      case ir::SvaPropNode::Kind::kSUntil:
      case ir::SvaPropNode::Kind::kSUntilWith:
        return true;
      case ir::SvaPropNode::Kind::kAlways:
      case ir::SvaPropNode::Kind::kSequence:
        return n->is_strong;
      case ir::SvaPropNode::Kind::kClocked:
      case ir::SvaPropNode::Kind::kAcceptOn:
      case ir::SvaPropNode::Kind::kRejectOn:
      case ir::SvaPropNode::Kind::kSyncAcceptOn:
      case ir::SvaPropNode::Kind::kSyncRejectOn:
        n = n->lhs.get();
        continue;
      case ir::SvaPropNode::Kind::kAnd:
        return IsPropNodeStrongUnresolved(n->lhs.get()) || IsPropNodeStrongUnresolved(n->rhs.get());
      case ir::SvaPropNode::Kind::kOr:
        return IsPropNodeStrongUnresolved(n->lhs.get()) && IsPropNodeStrongUnresolved(n->rhs.get());
      default:
        return false;
    }
  }
  return false;
}

// Single-clock property runtime entry points (`kernel_sva_prop.cpp`).

[[nodiscard]] SvaPropEvalStatus FinalizeSvaPropEndOfSim(const SvaPropRuntimeState& p) noexcept;

// Multi-clock sequence/property forward declarations (`kernel_sva_multiclk*.cpp`).

struct McSeqState;
struct McPropState;
struct McSeqDeleter {
  void operator()(McSeqState* p) const noexcept;
};
using McSeqPtr = std::unique_ptr<McSeqState, McSeqDeleter>;

[[nodiscard]] McSeqPtr MakeMcSeqState(const ir::SvaSeqNode* node, ir::SvaClockEvent clk,
                                      std::vector<Logic4> locals);
void CollectMcSeqLocalsForGc(const McSeqState* seq, std::vector<const std::vector<Logic4>*>& out);
[[nodiscard]] SvaPropEvalStatus FinalizeSvaMultiClkEndOfSim(const SvaMultiClkAttempt& att) noexcept;
[[nodiscard]] uint32_t SvaMultiClkAttemptStartCycle(const SvaMultiClkAttempt& att) noexcept;
[[nodiscard]] const std::vector<Logic4>& SvaMultiClkAttemptLocals(
    const SvaMultiClkAttempt& att) noexcept;

}  // namespace svpp::sim::detail

namespace svpp::sim {

/// Shared evaluation context passed down multi-clock sequence and property stepping.
struct Kernel::Impl::McEvalCtx {
  Kernel::Impl& impl;
  const ir::SimDesign& design;
  const StateBuffer& st;
  const StateBuffer& live_st;
  const ir::SimConcurrentAssert& a;
  const std::vector<ir::SvaClockEvent>& fired;
  uint64_t now = 0;

  [[nodiscard]] bool EvalBool(const ir::IrExpr& e, const std::vector<Logic4>& locs,
                              bool use_live = false) const {
    return impl.EvalExpr(design, use_live ? live_st : st, e, locs, now, 0).logic.IsTrue();
  }

  /// Temporarily switches `active_sva_history_` to `clk`'s sampled-value ring.
  [[nodiscard]] const detail::SvaHistoryRing* SwapHistory(const ir::SvaClockEvent& clk) const {
    const detail::SvaHistoryRing* saved = impl.active_sva_history_;
    if (clk.IsValid()) {
      const auto hit = impl.clock_sva_history.find(detail::MakeSampleClockKey(clk.sig, clk.edge));
      impl.active_sva_history_ = (hit != impl.clock_sva_history.end()) ? &hit->second : nullptr;
    }
    return saved;
  }

  void ApplyMatchItems(const std::vector<ir::SvaLocalAssignIr>& items,
                       std::vector<Logic4>& locs) const;
  [[nodiscard]] detail::SvaSeqStepResult StepSeq(detail::McSeqState& s) const;
  [[nodiscard]] detail::SvaPropEvalStatus StepProp(detail::McPropState& p) const;
};

}  // namespace svpp::sim
