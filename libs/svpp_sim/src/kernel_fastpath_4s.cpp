// =============================================================================
// svpp_sim/src/kernel_fastpath_4s.cpp — Verified Check-Free 4-State <=64b Path
// =============================================================================
//
// Evaluates statically certified narrow (`<= 64`-bit) 4-state RTL cones
// (`PartitionPlan::four_state_narrow_cone_eligible`) directly in register-sized
// `(uint64_t val, uint64_t xz)` pairs using unchecked planar StateBuffer reads
// justified by `DesignLayoutCertificate`, emitting unboxed `NarrowWrite64`
// records when `PureEvalCtx::narrow_log` is active.
// =============================================================================

/// @file kernel_fastpath_4s.cpp
/// @brief Certified check-free narrow (`<= 64`-bit) 4-state planar fast path for
///        combinational, continuous-assign, and FF cones.

#include "kernel_fastpath_4s.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_parallel_internal.hpp"

namespace svpp::sim::detail {

namespace {

struct Fast4TypeInfo {
  uint32_t width = 1;
  bool is_signed = false;
};

struct Fast4OverlayEntry {
  SignalId sig = SignalId::Invalid();
  uint64_t val = 0;
  uint64_t xz = 0;
};

struct Fast4ReadView {
  const StateBuffer& state;
  const std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
  const std::vector<Fast4OverlayEntry>* sig_overlay = nullptr;

  [[nodiscard]] const Fast4OverlayEntry* FindOverlay(SignalId sig) const noexcept {
    if (sig_overlay == nullptr || sig_overlay->empty()) {
      return nullptr;
    }
    for (size_t i = sig_overlay->size(); i-- > 0;) {
      if ((*sig_overlay)[i].sig == sig) {
        return &(*sig_overlay)[i];
      }
    }
    return nullptr;
  }
};

constexpr uint64_t kMaxFast4LoopIters = 65536u;

struct Fast4EvalCtx {
  const StateBuffer& state;
  std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
  std::vector<Fast4OverlayEntry> sig_overlay;
  ProcessId pid = ProcessId::Invalid();
  SimWriteLog& log;
  NarrowWriteLog* narrow_log = nullptr;
  uint64_t loop_iters = 0u;
  uint64_t max_loop_iters = kMaxFast4LoopIters;
  bool warn_two_state = false;
  bool loop_broke = false;
  bool loop_continued = false;
  bool loop_limit_hit = false;

  [[nodiscard]] Fast4ReadView ReadView() const noexcept {
    return Fast4ReadView{
        .state = state,
        .locals = locals,
        .local_metas = local_metas,
        .sig_map = sig_map,
        .sig_overlay = &sig_overlay,
    };
  }

