// =============================================================================
// svpp_sim/src/kernel_fastpath.cpp — Verified Check-Free Planar Fast Path
// =============================================================================
//
// Evaluates statically certified 1-word (<=32b) 2-state, force-free RTL cones
// (`PartitionPlan::two_state_cone_eligible`) using unchecked planar StateBuffer
// accessors (`ReadTwoStateUnforcedWordUnchecked`, `DepositTwoStateUnforcedWordUnchecked`)
// justified by `DesignLayoutCertificate` (matching `KernelSafety.layoutCertValid`).
// =============================================================================

/// @file kernel_fastpath.cpp
/// @brief Certified check-free 1-word (<=32-bit) 2-state planar fast path for combinational/FF
/// cones.

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_parallel_internal.hpp"

namespace svpp::sim::detail {

namespace {

struct FastVal {
  uint32_t val = 0;
  uint32_t width = 1;
  bool is_signed = false;
};

struct FastTypeInfo {
  uint32_t width = 1;
  bool is_signed = false;
};

[[nodiscard]] constexpr uint32_t Mask32(uint32_t width) noexcept {
  return (width >= 32u) ? 0xFFFF'FFFFu : ((width == 0u) ? 0u : ((uint32_t{1} << width) - 1u));
}

[[nodiscard]] constexpr int32_t SignExtend32(uint32_t val, uint32_t width) noexcept {
  const uint32_t masked = val & Mask32(width);
  if (width == 0u || width >= 32u) {
    return static_cast<int32_t>(masked);
  }
  const uint32_t sign_bit = uint32_t{1} << (width - 1u);
  if ((masked & sign_bit) != 0u) {
    return static_cast<int32_t>(masked | ~Mask32(width));
  }
  return static_cast<int32_t>(masked);
}

[[nodiscard]] constexpr uint32_t ResizeBits32(uint32_t val, uint32_t src_w, uint32_t dst_w,
                                              bool sign_extend) noexcept {
  const uint32_t masked_src = val & Mask32(src_w);
  if (dst_w <= src_w) {
    return masked_src & Mask32(dst_w);
  }
  if (sign_extend && src_w > 0u && src_w < 32u) {
    const uint32_t sign_bit = uint32_t{1} << (src_w - 1u);
    if ((masked_src & sign_bit) != 0u) {
      return (masked_src | ~Mask32(src_w)) & Mask32(dst_w);
    }
  }
  return masked_src & Mask32(dst_w);
}

struct FastOverlayEntry {
  SignalId sig = SignalId::Invalid();
  uint32_t val = 0;
};

struct FastEvalCtx {
  const ir::SimDesign& design;
  const StateBuffer& state;
  std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
  std::vector<FastOverlayEntry> sig_overlay;
  ProcessId pid = ProcessId::Invalid();
  bool ff_nba_mode = false;
  SimWriteLog& log;
  NarrowWriteLog* narrow_log = nullptr;

  [[nodiscard]] std::optional<uint32_t> FindOverlay(SignalId sig) const noexcept {
    for (size_t i = sig_overlay.size(); i-- > 0;) {
      if (sig_overlay[i].sig == sig) {
        return sig_overlay[i].val;
      }
    }
    return std::nullopt;
  }

