// =============================================================================
// kernel_expr_slice.cpp — Direct Planar Slice Reads & Zero-Alloc Index Eval
// =============================================================================

/// @file kernel_expr_slice.cpp
/// @brief Implements zero-allocation `EvalKnownI64` / `EvalPureKnownI64` index
///        evaluators and direct planar `SliceIrExpr` evaluation (including
///        nested slice chains up to depth 16) for both scalar `Kernel::Impl`
///        and thread-local `PureEvalCtx`.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <utility>
#include <variant>

#include "kernel_parallel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr size_t kMaxSliceChainDepth = 16u;
constexpr uint32_t kMaxKnownBinDepth = 16u;

[[nodiscard]] constexpr uint64_t MaskBits64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? uint64_t{0} : ((uint64_t{1} << w) - 1u));
}

[[nodiscard]] constexpr uint64_t ResizeKnownBits64(uint64_t bits, uint32_t src_w, bool src_signed,
                                                   uint32_t dst_w, bool dst_signed) noexcept {
  const uint64_t src_mask = MaskBits64(src_w);
  uint64_t v = bits & src_mask;
  if (dst_w > src_w && src_signed && dst_signed && src_w > 0u && src_w < 64u) {
    const uint64_t sign_bit = uint64_t{1} << (src_w - 1u);
    if ((v & sign_bit) != 0u) {
      v |= ~src_mask;
    }
  }
  return v & MaskBits64(dst_w);
}

[[nodiscard]] constexpr int64_t KnownBitsToI64(uint64_t bits, uint32_t w, bool is_signed) noexcept {
  return static_cast<int64_t>(ResizeKnownBits64(bits, w, is_signed, 64u, is_signed));
}

struct FastKnownResult {
  enum class Status : uint8_t { kKnown, kUnknownXZ, kUnsupported };
  Status status = Status::kUnsupported;
  uint64_t bits = 0u;
  uint32_t width = 0u;
  bool is_signed = false;
};