  void PutOverlay(SignalId sig, uint64_t val, uint64_t xz) {
    for (Fast4OverlayEntry& e : sig_overlay) {
      if (e.sig == sig) {
        e.val = val;
        e.xz = xz;
        return;
      }
    }
    sig_overlay.push_back(Fast4OverlayEntry{.sig = sig, .val = val, .xz = xz});
  }
};

Fast4TypeInfo InferFast4Type(const Fast4ReadView& ctx, const ir::IrExpr& expr) noexcept {
  if (expr.cached_width > 0u) {
    return {.width = expr.cached_width, .is_signed = expr.cached_signed};
  }
  return std::visit(
      [&](const auto& node) -> Fast4TypeInfo {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return {.width = node.is_unsized_fill ? 1u : node.value.Width(),
                  .is_signed = node.is_unsized_fill ? false : node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.sig_map);
          const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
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
          for (const ir::IrExprPtr& p : node.parts) sum += InferFast4Type(ctx, *p).width;
          return {.width = std::max<uint32_t>(1u, sum), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          uint32_t unit_w = 0u;
          for (const ir::IrExprPtr& p : node.parts) unit_w += InferFast4Type(ctx, *p).width;
          return {.width = std::max<uint32_t>(1u, unit_w * node.count), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
                  node.op == ir::IrUnaryOp::kBitNot)
                     ? InferFast4Type(ctx, *node.operand)
                     : Fast4TypeInfo{.width = 1u, .is_signed = false};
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
              return InferFast4Type(ctx, *node.lhs);
            default: {
              const Fast4TypeInfo li = InferFast4Type(ctx, *node.lhs);
              const Fast4TypeInfo ri = InferFast4Type(ctx, *node.rhs);
              return {.width = std::max(li.width, ri.width),
                      .is_signed = li.is_signed && ri.is_signed};
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const Fast4TypeInfo ti = InferFast4Type(ctx, *node.then_expr);
          const Fast4TypeInfo ei = InferFast4Type(ctx, *node.else_expr);
          return {.width = std::max(ti.width, ei.width), .is_signed = ti.is_signed && ei.is_signed};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const Fast4TypeInfo inner = InferFast4Type(ctx, *node.operand);
          return {.width = (node.target_width > 0u) ? node.target_width : inner.width,
                  .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else {
          return {.width = 32u, .is_signed = false};
        }
      },
      expr.node);
}

template <bool HasForce>
Fast4Val EvalFast4ExprImpl(const Fast4ReadView& ctx, const ir::IrExpr& expr,
                           std::optional<uint32_t> ctx_width = std::nullopt,
                           std::optional<bool> ctx_signed = std::nullopt) noexcept {
  return std::visit(
      [&](const auto& node) -> Fast4Val {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_unsized_fill && ctx_width.has_value()) {
            return MakeFillFast4(*ctx_width, node.fill_bit, false);
          }
          return UnpackLogic4ToFast4(node.value);
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.sig_map);
          const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
          if (const Fast4OverlayEntry* ov = ctx.FindOverlay(rs); ov != nullptr) {
            if constexpr (HasForce) {
              const StateBuffer::WordPair64 bl =
                  ctx.state.BlendForcedU64Unchecked(rs, ov->val, ov->xz);
              return MakeFast4(bl.val, bl.xz, lay.width, lay.is_signed);
            }
            return MakeFast4(ov->val, ov->xz, lay.width, lay.is_signed);
          }
          const StateBuffer::WordPair64 raw = HasForce ? ctx.state.ReadEffectiveU64Unchecked(rs)
                                                       : ctx.state.ReadUnforcedU64Unchecked(rs);
          return MakeFast4(raw.val, raw.xz, lay.width, lay.is_signed);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return (ctx.locals != nullptr && node.slot < ctx.locals->size())
                     ? UnpackLogic4ToFast4((*ctx.locals)[node.slot])
                     : MakeAllXFast4(node.width, node.is_signed);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot) {
            const Fast4TypeInfo oi = InferFast4Type(ctx, *node.operand);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            const Fast4Val op = EvalFast4ExprImpl<HasForce>(ctx, *node.operand, w, sg);
            const uint32_t eff_w = std::max(w, op.width);
            const Fast4Val rv = ResizeFast4(op, eff_w, sg);
            if (node.op == ir::IrUnaryOp::kPlus) return rv;
            if (node.op == ir::IrUnaryOp::kMinus) {
              return Fast4IsKnown(rv) ? MakeFast4(uint64_t{0} - rv.val, 0u, eff_w, sg)
                                      : MakeAllXFast4(eff_w, sg);
            }
            return MakeFast4(~rv.val & ~rv.xz, rv.xz, eff_w, sg);
          }
          return EvalUnarySelfDetFast4(node.op, EvalFast4ExprImpl<HasForce>(ctx, *node.operand));
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.op == ir::IrBinaryOp::kLogAnd || node.op == ir::IrBinaryOp::kLogOr ||
              node.op == ir::IrBinaryOp::kImplies || node.op == ir::IrBinaryOp::kIff) {
            const Fast4Val l = EvalFast4ExprImpl<HasForce>(ctx, *node.lhs);
            const Fast4Val r = EvalFast4ExprImpl<HasForce>(ctx, *node.rhs);
            return EvalLogicalBinaryFast4(node.op, l, r);
          }
          if (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
              node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr) {
            const Fast4TypeInfo li = InferFast4Type(ctx, *node.lhs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            const Fast4Val l = EvalFast4ExprImpl<HasForce>(ctx, *node.lhs, w, sg);
            const Fast4Val r = EvalFast4ExprImpl<HasForce>(ctx, *node.rhs);
            const uint32_t eff_w = std::max(w, l.width);
            return EvalShiftFast4(node.op, ResizeFast4(l, eff_w, sg), r, eff_w, sg);
          }
          const bool is_cmp =
              (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
               node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq ||
               node.op == ir::IrBinaryOp::kWildEq || node.op == ir::IrBinaryOp::kWildNeq ||
               node.op == ir::IrBinaryOp::kLt || node.op == ir::IrBinaryOp::kLe ||
               node.op == ir::IrBinaryOp::kGt || node.op == ir::IrBinaryOp::kGe);
          const Fast4TypeInfo li = InferFast4Type(ctx, *node.lhs);
          const Fast4TypeInfo ri = InferFast4Type(ctx, *node.rhs);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          const Fast4Val la =
              ResizeFast4(EvalFast4ExprImpl<HasForce>(ctx, *node.lhs, w, sg), w, sg);
          const Fast4Val rb =
              ResizeFast4(EvalFast4ExprImpl<HasForce>(ctx, *node.rhs, w, sg), w, sg);
          return is_cmp ? EvalCmpFast4(node.op, la, rb, w, sg)
                        : EvalArithBitFast4(node.op, la, rb, w, sg);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const Fast4Val c = EvalFast4ExprImpl<HasForce>(ctx, *node.cond);
          const Fast4TypeInfo ti = InferFast4Type(ctx, *node.then_expr);
          const Fast4TypeInfo ei = InferFast4Type(ctx, *node.else_expr);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (Fast4IsTrue(c) || Fast4IsKnown(c)) {
            const Fast4Val res = EvalFast4ExprImpl<HasForce>(
                ctx, Fast4IsTrue(c) ? *node.then_expr : *node.else_expr, w, sg);
            return ResizeFast4(res, std::max(w, res.width), sg);
          }
          const Fast4Val tv = EvalFast4ExprImpl<HasForce>(ctx, *node.then_expr, w, sg);
          const Fast4Val ev = EvalFast4ExprImpl<HasForce>(ctx, *node.else_expr, w, sg);
          const uint32_t eff_w = std::max({w, tv.width, ev.width});
          const Fast4Val st = ResizeFast4(tv, eff_w, sg);
          const Fast4Val se = ResizeFast4(ev, eff_w, sg);
          const uint64_t same_known = (~st.xz & ~se.xz) & ~(st.val ^ se.val);
          return MakeFast4(st.val & same_known, ~same_known, eff_w, sg);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          int64_t raw_idx = 0;
          if (node.lsb_expr != nullptr) {
            const Fast4Val idx = EvalFast4ExprImpl<HasForce>(ctx, *node.lsb_expr);
            if (!Fast4IsKnown(idx)) {
              return node.four_state ? MakeAllXFast4(node.width, node.result_signed)
                                     : MakeFast4(0u, 0u, node.width, node.result_signed);
            }
            raw_idx = idx.is_signed ? Fast4SignExtend64(idx.val, idx.width)
                                    : static_cast<int64_t>(idx.val);
          }
          const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(node.index_offset));
          const int64_t phys_lsb =
              node.raw_zero_based
                  ? adj
                  : (node.base_descending ? SubI64Wrap(adj, static_cast<int64_t>(node.base_lsb))
                                          : SubI64Wrap(static_cast<int64_t>(node.base_lsb), adj));
          const Fast4Val base = EvalFast4ExprImpl<HasForce>(ctx, *node.base);
          Fast4Val out = node.four_state ? MakeAllXFast4(node.width, node.result_signed)
                                         : MakeFast4(0u, 0u, node.width, node.result_signed);
          if (const auto cl =
                  ClipSliceWrite(phys_lsb, node.width, 0, static_cast<int64_t>(base.width));
              cl.has_value()) {
            const uint64_t wm = Fast4Mask64(cl->write_width);
            const uint64_t dm = wm << cl->src_bit_offset;
            out.val =
                (out.val & ~dm) | (((base.val >> cl->dst_bit_offset) & wm) << cl->src_bit_offset);
            out.xz =
                (out.xz & ~dm) | (((base.xz >> cl->dst_bit_offset) & wm) << cl->src_bit_offset);
          }
          return out;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint64_t ov = 0u;
          uint64_t ox = 0u;
          uint32_t total_w = 0u;
          for (const ir::IrExprPtr& p : node.parts) {
            const Fast4Val pv = EvalFast4ExprImpl<HasForce>(ctx, *p);
            if (pv.width >= 64u) {
              ov = pv.val;
              ox = pv.xz;
            } else {
              const uint64_t pm = Fast4Mask64(pv.width);
              ov = (ov << pv.width) | (pv.val & pm);
              ox = (ox << pv.width) | (pv.xz & pm);
            }
            total_w += pv.width;
          }
          return MakeFast4(ov, ox, std::max<uint32_t>(1u, total_w), false);
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          uint64_t uv = 0u;
          uint64_t ux = 0u;
          uint32_t unit_w = 0u;
          for (const ir::IrExprPtr& p : node.parts) {
            const Fast4Val pv = EvalFast4ExprImpl<HasForce>(ctx, *p);
            if (pv.width >= 64u) {
              uv = pv.val;
              ux = pv.xz;
            } else {
              const uint64_t pm = Fast4Mask64(pv.width);
              uv = (uv << pv.width) | (pv.val & pm);
              ux = (ux << pv.width) | (pv.xz & pm);
            }
            unit_w += pv.width;
          }
          uint64_t ov = 0u;
          uint64_t ox = 0u;
          const uint64_t um = Fast4Mask64(unit_w);
          for (uint32_t k = 0u; k < node.count; ++k) {
            ov = (unit_w >= 64u) ? (uv & um) : ((ov << unit_w) | (uv & um));
            ox = (unit_w >= 64u) ? (ux & um) : ((ox << unit_w) | (ux & um));
          }
          return MakeFast4(ov, ox, std::max<uint32_t>(1u, unit_w * node.count), false);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::optional<uint32_t> hint =
              (!node.self_determined_operand && node.target_width > 0u)
                  ? std::optional<uint32_t>(node.target_width)
                  : std::nullopt;
          Fast4Val op = EvalFast4ExprImpl<HasForce>(ctx, *node.operand, hint, std::nullopt);
          const uint32_t tw = (node.target_width > 0u) ? node.target_width : op.width;
          op = ResizeForAssignFast4(op, tw, node.target_signed.value_or(op.is_signed));
          if (node.to_two_state) {
            op.val &= ~op.xz;
            op.xz = 0u;
          }
          return op;
        } else {
          return MakeAllXFast4(1u, false);
        }
      },
      expr.node);
}

