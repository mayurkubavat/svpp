// =============================================================================
// svpp_sim/src/kernel_fastpath_4s.hpp — Shared <=64b 4-State Register Evaluator
// =============================================================================
//
// Exposes the statically certified narrow (`<= 64`-bit) 4-state register-pair
// expression evaluator (`Fast4Val`, `IsFast4PureExpr`, `EvalFast4Expr`,
// `Fast4IsTrue`) shared between RTL fast-path cones (`kernel_fastpath_4s.cpp`)
// and concurrent SVA fast-path / parallel evaluation (`kernel_sva_fastpath.cpp`).
// =============================================================================

/// @file kernel_fastpath_4s.hpp
/// @brief Shared narrow (`<= 64`-bit) 4-state expression certification and
///        register-pair evaluation helpers.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <type_traits>
#include <variant>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim::detail {

/// Compile-time alternative index of type @p T inside `std::variant` @p Variant.
template <typename T, typename Variant>
struct VariantIndex;

template <typename T, typename... Ts>
struct VariantIndex<T, std::variant<Ts...>> {
  static constexpr size_t value = []() constexpr {
    constexpr std::array<bool, sizeof...(Ts)> kMatch{std::is_same_v<T, Ts>...};
    for (size_t i = 0u; i < kMatch.size(); ++i) {
      if (kMatch[i]) {
        return i;
      }
    }
    return kMatch.size();
  }();
  static_assert(value < sizeof...(Ts), "T is not an alternative of Variant");
};

/// Compile-time index of expression node @p T inside `ir::IrExprVariant`.
template <typename T>
inline constexpr size_t kExprIdx = VariantIndex<T, ir::IrExprVariant>::value;

/// Register-sized 4-state packed value (`<= 64` bits) in planar `(val, xz)` encoding.
struct Fast4Val {
  uint64_t val = 0;
  uint64_t xz = 0;
  uint32_t width = 1;
  bool is_signed = false;
};

/// Optional read-only local/template-signal binding context for `EvalFast4Expr`.
struct Fast4Context {
  const std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
};

/// Returns bitmask of the low @p w bits (`0` -> `0`, `>= 64` -> `~0ULL`).
[[nodiscard]] constexpr uint64_t Fast4Mask64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? uint64_t{0} : ((uint64_t{1} << w) - 1u));
}

/// Returns true iff every bit of @p v is known (`0` or `1`, no `X`/`Z`).
[[nodiscard]] constexpr bool Fast4IsKnown(const Fast4Val& v) noexcept {
  return v.xz == 0u;
}

/// IEEE 1800-2023 truthiness matching `Logic4::IsTrue()` (at least one known `1` bit).
[[nodiscard]] constexpr bool Fast4IsTrue(const Fast4Val& v) noexcept {
  return (v.val & ~v.xz & Fast4Mask64(v.width)) != 0u;
}

/// Constructs a width-masked `Fast4Val`.
[[nodiscard]] constexpr Fast4Val MakeFast4(uint64_t v, uint64_t x, uint32_t w, bool sg) noexcept {
  const uint32_t ew = (w == 0u) ? 1u : w;
  const uint64_t m = Fast4Mask64(ew);
  return {.val = v & m, .xz = x & m, .width = ew, .is_signed = sg};
}

/// Constructs an all-`X` `Fast4Val` of width @p w.
[[nodiscard]] constexpr Fast4Val MakeAllXFast4(uint32_t w, bool sg) noexcept {
  const uint32_t ew = (w == 0u) ? 1u : w;
  return {.val = 0u, .xz = Fast4Mask64(ew), .width = ew, .is_signed = sg};
}

/// Constructs a `Fast4Val` filled with repeated @p bit across @p w bits.
[[nodiscard]] constexpr Fast4Val MakeFillFast4(uint32_t w, Bit4 bit, bool sg) noexcept {
  const uint32_t ew = (w == 0u) ? 1u : w;
  const uint64_t m = Fast4Mask64(ew);
  const uint64_t fv = (bit == Bit4::kOne || bit == Bit4::kZ) ? m : 0u;
  const uint64_t fx = (bit == Bit4::kX || bit == Bit4::kZ) ? m : 0u;
  return {.val = fv, .xz = fx, .width = ew, .is_signed = sg};
}

