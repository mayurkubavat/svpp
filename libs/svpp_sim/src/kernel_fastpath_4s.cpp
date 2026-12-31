// =============================================================================
// svpp_sim/src/kernel_fastpath_4s.cpp — Verified Check-Free 4-State <=64b Path
// =============================================================================
//
// Evaluates statically certified narrow (`<= 64`-bit) 4-state RTL cones
// (`PartitionPlan::four_state_narrow_cone_eligible`) directly in register-sized
// `(uint64_t val, uint64_t xz)` pairs using unchecked planar StateBuffer reads
// justified by `DesignLayoutCertificate` (including `word_count == WordCount(width)`).
// =============================================================================

/// @file kernel_fastpath_4s.cpp
/// @brief Certified check-free narrow (`<= 64`-bit) 4-state planar fast path for
///        combinational, continuous-assign, and FF cones.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_parallel_internal.hpp"

namespace svpp::sim::detail {

namespace {

struct Fast4TypeInfo {
  uint32_t width = 1;
  bool is_signed = false;
};

[[nodiscard]] constexpr uint64_t Mask64(uint32_t w) noexcept { return Fast4Mask64(w); }
[[nodiscard]] constexpr bool IsKnown4(const Fast4Val& v) noexcept { return Fast4IsKnown(v); }
[[nodiscard]] constexpr bool IsTrue4(const Fast4Val& v) noexcept { return Fast4IsTrue(v); }
[[nodiscard]] constexpr Fast4Val Make4(uint64_t v, uint64_t x, uint32_t w, bool sg) noexcept {
  return MakeFast4(v, x, w, sg);
}
[[nodiscard]] constexpr Fast4Val MakeAllX4(uint32_t w, bool sg) noexcept {
  return MakeAllXFast4(w, sg);
}
[[nodiscard]] constexpr Fast4Val MakeFill4(uint32_t w, Bit4 bit, bool sg) noexcept {
  return MakeFillFast4(w, bit, sg);
}
[[nodiscard]] constexpr Fast4Val MakeBit4(Bit4 bit) noexcept { return MakeBitFast4(bit); }
[[nodiscard]] constexpr Fast4Val MakeBool4(bool b) noexcept { return MakeBoolFast4(b); }
[[nodiscard]] constexpr int64_t SignExtend64(uint64_t val, uint32_t width) noexcept {
  return Fast4SignExtend64(val, width);
}
[[nodiscard]] constexpr Fast4Val Resize4(const Fast4Val& v, uint32_t dst_w,
                                         bool target_signed) noexcept {
  return ResizeFast4(v, dst_w, target_signed);
}
[[nodiscard]] constexpr Fast4Val ResizeForAssign4(const Fast4Val& rhs, uint32_t target_w,
                                                  bool target_signed) noexcept {
  return ResizeForAssignFast4(rhs, target_w, target_signed);
}

[[nodiscard]] inline Logic4 PackFast4ToLogic4(const Fast4Val& v) {
  if (v.width <= 32u) {
    return Logic4::FromWordPair(v.width, v.is_signed, static_cast<uint32_t>(v.val),
                                static_cast<uint32_t>(v.xz));
  }
  const std::array<uint32_t, 2> vw{static_cast<uint32_t>(v.val),
                                   static_cast<uint32_t>(v.val >> 32u)};
  const std::array<uint32_t, 2> xw{static_cast<uint32_t>(v.xz), static_cast<uint32_t>(v.xz >> 32u)};
  return Logic4::FromPlanesSpan(v.width, v.is_signed, vw, xw);
}

[[nodiscard]] inline Fast4Val UnpackLogic4ToFast4(const Logic4& lv) noexcept {
  const uint32_t w = lv.Width();
  const auto vw = lv.ValWords();
  const auto xw = lv.XzWords();
  uint64_t v = vw.empty() ? 0u : static_cast<uint64_t>(vw[0]);
  uint64_t x = xw.empty() ? 0u : static_cast<uint64_t>(xw[0]);
  if (vw.size() >= 2u) {
    v |= static_cast<uint64_t>(vw[1]) << 32u;
  }
  if (xw.size() >= 2u) {
    x |= static_cast<uint64_t>(xw[1]) << 32u;
  }
  return Make4(v, x, w, lv.IsSigned());
}

[[nodiscard]] constexpr Fast4Val EvalUnarySelfDet4(ir::IrUnaryOp op, const Fast4Val& arg) noexcept {
  const uint64_t mask = Mask64(arg.width);
  const uint64_t v = arg.val & mask;
  const uint64_t x = arg.xz & mask;
  switch (op) {
    case ir::IrUnaryOp::kLogNot:
      return IsTrue4(arg) ? MakeBool4(false) : ((x != 0u) ? MakeBit4(Bit4::kX) : MakeBool4(true));
    case ir::IrUnaryOp::kRedAnd:
    case ir::IrUnaryOp::kRedNand:
      if (((~v & ~x) & mask) != 0u) {
        return MakeBool4(op == ir::IrUnaryOp::kRedNand);
      }
      return (x != 0u) ? MakeBit4(Bit4::kX) : MakeBool4(op == ir::IrUnaryOp::kRedAnd);
    case ir::IrUnaryOp::kRedOr:
    case ir::IrUnaryOp::kRedNor:
      if (((v & ~x) & mask) != 0u) {
        return MakeBool4(op == ir::IrUnaryOp::kRedOr);
      }
      return (x != 0u) ? MakeBit4(Bit4::kX) : MakeBool4(op == ir::IrUnaryOp::kRedNor);
    case ir::IrUnaryOp::kRedXor:
    case ir::IrUnaryOp::kRedXnor: {
      if (x != 0u) {
        return MakeBit4(Bit4::kX);
      }
      const bool odd = (std::popcount(v) & 1) != 0;
      return MakeBool4(op == ir::IrUnaryOp::kRedXor ? odd : !odd);
    }
    default:
      return MakeBit4(Bit4::kX);
  }
}

[[nodiscard]] constexpr Fast4Val EvalShift4(ir::IrBinaryOp op, const Fast4Val& lv,
                                            const Fast4Val& r, uint32_t eff_w, bool sg) noexcept {
  if (!IsKnown4(r)) {
    return MakeAllX4(eff_w, sg);
  }
  const uint64_t sh = r.val & Mask64(r.width);
  const uint64_t mask = Mask64(eff_w);
  if (sh >= eff_w) {
    if (op == ir::IrBinaryOp::kAShr && sg) {
      const bool mv = ((lv.val >> (eff_w - 1u)) & 1u) != 0u;
      const bool mx = ((lv.xz >> (eff_w - 1u)) & 1u) != 0u;
      return Make4(mv ? mask : 0u, mx ? mask : 0u, eff_w, true);
    }
    return Make4(0u, 0u, eff_w, sg);
  }
  if (sh == 0u) {
    return lv;
  }
  const auto sh32 = static_cast<uint32_t>(sh);
  if (op == ir::IrBinaryOp::kShl || op == ir::IrBinaryOp::kAShl) {
    return Make4(lv.val << sh32, lv.xz << sh32, eff_w, sg);
  }
  if (op == ir::IrBinaryOp::kShr || !sg) {
    return Make4(lv.val >> sh32, lv.xz >> sh32, eff_w, sg);
  }
  const uint64_t fill_mask = mask & ~(mask >> sh32);
  const bool mv = ((lv.val >> (eff_w - 1u)) & 1u) != 0u;
  const bool mx = ((lv.xz >> (eff_w - 1u)) & 1u) != 0u;
  return Make4((lv.val >> sh32) | (mv ? fill_mask : 0u), (lv.xz >> sh32) | (mx ? fill_mask : 0u),
               eff_w, true);
}

[[nodiscard]] constexpr Fast4Val EvalCmp4(ir::IrBinaryOp op, const Fast4Val& la, const Fast4Val& rb,
                                          uint32_t w, bool sg) noexcept {
  const uint64_t mask = Mask64(w);
  switch (op) {
    case ir::IrBinaryOp::kEq:
    case ir::IrBinaryOp::kNeq: {
      const uint64_t both_known = (~la.xz & ~rb.xz) & mask;
      if (((la.val ^ rb.val) & both_known) != 0u) {
        return MakeBool4(op == ir::IrBinaryOp::kNeq);
      }
      if (((la.xz | rb.xz) & mask) != 0u) {
        return MakeBit4(Bit4::kX);
      }
      return MakeBool4(op == ir::IrBinaryOp::kEq);
    }
    case ir::IrBinaryOp::kCaseEq:
    case ir::IrBinaryOp::kCaseNeq: {
      const bool eq = (la.val == rb.val) && (la.xz == rb.xz);
      return MakeBool4(op == ir::IrBinaryOp::kCaseEq ? eq : !eq);
    }
    case ir::IrBinaryOp::kWildEq:
    case ir::IrBinaryOp::kWildNeq: {
      const uint64_t care = (~rb.xz) & mask;
      if (((la.val ^ rb.val) & care & ~la.xz) != 0u) {
        return MakeBool4(op == ir::IrBinaryOp::kWildNeq);
      }
      if ((la.xz & care) != 0u) {
        return MakeBit4(Bit4::kX);
      }
      return MakeBool4(op == ir::IrBinaryOp::kWildEq);
    }
    case ir::IrBinaryOp::kLt:
    case ir::IrBinaryOp::kLe:
    case ir::IrBinaryOp::kGt:
    case ir::IrBinaryOp::kGe: {
      if (!IsKnown4(la) || !IsKnown4(rb)) {
        return MakeBit4(Bit4::kX);
      }
      int cmp = 0;
      if (sg) {
        const int64_t sa = SignExtend64(la.val, w);
        const int64_t sb = SignExtend64(rb.val, w);
        cmp = (sa < sb) ? -1 : ((sa > sb) ? 1 : 0);
      } else {
        cmp = (la.val < rb.val) ? -1 : ((la.val > rb.val) ? 1 : 0);
      }
      if (op == ir::IrBinaryOp::kLt) {
        return MakeBool4(cmp < 0);
      }
      if (op == ir::IrBinaryOp::kLe) {
        return MakeBool4(cmp <= 0);
      }
      return MakeBool4(op == ir::IrBinaryOp::kGt ? (cmp > 0) : (cmp >= 0));
    }
    default:
      return MakeBit4(Bit4::kX);
  }
}

[[nodiscard]] constexpr Fast4Val EvalArithBit4(ir::IrBinaryOp op, const Fast4Val& la,
                                               const Fast4Val& rb, uint32_t w, bool sg) noexcept {
  switch (op) {
    case ir::IrBinaryOp::kAdd:
      return (IsKnown4(la) && IsKnown4(rb)) ? Make4(la.val + rb.val, 0u, w, sg) : MakeAllX4(w, sg);
    case ir::IrBinaryOp::kSub:
      return (IsKnown4(la) && IsKnown4(rb)) ? Make4(la.val - rb.val, 0u, w, sg) : MakeAllX4(w, sg);
    case ir::IrBinaryOp::kMul:
      return (IsKnown4(la) && IsKnown4(rb)) ? Make4(la.val * rb.val, 0u, w, sg) : MakeAllX4(w, sg);
    case ir::IrBinaryOp::kBitAnd: {
      const uint64_t k0 = (~la.val & ~la.xz) | (~rb.val & ~rb.xz);
      const uint64_t k1 = (la.val & ~la.xz) & (rb.val & ~rb.xz);
      return Make4(k1, ~(k0 | k1), w, sg);
    }
    case ir::IrBinaryOp::kBitOr: {
      const uint64_t k1 = (la.val & ~la.xz) | (rb.val & ~rb.xz);
      const uint64_t k0 = (~la.val & ~la.xz) & (~rb.val & ~rb.xz);
      return Make4(k1, ~(k1 | k0), w, sg);
    }
    case ir::IrBinaryOp::kBitXor: {
      const uint64_t ox = la.xz | rb.xz;
      return Make4((la.val ^ rb.val) & ~ox, ox, w, sg);
    }
    case ir::IrBinaryOp::kBitXnor: {
      const uint64_t ox = la.xz | rb.xz;
      return Make4(~(la.val ^ rb.val) & ~ox, ox, w, sg);
    }
    default:
      return MakeAllX4(w, sg);
  }
}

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

struct Fast4EvalCtx {
  const StateBuffer& state;
  std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
  std::vector<Fast4OverlayEntry> sig_overlay;
  ProcessId pid = ProcessId::Invalid();
  SimWriteLog& log;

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
          for (const ir::IrExprPtr& p : node.parts) {
            sum += InferFast4Type(ctx, *p).width;
          }
          return {.width = std::max<uint32_t>(1u, sum), .is_signed = false};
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
            return MakeFill4(*ctx_width, node.fill_bit, false);
          }
          return UnpackLogic4ToFast4(node.value);
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.sig_map);
          const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
          if (const Fast4OverlayEntry* ov = ctx.FindOverlay(rs); ov != nullptr) {
            return Make4(ov->val, ov->xz, lay.width, lay.is_signed);
          }
          const StateBuffer::WordPair64 raw = HasForce ? ctx.state.ReadEffectiveU64Unchecked(rs)
                                                       : ctx.state.ReadUnforcedU64Unchecked(rs);
          return Make4(raw.val, raw.xz, lay.width, lay.is_signed);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return (ctx.locals != nullptr && node.slot < ctx.locals->size())
                     ? UnpackLogic4ToFast4((*ctx.locals)[node.slot])
                     : MakeAllX4(node.width, node.is_signed);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot) {
            const Fast4TypeInfo oi = InferFast4Type(ctx, *node.operand);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            const Fast4Val op = EvalFast4ExprImpl<HasForce>(ctx, *node.operand, w, sg);
            const uint32_t eff_w = std::max(w, op.width);
            const Fast4Val rv = Resize4(op, eff_w, sg);
            if (node.op == ir::IrUnaryOp::kPlus) {
              return rv;
            }
            if (node.op == ir::IrUnaryOp::kMinus) {
              return IsKnown4(rv) ? Make4(uint64_t{0} - rv.val, 0u, eff_w, sg)
                                  : MakeAllX4(eff_w, sg);
            }
            return Make4(~rv.val & ~rv.xz, rv.xz, eff_w, sg);
          }
          return EvalUnarySelfDet4(node.op, EvalFast4ExprImpl<HasForce>(ctx, *node.operand));
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          const bool is_logical =
              (node.op == ir::IrBinaryOp::kLogAnd || node.op == ir::IrBinaryOp::kLogOr ||
               node.op == ir::IrBinaryOp::kImplies || node.op == ir::IrBinaryOp::kIff);
          if (is_logical) {
            const Fast4Val l = EvalFast4ExprImpl<HasForce>(ctx, *node.lhs);
            const bool lt = IsTrue4(l);
            const bool lz = IsKnown4(l) && !lt;
            if (node.op == ir::IrBinaryOp::kLogAnd && lz) {
              return MakeBool4(false);
            }
            if (node.op == ir::IrBinaryOp::kLogOr && lt) {
              return MakeBool4(true);
            }
            if (node.op == ir::IrBinaryOp::kImplies && lz) {
              return MakeBool4(true);
            }
            const Fast4Val r = EvalFast4ExprImpl<HasForce>(ctx, *node.rhs);
            const bool rt = IsTrue4(r);
            const bool rz = IsKnown4(r) && !rt;
            if (node.op == ir::IrBinaryOp::kLogAnd) {
              return (lz || rz) ? MakeBool4(false)
                                : ((lt && rt) ? MakeBool4(true) : MakeBit4(Bit4::kX));
            }
            if (node.op == ir::IrBinaryOp::kLogOr) {
              return (lt || rt) ? MakeBool4(true)
                                : ((lz && rz) ? MakeBool4(false) : MakeBit4(Bit4::kX));
            }
            if (node.op == ir::IrBinaryOp::kImplies) {
              return (lz || rt) ? MakeBool4(true)
                                : ((lt && rz) ? MakeBool4(false) : MakeBit4(Bit4::kX));
            }
            return ((lt || IsKnown4(l)) && (rt || IsKnown4(r))) ? MakeBool4(lt == rt)
                                                                : MakeBit4(Bit4::kX);
          }
          if (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
              node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr) {
            const Fast4TypeInfo li = InferFast4Type(ctx, *node.lhs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            const Fast4Val l = EvalFast4ExprImpl<HasForce>(ctx, *node.lhs, w, sg);
            const Fast4Val r = EvalFast4ExprImpl<HasForce>(ctx, *node.rhs);
            const uint32_t eff_w = std::max(w, l.width);
            return EvalShift4(node.op, Resize4(l, eff_w, sg), r, eff_w, sg);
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
          const Fast4Val la = Resize4(EvalFast4ExprImpl<HasForce>(ctx, *node.lhs, w, sg), w, sg);
          const Fast4Val rb = Resize4(EvalFast4ExprImpl<HasForce>(ctx, *node.rhs, w, sg), w, sg);
          return is_cmp ? EvalCmp4(node.op, la, rb, w, sg) : EvalArithBit4(node.op, la, rb, w, sg);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const Fast4Val c = EvalFast4ExprImpl<HasForce>(ctx, *node.cond);
          const Fast4TypeInfo ti = InferFast4Type(ctx, *node.then_expr);
          const Fast4TypeInfo ei = InferFast4Type(ctx, *node.else_expr);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (IsTrue4(c) || IsKnown4(c)) {
            const Fast4Val res = EvalFast4ExprImpl<HasForce>(
                ctx, IsTrue4(c) ? *node.then_expr : *node.else_expr, w, sg);
            return Resize4(res, std::max(w, res.width), sg);
          }
          const Fast4Val tv = EvalFast4ExprImpl<HasForce>(ctx, *node.then_expr, w, sg);
          const Fast4Val ev = EvalFast4ExprImpl<HasForce>(ctx, *node.else_expr, w, sg);
          const uint32_t eff_w = std::max({w, tv.width, ev.width});
          const Fast4Val st = Resize4(tv, eff_w, sg);
          const Fast4Val se = Resize4(ev, eff_w, sg);
          const uint64_t same_known = (~st.xz & ~se.xz) & ~(st.val ^ se.val);
          return Make4(st.val & same_known, ~same_known, eff_w, sg);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          int64_t raw_idx = 0;
          if (node.lsb_expr != nullptr) {
            const Fast4Val idx = EvalFast4ExprImpl<HasForce>(ctx, *node.lsb_expr);
            if (!IsKnown4(idx)) {
              return node.four_state ? MakeAllX4(node.width, node.result_signed)
                                     : Make4(0u, 0u, node.width, node.result_signed);
            }
            raw_idx =
                idx.is_signed ? SignExtend64(idx.val, idx.width) : static_cast<int64_t>(idx.val);
          }
          const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(node.index_offset));
          const int64_t phys_lsb =
              node.raw_zero_based
                  ? adj
                  : (node.base_descending ? SubI64Wrap(adj, static_cast<int64_t>(node.base_lsb))
                                          : SubI64Wrap(static_cast<int64_t>(node.base_lsb), adj));
          const Fast4Val base = EvalFast4ExprImpl<HasForce>(ctx, *node.base);
          Fast4Val out = node.four_state ? MakeAllX4(node.width, node.result_signed)
                                         : Make4(0u, 0u, node.width, node.result_signed);
          if (const auto cl =
                  ClipSliceWrite(phys_lsb, node.width, 0, static_cast<int64_t>(base.width));
              cl.has_value()) {
            const uint64_t wm = Mask64(cl->write_width);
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
              const uint64_t pm = Mask64(pv.width);
              ov = (ov << pv.width) | (pv.val & pm);
              ox = (ox << pv.width) | (pv.xz & pm);
            }
            total_w += pv.width;
          }
          return Make4(ov, ox, std::max<uint32_t>(1u, total_w), false);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::optional<uint32_t> hint =
              (!node.self_determined_operand && node.target_width > 0u)
                  ? std::optional<uint32_t>(node.target_width)
                  : std::nullopt;
          Fast4Val op = EvalFast4ExprImpl<HasForce>(ctx, *node.operand, hint, std::nullopt);
          const uint32_t tw = (node.target_width > 0u) ? node.target_width : op.width;
          op = ResizeForAssign4(op, tw, node.target_signed.value_or(op.is_signed));
          if (node.to_two_state) {
            op.val &= ~op.xz;
            op.xz = 0u;
          }
          return op;
        } else {
          return MakeAllX4(1u, false);
        }
      },
      expr.node);
}