template <bool HasForce>
std::optional<ClippedSlice> ResolveFast4LvalSlice(const Fast4ReadView& rv,
                                                  const ir::BitSliceTarget& leaf,
                                                  uint32_t target_width) noexcept {
  if (leaf.parent == nullptr && leaf.lsb_expr != nullptr) {
    const Fast4Val iv = EvalFast4ExprImpl<HasForce>(rv, *leaf.lsb_expr);
    if (!Fast4IsKnown(iv)) return std::nullopt;
    const int64_t off =
        iv.is_signed ? Fast4SignExtend64(iv.val, iv.width) : static_cast<int64_t>(iv.val);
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
void WriteFast4Lval(Fast4EvalCtx& ctx, const ir::IrLvalue& lval, const Fast4Val& rv,
                    bool non_blocking) {
  const Fast4ReadView rv_view = ctx.ReadView();
  if (const auto* sl = std::get_if<ir::SignalLval>(&lval.target); sl != nullptr) {
    const SignalId rs = ir::ResolveTemplateSignal(sl->signal, ctx.sig_map);
    const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
    const bool use_narrow = (ctx.narrow_log != nullptr) && !ctx.warn_two_state;
    if (!sl->slice.has_value()) {
      const Fast4Val sized_v = ResizeForAssignFast4(rv, lay.width, lay.is_signed);
      if (non_blocking) {
        if (use_narrow) {
          ctx.narrow_log->narrow_nba_writes.push_back(NarrowWrite64{
              .sig = rs,
              .driver = ctx.pid,
              .val = sized_v.val,
              .xz = sized_v.xz,
              .width = static_cast<uint8_t>(lay.width),
              .is_signed = lay.is_signed ? uint8_t{1u} : uint8_t{0u},
              .slice_lsb = 0u,
              .slice_width = 0u,
          });
        } else {
          const Logic4 packed = PackFast4ToLogic4(
              (!lay.four_state && !Fast4IsKnown(rv) && Fast4IsKnown(sized_v)) ? rv : sized_v);
          ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
              .proc = ctx.pid, .sig = rs, .slice_lsb = std::nullopt, .slice_width = 0u, .value = packed});
        }
      } else {
        uint64_t ov_v = sized_v.val;
        uint64_t ov_x = sized_v.xz;
        if (!lay.four_state) {
          ov_v &= ~ov_x;
          ov_x = 0u;
        }
        ctx.PutOverlay(rs, ov_v, ov_x);
        if (use_narrow) {
          ctx.narrow_log->narrow_blocking_writes.push_back(NarrowWrite64{
              .sig = rs,
              .driver = ctx.pid,
              .val = sized_v.val,
              .xz = sized_v.xz,
              .width = static_cast<uint8_t>(lay.width),
              .is_signed = lay.is_signed ? uint8_t{1u} : uint8_t{0u},
              .slice_lsb = 0u,
              .slice_width = 0u,
          });
        } else {
          const Logic4 packed = PackFast4ToLogic4(
              (!lay.four_state && !Fast4IsKnown(rv) && Fast4IsKnown(sized_v)) ? rv : sized_v);
          ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
              .proc = ctx.pid, .sig = rs, .slice_lsb = std::nullopt, .slice_width = 0u, .value = packed});
        }
      }
      return;
    }
    const auto cl = ResolveFast4LvalSlice<HasForce>(rv_view, *sl->slice, lay.width);
    if (!cl.has_value()) return;
    const Fast4Val sized = ResizeFast4(rv, sl->slice->width, false);
    const uint64_t wm = Fast4Mask64(cl->write_width);
    const uint64_t sv = (sized.val >> cl->src_bit_offset) & wm;
    const uint64_t sx = (sized.xz >> cl->src_bit_offset) & wm;
    if (non_blocking) {
      if (use_narrow) {
        ctx.narrow_log->narrow_nba_writes.push_back(NarrowWrite64{
            .sig = rs,
            .driver = ctx.pid,
            .val = sv,
            .xz = sx,
            .width = static_cast<uint8_t>(lay.width),
            .is_signed = lay.is_signed ? uint8_t{1u} : uint8_t{0u},
            .slice_lsb = static_cast<uint8_t>(cl->dst_bit_offset),
            .slice_width = static_cast<uint8_t>(cl->write_width),
        });
      } else {
        ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
            .proc = ctx.pid,
            .sig = rs,
            .slice_lsb = static_cast<int64_t>(cl->dst_bit_offset),
            .slice_width = cl->write_width,
            .value = PackFast4ToLogic4(MakeFast4(sv, sx, cl->write_width, false)),
        });
      }
    } else {
      const Fast4OverlayEntry* prev_ov = rv_view.FindOverlay(rs);
      StateBuffer::WordPair64 base = prev_ov != nullptr
                                         ? StateBuffer::WordPair64{prev_ov->val, prev_ov->xz}
                                         : ctx.state.ReadUnforcedU64Unchecked(rs);
      const uint64_t sm = wm << cl->dst_bit_offset;
      uint64_t nv = (base.val & ~sm) | (sv << cl->dst_bit_offset);
      uint64_t nx = (base.xz & ~sm) | (sx << cl->dst_bit_offset);
      if (!lay.four_state) {
        nv &= ~nx;
        nx = 0u;
      }
      ctx.PutOverlay(rs, nv, nx);
      if (use_narrow) {
        ctx.narrow_log->narrow_blocking_writes.push_back(NarrowWrite64{
            .sig = rs,
            .driver = ctx.pid,
            .val = sv,
            .xz = sx,
            .width = static_cast<uint8_t>(lay.width),
            .is_signed = lay.is_signed ? uint8_t{1u} : uint8_t{0u},
            .slice_lsb = static_cast<uint8_t>(cl->dst_bit_offset),
            .slice_width = static_cast<uint8_t>(cl->write_width),
        });
      } else {
        ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
            .proc = ctx.pid,
            .sig = rs,
            .slice_lsb = static_cast<int64_t>(cl->dst_bit_offset),
            .slice_width = cl->write_width,
            .value = PackFast4ToLogic4(MakeFast4(sv, sx, cl->write_width, false)),
        });
      }
    }
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lval.target);
             ll != nullptr && ctx.locals != nullptr && ll->slot < ctx.locals->size()) {
    if (!ll->slice.has_value()) {
      Fast4Val sized_v = ResizeForAssignFast4(rv, ll->width, ll->is_signed);
      if (!ll->four_state) {
        sized_v.val &= ~sized_v.xz;
        sized_v.xz = 0u;
      }
      (*ctx.locals)[ll->slot] = PackFast4ToLogic4(sized_v);
    } else if (const auto cl = ResolveFast4LvalSlice<HasForce>(rv_view, *ll->slice, ll->width);
               cl.has_value()) {
      Fast4Val cur = UnpackLogic4ToFast4((*ctx.locals)[ll->slot]);
      const Fast4Val sized = ResizeFast4(rv, ll->slice->width, false);
      const uint64_t wm = Fast4Mask64(cl->write_width);
      const uint64_t sm = wm << cl->dst_bit_offset;
      cur.val = (cur.val & ~sm) | (((sized.val >> cl->src_bit_offset) & wm) << cl->dst_bit_offset);
      cur.xz = (cur.xz & ~sm) | (((sized.xz >> cl->src_bit_offset) & wm) << cl->dst_bit_offset);
      if (!ll->four_state) {
        cur.val &= ~cur.xz;
        cur.xz = 0u;
      }
      (*ctx.locals)[ll->slot] = PackFast4ToLogic4(MakeFast4(cur.val, cur.xz, ll->width, ll->is_signed));
    }
  } else if (const auto* cat = std::get_if<ir::ConcatLval>(&lval.target); cat != nullptr) {
    const Fast4Val sized = ResizeFast4(rv, lval.width, false);
    uint32_t cursor = lval.width;
    for (const ir::IrLvalue& part : cat->parts) {
      cursor -= part.width;
      const uint64_t pm = Fast4Mask64(part.width);
      const Fast4Val pval = MakeFast4((sized.val >> cursor) & pm, (sized.xz >> cursor) & pm,
                                      part.width, part.is_signed);
      WriteFast4Lval<HasForce>(ctx, part, pval, non_blocking);
    }
  }
}

