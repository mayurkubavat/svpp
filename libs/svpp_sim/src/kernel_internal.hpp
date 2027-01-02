// =============================================================================
// kernel_internal.hpp — Private `Kernel::Impl` Coordinator Header
// =============================================================================

/// @file kernel_internal.hpp
/// @brief Private `svpp::sim::Kernel::Impl` definition shared across all
///        `libs/svpp_sim/src/` translation units.
///
/// Subsystem runtime state is factored into focused internal headers and
/// composed cleanly onto `Kernel::Impl`:
/// - `kernel_ops_internal.hpp` — 4-state bitwise helpers & `SimWriteLog`
/// - `kernel_sva_state.hpp` — IEEE 1800 §16 SVA monitors, attempts & history
/// - `kernel_xprop_state.hpp` — X-propagation telemetry & overlay pointer
/// - `kernel_clocking_state.hpp` — IEEE 1800 §14 clocking sampling & drives
/// - `kernel_file_io_state.hpp` — IEEE 1800 §21 MCD/FD descriptors & `$timeformat`
/// - `kernel_profiler_state.hpp` — process/constraint profiler & `$dumpvars` rules

#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "kernel_call_marshal.hpp"
#include "kernel_clocking_state.hpp"
#include "kernel_file_io_state.hpp"
#include "kernel_ops_internal.hpp"
#include "kernel_profiler_state.hpp"
#include "kernel_sva_state.hpp"
#include "kernel_template_bc.hpp"
#include "kernel_xprop_state.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/vcd.hpp"