[[nodiscard]] constexpr bool IsSupportedFastBinOp(ir::IrBinaryOp op) noexcept {
  switch (op) {
    case ir::IrBinaryOp::kAdd:
    case ir::IrBinaryOp::kSub:
    case ir::IrBinaryOp::kMul:
    case ir::IrBinaryOp::kBitAnd:
    case ir::IrBinaryOp::kBitOr:
    case ir::IrBinaryOp::kBitXor:
    case ir::IrBinaryOp::kShl:
    case ir::IrBinaryOp::kShr:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] constexpr uint64_t EvalKnownBin64(ir::IrBinaryOp op, uint64_t lv, uint64_t rv,
                                                uint32_t eff_w) noexcept {
  const uint64_t mask = MaskBits64(eff_w);
  switch (op) {
    case ir::IrBinaryOp::kAdd:
      return (lv + rv) & mask;
    case ir::IrBinaryOp::kSub:
      return (lv - rv) & mask;
    case ir::IrBinaryOp::kMul:
      return (lv * rv) & mask;
    case ir::IrBinaryOp::kBitAnd:
      return (lv & rv) & mask;
    case ir::IrBinaryOp::kBitOr:
      return (lv | rv) & mask;
    case ir::IrBinaryOp::kBitXor:
      return (lv ^ rv) & mask;
    default:
      return 0u;
  }
}

[[nodiscard]] FastKnownResult EvalFastLogic4Leaf(const Logic4& v) noexcept {
  if (v.Width() > 64u) {
    return {};
  }
  if (!v.IsKnown()) {
    return {.status = FastKnownResult::Status::kUnknownXZ};
  }
  return {.status = FastKnownResult::Status::kKnown,
          .bits = v.ToU64().value_or(0u),
          .width = v.Width(),
          .is_signed = v.IsSigned()};
}

[[nodiscard]] FastKnownResult TryEvalPureKnownFast(const PureEvalCtx& ctx, const ir::IrExpr& expr,
                                                   std::optional<uint32_t> ctx_w,
                                                   std::optional<bool> ctx_sg,
                                                   uint32_t depth) noexcept {
  if (const auto* ce = std::get_if<ir::ConstExpr>(&expr.node); ce != nullptr) {
    if (ce->is_unsized_fill || ce->is_real) {
      return {};
    }
    return EvalFastLogic4Leaf(ce->value);
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node); sr != nullptr) {
    const SignalId rs = ir::ResolveTemplateSignal(sr->signal, ctx.sig_map);
    if (!rs.IsValid() || rs.Index() >= ctx.design.signals.size() ||
        rs.Index() >= ctx.state.SignalCount()) {
      return {};
    }
    if (!ctx.sig_overlay.empty()) {
      if (const Logic4* ov = ctx.FindOverlay(rs); ov != nullptr) {
        return EvalFastLogic4Leaf(*ov);
      }
    }
    const ir::SimSignal& meta = ctx.design.signals[rs.Index()];
    if (meta.width == 0u || meta.width > 64u) {
      return {};
    }
    const auto wp = ctx.state.ReadEffectiveU64Unchecked(rs);
    const uint64_t mask = MaskBits64(meta.width);
    if ((wp.xz & mask) != 0u) {
      return {.status = FastKnownResult::Status::kUnknownXZ};
    }
    return {.status = FastKnownResult::Status::kKnown,
            .bits = wp.val & mask,
            .width = meta.width,
            .is_signed = meta.is_signed};
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr.node); lr != nullptr) {
    if (ctx.locals == nullptr || lr->slot >= ctx.locals->size()) {
      return {.status = FastKnownResult::Status::kUnknownXZ};
    }
    return EvalFastLogic4Leaf((*ctx.locals)[lr->slot]);
  }
  if (const auto* bin = std::get_if<ir::BinaryIrExpr>(&expr.node);
      bin != nullptr && depth < kMaxKnownBinDepth && bin->lhs != nullptr && bin->rhs != nullptr &&
      IsSupportedFastBinOp(bin->op)) {
    if (bin->op == ir::IrBinaryOp::kShl || bin->op == ir::IrBinaryOp::kShr) {
      const PureTypeInfo li = InferPureTypeInfo(ctx, *bin->lhs);
      const uint32_t w = std::max(ctx_w.value_or(0u), li.width);
      if (w == 0u || w > 64u) {
        return {};
      }
      const bool sg = ctx_sg.value_or(li.is_signed);
      const FastKnownResult lr = TryEvalPureKnownFast(ctx, *bin->lhs, w, sg, depth + 1u);
      if (lr.status != FastKnownResult::Status::kKnown) {
        return {};
      }
      const FastKnownResult rr =
          TryEvalPureKnownFast(ctx, *bin->rhs, std::nullopt, std::nullopt, depth + 1u);
      if (rr.status != FastKnownResult::Status::kKnown) {
        return {};
      }
      const uint32_t eff_w = std::max(w, lr.width);
      if (eff_w > 64u) {
        return {};
      }
      const uint64_t lv = ResizeKnownBits64(lr.bits, lr.width, lr.is_signed, eff_w, sg);
      const uint64_t sh = rr.bits & MaskBits64(rr.width);
      uint64_t res = 0u;
      if (sh < static_cast<uint64_t>(eff_w)) {
        res = (bin->op == ir::IrBinaryOp::kShl) ? ((lv << sh) & MaskBits64(eff_w)) : (lv >> sh);
      }
      return {.status = FastKnownResult::Status::kKnown,
              .bits = res,
              .width = eff_w,
              .is_signed = sg};
    }
    const PureTypeInfo li = InferPureTypeInfo(ctx, *bin->lhs);
    const PureTypeInfo ri = InferPureTypeInfo(ctx, *bin->rhs);
    const uint32_t w = std::max({ctx_w.value_or(0u), li.width, ri.width});
    if (w == 0u || w > 64u) {
      return {};
    }
    const bool sg = ctx_sg.value_or(li.is_signed && ri.is_signed);
    const FastKnownResult lr = TryEvalPureKnownFast(ctx, *bin->lhs, w, sg, depth + 1u);
    if (lr.status != FastKnownResult::Status::kKnown) {
      return {};
    }
    const FastKnownResult rr = TryEvalPureKnownFast(ctx, *bin->rhs, w, sg, depth + 1u);
    if (rr.status != FastKnownResult::Status::kKnown) {
      return {};
    }
    const uint32_t eff_w = std::max({w, lr.width, rr.width});
    if (eff_w > 64u) {
      return {};
    }
    const uint64_t lv = ResizeKnownBits64(lr.bits, lr.width, lr.is_signed, eff_w, sg);
    const uint64_t rv = ResizeKnownBits64(rr.bits, rr.width, rr.is_signed, eff_w, sg);
    return {.status = FastKnownResult::Status::kKnown,
            .bits = EvalKnownBin64(bin->op, lv, rv, eff_w),
            .width = eff_w,
            .is_signed = sg};
  }
  return {};
}