  void PutOverlay(SignalId sig, uint32_t val) {
    for (FastOverlayEntry& e : sig_overlay) {
      if (e.sig == sig) {
        e.val = val;
        return;
      }
    }
    sig_overlay.push_back(FastOverlayEntry{.sig = sig, .val = val});
  }
};

FastTypeInfo InferFastType(const FastEvalCtx& ctx, const ir::IrExpr& expr) noexcept {
  if (expr.cached_width > 0u) {
    return {.width = expr.cached_width, .is_signed = expr.cached_signed};
  }
  return std::visit(
      [&](const auto& node) -> FastTypeInfo {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return {.width = node.value.Width(), .is_signed = node.value.IsSigned()};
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
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot) {
            return InferFastType(ctx, *node.operand);
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          switch (node.op) {
            case ir::IrBinaryOp::kLogAnd:
            case ir::IrBinaryOp::kLogOr:
            case ir::IrBinaryOp::kEq:
            case ir::IrBinaryOp::kNeq:
            case ir::IrBinaryOp::kCaseEq:
            case ir::IrBinaryOp::kCaseNeq:
            case ir::IrBinaryOp::kLt:
            case ir::IrBinaryOp::kLe:
            case ir::IrBinaryOp::kGt:
            case ir::IrBinaryOp::kGe:
              return {.width = 1u, .is_signed = false};
            case ir::IrBinaryOp::kShl:
            case ir::IrBinaryOp::kShr:
            case ir::IrBinaryOp::kAShl:
            case ir::IrBinaryOp::kAShr:
              return InferFastType(ctx, *node.lhs);
            default: {
              const FastTypeInfo li = InferFastType(ctx, *node.lhs);
              const FastTypeInfo ri = InferFastType(ctx, *node.rhs);
              return {.width = std::max(li.width, ri.width),
                      .is_signed = li.is_signed && ri.is_signed};
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const FastTypeInfo ti = InferFastType(ctx, *node.then_expr);
          const FastTypeInfo ei = InferFastType(ctx, *node.else_expr);
          return {.width = std::max(ti.width, ei.width), .is_signed = ti.is_signed && ei.is_signed};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const FastTypeInfo inner = InferFastType(ctx, *node.operand);
          return {.width = node.target_width > 0u ? node.target_width : inner.width,
                  .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else {
          return {.width = 32u, .is_signed = false};
        }
      },
      expr.node);
}

template <bool HasForce>
FastVal EvalFastExpr(const FastEvalCtx& ctx, const ir::IrExpr& expr,
                     std::optional<uint32_t> ctx_width = std::nullopt,
                     std::optional<bool> ctx_signed = std::nullopt) noexcept {
  return std::visit(
      [&](const auto& node) -> FastVal {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          const uint32_t w = node.value.Width();
          const uint32_t v = node.value.ValWords().empty() ? 0u : node.value.ValWords()[0];
          return {.val = v & Mask32(w), .width = w, .is_signed = node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.sig_map);
          const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
          if (!ctx.sig_overlay.empty()) {
            if (const auto ov = ctx.FindOverlay(rs); ov.has_value()) {
              return {
                  .val = *ov & Mask32(lay.width), .width = lay.width, .is_signed = lay.is_signed};
            }
          }
          const uint32_t raw = HasForce ? ctx.state.ReadTwoStateEffectiveWordUnchecked(rs)
                                        : ctx.state.ReadTwoStateUnforcedWordUnchecked(rs);
          return {.val = raw & Mask32(lay.width), .width = lay.width, .is_signed = lay.is_signed};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (ctx.locals != nullptr && node.slot < ctx.locals->size()) {
            const Logic4& lv = (*ctx.locals)[node.slot];
            const uint32_t w = lv.Width();
            const uint32_t v = lv.ValWords().empty() ? 0u : lv.ValWords()[0];
            return {.val = v & Mask32(w), .width = w, .is_signed = lv.IsSigned()};
          }
          return {.val = 0u, .width = node.width, .is_signed = node.is_signed};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          const bool ctx_det =
              (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
               node.op == ir::IrUnaryOp::kBitNot);
          if (ctx_det) {
            const FastTypeInfo oi = InferFastType(ctx, *node.operand);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            const FastVal op = EvalFastExpr<HasForce>(ctx, *node.operand, w, sg);
            const uint32_t eff_w = std::max(w, op.width);
            const uint32_t rv = ResizeBits32(op.val, op.width, eff_w, op.is_signed && sg);
            const uint32_t mask = Mask32(eff_w);
            if (node.op == ir::IrUnaryOp::kPlus) {
              return {.val = rv & mask, .width = eff_w, .is_signed = sg};
            }
            if (node.op == ir::IrUnaryOp::kMinus) {
              return {.val = (0u - rv) & mask, .width = eff_w, .is_signed = sg};
            }
            return {.val = (~rv) & mask, .width = eff_w, .is_signed = sg};
          }
          const FastVal op = EvalFastExpr<HasForce>(ctx, *node.operand);
          const uint32_t mask = Mask32(op.width);
          const uint32_t v = op.val & mask;
          uint32_t b = 0u;
          switch (node.op) {
            case ir::IrUnaryOp::kLogNot:
              b = (v == 0u) ? 1u : 0u;
              break;
            case ir::IrUnaryOp::kRedAnd:
              b = (v == mask) ? 1u : 0u;
              break;
            case ir::IrUnaryOp::kRedNand:
              b = (v != mask) ? 1u : 0u;
              break;
            case ir::IrUnaryOp::kRedOr:
              b = (v != 0u) ? 1u : 0u;
              break;
            case ir::IrUnaryOp::kRedNor:
              b = (v == 0u) ? 1u : 0u;
              break;
            case ir::IrUnaryOp::kRedXor:
              b = static_cast<uint32_t>(std::popcount(v)) & 1u;
              break;
            case ir::IrUnaryOp::kRedXnor:
              b = (static_cast<uint32_t>(std::popcount(v)) & 1u) ^ 1u;
              break;
            default:
              b = 0u;
              break;
          }
          return {.val = b, .width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.op == ir::IrBinaryOp::kLogAnd || node.op == ir::IrBinaryOp::kLogOr) {
            const FastVal l = EvalFastExpr<HasForce>(ctx, *node.lhs);
            const bool lt = (l.val & Mask32(l.width)) != 0u;
            if (node.op == ir::IrBinaryOp::kLogAnd && !lt) {
              return {.val = 0u, .width = 1u, .is_signed = false};
            }
            if (node.op == ir::IrBinaryOp::kLogOr && lt) {
              return {.val = 1u, .width = 1u, .is_signed = false};
            }
            const FastVal r = EvalFastExpr<HasForce>(ctx, *node.rhs);
            const bool rt = (r.val & Mask32(r.width)) != 0u;
            const bool res = (node.op == ir::IrBinaryOp::kLogAnd) ? (lt && rt) : (lt || rt);
            return {.val = res ? 1u : 0u, .width = 1u, .is_signed = false};
          }
          const bool is_shift =
              (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
               node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr);
          if (is_shift) {
            const FastTypeInfo li = InferFastType(ctx, *node.lhs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            const FastVal l = EvalFastExpr<HasForce>(ctx, *node.lhs, w, sg);
            const FastVal r = EvalFastExpr<HasForce>(ctx, *node.rhs);
            const uint32_t eff_w = std::max(w, l.width);
            const uint32_t lv = ResizeBits32(l.val, l.width, eff_w, l.is_signed && sg);
            const uint32_t sh = r.val & Mask32(r.width);
            const uint32_t mask = Mask32(eff_w);
            uint32_t out_v = 0u;
            if (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kAShl) {
              out_v = (sh >= eff_w) ? 0u : ((lv << sh) & mask);
            } else if (node.op == ir::IrBinaryOp::kShr || !sg) {
              out_v = (sh >= eff_w) ? 0u : ((lv >> sh) & mask);
            } else {
              const uint32_t sign_bit = (lv >> (eff_w - 1u)) & 1u;
              if (sh >= eff_w) {
                out_v = (sign_bit != 0u) ? mask : 0u;
              } else {
                const uint32_t fill = (sign_bit != 0u) ? (mask & ~(mask >> sh)) : 0u;
                out_v = ((lv >> sh) | fill) & mask;
              }
            }
            return {.val = out_v, .width = eff_w, .is_signed = sg};
          }

          const bool is_cmp =
              (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
               node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq ||
               node.op == ir::IrBinaryOp::kLt || node.op == ir::IrBinaryOp::kLe ||
               node.op == ir::IrBinaryOp::kGt || node.op == ir::IrBinaryOp::kGe);
          const FastTypeInfo li = InferFastType(ctx, *node.lhs);
          const FastTypeInfo ri = InferFastType(ctx, *node.rhs);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          const FastVal l = EvalFastExpr<HasForce>(ctx, *node.lhs, w, sg);
          const FastVal r = EvalFastExpr<HasForce>(ctx, *node.rhs, w, sg);
          const uint32_t lv = ResizeBits32(l.val, l.width, w, l.is_signed && sg);
          const uint32_t rv = ResizeBits32(r.val, r.width, w, r.is_signed && sg);
          const uint32_t mask = Mask32(w);
          if (is_cmp) {
            bool res = false;
            switch (node.op) {
              case ir::IrBinaryOp::kEq:
              case ir::IrBinaryOp::kCaseEq:
                res = (lv == rv);
                break;
              case ir::IrBinaryOp::kNeq:
              case ir::IrBinaryOp::kCaseNeq:
                res = (lv != rv);
                break;
              case ir::IrBinaryOp::kLt:
                res = sg ? (SignExtend32(lv, w) < SignExtend32(rv, w)) : (lv < rv);
                break;
              case ir::IrBinaryOp::kLe:
                res = sg ? (SignExtend32(lv, w) <= SignExtend32(rv, w)) : (lv <= rv);
                break;
              case ir::IrBinaryOp::kGt:
                res = sg ? (SignExtend32(lv, w) > SignExtend32(rv, w)) : (lv > rv);
                break;
              case ir::IrBinaryOp::kGe:
                res = sg ? (SignExtend32(lv, w) >= SignExtend32(rv, w)) : (lv >= rv);
                break;
              default:
                break;
            }
            return {.val = res ? 1u : 0u, .width = 1u, .is_signed = false};
          }
          uint32_t out_v = 0u;
          switch (node.op) {
            case ir::IrBinaryOp::kAdd:
              out_v = (lv + rv) & mask;
              break;
            case ir::IrBinaryOp::kSub:
              out_v = (lv - rv) & mask;
              break;
            case ir::IrBinaryOp::kMul:
              out_v = static_cast<uint32_t>(static_cast<uint64_t>(lv) * static_cast<uint64_t>(rv)) &
                      mask;
              break;
            case ir::IrBinaryOp::kBitAnd:
              out_v = (lv & rv) & mask;
              break;
            case ir::IrBinaryOp::kBitOr:
              out_v = (lv | rv) & mask;
              break;
            case ir::IrBinaryOp::kBitXor:
              out_v = (lv ^ rv) & mask;
              break;
            case ir::IrBinaryOp::kBitXnor:
              out_v = (~(lv ^ rv)) & mask;
              break;
            default:
              break;
          }
          return {.val = out_v, .width = w, .is_signed = sg};
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const FastVal c = EvalFastExpr<HasForce>(ctx, *node.cond);
          const FastTypeInfo ti = InferFastType(ctx, *node.then_expr);
          const FastTypeInfo ei = InferFastType(ctx, *node.else_expr);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          const bool cond_true = (c.val & Mask32(c.width)) != 0u;
          const FastVal res =
              EvalFastExpr<HasForce>(ctx, cond_true ? *node.then_expr : *node.else_expr, w, sg);
          const uint32_t eff_w = std::max(w, res.width);
          return {.val = ResizeBits32(res.val, res.width, eff_w, res.is_signed && sg),
                  .width = eff_w,
                  .is_signed = sg};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::optional<uint32_t> hint =
              (!node.self_determined_operand && node.target_width > 0u)
                  ? std::optional<uint32_t>(node.target_width)
                  : std::nullopt;
          const FastVal inner = EvalFastExpr<HasForce>(ctx, *node.operand, hint, std::nullopt);
          const uint32_t dst_w = (node.target_width > 0u) ? node.target_width : inner.width;
          const bool dst_sg = node.target_signed.value_or(inner.is_signed);
          return {.val = ResizeBits32(inner.val, inner.width, dst_w, inner.is_signed),
                  .width = dst_w,
                  .is_signed = dst_sg};
        } else {
          return {.val = 0u, .width = 1u, .is_signed = false};
        }
      },
      expr.node);
}

template <bool HasForce>
void EvalFastStmt(FastEvalCtx& ctx, const ir::IrStmt& stmt) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              EvalFastStmt<HasForce>(ctx, *s);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          const FastVal c = EvalFastExpr<HasForce>(ctx, *node.cond);
          if ((c.val & Mask32(c.width)) != 0u) {
            if (node.then_branch != nullptr) {
              EvalFastStmt<HasForce>(ctx, *node.then_branch);
            }
          } else if (node.else_branch != nullptr) {
            EvalFastStmt<HasForce>(ctx, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          const uint32_t dst_w = node.lhs.width;
          const FastVal rv = EvalFastExpr<HasForce>(ctx, *node.rhs, dst_w, std::nullopt);
          const uint32_t final_bits = ResizeBits32(rv.val, rv.width, dst_w, rv.is_signed);

          if (const auto* sl = std::get_if<ir::SignalLval>(&node.lhs.target); sl != nullptr) {
            const SignalId rs = ir::ResolveTemplateSignal(sl->signal, ctx.sig_map);
            const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
            const uint32_t masked = final_bits & Mask32(lay.width);
            if (ctx.ff_nba_mode) {
              if (ctx.narrow_log != nullptr) {
                ctx.narrow_log->narrow_nba_writes.push_back(NarrowWrite64{
                    .sig = rs,
                    .driver = ctx.pid,
                    .val = static_cast<uint64_t>(masked),
                    .xz = 0u,
                    .width = static_cast<uint8_t>(lay.width),
                    .is_signed = lay.is_signed ? uint8_t{1u} : uint8_t{0u},
                    .slice_lsb = 0u,
                    .slice_width = 0u,
                });
              } else {
                ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
                    .proc = ctx.pid,
                    .sig = rs,
                    .slice_lsb = std::nullopt,
                    .slice_width = 0u,
                    .value = Logic4::FromWordPair(lay.width, lay.is_signed, masked, 0u),
                });
              }
            } else {
              const uint32_t ov_bits =
                  HasForce ? ctx.state.BlendForcedWordUnchecked(rs, masked) : masked;
              ctx.PutOverlay(rs, ov_bits);
              if (ctx.narrow_log != nullptr) {
                ctx.narrow_log->narrow_blocking_writes.push_back(NarrowWrite64{
                    .sig = rs,
                    .driver = ctx.pid,
                    .val = static_cast<uint64_t>(masked),
                    .xz = 0u,
                    .width = static_cast<uint8_t>(lay.width),
                    .is_signed = lay.is_signed ? uint8_t{1u} : uint8_t{0u},
                    .slice_lsb = 0u,
                    .slice_width = 0u,
                });
              } else {
                ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
                    .proc = ctx.pid,
                    .sig = rs,
                    .slice_lsb = std::nullopt,
                    .slice_width = 0u,
                    .value = Logic4::FromWordPair(lay.width, lay.is_signed, masked, 0u),
                });
              }
            }
          } else if (const auto* ll = std::get_if<ir::LocalLval>(&node.lhs.target);
                     ll != nullptr && ctx.locals != nullptr && ll->slot < ctx.locals->size()) {
            (*ctx.locals)[ll->slot] =
                Logic4::FromWordPair(ll->width, ll->is_signed, final_bits, 0u);
          }
        }
      },
      stmt.node);
}

}  // namespace

bool TryEvalTwoStateFastPathProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                    const DesignLayoutCertificate& cert, bool is_eligible) {
  if (!is_eligible || !cert.valid || pctx.record_branches || pctx.record_cov ||
      pctx.xprop_mode != XPropMode::kOff) {
    return false;
  }
  const ir::IrStmt* body = pctx.design.ProcessBody(proc);
  if (body == nullptr) {
    return false;
  }
  if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&body->node); ew != nullptr) {
    body = ew->body.get();
    if (body == nullptr) {
      return false;
    }
  }
  FastEvalCtx fctx{
      .design = pctx.design,
      .state = pctx.state,
      .locals = pctx.locals,
      .local_metas = pctx.local_metas,
      .sig_map = pctx.sig_map,
      .sig_overlay = {},
      .pid = proc.id,
      .ff_nba_mode = pctx.ff_nba_mode,
      .log = pctx.log,
      .narrow_log = pctx.narrow_log,
  };
  if (!pctx.state.HasAnyActiveForce()) {
    EvalFastStmt<false>(fctx, *body);
  } else {
    EvalFastStmt<true>(fctx, *body);
  }
  ++pctx.log.fastpath_evals;
  return true;
}

}  // namespace svpp::sim::detail