namespace svpp::sim {

/// Resolved hierarchical HDL signal, bit-slice, or unpacked array element target.
struct KernelHdlTarget {
  SignalId sig = SignalId::Invalid();
  ArrayId arr = ArrayId::Invalid();
  uint32_t linear_idx = 0;
  bool is_slice = false;
  uint32_t slice_lsb = 0;
  uint32_t slice_width = 0;
  bool from_collapsed_input_alias = false;
};

[[nodiscard]] std::optional<KernelHdlTarget> ResolveKernelHdlTarget(
    const ir::SimDesign& design, std::string_view raw_path,
    ScopeId caller_scope = ScopeId::Invalid());
[[nodiscard]] Logic4 ExtractHdlSlice(const Logic4& sv, const KernelHdlTarget& tgt, uint32_t out_w);

namespace detail {

/// Returns declared `(index_lo, index_descending)` bounds for fixed-size unpacked arrays,
/// honoring `unpacked_dims[0]` when present (`ClassFieldMeta`, `LocalSlotMeta`).
template <typename Meta>
[[nodiscard]] inline std::optional<std::pair<int64_t, bool>> FixedArrayBoundsOf(
    const Meta& m) noexcept {
  if constexpr (requires { m.unpacked_dims; }) {
    if (!m.unpacked_dims.empty()) {
      const ir::ClassFieldDim& d = m.unpacked_dims[0];
      if (d.kind == ir::HvlKind::kDynArray &&
          (d.fixed_size > 0u || d.fixed_lo != 0 || d.fixed_descending)) {
        return std::pair{d.fixed_lo, d.fixed_descending};
      }
      return std::nullopt;
    }
  }
  if (m.fixed_array_size > 0u || m.fixed_array_lo != 0 || m.fixed_array_descending) {
    return std::pair{m.fixed_array_lo, m.fixed_array_descending};
  }
  return std::nullopt;
}

/// Maximum magnitude for saturated bit offsets (`2^48`) so adding any `uint32_t` width
/// never overflows `int64_t`.
inline constexpr int64_t kMaxSafeBitOffset = int64_t{1} << 48;

/// Portable saturating signed 64-bit addition clamped to `[-kMaxSafeBitOffset,
/// +kMaxSafeBitOffset]`.
[[nodiscard]] inline int64_t SaturatingAddI64(int64_t a, int64_t b) noexcept {
  if (b > 0 && a > kMaxSafeBitOffset - b) {
    return kMaxSafeBitOffset;
  }
  if (b < 0 && a < -kMaxSafeBitOffset - b) {
    return -kMaxSafeBitOffset;
  }
  return std::clamp<int64_t>(a + b, -kMaxSafeBitOffset, kMaxSafeBitOffset);
}

Logic4 EvalTolRangeLogic4(const Logic4& lhs, const Logic4& val, const Logic4& tol, bool is_pct);
Logic4 ApplySliceWrite(const Logic4& current, const Logic4& rhs, int64_t lsb, uint32_t width,
                       int64_t clip_lo, int64_t clip_hi);

struct ClippedSlice {
  uint32_t dst_bit_offset = 0;
  uint32_t src_bit_offset = 0;
  uint32_t write_width = 0;
};

/// Portable overflow-free intersection of `[lsb, lsb + width)` with `[max(0, clip_lo), clip_hi)`.
/// `clip_hi < 0` means unclamped upper bound (up to `UINT32_MAX`).
[[nodiscard]] inline std::optional<ClippedSlice> ClipSliceWrite(int64_t lsb, uint32_t width,
                                                                int64_t clip_lo,
                                                                int64_t clip_hi) noexcept {
  if (width == 0u) {
    return std::nullopt;
  }
  const int64_t eff_lo = std::max<int64_t>(0, clip_lo);
  const int64_t max_u32 = static_cast<int64_t>(std::numeric_limits<uint32_t>::max());
  if (eff_lo >= max_u32) {
    return std::nullopt;
  }
  const int64_t eff_hi = (clip_hi < 0) ? max_u32 : std::clamp<int64_t>(clip_hi, 0, max_u32);
  if (eff_lo >= eff_hi) {
    return std::nullopt;
  }
  const int64_t w64 = static_cast<int64_t>(width);
  if (lsb >= eff_hi || lsb <= eff_lo - w64) {
    return std::nullopt;
  }
  const int64_t write_lo = std::max<int64_t>(lsb, eff_lo);
  const int64_t write_hi = std::min<int64_t>(lsb + w64, eff_hi);
  if (write_lo >= write_hi) {
    return std::nullopt;
  }
  return ClippedSlice{
      .dst_bit_offset = static_cast<uint32_t>(write_lo),
      .src_bit_offset = static_cast<uint32_t>(write_lo - lsb),
      .write_width = static_cast<uint32_t>(write_hi - write_lo),
  };
}

/// Extracts `[lsb, lsb + width)` from `base`, treating bits outside `[clip_lo, clip_hi)` as
/// `X` (when `four_state`) or `0` (when 2-state, IEEE 1800-2023 §11.5.1).
[[nodiscard]] Logic4 ExtractClippedSlice(const Logic4& base, int64_t lsb, uint32_t width,
                                         int64_t clip_lo, int64_t clip_hi, bool result_signed,
                                         bool four_state = true);

struct ResolvedBitSlice {
  bool unknown = false;
  int64_t lsb = 0;
  uint32_t width = 0;
  int64_t clip_lo = 0;
  int64_t clip_hi = 0;
  Logic4 unknown_idx;
};

/// Resolves a recursive `ir::BitSliceTarget` chain outer-to-inner, computing the leaf bit offset
/// and the intersected enclosing clip window `[clip_lo, clip_hi)`.
template <typename EvalFn>
[[nodiscard]] ResolvedBitSlice ResolveBitSliceChain(const ir::BitSliceTarget& leaf,
                                                    uint32_t target_width, EvalFn&& eval_fn) {
  std::vector<const ir::BitSliceTarget*> chain;
  for (const ir::BitSliceTarget* cur = &leaf; cur != nullptr && chain.size() < 65u;
       cur = cur->parent.get()) {
    chain.push_back(cur);
  }
  std::ranges::reverse(chain);

  int64_t clip_lo = 0;
  int64_t clip_hi = static_cast<int64_t>(target_width);
  int64_t base = 0;
  for (size_t i = 0; i < chain.size(); ++i) {
    const ir::BitSliceTarget* st = chain[i];
    int64_t off = static_cast<int64_t>(st->lsb);
    if (st->lsb_expr != nullptr) {
      Logic4 iv = eval_fn(*st->lsb_expr);
      if (!iv.IsKnown()) {
        const int64_t tw = static_cast<int64_t>(target_width);
        const int64_t eff_lo = std::clamp<int64_t>(clip_lo, 0, tw);
        const int64_t eff_hi = std::clamp<int64_t>(clip_hi, 0, tw);
        const bool is_leaf = (i + 1u == chain.size());
        return ResolvedBitSlice{
            .unknown = true,
            .lsb = base,
            .width = leaf.width,
            .clip_lo = eff_lo,
            .clip_hi = eff_hi,
            .unknown_idx = is_leaf ? std::move(iv) : Logic4::AllX(64, true),
        };
      }
      off = static_cast<int64_t>(iv.Resize(64, iv.IsSigned()).ToU64().value_or(0));
    }
    const int64_t stage_lo = SaturatingAddI64(base, off);
    const int64_t stage_hi = SaturatingAddI64(stage_lo, static_cast<int64_t>(st->width));
    if (i + 1u < chain.size()) {
      clip_lo = std::max<int64_t>(clip_lo, stage_lo);
      clip_hi = std::min<int64_t>(clip_hi, stage_hi);
      base = stage_lo;
    } else {
      return ResolvedBitSlice{
          .unknown = false,
          .lsb = stage_lo,
          .width = st->width,
          .clip_lo = clip_lo,
          .clip_hi = clip_hi,
      };
    }
  }
  return ResolvedBitSlice{.width = leaf.width, .clip_lo = 0, .clip_hi = 0};
}

/// Returns true iff @p hk holds an `HvlHeap` handle traced by GC (excludes `kVirtualInterface`
/// and `kFixedArrayRef`, which encode `ScopeId`/`ArrayId` values).
[[nodiscard]] constexpr bool IsGcTracedHvlKind(ir::HvlKind hk) noexcept {
  return hk != ir::HvlKind::kNone && hk != ir::HvlKind::kVirtualInterface &&
         hk != ir::HvlKind::kFixedArrayRef;
}

/// Returns true iff @p hk is an unpacked HVL container or string with an iterable dimension.
[[nodiscard]] constexpr bool IsContainerHvlKind(ir::HvlKind hk) noexcept {
  return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
         hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kString;
}

/// Returns true iff @p hk may legally resolve to a class `ObjectId` (never aliases non-class HVL
/// handles such as queues, dyn/assoc arrays, strings, events, mailboxes, semaphores, or VIFs).
[[nodiscard]] constexpr bool CanBeClassObjectKind(ir::HvlKind hk) noexcept {
  return hk == ir::HvlKind::kClassObject || hk == ir::HvlKind::kNone;
}

/// Pre-allocates distinct `EventSlot` handles for every element of a fixed `event` array.
void InitFixedEventDynArray(HvlHeap& heap, uint32_t handle);

/// Unpack MSB-first 8-bit ASCII bytes from a packed bit-vector, skipping NUL (`0x00`) bytes.
std::string UnpackBitsToString(const Logic4& bits);

/// Unwraps up to 16 `TernaryIrExpr::then_expr` hops from @p expr and returns
/// `SliceIrExpr::four_state` when a `SliceIrExpr` is reached, or `std::nullopt` otherwise.
[[nodiscard]] inline std::optional<bool> ResolveSliceExprFourState(
    const ir::IrExpr* expr) noexcept {
  const ir::IrExpr* cur = expr;
  for (uint32_t d = 0u; d < 16u && cur != nullptr; ++d) {
    if (const auto* sl = std::get_if<ir::SliceIrExpr>(&cur->node); sl != nullptr) {
      return sl->four_state;
    }
    if (const auto* te = std::get_if<ir::TernaryIrExpr>(&cur->node); te != nullptr) {
      cur = te->then_expr.get();
      continue;
    }
    break;
  }
  return std::nullopt;
}

}  // namespace detail

class GateSwitchEngine;

struct Kernel::Impl : detail::SvaRuntimeState,
                      detail::XPropRuntimeState,
                      detail::ClockingRuntimeState,
                      detail::FileIoRuntimeState,
                      detail::ProfilerRuntimeState {
  Impl();
  ~Impl();

  // Multi-driver net state: `net_drivers[net_idx][drv_idx]` holds the driver's slice value.
  std::vector<std::vector<Logic4>> net_drivers;
  // Per-net disjoint-slice fast-path state: 0=non-disjoint, 1=disjoint unsynced, 2=disjoint synced.
  std::vector<uint8_t> net_disjoint_state_;
  // Per-net clean flag: 1 iff backing signal in `state_` matches current resolved `net_drivers`.
  std::vector<uint8_t> net_resolved_clean_;
  bool in_net_commit_ = false;
  // Precomputed O(1) first-match non-`kNone` HVL kind tables across scopes and classes.
  std::unordered_map<std::string_view, ir::HvlKind> scope_non_none_member_kind_;
  std::unordered_map<std::string_view, ir::HvlKind> class_non_none_field_kind_;

  // Precomputed conservative static read-only non-`ref` `input` container parameter bitmasks.
  struct SubprogReadOnlyInfo {
    uint64_t readonly_input_mask = 0u;
    std::vector<uint8_t> readonly_wide;
  };
  std::vector<SubprogReadOnlyInfo> subprog_readonly_inputs_;

  [[nodiscard]] bool IsReadOnlyInputArg(uint32_t sub_id, size_t arg_idx) const noexcept {
    if (sub_id >= subprog_readonly_inputs_.size()) {
      return false;
    }
    const SubprogReadOnlyInfo& info = subprog_readonly_inputs_[sub_id];
    if (arg_idx < 64u) {
      return (info.readonly_input_mask & (uint64_t{1} << arg_idx)) != 0u;
    }
    return arg_idx < info.readonly_wide.size() && info.readonly_wide[arg_idx] != 0u;
  }

  // Signal / unpacked array -> sensitive processes waiting on it (static continuous/gate/comb).
  std::vector<std::vector<ProcessId>> static_fanout;
  std::vector<std::vector<ProcessId>> array_fanout;
  std::vector<std::vector<ProcessId>> static_array_event_fanout_;
  std::vector<std::vector<ProcessId>> continuous_writers;

  struct StaticEdgeWaiter {
    ProcessId proc = ProcessId::Invalid();
    ir::IrEdge edge = ir::IrEdge::kLevel;
    const ir::IrExpr* iff_expr = nullptr;
  };
  struct StaticEdgeFanoutBuckets {
    std::vector<StaticEdgeWaiter> posedge;
    std::vector<StaticEdgeWaiter> negedge;
    std::vector<StaticEdgeWaiter> other;
    std::vector<ProcessId> batch_ff_posedge;
    std::vector<ProcessId> batch_ff_negedge;

    [[nodiscard]] bool Empty() const noexcept {
      return posedge.empty() && negedge.empty() && other.empty() && batch_ff_posedge.empty() &&
             batch_ff_negedge.empty();
    }
    [[nodiscard]] size_t TotalSize() const noexcept {
      return posedge.size() + negedge.size() + other.size() + batch_ff_posedge.size() +
             batch_ff_negedge.size();
    }
    template <typename Fn>
    void ForEach(Fn&& fn) const {
      for (const StaticEdgeWaiter& w : posedge) {
        fn(w);
      }
      for (const StaticEdgeWaiter& w : negedge) {
        fn(w);
      }
      for (const StaticEdgeWaiter& w : other) {
        fn(w);
      }
      for (ProcessId pid : batch_ff_posedge) {
        fn(StaticEdgeWaiter{.proc = pid, .edge = ir::IrEdge::kPosedge, .iff_expr = nullptr});
      }
      for (ProcessId pid : batch_ff_negedge) {
        fn(StaticEdgeWaiter{.proc = pid, .edge = ir::IrEdge::kNegedge, .iff_expr = nullptr});
      }
    }
  };
  /// Persistent edge-split fanout for static `always`/`always_ff` top-level event waits
  /// (registered once at Kernel construction; zero per-edge push/pop churn).
  std::vector<StaticEdgeFanoutBuckets> static_edge_fanout_;

  struct PendingFfBatch {
    SignalId sig = SignalId::Invalid();
    ir::IrEdge edge = ir::IrEdge::kPosedge;
    bool is_ambiguous = false;
  };
  std::vector<PendingFfBatch> pending_ff_batches_;
  std::vector<uint32_t> pending_ff_batch_gen_;
  std::vector<uint32_t> pending_ff_batch_idx_;
  uint32_t pending_ff_batch_cur_gen_ = 1u;
  std::vector<uint8_t> is_batch_ff_proc_;
  std::vector<uint32_t> batch_ff_seen_gen_;
  uint32_t batch_ff_cur_gen_ = 0u;
  bool batch_ff_perturbed_ = false;
  bool static_edges_armed_ = false;

  void ClearPendingFfBatches() noexcept {
    pending_ff_batches_.clear();
    if (++pending_ff_batch_cur_gen_ == 0u) {
      std::fill(pending_ff_batch_gen_.begin(), pending_ff_batch_gen_.end(), 0u);
      pending_ff_batch_cur_gen_ = 1u;
    }
  }

  [[nodiscard]] std::vector<PendingFfBatch> TakePendingFfBatches() noexcept {
    std::vector<PendingFfBatch> out = std::move(pending_ff_batches_);
    ClearPendingFfBatches();
    return out;
  }

  void QueuePendingFfBatch(SignalId sig, ir::IrEdge edge, bool pre_ambig) {
    if (!sig.IsValid()) {
      return;
    }
    if (pending_ff_batches_.empty()) {
      if (++pending_ff_batch_cur_gen_ == 0u) {
        std::fill(pending_ff_batch_gen_.begin(), pending_ff_batch_gen_.end(), 0u);
        pending_ff_batch_cur_gen_ = 1u;
      }
    }
    const size_t slot = sig.Index() * 2u + (edge == ir::IrEdge::kNegedge ? 1u : 0u);
    if (slot >= pending_ff_batch_gen_.size()) {
      pending_ff_batch_gen_.resize(slot + 2u, 0u);
      pending_ff_batch_idx_.resize(slot + 2u, 0u);
    }
    if (pending_ff_batch_gen_[slot] == pending_ff_batch_cur_gen_) {
      PendingFfBatch& existing = pending_ff_batches_[pending_ff_batch_idx_[slot]];
      existing.is_ambiguous = existing.is_ambiguous && pre_ambig;
      return;
    }
    pending_ff_batch_gen_[slot] = pending_ff_batch_cur_gen_;
    pending_ff_batch_idx_[slot] = static_cast<uint32_t>(pending_ff_batches_.size());
    pending_ff_batches_.push_back(PendingFfBatch{
        .sig = sig,
        .edge = edge,
        .is_ambiguous = pre_ambig,
    });
  }

  [[nodiscard]] bool HasActiveWork() const noexcept {
    return !active_queue.empty() || !pending_ff_batches_.empty();
  }

  /// Per-signal 1-byte hook bitmask gating `OnSignalChanged` fanout/observer probes.
  static constexpr uint8_t kHookStaticFanout = 1u << 0;
  static constexpr uint8_t kHookStaticEdge = 1u << 1;
  static constexpr uint8_t kHookCondWaiter = 1u << 2;
  static constexpr uint8_t kHookSampledClock = 1u << 3;
  static constexpr uint8_t kHookSva = 1u << 4;
  static constexpr uint8_t kHookEventCovOrClocking = 1u << 5;
  static constexpr uint8_t kHookDynamicWaiterOrAssignForce = 1u << 6;
  static constexpr uint8_t kHookGlsOrGateSwitch = 1u << 7;
  std::vector<uint8_t> signal_hook_flags_;
  static constexpr uint8_t kUniqueFfWriter = 1u << 0;
  static constexpr uint8_t kUniqueCombWriter = 1u << 1;
  std::vector<uint8_t> signal_unique_writer_flags_;
  bool in_comb_wave_commit_ = false;

  void SetSignalHookFlag(SignalId sig, uint8_t flag) noexcept {
    if (sig.IsValid() && sig.Index() < signal_hook_flags_.size()) {
      signal_hook_flags_[sig.Index()] |= flag;
    }
  }

  struct DynamicWaiter {
    ProcessId proc = ProcessId::Invalid();
    uint64_t wait_gen = 0;
    ir::IrEdge edge = ir::IrEdge::kLevel;
    const ir::IrExpr* iff_expr = nullptr;
    const ir::IrExpr* cb_iff_expr = nullptr;
    bool wake_in_observed = false;
  };
  struct CondWaiterSub {
    ProcessId proc = ProcessId::Invalid();
    uint64_t wait_gen = 0;
  };
  struct ExprEventWaiter {
    ProcessId proc = ProcessId::Invalid();
    uint64_t wait_gen = 0;
    const ir::IrExpr* expr = nullptr;
    ir::IrEdge edge = ir::IrEdge::kLevel;
    const ir::IrExpr* iff_expr = nullptr;
    Logic4 prev_val = Logic4::Zero(1);
    std::string prev_str;
    bool prev_is_string = false;
    uint64_t direct_obj_field_key = 0;
    bool needs_reindex_on_base_change = false;
    std::vector<uint64_t> registered_obj_fields;
  };
  [[nodiscard]] static constexpr uint64_t MakeObjFieldWaitKey(uint32_t obj_handle,
                                                              uint32_t field_idx) noexcept {
    return (static_cast<uint64_t>(obj_handle) << 32u) | static_cast<uint64_t>(field_idx);
  }
  [[nodiscard]] static constexpr uint64_t MakeLocalCellWaitKey(uint32_t cell_id) noexcept {
    return static_cast<uint64_t>(cell_id);
  }
  struct DynamicArrayWaiter {
    ProcessId proc = ProcessId::Invalid();
    uint64_t wait_gen = 0;
  };
  std::vector<std::vector<DynamicWaiter>> dynamic_waiters;
  std::vector<std::vector<DynamicArrayWaiter>> dynamic_array_waiters_;
  std::vector<std::vector<std::shared_ptr<ExprEventWaiter>>> expr_waiters_by_sig_;
  std::vector<std::vector<std::shared_ptr<ExprEventWaiter>>> expr_waiters_by_arr_;
  std::vector<std::vector<std::shared_ptr<ExprEventWaiter>>> expr_waiters_by_clocking_;
  std::unordered_map<uint64_t, std::vector<std::shared_ptr<ExprEventWaiter>>>
      expr_waiters_by_obj_field_;
  std::unordered_map<uint32_t, std::vector<uint64_t>> proc_waiting_obj_field_keys_;
  std::vector<std::shared_ptr<ExprEventWaiter>> expr_event_waiters_always_poll_;
  std::vector<ProcessId> cond_waiters;  ///< Suspended `wait (expr)` processes (IEEE §9.4.3).
  std::vector<std::vector<CondWaiterSub>> cond_waiters_by_sig_;
  std::vector<std::vector<CondWaiterSub>> cond_waiters_by_arr_;
  std::vector<ProcessId> cond_waiters_always_poll_;
  std::vector<ProcessId> dirty_cond_waiters_;
  std::vector<uint8_t> cond_waiter_dirty_;

  /// Live pass-by-reference argument binding (IEEE 1800-2023 §13.5.2).
  struct RefBinding {
    const ir::IrLvalue* lval = nullptr;
    std::vector<Logic4>* sync_locals = nullptr;
    std::vector<uint32_t>* sync_shared_cells = nullptr;
    const std::vector<std::optional<RefBinding>>* sync_ref_bindings = nullptr;
    const std::vector<ir::LocalSlotMeta>* caller_local_metas = nullptr;
    std::optional<size_t> proc_frame_owner;
    ProcessId sync_proc_owner = ProcessId::Invalid();
    ObjectId caller_this = ObjectId::Invalid();
    ArrayId fixed_array = ArrayId::Invalid();
    uint32_t queue_handle = 0;
    std::shared_ptr<const uint8_t> queue_token;
    bool is_const = false;
  };

  /// IEEE 1800-2023 §4.4 scheduling regions matching `EDA-Lean/Spec/IEEE1800/SchedulerSem.lean`.
  enum class SimRegion : uint8_t {
    kPreponed = 0,
    kActive = 1,
    kInactive = 2,
    kNba = 3,
    kObserved = 4,
    kReactive = 5,
    kReInactive = 6,
    kReNba = 7,
    kPostponed = 8,
  };

  /// Pre-resolved `output`/`inout` copy-out target captured at call entry (IEEE 1800 §13.3.1).
  struct CapturedOutTarget {
    enum class Kind : uint8_t {
      kFallback = 0,
      kNoop,
      kSignal,
      kArray,
      kArraySlice,
      kArraySliceOob,
      kLocal,
      kConcat,
      kFixedArrayRefElem,
      kStringChar,
      kHvlContainerElem,
      kObjField,
    };
    Kind kind = Kind::kFallback;
    const ir::IrLvalue* orig = nullptr;
    SignalId sig = SignalId::Invalid();
    ArrayId arr = ArrayId::Invalid();
    uint32_t slot = 0;
    uint32_t linear_idx = 0;
    uint32_t handle = 0;
    ir::HvlKind hvl_kind = ir::HvlKind::kNone;
    int64_t int_key = 0;
    uint64_t u64_pos = 0;
    std::string str_key;
    bool key_is_str = false;
    bool key_valid = false;
    bool has_slice = false;
    detail::ResolvedBitSlice slice{};
    std::vector<CapturedOutTarget> parts;
  };

  /// Out-of-line state for a suspended blocking intra-assignment delay (`= #d`, IEEE §9.4.5).
  struct PendingBlockingIntraDelay {
    enum class Kind : uint8_t {
      kLval = 0,
      kWholeArray = 1,
    };
    Kind kind = Kind::kLval;
    CapturedOutTarget target;
    Logic4 rhs_val;
    std::string rhs_str;
    bool rhs_is_string = false;
    bool is_stream_rhs = false;
    ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone;
    ArrayId whole_arr = ArrayId::Invalid();
    std::vector<Logic4> array_snap;
  };

  /// Cold out-of-line payload owned by `ExecFrame` for `kTaskCall`, `kDpiTaskResume`, and
  /// `kBlockingIntraDelay`.
  struct TaskCallPayload {
    const std::vector<std::optional<ir::IrLvalue>>* out_lvals = nullptr;
    std::vector<std::optional<CapturedOutTarget>> captured_out_targets;  ///< Call-entry targets.
    std::vector<std::optional<RefBinding>> ref_bindings;                 ///< Live `ref` bindings.
    std::vector<Logic4> saved_locals;                ///< Caller locals restored on return.
    std::vector<uint32_t> saved_shared_local_cells;  ///< Caller shared-cell table restored.
    std::shared_ptr<DpiTaskFiberSession> dpi_fiber;
    std::vector<DpiArgVal> dpi_export_result_args;
    DpiArgVal dpi_export_result_ret;
    std::unique_ptr<PendingBlockingIntraDelay> blocking_intra_delay;  ///< Pending `= #d` commit.
    ObjectId saved_this = ObjectId::Invalid();                        ///< Caller `this` restored.
    uint32_t dpi_export_sub_id = 0;
    int32_t prev_task_frame_idx = -1;  ///< Previous enclosing `kTaskCall` frame index.
  };

  /// Procedural execution stack frame (supports arbitrary suspension inside tasks & loops).
  struct ExecFrame {
    enum class Kind : uint8_t {
      kStmt,
      kBlock,
      kFor,
      kWhile,
      kRepeat,
      kForever,
      kAlwaysLoop,
      kTaskCall,
      kCycleDelay,
      kDpiTaskResume,
      kBlockingIntraDelay,
    };
    Kind kind = Kind::kStmt;
    uint32_t subprogram_id = 0;  ///< For `kTaskCall` or `kDpiTaskResume` (import subprogram ID).
    const ir::IrStmt* stmt = nullptr;
    size_t index = 0;       ///< Next statement index in block/task, or phase in `For`/`While`.
    int64_t remaining = 0;  ///< Remaining count for `Repeat` or `CycleDelay` (`##N`).
    std::unique_ptr<TaskCallPayload> payload;  ///< Cold payload for task/DPI/intra-delay frames.
    SignalId cycle_clk = SignalId::Invalid();
    ir::IrEdge cycle_edge = ir::IrEdge::kPosedge;

    [[nodiscard]] TaskCallPayload& EnsurePayload() {
      if (payload == nullptr) {
        payload = std::make_unique<TaskCallPayload>();
      }
      return *payload;
    }
    [[nodiscard]] const TaskCallPayload* Payload() const noexcept { return payload.get(); }
  };
  static_assert(sizeof(ExecFrame) <= 64, "ExecFrame must remain compact (<= 64 B)");

  enum class ProcLifecycle : uint8_t {
    kReady = 0,
    kRunning = 1,
    kBlocked = 2,
    kFinished = 3,
    kKilled = 4,
  };

  enum class ProcWaitKind : uint8_t {
    kNone = 0,
    kEvent = 1,
    kDelay = 2,
    kInactiveZero = 3,
    kFork = 4,
    kSemaphore = 5,
    kMailbox = 6,
    kCondWait = 7,
    kAwait = 8,
    kExpect = 9,
    kCycleDelay = 10,
    kWaitOrder = 11,
  };

  enum class SimTermState : uint8_t {
    kRunning = 0,
    kFinishedBySysTask = 1,
    kStoppedBySvStop = 2,
    kStoppedExternally = 3,
    kEventExhausted = 4,
  };

  // Alignment-packed (8-byte -> 4-byte -> 1-byte) to minimize padding holes.
  struct ProcRuntime {
    std::vector<ExecFrame> frames;
    std::vector<Logic4> locals;
    std::vector<uint32_t>
        shared_local_cells;  ///< Parallel to `locals`: >0 => `HvlHeap::local_cells_`.
    std::vector<ProcessId> await_waiters;
    std::vector<SignalId> waiting_signals;
    std::vector<ArrayId> waiting_arrays;
    std::unique_ptr<std::vector<ProcessId>> child_procs;  ///< Live forked children (lazy alloc).
    const ir::IrStmt* static_event_wait_stmt = nullptr;   ///< Static top-level EventWaitIrStmt.
    uint64_t wait_gen = 0;                                ///< Monotonic wait generation counter.
    uint64_t waiting_delay_time = UINT64_MAX;             ///< Exact `time_wheel` key when delayed.
    uint64_t last_deferred_assert_time = UINT64_MAX;
    uint64_t rng_state = 0;  ///< Per-process RNG state (IEEE §9.7 / §18.14).
    std::optional<uint32_t>
        origin_subprogram_id;            ///< Enclosing subprogram for `fork` inside task/func.
    int32_t active_task_frame_idx = -1;  ///< Cached index of topmost `kTaskCall` frame, or -1.
    ScopeId owner_scope = ScopeId::Invalid();
    ScopeId program_scope = ScopeId::Invalid();
    SignalId last_clock_sig = SignalId::Invalid();
    ProcessId parent_proc = ProcessId::Invalid();
    ProcessId await_target = ProcessId::Invalid();
    uint32_t waiting_sva_mon = UINT32_MAX;
    uint32_t fork_group_id = 0;
    uint32_t waiting_fork_group = 0;  ///< 0 = any group (`wait fork`), >0 = specific `fork..join`.
    ObjectId current_this = ObjectId::Invalid();
    ProcLifecycle lifecycle = ProcLifecycle::kReady;
    ProcWaitKind wait_kind = ProcWaitKind::kNone;
    ir::IrEdge last_clock_edge = ir::IrEdge::kPosedge;
    bool suspended = false;
    bool resume_pending =
        false;  ///< Ready event/delay fired while `suspended == true` (IEEE §9.7).
    bool pending_ambiguous_edge = false;
    bool pending_definite_edge = false;
    bool queued_active = false;
    bool is_reactive = false;
    bool wait_any_mode = false;
    bool rng_initialized = false;
    bool uses_static_edge_fanout = false;
    bool waiting_on_static_event = false;
    bool gc_registered = false;

    void PushTaskCallFrame(ExecFrame&& f) {
      assert(f.kind == ExecFrame::Kind::kTaskCall);
      f.EnsurePayload().prev_task_frame_idx = active_task_frame_idx;
      active_task_frame_idx = static_cast<int32_t>(frames.size());
      frames.push_back(std::move(f));
    }

    void PopFrame() noexcept {
      assert(!frames.empty());
      const int32_t top_idx = static_cast<int32_t>(frames.size() - 1u);
      if (top_idx == active_task_frame_idx) {
        active_task_frame_idx =
            (frames.back().payload != nullptr) ? frames.back().payload->prev_task_frame_idx : -1;
      }
      frames.pop_back();
    }

    void RecomputeActiveTaskFrameIdx() noexcept {
      int32_t prev = -1;
      for (size_t i = 0; i < frames.size(); ++i) {
        if (frames[i].kind == ExecFrame::Kind::kTaskCall) {
          if (frames[i].payload != nullptr) {
            frames[i].payload->prev_task_frame_idx = prev;
          }
          prev = static_cast<int32_t>(i);
        }
      }
      active_task_frame_idx = prev;
    }

    [[nodiscard]] bool VerifyActiveTaskFrameIdx() const noexcept {
      int32_t expected = -1;
      for (size_t i = frames.size(); i-- > 0;) {
        if (frames[i].kind == ExecFrame::Kind::kTaskCall) {
          expected = static_cast<int32_t>(i);
          break;
        }
      }
      return expected == active_task_frame_idx;
    }

    void AddChildProc(ProcessId child) {
      if (child_procs == nullptr) {
        child_procs = std::make_unique<std::vector<ProcessId>>();
      }
      child_procs->push_back(child);
    }

    [[nodiscard]] bool IsTerminal() const noexcept {
      return lifecycle == ProcLifecycle::kFinished || lifecycle == ProcLifecycle::kKilled;
    }
    [[nodiscard]] bool IsFinished() const noexcept { return lifecycle == ProcLifecycle::kFinished; }
    [[nodiscard]] bool IsKilled() const noexcept { return lifecycle == ProcLifecycle::kKilled; }
    [[nodiscard]] bool IsBlocked() const noexcept { return lifecycle == ProcLifecycle::kBlocked; }
    [[nodiscard]] bool IsBlockedOn(ProcWaitKind kind) const noexcept {
      return lifecycle == ProcLifecycle::kBlocked && wait_kind == kind;
    }
    [[nodiscard]] bool IsReady() const noexcept { return lifecycle == ProcLifecycle::kReady; }
    [[nodiscard]] bool CheckInvariant() const noexcept {
      if (lifecycle == ProcLifecycle::kBlocked) {
        return wait_kind != ProcWaitKind::kNone;
      }
      return wait_kind == ProcWaitKind::kNone;
    }
  };

  std::vector<ProcRuntime> procs;
  HvlHeap hvl_heap;
  std::vector<ObjectId> pinned_objects;
  std::vector<std::string> string_signals;
  std::vector<std::string> preponed_string_signals;
  std::vector<uint32_t> string_signal_ids_;
  StateBuffer preponed_state;
  std::unordered_map<uint32_t, QueueSlot> preponed_queues_;
  std::unordered_map<uint32_t, DynArraySlot> preponed_dyn_arrays_;
  std::unordered_map<uint32_t, AssocArraySlot> preponed_assoc_arrays_;
  std::vector<std::unordered_map<uint64_t, uint32_t>> sim_array_view_handles_;
  std::vector<std::unordered_map<uint64_t, uint32_t>> sim_array_aux_view_handles_;
  static constexpr uint64_t MakeSimArraySliceKey(uint32_t prefix_len,
                                                 uint32_t prefix_linear) noexcept {
    return (static_cast<uint64_t>(prefix_len) << 32u) | prefix_linear;
  }
  void InvalidateSimArrayViews(ArrayId arr) noexcept {
    if (arr.IsValid() && arr.Index() < sim_array_view_handles_.size() &&
        !sim_array_view_handles_[arr.Index()].empty()) {
      sim_array_view_handles_[arr.Index()].clear();
    }
  }
  std::vector<uint32_t> nba_event_triggers;
  std::vector<uint32_t> re_nba_event_triggers;
  uint32_t next_fork_group_id = 1;

  struct NbaSignalWrite {
    SignalId sig = SignalId::Invalid();
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
    ProcessId driver = ProcessId::Invalid();
    NetId net_id = NetId::Invalid();
    DriverId net_driver = DriverId::Invalid();
  };

  struct NbaArrayWrite {
    ArrayId arr = ArrayId::Invalid();
    uint32_t linear_idx = 0;
    std::optional<int64_t> slice_lsb;
    uint32_t slice_width = 0;
    Logic4 value;
  };

  struct StrobeEntry {
    const ir::DisplayIrStmt* stmt = nullptr;
    std::vector<Logic4> locals_snapshot;
  };

  struct FileStrobeEntry {
    int32_t fd = 0;
    const ir::FileIoIrStmt* stmt = nullptr;
    std::vector<Logic4> locals_snapshot;
    ScopeId owner_scope = ScopeId::Invalid();
  };

  /// Cold out-of-line queues owned lazily by `TimeSlot` only when non-delay events are scheduled.
  struct TimeSlotExtras {
    std::vector<std::pair<uint32_t, bool>>
        delayed_event_triggers;  ///< `{event_handle, is_reactive}`.
    std::vector<NbaSignalWrite> delayed_nba_signals;
    std::vector<NbaArrayWrite> delayed_nba_arrays;
    std::vector<NbaSignalWrite> delayed_re_nba_signals;
    std::vector<NbaArrayWrite> delayed_re_nba_arrays;
    std::vector<Kernel::ExternalCallback> start_of_sim_time_callbacks;
    std::vector<Kernel::ExternalCallback> ext_callbacks;
    std::vector<Kernel::ExternalCallback> nba_synch_callbacks;
    std::vector<Kernel::ExternalCallback> rw_synch_callbacks;
    std::vector<Kernel::ExternalCallback> ro_synch_callbacks;
    std::vector<Kernel::ExternalCallback> end_of_sim_time_callbacks;
  };

  struct TimeSlot {
    std::vector<ProcessId> wake_procs;
    std::unique_ptr<TimeSlotExtras> extras;

    [[nodiscard]] TimeSlotExtras& EnsureExtras() {
      if (extras == nullptr) {
        extras = std::make_unique<TimeSlotExtras>();
      }
      return *extras;
    }
  };
  static_assert(sizeof(TimeSlot) <= 32, "TimeSlot must remain compact (<= 32 B)");

  struct WaitOrderWaiter {
    ProcessId proc = ProcessId::Invalid();
    std::vector<uint32_t> event_handles;
    size_t next_idx = 0;
    const ir::IrStmt* pass_stmt = nullptr;
    const ir::IrStmt* fail_stmt = nullptr;
    SourceLoc loc = SourceLoc::Unknown();
  };
  std::vector<WaitOrderWaiter> wait_order_waiters;

  struct DeferredAssertEntry {
    ProcessId owner_proc = ProcessId::Invalid();
    ScopeId scope = ScopeId::Invalid();
    std::string subprogram_full_path;
    uint64_t time = 0;
    const ir::IrStmt* stmt = nullptr;
    bool passed = false;
    std::string evaluated_text;
    std::string sampled_display;
    std::vector<Logic4> locals_snapshot;
  };

  struct ActiveMonitor {
    const ir::DisplayIrStmt* stmt = nullptr;
    std::vector<Logic4> locals_snapshot;
    std::vector<std::string> last_arg_vals;
    bool force_next = false;
    bool enabled = true;
  };

  std::deque<ProcessId> active_queue;
  std::deque<ProcessId> inactive_queue;
  std::vector<detail::NarrowWrite64> narrow_nba_queue;
  std::vector<NbaSignalWrite> nba_signal_queue;
  std::vector<NbaArrayWrite> nba_array_queue;
  std::deque<ProcessId> reactive_queue;
  std::deque<ProcessId> re_inactive_queue;
  std::vector<NbaSignalWrite> re_nba_signal_queue;
  std::vector<NbaArrayWrite> re_nba_array_queue;
  std::vector<DeferredAssertEntry> observed_deferred_asserts;
  std::vector<DeferredAssertEntry> final_deferred_asserts;
  std::vector<StrobeEntry> strobe_queue;
  std::vector<FileStrobeEntry> file_strobe_queue;
  ActiveMonitor active_monitor;
  std::vector<bool> program_scope_exited;
  std::vector<ScopeId> all_program_scopes;
  bool pending_implicit_finish = false;
  std::vector<Kernel::ExternalCallback> start_of_sim_time_callbacks;
  std::vector<Kernel::ExternalCallback> next_start_of_sim_time_callbacks;
  std::vector<Kernel::ExternalCallback> nba_synch_callbacks;
  std::vector<Kernel::ExternalCallback> rw_synch_callbacks;
  std::vector<Kernel::ExternalCallback> ro_synch_callbacks;
  std::vector<Kernel::ExternalCallback> end_of_sim_time_callbacks;
  std::vector<Kernel::ExternalCallback> next_sim_time_callbacks;
  std::map<uint64_t, TimeSlot> time_wheel;
  std::optional<Error> runtime_error;

  ir::PartitionPlan plan;
  DesignLayoutCertificate layout_cert;
  uint64_t fastpath_eval_count = 0;
  std::vector<detail::SimWriteLog> parallel_logs;
  std::vector<detail::NarrowWriteLog> parallel_narrow_logs;
  std::vector<std::vector<ProcessId>> parallel_per_part;
  detail::ParallelWavePoolPtr wave_pool;
  detail::TemplateBytecodeRuntime template_bc;
  std::vector<detail::SvaFastMeta> sva_fast_meta_;
  DerivedExecCacheStats derived_cache_stats_;

  uint64_t error_count = 0;
  uint64_t fatal_count = 0;
  std::vector<IllegalBinHit> illegal_bin_hits;
  std::vector<PowerDomainEvent> power_events;
  std::vector<PstTransitionEvent> pst_transitions;
  std::vector<Logic4> lp_prev_state;
  struct EventCovTrigger {
    uint32_t cg_handle = 0;
    uint32_t cg_id = 0;
  };
  std::vector<EventCovTrigger> event_cov_triggers;
  std::vector<std::vector<EventCovTrigger>> event_cov_by_signal_;
  std::vector<uint32_t> pending_cov_samples;
  std::vector<uint32_t> pending_cov_sample_gen_;
  uint32_t pending_cov_cur_gen_ = 1u;

  void QueuePendingCovSample(uint32_t cg_handle) {
    if (pending_cov_samples.empty()) {
      if (++pending_cov_cur_gen_ == 0u) {
        std::fill(pending_cov_sample_gen_.begin(), pending_cov_sample_gen_.end(), 0u);
        pending_cov_cur_gen_ = 1u;
      }
    }
    if (cg_handle >= pending_cov_sample_gen_.size()) {
      pending_cov_sample_gen_.resize(static_cast<size_t>(cg_handle) + 1u, 0u);
    }
    if (pending_cov_sample_gen_[cg_handle] != pending_cov_cur_gen_) {
      pending_cov_sample_gen_[cg_handle] = pending_cov_cur_gen_;
      pending_cov_samples.push_back(cg_handle);
    }
  }

  [[nodiscard]] std::vector<uint32_t> TakePendingCovSamples() noexcept {
    std::vector<uint32_t> out = std::move(pending_cov_samples);
    pending_cov_samples.clear();
    if (++pending_cov_cur_gen_ == 0u) {
      std::fill(pending_cov_sample_gen_.begin(), pending_cov_sample_gen_.end(), 0u);
      pending_cov_cur_gen_ = 1u;
    }
    return out;
  }

  // O(1) active named-block index: block label (pointing into immutable IR) -> active processes.
  std::unordered_map<std::string_view, std::vector<ProcessId>> active_named_blocks_;

  void RegisterActiveNamedBlock(std::string_view label, ProcessId pid) {
    if (!label.empty() && pid.IsValid()) {
      active_named_blocks_[label].push_back(pid);
    }
  }

  void UnregisterActiveNamedBlock(std::string_view label, ProcessId pid) noexcept {
    if (label.empty() || !pid.IsValid()) {
      return;
    }
    const auto it = active_named_blocks_.find(label);
    if (it == active_named_blocks_.end()) {
      return;
    }
    auto& vec = it->second;
    for (size_t i = vec.size(); i-- > 0;) {
      if (vec[i] == pid) {
        vec[i] = vec.back();
        vec.pop_back();
        break;
      }
    }
    if (vec.empty()) {
      active_named_blocks_.erase(it);
    }
  }

  void UnregisterAllNamedBlocksForProc(ProcessId pid) noexcept {
    if (!pid.IsValid() || pid.Index() >= procs.size()) {
      return;
    }
    for (const ExecFrame& f : procs[pid.Index()].frames) {
      if (f.kind == ExecFrame::Kind::kBlock && f.stmt != nullptr) {
        if (const auto* blk = std::get_if<ir::BlockIrStmt>(&f.stmt->node);
            blk != nullptr && !blk->label.empty()) {
          UnregisterActiveNamedBlock(blk->label, pid);
        }
      }
    }
  }

  void PopFrameTrackingNamedBlock(ProcessId pid) noexcept {
    ProcRuntime& pr = procs[pid.Index()];
    if (!pr.frames.empty()) {
      const ExecFrame& top = pr.frames.back();
      if (top.kind == ExecFrame::Kind::kBlock && top.stmt != nullptr) {
        if (const auto* blk = std::get_if<ir::BlockIrStmt>(&top.stmt->node);
            blk != nullptr && !blk->label.empty()) {
          UnregisterActiveNamedBlock(blk->label, pid);
        }
      }
      pr.PopFrame();
    }
  }

  void RebuildActiveNamedBlocks() {
    active_named_blocks_.clear();
    for (size_t pi = 0u; pi < procs.size(); ++pi) {
      if (procs[pi].IsTerminal()) {
        continue;
      }
      const ProcessId pid(static_cast<uint32_t>(pi));
      for (const ExecFrame& f : procs[pi].frames) {
        if (f.kind == ExecFrame::Kind::kBlock && f.stmt != nullptr) {
          if (const auto* blk = std::get_if<ir::BlockIrStmt>(&f.stmt->node);
              blk != nullptr && !blk->label.empty()) {
            RegisterActiveNamedBlock(blk->label, pid);
          }
        }
      }
    }
  }

  // Precomputed GC root tables (populated once in `InitGcRoots`).
  struct GcRootSignal {
    uint32_t sig_idx = 0;
    bool is_struct_str = false;
  };
  struct GcRootArray {
    uint32_t arr_idx = 0;
    bool is_struct_embedded = false;
  };
  std::vector<uint32_t> gc_known_embedded_offsets_;
  std::vector<GcRootSignal> gc_root_hvl_signals_;
  std::vector<GcRootArray> gc_root_hvl_arrays_;
  std::vector<uint32_t> gc_sva_monitors_with_locals_;
  std::vector<uint32_t> gc_hvl_procs_;
  uint64_t gc_next_threshold_ = kDefaultHvlGcThreshold;
  static constexpr uint64_t kDefaultHvlGcByteThreshold = 32ULL * 1024ULL * 1024ULL;
  uint64_t gc_next_byte_threshold_ = kDefaultHvlGcByteThreshold;

  VcdWriter vcd;
  std::string stdout_buf;
  bool capture_stdout = true;
  std::function<void(std::string_view)> stdout_sink;
  std::function<void()> stdout_flush_sink;

  void EmitStdout(std::string_view text) {
    if (text.empty()) {
      return;
    }
    if (capture_stdout) {
      stdout_buf.append(text);
    }
    if (stdout_sink) {
      stdout_sink(text);
    }
  }

  void FlushStdout() noexcept {
    if (stdout_flush_sink) {
      stdout_flush_sink();
    }
  }

  bool initialized = false;
  SimTermState term_state = SimTermState::kRunning;
  SimRegion current_region = SimRegion::kPreponed;
  bool final_blocks_ran = false;
  bool running_final_blocks = false;
  bool final_stop_requested = false;
  bool time_slot_settled = false;
  bool preponed_captured = false;
  bool preponed_synced_once_ = false;
  bool needs_preponed_signals = false;
  bool needs_preponed_arrays = false;
  bool needs_preponed_hvl_containers = false;
  bool preponed_all_signals_ = false;
  bool preponed_all_arrays_ = false;
  std::vector<SignalId> preponed_needed_signals_;
  std::vector<ArrayId> preponed_needed_arrays_;

  [[nodiscard]] bool UseSelectivePreponedArrays(size_t total_arrs) const noexcept {
    return needs_preponed_arrays && !preponed_all_arrays_ && total_arrs > 0u &&
           preponed_needed_arrays_.size() < total_arrs;
  }

  [[nodiscard]] bool UseSelectivePreponedSignals(size_t total_sigs,
                                                 size_t total_arrs) const noexcept {
    return needs_preponed_signals && !preponed_all_signals_ && total_sigs > 0u &&
           preponed_needed_signals_.size() * 4u < total_sigs &&
           (!needs_preponed_arrays || UseSelectivePreponedArrays(total_arrs));
  }

  [[nodiscard]] bool NeedsDirtyTrackingForPreponed(const StateBuffer& state) const noexcept {
    const bool sel_arrs = UseSelectivePreponedArrays(state.ArrayCount());
    const bool sel_sigs = UseSelectivePreponedSignals(state.SignalCount(), state.ArrayCount());
    const bool need_sig_dt = needs_preponed_signals && !sel_sigs;
    const bool need_arr_dt = needs_preponed_arrays && !sel_arrs;
    return need_sig_dt || need_arr_dt;
  }

  [[nodiscard]] bool HasNoSignalObservers(SignalId sig) const noexcept {
    return !phase_profile_enabled_ && lp_prev_state.empty() && !debugger.HasActiveBreakpoints() &&
           !HookWantsSignalChanges() &&
           (owner_kernel_ == nullptr || owner_kernel_->code_cov_ == nullptr) && !vcd.IsOpen() &&
           (gls_timing == nullptr || in_gls_commit_ || !gls_timing->IsTimedSignal(sig));
  }

  [[nodiscard]] bool CanFilterParallelUnchangedWrites(bool for_ff_nba) const noexcept {
    if (gls_timing != nullptr || gate_switch != nullptr || !proc_assigns.empty() ||
        xprop_overlay_ != nullptr || !active_hdl_mirrors_.empty() ||
        signal_unique_writer_flags_.empty() ||
        (owner_kernel_ != nullptr && owner_kernel_->lp_ != nullptr)) {
      return false;
    }
    if (!for_ff_nba) {
      if (owner_kernel_ != nullptr) {
        if (owner_kernel_->vpi_ckpt_hook_ != nullptr) return false;
        if (owner_kernel_->hook_ != nullptr && owner_kernel_->hook_->MayMutateState() &&
            (HookWantsSignalChanges() || WantsBranchDecisions())) {
          return false;
        }
      }
      return true;
    }
    return !active_slice_interactive && !active_slice_delta_bounded &&
           !debugger.HasActiveBreakpoints() &&
           (owner_kernel_ == nullptr ||
            (owner_kernel_->hook_ == nullptr && owner_kernel_->vpi_ckpt_hook_ == nullptr));
  }

  [[nodiscard]] bool CanDropUnchangedParallelSigWrite(const StateBuffer& state, SignalId sig,
                                                      uint8_t req_flag,
                                                      const std::optional<int64_t>& slice_lsb,
                                                      const Logic4& val) const noexcept {
    return !slice_lsb.has_value() && sig.IsValid() &&
           sig.Index() < signal_unique_writer_flags_.size() &&
           (signal_unique_writer_flags_[sig.Index()] & req_flag) != 0u &&
           state.DrivenEqualsUnchecked(sig, val);
  }

  template <typename Vec>
  void FilterUnchangedSigWrites(const StateBuffer& state, Vec& vec, size_t start_idx,
                                uint8_t req_flag) const noexcept {
    const size_t sz = vec.size();
    if (start_idx >= sz) return;
    if (sz == start_idx + 1u) [[likely]] {
      const auto& w = vec[start_idx];
      if (CanDropUnchangedParallelSigWrite(state, w.sig, req_flag, w.slice_lsb, w.value)) {
        vec.pop_back();
      }
      return;
    }
    size_t widx = start_idx;
    for (size_t i = start_idx; i < sz; ++i) {
      if (CanDropUnchangedParallelSigWrite(state, vec[i].sig, req_flag, vec[i].slice_lsb,
                                           vec[i].value))
        continue;
      if (widx != i) vec[widx] = std::move(vec[i]);
      ++widx;
    }
    vec.resize(widx);
  }

  [[nodiscard]] const std::string& ReadStringSignal(const StateBuffer& state,
                                                    SignalId sid) const noexcept {
    static const std::string kEmpty;
    if (!sid.IsValid()) {
      return kEmpty;
    }
    if (&state == &preponed_state && preponed_captured &&
        sid.Index() < preponed_string_signals.size()) {
      return preponed_string_signals[sid.Index()];
    }
    return (sid.Index() < string_signals.size()) ? string_signals[sid.Index()] : kEmpty;
  }
  bool pre_timestep_ran_at_now = false;
  bool active_slice_interactive = false;
  bool active_slice_delta_bounded = false;

  [[nodiscard]] bool HookWantsSignalChanges() const noexcept {
    return owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr &&
           owner_kernel_->hook_->WantsSignalChanges();
  }

  [[nodiscard]] bool HookWantsDeltaEvents() const noexcept {
    return owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr &&
           owner_kernel_->hook_->WantsDeltaEvents();
  }

  [[nodiscard]] bool WantsBranchDecisions() const noexcept {
    return owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr &&
           owner_kernel_->hook_->WantsBranchDecisions();
  }

  void RegisterGcHvlProc(ProcessId pid) {
    if (!pid.IsValid() || pid.Index() >= procs.size()) {
      return;
    }
    ProcRuntime& pr = procs[pid.Index()];
    if (!pr.gc_registered) {
      pr.gc_registered = true;
      gc_hvl_procs_.push_back(pid.raw);
    }
  }

  [[nodiscard]] bool IsStaticRefSlot(uint32_t slot) const noexcept {
    if (active_ref_bindings_ == nullptr || slot >= active_ref_bindings_->size() ||
        !(*active_ref_bindings_)[slot].has_value()) {
      return false;
    }
    const RefBinding& rb = *(*active_ref_bindings_)[slot];
    if (rb.fixed_array.IsValid()) {
      return true;
    }
    return rb.lval != nullptr &&
           (std::holds_alternative<ir::SignalLval>(rb.lval->target) ||
            std::holds_alternative<std::unique_ptr<ir::ArrayLval>>(rb.lval->target));
  }

  [[nodiscard]] bool IsAutoLocalExpr(const ir::IrExpr* expr) const noexcept {
    if (expr == nullptr) {
      return false;
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr->node); lr != nullptr) {
      return !IsStaticRefSlot(lr->slot);
    }
    return false;
  }