struct SliceChain {
  std::array<const ir::SliceIrExpr*, kMaxSliceChainDepth> slices{};
  size_t count = 0u;
  const ir::IrExpr* root = nullptr;
};

[[nodiscard]] SliceChain CollectSliceChain(const ir::SliceIrExpr& outer) noexcept {
  SliceChain ch;
  ch.slices[0] = &outer;
  ch.count = 1u;
  const ir::IrExpr* cur = outer.base.get();
  while (ch.count < kMaxSliceChainDepth && cur != nullptr) {
    const auto* inner = std::get_if<ir::SliceIrExpr>(&cur->node);
    if (inner == nullptr || inner->tag_check != nullptr || inner->is_real || inner->is_string ||
        inner->hvl_kind != ir::HvlKind::kNone || inner->four_state != outer.four_state ||
        inner->base == nullptr || inner->lsb_expr == nullptr) {
      break;
    }
    ch.slices[ch.count++] = inner;
    cur = inner->base.get();
  }
  ch.root = cur;
  return ch;
}

[[nodiscard]] int64_t ComputeSliceStageOffset(const ir::SliceIrExpr& st,
                                              int64_t raw_idx) noexcept {
  const int64_t adj_idx = AddI64Wrap(raw_idx, static_cast<int64_t>(st.index_offset));
  return st.raw_zero_based ? adj_idx
                           : (st.base_descending
                                  ? SubI64Wrap(adj_idx, static_cast<int64_t>(st.base_lsb))
                                  : SubI64Wrap(static_cast<int64_t>(st.base_lsb), adj_idx));
}

struct AccumulatedSlice {
  int64_t phys_lsb = 0;
  int64_t clip_lo = 0;
  int64_t clip_hi = 0;
};

[[nodiscard]] AccumulatedSlice AccumulateSliceChain(
    const SliceChain& ch, const std::array<int64_t, kMaxSliceChainDepth>& stage_offs,
    uint32_t root_width) noexcept {
  int64_t base = 0;
  int64_t clip_lo = 0;
  int64_t clip_hi = static_cast<int64_t>(root_width);
  int64_t phys_lsb = 0;
  for (size_t idx = ch.count; idx-- > 0u;) {
    const int64_t stage_lo = SaturatingAddI64(base, stage_offs[idx]);
    if (idx > 0u) {
      const int64_t stage_hi =
          SaturatingAddI64(stage_lo, static_cast<int64_t>(ch.slices[idx]->width));
      clip_lo = std::max<int64_t>(clip_lo, stage_lo);
      clip_hi = std::max<int64_t>(0, std::min<int64_t>(clip_hi, stage_hi));
      base = stage_lo;
    } else {
      phys_lsb = stage_lo;
    }
  }
  return {.phys_lsb = phys_lsb, .clip_lo = clip_lo, .clip_hi = clip_hi};
}

[[nodiscard]] Logic4 MakeOobSliceValue(const ir::SliceIrExpr& node) {
  return node.four_state ? Logic4::AllX(node.width, node.result_signed)
                         : Logic4::Zero(node.width, node.result_signed);
}