/// Constructs a 1-bit unsigned `Fast4Val` from @p bit.
[[nodiscard]] constexpr Fast4Val MakeBitFast4(Bit4 bit) noexcept {
  return MakeFillFast4(1u, bit, false);
}

/// Constructs a 1-bit unsigned known boolean `Fast4Val`.
[[nodiscard]] constexpr Fast4Val MakeBoolFast4(bool b) noexcept {
  return {.val = b ? 1u : 0u, .xz = 0u, .width = 1u, .is_signed = false};
}

/// Sign-extends the low @p width bits of @p val into a 64-bit signed integer.
[[nodiscard]] constexpr int64_t Fast4SignExtend64(uint64_t val, uint32_t width) noexcept {
  const uint64_t masked = val & Fast4Mask64(width);
  if (width == 0u || width >= 64u) {
    return static_cast<int64_t>(masked);
  }
  const uint64_t sign_bit = uint64_t{1} << (width - 1u);
  return static_cast<int64_t>(((masked & sign_bit) != 0u) ? (masked | ~Fast4Mask64(width))
                                                          : masked);
}

/// Resizes @p v to @p dst_w bits following IEEE 1800-2023 sign-extension rules.
[[nodiscard]] constexpr Fast4Val ResizeFast4(const Fast4Val& v, uint32_t dst_w,
                                             bool target_signed) noexcept {
  const uint32_t w = (dst_w == 0u) ? 1u : dst_w;
  const uint64_t dst_mask = Fast4Mask64(w);
  const uint64_t src_mask = Fast4Mask64(v.width);
  uint64_t nv = v.val & src_mask;
  uint64_t nx = v.xz & src_mask;
  if (w > v.width && v.is_signed && target_signed && v.width > 0u && v.width < 64u) {
    const uint64_t hi_mask = dst_mask & ~src_mask;
    if (((nv >> (v.width - 1u)) & 1u) != 0u) {
      nv |= hi_mask;
    }
    if (((nx >> (v.width - 1u)) & 1u) != 0u) {
      nx |= hi_mask;
    }
  }
  return {.val = nv & dst_mask, .xz = nx & dst_mask, .width = w, .is_signed = target_signed};
}

/// Resizes @p rhs for assignment to a target of width @p target_w and signedness @p target_signed.
[[nodiscard]] constexpr Fast4Val ResizeForAssignFast4(const Fast4Val& rhs, uint32_t target_w,
                                                      bool target_signed) noexcept {
  Fast4Val out = ResizeFast4(rhs, target_w, rhs.is_signed);
  out.is_signed = target_signed;
  return out;
}

/// Packs a `Fast4Val` (`<= 64`-bit) into a `Logic4`.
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

/// Unpacks a narrow (`<= 64`-bit) `Logic4` into a register-pair `Fast4Val`.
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
  return MakeFast4(v, x, w, lv.IsSigned());
}

/// Shared 4-state self-determined unary ALU (`!`, `&`, `~&`, `|`, `~|`, `^`, `~^`).
[[nodiscard]] constexpr Fast4Val EvalUnarySelfDetFast4(ir::IrUnaryOp op,
                                                       const Fast4Val& arg) noexcept {
  const uint64_t mask = Fast4Mask64(arg.width);
  const uint64_t v = arg.val & mask;
  const uint64_t x = arg.xz & mask;
  switch (op) {
    case ir::IrUnaryOp::kLogNot:
      return Fast4IsTrue(arg) ? MakeBoolFast4(false)
                              : ((x != 0u) ? MakeBitFast4(Bit4::kX) : MakeBoolFast4(true));
    case ir::IrUnaryOp::kRedAnd:
    case ir::IrUnaryOp::kRedNand:
      if (((~v & ~x) & mask) != 0u) {
        return MakeBoolFast4(op == ir::IrUnaryOp::kRedNand);
      }
      return (x != 0u) ? MakeBitFast4(Bit4::kX) : MakeBoolFast4(op == ir::IrUnaryOp::kRedAnd);
    case ir::IrUnaryOp::kRedOr:
    case ir::IrUnaryOp::kRedNor:
      if (((v & ~x) & mask) != 0u) {
        return MakeBoolFast4(op == ir::IrUnaryOp::kRedOr);
      }
      return (x != 0u) ? MakeBitFast4(Bit4::kX) : MakeBoolFast4(op == ir::IrUnaryOp::kRedNor);
    case ir::IrUnaryOp::kRedXor:
    case ir::IrUnaryOp::kRedXnor: {
      if (x != 0u) {
        return MakeBitFast4(Bit4::kX);
      }
      const bool odd = (std::popcount(v) & 1) != 0;
      return MakeBoolFast4(op == ir::IrUnaryOp::kRedXor ? odd : !odd);
    }
    default:
      return MakeBitFast4(Bit4::kX);
  }
}