  [[nodiscard]] const QueueSlot* LookupPreponedQueue(const StateBuffer& state, uint32_t h,
                                                     bool allow_preponed = true) const noexcept {
    if (allow_preponed && &state == &preponed_state && preponed_captured &&
        needs_preponed_hvl_containers) {
      if (const auto it = preponed_queues_.find(h); it != preponed_queues_.end()) {
        return &it->second;
      }
    }
    return hvl_heap.GetQueue(h);
  }

  [[nodiscard]] const DynArraySlot* LookupPreponedDynArray(
      const StateBuffer& state, uint32_t h, bool allow_preponed = true) const noexcept {
    if (allow_preponed && &state == &preponed_state && preponed_captured &&
        needs_preponed_hvl_containers) {
      if (const auto it = preponed_dyn_arrays_.find(h); it != preponed_dyn_arrays_.end()) {
        return &it->second;
      }
    }
    return hvl_heap.GetDynArray(h);
  }

  [[nodiscard]] const AssocArraySlot* LookupPreponedAssocArray(
      const StateBuffer& state, uint32_t h, bool allow_preponed = true) const noexcept {
    if (allow_preponed && &state == &preponed_state && preponed_captured &&
        needs_preponed_hvl_containers) {
      if (const auto it = preponed_assoc_arrays_.find(h); it != preponed_assoc_arrays_.end()) {
        return &it->second;
      }
    }
    return hvl_heap.GetAssocArray(h);
  }

  void CapturePreponedAuxState() {
    sim_array_aux_view_handles_.clear();
    if (!string_signal_ids_.empty()) {
      if (preponed_string_signals.size() < string_signals.size()) {
        preponed_string_signals.resize(string_signals.size());
      }
      for (uint32_t idx : string_signal_ids_) {
        if (idx < string_signals.size()) {
          preponed_string_signals[idx] = string_signals[idx];
        }
      }
    }
    if (!clocking_sampled_values.empty() &&
        (clocking_sampled_dirty ||
         preponed_clocking_sampled_values.size() != clocking_sampled_values.size() ||
         preponed_clocking_sampled_arrays.size() != clocking_sampled_arrays.size())) {
      preponed_clocking_sampled_values = clocking_sampled_values;
      preponed_clocking_sampled_arrays = clocking_sampled_arrays;
      preponed_clocking_has_sampled = clocking_has_sampled;
      clocking_sampled_dirty = false;
    }
    if (needs_preponed_hvl_containers) {
      preponed_queues_.clear();
      const auto& qs = hvl_heap.Queues();
      for (uint32_t id = 1u; id < qs.size(); ++id) {
        if (hvl_heap.IsQueueAlive(id)) {
          preponed_queues_.emplace(id, qs[id]);
        }
      }
      preponed_dyn_arrays_.clear();
      const auto& das = hvl_heap.DynArrays();
      for (uint32_t id = 1u; id < das.size(); ++id) {
        if (hvl_heap.IsDynArrayAlive(id)) {
          preponed_dyn_arrays_.emplace(id, das[id]);
        }
      }
      preponed_assoc_arrays_.clear();
      const auto& aas = hvl_heap.AssocArrays();
      for (uint32_t id = 1u; id < aas.size(); ++id) {
        if (hvl_heap.IsAssocArrayAlive(id)) {
          preponed_assoc_arrays_.emplace(id, aas[id]);
        }
      }
    }
  }

  void ClearPreponedAuxState() noexcept {
    preponed_string_signals.clear();
    preponed_clocking_sampled_values.clear();
    preponed_clocking_sampled_arrays.clear();
    preponed_clocking_has_sampled.clear();
    clocking_sampled_dirty = true;
    preponed_queues_.clear();
    preponed_dyn_arrays_.clear();
    preponed_assoc_arrays_.clear();
    sim_array_aux_view_handles_.clear();
  }

