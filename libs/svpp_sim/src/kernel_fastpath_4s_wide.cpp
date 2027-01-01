// =============================================================================
// svpp_sim/src/kernel_fastpath_4s_wide.cpp — Stack-Resident <=256b 4-State Path
// =============================================================================
//
// Evaluates statically certified wide (`65..256`-bit) 4-state RTL cones
// (`PartitionPlan::four_state_wide256_cone_eligible`) using stack-resident
// 4-word `Fast4Val256` registers and direct planar `StateBuffer` reads
// justified by `DesignLayoutCertificate`. Any unsupported construct or runtime
// bailout rolls back staged writes/locals cleanly and returns `false`.
// =============================================================================

/// @file kernel_fastpath_4s_wide.cpp
/// @brief Certified stack-resident wide (`<= 256`-bit) 4-state planar fast path
///        for combinational, continuous-assign, and FF cones.

#include "kernel_fastpath_4s_wide.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace svpp::sim::detail {

namespace {

struct Fast4WideTypeInfo {
  uint32_t width = 1u;
  bool is_signed = false;
};

struct Fast4WideOverlayEntry {
  SignalId sig = SignalId::Invalid();
  Fast4Val256 val{};
};

struct Fast4WideReadView {
  const StateBuffer& state;
  const std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
  const std::vector<Fast4WideOverlayEntry>* sig_overlay = nullptr;
  bool* bailout = nullptr;

  [[nodiscard]] const Fast4WideOverlayEntry* FindOverlay(SignalId sig) const noexcept {
    if (sig_overlay == nullptr || sig_overlay->empty()) return nullptr;
    for (size_t i = sig_overlay->size(); i-- > 0;) {
      if ((*sig_overlay)[i].sig == sig) return &(*sig_overlay)[i];
    }
    return nullptr;
  }

  [[nodiscard]] Fast4Val256 Bailout() const noexcept {
    if (bailout != nullptr) *bailout = true;
    return MakeAllXFast4_256(1u, false);
  }
};

constexpr uint64_t kMaxFast4WideLoopIters = 65536u;

struct Fast4WideEvalCtx {
  const StateBuffer& state;
  std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
  std::vector<Fast4WideOverlayEntry> sig_overlay;
  ProcessId pid = ProcessId::Invalid();
  SimWriteLog& log;
  uint64_t loop_iters = 0u;
  uint64_t max_loop_iters = kMaxFast4WideLoopIters;
  bool loop_broke = false;
  bool loop_continued = false;
  bool loop_limit_hit = false;
  bool bailout = false;

  [[nodiscard]] Fast4WideReadView ReadView() noexcept {
    return Fast4WideReadView{.state = state,
                             .locals = locals,
                             .local_metas = local_metas,
                             .sig_map = sig_map,
                             .sig_overlay = &sig_overlay,
                             .bailout = &bailout};
  }