/// Shared 4-state shift ALU (`<<`, `>>`, `<<<`, `>>>`).
[[nodiscard]] constexpr Fast4Val EvalShiftFast4(ir::IrBinaryOp op, const Fast4Val& lv,
                                                const Fast4Val& r, uint32_t eff_w,
                                                bool sg) noexcept {
  if (!Fast4IsKnown(r)) {
    return MakeAllXFast4(eff_w, sg);
  }
  const uint64_t sh = r.val & Fast4Mask64(r.width);
  const uint64_t mask = Fast4Mask64(eff_w);
  if (sh >= eff_w) {
    if (op == ir::IrBinaryOp::kAShr && sg) {
      const bool mv = ((lv.val >> (eff_w - 1u)) & 1u) != 0u;
      const bool mx = ((lv.xz >> (eff_w - 1u)) & 1u) != 0u;
      return MakeFast4(mv ? mask : 0u, mx ? mask : 0u, eff_w, true);
    }
    return MakeFast4(0u, 0u, eff_w, sg);
  }
  if (sh == 0u) {
    return lv;
  }
  const auto sh32 = static_cast<uint32_t>(sh);
  if (op == ir::IrBinaryOp::kShl || op == ir::IrBinaryOp::kAShl) {
    return MakeFast4(lv.val << sh32, lv.xz << sh32, eff_w, sg);
  }
  if (op == ir::IrBinaryOp::kShr || !sg) {
    return MakeFast4(lv.val >> sh32, lv.xz >> sh32, eff_w, sg);
  }
  const uint64_t fill_mask = mask & ~(mask >> sh32);
  const bool mv = ((lv.val >> (eff_w - 1u)) & 1u) != 0u;
  const bool mx = ((lv.xz >> (eff_w - 1u)) & 1u) != 0u;
  return MakeFast4((lv.val >> sh32) | (mv ? fill_mask : 0u),
                   (lv.xz >> sh32) | (mx ? fill_mask : 0u), eff_w, true);
}