[[nodiscard]] Logic4 ReadPlanarClippedSignalSlice(const StateBuffer& state, SignalId rs,
                                                  const ir::SliceIrExpr& node,
                                                  const AccumulatedSlice& acc) {
  if (acc.clip_lo >= acc.clip_hi) {
    return MakeOobSliceValue(node);
  }
  if (node.width >= 1u && node.width <= 64u && acc.phys_lsb >= acc.clip_lo &&
      SaturatingAddI64(acc.phys_lsb, static_cast<int64_t>(node.width)) <= acc.clip_hi) {
    const auto [sv, sx] = state.ReadEffectiveSlice64Unchecked(
        rs, static_cast<uint32_t>(acc.phys_lsb), node.width);
    return Logic4::FromWordPair64(node.width, sv, sx, node.result_signed);
  }
  const auto r = state.ReadEffectiveClippedSlice(rs, acc.phys_lsb, node.width, acc.clip_lo,
                                                 acc.clip_hi, node.result_signed, node.four_state);
  return r.has_value() ? *r : MakeOobSliceValue(node);
}

}  // namespace

namespace detail {

std::optional<int64_t> EvalPureKnownI64(PureEvalCtx& ctx, const ir::IrExpr& expr) {
  if (const auto* ce = std::get_if<ir::ConstExpr>(&expr.node);
      ce != nullptr && !ce->is_unsized_fill && !ce->is_real) {
    return Logic4ToKnownI64(ce->value);
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr.node); lr != nullptr) {
    if (ctx.locals == nullptr || lr->slot >= ctx.locals->size()) {
      return std::nullopt;
    }
    return Logic4ToKnownI64((*ctx.locals)[lr->slot]);
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node); sr != nullptr) {
    const SignalId rs = ir::ResolveTemplateSignal(sr->signal, ctx.sig_map);
    if (rs.IsValid() && rs.Index() < ctx.design.signals.size() &&
        rs.Index() < ctx.state.SignalCount()) {
      if (!ctx.sig_overlay.empty()) {
        if (const Logic4* ov = ctx.FindOverlay(rs); ov != nullptr) {
          return Logic4ToKnownI64(*ov);
        }
      }
      const ir::SimSignal& meta = ctx.design.signals[rs.Index()];
      if (meta.width >= 1u && meta.width <= 64u) {
        const auto wp = ctx.state.ReadEffectiveU64Unchecked(rs);
        const uint64_t mask = MaskBits64(meta.width);
        if ((wp.xz & mask) != 0u) {
          return std::nullopt;
        }
        return KnownBitsToI64(wp.val, meta.width, meta.is_signed);
      }
    }
  } else if (std::holds_alternative<ir::BinaryIrExpr>(expr.node)) {
    const FastKnownResult fast = TryEvalPureKnownFast(ctx, expr, std::nullopt, std::nullopt, 0u);
    if (fast.status == FastKnownResult::Status::kKnown) {
      return KnownBitsToI64(fast.bits, fast.width, fast.is_signed);
    }
  }
  return Logic4ToKnownI64(EvalPureExpr(ctx, expr));
}