  void PutOverlay(SignalId sig, const Fast4Val256& val) {
    for (Fast4WideOverlayEntry& e : sig_overlay) {
      if (e.sig == sig) {
        e.val = val;
        return;
      }
    }
    sig_overlay.push_back(Fast4WideOverlayEntry{.sig = sig, .val = val});
  }
};

[[nodiscard]] bool TryFast4_256ToInt64(const Fast4Val256& v, int64_t& out) noexcept {
  if (!Fast4_256IsKnown(v)) return false;
  if (v.width <= 64u) {
    out = v.is_signed ? Fast4SignExtend64(v.aval[0], v.width) : static_cast<int64_t>(v.aval[0]);
    return true;
  }
  if (!v.is_signed) {
    if ((v.aval[1] | v.aval[2] | v.aval[3]) != 0u ||
        v.aval[0] > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    out = static_cast<int64_t>(v.aval[0]);
    return true;
  }
  const uint64_t exp = (((v.aval[0] >> 63u) & 1u) != 0u) ? ~uint64_t{0} : 0u;
  const uint32_t nw = Fast4_256WordCount(v.width);
  for (uint32_t i = 1u; i < nw; ++i) {
    const uint64_t wm = (i + 1u == nw) ? Fast4_256TopMask(v.width) : ~uint64_t{0};
    if ((v.aval[i] & wm) != (exp & wm)) return false;
  }
  out = static_cast<int64_t>(v.aval[0]);
  return true;
}

Fast4WideTypeInfo InferFast4WideType(const Fast4WideReadView& ctx,
                                     const ir::IrExpr& expr) noexcept {
  if (expr.cached_width > 0u) return {.width = expr.cached_width, .is_signed = expr.cached_signed};
  return std::visit(
      [&](const auto& node) -> Fast4WideTypeInfo {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return {.width = node.is_unsized_fill ? 1u : node.value.Width(),
                  .is_signed = node.is_unsized_fill ? false : node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalLayout& lay =
              ctx.state.LayoutUnchecked(ir::ResolveTemplateSignal(node.signal, ctx.sig_map));
          return {.width = lay.width, .is_signed = lay.is_signed};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (ctx.local_metas != nullptr && node.slot < ctx.local_metas->size()) {
            const ir::LocalSlotMeta& lm = (*ctx.local_metas)[node.slot];
            return {.width = lm.width, .is_signed = lm.is_signed};
          }
          return {.width = node.width, .is_signed = node.is_signed};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {.width = node.width, .is_signed = node.result_signed};
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint32_t sum = 0u;
          for (const ir::IrExprPtr& p : node.parts) sum += InferFast4WideType(ctx, *p).width;
          return {.width = std::max<uint32_t>(1u, sum), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          uint32_t uw = 0u;
          for (const ir::IrExprPtr& p : node.parts) uw += InferFast4WideType(ctx, *p).width;
          return {.width = std::max<uint32_t>(1u, uw * node.count), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
                  node.op == ir::IrUnaryOp::kBitNot)
                     ? InferFast4WideType(ctx, *node.operand)
                     : Fast4WideTypeInfo{.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          switch (node.op) {
            case ir::IrBinaryOp::kLogAnd:
            case ir::IrBinaryOp::kLogOr:
            case ir::IrBinaryOp::kImplies:
            case ir::IrBinaryOp::kIff:
            case ir::IrBinaryOp::kEq:
            case ir::IrBinaryOp::kNeq:
            case ir::IrBinaryOp::kCaseEq:
            case ir::IrBinaryOp::kCaseNeq:
            case ir::IrBinaryOp::kWildEq:
            case ir::IrBinaryOp::kWildNeq:
            case ir::IrBinaryOp::kLt:
            case ir::IrBinaryOp::kLe:
            case ir::IrBinaryOp::kGt:
            case ir::IrBinaryOp::kGe:
              return {.width = 1u, .is_signed = false};
            case ir::IrBinaryOp::kShl:
            case ir::IrBinaryOp::kShr:
            case ir::IrBinaryOp::kAShl:
            case ir::IrBinaryOp::kAShr:
              return InferFast4WideType(ctx, *node.lhs);
            default: {
              const Fast4WideTypeInfo li = InferFast4WideType(ctx, *node.lhs);
              const Fast4WideTypeInfo ri = InferFast4WideType(ctx, *node.rhs);
              return {.width = std::max(li.width, ri.width),
                      .is_signed = li.is_signed && ri.is_signed};
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const Fast4WideTypeInfo ti = InferFast4WideType(ctx, *node.then_expr);
          const Fast4WideTypeInfo ei = InferFast4WideType(ctx, *node.else_expr);
          return {.width = std::max(ti.width, ei.width), .is_signed = ti.is_signed && ei.is_signed};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const Fast4WideTypeInfo inner = InferFast4WideType(ctx, *node.operand);
          return {.width = (node.target_width > 0u) ? node.target_width : inner.width,
                  .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else {
          return {.width = 257u, .is_signed = false};
        }
      },
      expr.node);
}

template <bool HasForce>
Fast4Val256 EvalFast4WideExprImpl(const Fast4WideReadView& ctx, const ir::IrExpr& expr,
                                  std::optional<uint32_t> ctx_width = std::nullopt,
                                  std::optional<bool> ctx_signed = std::nullopt) noexcept {
  if (ctx.bailout != nullptr && *ctx.bailout) return MakeAllXFast4_256(1u, false);
  return std::visit(
      [&](const auto& node) -> Fast4Val256 {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_real) return ctx.Bailout();
          if (node.is_unsized_fill && ctx_width.has_value()) {
            return (*ctx_width > 256u) ? ctx.Bailout()
                                       : MakeFillFast4_256(*ctx_width, node.fill_bit, false);
          }
          if (node.value.Width() == 0u || node.value.Width() > 256u) return ctx.Bailout();
          return UnpackLogic4ToFast4_256(node.value);
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.sig_map);
          const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
          if (lay.width == 0u || lay.width > 256u) return ctx.Bailout();
          if (const Fast4WideOverlayEntry* ov = ctx.FindOverlay(rs); ov != nullptr) {
            return HasForce ? BlendForced256Unchecked(ctx.state, rs, ov->val) : ov->val;
          }
          return HasForce ? ReadEffective256Unchecked(ctx.state, rs)
                          : ReadUnforced256Unchecked(ctx.state, rs);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (ctx.locals != nullptr && node.slot < ctx.locals->size()) {
            const Logic4& lv = (*ctx.locals)[node.slot];
            return (lv.Width() == 0u || lv.Width() > 256u) ? ctx.Bailout()
                                                           : UnpackLogic4ToFast4_256(lv);
          }
          return (node.width == 0u || node.width > 256u)
                     ? ctx.Bailout()
                     : MakeAllXFast4_256(node.width, node.is_signed);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec ||
              node.operand == nullptr) {
            return ctx.Bailout();
          }
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot) {
            const Fast4WideTypeInfo oi = InferFast4WideType(ctx, *node.operand);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            if (w == 0u || w > 256u) return ctx.Bailout();
            const bool sg = ctx_signed.value_or(oi.is_signed);
            const Fast4Val256 op = EvalFast4WideExprImpl<HasForce>(ctx, *node.operand, w, sg);
            const uint32_t eff_w = std::max<uint32_t>(w, op.width);
            const Fast4Val256 rv = ResizeFast4_256(op, eff_w, sg);
            if (node.op == ir::IrUnaryOp::kPlus) return rv;
            if (node.op == ir::IrUnaryOp::kMinus) {
              if (!Fast4_256IsKnown(rv)) return MakeAllXFast4_256(eff_w, sg);
              Fast4Val256 neg = MakeZeroFast4_256(eff_w, sg);
              neg.aval = Sub256(neg.aval, rv.aval);
              MaskFast4_256InPlace(neg);
              return neg;
            }
            Fast4Val256 inv = rv;
            for (uint32_t i = 0u; i < 4u; ++i) {
              inv.aval[i] = ~rv.aval[i] & ~rv.bval[i];
              inv.bval[i] = rv.bval[i];
            }
            MaskFast4_256InPlace(inv);
            return inv;
          }
          return EvalUnarySelfDetFast4_256(node.op,
                                           EvalFast4WideExprImpl<HasForce>(ctx, *node.operand));
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.op == ir::IrBinaryOp::kDiv || node.op == ir::IrBinaryOp::kMod ||
              node.op == ir::IrBinaryOp::kPow || node.lhs == nullptr || node.rhs == nullptr) {
            return ctx.Bailout();
          }
          if (node.op == ir::IrBinaryOp::kLogAnd || node.op == ir::IrBinaryOp::kLogOr ||
              node.op == ir::IrBinaryOp::kImplies || node.op == ir::IrBinaryOp::kIff) {
            return EvalLogicalBinaryFast4_256(node.op,
                                              EvalFast4WideExprImpl<HasForce>(ctx, *node.lhs),
                                              EvalFast4WideExprImpl<HasForce>(ctx, *node.rhs));
          }
          if (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
              node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr) {
            const Fast4WideTypeInfo li = InferFast4WideType(ctx, *node.lhs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            if (w == 0u || w > 256u) return ctx.Bailout();
            const bool sg = ctx_signed.value_or(li.is_signed);
            const Fast4Val256 l = EvalFast4WideExprImpl<HasForce>(ctx, *node.lhs, w, sg);
            const Fast4Val256 r = EvalFast4WideExprImpl<HasForce>(ctx, *node.rhs);
            const uint32_t eff_w = std::max<uint32_t>(w, l.width);
            return EvalShiftFast4_256(node.op, ResizeFast4_256(l, eff_w, sg), r, eff_w, sg);
          }
          const bool is_cmp =
              (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
               node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq ||
               node.op == ir::IrBinaryOp::kWildEq || node.op == ir::IrBinaryOp::kWildNeq ||
               node.op == ir::IrBinaryOp::kLt || node.op == ir::IrBinaryOp::kLe ||
               node.op == ir::IrBinaryOp::kGt || node.op == ir::IrBinaryOp::kGe);
          const Fast4WideTypeInfo li = InferFast4WideType(ctx, *node.lhs);
          const Fast4WideTypeInfo ri = InferFast4WideType(ctx, *node.rhs);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          if (w == 0u || w > 256u) return ctx.Bailout();
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          const Fast4Val256 la =
              ResizeFast4_256(EvalFast4WideExprImpl<HasForce>(ctx, *node.lhs, w, sg), w, sg);
          const Fast4Val256 rb =
              ResizeFast4_256(EvalFast4WideExprImpl<HasForce>(ctx, *node.rhs, w, sg), w, sg);
          return is_cmp ? EvalCmpFast4_256(node.op, la, rb, w, sg)
                        : EvalArithBitFast4_256(node.op, la, rb, w, sg);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const Fast4Val256 c = EvalFast4WideExprImpl<HasForce>(ctx, *node.cond);
          const Fast4WideTypeInfo ti = InferFast4WideType(ctx, *node.then_expr);
          const Fast4WideTypeInfo ei = InferFast4WideType(ctx, *node.else_expr);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          if (w == 0u || w > 256u) return ctx.Bailout();
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (Fast4_256IsTrue(c) || Fast4_256IsKnown(c)) {
            const Fast4Val256 res = EvalFast4WideExprImpl<HasForce>(
                ctx, Fast4_256IsTrue(c) ? *node.then_expr : *node.else_expr, w, sg);
            return ResizeFast4_256(res, std::max<uint32_t>(w, res.width), sg);
          }
          const Fast4Val256 tv = EvalFast4WideExprImpl<HasForce>(ctx, *node.then_expr, w, sg);
          const Fast4Val256 ev = EvalFast4WideExprImpl<HasForce>(ctx, *node.else_expr, w, sg);
          const uint32_t eff_w = std::max<uint32_t>(
              {w, static_cast<uint32_t>(tv.width), static_cast<uint32_t>(ev.width)});
          const Fast4Val256 st = ResizeFast4_256(tv, eff_w, sg);
          const Fast4Val256 se = ResizeFast4_256(ev, eff_w, sg);
          Fast4Val256 out = MakeZeroFast4_256(eff_w, sg);
          for (uint32_t i = 0u; i < 4u; ++i) {
            const uint64_t same_known = (~st.bval[i] & ~se.bval[i]) & ~(st.aval[i] ^ se.aval[i]);
            out.aval[i] = st.aval[i] & same_known;
            out.bval[i] = ~same_known;
          }
          MaskFast4_256InPlace(out);
          return out;
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          if (node.width == 0u || node.width > 256u || node.base == nullptr) return ctx.Bailout();
          int64_t raw_idx = 0;
          if (node.lsb_expr != nullptr) {
            const Fast4Val256 idx = EvalFast4WideExprImpl<HasForce>(ctx, *node.lsb_expr);
            if (!Fast4_256IsKnown(idx)) {
              return node.four_state ? MakeAllXFast4_256(node.width, node.result_signed)
                                     : MakeZeroFast4_256(node.width, node.result_signed);
            }
            if (!TryFast4_256ToInt64(idx, raw_idx)) return ctx.Bailout();
          }
          const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(node.index_offset));
          const int64_t phys_lsb =
              node.raw_zero_based
                  ? adj
                  : (node.base_descending ? SubI64Wrap(adj, static_cast<int64_t>(node.base_lsb))
                                          : SubI64Wrap(static_cast<int64_t>(node.base_lsb), adj));
          const Fast4Val256 base = EvalFast4WideExprImpl<HasForce>(ctx, *node.base);
          Fast4Val256 out = node.four_state ? MakeAllXFast4_256(node.width, node.result_signed)
                                            : MakeZeroFast4_256(node.width, node.result_signed);
          if (const auto cl =
                  ClipSliceWrite(phys_lsb, node.width, 0, static_cast<int64_t>(base.width));
              cl.has_value()) {
            InsertBits256(out.aval, cl->src_bit_offset, base.aval, cl->dst_bit_offset,
                          cl->write_width);
            InsertBits256(out.bval, cl->src_bit_offset, base.bval, cl->dst_bit_offset,
                          cl->write_width);
            MaskFast4_256InPlace(out);
          }
          return out;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          Fast4Val256 out{};
          uint32_t total_w = 0u;
          for (const ir::IrExprPtr& p : node.parts) {
            const Fast4Val256 pv = EvalFast4WideExprImpl<HasForce>(ctx, *p);
            if (pv.width > 256u - total_w) return ctx.Bailout();
            AppendBitsLeft256(out, pv);
            total_w += pv.width;
          }
          out.width = static_cast<uint16_t>(std::max<uint32_t>(1u, total_w));
          MaskFast4_256InPlace(out);
          return out;
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.dyn_count != nullptr || node.count == 0u || node.count > 256u) {
            return ctx.Bailout();
          }
          Fast4Val256 unit{};
          uint32_t unit_w = 0u;
          const uint32_t max_unit = 256u / node.count;
          for (const ir::IrExprPtr& p : node.parts) {
            const Fast4Val256 pv = EvalFast4WideExprImpl<HasForce>(ctx, *p);
            if (pv.width > max_unit - unit_w) return ctx.Bailout();
            AppendBitsLeft256(unit, pv);
            unit_w += pv.width;
          }
          unit.width = static_cast<uint16_t>(std::max<uint32_t>(1u, unit_w));
          Fast4Val256 out{};
          for (uint32_t k = 0u; k < node.count; ++k) AppendBitsLeft256(out, unit);
          out.width = static_cast<uint16_t>(std::max<uint32_t>(1u, unit_w * node.count));
          MaskFast4_256InPlace(out);
          return out;
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > 256u || node.operand == nullptr) {
            return ctx.Bailout();
          }
          const std::optional<uint32_t> hint =
              (!node.self_determined_operand && node.target_width > 0u)
                  ? std::optional<uint32_t>(node.target_width)
                  : std::nullopt;
          Fast4Val256 op = EvalFast4WideExprImpl<HasForce>(ctx, *node.operand, hint, std::nullopt);
          const uint32_t tw = (node.target_width > 0u) ? node.target_width : op.width;
          op = ResizeForAssignFast4_256(op, tw, node.target_signed.value_or(op.is_signed));
          if (node.to_two_state) FoldTwoState256InPlace(op);
          return op;
        } else {
          return ctx.Bailout();
        }
      },
      expr.node);
}