  void CapturePreponedState(const StateBuffer& state) {
    if (!needs_preponed_signals && !needs_preponed_arrays) {
      preponed_captured = false;
      return;
    }
    const auto t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
    const bool sel_arrs = UseSelectivePreponedArrays(state.ArrayCount());
    const bool sel_sigs = UseSelectivePreponedSignals(state.SignalCount(), state.ArrayCount());
    size_t synced_sigs = 0u;
    if (!preponed_synced_once_) {
      if (needs_preponed_arrays && !sel_arrs) {
        preponed_state.CopyAllPlanesFrom(state);
      } else {
        preponed_state.CopySignalPlanesFrom(state);
        if (needs_preponed_arrays) {
          preponed_state.CopySelectedArraysFrom(state, preponed_needed_arrays_);
        }
      }
      if (state.HasDirtyTracking()) {
        if (sel_sigs) {
          state.SuspendDirtyTracking();
        } else {
          state.ResetDirtyTracking();
        }
      }
      preponed_synced_once_ = true;
      synced_sigs = sel_sigs ? preponed_needed_signals_.size() : state.SignalCount();
    } else if (sel_sigs) {
      synced_sigs = preponed_state.SyncSelectedSignalPlanesFrom(state, preponed_needed_signals_);
      if (needs_preponed_arrays) {
        preponed_state.SyncSelectedArraysFrom(state, preponed_needed_arrays_);
      }
    } else if (needs_preponed_arrays && sel_arrs) {
      synced_sigs = preponed_state.SyncSignalPlanesFrom(state);
      preponed_state.SyncSelectedArraysFrom(state, preponed_needed_arrays_);
      if (state.HasDirtyTracking()) {
        state.ResetDirtyTracking();
      }
    } else if (needs_preponed_arrays) {
      synced_sigs = preponed_state.SyncAllPlanesFrom(state, true);
    } else {
      synced_sigs = preponed_state.SyncSignalPlanesFrom(state);
      if (state.HasDirtyTracking()) {
        state.ResetDirtyTracking();
      }
    }
    CapturePreponedAuxState();
    preponed_captured = true;
    if (phase_profile_enabled_) [[unlikely]] {
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - t0)
                                                .count());
      phase_stats_.preponed_sync_ns += dt;
      ++phase_stats_.preponed_sync_calls;
      phase_stats_.total_dirty_signals_synced += synced_sigs;
    }
  }

  /// @brief Statement-boundary GC safe point (inline fast-path check).
  void MaybeRunAutoGc() {
    if (owner_kernel_ == nullptr || sync_call_depth > 0u) {
      return;
    }
    const RunOptions& opts = owner_kernel_->options_;
    if (!opts.enable_hvl_gc || opts.hvl_gc_threshold == 0u) {
      return;
    }
    if (hvl_heap.AllocsSinceGc() >= gc_next_threshold_ ||
        (gc_next_byte_threshold_ > 0u && hvl_heap.EstimatedBytes() >= gc_next_byte_threshold_))
        [[unlikely]] {
      (void)CollectGarbageNow();
    }
  }

  [[nodiscard]] CodeCoverageCollector* CodeCov() const noexcept {
    return owner_kernel_ != nullptr ? owner_kernel_->code_cov_ : nullptr;
  }
  [[nodiscard]] PhaseHook* Hook() const noexcept {
    return owner_kernel_ != nullptr ? owner_kernel_->hook_ : nullptr;
  }

  /// Pending stack-marshaled method/constructor arguments handed off from
  /// `BuildEvaluatedMethodCall` to `EvalPureOrMutatingFunc` without heap `IrExpr` nodes.
  std::vector<detail::PendingMarshaledCall> pending_marshaled_calls_;
  /// Memoized conservative non-suspending eligibility for procedural `ForIrStmt` nodes.
  std::unordered_map<const ir::IrStmt*, bool> fast_for_loop_cache_;
  [[nodiscard]] bool IsSyncNonSuspendingForLoop(const ir::IrStmt* stmt);

  [[nodiscard]] bool ShouldHaltExecution() const noexcept {
    if (runtime_error.has_value()) {
      return true;
    }
    if (running_final_blocks) {
      return final_stop_requested;
    }
    return term_state != SimTermState::kRunning;
  }

  void RequestSystemFinish() noexcept {
    if (running_final_blocks) {
      final_stop_requested = true;
      return;
    }
    if (term_state == SimTermState::kRunning) {
      term_state = SimTermState::kFinishedBySysTask;
    }
  }

  void RequestSvStop() noexcept {
    if (running_final_blocks) {
      final_stop_requested = true;
      return;
    }
    if (term_state == SimTermState::kRunning) {
      term_state = SimTermState::kStoppedBySvStop;
    }
  }

  void RequestExternalStop() noexcept {
    if (running_final_blocks) {
      final_stop_requested = true;
      return;
    }
    term_state = SimTermState::kStoppedExternally;
  }

  void AdvanceNowTo(uint64_t t, bool settled = false) noexcept {
    owner_kernel_->now_ = t;
    current_delta = 0;
    current_region = SimRegion::kPreponed;
    time_slot_settled = settled;
    preponed_captured = false;
    pre_timestep_ran_at_now = false;
  }

  void BlockProcess(ProcessId pid, ProcWaitKind kind) noexcept {
    assert(pid.IsValid() && pid.Index() < procs.size());
    assert(kind != ProcWaitKind::kNone);
    ProcRuntime& pr = procs[pid.Index()];
    assert(!pr.IsTerminal());
    pr.lifecycle = ProcLifecycle::kBlocked;
    pr.wait_kind = kind;
    assert(pr.CheckInvariant());
  }

  bool WakeBlockedProcess(ProcessId pid, std::optional<ProcWaitKind> expected_kind = std::nullopt,
                          bool enqueue_reactive_only = false) {
    if (!pid.IsValid() || pid.Index() >= procs.size()) {
      return false;
    }
    ProcRuntime& pr = procs[pid.Index()];
    if (pr.IsTerminal() || !pr.IsBlocked()) {
      return false;
    }
    if (expected_kind.has_value() && pr.wait_kind != *expected_kind) {
      return false;
    }
    if (pid.Index() < is_batch_ff_proc_.size() && is_batch_ff_proc_[pid.Index()] != 0u) {
      batch_ff_perturbed_ = true;
    }
    ++pr.wait_gen;
    pr.waiting_on_static_event = false;
    pr.waiting_delay_time = UINT64_MAX;
    pr.waiting_sva_mon = UINT32_MAX;
    pr.await_target = ProcessId::Invalid();
    if (!pr.waiting_signals.empty()) {
      ClearProcessDynamicWaitsAfterWake(pid);
    }
    if (!pr.waiting_arrays.empty()) {
      ClearProcessDynamicArrayWaits(pid);
    }
    if (!proc_waiting_obj_field_keys_.empty()) {
      UnregisterObjFieldEventWaitersForProc(pid);
    }
    pr.lifecycle = ProcLifecycle::kReady;
    pr.wait_kind = ProcWaitKind::kNone;
    assert(pr.CheckInvariant());
    if (pr.suspended) {
      pr.resume_pending = true;
    } else if (enqueue_reactive_only) {
      if (!pr.queued_active) {
        pr.queued_active = true;
        reactive_queue.push_back(pid);
      }
    } else {
      EnqueueActive(pid);
    }
    return true;
  }

  void MarkProcessFinished(ProcessId pid) noexcept {
    assert(pid.IsValid() && pid.Index() < procs.size());
    ProcRuntime& pr = procs[pid.Index()];
    pr.lifecycle = ProcLifecycle::kFinished;
    pr.wait_kind = ProcWaitKind::kNone;
    pr.suspended = false;
    pr.resume_pending = false;
    assert(pr.CheckInvariant());
  }

  void SuspendProcess(ProcessId target_pid, bool is_self) noexcept {
    if (!target_pid.IsValid() || target_pid.Index() >= procs.size()) {
      return;
    }
    ProcRuntime& pr = procs[target_pid.Index()];
    if (!pr.IsTerminal()) {
      if (target_pid.Index() < is_batch_ff_proc_.size() &&
          is_batch_ff_proc_[target_pid.Index()] != 0u) {
        batch_ff_perturbed_ = true;
      }
      pr.suspended = true;
      if (is_self) {
        pr.resume_pending = true;
      }
    }
  }

  void ResumeProcess(ProcessId target_pid) {
    if (!target_pid.IsValid() || target_pid.Index() >= procs.size()) {
      return;
    }
    ProcRuntime& target = procs[target_pid.Index()];
    if (target.suspended && !target.IsTerminal()) {
      target.suspended = false;
      const bool should_run = target.resume_pending || target.lifecycle == ProcLifecycle::kReady;
      target.resume_pending = false;
      if (should_run) {
        EnqueueActive(target_pid);
      }
    }
  }
  uint64_t delta_count = 0;
  uint32_t current_delta = 0;
  uint32_t sync_call_depth = 0;
  uint64_t sync_loop_iters = 0;
  uint64_t prng_state = 0x9E3779B97F4A7C15ULL;

  struct SvCallFrame {
    std::string_view subprogram;
    SourceLoc call_loc = SourceLoc::Unknown();
  };
  static constexpr size_t kMaxSvCallStackDepth = 64u;
  std::vector<SvCallFrame> sv_call_stack_;

  struct ScopedSvCallFrame {
    std::vector<SvCallFrame>& stack;
    bool pushed = false;
    ScopedSvCallFrame(std::vector<SvCallFrame>& s, std::string_view name, SourceLoc loc) noexcept
        : stack(s) {
      if (stack.size() < kMaxSvCallStackDepth) {
        stack.push_back(SvCallFrame{.subprogram = name, .call_loc = loc});
        pushed = true;
      }
    }
    ~ScopedSvCallFrame() noexcept {
      if (pushed && !stack.empty()) {
        stack.pop_back();
      }
    }
    ScopedSvCallFrame(const ScopedSvCallFrame&) = delete;
    ScopedSvCallFrame& operator=(const ScopedSvCallFrame&) = delete;
  };

  [[nodiscard]] std::string FormatSvCallStack(const ir::SimDesign& design) const;
  void AttachSvCallStackIfNeeded(const ir::SimDesign& design, Error& err) const;

  // Interactive debugger & breakpoint state (`debug_control.cpp`).
  DebugController debugger;
  std::optional<StopEvent> pending_stop;
  std::optional<SourceLoc> skip_line_bp_once;

  struct RunSliceOpts {
    std::optional<uint64_t> max_time;
    bool strict_time_limit = false;
    bool run_final_on_done = true;
    bool stop_on_time_limit_pauses = false;
    uint64_t max_time_steps = 0;
    uint64_t max_deltas = 0;
  };

  // Subprogram local-slot context pointers during active synchronous calls.
  const std::vector<ir::LocalSlotMeta>* current_local_metas_ = nullptr;
  const std::vector<Logic4>* current_locals_base_ = nullptr;
  std::vector<uint32_t>* current_shared_cells_ = nullptr;
  std::string_view current_subprogram_full_path_;
  std::optional<uint32_t> current_subprogram_id_;

  struct EvalVal {
    bool is_string = false;
    bool is_real = false;
    bool is_fresh_temp_container = false;
    double real_val = 0.0;
    Logic4 logic = Logic4::Zero(1);
    std::string str;
    std::optional<ir::HvlKind> runtime_hvl_kind;
  };

  struct ScopedCallerLocals {
    std::vector<Logic4>*& slot;
    std::vector<Logic4>* prev;
    ScopedCallerLocals(std::vector<Logic4>*& s, std::vector<Logic4>* next) noexcept
        : slot(s), prev(s) {
      slot = next;
    }
    ~ScopedCallerLocals() noexcept { slot = prev; }
    ScopedCallerLocals(const ScopedCallerLocals&) = delete;
    ScopedCallerLocals& operator=(const ScopedCallerLocals&) = delete;
  };

  struct ScopedRefContext;

  struct ScopedTemplateContext {
    Kernel::Impl& impl;
    std::span<const SignalId> prev_sigs;
    std::span<const ArrayId> prev_arrs;
    ScopedTemplateContext(Kernel::Impl& k, std::span<const SignalId> sigs,
                          std::span<const ArrayId> arrs) noexcept
        : impl(k), prev_sigs(k.active_template_sigs_), prev_arrs(k.active_template_arrs_) {
      impl.active_template_sigs_ = sigs;
      impl.active_template_arrs_ = arrs;
    }
    ScopedTemplateContext(Kernel::Impl& k, const ir::SimDesign& design,
                          const ir::SimProcess& proc) noexcept
        : ScopedTemplateContext(k, design.ProcessSigTable(proc), design.ProcessArrTable(proc)) {}
    ~ScopedTemplateContext() noexcept {
      impl.active_template_sigs_ = prev_sigs;
      impl.active_template_arrs_ = prev_arrs;
    }
    ScopedTemplateContext(const ScopedTemplateContext&) = delete;
    ScopedTemplateContext& operator=(const ScopedTemplateContext&) = delete;
  };

  [[nodiscard]] SignalId ResolveActiveSignal(SignalId s) const noexcept {
    return ir::ResolveTemplateSignal(s, active_template_sigs_);
  }
  [[nodiscard]] ArrayId ResolveActiveArray(ArrayId a) const noexcept {
    return ir::ResolveTemplateArray(a, active_template_arrs_);
  }
  [[nodiscard]] ScopeId ActiveCovScope(const ir::SimDesign& design) const noexcept {
    if (current_proc_.IsValid() && current_proc_.Index() < design.processes.size()) {
      return design.processes[current_proc_.Index()].scope;
    }
    return ScopeId::Invalid();
  }

  StateBuffer* mut_state_for_calls_ = nullptr;
  std::vector<Logic4>* caller_locals_for_calls_ = nullptr;
  const std::vector<std::optional<RefBinding>>* active_ref_bindings_ = nullptr;
  std::span<const SignalId> active_template_sigs_;
  std::span<const ArrayId> active_template_arrs_;
  Kernel* owner_kernel_ = nullptr;
  ProcessId current_proc_ = ProcessId::Invalid();
  ScopeId current_exec_scope_ = ScopeId::Invalid();
  ScopeId current_scope_override_ = ScopeId::Invalid();
  ObjectId current_this_ = ObjectId::Invalid();
  size_t uvm_dpi_arg_idx_ = 0;
  std::vector<std::string> uvm_dpi_regex_patterns_;
  std::string uvm_dpi_regex_err_;

  // IEEE 1800-2023 §10.6.1 procedural continuous `assign` / `deassign` runtime state.
  struct ProcAssignEntry {
    const ir::IrExpr* rhs = nullptr;
    std::vector<Logic4> locals_snapshot;
    std::vector<SignalId> rhs_reads;
  };
  std::unordered_map<uint32_t, ProcAssignEntry> proc_assigns;
  std::vector<std::vector<SignalId>> proc_assign_fanout;
  bool in_proc_assign_commit_ = false;

  // IEEE 1800-2023 §10.6.2 dynamic procedural `force` tracking (whole or bit/part-select).
  struct ActiveForceEntry {
    uint32_t lsb = 0;
    uint32_t width = 0;  ///< 0 means full signal width.
    uint32_t src_bit_offset = 0;
    uint32_t full_slice_width = 0;
    const ir::IrExpr* rhs = nullptr;
    std::vector<Logic4> locals_snapshot;
    std::vector<SignalId> rhs_reads;
  };
  std::unordered_map<uint32_t, std::vector<ActiveForceEntry>> active_dynamic_forces;
  std::vector<std::vector<SignalId>> force_fanout;
  std::deque<SignalId> force_reeval_queue_;
  bool in_force_reeval_ = false;

  // Native event-driven hierarchical HDL mirrors (`$hdl_xmr_mirror` / `$hdl_xmr_mirror_force`).
  struct ActiveHdlMirror {
    uint64_t id = 0;
    KernelHdlTarget src;
    KernelHdlTarget dst;
    bool is_force = false;
  };
  uint64_t next_hdl_mirror_id_ = 1u;
  std::vector<ActiveHdlMirror> active_hdl_mirrors_;
  std::unordered_map<uint32_t, std::vector<uint64_t>> hdl_mirror_by_src_sig_;
  std::unordered_map<uint64_t, std::vector<uint64_t>> hdl_mirror_by_src_arr_;
  std::vector<uint64_t> active_hdl_mirror_eval_;
  uint32_t hdl_mirror_eval_depth_ = 0u;

  // Clocking unpacked-array & expression-event runtime (`kernel_clocking_arrays.cpp`)
  struct ClockingArrHistory {
    ArrayId arr = ArrayId::Invalid();
    uint64_t max_skew = 0;
    std::deque<std::pair<uint64_t, std::vector<Logic4>>> entries;
  };
  struct PendingCycleArrayDrive {
    SignalId clk_sig = SignalId::Invalid();
    ir::IrEdge clk_edge = ir::IrEdge::kPosedge;
    const ir::IrExpr* clk_iff = nullptr;
    uint64_t remaining_cycles = 0;
    uint64_t output_skew = 0;
    bool is_re_nba = true;
    std::vector<NbaArrayWrite> writes;
  };
  bool track_clocking_arr_history = false;
  std::vector<ClockingArrHistory> tracked_clocking_arr_history;
  std::unordered_map<uint32_t, size_t> arr_to_clocking_history;
  std::vector<std::unordered_map<std::string, std::vector<Logic4>>> clocking_sampled_arrays;
  std::vector<std::unordered_map<std::string, std::vector<Logic4>>> preponed_clocking_sampled_arrays;
  std::vector<std::unordered_map<std::string_view, ArrayId>> scope_array_by_name;
  std::unordered_map<uint32_t, std::vector<PendingCycleArrayDrive>> pending_cycle_array_drives_by_clk_;

  [[nodiscard]] ArrayId LookupScopeArray(ScopeId scope, std::string_view name) const noexcept {
    if (!scope.IsValid() || scope.Index() >= scope_array_by_name.size()) {
      return ArrayId::Invalid();
    }
    const auto& m = scope_array_by_name[scope.Index()];
    if (const auto it = m.find(name); it != m.end()) {
      return it->second;
    }
    return ArrayId::Invalid();
  }
  void InitClockingArrayRuntime(const ir::SimDesign& design);
  void ResetClockingArrayRuntimeOnRestore();
  void RecordClockingArrayHistory(uint64_t t, const StateBuffer& st);
  [[nodiscard]] std::optional<std::vector<Logic4>> LookupClockingArrayHistory(ArrayId arr,
                                                                              uint64_t now,
                                                                              uint64_t skew) const;
  void SampleClockingBlockArrays(const ir::SimDesign& design, const StateBuffer& state,
                                 const StateBuffer& prep, uint32_t cb_idx, uint64_t now,
                                 bool& needs_zero_sample);
  void FlushObservedClockingArraySamples(const ir::SimDesign& design, const StateBuffer& state,
                                         uint32_t cb_idx);
  EvalVal MaterializeSimArraySubSlice(const ir::SimDesign& design, const StateBuffer* state,
                                      ArrayId aid, size_t start_dim, uint32_t prefix_linear,
                                      const std::vector<Logic4>* sampled_elems);
  EvalVal MaterializeLogicVecAsDynArray(const ir::SimDesign& design, ArrayId aid,
                                        const std::vector<Logic4>& elems);
  std::optional<EvalVal> TryEvalFixedArrayRefRead(const ir::SimDesign& design,
                                                  const StateBuffer& state,
                                                  const ir::HvlIndexReadIrExpr& rd,
                                                  const std::vector<Logic4>& locals, uint64_t now,
                                                  uint32_t rec_depth);
  std::optional<EvalVal> TryEvalClockingOrVifArrayRead(const ir::SimDesign& design,
                                                       const StateBuffer& state,
                                                       ScopeId target_scope,
                                                       const ir::ObjFieldReadIrExpr& rd,
                                                       uint64_t now);
  void EnqueuePendingCycleSignalDrive(SignalId clk_sig, ir::IrEdge clk_edge,
                                      const ir::IrExpr* clk_iff, uint64_t cycles,
                                      SignalId target_sig, uint64_t output_skew,
                                      std::optional<ClockingSlice> slice, Logic4 val,
                                      ProcessId driver, NetId net_id, DriverId net_driver,
                                      bool is_cb_drive);
  void EnqueuePendingCycleArrayDrive(const ir::SimClockingBlock& cb, uint64_t cycles,
                                     uint64_t output_skew, std::vector<NbaArrayWrite> writes);
  void EnqueuePendingCycleArrayDriveRaw(SignalId clk_sig, ir::IrEdge clk_edge,
                                        const ir::IrExpr* clk_iff, uint64_t cycles,
                                        uint64_t output_skew, bool is_re_nba,
                                        std::vector<NbaArrayWrite> writes);
  bool CommitClockingOrVifWholeArrayWrite(const ir::SimDesign& design, StateBuffer& state,
                                          ScopeId target_scope, const ir::ObjFieldLval& target,
                                          const Logic4& rhs, ir::HvlKind rhs_hvl_kind,
                                          const std::vector<Logic4>& locals, uint64_t now,
                                          ProcessId driver, bool is_nba, uint64_t delay_ticks);
  [[nodiscard]] ArrayId ResolveClockingArray(const ir::SimClockingBlock& cb,
                                             const std::string& name) const noexcept;
  void ScheduleNbaContainerHandleToSimArray(const ir::SimDesign& design, ArrayId ra,
                                            size_t start_dim, uint32_t prefix_linear,
                                            const Logic4& src_handle, ir::HvlKind src_hvl_kind,
                                            std::vector<NbaArrayWrite>& arr_q);
  bool CommitOrScheduleVifArrayIndexWrite(const ir::SimDesign& design, StateBuffer* state,
                                          const StateBuffer& ro_state,
                                          const ir::HvlIndexLval& target, const Logic4& rhs,
                                          const std::vector<Logic4>& locals, uint64_t now,
                                          ProcessId driver, bool is_nba, uint64_t delay_ticks,
                                          ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone);
  bool TryCaptureFixedArrayRefOutTarget(const ir::SimDesign& design, const StateBuffer& state,
                                        const ir::HvlIndexLval& target,
                                        const std::vector<Logic4>& locals, uint64_t now,
                                        uint32_t rec_depth, CapturedOutTarget& cap);
  void AdvancePendingCycleArrayDrives(const ir::SimDesign& design, const StateBuffer& state,
                                      SignalId sig, Bit4 old_lsb, Bit4 new_lsb, uint64_t now);
  bool TryScheduleIntraCycleVifArrayDrive(const ir::SimDesign& design, const StateBuffer& state,
                                          const ir::AssignIrStmt& stmt, const Logic4& rhs,
                                          ir::HvlKind rhs_hvl_kind,
                                          const std::vector<Logic4>& locals, uint64_t now,
                                          uint64_t cycles);
  void IndexExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                            std::shared_ptr<ExprEventWaiter> w, const std::vector<Logic4>& locals,
                            uint64_t now);
  void CollectAndIndexExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                      std::shared_ptr<ExprEventWaiter> w,
                                      const std::vector<Logic4>& locals, uint64_t now,
                                      bool reindex_obj_only);
  void ReindexExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                              std::shared_ptr<ExprEventWaiter> w, uint64_t now);
  void ReindexObjFieldDepsForWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                    std::shared_ptr<ExprEventWaiter> w, uint64_t now);
  void RegisterExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state, ProcessId pid,
                               const ir::DynamicSensitivity& dev,
                               const std::vector<Logic4>& locals, uint64_t now);
  void UnregisterObjFieldEventWaitersForProc(ProcessId pid);
  void NotifyObjFieldKeyChanged(uint64_t key, uint32_t obj_handle, uint32_t field_idx);
  void NotifyObjFieldChanged(uint32_t obj_handle, uint32_t field_idx);
  void NotifyLocalCellChanged(uint32_t cell_id);
  void NotifyObjFieldsChangedAll(ObjectId oid);
  void SetObjFieldAndNotify(uint32_t obj_handle, uint32_t field_idx, HvlValue val);
  void SetLocalSlotAndNotify(uint32_t slot, std::vector<Logic4>& locals, Logic4 val) {
    Logic4& dst = MutLocalSlot(slot, locals);
    dst = val;
    if (&dst != &locals[slot]) {
      locals[slot] = std::move(val);
      if (!expr_waiters_by_obj_field_.empty()) {
        NotifyLocalCellChanged((*current_shared_cells_)[slot]);
      }
    }
  }
  void CheckExprEventWaitersForSignal(SignalId sig);
  void CheckExprEventWaitersForArray(ArrayId arr);
  void CheckExprEventWaitersForClocking(uint32_t cb_idx);
  bool PollAlwaysExprEventWaiters(const ir::SimDesign& design, const StateBuffer& state,
                                  uint64_t now);
  bool EvalOneExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                              ExprEventWaiter& w, uint64_t now);
  bool CheckExprEventWaiterVec(const ir::SimDesign& design, const StateBuffer& state, uint64_t now,
                               std::vector<std::shared_ptr<ExprEventWaiter>>& vec);

  // Clocking runtime (`clocking_runtime.cpp`)
  [[nodiscard]] SignalId LookupScopeSignal(ScopeId scope, std::string_view name) const noexcept {
    if (!scope.IsValid() || scope.Index() >= scope_signal_by_name.size()) {
      return SignalId::Invalid();
    }
    const auto& m = scope_signal_by_name[scope.Index()];
    if (const auto it = m.find(name); it != m.end()) {
      return it->second;
    }
    return SignalId::Invalid();
  }
  [[nodiscard]] ScopeId LookupScopeChild(ScopeId scope, std::string_view name) const noexcept {
    if (!scope.IsValid() || scope.Index() >= scope_child_by_name.size()) {
      return ScopeId::Invalid();
    }
    const auto& m = scope_child_by_name[scope.Index()];
    if (const auto it = m.find(name); it != m.end()) {
      return it->second;
    }
    return ScopeId::Invalid();
  }
  [[nodiscard]] std::optional<uint32_t> LookupScopeClocking(ScopeId scope,
                                                            std::string_view name) const noexcept {
    if (!scope.IsValid() || scope.Index() >= scope_clocking_by_name.size()) {
      return std::nullopt;
    }
    const auto& m = scope_clocking_by_name[scope.Index()];
    if (const auto it = m.find(name); it != m.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  [[nodiscard]] bool IsAtClockingEvent(uint32_t cb_idx, uint64_t now) const noexcept {
    return cb_idx < clocking_last_event_time.size() &&
           clocking_last_event_time[cb_idx] == now &&
           now != std::numeric_limits<uint64_t>::max();
  }
  void RecordClockingHistory(uint64_t t, const StateBuffer& st);
  [[nodiscard]] std::optional<Logic4> LookupClockingHistory(SignalId sig, uint64_t now,
                                                            uint64_t skew) const;
  [[nodiscard]] static SignalId ResolveCanonicalSignalAlias(const ir::SimDesign& design,
                                                            SignalId sid) noexcept;
  void IndexScopeSignalsAndChildren(const ir::SimDesign& design);
  void InitClockingRuntime(const ir::SimDesign& design);
  void ResetClockingRuntimeOnRestore();
  bool EvalEventIffGuard(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::IrExpr* iff_expr, uint64_t now,
                         ProcessId waiter_proc = ProcessId::Invalid());
  void OnClockingEventsForSignal(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                 const Logic4& old_val, const Logic4& new_val, uint64_t now);
  void FlushObservedClockingSamples(const ir::SimDesign& design, const StateBuffer& state);
  void FlushObservedClockingWaiters();
  void CommitNbaSignalWrite(const ir::SimDesign& design, StateBuffer& state,
                            const NbaSignalWrite& w);
  void EnqueueClockingSignalWrite(const ir::SimDesign& design, StateBuffer* state, SignalId sig,
                                  const ir::ClockingDriveMeta& meta, Logic4 val,
                                  std::optional<int64_t> slice_lsb, uint32_t slice_w, uint64_t now,
                                  ProcessId driver, uint64_t delay_ticks, bool is_nba);
  EvalVal EvalScopeArrayIndex(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::ScopeArrayIndexIrExpr& arr,
                              const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth);
  EvalVal EvalClockingOrVifFieldRead(const ir::SimDesign& design, const StateBuffer& state,
                                     const ir::ObjFieldReadIrExpr& rd,
                                     const std::vector<Logic4>& locals, uint64_t now,
                                     uint32_t rec_depth);
  [[nodiscard]] bool ResolveClockingSliceWrite(const ir::SimDesign& design,
                                               const StateBuffer& state, SignalId sig,
                                               const ir::OptionalBox<ir::BitSliceTarget>& slice_box,
                                               const Logic4& rhs, const std::vector<Logic4>& locals,
                                               uint64_t now,
                                               std::optional<ClockingSlice>& out_slice,
                                               Logic4& out_val);
  bool CommitClockingObjFieldWrite(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::ObjFieldLval& target, const Logic4& rhs,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   ProcessId driver, bool is_nba,
                                   std::optional<std::string_view> rhs_str = std::nullopt,
                                   uint64_t delay_ticks = 0u,
                                   ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone);
  void ScheduleIntraCycleDrive(const ir::SimDesign& design, StateBuffer& state,
                               const ir::AssignIrStmt& stmt, const Logic4& rhs,
                               const std::vector<Logic4>& locals, uint64_t now, ProcessId driver);
  bool RegisterDynamicClockingWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                     ProcessId pid, const ir::DynamicSensitivity& dev,
                                     const std::vector<Logic4>& locals, uint64_t now);

  // String pool, timescale formatting, and file I/O (`kernel_timescale_fmt.cpp`,
  // `kernel_file_io*.cpp`, `kernel_scan.cpp`)
  uint64_t InternLocalString(std::string_view sv);
  std::string LookupLocalString(uint64_t id) const;
  [[nodiscard]] ScopeId ActiveScopeId(const ir::SimDesign& design) const noexcept;
  [[nodiscard]] ir::TimescaleInfo ActiveTimescale(const ir::SimDesign& design) const noexcept;
  [[nodiscard]] uint64_t ScaleDelayToTicks(const ir::SimDesign& design, const EvalVal& dv,
                                           bool is_step) const noexcept;
  [[nodiscard]] uint64_t ScaleTimeToScopeInt(const ir::SimDesign& design,
                                             uint64_t now) const noexcept;
  [[nodiscard]] double ScaleTimeToScopeReal(const ir::SimDesign& design,
                                            uint64_t now) const noexcept;
  void ExecTimeSysTask(const ir::SimDesign& design, const StateBuffer& state,
                       const ir::TimeSysTaskIrStmt& stmt, const std::vector<Logic4>& locals,
                       uint64_t now);
  std::string FormatTimeDisplay(const ir::SimDesign& design, const EvalVal& arg, uint64_t now,
                                bool has_width, uint32_t field_width, bool has_prec,
                                uint32_t prec) const;
  std::string FormatStructFields(const ir::SimDesign& design, const Logic4& val,
                                 const std::vector<ir::PrintFieldInfo>& fields) const;
  std::string FormatPercentP(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::IrExpr& source, const EvalVal& arg, bool zero_width) const;
  int32_t ExecFopenMcd(std::string_view path_str);
  int32_t ExecFopenFd(std::string_view path_str, std::string_view mode_str);
  void ExecFclose(int32_t desc);
  void ExecFileWrite(int32_t desc, std::string_view text, bool newline);
  void ExecFileFlush(std::optional<int32_t> desc);
  int32_t ExecFgetsImpl(int32_t desc, std::string& line_out);
  int32_t ExecFreadImpl(const ir::SimDesign& design, StateBuffer& state, int32_t desc,
                        ArrayId arr_id, const ir::IrLvalue* dst_lv,
                        std::optional<int64_t> start_opt, std::optional<int64_t> count_opt,
                        std::vector<Logic4>& target_locs, uint64_t now);
  int32_t ExecFerrorImpl(int32_t desc, std::string& msg_out);
  int32_t ExecFilePosition(ir::SysFuncKind kind, int32_t fd, int32_t arg, int32_t origin);
  EvalVal EvalFileIoSysFunc(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  void ExecFileIoStmt(const ir::SimDesign& design, StateBuffer& state, const ir::FileIoIrStmt& node,
                      std::vector<Logic4>& target_locs, uint64_t now, ProcessId pid);
  int32_t ExecScan(const ir::SimDesign& design, std::istream& input, std::string_view fmt_str,
                   const std::vector<std::optional<ir::IrLvalue>>& out_lvals, size_t lval_offset,
                   std::vector<Logic4>& target_locs, uint64_t now);
  int32_t ExecFscanfImpl(const ir::SimDesign& design, int32_t fd, std::string_view fmt_str,
                         const std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                         size_t lval_offset, std::vector<Logic4>& target_locs, uint64_t now);
  bool PerformCheckedCast(const ir::SimDesign& design, StateBuffer& state,
                          const ir::IrLvalue& dest_lv, const Logic4& src_bits,
                          std::optional<std::string_view> src_str, std::vector<Logic4>& target_locs,
                          uint64_t now, ProcessId driver);

  // Expression evaluation (`kernel_expr*.cpp`, `kernel_types_ext*.cpp`, `kernel_expr_4state.cpp`)
  static double EvalValAsDouble(const EvalVal& v) noexcept;
  EvalVal EvalExpr(const ir::SimDesign& design, const StateBuffer& state, const ir::IrExpr& expr,
                   const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
                   std::optional<uint32_t> ctx_width = std::nullopt,
                   std::optional<bool> ctx_signed = std::nullopt);
  [[nodiscard]] std::optional<int64_t> EvalKnownI64(const ir::SimDesign& design,
                                                    const StateBuffer& state,
                                                    const ir::IrExpr& expr,
                                                    const std::vector<Logic4>& locals, uint64_t now,
                                                    uint32_t rec_depth);
  [[nodiscard]] EvalVal EvalSliceExpr(const ir::SimDesign& design, const StateBuffer& state,
                                      const ir::SliceIrExpr& node, SourceLoc expr_loc,
                                      const std::vector<Logic4>& locals, uint64_t now,
                                      uint32_t rec_depth);
  EvalVal EvalSysFuncExpr(const ir::SimDesign& design, const StateBuffer& state,
                          const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                          uint64_t now, uint32_t rec_depth);

  struct ExprTypeInfo {
    uint32_t width = 32;
    bool is_signed = false;
  };
  [[nodiscard]] static Logic4 ResizeForAssign(const Logic4& rhs, uint32_t target_w,
                                              bool target_signed) {
    return rhs.ResizeForAssign(target_w, target_signed);
  }
  [[nodiscard]] static Logic4 ResizeForAssign(Logic4&& rhs, uint32_t target_w,
                                              bool target_signed) {
    return std::move(rhs).ResizeForAssign(target_w, target_signed);
  }
  [[nodiscard]] static bool ExprHasDynamicTypedLeaf(const ir::IrExpr& expr,
                                                    uint32_t depth = 0u) noexcept;
  static void AdjustDynamicUnsizedFillPair(const ir::IrExpr& lhs_expr, const ir::IrExpr& rhs_expr,
                                           bool dyn_l, bool dyn_r, uint32_t base_ctx_w, EvalVal& l,
                                           EvalVal& r, uint32_t& eff_w) noexcept;
  [[nodiscard]] std::optional<ExprTypeInfo> InferHvlMethodCallTypeInfo(
      const ir::SimDesign& design, const ir::HvlMethodCallIrExpr& mc,
      const std::vector<Logic4>& locals) const;
  [[nodiscard]] std::optional<ExprTypeInfo> InferObjFieldTypeInfo(const ir::SimDesign& design,
                                                                  const ir::ObjFieldReadIrExpr& of,
                                                                  const std::vector<Logic4>& locals,
                                                                  bool want_elem,
                                                                  uint32_t depth = 0u) const;
  ExprTypeInfo InferExprTypeInfo(const ir::SimDesign& design, const ir::IrExpr& expr,
                                 const std::vector<Logic4>& locals) const;
  EvalVal EvalStreamExpr(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::StreamIrExpr& se, const std::vector<Logic4>& locals,
                         uint64_t now, uint32_t rec_depth);
  Logic4 EvalStreamSourceBits(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::IrExpr& rhs_expr, const std::vector<Logic4>& locals,
                              uint64_t now, uint32_t rec_depth);
  void CommitStreamLval(const ir::SimDesign& design, StateBuffer& state, const ir::StreamLval& slv,
                        const Logic4& src_bits, std::vector<Logic4>& locals, uint64_t now,
                        ProcessId driver);
  bool TryAssignStreamToCollection(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::IrLvalue& lhs, const Logic4& stream_bits,
                                   std::vector<Logic4>& locals, uint64_t now);
  EvalVal EvalCollectionLit(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::CollectionLitIrExpr& clit, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  struct CaseSelectResult {
    EvalVal selector_val;
    bool matched = false;
    int32_t matched_arm = -1;
    int32_t matched_item_idx = -1;
    const ir::IrStmt* chosen_body = nullptr;
  };
  static Logic4 MatchInsideScalar(const EvalVal& lhs, const EvalVal& pat);
  [[nodiscard]] bool IsUnpackedInsidePattern(const ir::SimDesign& design,
                                             const ir::IrExpr& expr) const;
  [[nodiscard]] std::optional<bool> TryMatchInsideUnpackedItem(
      const ir::SimDesign& design, const StateBuffer& state, const EvalVal& lhs,
      const ir::IrExpr& item_expr, const std::vector<Logic4>& locals, uint64_t now,
      uint32_t rec_depth, bool& saw_unknown);
  EvalVal EvalInsideExpr(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::InsideIrExpr& ie, const std::vector<Logic4>& locals,
                         uint64_t now, uint32_t rec_depth);
  void ComputeCaseContextType(const ir::SimDesign& design, const ir::CaseIrStmt& stmt,
                              const std::vector<Logic4>& locals, uint32_t& ctx_w,
                              bool& all_signed) const;
  bool EvalCaseInsidePatternMatch(const ir::SimDesign& design, const StateBuffer& state,
                                  const EvalVal& sel_raw, const ir::IrExpr& pat,
                                  const std::vector<Logic4>& locals, uint64_t now,
                                  uint32_t rec_depth);
  CaseSelectResult EvalCaseSelect(const ir::SimDesign& design, const StateBuffer& state,
                                  const ir::CaseIrStmt& stmt, const std::vector<Logic4>& locals,
                                  uint64_t now, uint32_t rec_depth);
  EvalVal EvalArrayMethodExpr(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::ArrayMethodIrExpr& am, const std::vector<Logic4>& locals,
                              uint64_t now, uint32_t rec_depth);
  std::optional<EvalVal> TryEvalPackedArrayMethod(const StateBuffer& state,
                                                  const ir::ArrayMethodIrExpr& am,
                                                  uint32_t handle, bool allow_prep);
  void ExecArrayMethodStmt(const ir::SimDesign& design, StateBuffer& state,
                           const ir::ArrayMethodIrStmt& am, std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth);
  const std::vector<std::optional<RefBinding>>* ActiveRefBindingsForProc(ProcessId pid) const;
  [[nodiscard]] bool IsConstRefSlot(uint32_t slot) const noexcept {
    return active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
           (*active_ref_bindings_)[slot].has_value() && (*active_ref_bindings_)[slot]->is_const;
  }
  [[nodiscard]] bool IsConstRefExpr(const ir::IrExpr* expr, uint32_t depth = 0u) const noexcept {
    if (expr == nullptr || active_ref_bindings_ == nullptr || depth >= 16u) {
      return false;
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr->node); lr != nullptr) {
      return IsConstRefSlot(lr->slot);
    }
    if (const auto* idx = std::get_if<ir::HvlIndexReadIrExpr>(&expr->node); idx != nullptr) {
      if (idx->local_slot.has_value() && IsConstRefSlot(*idx->local_slot)) {
        return true;
      }
      return IsConstRefExpr(idx->handle_expr.get(), depth + 1u);
    }
    return false;
  }
  [[nodiscard]] std::vector<uint32_t>* ResolveRefSharedCellsLive(const RefBinding& rb) {
    if (rb.sync_proc_owner.IsValid() && rb.sync_proc_owner.Index() < procs.size()) {
      return &procs[rb.sync_proc_owner.Index()].shared_local_cells;
    }
    return ResolveRefSharedCells(rb);
  }
  std::vector<Logic4>* ResolveRefLocals(const RefBinding& rb);
  [[nodiscard]] const std::vector<ir::LocalSlotMeta>* ResolveRefLocalMetas(
      const ir::SimDesign& design, const RefBinding& rb) const noexcept;
  [[nodiscard]] const std::vector<std::optional<RefBinding>>* ResolveRefBindings(
      const RefBinding& rb) const noexcept;
  [[nodiscard]] ObjectId ResolveRefThis(const RefBinding& rb) const noexcept;
  EvalVal ReadRefBinding(const ir::SimDesign& design, const StateBuffer& state,
                         const RefBinding& rb, uint64_t now, uint32_t rec_depth);
  void WriteRefBinding(const ir::SimDesign& design, StateBuffer& state, const RefBinding& rb,
                       const ir::OptionalBox<ir::BitSliceTarget>& slice, const Logic4& rhs,
                       std::optional<std::string_view> rhs_str, const std::vector<Logic4>& locals,
                       uint64_t now, ProcessId driver,
                       ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone);
  static bool NeedsArgumentValue(ir::ArgDir dir, const ir::IrExpr& actual) {
    const auto* read = std::get_if<ir::HvlIndexReadIrExpr>(&actual.node);
    return dir != ir::ArgDir::kOutput &&
           (dir != ir::ArgDir::kRef || !read || read->kind != ir::HvlKind::kQueue);
  }
  std::vector<std::optional<RefBinding>> BuildRefBindings(
      const ir::SimSubprogram& sub, const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
      std::vector<Logic4>* sync_caller_locals, std::optional<size_t> proc_frame_owner,
      const ir::SimDesign& design, const StateBuffer& state, uint64_t now);
  CapturedOutTarget CaptureOutTarget(const ir::SimDesign& design, const StateBuffer& state,
                                     const ir::IrLvalue& lv, const std::vector<Logic4>& locals,
                                     uint64_t now, uint32_t rec_depth = 0);
  std::vector<std::optional<CapturedOutTarget>> CaptureOutTargets(
      const ir::SimSubprogram& sub, const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
      const ir::SimDesign& design, const StateBuffer& state, const std::vector<Logic4>& locals,
      uint64_t now, uint32_t rec_depth = 0);
  void CommitCapturedOutTarget(const ir::SimDesign& design, StateBuffer* mut_state,
                               const StateBuffer& state, const CapturedOutTarget& cap,
                               const Logic4& rhs, std::vector<Logic4>& locals, uint64_t now,
                               ProcessId driver, std::optional<std::string_view> rhs_str,
                               ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone);
  void CommitCapturedOutArgs(const ir::SimDesign& design, StateBuffer* mut_state,
                             const StateBuffer& state, const ir::SimSubprogram& sub,
                             const std::vector<std::optional<CapturedOutTarget>>& caps,
                             const std::vector<Logic4>& callee_locals,
                             std::vector<Logic4>& caller_locals, uint64_t now, ProcessId driver);
  void ApplyProcAssign(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                       const ir::IrExpr* rhs, const std::vector<SignalId>& rhs_reads,
                       const std::vector<Logic4>& locals, uint64_t now, ProcessId driver);
  void ApplyProcDeassign(SignalId sig);
  void ReevalProcAssignsOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                    SignalId dep_sig, uint64_t now);
  void ReapplyProcAssignOnRelease(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                  uint64_t now);
  Status ApplySvForce(const ir::SimDesign& design, StateBuffer& state,
                      const ir::ForceReleaseIrStmt& node, const std::vector<Logic4>& locals,
                      uint64_t now, ProcessId driver);
  Status ApplySvRelease(const ir::SimDesign& design, StateBuffer& state,
                        const ir::ForceReleaseIrStmt& node, const std::vector<Logic4>& locals,
                        uint64_t now, ProcessId driver);
  void ReevalDynamicForcesOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                      SignalId dep_sig, uint64_t now);
  [[nodiscard]] std::optional<Logic4> ReadHdlTargetValue(const ir::SimDesign& design,
                                                         const StateBuffer& state,
                                                         const KernelHdlTarget& tgt) const;
  void WriteHdlTargetValue(const ir::SimDesign& design, StateBuffer& state,
                           const KernelHdlTarget& tgt, const Logic4& val, bool is_force,
                           ProcessId driver);
  void RemoveHdlMirrorsForTarget(const KernelHdlTarget& dst);
  void PropagateHdlMirrorIds(const ir::SimDesign& design, StateBuffer& state,
                             const std::vector<uint64_t>& ids);
  void PropagateHdlMirrorsOnSignalChange(const ir::SimDesign& design, StateBuffer& state,
                                         SignalId sig);
  void PropagateHdlMirrorsOnArrayChange(const ir::SimDesign& design, StateBuffer& state,
                                        ArrayId arr, uint32_t linear_idx);
  void ExecHdlXmrOpStmt(const ir::SimDesign& design, StateBuffer& state,
                        const ir::HdlXmrOpIrStmt& stmt, const std::vector<Logic4>& locals,
                        uint64_t now, ProcessId driver);
  std::optional<uint32_t> EvalArrayLinearIndex(const ir::SimDesign& design,
                                               const StateBuffer& state, const ir::SimArray& arr,
                                               const std::vector<ir::IrExprPtr>& idx_exprs,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth);
  std::optional<uint32_t> EvalArrayPrefixLinear(const ir::SimDesign& design,
                                                const StateBuffer& state, const ir::SimArray& arr,
                                                const std::vector<ir::IrExprPtr>& idx_exprs,
                                                const std::vector<Logic4>& locals, uint64_t now,
                                                uint32_t rec_depth);
  EvalVal MaterializeSimArrayAsDynArray(const ir::SimDesign& design, const StateBuffer& state,
                                        const ir::ArrayReadExpr& ar,
                                        const std::vector<Logic4>& locals, uint64_t now,
                                        uint32_t rec_depth);
  void WriteContainerHandleToSimArray(const ir::SimDesign& design, StateBuffer& state, ArrayId ra,
                                      size_t start_dim, uint32_t prefix_linear,
                                      const Logic4& src_handle, ir::HvlKind src_hvl_kind);
  bool WriteContainerToSimArray(const ir::SimDesign& design, StateBuffer& state, ArrayId ra,
                                const std::vector<ir::IrExprPtr>& indices,
                                const Logic4& src_handle, ir::HvlKind src_hvl_kind,
                                const std::vector<Logic4>& locals, uint64_t now,
                                uint32_t rec_depth);
  void ScheduleNbaContainerToSimArray(const ir::SimDesign& design, const StateBuffer& state,
                                      ArrayId ra, const std::vector<ir::IrExprPtr>& indices,
                                      const Logic4& src_handle, ir::HvlKind src_hvl_kind,
                                      const std::vector<Logic4>& locals, uint64_t now,
                                      std::vector<NbaArrayWrite>& arr_q);
  void CommitCapturedContainerElemOut(const CapturedOutTarget& cap, const Logic4& rhs,
                                      const Logic4& slice_rhs,
                                      std::optional<std::string_view> rhs_str,
                                      ir::HvlKind rhs_hvl_kind);
  Logic4 MarshalFixedArrayToContainer(const ir::SimDesign& design, const StateBuffer& state,
                                      const ir::ArrayReadExpr& ar,
                                      const ir::LocalSlotMeta& slot_meta,
                                      const std::vector<Logic4>& caller_locals, uint64_t now,
                                      uint32_t rec_depth);
  bool WritebackContainerToFixedArray(const ir::SimDesign& design, StateBuffer& state,
                                      const ir::IrLvalue& lv, const ir::LocalSlotMeta& slot_meta,
                                      const Logic4& src_handle,
                                      const std::vector<Logic4>& caller_locals, uint64_t now,
                                      uint32_t rec_depth);
  struct MarshaledSubprogramCall {
    uint32_t subprogram_id = 0u;
    detail::SmallPreEvalArgs pre_eval_args;
  };
  MarshaledSubprogramCall BuildMarshaledSubprogramCall(const ir::SimDesign& design,
                                                       const StateBuffer& state, uint32_t sub_id,
                                                       const std::vector<ir::IrExprPtr>& raw_args,
                                                       const std::vector<Logic4>& caller_locals,
                                                       uint64_t now, uint32_t rec_depth);

  // HVL & OOP runtime (`kernel_hvl*.cpp`, `hvl_builtins.cpp`, `kernel_crv_cov*.cpp`)
  EvalVal EvalHvlNew(const ir::SimDesign& design, const StateBuffer& state,
                     const ir::HvlNewIrExpr& ne, const std::vector<Logic4>& locals, uint64_t now,
                     uint32_t rec_depth);
  /// Resolved root-container leaf metadata for lazily allocated inner containers.
  struct LazyInnerMeta {
    uint32_t elem_width = 32u;
    bool elem_signed = true;
    bool elem_four_state = false;
    bool elem_is_string = false;
    bool elem_is_real = false;
    bool elem_is_handle = false;
    const std::vector<uint32_t>* elem_handle_offsets = nullptr;
    uint32_t elem_max_bound = 0u;
    uint32_t elem_fixed_size = 0u;
    int64_t elem_fixed_lo = 0;
    bool elem_fixed_descending = false;
    bool is_intermediate = false;
    bool valid = false;
    bool has_dim_meta = false;
    uint32_t dim_fixed_size = 0u;
    int64_t dim_fixed_lo = 0;
    bool dim_fixed_descending = false;
    uint32_t dim_queue_capacity = 0u;
    bool dim_key_is_string = false;
    uint32_t dim_key_width = 0u;
    bool dim_key_signed = true;
    bool dim_key_is_handle = false;
    ir::HvlKind dim_elem_kind = ir::HvlKind::kNone;
    uint32_t dim_elem_queue_capacity = 0u;
  };
  /// Returns the sparse `unpacked_dims` descriptor span for signal @p sid, or empty if none.
  [[nodiscard]] static std::span<const ir::ClassFieldDim> SignalUnpackedDims(
      const ir::SimDesign& design, SignalId sid) noexcept {
    const auto it = design.signal_unpacked_dims.find(sid.raw);
    return (it != design.signal_unpacked_dims.end())
               ? std::span<const ir::ClassFieldDim>(it->second)
               : std::span<const ir::ClassFieldDim>{};
  }
  /// Allocates a multi-dimensional HVL container described by `dims` (outer first).
  [[nodiscard]] uint32_t AllocUnpackedDimsContainer(
      std::span<const ir::ClassFieldDim> dims, uint32_t elem_width, bool elem_signed,
      bool elem_four_state, bool elem_is_string, bool elem_is_handle, ir::HvlKind leaf_elem_kind,
      uint32_t leaf_elem_queue_cap, const std::vector<uint32_t>& leaf_handle_offsets,
      const std::vector<ir::HvlKind>& leaf_handle_kinds);
  /// Resolves leaf metadata for a lazily allocated inner container (`q[i].push_back(...)`).
  [[nodiscard]] LazyInnerMeta ResolveLazyInnerMeta(const ir::SimDesign& design,
                                                   const ir::HvlIndexReadIrExpr& rd) const;
  ir::HvlKind InferReceiverHvlKind(const ir::SimDesign& design, const ir::IrExpr& recv) const;
  [[nodiscard]] ir::HvlKind ResolveReceiverHvlKind(const ir::SimDesign& design, const EvalVal& ev,
                                                   const ir::IrExpr& expr) const {
    return ev.runtime_hvl_kind.has_value() ? *ev.runtime_hvl_kind
                                           : InferReceiverHvlKind(design, expr);
  }
  ClassId InferReceiverClassId(const ir::SimDesign& design, const ir::IrExpr& recv,
                               uint32_t depth = 0u) const;
  EvalVal EvalHvlStmtReceiver(const ir::SimDesign& design, const StateBuffer& state,
                              const ir::HvlMethodCallIrStmt& node,
                              const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth);
  uint32_t EnsureWritableContainerForStmt(const ir::SimDesign& design, StateBuffer& state,
                                          const ir::HvlMethodCallIrStmt& node, ir::HvlKind rkind,
                                          std::vector<Logic4>& locals, uint64_t now, ProcessId pid);
  uint32_t EnsureWritableContainerForIndexLval(const ir::SimDesign& design, StateBuffer& state,
                                               const ir::HvlIndexLval& target,
                                               std::vector<Logic4>& locals, uint64_t now,
                                               ProcessId driver, bool assoc_key_is_string = false,
                                               bool fallback_four_state = true,
                                               uint32_t fallback_width = 32u,
                                               bool fallback_signed = true);
  std::optional<uint32_t> InferReceiverEnumId(const ir::SimDesign& design,
                                              const ir::IrExpr& recv) const;
  std::optional<uint32_t> ResolveReceiverEnumId(const ir::SimDesign& design,
                                                const StateBuffer& state, const ir::IrExpr& recv,
                                                const std::vector<Logic4>& locals, uint64_t now,
                                                uint32_t rec_depth);
  int64_t queue_last_index = -1;
  EvalVal EvalQueueIndex(const ir::SimDesign& design, const StateBuffer& state, uint32_t handle,
                         const ir::IrExpr& expr, const std::vector<Logic4>& locals, uint64_t now,
                         uint32_t rec_depth, bool allow_preponed = true);
  void EnforceQueueBound(QueueSlot& q);
  EvalVal EvalHvlIndexRead(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::HvlIndexReadIrExpr& rd, const std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth, bool create_queue = false,
                           bool create_assoc_key_str = false, bool force_elem_is_handle = false);
  EvalVal EvalObjFieldRead(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::ObjFieldReadIrExpr& rd, const std::vector<Logic4>& locals,
                           uint64_t now, uint32_t rec_depth);
  EvalVal EvalHvlMethodExpr(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::HvlMethodCallIrExpr& mc, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  ir::FuncCallIrExpr BuildEvaluatedMethodCall(
      const ir::SimDesign& design, const StateBuffer& state, uint32_t target_sub_id,
      ObjectId target_this, const std::vector<ir::IrExprPtr>& args, uint64_t default_arg_mask,
      const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
      const std::vector<std::optional<ir::IrLvalue>>* arg_lvals = nullptr);
  Logic4 AllocInitialLocalValue(const ir::LocalSlotMeta& m);
  void ComputeSubprogramReadOnlyInputs(const ir::SimDesign& design);
  void InitCalleeLocals(const ir::SimSubprogram& sub, std::vector<Logic4>& callee_locals,
                        std::span<const ir::IrExprPtr> supplied_args);
  void InitCalleeLocalsMask(const ir::SimSubprogram& sub, std::vector<Logic4>& callee_locals,
                            uint64_t skip_mask, std::span<const uint8_t> skip_wide = {});
  [[nodiscard]] static bool CanLaterArgsOrOutTargetsMutate(
      std::span<const ir::IrExprPtr> args,
      const std::vector<std::optional<ir::IrLvalue>>* arg_lvals, size_t arg_idx,
      bool has_non_input_param = false) noexcept;
  [[nodiscard]] Logic4 CloneInputArgIfNeeded(uint32_t sub_id, size_t arg_idx,
                                             const ir::LocalSlotMeta& slot_meta, ir::HvlKind src_hk,
                                             const Logic4& rhs, bool src_is_fresh_temp = false,
                                             bool allow_elide = true);
  bool InitObjectFields(const ir::SimDesign& design, const StateBuffer& state, ObjectId oid,
                        const ir::SimClassDef& cdef, const std::vector<Logic4>& locals,
                        uint64_t now, uint32_t rec_depth);
  EvalVal EvalShallowCopyObject(const ir::SimDesign& design, const StateBuffer& state,
                                const ir::HvlNewIrExpr& ne, const std::vector<Logic4>& locals,
                                uint64_t now, uint32_t rec_depth);
  void ReportNullHandleDeref(std::string_view op, std::string_view member, SourceLoc loc);
  std::optional<Logic4> EvalContainerEquality(const StateBuffer& state, ir::IrBinaryOp op,
                                              ir::HvlKind lk, ir::HvlKind rk, uint32_t lh,
                                              uint32_t rh, uint32_t depth = 0u);
  std::optional<EvalVal> EvalStringBuiltinMethod(const ir::SimDesign& design,
                                                 const StateBuffer& state, const EvalVal& recv,
                                                 const ir::HvlMethodCallIrExpr& mc,
                                                 const std::vector<Logic4>& locals, uint64_t now,
                                                 uint32_t rec_depth);
  bool ExecStringBuiltinStmt(const ir::SimDesign& design, StateBuffer& state, const EvalVal& recv,
                             const ir::HvlMethodCallIrStmt& node, std::vector<Logic4>& locals,
                             uint64_t now, ProcessId pid, uint32_t rec_depth);
  std::optional<EvalVal> EvalQueueBuiltinMethod(uint32_t handle, const ir::HvlMethodCallIrExpr& mc);
  Status ExecQueueBuiltinStmt(const ir::SimDesign& design, const StateBuffer& state,
                              uint32_t handle, const ir::HvlMethodCallIrStmt& node,
                              const std::vector<Logic4>& locals, uint64_t now, SourceLoc loc,
                              uint32_t rec_depth);
  bool StepAssocArrayIter(const ir::SimDesign& design, StateBuffer& state, uint32_t handle,
                          std::string_view method, const std::vector<ir::IrExprPtr>& args,
                          const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                          std::vector<Logic4>& locals, uint64_t now, ProcessId pid,
                          uint32_t rec_depth);
  std::optional<EvalVal> EvalAssocArrayBuiltinMethod(const ir::SimDesign& design,
                                                     const StateBuffer& state, uint32_t handle,
                                                     const ir::HvlMethodCallIrExpr& mc,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth);
  void ExecAssocArrayBuiltinStmt(const ir::SimDesign& design, StateBuffer& state, uint32_t handle,
                                 const ir::HvlMethodCallIrStmt& node, std::vector<Logic4>& locals,
                                 uint64_t now, ProcessId pid, uint32_t rec_depth);
  void SampleCovergroupInstance(const ir::SimDesign& design, const StateBuffer& state,
                                uint32_t cg_handle, const std::vector<ir::IrExprPtr>& args,
                                const std::vector<Logic4>& caller_locals, uint64_t now,
                                uint32_t rec_depth);
  void ExecCovDbStmt(const ir::SimDesign& design, const StateBuffer& state,
                     const ir::CovDbIrStmt& stmt, const std::vector<Logic4>& locals, uint64_t now,
                     uint32_t rec_depth);
  EvalVal EvalRandomizeExpr(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::RandomizeIrExpr& re, const std::vector<Logic4>& locals,
                            uint64_t now, uint32_t rec_depth);
  void SnapshotStdRandArrays(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::RandomizeIrExpr& re, const std::vector<Logic4>& locals,
                             uint64_t now, uint32_t rec_depth, SolveRequest& req);
  void WritebackStdRandTargets(const ir::SimDesign& design, StateBuffer& state,
                               const ir::RandomizeIrExpr& re, const SolveOutcome& outcome,
                               std::vector<Logic4>& target_locs, uint64_t now, uint32_t rec_depth);
  EvalVal EvalCrvModeExpr(const ir::SimDesign& design, const StateBuffer& state,
                          const ir::CrvModeIrExpr& mq, const std::vector<Logic4>& locals,
                          uint64_t now, uint32_t rec_depth);
  void ExecCrvModeStmt(const ir::SimDesign& design, const StateBuffer& state,
                       const ir::CrvModeIrStmt& ms, const std::vector<Logic4>& locals, uint64_t now,
                       uint32_t rec_depth);

  // DPI-C & subprogram calls (`kernel_crv_cov*.cpp`, `dpi_export_runtime.cpp`, `kernel_stmt*.cpp`)
  EvalVal EvalDpiCall(const ir::SimDesign& design, const StateBuffer& state,
                      const ir::SimSubprogram& sub, const std::vector<ir::IrExprPtr>& args,
                      const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                      const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth,
                      bool warn_two_state_inputs = true);
  bool MarshalDpiOpenArrayIn(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::SubprogramArgMeta& meta, const ir::IrExpr& arg_expr,
                             const std::vector<Logic4>& caller_locals, uint64_t now,
                             uint32_t rec_depth, DpiArgVal& out_val);
  void MarshalDpiOpenArrayOut(const ir::SimDesign& design, StateBuffer& mut_state,
                              const ir::SubprogramArgMeta& meta, const ir::IrLvalue& lv,
                              const std::vector<Logic4>& caller_locals, const DpiArgVal& in_val);
  std::vector<DpiArgVal> BuildDpiCallArgs(const ir::SimDesign& design, const StateBuffer& state,
                                          const ir::SimSubprogram& sub,
                                          const std::vector<ir::IrExprPtr>& args,
                                          const std::vector<Logic4>& caller_locals, uint64_t now,
                                          uint32_t rec_depth, bool warn_two_state_inputs = true);
  std::string_view ResolveDpiCallScope(const ir::SimDesign& design,
                                       const ir::SimSubprogram& sub) const noexcept;
  void WritebackDpiCallOutputs(const ir::SimDesign& design, StateBuffer& state,
                               const ir::SimSubprogram& sub,
                               const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                               std::vector<Logic4>& caller_locals,
                               const std::vector<DpiArgVal>& dpi_args, uint64_t now);
  Status StartOrResumeDpiTaskFiber(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                   const ir::SimSubprogram& sub,
                                   const std::vector<ir::IrExprPtr>& args,
                                   const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                                   uint64_t now);
  Status StepDpiTaskResumeFrame(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                uint64_t now);
  void AbortAllDpiFibers() noexcept;
  std::optional<EvalVal> TryCallUvmDpiBridge(const ir::SimDesign& design, const StateBuffer& state,
                                             const ir::SimSubprogram& sub,
                                             std::vector<DpiArgVal>& dpi_args, uint64_t now);
  std::optional<EvalVal> TryCallUpfDpiBridge(const ir::SimDesign& design,
                                             const ir::SimSubprogram& sub,
                                             const std::vector<DpiArgVal>& dpi_args, uint64_t now);
  EvalVal EvalPureOrMutatingFunc(
      const ir::SimDesign& design, const StateBuffer& state, const ir::FuncCallIrExpr& call,
      const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth,
      const std::vector<std::optional<ir::IrLvalue>>* override_arg_lvals = nullptr,
      std::optional<ObjectId> callee_this = std::nullopt,
      std::span<const ir::HvlKind> override_arg_hvl_kinds = {}, bool args_pre_marshaled = false,
      std::span<detail::PreEvaluatedArg> pre_eval_args = {});
  void ExecSyncStmt(const ir::SimDesign& design, const StateBuffer& state, const ir::IrStmt& stmt,
                    const ir::SimSubprogram& sub, std::vector<Logic4>& locals, uint64_t now,
                    uint32_t rec_depth, bool& returned, bool& broke, bool& continued);
  void CommitLocalValue(const ir::LocalLval& lv, Logic4 v, std::vector<Logic4>& locals,
                        const ir::SimDesign& design, uint64_t now, std::optional<int64_t> ov_off,
                        uint32_t ov_w);
  void WriteLocalLval(const ir::LocalLval& lv, const Logic4& rhs, std::vector<Logic4>& locals,
                      const ir::SimDesign& design, const StateBuffer& state, uint64_t now,
                      uint32_t rec_depth);
  void WriteLocalLval(const ir::LocalLval& lv, Logic4&& rhs, std::vector<Logic4>& locals,
                      const ir::SimDesign& design, const StateBuffer& state, uint64_t now,
                      uint32_t rec_depth);

  // Core scheduler & state commits (`kernel_scheduler*.cpp`, `kernel_state*.cpp`,
  // `kernel_parallel.cpp`)
  void CommitSignalWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                         const Logic4& new_val, ProcessId driver);
  void CommitNarrow64Write(const ir::SimDesign& design, StateBuffer& state,
                           const detail::NarrowWrite64& w);
  void FlushWorkerNarrowNbaLogs(uint32_t active_workers);
  void MaterializeNarrowNbaQueue();
  Status ApplyForce(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                    const Logic4& val, ProcessId driver);
  Status ApplyForceSlice(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                         uint32_t lsb, uint32_t width, const Logic4& val, ProcessId driver);
  Status ApplyRelease(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                      ProcessId driver);
  Status ApplyReleaseSlice(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                           uint32_t lsb, uint32_t width, ProcessId driver);
  Status ApplyForceArrayElem(const ir::SimDesign& design, StateBuffer& state, ArrayId arr,
                             uint32_t linear_idx, const Logic4& val);
  Status ApplyReleaseArrayElem(const ir::SimDesign& design, StateBuffer& state, ArrayId arr,
                               uint32_t linear_idx);
  void NotifyArrayElemChanged(ArrayId arr, uint32_t linear_idx, const Logic4* after_val);
  void RequeueActiveFront(ProcessId pid);
  Result<RunResult> RunSlice(const RunSliceOpts& slice);
  Status RunActiveRegionWave(const ir::SimDesign& design, StateBuffer& state, uint64_t now,
                             const RunOptions& options);
  Status EnsureInitialized();
  Status RunFinalBlocksIfNeeded();
  void ExecFinishOrStop(const ir::SimDesign& design, const StateBuffer& state,
                        const ir::FinishIrStmt& node, SourceLoc loc,
                        const std::vector<Logic4>& locals, uint64_t now);
  void CommitArrayWrite(StateBuffer& state, ArrayId arr, uint32_t linear_idx, const Logic4& val,
                        std::optional<int64_t> slice_lsb = std::nullopt, uint32_t slice_width = 0);
  void CommitNetDriverWrite(const ir::SimDesign& design, StateBuffer& state, NetId net_id,
                            DriverId drv_id, const Logic4& slice_val, ProcessId driver);
  void InitNetFastPathsAndMemberTables(const ir::SimDesign& design, const StateBuffer& state);
  void ResetNetFastPathSyncOnRestore() noexcept;
  void InvalidateNetDirectWrite(const ir::SimDesign& design, SignalId sig) noexcept;
  void OnSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                       ProcessId driver);
  void EnqueueActive(ProcessId pid);
  void ScheduleClockingSkewWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                 Logic4 val, uint64_t delay, uint64_t now, ProcessId driver,
                                 std::optional<ClockingSlice> slice = std::nullopt,
                                 NetId net_id = NetId::Invalid(),
                                 DriverId net_driver = DriverId::Invalid());
  [[nodiscard]] Logic4 CloneEmbeddedStructContainers(const Logic4& bits,
                                                     const std::vector<uint32_t>& offsets,
                                                     const std::vector<ir::HvlKind>& kinds,
                                                     uint32_t depth = 0u);
  [[nodiscard]] Logic4 CloneContainerIfNeeded(
      ir::HvlKind dst_hk, ir::HvlKind src_hk, const Logic4& rhs, uint32_t capacity = 0,
      std::optional<std::pair<int64_t, bool>> dst_fixed_bounds = std::nullopt, uint32_t depth = 0u,
      std::optional<bool> dst_elem_four_state = std::nullopt,
      std::span<const ir::ClassFieldDim> dst_dims = {}, bool src_is_fresh_temp = false);
  [[nodiscard]] HvlValue PrepareContainerElemWrite(ir::HvlKind elem_kind, uint32_t elem_max_bound,
                                                   const std::vector<uint32_t>& offs,
                                                   const std::vector<ir::HvlKind>& kinds,
                                                   ir::HvlKind rhs_hk, const Logic4& rhs,
                                                   uint32_t elem_w, bool elem_sg,
                                                   bool resize_scalar);
  uint32_t EnsureStructQueueHandle(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::HvlMethodCallIrStmt& node, std::vector<Logic4>& locals,
                                   uint64_t now, ProcessId driver);
  bool TryWriteBackSliceHandle(const ir::SimDesign& design, StateBuffer& state,
                               const ir::IrExpr& expr, uint32_t handle, std::vector<Logic4>& locals,
                               uint64_t now, ProcessId driver);
  void CommitHvlContainerIndexWrite(ir::HvlKind target_kind, uint32_t h, const EvalVal& kv,
                                    const Logic4& rhs, const Logic4& slice_rhs,
                                    std::optional<std::string_view> rhs_str,
                                    ir::HvlKind rhs_hvl_kind, std::optional<int64_t> slice_lsb,
                                    uint32_t slice_width, std::pair<int64_t, int64_t> slice_clip);
  EvalVal EvalHvlNewDynArray(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::HvlNewIrExpr& ne, const std::vector<Logic4>& locals,
                             uint64_t now, uint32_t rec_depth);
  [[nodiscard]] Logic4 EvalQueueConcatToHandle(const ir::SimDesign& design,
                                               const StateBuffer& state,
                                               const ir::ConcatIrExpr& cat,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth);
  [[nodiscard]] ir::HvlKind ResolveLvalHvlKind(const ir::SimDesign& design,
                                               const ir::IrLvalue& lv) const noexcept;
  void CommitBlockingLvalue(const ir::SimDesign& design, StateBuffer& state, const ir::IrLvalue& lv,
                            const Logic4& rhs, std::vector<Logic4>& locals, uint64_t now,
                            ProcessId driver,
                            std::optional<std::string_view> rhs_str = std::nullopt,
                            ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone,
                            bool rhs_is_fresh_temp = false);
  void ScheduleNbaLvalue(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::IrLvalue& lv, const Logic4& rhs,
                         const std::vector<Logic4>& locals, uint64_t now, ProcessId driver,
                         uint64_t delay_ticks = 0u, ir::HvlKind rhs_hvl_kind = ir::HvlKind::kNone,
                         bool rhs_is_fresh_temp = false);
  Logic4 EvalGateOutput(const ir::SimDesign& design, const StateBuffer& state,
                        const ir::GateEvalSpec& spec, uint64_t now);
  void EvalCombinationalIntoLog(const ir::SimDesign& design, const StateBuffer& state,
                                const ir::SimProcess& proc, uint64_t now, detail::SimWriteLog& log);
  Status RunParallelCombWave(const ir::SimDesign& design, StateBuffer& state,
                             std::vector<ProcessId>& comb_wave, uint64_t now,
                             bool allow_levelized_absorb = false);
  Status RunSplittableCombBlock(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                uint64_t now);
  Status RunParallelFfWave(const ir::SimDesign& design, StateBuffer& state,
                           const std::vector<ProcessId>& ff_wave, uint64_t now,
                           size_t rearm_begin = 0u);
  void FlushParallelCoverageAndBranches(uint32_t active_logs);
  void RearmEventWaitProcesses(const ir::SimDesign& design, const std::vector<ProcessId>& wave,
                               size_t start_idx = 0u);
  [[nodiscard]] bool IsCanonicalBatchFf(const ir::SimDesign& design, ProcessId pid) const noexcept;
  void RecomputeBatchFfPerturbed(const ir::SimDesign& design) noexcept;
  void MaterializeFfBatches(std::vector<PendingFfBatch>& batches);
  void MaterializePendingFfBatches();
  void WakeStaticBatchProcsToVec(const std::vector<PendingFfBatch>& batches,
                                 std::vector<ProcessId>& out_ready);
  size_t PrependBatchFfWaves(const ir::SimDesign& design,
                             const std::vector<PendingFfBatch>& batches,
                             std::vector<ProcessId>& ff_wave);
  void CommitDirectLogWrite(const ir::SimDesign& design, StateBuffer& state,
                            const detail::SimWriteLog::DirectWrite& w);
  void CommitMergedCombLogs(const ir::SimDesign& design, StateBuffer& state, uint32_t active_logs);
  void EnsureWavePoolInitialized();

  // System tasks & formatting (`kernel_systasks*.cpp`)
  std::string FormatDisplayArgs(const ir::SimDesign& design, const StateBuffer& state,
                                const std::vector<ir::IrExprPtr>& args,
                                const std::vector<Logic4>& locals, uint64_t now);
  std::string FormatDisplay(const ir::SimDesign& design, const StateBuffer& state,
                            const ir::DisplayIrStmt& ds, const std::vector<Logic4>& locals,
                            uint64_t now);
  Status ExecReadMem(const ir::SimDesign& design, StateBuffer& state, const ir::ReadMemIrStmt& rm,
                     const std::vector<Logic4>& locals, uint64_t now,
                     const std::filesystem::path& work_dir);

  // Process / IPC / RNG runtime (`kernel_process_ipc.cpp`, `kernel_stmt*.cpp`,
  // `kernel_hvl_stmt.cpp`)
  void DisableDescendants(ProcessId parent_id);
  void NotifyForkChildFinished(ProcessId child_id);
  void TriggerEventHandle(uint32_t handle, uint64_t now);
  void NotifyProcessFinished(ProcessId pid);
  void KillProcess(ProcessId target);
  [[nodiscard]] const Logic4& ReadLocalSlot(uint32_t slot,
                                            const std::vector<Logic4>& locals) const noexcept;
  [[nodiscard]] Logic4& MutLocalSlot(uint32_t slot, std::vector<Logic4>& locals) noexcept;
  [[nodiscard]] std::vector<Logic4> SnapshotEffectiveLocals(
      const std::vector<Logic4>& locals, const std::vector<uint32_t>& shared_cells) const;
  void PromoteLocalsToSharedCells(std::vector<Logic4>& locals, std::vector<uint32_t>& shared_cells);
  void DetachAutoLocalSlots(const ir::SimDesign& design, ProcessId pid,
                            const std::vector<uint32_t>& auto_slots);
  void SpawnForkChildren(const ir::ForkIrStmt& node, ProcessId parent_pid,
                         std::vector<Logic4>& parent_locals,
                         std::vector<uint32_t>& parent_shared_cells,
                         std::optional<uint32_t> origin_sub_id, ObjectId parent_this,
                         bool parent_reactive, ScopeId parent_prog, bool& suspended);
  void DisableNamedBlock(const ir::SimDesign& design, ProcessId caller_pid,
                         std::string_view target_block);
  void RegisterDynamicWaiter(ProcessId pid, SignalId sig, ir::IrEdge edge,
                             const ir::IrExpr* iff_expr = nullptr,
                             const ir::IrExpr* cb_iff_expr = nullptr,
                             bool wake_in_observed = false);
  void RegisterDynamicArrayWaiter(ProcessId pid, ArrayId arr);
  void ClearProcessDynamicArrayWaits(ProcessId pid);
  void WakeArrayEventWaiters(ArrayId arr);
  void SyncDynamicArrayWaitersAfterRestore();
  [[nodiscard]] int64_t ProcessStatusCode(ProcessId tpid) const noexcept;
  void ClearProcessDynamicWaitsAfterWake(ProcessId pid);
  void CancelAllProcessWaits(ProcessId pid, std::vector<uint32_t>* out_affected_sems = nullptr);
  void DrainSemaphoreWaiters(SemaphoreSlot& sem);
  void DrainSemaphoresByHandles(std::span<const uint32_t> handles);
  void DrainAllSemaphores();
  void WakeNextMailboxGetter(MailboxSlot& mb);
  void WakeNextMailboxPutter(MailboxSlot& mb);
  void ExecWaitOrderStmt(const ir::SimDesign& design, const StateBuffer& state, ProcessId pid,
                         const ir::WaitOrderIrStmt& node, SourceLoc loc, uint64_t now,
                         bool& suspended);
  void SeedTopLevelProcessRngs();
  void SeedNewObjectRng(ObjectId oid);
  [[nodiscard]] uint64_t& ActivePrngState(ProcessId pid);
  [[nodiscard]] uint64_t& ObjectRngState(ObjectId oid);
  void ProcessSrandom(ProcessId target, int64_t seed);
  [[nodiscard]] std::string ProcessGetRandstate(ProcessId target);
  void ProcessSetRandstate(ProcessId target, std::string_view state_str);
  void ObjectSrandom(ObjectId target, int64_t seed);
  [[nodiscard]] std::string ObjectGetRandstate(ObjectId target);
  void ObjectSetRandstate(ObjectId target, std::string_view state_str);
  [[nodiscard]] uint32_t NextProcessSolveSeed(ProcessId pid);
  [[nodiscard]] uint32_t NextObjectSolveSeed(ObjectId oid);
  [[nodiscard]] std::optional<EvalVal> EvalProcessMethodExpr(const ir::SimDesign& design,
                                                             const StateBuffer& state, uint32_t h,
                                                             const ir::HvlMethodCallIrExpr& mc,
                                                             const std::vector<Logic4>& locals,
                                                             uint64_t now, uint32_t rec_depth);
  [[nodiscard]] std::optional<EvalVal> TryEvalObjectRngMethodExpr(const ir::SimDesign& design,
                                                                  const StateBuffer& state,
                                                                  ObjectId oid,
                                                                  const ir::HvlMethodCallIrExpr& mc,
                                                                  const std::vector<Logic4>& locals,
                                                                  uint64_t now, uint32_t rec_depth);
  [[nodiscard]] bool TryExecObjectRngMethodStmt(const ir::SimDesign& design,
                                                const StateBuffer& state, ObjectId oid,
                                                const ir::HvlMethodCallIrStmt& node,
                                                const std::vector<Logic4>& locals, uint64_t now,
                                                uint32_t rec_depth);
  [[nodiscard]] std::vector<uint32_t>* ResolveRefSharedCells(const RefBinding& rb);
  const std::vector<ir::LocalSlotMeta>* ActiveLocalMetasForProc(const ir::SimDesign& design,
                                                                ProcessId pid) const;
  const std::vector<ir::LocalSlotMeta>* RootLocalMetasForProc(const ir::SimDesign& design,
                                                              uint32_t proc_idx) const;
  Status RunProceduralProcess(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                              uint64_t now, const std::filesystem::path& work_dir);
  void ExecAssignStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                      const ir::IrStmt* cur_stmt, const ir::AssignIrStmt& node, uint64_t now,
                      bool& suspended);
  [[nodiscard]] CapturedOutTarget CaptureBlockingIntraDelayTarget(const ir::SimDesign& design,
                                                                  StateBuffer& state,
                                                                  const ir::IrLvalue& lhs,
                                                                  ProcessId pid, uint64_t now);
  void SuspendBlockingIntraDelay(ProcessId pid, const ir::IrStmt* cur_stmt,
                                 std::unique_ptr<PendingBlockingIntraDelay> pend,
                                 uint64_t delay_ticks, uint64_t now, bool& suspended);
  void FinishBlockingIntraDelayFrame(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                     uint64_t now);
  Status StepProceduralStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                            const ir::IrStmt* cur_stmt, uint64_t now,
                            const std::filesystem::path& work_dir, bool& suspended);

  // SVA & region helpers (`kernel_sva*.cpp`, `kernel_regions*.cpp`)
  struct McEvalCtx;
  [[nodiscard]] bool HookWantsAssertionEvents() const noexcept {
    return owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr &&
           owner_kernel_->hook_->WantsAssertionEvents();
  }
  [[nodiscard]] bool HookWantsVacuousAssertionEvents() const noexcept {
    return HookWantsAssertionEvents() && owner_kernel_->hook_->WantsVacuousAssertionEvents();
  }
  [[nodiscard]] bool NeedsNonFailAssertionEvent() const noexcept {
    return CanRetainNonFailAssertionEvent() || HookWantsAssertionEvents();
  }
  void RecordAssertionEvent(AssertionEvent ev);
  void ExecSvaActionStmtMut(const ir::SimDesign& design, StateBuffer& state, const ir::IrStmt* stmt,
                            uint64_t now, std::vector<Logic4>& locs,
                            const std::string* sampled_display);
  void ExecSvaMatchCallStmtMut(const ir::SimDesign& design, StateBuffer& state,
                               const ir::IrStmt* stmt, std::vector<Logic4>& locs, uint64_t now);
  void ExecSvaActionStmt(const ir::SimDesign& design, StateBuffer& state, const ir::IrStmt* stmt,
                         uint64_t now, const std::vector<Logic4>* locals_override = nullptr,
                         const std::string* sampled_display = nullptr,
                         ScopeId scope = ScopeId::Invalid(), std::string_view sub_path = {});
  void ApplySvaMatchItems(const ir::SimDesign& design, const StateBuffer& st,
                          const ir::SimConcurrentAssert& a,
                          const std::vector<ir::SvaLocalAssignIr>& items, std::vector<Logic4>& locs,
                          uint64_t now);
  static detail::SvaSeqRuntimePtr MakeSvaSeqState(const ir::SvaSeqNode* node,
                                                  std::vector<Logic4> locals);
  static detail::SvaPropRuntimePtr MakeSvaPropState(const ir::SvaPropNode* node,
                                                    std::vector<Logic4> locals);
  detail::SvaSeqStepResult StepSvaSeq(const ir::SimDesign& design, const StateBuffer& st,
                                      const ir::SimConcurrentAssert& a,
                                      detail::SvaSeqRuntimeState& s, uint64_t now);
  [[nodiscard]] detail::SvaPropEvalStatus StepSvaProp(const ir::SimDesign& design,
                                                      const StateBuffer& st,
                                                      const StateBuffer& live_st,
                                                      const ir::SimConcurrentAssert& a,
                                                      detail::SvaPropRuntimeState& p, uint64_t now);
  [[nodiscard]] detail::SvaPropEvalStatus CheckPropAsyncAbort(const ir::SimDesign& design,
                                                              const StateBuffer& live_state,
                                                              detail::SvaPropRuntimeState& p,
                                                              uint64_t now);
  void CheckMultiClkAsyncAborts(const ir::SimDesign& design, const StateBuffer& live_state,
                                uint32_t aid, const ir::SimConcurrentAssert& a,
                                SvaMonitorState& mon, uint64_t now,
                                std::vector<QueuedSvaMatchCall>& queued_actions);
  [[nodiscard]] bool DispatchSvaOutcome(const ir::SimConcurrentAssert& a, SvaMonitorState& mon,
                                        const SvaPropAttempt& att, detail::SvaPropEvalStatus status,
                                        uint64_t now, bool is_async,
                                        std::vector<QueuedSvaMatchCall>& queued_actions);
  void EvaluatePendingSvaTicks(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void BuildSvaFastMeta(const ir::SimDesign& design);
  void InitOrHydrateDerivedExec(const ir::SimDesign& design, const StateBuffer& state,
                                const RunOptions& options);
  void EvaluateSvaTicksWithFastpath(const ir::SimDesign& design, StateBuffer& state,
                                    const std::vector<uint32_t>& ticks, uint64_t now);
  void EvaluateSingleSvaTickGeneral(const ir::SimDesign& design, StateBuffer& state, uint32_t aid,
                                    uint64_t now, bool& mutated_state_or_ctl);
  void CommitFastSvaOutcome(const ir::SimDesign& design, StateBuffer& state, uint32_t aid,
                            const detail::StagedSvaOutcome& out, uint64_t now,
                            bool& mutated_state_or_ctl);
  void EvaluateMultiClkSvaTick(const ir::SimDesign& design, StateBuffer& state, uint32_t aid,
                               uint64_t now);
  void ExecSvaMatchCallStmt(const ir::SimDesign& design, StateBuffer& state, const ir::IrStmt* stmt,
                            const std::vector<Logic4>& locals, uint64_t now,
                            ScopeId scope = ScopeId::Invalid(), std::string_view sub_path = {});
  void FlushPendingSvaMatchCalls(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void CheckAsyncSvaAbortsForList(const ir::SimDesign& design, StateBuffer& state,
                                  const std::vector<uint32_t>& aids, uint64_t now);
  void CheckAsyncSvaAbortsForSignal(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                    uint64_t now);
  void CheckAsyncSvaAbortsForArray(const ir::SimDesign& design, StateBuffer& state, ArrayId arr,
                                   uint64_t now);
  void FinalizePendingSvaAtEndOfSim(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void ExecAssertControlStmt(const ir::SimDesign& design, StateBuffer& state,
                             const ir::AssertControlIrStmt& node, const std::vector<Logic4>& locals,
                             uint64_t now);
  void ExecExpectStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                      const ir::IrStmt* cur_stmt, const ir::ExpectIrStmt& node, uint64_t now,
                      bool& suspended);
  void ResumeExpectWaiter(ProcessId pid, const ir::IrStmt* action_stmt);
  [[nodiscard]] SvaControlState GetImmAssertControl(const ir::AssertIrStmt& as,
                                                    const std::string& resolved_label) const;
  AssertionStats& EnsureAssertionStats(std::string_view label, std::string_view kind,
                                       bool is_concurrent);
  AssertionStats& MonitorAssertionStats(uint32_t aid, const ir::SimConcurrentAssert& a,
                                        std::string_view kind_override = {});
  [[nodiscard]] const Logic4* FindSvaOverlaySignal(SignalId sig) const noexcept {
    if (sva_read_overlay_ != nullptr && !sva_read_overlay_->signal_vals.empty()) {
      if (const auto it = sva_tracked_sig_to_slot_.find(sig.raw);
          it != sva_tracked_sig_to_slot_.end() &&
          it->second < sva_read_overlay_->signal_vals.size()) {
        return &sva_read_overlay_->signal_vals[it->second];
      }
    }
    return nullptr;
  }
  [[nodiscard]] Result<Logic4> ReadEffectiveSignal(const StateBuffer& state, SignalId sig) const {
    if (const Logic4* ov = FindSvaOverlaySignal(sig); ov != nullptr) {
      return *ov;
    }
    return state.ReadEffective(sig);
  }
  [[nodiscard]] Result<Logic4> ReadLiveEffectiveSignal(SignalId sig) const {
    if (owner_kernel_ == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "no active kernel state"));
    }
    return owner_kernel_->state_.ReadEffective(sig);
  }
  [[nodiscard]] Bit4 ReadEffectiveBitWithOverlay(const StateBuffer& state, SignalId sig,
                                                 int64_t phys_lsb) const {
    if (sva_read_overlay_ != nullptr) {
      const auto val = ReadEffectiveSignal(state, sig);
      if (!val.has_value() || phys_lsb < 0 || std::cmp_greater_equal(phys_lsb, val->Width())) {
        return Bit4::kX;
      }
      return val->Bit(static_cast<uint32_t>(phys_lsb));
    }
    return state.ReadEffectiveBit(sig, phys_lsb);
  }
  [[nodiscard]] Result<Logic4> ReadArrayElemWithOverlay(const StateBuffer& state, ArrayId arr,
                                                        uint32_t linear_idx) const {
    if (sva_read_overlay_ != nullptr) {
      if (const auto it = sva_read_overlay_->arrays.find(arr.raw);
          it != sva_read_overlay_->arrays.end() && linear_idx < it->second.size()) {
        return it->second[linear_idx];
      }
    }
    return state.ReadArrayElem(arr, linear_idx);
  }
  [[nodiscard]] const detail::SvaHistoryRing* LookupClockSvaHistory(SignalId sig,
                                                                    ir::IrEdge edge) const noexcept;
  [[nodiscard]] std::shared_ptr<const detail::SvaSampledSnapshot> CaptureSvaSampledSnapshot(
      const ir::SimDesign& design, const StateBuffer& src) const;
  void RecordSampledClockEdge(SignalId sig, const Logic4& old_val, const Logic4& new_val);
  void CommitPendingSampledClockHistory(const ir::SimDesign& design, uint64_t now);
  EvalVal EvalSampledValueFunc(const ir::SimDesign& design, const StateBuffer& state,
                               const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                               uint64_t now, uint32_t rec_depth);
  void InitProgramAndSvaRuntime(const ir::SimDesign& design);
  void InitParallelUniqueWriterMask(const ir::SimDesign& design);
  void FlushDeferredAssertionsForProcess(ProcessId pid);
  void ExecImmediateOrDeferredAssert(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                     const ir::IrStmt* cur_stmt, const ir::AssertIrStmt& node,
                                     uint64_t now);
  void FlushObservedDeferredAsserts(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void FlushFinalDeferredAsserts(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void HandleMonitorStmt(const ir::DisplayIrStmt& node, ProcessId pid);
  void FlushMonitorPostponed(const ir::SimDesign& design, const StateBuffer& state, uint64_t now);
  void ExecProgramExit(const ir::SimDesign& design, ProcessId pid);
  void CheckProgramAutoExit(const ir::SimDesign& design, ProcessId finished_pid);
  bool RegisterCondWaiter(const ir::SimDesign& design, ProcessId pid, const ir::IrExpr* cond);
  void MarkCondWaitersDirtyVec(std::vector<CondWaiterSub>& vec);
  void MarkCondWaitersDirtyForSignal(SignalId sig);
  void MarkCondWaitersDirtyForArray(ArrayId arr);
  void RebuildCondWaiterSubscriptions(const ir::SimDesign& design);
  bool PollCondWaiters(const ir::SimDesign& design, const StateBuffer& state, uint64_t now);
  Result<bool> StepReactiveRegionSet(const ir::SimDesign& design, StateBuffer& state, uint64_t now,
                                     const std::filesystem::path& work_dir,
                                     const RunSliceOpts& slice, uint64_t& deltas_this_slice,
                                     bool& paused_by_step);
  void FinishTaskCallFrame(const ir::SimDesign& design, StateBuffer& state, ProcRuntime& pr,
                           uint64_t now, ProcessId pid);
  Status ExecHvlMethodStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                           const ir::IrStmt* cur_stmt, const ir::HvlMethodCallIrStmt& node,
                           uint64_t now, bool& suspended);
  void ExecSyncHvlMethodStmt(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::HvlMethodCallIrStmt& node, std::vector<Logic4>& locals,
                             uint64_t now, uint32_t rec_depth);

  // RNM, condition coverage, safety watchdogs, GC, and checkpointing
  void CoerceAssignRhs(const ir::SimDesign& design, const ir::IrLvalue& lv, EvalVal& rhs) const;
  EvalVal EvalRnmSysFunc(const ir::SimDesign& design, const StateBuffer& state,
                         const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                         uint64_t now, uint32_t rec_depth);
  Logic4 ResolveUserNettype(const ir::SimDesign& design, StateBuffer& state, const ir::SimNet& net,
                            const std::vector<Logic4>& driver_vals, uint64_t now);
  static std::string FormatRealDisplay(double val, char spec, bool has_width, uint32_t field_width,
                                       bool has_prec, uint32_t prec);
  bool recording_cond_cov_ = false;
  void RecordConditionDecision(const ir::SimDesign& design, const StateBuffer& state,
                               const ir::IrExpr* cond_expr, bool decision_true,
                               const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth);
  [[nodiscard]] bool CheckExternalStop() noexcept;
  [[nodiscard]] bool CheckLoopBudget(uint64_t& iter_count, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] uint32_t ActiveTaskCallDepth(ProcessId pid) const noexcept;
  [[nodiscard]] bool CheckRecursionDepth(std::string_view sub_name,
                                         SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] bool CheckHeapBudget(uint64_t extra_bytes, SourceLoc loc = SourceLoc::Unknown());
  void ReportHeapLimitIfExceeded(SourceLoc loc = SourceLoc::Unknown());
  void FlushAndCloseOutputs() noexcept;
  void UpdateGcThresholdsAfterCollect(const HvlGcStats& stats) noexcept;
  HvlGcStats CollectGarbageNow();
  struct StagedCheckpoint {
    StateBuffer state;
    std::vector<std::string> string_signals;
    std::unordered_map<uint64_t, std::string> local_string_pool;
    std::vector<std::vector<Logic4>> net_drivers;
    std::vector<ProcRuntime> procs;
    std::deque<ProcessId> active_queue;
    std::deque<ProcessId> inactive_queue;
    std::vector<NbaSignalWrite> nba_signal_queue;
    std::vector<NbaArrayWrite> nba_array_queue;
    std::vector<std::vector<DynamicWaiter>> dynamic_waiters;
    std::vector<std::vector<DynamicArrayWaiter>> dynamic_array_waiters;
    std::vector<std::shared_ptr<ExprEventWaiter>> expr_event_waiters;
    std::map<uint64_t, TimeSlot> time_wheel;
    HvlHeap hvl_heap;

    // Extended V2/V3 state.
    StateBuffer preponed_state;
    bool preponed_captured = false;
    std::deque<ProcessId> reactive_queue;
    std::deque<ProcessId> re_inactive_queue;
    std::vector<NbaSignalWrite> re_nba_signal_queue;
    std::vector<NbaArrayWrite> re_nba_array_queue;
    std::vector<uint32_t> nba_event_triggers;
    std::vector<uint32_t> re_nba_event_triggers;
    std::vector<ProcessId> cond_waiters;
    std::vector<WaitOrderWaiter> wait_order_waiters;
    std::vector<StrobeEntry> strobe_queue;
    uint64_t error_count = 0;
    uint64_t fatal_count = 0;
    uint64_t xprop_merges = 0;
    uint64_t xprop_2state_losses = 0;
    bool pending_implicit_finish = false;
    std::vector<bool> program_scope_exited;
    std::vector<ObjectId> pinned_objects;
    std::vector<uint64_t> clocking_last_event_time;
    std::unordered_map<uint32_t, std::vector<PendingCycleDrive>> pending_cycle_drives_by_clk;
    std::unordered_map<uint32_t, std::vector<PendingCycleArrayDrive>>
        pending_cycle_array_drives_by_clk;
  };

  void WriteExtendedCheckpointSection(void* writer_ptr, const void* stbl_ptr) const;
  void WriteExprEventWaitersSection(void* writer_ptr, const void* stbl_ptr) const;
  void WriteClockingDrivesSection(void* writer_ptr, const ir::SimDesign& design) const;
  void WriteDynamicArrayWaitersSection(void* writer_ptr) const;
  [[nodiscard]] static Status ReadExtendedCheckpointSectionStaged(void* reader_ptr,
                                                                  const void* stbl_ptr,
                                                                  const ir::SimDesign& design,
                                                                  StagedCheckpoint& staged,
                                                                  uint32_t ckpt_version);
  [[nodiscard]] static Status ReadExprEventWaitersSectionStaged(void* reader_ptr,
                                                                const void* stbl_ptr,
                                                                const ir::SimDesign& design,
                                                                StagedCheckpoint& staged);
  [[nodiscard]] static Status ReadClockingDrivesSectionStaged(void* reader_ptr,
                                                              const ir::SimDesign& design,
                                                              StagedCheckpoint& staged);
  [[nodiscard]] static Status ReadDynamicArrayWaitersSectionStaged(void* reader_ptr,
                                                                   const ir::SimDesign& design,
                                                                   StagedCheckpoint& staged);
  void ApplyRestoredClockingDrives(StagedCheckpoint& staged);
  static void ReconstructLegacyWaitKinds(StagedCheckpoint& staged) noexcept;

  // X-Propagation engine (`kernel_xprop*.cpp`)
  void InitXPropRuntime(const ir::SimDesign& design);
  [[nodiscard]] bool IsXPropEnabled(ProcessId pid) const noexcept;
  [[nodiscard]] XPropMode ActiveXPropMode(ProcessId pid) const noexcept;
  [[nodiscard]] bool IsXPropClockEnabled(ProcessId pid) const noexcept;
  [[nodiscard]] std::optional<Logic4> ReadXPropOverlaySig(SignalId sig) const;
  [[nodiscard]] std::optional<Logic4> ReadXPropOverlayArr(ArrayId arr, uint32_t linear_idx) const;
  void RecordXPropOverlaySigWrite(const ir::SimDesign& design, const StateBuffer& state,
                                  SignalId sig, const Logic4& val, std::optional<int64_t> slice_lsb,
                                  uint32_t slice_width, bool non_blocking);
  void RecordXPropOverlayArrWrite(const ir::SimDesign& design, const StateBuffer& state,
                                  ArrayId arr, uint32_t linear_idx, const Logic4& val,
                                  std::optional<int64_t> slice_lsb, uint32_t slice_width,
                                  bool non_blocking);
  void RecordXPropOverlayLocalWrite(uint32_t slot, uint32_t width, std::optional<int64_t> slice_lsb,
                                    uint32_t slice_width);
  void WarnTwoStateXLoss(const ir::SimDesign& design, std::string_view target_name,
                         std::optional<SignalId> sig, std::optional<ArrayId> arr,
                         const Logic4& raw_val, uint64_t now);
  void CheckIfQualifierViolations(const ir::SimDesign& design, const StateBuffer& state,
                                  const ir::IrStmt* cur_stmt, const ir::IfIrStmt& node,
                                  const std::vector<Logic4>& locals, uint64_t now);
  void CheckCaseQualifierViolations(const ir::SimDesign& design, const StateBuffer& state,
                                    const ir::IrStmt* cur_stmt, const ir::CaseIrStmt& node,
                                    const std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropIf(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                      const ir::IrStmt* cur_stmt, const ir::IfIrStmt& node, const Logic4& cond_val,
                      std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropCase(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                        const ir::IrStmt* cur_stmt, const ir::CaseIrStmt& node,
                        std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropLoop(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                        const ir::IrStmt* body, const std::vector<ir::IrStmtPtr>* step,
                        SourceLoc loc, std::string_view kind, std::string_view cond_text,
                        const Logic4& cond_val, std::vector<Logic4>& locals, uint64_t now);
  bool TryExecXPropAmbiguousEdge(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                 const ir::IrStmt* body, std::vector<Logic4>& locals, uint64_t now);
  void ApplyXPropUnknownSliceWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                   const Logic4& idx_val, const Logic4& rhs, uint32_t slice_width,
                                   bool non_blocking, ProcessId driver, uint32_t clip_lo = 0u,
                                   uint32_t clip_hi = std::numeric_limits<uint32_t>::max(),
                                   int64_t slice_base = 0);
  void ApplyXPropUnknownLocalSliceWrite(const ir::LocalLval& lv, const Logic4& idx_val,
                                        const Logic4& rhs, uint32_t slice_width,
                                        std::vector<Logic4>& locals, uint32_t clip_lo = 0u,
                                        uint32_t clip_hi = std::numeric_limits<uint32_t>::max(),
                                        int64_t slice_base = 0);
  void ApplyXPropUnknownArrayWrite(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::ArrayLval& target, const Logic4& rhs,
                                   std::optional<int64_t> slice_lsb, uint32_t slice_width,
                                   const std::optional<Logic4>& unknown_slice_idx,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   bool non_blocking, ProcessId driver, uint32_t clip_lo = 0u,
                                   uint32_t clip_hi = std::numeric_limits<uint32_t>::max(),
                                   int64_t slice_base = 0);
  void EvalXPropSpeculativeStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                const ir::IrStmt* stmt, std::vector<Logic4>& locals, uint64_t now,
                                uint64_t& loop_iters);
  void MergeXPropOverlaysAndCommit(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                   XPropMode mode, const std::vector<XPropOverlay>& arm_ovs,
                                   const std::vector<std::vector<Logic4>>& arm_locals,
                                   std::vector<Logic4>& target_locals, uint64_t now);

  // GLS Timing, UDP, SDF & Waiver Engine (`kernel_gls_timing*.cpp`)
  std::unique_ptr<GlsTimingEngine> gls_timing;
  bool in_gls_commit_ = false;
  void InitGlsTiming(const ir::SimDesign& design);
  void ApplyGlsHookFlags();
  [[nodiscard]] bool IsProcTouchedByGls(const ir::SimDesign& design, const ir::SimProcess& proc,
                                        const ir::EventWaitIrStmt& ew,
                                        const std::vector<uint8_t>& gls_hooked) const noexcept;
  void DemoteGlsTouchedBatchFfs(const ir::SimDesign& design,
                                const std::vector<uint8_t>& gls_hooked);
  GlsTimingEngine& EnsureGlsTimingEngine(const ir::SimDesign& design);
  [[nodiscard]] bool InterceptGlsWrite(const ir::SimDesign& design, StateBuffer& state,
                                       SignalId sig, const Logic4& new_val, ProcessId driver);
  [[nodiscard]] Result<bool> CommitOrInterceptGls(const ir::SimDesign& design, StateBuffer& state,
                                                  SignalId sig, const Logic4& val, Logic4& prev,
                                                  Logic4& cur, ProcessId driver) {
    if (gls_timing != nullptr && !in_gls_commit_ && gls_timing->IsTimedSignal(sig) &&
        InterceptGlsWrite(design, state, sig, val, driver)) {
      return false;
    }
    return state.DepositWithChange(sig, val, prev, cur);
  }
  void NotifyGlsSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                              ProcessId driver);
  void FlushGlsEventsAtTime(const ir::SimDesign& design, StateBuffer& state, uint64_t now);
  void ExecSdfAnnotate(const ir::SimDesign& design, StateBuffer& state,
                       const ir::TimeSysTaskIrStmt& stmt, const std::vector<Logic4>& locals,
                       uint64_t now);

  // Gate/Switch/Strength/Trireg/Alias Engine (`kernel_gate_switch*.cpp`)
  std::unique_ptr<GateSwitchEngine> gate_switch;
  bool in_gate_switch_commit_ = false;
  std::vector<uint8_t> net_needs_gate_switch_;
  std::unordered_map<uint64_t, size_t> array_bridge_by_elem_;
  std::unordered_map<uint32_t, size_t> array_bridge_by_proxy_sig_;
  std::vector<Logic4> array_bridge_local_drive_;
  bool in_array_bridge_commit_ = false;
  [[nodiscard]] static constexpr uint64_t MakeArrayBridgeKey(ArrayId arr,
                                                             uint32_t linear_idx) noexcept {
    return (static_cast<uint64_t>(arr.raw) << 32u) | static_cast<uint64_t>(linear_idx);
  }
  void InitGateSwitch(const ir::SimDesign& design);
  void ApplyGateSwitchHookFlags();
  GateSwitchEngine& EnsureGateSwitchEngine(const ir::SimDesign& design);
  void InitGateSwitchAtZero(StateBuffer& state);
  void OnGateSwitchNetDriverWrite(StateBuffer& state, NetId net_id, DriverId drv_id,
                                  const Logic4& slice_val, ProcessId driver, uint64_t now);
  [[nodiscard]] bool InterceptGateSwitchDirectWrite(StateBuffer& state, SignalId sig,
                                                    const Logic4& new_val, ProcessId driver,
                                                    uint64_t now);
  void NotifyGateSwitchSignalChanged(StateBuffer& state, SignalId sig, uint64_t now);
  void FlushGateSwitchEventsAtTime(StateBuffer& state, uint64_t now);

  // Profiler, dump control, and transaction streams (`kernel_profiler_debug.cpp`,
  // `kernel_dump_tr.cpp`)
  void InitProfiler(const ir::SimDesign& design, const RunOptions& opts);
  void InitPhaseProfiler(const RunOptions& opts);
  void MaybeEmitPhaseHeartbeat(uint64_t sim_now);
  void InitGcRoots(const ir::SimDesign& design, const RunOptions& opts);
  void RebuildGcHvlProcs(const ir::SimDesign& design);
  void RegisterEventCovTrigger(const ir::SimDesign& design, uint32_t cg_handle, uint32_t cg_id);
  void RebuildEventCovBySignal(const ir::SimDesign& design);
  void InitSvaClockAndStaticEdgeMaps(const ir::SimDesign& design);
  void RebuildSignalHookFlags(const ir::SimDesign& design);
  void SyncRuntimeIndicesAfterRestore(const ir::SimDesign& design, StateBuffer& state);
  void RecordProcessProfile(ProcessId pid, uint64_t elapsed_ns) noexcept;
  void RecordConstraintProfile(std::string_view class_name, bool sat, uint64_t elapsed_ns);
  void RecordClassAlloc(ClassId cid) noexcept;
  void FlushProfilerOutputIfConfigured() const;
  void ExecDumpControlStmt(const ir::SimDesign& design, const StateBuffer& state,
                           const ir::DumpControlIrStmt& stmt, const std::vector<Logic4>& locals,
                           uint64_t now);
  EvalVal EvalTrBeginSysFunc(const ir::SimDesign& design, const StateBuffer& state,
                             const ir::SysFuncIrExpr& node, const std::vector<Logic4>& locals,
                             uint64_t now, uint32_t rec_depth);
  uint64_t BeginTransactionImpl(uint64_t now, std::string stream, std::string label,
                                uint64_t parent_id,
                                std::vector<std::pair<std::string, std::string>> attrs);
  void EndTransactionImpl(uint64_t now, uint64_t tr_id, std::string status);
};