template <bool HasForce>
void EvalFast4Stmt(Fast4EvalCtx& ctx, const ir::IrStmt& stmt) {
  if (ctx.loop_broke || ctx.loop_continued || ctx.loop_limit_hit) return;
  const Fast4ReadView rv_view = ctx.ReadView();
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
              EvalFast4Stmt<HasForce>(ctx, *s);
              if (ctx.loop_broke || ctx.loop_continued || ctx.loop_limit_hit) return;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (Fast4IsTrue(EvalFast4ExprImpl<HasForce>(rv_view, *node.cond))) {
            if (node.then_branch != nullptr) EvalFast4Stmt<HasForce>(ctx, *node.then_branch);
          } else if (node.else_branch != nullptr) {
            EvalFast4Stmt<HasForce>(ctx, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const Fast4TypeInfo sel_info = InferFast4Type(rv_view, *node.selector);
          uint32_t ctx_w = sel_info.width;
          bool all_signed = sel_info.is_signed;
          for (const ir::CaseIrItem& item : node.items) {
            if (item.is_default) continue;
            for (const ir::IrExprPtr& pat : item.patterns) {
              const Fast4TypeInfo pi = InferFast4Type(rv_view, *pat);
              ctx_w = std::max(ctx_w, pi.width);
              all_signed = all_signed && pi.is_signed;
            }
          }
          const Fast4Val sel_raw =
              EvalFast4ExprImpl<HasForce>(rv_view, *node.selector, ctx_w, all_signed);
          const uint32_t cmp_w = std::max(ctx_w, sel_raw.width);
          const Fast4Val sel_cmp = ResizeFast4(sel_raw, cmp_w, all_signed);
          const ir::CaseIrItem* def_item = nullptr;
          for (const ir::CaseIrItem& item : node.items) {
            if (item.is_default) {
              def_item = &item;
              continue;
            }
            for (const ir::IrExprPtr& pat : item.patterns) {
              const Fast4Val pv_raw =
                  EvalFast4ExprImpl<HasForce>(rv_view, *pat, ctx_w, all_signed);
              const uint32_t pw = std::max(cmp_w, pv_raw.width);
              const Fast4Val s =
                  (pw == sel_cmp.width) ? sel_cmp : ResizeFast4(sel_cmp, pw, all_signed);
              const Fast4Val p = ResizeFast4(pv_raw, pw, all_signed);
              bool eq = false;
              if (node.kind == ir::IrCaseKind::kCase) {
                eq = (s.val == p.val) && (s.xz == p.xz);
              } else if (node.kind == ir::IrCaseKind::kCasez) {
                const uint64_t care = (~((s.val & s.xz) | (p.val & p.xz))) & Fast4Mask64(pw);
                eq = (((s.val ^ p.val) | (s.xz ^ p.xz)) & care) == 0u;
              } else {
                const uint64_t care = (~(s.xz | p.xz)) & Fast4Mask64(pw);
                eq = ((s.val ^ p.val) & care) == 0u;
              }
              if (eq) {
                if (item.body != nullptr) EvalFast4Stmt<HasForce>(ctx, *item.body);
                return;
              }
            }
          }
          if (def_item != nullptr && def_item->body != nullptr) {
            EvalFast4Stmt<HasForce>(ctx, *def_item->body);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& init : node.init) {
            if (init != nullptr) EvalFast4Stmt<HasForce>(ctx, *init);
            if (ctx.loop_limit_hit) return;
          }
          while (true) {
            const Fast4ReadView cur_view = ctx.ReadView();
            if (node.cond != nullptr &&
                !Fast4IsTrue(EvalFast4ExprImpl<HasForce>(cur_view, *node.cond))) {
              break;
            }
            if (++ctx.loop_iters > ctx.max_loop_iters) {
              ctx.loop_limit_hit = true;
              return;
            }
            if (node.body != nullptr) EvalFast4Stmt<HasForce>(ctx, *node.body);
            if (ctx.loop_limit_hit) return;
            if (ctx.loop_broke) {
              ctx.loop_broke = false;
              break;
            }
            ctx.loop_continued = false;
            for (const ir::IrStmtPtr& st : node.step) {
              if (st != nullptr) EvalFast4Stmt<HasForce>(ctx, *st);
              if (ctx.loop_limit_hit) return;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          const Fast4Val rv =
              EvalFast4ExprImpl<HasForce>(rv_view, *node.rhs, node.lhs.width, std::nullopt);
          WriteFast4Lval<HasForce>(ctx, node.lhs, rv, node.non_blocking);
        }
      },
      stmt.node);
}

}  // namespace

