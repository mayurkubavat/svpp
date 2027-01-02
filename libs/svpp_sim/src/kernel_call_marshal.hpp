// =============================================================================
// kernel_call_marshal.hpp — Stack-Buffered Pre-Evaluated Subprogram Marshaling
// =============================================================================

/// @file kernel_call_marshal.hpp
/// @brief Stack/small-buffer pre-evaluated argument marshaling for SystemVerilog
///        methods, constructors, and subprograms without per-argument heap
///        `IrExpr` allocations.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim::detail {

/// Single pre-evaluated argument value passed directly into synchronous
/// subprogram invocation without boxing into heap-allocated `ir::IrExpr` nodes.
struct PreEvaluatedArg {
  Logic4 logic;
  std::string str;
  double real_val = 0.0;
  ir::HvlKind hvl_kind = ir::HvlKind::kNone;
  bool is_string = false;
  bool is_real = false;
  bool is_fresh_temp_container = false;
  bool allow_elide = false;
  bool has_value = false;
};

/// Stack-backed small-buffer container for pre-evaluated call arguments.
/// Stores up to `kInlineCap` arguments inline with zero heap allocations.
class SmallPreEvalArgs {
 public:
  static constexpr size_t kInlineCap = 8u;

  SmallPreEvalArgs() noexcept = default;
  SmallPreEvalArgs(const SmallPreEvalArgs&) = delete;
  SmallPreEvalArgs& operator=(const SmallPreEvalArgs&) = delete;

  SmallPreEvalArgs(SmallPreEvalArgs&& other) noexcept
      : heap_(std::move(other.heap_)),
        inline_size_(other.inline_size_),
        using_heap_(other.using_heap_) {
    if (!using_heap_) {
      for (size_t i = 0u; i < inline_size_; ++i) {
        inline_[i] = std::move(other.inline_[i]);
      }
    }
    other.inline_size_ = 0u;
    other.using_heap_ = false;
  }

  SmallPreEvalArgs& operator=(SmallPreEvalArgs&& other) noexcept {
    if (this == &other) {
      return *this;
    }
    heap_ = std::move(other.heap_);
    inline_size_ = other.inline_size_;
    using_heap_ = other.using_heap_;
    if (!using_heap_) {
      for (size_t i = 0u; i < inline_size_; ++i) {
        inline_[i] = std::move(other.inline_[i]);
      }
    }
    other.inline_size_ = 0u;
    other.using_heap_ = false;
    return *this;
  }

  void Reserve(size_t n) {
    if (n > kInlineCap && heap_.empty()) {
      heap_.reserve(n);
    }
  }

  void PushBack(PreEvaluatedArg arg) {
    if (!using_heap_) {
      if (inline_size_ < kInlineCap) {
        inline_[inline_size_++] = std::move(arg);
        return;
      }
      heap_.reserve(kInlineCap * 2u);
      for (size_t i = 0u; i < inline_size_; ++i) {
        heap_.push_back(std::move(inline_[i]));
      }
      inline_size_ = 0u;
      using_heap_ = true;
    }
    heap_.push_back(std::move(arg));
  }

  [[nodiscard]] bool Empty() const noexcept { return Size() == 0u; }
  [[nodiscard]] size_t Size() const noexcept { return using_heap_ ? heap_.size() : inline_size_; }
  [[nodiscard]] PreEvaluatedArg* Data() noexcept {
    return using_heap_ ? heap_.data() : inline_.data();
  }
  [[nodiscard]] const PreEvaluatedArg* Data() const noexcept {
    return using_heap_ ? heap_.data() : inline_.data();
  }
  [[nodiscard]] std::span<PreEvaluatedArg> Span() noexcept { return {Data(), Size()}; }
  [[nodiscard]] std::span<const PreEvaluatedArg> Span() const noexcept { return {Data(), Size()}; }
  [[nodiscard]] PreEvaluatedArg& operator[](size_t i) noexcept { return Data()[i]; }
  [[nodiscard]] const PreEvaluatedArg& operator[](size_t i) const noexcept { return Data()[i]; }

 private:
  std::array<PreEvaluatedArg, kInlineCap> inline_{};
  std::vector<PreEvaluatedArg> heap_;
  size_t inline_size_ = 0u;
  bool using_heap_ = false;
};

/// Handoff entry connecting `BuildEvaluatedMethodCall` to the immediately
/// following `EvalPureOrMutatingFunc(..., args_pre_marshaled=true)` call
/// without heap-allocating per-argument `ir::IrExpr` wrappers.
struct PendingMarshaledCall {
  uint32_t subprogram_id = 0u;
  SmallPreEvalArgs args;
};