/// Shared 4-state comparison ALU (`==`, `!=`, `===`, `!==`, `==?`, `!=?`, `<`, `<=`, `>`, `>=`).
[[nodiscard]] constexpr Fast4Val EvalCmpFast4(ir::IrBinaryOp op, const Fast4Val& la,
                                              const Fast4Val& rb, uint32_t w, bool sg) noexcept {
  const uint64_t mask = Fast4Mask64(w);
  switch (op) {
    case ir::IrBinaryOp::kEq:
    case ir::IrBinaryOp::kNeq: {
      const uint64_t both_known = (~la.xz & ~rb.xz) & mask;
      if (((la.val ^ rb.val) & both_known) != 0u) {
        return MakeBoolFast4(op == ir::IrBinaryOp::kNeq);
      }
      if (((la.xz | rb.xz) & mask) != 0u) {
        return MakeBitFast4(Bit4::kX);
      }
      return MakeBoolFast4(op == ir::IrBinaryOp::kEq);
    }
    case ir::IrBinaryOp::kCaseEq:
    case ir::IrBinaryOp::kCaseNeq: {
      const bool eq = (la.val == rb.val) && (la.xz == rb.xz);
      return MakeBoolFast4(op == ir::IrBinaryOp::kCaseEq ? eq : !eq);
    }
    case ir::IrBinaryOp::kWildEq:
    case ir::IrBinaryOp::kWildNeq: {
      const uint64_t care = (~rb.xz) & mask;
      if (((la.val ^ rb.val) & care & ~la.xz) != 0u) {
        return MakeBoolFast4(op == ir::IrBinaryOp::kWildNeq);
      }
      if ((la.xz & care) != 0u) {
        return MakeBitFast4(Bit4::kX);
      }
      return MakeBoolFast4(op == ir::IrBinaryOp::kWildEq);
    }
    case ir::IrBinaryOp::kLt:
    case ir::IrBinaryOp::kLe:
    case ir::IrBinaryOp::kGt:
    case ir::IrBinaryOp::kGe: {
      if (!Fast4IsKnown(la) || !Fast4IsKnown(rb)) {
        return MakeBitFast4(Bit4::kX);
      }
      int cmp = 0;
      if (sg) {
        const int64_t sa = Fast4SignExtend64(la.val, w);
        const int64_t sb = Fast4SignExtend64(rb.val, w);
        cmp = (sa < sb) ? -1 : ((sa > sb) ? 1 : 0);
      } else {
        cmp = (la.val < rb.val) ? -1 : ((la.val > rb.val) ? 1 : 0);
      }
      if (op == ir::IrBinaryOp::kLt) return MakeBoolFast4(cmp < 0);
      if (op == ir::IrBinaryOp::kLe) return MakeBoolFast4(cmp <= 0);
      return MakeBoolFast4(op == ir::IrBinaryOp::kGt ? (cmp > 0) : (cmp >= 0));
    }
    default:
      return MakeBitFast4(Bit4::kX);
  }
}

/// Shared 4-state arithmetic & bitwise ALU (`+`, `-`, `*`, `&`, `|`, `^`, `~^`).
[[nodiscard]] constexpr Fast4Val EvalArithBitFast4(ir::IrBinaryOp op, const Fast4Val& la,
                                                   const Fast4Val& rb, uint32_t w,
                                                   bool sg) noexcept {
  switch (op) {
    case ir::IrBinaryOp::kAdd:
      return (Fast4IsKnown(la) && Fast4IsKnown(rb)) ? MakeFast4(la.val + rb.val, 0u, w, sg)
                                                    : MakeAllXFast4(w, sg);
    case ir::IrBinaryOp::kSub:
      return (Fast4IsKnown(la) && Fast4IsKnown(rb)) ? MakeFast4(la.val - rb.val, 0u, w, sg)
                                                    : MakeAllXFast4(w, sg);
    case ir::IrBinaryOp::kMul:
      return (Fast4IsKnown(la) && Fast4IsKnown(rb)) ? MakeFast4(la.val * rb.val, 0u, w, sg)
                                                    : MakeAllXFast4(w, sg);
    case ir::IrBinaryOp::kBitAnd: {
      const uint64_t k0 = (~la.val & ~la.xz) | (~rb.val & ~rb.xz);
      const uint64_t k1 = (la.val & ~la.xz) & (rb.val & ~rb.xz);
      return MakeFast4(k1, ~(k0 | k1), w, sg);
    }
    case ir::IrBinaryOp::kBitOr: {
      const uint64_t k1 = (la.val & ~la.xz) | (rb.val & ~rb.xz);
      const uint64_t k0 = (~la.val & ~la.xz) & (~rb.val & ~rb.xz);
      return MakeFast4(k1, ~(k1 | k0), w, sg);
    }
    case ir::IrBinaryOp::kBitXor: {
      const uint64_t ox = la.xz | rb.xz;
      return MakeFast4((la.val ^ rb.val) & ~ox, ox, w, sg);
    }
    case ir::IrBinaryOp::kBitXnor: {
      const uint64_t ox = la.xz | rb.xz;
      return MakeFast4(~(la.val ^ rb.val) & ~ox, ox, w, sg);
    }
    default:
      return MakeAllXFast4(w, sg);
  }
}