template <bool HasForce>
void EvalFast4Stmt(Fast4EvalCtx& ctx, const ir::IrStmt& stmt) {
  const Fast4ReadView rv_view = ctx.ReadView();
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              EvalFast4Stmt<HasForce>(ctx, *s);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (IsTrue4(EvalFast4ExprImpl<HasForce>(rv_view, *node.cond))) {
            if (node.then_branch != nullptr) {
              EvalFast4Stmt<HasForce>(ctx, *node.then_branch);
            }
          } else if (node.else_branch != nullptr) {
            EvalFast4Stmt<HasForce>(ctx, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const Fast4TypeInfo sel_info = InferFast4Type(rv_view, *node.selector);
          uint32_t ctx_w = sel_info.width;
          bool all_signed = sel_info.is_signed;
          for (const ir::CaseIrItem& item : node.items) {
            if (item.is_default) {
              continue;
            }
            for (const ir::IrExprPtr& pat : item.patterns) {
              const Fast4TypeInfo pi = InferFast4Type(rv_view, *pat);
              ctx_w = std::max(ctx_w, pi.width);
              all_signed = all_signed && pi.is_signed;
            }
          }
          const Fast4Val sel_raw =
              EvalFast4ExprImpl<HasForce>(rv_view, *node.selector, ctx_w, all_signed);
          const uint32_t cmp_w = std::max(ctx_w, sel_raw.width);
          const Fast4Val sel_cmp = Resize4(sel_raw, cmp_w, all_signed);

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
              const Fast4Val s = (pw == sel_cmp.width) ? sel_cmp : Resize4(sel_cmp, pw, all_signed);
              const Fast4Val p = Resize4(pv_raw, pw, all_signed);
              bool eq = false;
              if (node.kind == ir::IrCaseKind::kCase) {
                eq = (s.val == p.val) && (s.xz == p.xz);
              } else if (node.kind == ir::IrCaseKind::kCasez) {
                const uint64_t care = (~((s.val & s.xz) | (p.val & p.xz))) & Mask64(pw);
                eq = (((s.val ^ p.val) | (s.xz ^ p.xz)) & care) == 0u;
              } else {
                const uint64_t care = (~(s.xz | p.xz)) & Mask64(pw);
                eq = ((s.val ^ p.val) & care) == 0u;
              }
              if (eq) {
                if (item.body != nullptr) {
                  EvalFast4Stmt<HasForce>(ctx, *item.body);
                }
                return;
              }
            }
          }
          if (def_item != nullptr && def_item->body != nullptr) {
            EvalFast4Stmt<HasForce>(ctx, *def_item->body);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          const Fast4Val rv =
              EvalFast4ExprImpl<HasForce>(rv_view, *node.rhs, node.lhs.width, std::nullopt);
          if (const auto* sl = std::get_if<ir::SignalLval>(&node.lhs.target); sl != nullptr) {
            const SignalId rs = ir::ResolveTemplateSignal(sl->signal, ctx.sig_map);
            const SignalLayout& lay = ctx.state.LayoutUnchecked(rs);
            const Fast4Val final_v = ResizeForAssign4(rv, lay.width, lay.is_signed);
            const Logic4 packed = PackFast4ToLogic4(
                (!lay.four_state && !IsKnown4(rv) && IsKnown4(final_v)) ? rv : final_v);
            if (node.non_blocking) {
              ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
                  .proc = ctx.pid,
                  .sig = rs,
                  .slice_lsb = std::nullopt,
                  .slice_width = 0u,
                  .value = packed,
              });
            } else {
              uint64_t ov_v = final_v.val;
              uint64_t ov_x = final_v.xz;
              if (!lay.four_state) {
                ov_v &= ~ov_x;
                ov_x = 0u;
              }
              if constexpr (HasForce) {
                const StateBuffer::WordPair64 bl =
                    ctx.state.BlendForcedU64Unchecked(rs, ov_v, ov_x);
                ov_v = bl.val;
                ov_x = bl.xz;
              }
              ctx.PutOverlay(rs, ov_v, ov_x);
              ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
                  .proc = ctx.pid,
                  .sig = rs,
                  .slice_lsb = std::nullopt,
                  .slice_width = 0u,
                  .value = packed,
              });
            }
          } else if (const auto* ll = std::get_if<ir::LocalLval>(&node.lhs.target);
                     ll != nullptr && ctx.locals != nullptr && ll->slot < ctx.locals->size()) {
            Fast4Val final_v = ResizeForAssign4(rv, ll->width, ll->is_signed);
            if (!ll->four_state) {
              final_v.val &= ~final_v.xz;
              final_v.xz = 0u;
            }
            (*ctx.locals)[ll->slot] = PackFast4ToLogic4(final_v);
          }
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
    return MakeAllX4(1u, false);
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
  if (body == nullptr) {
    return false;
  }
  if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&body->node); ew != nullptr) {
    body = ew->body.get();
    if (body == nullptr) {
      return false;
    }
  }
  if (!has_force) {
    EvalFast4Stmt<false>(fctx, *body);
  } else {
    EvalFast4Stmt<true>(fctx, *body);
  }
  ++pctx.log.fastpath_evals;
  return true;
}

}  // namespace svpp::sim::detail