Logic4 EvalPureSliceExpr(PureEvalCtx& ctx, const ir::SliceIrExpr& node) {
  const SliceChain ch = CollectSliceChain(node);
  if (ch.root != nullptr) {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ch.root->node); sr != nullptr) {
      const SignalId rs = ir::ResolveTemplateSignal(sr->signal, ctx.sig_map);
      if (rs.IsValid() && rs.Index() < ctx.design.signals.size() &&
          rs.Index() < ctx.state.SignalCount()) {
        std::array<int64_t, kMaxSliceChainDepth> stage_offs{};
        for (size_t i = 0u; i < ch.count; ++i) {
          const auto raw_idx = EvalPureKnownI64(ctx, *ch.slices[i]->lsb_expr);
          if (!raw_idx.has_value()) {
            return MakeOobSliceValue(node);
          }
          stage_offs[i] = ComputeSliceStageOffset(*ch.slices[i], *raw_idx);
        }
        const Logic4* ov = ctx.sig_overlay.empty() ? nullptr : ctx.FindOverlay(rs);
        const uint32_t root_w =
            (ov != nullptr) ? ov->Width() : ctx.state.LayoutUnchecked(rs).width;
        const AccumulatedSlice acc = AccumulateSliceChain(ch, stage_offs, root_w);
        if (acc.clip_lo >= acc.clip_hi) {
          return MakeOobSliceValue(node);
        }
        if (ov != nullptr) {
          return ExtractClippedSlice(*ov, acc.phys_lsb, node.width, acc.clip_lo, acc.clip_hi,
                                     node.result_signed, node.four_state);
        }
        return ReadPlanarClippedSignalSlice(ctx.state, rs, node, acc);
      }
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ch.root->node);
               lr != nullptr && ctx.locals != nullptr && lr->slot < ctx.locals->size()) {
      std::array<int64_t, kMaxSliceChainDepth> stage_offs{};
      for (size_t i = 0u; i < ch.count; ++i) {
        const auto raw_idx = EvalPureKnownI64(ctx, *ch.slices[i]->lsb_expr);
        if (!raw_idx.has_value()) {
          return MakeOobSliceValue(node);
        }
        stage_offs[i] = ComputeSliceStageOffset(*ch.slices[i], *raw_idx);
      }
      const Logic4& local_ref = (*ctx.locals)[lr->slot];
      const AccumulatedSlice acc = AccumulateSliceChain(ch, stage_offs, local_ref.Width());
      if (acc.clip_lo >= acc.clip_hi) {
        return MakeOobSliceValue(node);
      }
      return ExtractClippedSlice(local_ref, acc.phys_lsb, node.width, acc.clip_lo, acc.clip_hi,
                                 node.result_signed, node.four_state);
    }
  }

  const auto raw_idx = EvalPureKnownI64(ctx, *node.lsb_expr);
  if (!raw_idx.has_value()) {
    return MakeOobSliceValue(node);
  }
  const int64_t phys_lsb = ComputeSliceStageOffset(node, *raw_idx);
  const Logic4 base = EvalPureExpr(ctx, *node.base);
  return ExtractSlice(base, phys_lsb, node.width, node.result_signed, node.four_state);
}

}  // namespace detail