template <bool HasForce>
std::optional<ClippedSlice> ResolveFast4WideLvalSlice(const Fast4WideReadView& rv,
                                                      const ir::BitSliceTarget& leaf,
                                                      uint32_t target_width) noexcept {
  if (leaf.parent == nullptr && leaf.lsb_expr != nullptr) {
    const Fast4Val256 iv = EvalFast4WideExprImpl<HasForce>(rv, *leaf.lsb_expr);
    if (!Fast4_256IsKnown(iv)) return std::nullopt;
    int64_t off = 0;
    if (!TryFast4_256ToInt64(iv, off)) {
      (void)rv.Bailout();
      return std::nullopt;
    }
    return ClipSliceWrite(off, leaf.width, 0, static_cast<int64_t>(target_width));
  }
  std::array<const ir::BitSliceTarget*, 65u> chain{};
  size_t len = 0u;
  for (const ir::BitSliceTarget* cur = &leaf; cur != nullptr && len < chain.size();
       cur = cur->parent.get()) {
    chain[len++] = cur;
  }
  int64_t clip_lo = 0;
  int64_t clip_hi = static_cast<int64_t>(target_width);
  int64_t base = 0;
  for (size_t k = len; k-- > 0;) {
    const ir::BitSliceTarget* st = chain[k];
    const int64_t stage_lo = SaturatingAddI64(base, static_cast<int64_t>(st->lsb));
    const int64_t stage_hi = SaturatingAddI64(stage_lo, static_cast<int64_t>(st->width));
    if (k > 0u) {
      clip_lo = std::max<int64_t>(clip_lo, stage_lo);
      clip_hi = std::min<int64_t>(clip_hi, stage_hi);
      base = stage_lo;
    } else {
      return ClipSliceWrite(stage_lo, st->width, clip_lo, clip_hi);
    }
  }
  return std::nullopt;
}