struct Kernel::Impl::ScopedRefContext {
  Impl& impl;
  const std::vector<std::optional<RefBinding>>* saved_refs;
  const std::vector<ir::LocalSlotMeta>* saved_metas;
  const std::vector<Logic4>* saved_base;
  std::vector<Logic4>* saved_caller_locals;
  std::vector<uint32_t>* saved_shared;
  ObjectId saved_this;
  bool base_is_proc = false;
  bool caller_is_proc = false;
  bool shared_is_proc = false;

  ScopedRefContext(Impl& k, const std::vector<std::optional<RefBinding>>* next_refs,
                   const std::vector<ir::LocalSlotMeta>* next_metas, std::vector<Logic4>* next_locs,
                   std::vector<uint32_t>* next_shared, ObjectId next_this) noexcept
      : impl(k),
        saved_refs(k.active_ref_bindings_),
        saved_metas(k.current_local_metas_),
        saved_base(k.current_locals_base_),
        saved_caller_locals(k.caller_locals_for_calls_),
        saved_shared(k.current_shared_cells_),
        saved_this(k.current_this_) {
    if (k.current_proc_.IsValid() && k.current_proc_.Index() < k.procs.size()) {
      const ProcRuntime& pr = k.procs[k.current_proc_.Index()];
      base_is_proc = (saved_base == &pr.locals);
      caller_is_proc = (saved_caller_locals == &pr.locals);
      shared_is_proc = (saved_shared == &pr.shared_local_cells);
    }
    impl.active_ref_bindings_ = next_refs;
    impl.current_local_metas_ = next_metas;
    impl.current_locals_base_ = next_locs;
    impl.caller_locals_for_calls_ = next_locs;
    impl.current_shared_cells_ = next_shared;
    impl.current_this_ = next_this;
  }