namespace {

template <typename ImplT>
[[nodiscard]] bool IsDirectNonSpecialLocal(const ImplT& impl, uint32_t slot,
                                           const std::vector<Logic4>& locals) noexcept {
  if (slot >= locals.size()) {
    return false;
  }
  if (impl.active_ref_bindings_ != nullptr && slot < impl.active_ref_bindings_->size() &&
      (*impl.active_ref_bindings_)[slot].has_value()) {
    return false;
  }
  if (impl.current_local_metas_ != nullptr && slot < impl.current_local_metas_->size()) {
    const ir::LocalSlotMeta& lm = (*impl.current_local_metas_)[slot];
    if (lm.hvl_kind == ir::HvlKind::kString || lm.is_real) {
      return false;
    }
  }
  return true;
}

template <typename ImplT>
[[nodiscard]] FastKnownResult TryEvalImplKnownFast(const ImplT& impl,
                                                   const ir::SimDesign& design,
                                                   const StateBuffer& state, const ir::IrExpr& expr,
                                                   const std::vector<Logic4>& locals,
                                                   std::optional<uint32_t> ctx_w,
                                                   std::optional<bool> ctx_sg, uint32_t depth) {
  if (const auto* ce = std::get_if<ir::ConstExpr>(&expr.node); ce != nullptr) {
    if (ce->is_unsized_fill || ce->is_real) {
      return {};
    }
    return EvalFastLogic4Leaf(ce->value);
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node); sr != nullptr) {
    const SignalId rs = impl.ResolveActiveSignal(sr->signal);
    if (!rs.IsValid() || rs.Index() >= design.signals.size() || rs.Index() >= state.SignalCount()) {
      return {};
    }
    const ir::SimSignal& meta = design.signals[rs.Index()];
    if (meta.hvl_kind == ir::HvlKind::kString || meta.is_real || impl.xprop_overlay_ != nullptr ||
        impl.sva_read_overlay_ != nullptr || meta.width == 0u || meta.width > 64u) {
      return {};
    }
    const auto wp = state.ReadEffectiveU64Unchecked(rs);
    const uint64_t mask = MaskBits64(meta.width);
    if ((wp.xz & mask) != 0u) {
      return {.status = FastKnownResult::Status::kUnknownXZ};
    }
    return {.status = FastKnownResult::Status::kKnown,
            .bits = wp.val & mask,
            .width = meta.width,
            .is_signed = meta.is_signed};
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr.node); lr != nullptr) {
    if (!IsDirectNonSpecialLocal(impl, lr->slot, locals)) {
      return {};
    }
    return EvalFastLogic4Leaf(impl.ReadLocalSlot(lr->slot, locals));
  }
  if (const auto* bin = std::get_if<ir::BinaryIrExpr>(&expr.node);
      bin != nullptr && depth < kMaxKnownBinDepth && bin->lhs != nullptr && bin->rhs != nullptr &&
      IsSupportedFastBinOp(bin->op) && !ImplT::ExprHasDynamicTypedLeaf(expr)) {
    if (bin->op == ir::IrBinaryOp::kShl || bin->op == ir::IrBinaryOp::kShr) {
      const auto li = impl.InferExprTypeInfo(design, *bin->lhs, locals);
      const uint32_t w = std::max(ctx_w.value_or(0u), li.width);
      if (w == 0u || w > 64u) {
        return {};
      }
      const bool sg = ctx_sg.value_or(li.is_signed);
      const FastKnownResult lr =
          TryEvalImplKnownFast(impl, design, state, *bin->lhs, locals, w, sg, depth + 1u);
      if (lr.status != FastKnownResult::Status::kKnown) {
        return {};
      }
      const FastKnownResult rr = TryEvalImplKnownFast(impl, design, state, *bin->rhs, locals,
                                                      std::nullopt, std::nullopt, depth + 1u);
      if (rr.status != FastKnownResult::Status::kKnown) {
        return {};
      }
      const uint32_t eff_w = std::max(w, lr.width);
      if (eff_w > 64u) {
        return {};
      }
      const uint64_t lv = ResizeKnownBits64(lr.bits, lr.width, lr.is_signed, eff_w, sg);
      const uint64_t sh = rr.bits & MaskBits64(rr.width);
      uint64_t res = 0u;
      if (sh < static_cast<uint64_t>(eff_w)) {
        res = (bin->op == ir::IrBinaryOp::kShl) ? ((lv << sh) & MaskBits64(eff_w)) : (lv >> sh);
      }
      return {.status = FastKnownResult::Status::kKnown,
              .bits = res,
              .width = eff_w,
              .is_signed = sg};
    }
    const auto li = impl.InferExprTypeInfo(design, *bin->lhs, locals);
    const auto ri = impl.InferExprTypeInfo(design, *bin->rhs, locals);
    const uint32_t w = std::max({ctx_w.value_or(0u), li.width, ri.width});
    if (w == 0u || w > 64u) {
      return {};
    }
    const bool sg = ctx_sg.value_or(li.is_signed && ri.is_signed);
    const FastKnownResult lr =
        TryEvalImplKnownFast(impl, design, state, *bin->lhs, locals, w, sg, depth + 1u);
    if (lr.status != FastKnownResult::Status::kKnown) {
      return {};
    }
    const FastKnownResult rr =
        TryEvalImplKnownFast(impl, design, state, *bin->rhs, locals, w, sg, depth + 1u);
    if (rr.status != FastKnownResult::Status::kKnown) {
      return {};
    }
    const uint32_t eff_w = std::max({w, lr.width, rr.width});
    if (eff_w > 64u) {
      return {};
    }
    const uint64_t lv = ResizeKnownBits64(lr.bits, lr.width, lr.is_signed, eff_w, sg);
    const uint64_t rv = ResizeKnownBits64(rr.bits, rr.width, rr.is_signed, eff_w, sg);
    return {.status = FastKnownResult::Status::kKnown,
            .bits = EvalKnownBin64(bin->op, lv, rv, eff_w),
            .width = eff_w,
            .is_signed = sg};
  }
  return {};
}

}  // namespace