template <bool HasForce>
void WriteFast4WideLval(Fast4WideEvalCtx& ctx, const ir::IrLvalue& lval, const Fast4Val256& rv,
                        bool non_blocking) {
  if (ctx.bailout) return;
  const Fast4WideReadView rv_view = ctx.ReadView();
  if (const auto* sl = std::get_if<ir::SignalLval>(&lval.target); sl != nullptr) {
    const SignalId rs = ir::ResolveTemplateSignal(sl->signal, ctx.sig_map);
    const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
    if (lay.width == 0u || lay.width > 256u) {
      ctx.bailout = true;
      return;
    }
    if (!sl->slice.has_value()) {
      const Fast4Val256 sized_v = ResizeForAssignFast4_256(rv, lay.width, lay.is_signed);
      const Logic4 packed = PackFast4_256ToLogic4(
          (!lay.four_state && !Fast4_256IsKnown(rv) && Fast4_256IsKnown(sized_v)) ? rv : sized_v);
      if (non_blocking) {
        ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
            .proc = ctx.pid, .sig = rs, .slice_lsb = std::nullopt, .slice_width = 0u, .value = packed});
      } else {
        Fast4Val256 ov = sized_v;
        if (!lay.four_state) FoldTwoState256InPlace(ov);
        ctx.PutOverlay(rs, ov);
        ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
            .proc = ctx.pid, .sig = rs, .slice_lsb = std::nullopt, .slice_width = 0u, .value = packed});
      }
      return;
    }
    const auto cl = ResolveFast4WideLvalSlice<HasForce>(rv_view, *sl->slice, lay.width);
    if (!cl.has_value() || ctx.bailout) return;
    const Fast4Val256 sized = ResizeFast4_256(rv, sl->slice->width, false);
    Fast4Val256 sv = MakeZeroFast4_256(cl->write_width, false);
    InsertBits256(sv.aval, 0u, sized.aval, cl->src_bit_offset, cl->write_width);
    InsertBits256(sv.bval, 0u, sized.bval, cl->src_bit_offset, cl->write_width);
    MaskFast4_256InPlace(sv);
    if (non_blocking) {
      ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
          .proc = ctx.pid,
          .sig = rs,
          .slice_lsb = static_cast<int64_t>(cl->dst_bit_offset),
          .slice_width = cl->write_width,
          .value = PackFast4_256ToLogic4(sv)});
    } else {
      const Fast4WideOverlayEntry* prev_ov = rv_view.FindOverlay(rs);
      Fast4Val256 base =
          (prev_ov != nullptr) ? prev_ov->val : ReadUnforced256Unchecked(ctx.state, rs);
      InsertBits256(base.aval, cl->dst_bit_offset, sv.aval, 0u, cl->write_width);
      InsertBits256(base.bval, cl->dst_bit_offset, sv.bval, 0u, cl->write_width);
      if (!lay.four_state) FoldTwoState256InPlace(base);
      MaskFast4_256InPlace(base);
      ctx.PutOverlay(rs, base);
      ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
          .proc = ctx.pid,
          .sig = rs,
          .slice_lsb = static_cast<int64_t>(cl->dst_bit_offset),
          .slice_width = cl->write_width,
          .value = PackFast4_256ToLogic4(sv)});
    }
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lval.target);
             ll != nullptr && ctx.locals != nullptr && ll->slot < ctx.locals->size()) {
    if (ll->width == 0u || ll->width > 256u) {
      ctx.bailout = true;
      return;
    }
    if (!ll->slice.has_value()) {
      Fast4Val256 sized_v = ResizeForAssignFast4_256(rv, ll->width, ll->is_signed);
      if (!ll->four_state) FoldTwoState256InPlace(sized_v);
      (*ctx.locals)[ll->slot] = PackFast4_256ToLogic4(sized_v);
    } else if (const auto cl = ResolveFast4WideLvalSlice<HasForce>(rv_view, *ll->slice, ll->width);
               cl.has_value() && !ctx.bailout) {
      Fast4Val256 cur = UnpackLogic4ToFast4_256((*ctx.locals)[ll->slot]);
      const Fast4Val256 sized = ResizeFast4_256(rv, ll->slice->width, false);
      InsertBits256(cur.aval, cl->dst_bit_offset, sized.aval, cl->src_bit_offset, cl->write_width);
      InsertBits256(cur.bval, cl->dst_bit_offset, sized.bval, cl->src_bit_offset, cl->write_width);
      if (!ll->four_state) FoldTwoState256InPlace(cur);
      cur.width = static_cast<uint16_t>(ll->width);
      cur.is_signed = ll->is_signed;
      MaskFast4_256InPlace(cur);
      (*ctx.locals)[ll->slot] = PackFast4_256ToLogic4(cur);
    }
  } else if (const auto* cat = std::get_if<ir::ConcatLval>(&lval.target); cat != nullptr) {
    const Fast4Val256 sized = ResizeFast4_256(rv, lval.width, false);
    uint32_t cursor = lval.width;
    for (const ir::IrLvalue& part : cat->parts) {
      if (part.width > cursor) {
        ctx.bailout = true;
        return;
      }
      cursor -= part.width;
      Fast4Val256 pval = MakeZeroFast4_256(part.width, part.is_signed);
      pval.aval = ShiftRight256(sized.aval, cursor);
      pval.bval = ShiftRight256(sized.bval, cursor);
      MaskFast4_256InPlace(pval);
      WriteFast4WideLval<HasForce>(ctx, part, pval, non_blocking);
      if (ctx.bailout) return;
    }
  } else {
    ctx.bailout = true;
  }
}