  ~ScopedRefContext() noexcept {
    const bool pv = impl.current_proc_.IsValid() && impl.current_proc_.Index() < impl.procs.size();
    impl.current_this_ = saved_this;
    impl.current_shared_cells_ = (shared_is_proc && pv)
                                     ? &impl.procs[impl.current_proc_.Index()].shared_local_cells
                                     : saved_shared;
    impl.caller_locals_for_calls_ = (caller_is_proc && pv)
                                        ? &impl.procs[impl.current_proc_.Index()].locals
                                        : saved_caller_locals;
    impl.current_locals_base_ =
        (base_is_proc && pv) ? &impl.procs[impl.current_proc_.Index()].locals : saved_base;
    impl.current_local_metas_ = saved_metas;
    impl.active_ref_bindings_ = saved_refs;
  }

  ScopedRefContext(const ScopedRefContext&) = delete;
  ScopedRefContext& operator=(const ScopedRefContext&) = delete;
};

namespace detail {

using UniqueWriteVec = std::vector<std::pair<uint32_t, uint8_t>>;

struct UniqueWriterScan {
  size_t nsigs = 0u;
  bool disable_ff_global = false;

  static void AddSat(uint8_t& dst, uint8_t inc) noexcept {
    dst = static_cast<uint8_t>(std::min<uint32_t>(uint32_t{dst} + uint32_t{inc}, 2u));
  }
  static void PutAdd(UniqueWriteVec& out, uint32_t key, uint8_t inc) {
    for (auto& [ek, ev] : out) {
      if (ek == key) {
        AddSat(ev, inc);
        return;
      }
    }
    out.emplace_back(key, std::min<uint8_t>(inc, 2u));
  }
  static void PutMax(UniqueWriteVec& out, uint32_t key, uint8_t val) {
    for (auto& [ek, ev] : out) {
      if (ek == key) {
        ev = std::max(ev, val);
        return;
      }
    }
    out.emplace_back(key, val);
  }
  void WalkSig(SignalId sig, std::span<const SignalId> sm, UniqueWriteVec& out, uint8_t w) const {
    if (const SignalId rs = ir::ResolveTemplateSignal(sig, sm);
        rs.IsValid() && rs.Index() < nsigs) {
      PutAdd(out, rs.raw, w);
    }
  }
  void WalkLval(const ir::IrLvalue& lv, std::span<const SignalId> sm, UniqueWriteVec& out,
                uint8_t w);
  void WalkExpr(const ir::IrExpr* ex, std::span<const SignalId> sm, UniqueWriteVec& out);