/// Shared 4-state logical binary ALU (`&&`, `||`, `->`, `<->`).
[[nodiscard]] constexpr Fast4Val EvalLogicalBinaryFast4(ir::IrBinaryOp op, const Fast4Val& l,
                                                        const Fast4Val& r) noexcept {
  const bool lt = Fast4IsTrue(l);
  const bool lz = Fast4IsKnown(l) && !lt;
  const bool rt = Fast4IsTrue(r);
  const bool rz = Fast4IsKnown(r) && !rt;
  if (op == ir::IrBinaryOp::kLogAnd) {
    return (lz || rz) ? MakeBoolFast4(false)
                      : ((lt && rt) ? MakeBoolFast4(true) : MakeBitFast4(Bit4::kX));
  }
  if (op == ir::IrBinaryOp::kLogOr) {
    return (lt || rt) ? MakeBoolFast4(true)
                      : ((lz && rz) ? MakeBoolFast4(false) : MakeBitFast4(Bit4::kX));
  }
  if (op == ir::IrBinaryOp::kImplies) {
    return (lz || rt) ? MakeBoolFast4(true)
                      : ((lt && rz) ? MakeBoolFast4(false) : MakeBitFast4(Bit4::kX));
  }
  return ((lt || Fast4IsKnown(l)) && (rt || Fast4IsKnown(r))) ? MakeBoolFast4(lt == rt)
                                                              : MakeBitFast4(Bit4::kX);
}

/// Checks whether @p cert covers the signal planar buffers of @p buf (including
/// `preponed_state` buffers whose array planes may be selectively omitted).
[[nodiscard]] inline bool CertCoversSignalPlanes(const DesignLayoutCertificate& cert,
                                                 const StateBuffer& buf) noexcept {
  return cert.valid && buf.SignalCount() == cert.signal_count &&
         buf.ValWords().size() == cert.total_signal_words &&
         buf.XzWords().size() == cert.total_signal_words &&
         (buf.ForceMaskWords().empty() || buf.ForceMaskWords().size() == cert.total_signal_words);
}