template <bool HasForce>
void EvalFast4WideStmt(Fast4WideEvalCtx& ctx, const ir::IrStmt& stmt) {
  if (ctx.loop_broke || ctx.loop_continued || ctx.loop_limit_hit || ctx.bailout) return;
  const Fast4WideReadView rv_view = ctx.ReadView();
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          ctx.loop_broke = true;
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          ctx.loop_continued = true;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              EvalFast4WideStmt<HasForce>(ctx, *s);
              if (ctx.loop_broke || ctx.loop_continued || ctx.loop_limit_hit || ctx.bailout) return;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (Fast4_256IsTrue(EvalFast4WideExprImpl<HasForce>(rv_view, *node.cond))) {
            if (node.then_branch != nullptr) EvalFast4WideStmt<HasForce>(ctx, *node.then_branch);
          } else if (node.else_branch != nullptr) {
            EvalFast4WideStmt<HasForce>(ctx, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const Fast4WideTypeInfo sel_info = InferFast4WideType(rv_view, *node.selector);
          uint32_t ctx_w = sel_info.width;
          bool all_signed = sel_info.is_signed;
          for (const ir::CaseIrItem& item : node.items) {
            if (item.is_default) continue;
            for (const ir::IrExprPtr& pat : item.patterns) {
              const Fast4WideTypeInfo pi = InferFast4WideType(rv_view, *pat);
              ctx_w = std::max(ctx_w, pi.width);
              all_signed = all_signed && pi.is_signed;
            }
          }
          if (ctx_w == 0u || ctx_w > 256u) {
            ctx.bailout = true;
            return;
          }
          const Fast4Val256 sel_raw =
              EvalFast4WideExprImpl<HasForce>(rv_view, *node.selector, ctx_w, all_signed);
          const uint32_t cmp_w = std::max<uint32_t>(ctx_w, sel_raw.width);
          const Fast4Val256 sel_cmp = ResizeFast4_256(sel_raw, cmp_w, all_signed);
          const ir::CaseIrItem* def_item = nullptr;
          for (const ir::CaseIrItem& item : node.items) {
            if (item.is_default) {
              def_item = &item;
              continue;
            }
            for (const ir::IrExprPtr& pat : item.patterns) {
              const Fast4Val256 pv_raw =
                  EvalFast4WideExprImpl<HasForce>(rv_view, *pat, ctx_w, all_signed);
              if (ctx.bailout) return;
              const uint32_t pw = std::max<uint32_t>(cmp_w, pv_raw.width);
              const Fast4Val256 s =
                  (pw == sel_cmp.width) ? sel_cmp : ResizeFast4_256(sel_cmp, pw, all_signed);
              if (MatchCaseFast4_256(node.kind, s, ResizeFast4_256(pv_raw, pw, all_signed), pw)) {
                if (item.body != nullptr) EvalFast4WideStmt<HasForce>(ctx, *item.body);
                return;
              }
            }
          }
          if (def_item != nullptr && def_item->body != nullptr) {
            EvalFast4WideStmt<HasForce>(ctx, *def_item->body);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& init : node.init) {
            if (init != nullptr) EvalFast4WideStmt<HasForce>(ctx, *init);
            if (ctx.loop_limit_hit || ctx.bailout) return;
          }
          while (true) {
            const Fast4WideReadView cur_view = ctx.ReadView();
            if (node.cond != nullptr &&
                !Fast4_256IsTrue(EvalFast4WideExprImpl<HasForce>(cur_view, *node.cond))) {
              break;
            }
            if (ctx.bailout) return;
            if (++ctx.loop_iters > ctx.max_loop_iters) {
              ctx.loop_limit_hit = true;
              return;
            }
            if (node.body != nullptr) EvalFast4WideStmt<HasForce>(ctx, *node.body);
            if (ctx.loop_limit_hit || ctx.bailout) return;
            if (ctx.loop_broke) {
              ctx.loop_broke = false;
              break;
            }
            ctx.loop_continued = false;
            for (const ir::IrStmtPtr& st : node.step) {
              if (st != nullptr) EvalFast4WideStmt<HasForce>(ctx, *st);
              if (ctx.loop_limit_hit || ctx.bailout) return;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          const Fast4Val256 rv =
              EvalFast4WideExprImpl<HasForce>(rv_view, *node.rhs, node.lhs.width, std::nullopt);
          WriteFast4WideLval<HasForce>(ctx, node.lhs, rv, node.non_blocking);
        } else {
          ctx.bailout = true;
        }
      },
      stmt.node);
}

}  // namespace