/// Packs ASCII string bytes big-endian into a packed `Logic4` (IEEE 1800-2023 §5.9).
[[nodiscard]] inline Logic4 PackStringBytesToLogic4(std::string_view sv) {
  const size_t n = sv.size();
  if (n == 0u) {
    return Logic4::Zero(8u, false);
  }
  const auto width = static_cast<uint32_t>(n * 8u);
  if (n <= 8u) {
    uint64_t packed = 0u;
    for (const char ch : sv) {
      packed = (packed << 8u) | static_cast<uint8_t>(ch);
    }
    return Logic4::FromU64(width, packed, false);
  }
  std::vector<uint32_t> words(WordCount(width));
  for (size_t i = 0u; i < n; ++i) {
    const auto byte = static_cast<uint8_t>(sv[n - 1u - i]);
    words[i / 4u] |= static_cast<uint32_t>(byte) << (8u * (i % 4u));
  }
  return Logic4::FromPlanes(width, false, std::move(words),
                            std::vector<uint32_t>(WordCount(width)));
}

[[nodiscard]] inline double PreEvalArgAsDouble(const PreEvaluatedArg& pa) {
  if (pa.is_real) {
    return pa.real_val;
  }
  if (pa.is_string) {
    const Logic4 packed = PackStringBytesToLogic4(pa.str);
    return static_cast<double>(packed.ToU64().value_or(0));
  }
  if (pa.logic.IsSigned()) {
    return static_cast<double>(
        static_cast<int64_t>(pa.logic.Resize(64u, true).ToU64().value_or(0)));
  }
  return static_cast<double>(pa.logic.ToU64().value_or(0));
}

/// Evaluates and marshals subprogram/method arguments into stack-backed
/// `SmallPreEvalArgs` without allocating per-argument `ir::IrExpr` nodes.
template <typename ImplT>
void MarshalSubprogramArgsToPreEval(
    ImplT& self, const ir::SimDesign& design, const StateBuffer& state, uint32_t target_sub_id,
    ObjectId target_this, const std::vector<ir::IrExprPtr>& args, uint64_t default_arg_mask,
    const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
    const std::vector<std::optional<ir::IrLvalue>>* arg_lvals, SmallPreEvalArgs& out) {
  if (target_sub_id >= design.subprograms.size()) {
    return;
  }
  const ir::SimSubprogram& sub = design.subprograms[target_sub_id];
  const bool has_non_input = std::ranges::any_of(
      sub.args, [](const ir::SubprogramArgMeta& m) { return m.dir != ir::ArgDir::kInput; });
  out.Reserve(args.size());
  for (size_t i = 0u; i < args.size(); ++i) {
    const ir::IrExprPtr& a = args[i];
    const ir::SubprogramArgMeta* am = (i < sub.args.size()) ? &sub.args[i] : nullptr;
    const ir::LocalSlotMeta* lm = (am != nullptr && am->local_slot < sub.locals.size())
                                      ? &sub.locals[am->local_slot]
                                      : nullptr;
    if (a == nullptr) {
      out.PushBack(PreEvaluatedArg{
          .logic = Logic4::Zero(32u, true),
          .hvl_kind = ir::HvlKind::kNone,
          .has_value = (am == nullptr || am->dir != ir::ArgDir::kOutput),
      });
      continue;
    }
    if (am != nullptr && !ImplT::NeedsArgumentValue(am->dir, *a)) {
      out.PushBack(PreEvaluatedArg{
          .logic = Logic4::Zero(am->width, am->is_signed),
          .hvl_kind = ir::HvlKind::kNone,
          .has_value = false,
      });
      continue;
    }
    const bool is_def = (i < 64u) && ((default_arg_mask & (uint64_t{1} << i)) != 0u);
    const ObjectId saved_this = self.current_this_;
    if (is_def && target_this.IsValid()) {
      self.current_this_ = target_this;
    }
    const bool is_non_ref_seq =
        (am != nullptr && am->dir != ir::ArgDir::kRef && lm != nullptr &&
         (lm->hvl_kind == ir::HvlKind::kQueue || lm->hvl_kind == ir::HvlKind::kDynArray));
    if (is_non_ref_seq) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&a->node); ar != nullptr) {
        const ArrayId ra = self.ResolveActiveArray(ar->array);
        if (ra.IsValid() && ra.Index() < design.arrays.size() &&
            ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
          Logic4 h = self.MarshalFixedArrayToContainer(design, state, *ar, *lm, locals, now,
                                                       rec_depth + 1u);
          self.current_this_ = saved_this;
          out.PushBack(PreEvaluatedArg{
              .logic = std::move(h),
              .hvl_kind = lm->hvl_kind,
              .has_value = true,
          });
          if (self.ShouldHaltExecution()) {
            break;
          }
          continue;
        }
      }
    }
    const std::optional<uint32_t> ctx_w =
        (am != nullptr)
            ? std::optional<uint32_t>(
                  (lm != nullptr && lm->hvl_kind != ir::HvlKind::kNone) ? 64u : am->width)
            : std::nullopt;
    auto av = self.EvalExpr(design, state, *a, locals, now, rec_depth + 1u, ctx_w);
    const ir::HvlKind arg_hk = self.ResolveReceiverHvlKind(design, av, *a);
    self.current_this_ = saved_this;
    if (self.ShouldHaltExecution()) {
      break;
    }
    if (av.is_string) {
      out.PushBack(PreEvaluatedArg{
          .logic = std::move(av.logic),
          .str = std::move(av.str),
          .hvl_kind = ir::HvlKind::kString,
          .is_string = true,
          .has_value = true,
      });
    } else if (am != nullptr && am->dir != ir::ArgDir::kRef && lm != nullptr &&
               (lm->hvl_kind == ir::HvlKind::kAssocArray || lm->hvl_kind == ir::HvlKind::kQueue ||
                lm->hvl_kind == ir::HvlKind::kDynArray)) {
      const bool allow_elide =
          !ImplT::CanLaterArgsOrOutTargetsMutate(args, arg_lvals, i, has_non_input);
      Logic4 converted = self.CloneInputArgIfNeeded(target_sub_id, i, *lm, arg_hk, av.logic,
                                                    av.is_fresh_temp_container, allow_elide);
      out.PushBack(PreEvaluatedArg{
          .logic = std::move(converted),
          .hvl_kind = lm->hvl_kind,
          .has_value = true,
      });
      if (self.ShouldHaltExecution()) {
        break;
      }
    } else {
      out.PushBack(PreEvaluatedArg{
          .logic = std::move(av.logic),
          .real_val = av.real_val,
          .hvl_kind = arg_hk,
          .is_real = av.is_real,
          .has_value = true,
      });
    }
  }
}