std::optional<int64_t> Kernel::Impl::EvalKnownI64(const ir::SimDesign& design,
                                                  const StateBuffer& state, const ir::IrExpr& expr,
                                                  const std::vector<Logic4>& locals, uint64_t now,
                                                  uint32_t rec_depth) {
  if (const auto* ce = std::get_if<ir::ConstExpr>(&expr.node);
      ce != nullptr && !ce->is_unsized_fill && !ce->is_real) {
    return Logic4ToKnownI64(ce->value);
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr.node);
      lr != nullptr && IsDirectNonSpecialLocal(*this, lr->slot, locals)) {
    return Logic4ToKnownI64(ReadLocalSlot(lr->slot, locals));
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node); sr != nullptr) {
    const SignalId rs = ResolveActiveSignal(sr->signal);
    if (rs.IsValid() && rs.Index() < design.signals.size() && rs.Index() < state.SignalCount()) {
      const ir::SimSignal& meta = design.signals[rs.Index()];
      if (meta.hvl_kind != ir::HvlKind::kString && !meta.is_real && xprop_overlay_ == nullptr &&
          sva_read_overlay_ == nullptr && meta.width >= 1u && meta.width <= 64u) {
        const auto wp = state.ReadEffectiveU64Unchecked(rs);
        const uint64_t mask = MaskBits64(meta.width);
        if ((wp.xz & mask) != 0u) {
          return std::nullopt;
        }
        return KnownBitsToI64(wp.val, meta.width, meta.is_signed);
      }
    }
  } else if (std::holds_alternative<ir::BinaryIrExpr>(expr.node)) {
    const FastKnownResult fast =
        TryEvalImplKnownFast(*this, design, state, expr, locals, std::nullopt, std::nullopt, 0u);
    if (fast.status == FastKnownResult::Status::kKnown) {
      return KnownBitsToI64(fast.bits, fast.width, fast.is_signed);
    }
  }
  const EvalVal ev = EvalExpr(design, state, expr, locals, now, rec_depth);
  return Logic4ToKnownI64(ev.logic);
}