/// Internal width checker returning self-determined width in `[1, 64]` if @p expr
/// is certified pure 4-state narrow, else `0`.
[[nodiscard]] inline uint32_t CheckFast4PureExprWidth(const ir::IrExpr* expr,
                                                      const ir::SimDesign& design) noexcept {
  if (expr == nullptr || expr->cached_width > 64u) {
    return 0u;
  }
  return std::visit(
      [&](const auto& node) -> uint32_t {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_real) {
            return 0u;
          }
          if (node.is_unsized_fill) {
            return (node.value.Width() >= 1u && node.value.Width() <= 64u) ? 1u : 0u;
          }
          const uint32_t w = node.value.Width();
          return (w >= 1u && w <= 64u) ? w : 0u;
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          if (!node.signal.IsValid() || node.signal.Index() >= design.signals.size()) {
            return 0u;
          }
          const ir::SimSignal& s = design.signals[node.signal.Index()];
          if (s.hvl_kind != ir::HvlKind::kNone || !s.embedded_handle_offsets.empty() || s.is_real ||
              s.width == 0u || s.width > 64u) {
            return 0u;
          }
          return s.width;
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec ||
              node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = CheckFast4PureExprWidth(node.operand.get(), design);
          if (ow == 0u) {
            return 0u;
          }
          return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
                  node.op == ir::IrUnaryOp::kBitNot)
                     ? ow
                     : 1u;
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.op == ir::IrBinaryOp::kDiv || node.op == ir::IrBinaryOp::kMod ||
              node.op == ir::IrBinaryOp::kPow || node.lhs == nullptr || node.rhs == nullptr) {
            return 0u;
          }
          const uint32_t lw = CheckFast4PureExprWidth(node.lhs.get(), design);
          const uint32_t rw = CheckFast4PureExprWidth(node.rhs.get(), design);
          if (lw == 0u || rw == 0u) {
            return 0u;
          }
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
              return 1u;
            case ir::IrBinaryOp::kShl:
            case ir::IrBinaryOp::kShr:
            case ir::IrBinaryOp::kAShl:
            case ir::IrBinaryOp::kAShr:
              return lw;
            default:
              return std::max(lw, rw);
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) {
            return 0u;
          }
          const uint32_t cw = CheckFast4PureExprWidth(node.cond.get(), design);
          const uint32_t tw = CheckFast4PureExprWidth(node.then_expr.get(), design);
          const uint32_t ew = CheckFast4PureExprWidth(node.else_expr.get(), design);
          return (cw > 0u && tw > 0u && ew > 0u) ? std::max(tw, ew) : 0u;
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          if (node.tag_check != nullptr || node.is_real || node.is_string ||
              node.hvl_kind != ir::HvlKind::kNone || node.width == 0u || node.width > 64u ||
              node.base == nullptr || CheckFast4PureExprWidth(node.base.get(), design) == 0u) {
            return 0u;
          }
          if (node.lsb_expr != nullptr &&
              CheckFast4PureExprWidth(node.lsb_expr.get(), design) == 0u) {
            return 0u;
          }
          return node.width;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          if (node.parts.empty()) {
            return 0u;
          }
          uint32_t sum = 0u;
          for (const ir::IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              return 0u;
            }
            if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&p->node);
                rep != nullptr && rep->count == 0u) {
              return 0u;
            }
            const uint32_t pw = CheckFast4PureExprWidth(p.get(), design);
            if (pw == 0u || pw > 64u - sum) {
              return 0u;
            }
            sum += pw;
          }
          return (sum >= 1u && sum <= 64u) ? sum : 0u;
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.dyn_count != nullptr || node.count == 0u || node.count > 64u ||
              node.parts.empty()) {
            return 0u;
          }
          uint32_t unit_w = 0u;
          const uint32_t max_unit = 64u / node.count;
          for (const ir::IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              return 0u;
            }
            const uint32_t pw = CheckFast4PureExprWidth(p.get(), design);
            if (pw == 0u || pw > max_unit - unit_w) {
              return 0u;
            }
            unit_w += pw;
          }
          const uint32_t total = unit_w * node.count;
          return (total >= 1u && total <= 64u) ? total : 0u;
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > 64u || node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = CheckFast4PureExprWidth(node.operand.get(), design);
          return (ow == 0u) ? 0u : ((node.target_width > 0u) ? node.target_width : ow);
        } else {
          return 0u;
        }
      },
      expr->node);
}

/// Statically certifies that @p expr references only `<= 64`-bit non-HVL,
/// non-real, non-array packed signals and pure operators supported with 100%
/// IEEE 1800-2023 4-state parity by `EvalFast4Expr` (no local reads, function
/// calls, sampled-value functions, XMR, or side effects).
[[nodiscard]] inline bool IsFast4PureExpr(const ir::IrExpr* expr,
                                          const ir::SimDesign& design) noexcept {
  return CheckFast4PureExprWidth(expr, design) > 0u;
}

/// Evaluates a statically certified pure narrow (`<= 64`-bit) 4-state
/// expression directly in `(val, xz)` registers when the caller has already
/// verified `CertCoversSignalPlanes(cert, state)` and sampled @p has_force.
/// Safe to call concurrently from read-only worker threads.
[[nodiscard]] Fast4Val EvalFast4ExprTrusted(const ir::IrExpr& expr, const StateBuffer& state,
                                            bool has_force,
                                            const Fast4Context* ctx = nullptr) noexcept;

/// Evaluates a statically certified pure narrow (`<= 64`-bit) 4-state
/// expression directly in `(val, xz)` registers using unchecked planar reads
/// justified by @p cert. Safe to call concurrently from read-only worker threads.
[[nodiscard]] Fast4Val EvalFast4Expr(const ir::IrExpr* expr, const ir::SimDesign& design,
                                     const StateBuffer& state, const DesignLayoutCertificate& cert,
                                     const Fast4Context* ctx = nullptr) noexcept;

}  // namespace svpp::sim::detail