/// Initializes callee local slots and populates them directly from pre-evaluated
/// arguments without re-evaluating IR expressions.
template <typename ImplT>
void BindPreEvaluatedCallArgs(ImplT& self, const ir::SimSubprogram& sub, uint32_t sub_id,
                              std::span<PreEvaluatedArg> pre_args, std::vector<Logic4>& flocs,
                              bool args_pre_marshaled) {
  const size_t n_locals = sub.locals.size();
  const size_t n_args = std::min(sub.args.size(), pre_args.size());
  uint64_t skip_mask = 0u;
  std::vector<uint8_t> skip_wide;
  if (n_locals > 64u) {
    skip_wide.assign(n_locals, 0u);
  }
  for (size_t i = 0u; i < n_args; ++i) {
    if (pre_args[i].has_value) {
      const uint32_t slot = sub.args[i].local_slot;
      if (slot < 64u && slot < n_locals) {
        skip_mask |= (uint64_t{1} << slot);
      } else if (slot < skip_wide.size()) {
        skip_wide[slot] = 1u;
      }
    }
  }
  self.InitCalleeLocalsMask(sub, flocs, skip_mask, skip_wide);
  for (size_t i = 0u; i < n_args; ++i) {
    PreEvaluatedArg& pa = pre_args[i];
    if (!pa.has_value) {
      continue;
    }
    const ir::SubprogramArgMeta& am = sub.args[i];
    const uint32_t slot = am.local_slot;
    if (slot >= flocs.size()) {
      continue;
    }
    const ir::HvlKind shk =
        (slot < sub.locals.size()) ? sub.locals[slot].hvl_kind : ir::HvlKind::kNone;
    if (shk == ir::HvlKind::kString) {
      flocs[slot] = Logic4::FromU64(64u, self.InternLocalString(pa.str), false);
    } else if (am.dir != ir::ArgDir::kRef &&
               (shk == ir::HvlKind::kAssocArray || shk == ir::HvlKind::kQueue ||
                shk == ir::HvlKind::kDynArray)) {
      flocs[slot] = args_pre_marshaled
                        ? std::move(pa.logic)
                        : self.CloneInputArgIfNeeded(sub_id, i, sub.locals[slot], pa.hvl_kind,
                                                     pa.logic, pa.is_fresh_temp_container,
                                                     pa.allow_elide);
    } else if (am.is_real) {
      const double dv = PreEvalArgAsDouble(pa);
      flocs[slot] = Logic4::FromU64(64u, std::bit_cast<uint64_t>(dv), false);
    } else if (pa.is_string) {
      flocs[slot] = PackStringBytesToLogic4(pa.str).ResizeForAssign(am.width, am.is_signed);
    } else {
      flocs[slot] = std::move(pa.logic).ResizeForAssign(am.width, am.is_signed);
    }
  }
}