Fast4Val EvalFast4Expr(const ir::IrExpr* expr, const ir::SimDesign& design,
                       const StateBuffer& state, const DesignLayoutCertificate& cert,
                       const Fast4Context* ctx) noexcept {
  (void)design;
  if (expr == nullptr || !CertCoversSignalPlanes(cert, state)) {
    return MakeAllXFast4(1u, false);
  }
  const Fast4ReadView view{
      .state = state,
      .locals = (ctx != nullptr) ? ctx->locals : nullptr,
      .local_metas = (ctx != nullptr) ? ctx->local_metas : nullptr,
      .sig_map = (ctx != nullptr) ? ctx->sig_map : std::span<const SignalId>{},
      .sig_overlay = nullptr,
  };
  return state.HasAnyActiveForce() ? EvalFast4ExprImpl<true>(view, *expr)
                                   : EvalFast4ExprImpl<false>(view, *expr);
}

bool TryEvalFourStateFastPathProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                     const DesignLayoutCertificate& cert, bool is_eligible) {
  if (!is_eligible || !cert.valid || pctx.record_branches || pctx.record_cov ||
      pctx.xprop_mode != XPropMode::kOff) {
    return false;
  }
  Fast4EvalCtx fctx{
      .state = pctx.state,
      .locals = pctx.locals,
      .local_metas = pctx.local_metas,
      .sig_map = pctx.sig_map,
      .sig_overlay = {},
      .pid = proc.id,
      .log = pctx.log,
      .narrow_log = pctx.narrow_log,
      .loop_iters = 0u,
      .max_loop_iters = (pctx.max_loop_iters > 0u)
                            ? std::min<uint64_t>(pctx.max_loop_iters, kMaxFast4LoopIters)
                            : kMaxFast4LoopIters,
      .warn_two_state = pctx.warn_two_state,
  };
  const bool has_force = pctx.state.HasAnyActiveForce();
  const ir::IrExpr* cont_rhs = pctx.design.ProcessContRhs(proc);
  if (proc.kind == ir::SimProcessKind::kContinuousAssign && proc.cont_net_target.has_value() &&
      cont_rhs != nullptr) {
    const ir::NetDriverTarget& nt = *proc.cont_net_target;
    const Fast4ReadView rv_view = fctx.ReadView();
    const Fast4Val rv =
        has_force ? EvalFast4ExprImpl<true>(rv_view, *cont_rhs, nt.width, std::nullopt)
                  : EvalFast4ExprImpl<false>(rv_view, *cont_rhs, nt.width, std::nullopt);
    pctx.log.net_writes.push_back(SimWriteLog::NetDriverWrite{
        .proc = proc.id,
        .net = nt.net,
        .driver = nt.driver,
        .value = PackFast4ToLogic4(rv),
    });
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
  const size_t saved_nb =
      (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_blocking_writes.size() : 0u;
  const size_t saved_nn =
      (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_nba_writes.size() : 0u;
  std::vector<Logic4> saved_locals;
  if (pctx.locals != nullptr && !pctx.locals->empty()) {
    saved_locals = *pctx.locals;
  }
  if (!has_force) {
    EvalFast4Stmt<false>(fctx, *body);
  } else {
    EvalFast4Stmt<true>(fctx, *body);
  }
  if (fctx.loop_limit_hit) {
    pctx.log.direct_writes.resize(saved_direct);
    pctx.log.nba_sig_writes.resize(saved_nba);
    pctx.log.net_writes.resize(saved_net);
    if (pctx.narrow_log != nullptr) {
      pctx.narrow_log->narrow_blocking_writes.resize(saved_nb);
      pctx.narrow_log->narrow_nba_writes.resize(saved_nn);
    }
    if (pctx.locals != nullptr && !saved_locals.empty()) {
      *pctx.locals = std::move(saved_locals);
    }
    return false;
  }
  ++pctx.log.fastpath_evals;
  return true;
}

}  // namespace svpp::sim::detail