Fast4Val256 EvalFast4WideExpr(const ir::IrExpr& expr, const StateBuffer& state, bool has_force,
                              bool& bailout, const Fast4Context* ctx) noexcept {
  bailout = false;
  const Fast4WideReadView view{
      .state = state,
      .locals = (ctx != nullptr) ? ctx->locals : nullptr,
      .local_metas = (ctx != nullptr) ? ctx->local_metas : nullptr,
      .sig_map = (ctx != nullptr) ? ctx->sig_map : std::span<const SignalId>{},
      .sig_overlay = nullptr,
      .bailout = &bailout,
  };
  return has_force ? EvalFast4WideExprImpl<true>(view, expr)
                   : EvalFast4WideExprImpl<false>(view, expr);
}

bool TryEvalFourStateWide256FastPathProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                            const DesignLayoutCertificate& cert,
                                            bool is_eligible) {
  if (!is_eligible || !cert.valid || pctx.record_branches || pctx.record_cov ||
      pctx.xprop_mode != XPropMode::kOff) {
    return false;
  }
  if (pctx.narrow_log != nullptr) {
    if (pctx.ff_nba_mode) {
      FlushNarrowNbaToBoxed(*pctx.narrow_log, pctx.log);
    } else {
      FlushNarrowBlockingToDirect(*pctx.narrow_log, pctx.log);
    }
  }
  Fast4WideEvalCtx fctx{
      .state = pctx.state,
      .locals = pctx.locals,
      .local_metas = pctx.local_metas,
      .sig_map = pctx.sig_map,
      .sig_overlay = {},
      .pid = proc.id,
      .log = pctx.log,
      .loop_iters = 0u,
      .max_loop_iters = (pctx.max_loop_iters > 0u)
                            ? std::min<uint64_t>(pctx.max_loop_iters, kMaxFast4WideLoopIters)
                            : kMaxFast4WideLoopIters,
  };
  const bool has_force = pctx.state.HasAnyActiveForce();
  const ir::IrExpr* cont_rhs = pctx.design.ProcessContRhs(proc);
  if (proc.kind == ir::SimProcessKind::kContinuousAssign && proc.cont_net_target.has_value() &&
      cont_rhs != nullptr) {
    const ir::NetDriverTarget& nt = *proc.cont_net_target;
    const Fast4WideReadView rv_view = fctx.ReadView();
    const Fast4Val256 rv =
        has_force ? EvalFast4WideExprImpl<true>(rv_view, *cont_rhs, nt.width, std::nullopt)
                  : EvalFast4WideExprImpl<false>(rv_view, *cont_rhs, nt.width, std::nullopt);
    if (fctx.bailout) return false;
    pctx.log.net_writes.push_back(SimWriteLog::NetDriverWrite{
        .proc = proc.id, .net = nt.net, .driver = nt.driver, .value = PackFast4_256ToLogic4(rv)});
    ++pctx.log.fastpath_evals;
    return true;
  }
  const ir::IrStmt* body = pctx.design.ProcessBody(proc);
  if (body == nullptr) return false;
  if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&body->node); ew != nullptr) {
    body = ew->body.get();
    if (body == nullptr) return false;
  }
  const size_t saved_direct = pctx.log.direct_writes.size();
  const size_t saved_nba = pctx.log.nba_sig_writes.size();
  const size_t saved_net = pctx.log.net_writes.size();
  std::vector<Logic4> saved_locals;
  if (pctx.locals != nullptr && !pctx.locals->empty()) saved_locals = *pctx.locals;
  if (!has_force) {
    EvalFast4WideStmt<false>(fctx, *body);
  } else {
    EvalFast4WideStmt<true>(fctx, *body);
  }
  if (fctx.loop_limit_hit || fctx.bailout) {
    pctx.log.direct_writes.resize(saved_direct);
    pctx.log.nba_sig_writes.resize(saved_nba);
    pctx.log.net_writes.resize(saved_net);
    if (pctx.locals != nullptr && !saved_locals.empty()) *pctx.locals = std::move(saved_locals);
    return false;
  }
  ++pctx.log.fastpath_evals;
  return true;
}

}  // namespace svpp::sim::detail