/// Evaluates and binds IR argument expressions into callee local slots.
template <typename ImplT>
[[nodiscard]] bool BindIrCallArgs(ImplT& self, const ir::SimDesign& design,
                                  const StateBuffer& state, const ir::SimSubprogram& sub,
                                  uint32_t sub_id, const std::vector<ir::IrExprPtr>& args,
                                  const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                                  const std::vector<Logic4>& caller_locals,
                                  std::vector<Logic4>& flocs, uint64_t now, uint32_t rec_depth,
                                  std::span<const ir::HvlKind> override_arg_hvl_kinds,
                                  bool args_pre_marshaled) {
  self.InitCalleeLocals(sub, flocs, args);
  for (size_t i = 0u; i < sub.args.size() && i < args.size(); ++i) {
    const ir::SubprogramArgMeta& am = sub.args[i];
    if (!ImplT::NeedsArgumentValue(am.dir, *args[i])) {
      continue;
    }
    const uint32_t slot = am.local_slot;
    const bool valid_slot = (slot < sub.locals.size() && slot < flocs.size());
    const ir::HvlKind shk = valid_slot ? sub.locals[slot].hvl_kind : ir::HvlKind::kNone;
    if (valid_slot && am.dir != ir::ArgDir::kRef &&
        (shk == ir::HvlKind::kQueue || shk == ir::HvlKind::kDynArray)) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&args[i]->node); ar != nullptr) {
        const ArrayId ra = self.ResolveActiveArray(ar->array);
        if (ra.IsValid() && ra.Index() < design.arrays.size() &&
            ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
          flocs[slot] = self.MarshalFixedArrayToContainer(design, state, *ar, sub.locals[slot],
                                                          caller_locals, now, rec_depth + 1u);
          if (self.ShouldHaltExecution()) {
            return false;
          }
          continue;
        }
      }
    }
    const uint32_t arg_ctx_w = (shk != ir::HvlKind::kNone) ? 64u : am.width;
    auto av =
        self.EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1u, arg_ctx_w);
    if (self.ShouldHaltExecution()) {
      return false;
    }
    if (slot >= flocs.size()) {
      continue;
    }
    if (shk == ir::HvlKind::kString) {
      flocs[slot] = Logic4::FromU64(64u, self.InternLocalString(av.str), false);
    } else if (am.dir != ir::ArgDir::kRef &&
               (shk == ir::HvlKind::kAssocArray || shk == ir::HvlKind::kQueue ||
                shk == ir::HvlKind::kDynArray)) {
      const ir::HvlKind src_hk =
          (i < override_arg_hvl_kinds.size() && override_arg_hvl_kinds[i] != ir::HvlKind::kNone)
              ? override_arg_hvl_kinds[i]
              : self.ResolveReceiverHvlKind(design, av, *args[i]);
      const bool allow_elide = !ImplT::CanLaterArgsOrOutTargetsMutate(args, &arg_lvals, i);
      flocs[slot] = args_pre_marshaled
                        ? std::move(av.logic)
                        : self.CloneInputArgIfNeeded(sub_id, i, sub.locals[slot], src_hk, av.logic,
                                                     av.is_fresh_temp_container, allow_elide);
    } else if (am.is_real) {
      flocs[slot] =
          Logic4::FromU64(64u, std::bit_cast<uint64_t>(ImplT::EvalValAsDouble(av)), false);
    } else {
      flocs[slot] = std::move(av.logic).ResizeForAssign(am.width, am.is_signed);
    }
  }
  return true;
}

/// Rare fallback converting pre-evaluated arguments into `ir::IrExpr` nodes
/// strictly for DPI-C import calls invoked through `BuildEvaluatedMethodCall`.
inline void MaterializeDpiIrArgs(const std::vector<ir::IrExprPtr>& raw_args,
                                 SmallPreEvalArgs& pre_args, ir::FuncCallIrExpr& call) {
  call.args.reserve(pre_args.Size());
  for (size_t i = 0u; i < pre_args.Size(); ++i) {
    PreEvaluatedArg& pa = pre_args[i];
    const SourceLoc loc =
        (i < raw_args.size() && raw_args[i] != nullptr) ? raw_args[i]->loc : SourceLoc::Unknown();
    if (pa.is_string) {
      call.args.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(pa.str)}, .loc = loc}));
    } else {
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = std::move(pa.logic), .is_real = pa.is_real},
          .loc = loc,
      }));
    }
  }
}

}  // namespace svpp::sim::detail
