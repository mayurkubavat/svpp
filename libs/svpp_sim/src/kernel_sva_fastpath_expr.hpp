// =============================================================================
// kernel_sva_fastpath_expr.hpp — Extended SVA Fastpath Certification & Eval
// =============================================================================

/// @file kernel_sva_fastpath_expr.hpp
/// @brief Static certification, cached reset-predicate classification, and
///        zero-allocation 4-state evaluation for extended concurrent SVA
///        expressions: wide signal slices (`> 64b` sliced to `<= 64b`),
///        `65..256b` wide comparisons/reductions, fixed unpacked `ArrayReadExpr`,
///        `InsideIrExpr` (IEEE 1800-2023 §11.4.13), pure `SysFuncIrExpr`
///        (§20.8/§20.9), `$sampled()`, and 1-cycle sampled-value functions
///        (`$rose`, `$fell`, `$stable`, `$changed`, `$past(e, 1)` per §16.9.3).

#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <utility>

#include "kernel_fastpath_4s.hpp"
#include "kernel_sva_state.hpp"

namespace svpp::sim::detail {

/// Single-signal reset predicate pattern cached in `SvaFastMeta`.
enum class DisablePredKind : uint8_t {
  kNone = 0,
  kActiveHigh,
  kLogNot,
  kBitNot,
};

/// Precomputed single-signal reset predicate for O(1) per-tick `disable iff` batching.
struct SimpleDisablePred {
  SignalId sig = SignalId::Invalid();
  DisablePredKind kind = DisablePredKind::kNone;
};

/// Classifies single-signal reset `disable iff` predicates once during
/// `BuildSvaFastMeta` so shared resets are evaluated at most once per tick.
[[nodiscard]] SimpleDisablePred ClassifySimpleDisableExpr(const ir::IrExpr* expr,
                                                          const ir::SimDesign& design) noexcept;

/// Unwraps redundant single-clock `kClocked` property wrappers matching @p a's primary clock.
[[nodiscard]] inline const ir::SvaPropNode* UnwrapSingleClockProp(
    const ir::SvaPropNode* prop, const ir::SimConcurrentAssert& a) noexcept {
  while (prop != nullptr && prop->kind == ir::SvaPropNode::Kind::kClocked) {
    if (prop->clock.IsValid() &&
        (prop->clock.sig != a.clock_sig || prop->clock.edge != a.clock_edge)) {
      return nullptr;
    }
    prop = prop->lhs.get();
  }
  return prop;
}

/// Unwraps redundant single-clock `kClocked` sequence wrappers matching @p a's primary clock.
[[nodiscard]] inline const ir::SvaSeqNode* UnwrapSingleClockSeq(
    const ir::SvaSeqNode* seq, const ir::SimConcurrentAssert& a) noexcept {
  while (seq != nullptr && seq->kind == ir::SvaSeqNode::Kind::kClocked) {
    if (seq->clock.IsValid() &&
        (seq->clock.sig != a.clock_sig || seq->clock.edge != a.clock_edge)) {
      return nullptr;
    }
    seq = seq->lhs.get();
  }
  return seq;
}

/// Immutable certification environment describing Preponed sync coverage and
/// sparse SVA sampled-value history tracking for one concurrent assertion.
struct SvaFastCertEnv {
  const ir::SimDesign& design;
  SignalId assert_clk = SignalId::Invalid();
  ir::IrEdge assert_edge = ir::IrEdge::kPosedge;
  bool needs_preponed_arrays = false;
  bool preponed_all_arrays = false;
  std::span<const ArrayId> preponed_needed_arrays;
  bool needs_preponed_signals = false;
  bool preponed_all_signals = false;
  bool use_selective_preponed_signals = false;
  std::span<const SignalId> preponed_needed_signals;
  bool history_needs_full_signals = false;
  bool history_needs_full_arrays = false;
  const std::unordered_map<uint32_t, uint32_t>* tracked_sig_to_slot = nullptr;
  std::span<const ArrayId> history_arrays;

  [[nodiscard]] bool IsArraySyncedInPreponed(ArrayId aid) const noexcept {
    if (!needs_preponed_arrays) return false;
    if (preponed_all_arrays) return true;
    return std::binary_search(preponed_needed_arrays.begin(), preponed_needed_arrays.end(), aid,
                              [](ArrayId a, ArrayId b) { return a.raw < b.raw; });
  }

  [[nodiscard]] bool IsSignalSyncedInPreponed(SignalId sid) const noexcept {
    if (!needs_preponed_signals) return false;
    if (preponed_all_signals || !use_selective_preponed_signals) return true;
    return std::binary_search(preponed_needed_signals.begin(), preponed_needed_signals.end(), sid,
                              [](SignalId a, SignalId b) { return a.raw < b.raw; });
  }

  [[nodiscard]] bool IsSignalTrackedInHistory(SignalId sid) const noexcept {
    if (history_needs_full_signals || history_needs_full_arrays) return true;
    return tracked_sig_to_slot != nullptr && tracked_sig_to_slot->contains(sid.raw);
  }