Kernel::Impl::EvalVal Kernel::Impl::EvalSliceExpr(const ir::SimDesign& design,
                                                  const StateBuffer& state,
                                                  const ir::SliceIrExpr& node, SourceLoc expr_loc,
                                                  const std::vector<Logic4>& locals, uint64_t now,
                                                  uint32_t rec_depth) {
  const auto finish_slice = [&](Logic4 sl) -> EvalVal {
    if (node.is_real) {
      Logic4 scratch;
      const auto rv =
          std::bit_cast<double>(AlignRef(sl, 64u, false, scratch).ToU64().value_or(0));
      return EvalVal{
          .is_real = true,
          .real_val = rv,
          .logic = std::move(sl),
          .runtime_hvl_kind = ir::HvlKind::kNone,
      };
    }
    if (node.is_string) {
      const uint64_t sid = sl.ToU64().value_or(0);
      return EvalVal{.is_string = true,
                     .logic = Logic4::Zero(1),
                     .str = LookupLocalString(sid),
                     .runtime_hvl_kind = ir::HvlKind::kString};
    }
    if (node.hvl_kind != ir::HvlKind::kNone) {
      return EvalVal{.logic = std::move(sl), .runtime_hvl_kind = node.hvl_kind};
    }
    return EvalVal{.logic = std::move(sl), .runtime_hvl_kind = ir::HvlKind::kNone};
  };

  if (!node.tag_check) {
    const SliceChain ch = CollectSliceChain(node);
    if (ch.root != nullptr) {
      if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ch.root->node); sr != nullptr) {
        const SignalId rs = ResolveActiveSignal(sr->signal);
        if (rs.IsValid() && rs.Index() < design.signals.size() &&
            rs.Index() < state.SignalCount() &&
            design.signals[rs.Index()].hvl_kind != ir::HvlKind::kString) {
          std::array<int64_t, kMaxSliceChainDepth> stage_offs{};
          for (size_t i = 0u; i < ch.count; ++i) {
            const auto raw_idx =
                EvalKnownI64(design, state, *ch.slices[i]->lsb_expr, locals, now, rec_depth);
            if (!raw_idx.has_value()) {
              if (i == 0u) {
                return EvalVal{.logic = MakeOobSliceValue(node),
                               .runtime_hvl_kind = ir::HvlKind::kNone};
              }
              return finish_slice(MakeOobSliceValue(node));
            }
            stage_offs[i] = ComputeSliceStageOffset(*ch.slices[i], *raw_idx);
          }
          std::optional<Logic4> xprop_ov;
          const Logic4* ov_ptr = nullptr;
          if (xprop_overlay_ != nullptr) {
            xprop_ov = ReadXPropOverlaySig(rs);
            if (xprop_ov.has_value()) {
              ov_ptr = &(*xprop_ov);
            }
          }
          if (ov_ptr == nullptr) {
            ov_ptr = FindSvaOverlaySignal(rs);
          }
          const uint32_t root_w =
              (ov_ptr != nullptr) ? ov_ptr->Width() : state.LayoutUnchecked(rs).width;
          const AccumulatedSlice acc = AccumulateSliceChain(ch, stage_offs, root_w);
          if (acc.clip_lo >= acc.clip_hi) {
            return finish_slice(MakeOobSliceValue(node));
          }
          if (ov_ptr != nullptr) {
            return finish_slice(ExtractClippedSlice(*ov_ptr, acc.phys_lsb, node.width, acc.clip_lo,
                                                    acc.clip_hi, node.result_signed,
                                                    node.four_state));
          }
          return finish_slice(ReadPlanarClippedSignalSlice(state, rs, node, acc));
        }
      } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ch.root->node);
                 lr != nullptr && IsDirectNonSpecialLocal(*this, lr->slot, locals)) {
        std::array<int64_t, kMaxSliceChainDepth> stage_offs{};
        for (size_t i = 0u; i < ch.count; ++i) {
          const auto raw_idx =
              EvalKnownI64(design, state, *ch.slices[i]->lsb_expr, locals, now, rec_depth);
          if (!raw_idx.has_value()) {
            if (i == 0u) {
              return EvalVal{.logic = MakeOobSliceValue(node),
                             .runtime_hvl_kind = ir::HvlKind::kNone};
            }
            return finish_slice(MakeOobSliceValue(node));
          }
          stage_offs[i] = ComputeSliceStageOffset(*ch.slices[i], *raw_idx);
        }
        const Logic4& local_ref = ReadLocalSlot(lr->slot, locals);
        const AccumulatedSlice acc = AccumulateSliceChain(ch, stage_offs, local_ref.Width());
        if (acc.clip_lo >= acc.clip_hi) {
          return finish_slice(MakeOobSliceValue(node));
        }
        return finish_slice(ExtractClippedSlice(local_ref, acc.phys_lsb, node.width, acc.clip_lo,
                                                acc.clip_hi, node.result_signed, node.four_state));
      }
    }
  }

  const auto raw_idx = EvalKnownI64(design, state, *node.lsb_expr, locals, now, rec_depth);
  if (!raw_idx.has_value()) {
    return EvalVal{.logic = MakeOobSliceValue(node), .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  const int64_t phys_lsb = ComputeSliceStageOffset(node, *raw_idx);
  const EvalVal base = EvalExpr(design, state, *node.base, locals, now, rec_depth);
  if (const auto& check = node.tag_check; check && !runtime_error) {
    const auto tag =
        ExtractSlice(base.logic, static_cast<int64_t>(check->tag_lsb), check->tag_width, false);
    if (tag.ToU64() != check->expected) {
      runtime_error = Error::Make(
          ErrorCode::kRuntime,
          fmt::format("read of inactive tagged union member '{}' (IEEE 1800-2023 §11.9)",
                      check->member),
          expr_loc);
      return EvalVal{.logic = Logic4::AllX(node.width, node.result_signed),
                     .runtime_hvl_kind = ir::HvlKind::kNone};
    }
  }
  return finish_slice(
      ExtractSlice(base.logic, phys_lsb, node.width, node.result_signed, node.four_state));
}

}  // namespace svpp::sim