  template <typename = void>
  void WalkSvaSeq(const ir::SvaSeqNode* sn, UniqueWriteVec& out) {
    if (sn == nullptr) {
      return;
    }
    for (const auto& mi : sn->match_items) {
      WalkExpr(mi.rhs.get(), {}, out);
      WalkStmt(mi.call_stmt.get(), {}, out, true);
    }
    WalkSvaSeq(sn->lhs.get(), out);
    WalkSvaSeq(sn->rhs.get(), out);
  }

  template <typename = void>
  void WalkSvaProp(const ir::SvaPropNode* pn, UniqueWriteVec& out) {
    if (pn == nullptr) {
      return;
    }
    WalkSvaSeq(pn->seq.get(), out);
    WalkSvaProp(pn->lhs.get(), out);
    WalkSvaProp(pn->rhs.get(), out);
  }

  template <typename = void>
  void WalkProcess(const ir::SimDesign& design, const ir::SimProcess& proc, UniqueWriteVec& out) {
    const auto sm = design.ProcessSigTable(proc);
    WalkStmt(design.ProcessBody(proc), sm, out, false);
    WalkExpr(design.ProcessContRhs(proc), sm, out);
    for (const ir::Sensitivity& ev : proc.sensitivity) {
      WalkExpr(ev.iff_expr.get(), sm, out);
    }
    if (proc.cont_net_target.has_value() && proc.cont_net_target->net.Index() < design.nets.size()) {
      WalkSig(design.nets[proc.cont_net_target->net.Index()].signal, sm, out, 2u);
    }
    if (proc.gate_spec.has_value()) {
      WalkExpr(proc.gate_spec->data_expr.get(), sm, out);
      WalkExpr(proc.gate_spec->ctrl_expr.get(), sm, out);
      for (const ir::IrExprPtr& ex : proc.gate_spec->extra_inputs) {
        WalkExpr(ex.get(), sm, out);
      }
      if (proc.gate_spec->direct_target.has_value()) {
        WalkLval(*proc.gate_spec->direct_target, sm, out, 1u);
      }
    }
  }