  [[nodiscard]] bool IsArrayTrackedInHistory(ArrayId aid) const noexcept {
    if (history_needs_full_arrays) return true;
    return std::binary_search(history_arrays.begin(), history_arrays.end(), aid,
                              [](ArrayId a, ArrayId b) { return a.raw < b.raw; });
  }
};

/// Result of static certification for an SVA fast-path expression.
struct SvaFastCertResult {
  uint32_t width = 0u;        ///< Certified result width in `[1, 64]`, or `0` if ineligible.
  bool uses_ext = false;      ///< True when evaluation requires `EvalSvaFastExpr`.
  bool uses_history = false;  ///< True when evaluation reads previous-cycle `SvaSampledSnapshot`.
};

/// Statically certifies @p expr for the SVA fast path under @p env.
/// When @p reading_preponed is true, array/signal reads are verified against
/// Preponed synchronization coverage; when false (`disable iff`), root reads
/// target live state while nested `$sampled(...)` switches to Preponed.
[[nodiscard]] SvaFastCertResult CertifySvaFastExpr(const ir::IrExpr* expr,
                                                   const SvaFastCertEnv& env,
                                                   bool reading_preponed) noexcept;

/// Read-only runtime context for `EvalSvaFastExpr` (thread-safe across workers).
struct SvaFastEvalEnv {
  const ir::SimDesign& design;
  const StateBuffer& live_state;
  const StateBuffer& prep_state;
  bool live_has_force = false;
  bool prep_has_force = false;
  const SvaSampledSnapshot* prev_snap = nullptr;
  const std::unordered_map<uint32_t, uint32_t>* tracked_sig_to_slot = nullptr;
};

/// Extracts @p w bits (`1..64`) starting at @p bit_lo from contiguous 32-bit planar `(vw, xw)`.
[[nodiscard]] inline std::pair<uint64_t, uint64_t> ExtractSlice64FromWords(const uint32_t* vw,
                                                                           const uint32_t* xw,
                                                                           uint32_t bit_lo,
                                                                           uint32_t w) noexcept {
  const uint32_t first_word = bit_lo >> 5u;
  const uint32_t bit_in_word = bit_lo & 31u;
  const uint32_t last_word = (bit_lo + w - 1u) >> 5u;
  const uint32_t nwords = last_word - first_word + 1u;
  uint64_t rv = static_cast<uint64_t>(vw[first_word]) >> bit_in_word;
  uint64_t rx = static_cast<uint64_t>(xw[first_word]) >> bit_in_word;
  if (nwords >= 2u) {
    rv |= static_cast<uint64_t>(vw[first_word + 1u]) << (32u - bit_in_word);
    rx |= static_cast<uint64_t>(xw[first_word + 1u]) << (32u - bit_in_word);
  }
  if (nwords == 3u) {
    rv |= static_cast<uint64_t>(vw[first_word + 2u]) << (64u - bit_in_word);
    rx |= static_cast<uint64_t>(xw[first_word + 2u]) << (64u - bit_in_word);
  }
  const uint64_t m = Fast4Mask64(w);
  return {rv & m, rx & m};
}

/// Exact mathematical comparison of two known `Fast4Val`s (handling mixed 64-bit signed/unsigned).
[[nodiscard]] constexpr int CompareFast4Exact(const Fast4Val& a, const Fast4Val& b) noexcept {
  const bool a_neg = a.is_signed && (((a.val >> (a.width - 1u)) & 1u) != 0u);
  const bool b_neg = b.is_signed && (((b.val >> (b.width - 1u)) & 1u) != 0u);
  if (a_neg != b_neg) return a_neg ? -1 : 1;
  if (a_neg) {
    const int64_t sa = Fast4SignExtend64(a.val, a.width);
    const int64_t sb = Fast4SignExtend64(b.val, b.width);
    return (sa < sb) ? -1 : ((sa > sb) ? 1 : 0);
  }
  const uint64_t ua = a.val & Fast4Mask64(a.width);
  const uint64_t ub = b.val & Fast4Mask64(b.width);
  return (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
}

/// IEEE 1800-2023 §11.4.13 inclusive range `[lo:hi]` 4-state membership check.
[[nodiscard]] constexpr Fast4Val EvalInsideRangeFast4(const Fast4Val& lhs, const Fast4Val& lo,
                                                      const Fast4Val& hi) noexcept {
  if (Fast4IsKnown(lo) && Fast4IsKnown(hi) && CompareFast4Exact(lo, hi) > 0) {
    return MakeBoolFast4(false);
  }
  const Fast4Val ge = (!Fast4IsKnown(lhs) || !Fast4IsKnown(lo))
                          ? MakeBitFast4(Bit4::kX)
                          : MakeBoolFast4(CompareFast4Exact(lhs, lo) >= 0);
  const Fast4Val le = (!Fast4IsKnown(lhs) || !Fast4IsKnown(hi))
                          ? MakeBitFast4(Bit4::kX)
                          : MakeBoolFast4(CompareFast4Exact(lhs, hi) <= 0);
  return EvalLogicalBinaryFast4(ir::IrBinaryOp::kLogAnd, ge, le);
}

/// Evaluates a statically certified extended SVA expression in 4-state
/// register pairs with zero heap allocation.
/// When @p use_live_root is true (`disable iff`), root reads target
/// `env.live_state` while `$sampled(...)` switches to `env.prep_state`.
[[nodiscard]] Fast4Val EvalSvaFastExpr(const ir::IrExpr& expr, const SvaFastEvalEnv& env,
                                       bool use_live_root) noexcept;

}  // namespace svpp::sim::detail