  template <typename = void>
  void WalkStmt(const ir::IrStmt* st, std::span<const SignalId> sm, UniqueWriteVec& out,
                bool loop) {
    if (st == nullptr) {
      return;
    }
    const uint8_t w = loop ? 2u : 1u;
    auto we = [&](const ir::IrExprPtr& e) { WalkExpr(e.get(), sm, out); };
    auto wvec = [&](const std::vector<ir::IrExprPtr>& es) {
      for (const ir::IrExprPtr& e : es) {
        we(e);
      }
    };
    auto wlvs = [&](const std::vector<std::optional<ir::IrLvalue>>& lvs) {
      for (const auto& lv : lvs) {
        if (lv.has_value()) {
          WalkLval(*lv, sm, out, 2u);
        }
      }
    };
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const auto& s : nd.stmts) {
              WalkStmt(s.get(), sm, out, loop);
            }
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            WalkLval(nd.lhs, sm, out, w);
            we(nd.rhs);
            if (nd.intra != nullptr) {
              we(nd.intra->delay);
              we(nd.intra->cycle_delay);
            }
          } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
            WalkSig(nd.signal, sm, out, 2u);
            if (nd.slice) {
              we(nd.slice->lsb_expr);
            }
            we(nd.rhs);
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            we(nd.cond);
            UniqueWriteVec ta;
            UniqueWriteVec tb;
            WalkStmt(nd.then_branch.get(), sm, ta, loop);
            WalkStmt(nd.else_branch.get(), sm, tb, loop);
            for (const auto& [k, v] : tb) {
              PutMax(ta, k, v);
            }
            for (const auto& [k, v] : ta) {
              PutAdd(out, k, v);
            }
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            we(nd.selector);
            UniqueWriteVec mx;
            for (const auto& it : nd.items) {
              wvec(it.patterns);
              UniqueWriteVec br;
              WalkStmt(it.body.get(), sm, br, loop);
              for (const auto& [k, v] : br) {
                PutMax(mx, k, v);
              }
            }
            for (const auto& [k, v] : mx) {
              PutAdd(out, k, v);
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (const auto& s : nd.init) {
              WalkStmt(s.get(), sm, out, true);
            }
            we(nd.cond);
            for (const auto& s : nd.step) {
              WalkStmt(s.get(), sm, out, true);
            }
            WalkStmt(nd.body.get(), sm, out, true);
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            we(nd.cond);
            WalkStmt(nd.body.get(), sm, out, true);
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            we(nd.count);
            WalkStmt(nd.body.get(), sm, out, true);
          } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
            WalkStmt(nd.body.get(), sm, out, true);
          } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
            we(nd.delay);
            WalkStmt(nd.body.get(), sm, out, loop);
          } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
            for (const auto& ev : nd.events) {
              WalkExpr(ev.iff_expr.get(), sm, out);
            }
            for (const auto& dev : nd.dynamic_events) {
              we(dev.target_expr);
              WalkExpr(dev.iff_expr.get(), sm, out);
            }
            WalkStmt(nd.body.get(), sm, out, loop);
          } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
            we(nd.cond);
            WalkStmt(nd.body.get(), sm, out, loop);
          } else if constexpr (std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
            WalkStmt(nd.body.get(), sm, out, loop);
          } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt>) {
            wvec(nd.events);
            WalkStmt(nd.pass_stmt.get(), sm, out, true);
            WalkStmt(nd.fail_stmt.get(), sm, out, true);
          } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
            we(nd.cycles);
            WalkStmt(nd.body.get(), sm, out, loop);
          } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
            for (const auto& b : nd.branches) {
              WalkStmt(b.get(), sm, out, true);
            }
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            wvec(nd.args);
            wlvs(nd.arg_lvals);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
            if (nd != nullptr) {
              we(nd->receiver);
              if (nd->receiver_lval.has_value()) {
                WalkLval(*nd->receiver_lval, sm, out, 2u);
              }
              wvec(nd->args);
              wlvs(nd->arg_lvals);
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
            if (nd != nullptr) {
              WalkLval(nd->dest, sm, out, 2u);
              we(nd->src);
            }
          } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
            we(nd.fd_expr);
            wvec(nd.args);
            wlvs(nd.arg_lvals);
          } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
            we(nd.filename_expr);
            we(nd.start_expr);
            we(nd.finish_expr);
          } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
            if (nd.expr != nullptr) {
              for (const ir::IrLvalue& lv : nd.expr->std_targets) {
                WalkLval(lv, sm, out, 2u);
              }
              we(nd.expr->receiver);
              for (const auto& [nm, ce] : nd.expr->captured_state) {
                (void)nm;
                we(ce);
              }
            }
          } else if constexpr (std::is_same_v<T, ir::HdlXmrOpIrStmt>) {
            disable_ff_global = true;
            we(nd.arg0);
            we(nd.arg1);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
            if (nd != nullptr) {
              we(nd->cond);
              WalkStmt(nd->pass_stmt.get(), sm, out, true);
              WalkStmt(nd->fail_stmt.get(), sm, out, true);
            }
          } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
            WalkStmt(nd.pass_stmt.get(), sm, out, true);
            WalkStmt(nd.fail_stmt.get(), sm, out, true);
          } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
            we(nd.value);
          } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt> ||
                               std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
            wvec(nd.args);
          } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
            we(nd.diag_level);
          } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
            we(nd.control_type);
            we(nd.assertion_type);
            we(nd.directive_type);
            we(nd.levels);
          } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
            we(nd.event_expr);
            we(nd.delay);
          } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
            we(nd.obj_expr);
            we(nd.value_expr);
          } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
            we(nd.path_expr);
          } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
            we(nd.collection_expr);
            we(nd.with_expr);
          } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
            we(nd.path_or_stream_expr);
            we(nd.level_or_limit_or_id_expr);
            we(nd.label_or_status_expr);
          } else if constexpr (std::is_same_v<T, ir::NopStmt> ||
                               std::is_same_v<T, ir::BreakIrStmt> ||
                               std::is_same_v<T, ir::ContinueIrStmt> ||
                               std::is_same_v<T, ir::WaitForkIrStmt> ||
                               std::is_same_v<T, ir::DisableForkIrStmt> ||
                               std::is_same_v<T, ir::DisableBlockIrStmt>) {
          } else {
            static_assert(!std::is_same_v<T, T>, "Unhandled IrStmt in UniqueWriterScan");
          }
        },
        st->node);
  }
};

}  // namespace detail

}  // namespace svpp::sim
