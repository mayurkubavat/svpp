// =============================================================================
// svpp_sim/src/kernel_fastpath_4s_wide.hpp — Stack-Resident <=256b 4-State ALU
// =============================================================================
//
// Zero-heap-allocation 4-word (`std::array<uint64_t, 4>`) planar 4-state value
// representation and IEEE 1800-2023 ALU primitives for statically certified wide
// (`65..256`-bit) RTL cones (`PartitionPlan::four_state_wide256_cone_eligible`).
// =============================================================================

/// @file kernel_fastpath_4s_wide.hpp
/// @brief Stack-resident 4-word (`<= 256`-bit) 4-state value type, ALU
///        primitives, planar `StateBuffer` helpers, and process evaluator entry
///        point (`TryEvalFourStateWide256FastPathProcess`).

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <utility>

#include "kernel_fastpath_4s.hpp"
#include "kernel_parallel_internal.hpp"

namespace svpp::sim::detail {

/// Stack-resident 4-state packed value (`1..256` bits) in planar `(aval, bval)` encoding.
/// Bit encoding per lane matches `Logic4`/`StateBuffer`:
/// `0 -> (0,0)`, `1 -> (1,0)`, `X -> (0,1)`, `Z -> (1,1)`.
/// Invariant: all bits at indices `>= width` in `aval` and `bval` are zero.
struct Fast4Val256 {
  std::array<uint64_t, 4> aval{};
  std::array<uint64_t, 4> bval{};
  uint16_t width = 1u;
  bool is_signed = false;
};

/// Returns number of active 64-bit words (`1..4`) covering @p width bits.
[[nodiscard]] constexpr uint32_t Fast4_256WordCount(uint32_t width) noexcept {
  const uint32_t w = (width == 0u) ? 1u : ((width > 256u) ? 256u : width);
  return (w + 63u) >> 6u;
}

/// Returns bitmask for the highest active 64-bit word of a @p width-bit vector.
[[nodiscard]] constexpr uint64_t Fast4_256TopMask(uint32_t width) noexcept {
  const uint32_t rem = width & 63u;
  return (rem == 0u) ? ~uint64_t{0} : ((uint64_t{1} << rem) - 1u);
}

/// Enforces the zero-upper-bits invariant on @p v in place.
constexpr void MaskFast4_256InPlace(Fast4Val256& v) noexcept {
  const uint32_t w = (v.width == 0u) ? 1u : ((v.width > 256u) ? 256u : v.width);
  v.width = static_cast<uint16_t>(w);
  const uint32_t nw = (w + 63u) >> 6u;
  const uint64_t top = Fast4_256TopMask(w);
  v.aval[nw - 1u] &= top;
  v.bval[nw - 1u] &= top;
  for (uint32_t i = nw; i < 4u; ++i) {
    v.aval[i] = 0u;
    v.bval[i] = 0u;
  }
}

/// Returns true iff every bit of @p v is known (`0` or `1`, no `X`/`Z`).
[[nodiscard]] constexpr bool Fast4_256IsKnown(const Fast4Val256& v) noexcept {
  return (v.bval[0] | v.bval[1] | v.bval[2] | v.bval[3]) == 0u;
}

/// IEEE 1800-2023 truthiness (at least one known `1` bit).
[[nodiscard]] constexpr bool Fast4_256IsTrue(const Fast4Val256& v) noexcept {
  return (((v.aval[0] & ~v.bval[0]) | (v.aval[1] & ~v.bval[1]) | (v.aval[2] & ~v.bval[2]) |
           (v.aval[3] & ~v.bval[3])) != 0u);
}

/// Constructs an all-zero `Fast4Val256` of width @p w.
[[nodiscard]] constexpr Fast4Val256 MakeZeroFast4_256(uint32_t w, bool sg) noexcept {
  Fast4Val256 out{};
  out.width = static_cast<uint16_t>((w == 0u) ? 1u : ((w > 256u) ? 256u : w));
  out.is_signed = sg;
  return out;
}

/// Constructs a `Fast4Val256` filled with repeated @p bit across @p w bits.
[[nodiscard]] constexpr Fast4Val256 MakeFillFast4_256(uint32_t w, Bit4 bit, bool sg) noexcept {
  Fast4Val256 out{};
  out.width = static_cast<uint16_t>((w == 0u) ? 1u : ((w > 256u) ? 256u : w));
  out.is_signed = sg;
  const uint64_t fv = (bit == Bit4::kOne || bit == Bit4::kZ) ? ~uint64_t{0} : 0u;
  const uint64_t fx = (bit == Bit4::kX || bit == Bit4::kZ) ? ~uint64_t{0} : 0u;
  const uint32_t nw = Fast4_256WordCount(out.width);
  for (uint32_t i = 0u; i < nw; ++i) {
    out.aval[i] = fv;
    out.bval[i] = fx;
  }
  MaskFast4_256InPlace(out);
  return out;
}

/// Constructs an all-`X` `Fast4Val256` of width @p w.
[[nodiscard]] constexpr Fast4Val256 MakeAllXFast4_256(uint32_t w, bool sg) noexcept {
  return MakeFillFast4_256(w, Bit4::kX, sg);
}

/// Constructs a 1-bit unsigned `Fast4Val256` from @p bit.
[[nodiscard]] constexpr Fast4Val256 MakeBitFast4_256(Bit4 bit) noexcept {
  return MakeFillFast4_256(1u, bit, false);
}

/// Constructs a 1-bit unsigned known boolean `Fast4Val256`.
[[nodiscard]] constexpr Fast4Val256 MakeBoolFast4_256(bool b) noexcept {
  Fast4Val256 out{};
  out.aval[0] = b ? 1u : 0u;
  out.width = 1u;
  out.is_signed = false;
  return out;
}

/// Constructs a 4-word mask with low @p bits set (`0..256`).
[[nodiscard]] constexpr std::array<uint64_t, 4> MakeLowMask256(uint32_t bits) noexcept {
  std::array<uint64_t, 4> m{};
  for (uint32_t i = 0u; i < 4u; ++i) {
    const uint32_t base = i * 64u;
    if (bits >= base + 64u) {
      m[i] = ~uint64_t{0};
    } else if (bits > base) {
      m[i] = (uint64_t{1} << (bits - base)) - 1u;
    }
  }
  return m;
}

/// Logical left shift of a 256-bit plane by @p sh bits (`0..255`).
[[nodiscard]] constexpr std::array<uint64_t, 4> ShiftLeft256(const std::array<uint64_t, 4>& in,
                                                             uint32_t sh) noexcept {
  if (sh == 0u) return in;
  if (sh >= 256u) return {};
  const uint32_t ws = sh >> 6u;
  const uint32_t bs = sh & 63u;
  std::array<uint64_t, 4> out{};
  if (bs == 0u) {
    for (uint32_t i = ws; i < 4u; ++i) {
      out[i] = in[i - ws];
    }
  } else {
    for (uint32_t i = ws; i < 4u; ++i) {
      const uint64_t lo = in[i - ws] << bs;
      const uint64_t hi = (i > ws) ? (in[i - ws - 1u] >> (64u - bs)) : 0u;
      out[i] = lo | hi;
    }
  }
  return out;
}

/// Logical right shift of a 256-bit plane by @p sh bits (`0..255`).
[[nodiscard]] constexpr std::array<uint64_t, 4> ShiftRight256(const std::array<uint64_t, 4>& in,
                                                              uint32_t sh) noexcept {
  if (sh == 0u) return in;
  if (sh >= 256u) return {};
  const uint32_t ws = sh >> 6u;
  const uint32_t bs = sh & 63u;
  std::array<uint64_t, 4> out{};
  if (bs == 0u) {
    for (uint32_t i = 0u; i + ws < 4u; ++i) {
      out[i] = in[i + ws];
    }
  } else {
    for (uint32_t i = 0u; i + ws < 4u; ++i) {
      const uint64_t lo = in[i + ws] >> bs;
      const uint64_t hi = (i + ws + 1u < 4u) ? (in[i + ws + 1u] << (64u - bs)) : 0u;
      out[i] = lo | hi;
    }
  }
  return out;
}

/// Copies @p width bits from `src[src_off .. +width)` into `dst[dst_off .. +width)`.
constexpr void InsertBits256(std::array<uint64_t, 4>& dst, uint32_t dst_off,
                             const std::array<uint64_t, 4>& src, uint32_t src_off,
                             uint32_t width) noexcept {
  if (width == 0u || dst_off >= 256u || src_off >= 256u) return;
  const auto wm = MakeLowMask256(width);
  auto extracted = ShiftRight256(src, src_off);
  for (uint32_t i = 0u; i < 4u; ++i) {
    extracted[i] &= wm[i];
  }
  const auto placed = ShiftLeft256(extracted, dst_off);
  const auto dm = ShiftLeft256(wm, dst_off);
  for (uint32_t i = 0u; i < 4u; ++i) {
    dst[i] = (dst[i] & ~dm[i]) | placed[i];
  }
}

/// Resizes @p v to @p dst_w bits following IEEE 1800-2023 sign-extension rules.
[[nodiscard]] constexpr Fast4Val256 ResizeFast4_256(const Fast4Val256& v, uint32_t dst_w,
                                                    bool target_signed) noexcept {
  const uint32_t w = (dst_w == 0u) ? 1u : ((dst_w > 256u) ? 256u : dst_w);
  Fast4Val256 out = v;
  out.width = static_cast<uint16_t>(w);
  out.is_signed = target_signed;
  if (w > v.width && v.is_signed && target_signed && v.width > 0u && v.width < 256u) {
    const uint32_t sb = v.width - 1u;
    const uint32_t sw = sb >> 6u;
    const uint32_t sbit = sb & 63u;
    const bool sv = ((v.aval[sw] >> sbit) & 1u) != 0u;
    const bool sx = ((v.bval[sw] >> sbit) & 1u) != 0u;
    if (sv || sx) {
      const uint32_t rem = v.width & 63u;
      if (rem != 0u) {
        const uint64_t hi = ~((uint64_t{1} << rem) - 1u);
        if (sv) out.aval[sw] |= hi;
        if (sx) out.bval[sw] |= hi;
      }
      for (uint32_t i = (v.width + 63u) >> 6u; i < 4u; ++i) {
        if (sv) out.aval[i] = ~uint64_t{0};
        if (sx) out.bval[i] = ~uint64_t{0};
      }
    }
  }
  MaskFast4_256InPlace(out);
  return out;
}

/// Resizes @p rhs for assignment to a target of width @p target_w and signedness @p target_signed.
[[nodiscard]] constexpr Fast4Val256 ResizeForAssignFast4_256(const Fast4Val256& rhs,
                                                             uint32_t target_w,
                                                             bool target_signed) noexcept {
  Fast4Val256 out = ResizeFast4_256(rhs, target_w, rhs.is_signed);
  out.is_signed = target_signed;
  return out;
}

/// Portable 64x64 -> 128-bit unsigned multiply returning `{low64, high64}`.
[[nodiscard]] constexpr std::pair<uint64_t, uint64_t> Mul64Wide(uint64_t a, uint64_t b) noexcept {
  const uint64_t a0 = a & 0xFFFF'FFFFu;
  const uint64_t a1 = a >> 32u;
  const uint64_t b0 = b & 0xFFFF'FFFFu;
  const uint64_t b1 = b >> 32u;
  const uint64_t p00 = a0 * b0;
  const uint64_t p01 = a0 * b1;
  const uint64_t p10 = a1 * b0;
  const uint64_t p11 = a1 * b1;
  const uint64_t mid = (p00 >> 32u) + (p01 & 0xFFFF'FFFFu) + (p10 & 0xFFFF'FFFFu);
  const uint64_t lo = (p00 & 0xFFFF'FFFFu) | (mid << 32u);
  const uint64_t hi = p11 + (p01 >> 32u) + (p10 >> 32u) + (mid >> 32u);
  return {lo, hi};
}

/// 256-bit wrapping unsigned addition.
[[nodiscard]] constexpr std::array<uint64_t, 4> Add256(const std::array<uint64_t, 4>& a,
                                                       const std::array<uint64_t, 4>& b) noexcept {
  std::array<uint64_t, 4> out{};
  uint64_t carry = 0u;
  for (uint32_t i = 0u; i < 4u; ++i) {
    const uint64_t s1 = a[i] + b[i];
    const uint64_t c1 = (s1 < a[i]) ? 1u : 0u;
    const uint64_t s2 = s1 + carry;
    const uint64_t c2 = (s2 < s1) ? 1u : 0u;
    out[i] = s2;
    carry = c1 | c2;
  }
  return out;
}

/// 256-bit wrapping unsigned subtraction (`a - b`).
[[nodiscard]] constexpr std::array<uint64_t, 4> Sub256(const std::array<uint64_t, 4>& a,
                                                       const std::array<uint64_t, 4>& b) noexcept {
  std::array<uint64_t, 4> out{};
  uint64_t borrow = 0u;
  for (uint32_t i = 0u; i < 4u; ++i) {
    const uint64_t d1 = a[i] - b[i];
    const uint64_t b1 = (a[i] < b[i]) ? 1u : 0u;
    const uint64_t d2 = d1 - borrow;
    const uint64_t b2 = (d1 < borrow) ? 1u : 0u;
    out[i] = d2;
    borrow = b1 | b2;
  }
  return out;
}

/// 256-bit wrapping multiplication (low 256 bits of `a * b`).
[[nodiscard]] constexpr std::array<uint64_t, 4> Mul256(const std::array<uint64_t, 4>& a,
                                                       const std::array<uint64_t, 4>& b) noexcept {
  std::array<uint64_t, 4> out{};
  for (uint32_t i = 0u; i < 4u; ++i) {
    if (a[i] == 0u) continue;
    uint64_t carry = 0u;
    for (uint32_t j = 0u; i + j < 4u; ++j) {
      const auto [plo, phi] = Mul64Wide(a[i], b[j]);
      const uint64_t s1 = out[i + j] + plo;
      const uint64_t c1 = (s1 < out[i + j]) ? 1u : 0u;
      const uint64_t s2 = s1 + carry;
      const uint64_t c2 = (s2 < s1) ? 1u : 0u;
      out[i + j] = s2;
      carry = phi + c1 + c2;
    }
  }
  return out;
}

/// 4-state self-determined unary ALU (`!`, `&`, `~&`, `|`, `~|`, `^`, `~^`).
[[nodiscard]] constexpr Fast4Val256 EvalUnarySelfDetFast4_256(ir::IrUnaryOp op,
                                                              const Fast4Val256& arg) noexcept {
  const uint32_t nw = Fast4_256WordCount(arg.width);
  const uint64_t top = Fast4_256TopMask(arg.width);
  switch (op) {
    case ir::IrUnaryOp::kLogNot:
      return Fast4_256IsTrue(arg)
                 ? MakeBoolFast4_256(false)
                 : (!Fast4_256IsKnown(arg) ? MakeBitFast4_256(Bit4::kX) : MakeBoolFast4_256(true));
    case ir::IrUnaryOp::kRedAnd:
    case ir::IrUnaryOp::kRedNand: {
      for (uint32_t i = 0u; i < nw; ++i) {
        const uint64_t wm = (i + 1u == nw) ? top : ~uint64_t{0};
        if (((~arg.aval[i] & ~arg.bval[i]) & wm) != 0u) {
          return MakeBoolFast4_256(op == ir::IrUnaryOp::kRedNand);
        }
      }
      return !Fast4_256IsKnown(arg) ? MakeBitFast4_256(Bit4::kX)
                                    : MakeBoolFast4_256(op == ir::IrUnaryOp::kRedAnd);
    }
    case ir::IrUnaryOp::kRedOr:
    case ir::IrUnaryOp::kRedNor:
      if (Fast4_256IsTrue(arg)) {
        return MakeBoolFast4_256(op == ir::IrUnaryOp::kRedOr);
      }
      return !Fast4_256IsKnown(arg) ? MakeBitFast4_256(Bit4::kX)
                                    : MakeBoolFast4_256(op == ir::IrUnaryOp::kRedNor);
    case ir::IrUnaryOp::kRedXor:
    case ir::IrUnaryOp::kRedXnor: {
      if (!Fast4_256IsKnown(arg)) {
        return MakeBitFast4_256(Bit4::kX);
      }
      const int ones = std::popcount(arg.aval[0]) + std::popcount(arg.aval[1]) +
                       std::popcount(arg.aval[2]) + std::popcount(arg.aval[3]);
      const bool odd = (ones & 1) != 0;
      return MakeBoolFast4_256(op == ir::IrUnaryOp::kRedXor ? odd : !odd);
    }
    default:
      return MakeBitFast4_256(Bit4::kX);
  }
}

/// 4-state shift ALU (`<<`, `>>`, `<<<`, `>>>`) up to 256 bits.
[[nodiscard]] constexpr Fast4Val256 EvalShiftFast4_256(ir::IrBinaryOp op, const Fast4Val256& lv,
                                                       const Fast4Val256& r, uint32_t eff_w,
                                                       bool sg) noexcept {
  if (!Fast4_256IsKnown(r)) {
    return MakeAllXFast4_256(eff_w, sg);
  }
  const bool ge_w = (r.aval[1] | r.aval[2] | r.aval[3]) != 0u || r.aval[0] >= eff_w;
  if (ge_w) {
    if (op == ir::IrBinaryOp::kAShr && sg) {
      const uint32_t sb = eff_w - 1u;
      const bool mv = ((lv.aval[sb >> 6u] >> (sb & 63u)) & 1u) != 0u;
      const bool mx = ((lv.bval[sb >> 6u] >> (sb & 63u)) & 1u) != 0u;
      const Bit4 fill = mx ? (mv ? Bit4::kZ : Bit4::kX) : (mv ? Bit4::kOne : Bit4::kZero);
      return MakeFillFast4_256(eff_w, fill, true);
    }
    return MakeZeroFast4_256(eff_w, sg);
  }
  const auto sh = static_cast<uint32_t>(r.aval[0]);
  if (sh == 0u) return lv;
  Fast4Val256 out{};
  out.width = static_cast<uint16_t>(eff_w);
  out.is_signed = sg;
  if (op == ir::IrBinaryOp::kShl || op == ir::IrBinaryOp::kAShl) {
    out.aval = ShiftLeft256(lv.aval, sh);
    out.bval = ShiftLeft256(lv.bval, sh);
  } else {
    out.aval = ShiftRight256(lv.aval, sh);
    out.bval = ShiftRight256(lv.bval, sh);
    if (op == ir::IrBinaryOp::kAShr && sg) {
      const uint32_t sb = eff_w - 1u;
      const bool mv = ((lv.aval[sb >> 6u] >> (sb & 63u)) & 1u) != 0u;
      const bool mx = ((lv.bval[sb >> 6u] >> (sb & 63u)) & 1u) != 0u;
      if (mv || mx) {
        const auto keep = MakeLowMask256(eff_w - sh);
        for (uint32_t i = 0u; i < 4u; ++i) {
          if (mv) out.aval[i] |= ~keep[i];
          if (mx) out.bval[i] |= ~keep[i];
        }
      }
    }
  }
  MaskFast4_256InPlace(out);
  return out;
}

/// 4-state comparison ALU (`==`, `!=`, `===`, `!==`, `==?`, `!=?`, `<`, `<=`, `>`, `>=`).
[[nodiscard]] constexpr Fast4Val256 EvalCmpFast4_256(ir::IrBinaryOp op, const Fast4Val256& la,
                                                     const Fast4Val256& rb, uint32_t w,
                                                     bool sg) noexcept {
  const uint32_t nw = Fast4_256WordCount(w);
  const uint64_t top = Fast4_256TopMask(w);
  switch (op) {
    case ir::IrBinaryOp::kEq:
    case ir::IrBinaryOp::kNeq: {
      bool any_xz = false;
      for (uint32_t i = 0u; i < nw; ++i) {
        const uint64_t wm = (i + 1u == nw) ? top : ~uint64_t{0};
        const uint64_t both_known = (~la.bval[i] & ~rb.bval[i]) & wm;
        if (((la.aval[i] ^ rb.aval[i]) & both_known) != 0u) {
          return MakeBoolFast4_256(op == ir::IrBinaryOp::kNeq);
        }
        if (((la.bval[i] | rb.bval[i]) & wm) != 0u) any_xz = true;
      }
      return any_xz ? MakeBitFast4_256(Bit4::kX) : MakeBoolFast4_256(op == ir::IrBinaryOp::kEq);
    }
    case ir::IrBinaryOp::kCaseEq:
    case ir::IrBinaryOp::kCaseNeq: {
      const bool eq = (la.aval == rb.aval) && (la.bval == rb.bval);
      return MakeBoolFast4_256(op == ir::IrBinaryOp::kCaseEq ? eq : !eq);
    }
    case ir::IrBinaryOp::kWildEq:
    case ir::IrBinaryOp::kWildNeq: {
      bool any_lhs_xz = false;
      for (uint32_t i = 0u; i < nw; ++i) {
        const uint64_t wm = (i + 1u == nw) ? top : ~uint64_t{0};
        const uint64_t care = (~rb.bval[i]) & wm;
        if (((la.aval[i] ^ rb.aval[i]) & care & ~la.bval[i]) != 0u) {
          return MakeBoolFast4_256(op == ir::IrBinaryOp::kWildNeq);
        }
        if ((la.bval[i] & care) != 0u) any_lhs_xz = true;
      }
      return any_lhs_xz ? MakeBitFast4_256(Bit4::kX)
                        : MakeBoolFast4_256(op == ir::IrBinaryOp::kWildEq);
    }
    case ir::IrBinaryOp::kLt:
    case ir::IrBinaryOp::kLe:
    case ir::IrBinaryOp::kGt:
    case ir::IrBinaryOp::kGe: {
      if (!Fast4_256IsKnown(la) || !Fast4_256IsKnown(rb)) {
        return MakeBitFast4_256(Bit4::kX);
      }
      int cmp = 0;
      if (sg) {
        const uint32_t sb = w - 1u;
        const bool na = ((la.aval[sb >> 6u] >> (sb & 63u)) & 1u) != 0u;
        const bool nb = ((rb.aval[sb >> 6u] >> (sb & 63u)) & 1u) != 0u;
        if (na != nb) {
          cmp = na ? -1 : 1;
        }
      }
      if (cmp == 0) {
        for (uint32_t i = nw; i-- > 0u;) {
          if (la.aval[i] != rb.aval[i]) {
            cmp = (la.aval[i] < rb.aval[i]) ? -1 : 1;
            break;
          }
        }
      }
      if (op == ir::IrBinaryOp::kLt) return MakeBoolFast4_256(cmp < 0);
      if (op == ir::IrBinaryOp::kLe) return MakeBoolFast4_256(cmp <= 0);
      return MakeBoolFast4_256(op == ir::IrBinaryOp::kGt ? (cmp > 0) : (cmp >= 0));
    }
    default:
      return MakeBitFast4_256(Bit4::kX);
  }
}

/// 4-state arithmetic & bitwise ALU (`+`, `-`, `*`, `&`, `|`, `^`, `~^`).
[[nodiscard]] constexpr Fast4Val256 EvalArithBitFast4_256(ir::IrBinaryOp op, const Fast4Val256& la,
                                                          const Fast4Val256& rb, uint32_t w,
                                                          bool sg) noexcept {
  Fast4Val256 out{};
  out.width = static_cast<uint16_t>(w);
  out.is_signed = sg;
  switch (op) {
    case ir::IrBinaryOp::kAdd:
      if (!Fast4_256IsKnown(la) || !Fast4_256IsKnown(rb)) return MakeAllXFast4_256(w, sg);
      out.aval = Add256(la.aval, rb.aval);
      break;
    case ir::IrBinaryOp::kSub:
      if (!Fast4_256IsKnown(la) || !Fast4_256IsKnown(rb)) return MakeAllXFast4_256(w, sg);
      out.aval = Sub256(la.aval, rb.aval);
      break;
    case ir::IrBinaryOp::kMul:
      if (!Fast4_256IsKnown(la) || !Fast4_256IsKnown(rb)) return MakeAllXFast4_256(w, sg);
      out.aval = Mul256(la.aval, rb.aval);
      break;
    case ir::IrBinaryOp::kBitAnd:
      for (uint32_t i = 0u; i < 4u; ++i) {
        const uint64_t k0 = (~la.aval[i] & ~la.bval[i]) | (~rb.aval[i] & ~rb.bval[i]);
        const uint64_t k1 = (la.aval[i] & ~la.bval[i]) & (rb.aval[i] & ~rb.bval[i]);
        out.aval[i] = k1;
        out.bval[i] = ~(k0 | k1);
      }
      break;
    case ir::IrBinaryOp::kBitOr:
      for (uint32_t i = 0u; i < 4u; ++i) {
        const uint64_t k1 = (la.aval[i] & ~la.bval[i]) | (rb.aval[i] & ~rb.bval[i]);
        const uint64_t k0 = (~la.aval[i] & ~la.bval[i]) & (~rb.aval[i] & ~rb.bval[i]);
        out.aval[i] = k1;
        out.bval[i] = ~(k1 | k0);
      }
      break;
    case ir::IrBinaryOp::kBitXor:
      for (uint32_t i = 0u; i < 4u; ++i) {
        const uint64_t ox = la.bval[i] | rb.bval[i];
        out.aval[i] = (la.aval[i] ^ rb.aval[i]) & ~ox;
        out.bval[i] = ox;
      }
      break;
    case ir::IrBinaryOp::kBitXnor:
      for (uint32_t i = 0u; i < 4u; ++i) {
        const uint64_t ox = la.bval[i] | rb.bval[i];
        out.aval[i] = ~(la.aval[i] ^ rb.aval[i]) & ~ox;
        out.bval[i] = ox;
      }
      break;
    default:
      return MakeAllXFast4_256(w, sg);
  }
  MaskFast4_256InPlace(out);
  return out;
}

/// 4-state logical binary ALU (`&&`, `||`, `->`, `<->`).
[[nodiscard]] constexpr Fast4Val256 EvalLogicalBinaryFast4_256(ir::IrBinaryOp op,
                                                               const Fast4Val256& l,
                                                               const Fast4Val256& r) noexcept {
  const bool lt = Fast4_256IsTrue(l);
  const bool lz = Fast4_256IsKnown(l) && !lt;
  const bool rt = Fast4_256IsTrue(r);
  const bool rz = Fast4_256IsKnown(r) && !rt;
  if (op == ir::IrBinaryOp::kLogAnd) {
    return (lz || rz) ? MakeBoolFast4_256(false)
                      : ((lt && rt) ? MakeBoolFast4_256(true) : MakeBitFast4_256(Bit4::kX));
  }
  if (op == ir::IrBinaryOp::kLogOr) {
    return (lt || rt) ? MakeBoolFast4_256(true)
                      : ((lz && rz) ? MakeBoolFast4_256(false) : MakeBitFast4_256(Bit4::kX));
  }
  if (op == ir::IrBinaryOp::kImplies) {
    return (lz || rt) ? MakeBoolFast4_256(true)
                      : ((lt && rz) ? MakeBoolFast4_256(false) : MakeBitFast4_256(Bit4::kX));
  }
  return ((lt || Fast4_256IsKnown(l)) && (rt || Fast4_256IsKnown(r)))
             ? MakeBoolFast4_256(lt == rt)
             : MakeBitFast4_256(Bit4::kX);
}

/// Packs a stack-resident `Fast4Val256` (`<= 256`-bit) into a `Logic4`.
[[nodiscard]] inline Logic4 PackFast4_256ToLogic4(const Fast4Val256& v) {
  if (v.width <= 32u) {
    return Logic4::FromWordPair(v.width, v.is_signed, static_cast<uint32_t>(v.aval[0]),
                                static_cast<uint32_t>(v.bval[0]));
  }
  const uint32_t wc = static_cast<uint32_t>(WordCount(v.width));
  std::array<uint32_t, 8> vw{};
  std::array<uint32_t, 8> xw{};
  for (uint32_t i = 0u; i < wc; ++i) {
    const uint64_t aw = v.aval[i >> 1u];
    const uint64_t bw = v.bval[i >> 1u];
    vw[i] = static_cast<uint32_t>((i & 1u) != 0u ? (aw >> 32u) : aw);
    xw[i] = static_cast<uint32_t>((i & 1u) != 0u ? (bw >> 32u) : bw);
  }
  return Logic4::FromPlanesSpan(v.width, v.is_signed, {vw.data(), wc}, {xw.data(), wc});
}

/// Unpacks a `<= 256`-bit `Logic4` into a stack-resident `Fast4Val256` with zero heap allocs.
[[nodiscard]] inline Fast4Val256 UnpackLogic4ToFast4_256(const Logic4& lv) noexcept {
  Fast4Val256 out{};
  out.width = static_cast<uint16_t>(std::clamp<uint32_t>(lv.Width(), 1u, 256u));
  out.is_signed = lv.IsSigned();
  const auto vw = lv.ValWords();
  const auto xw = lv.XzWords();
  const size_t n = std::min<size_t>(std::min(vw.size(), xw.size()), 8u);
  for (size_t i = 0u; i < n; ++i) {
    const uint32_t shift = ((i & 1u) != 0u) ? 32u : 0u;
    out.aval[i >> 1u] |= static_cast<uint64_t>(vw[i]) << shift;
    out.bval[i >> 1u] |= static_cast<uint64_t>(xw[i]) << shift;
  }
  MaskFast4_256InPlace(out);
  return out;
}

/// Direct zero-allocation planar read of an unforced `<= 256`-bit signal from `StateBuffer`.
[[nodiscard]] inline Fast4Val256 ReadUnforced256Unchecked(const StateBuffer& state,
                                                          SignalId sig) noexcept {
  const SignalLayout& lay = state.LayoutUnchecked(sig);
  Fast4Val256 out{};
  out.width = static_cast<uint16_t>(std::clamp<uint32_t>(lay.width, 1u, 256u));
  out.is_signed = lay.is_signed;
  const size_t off = static_cast<size_t>(lay.word_offset);
  const uint32_t* vw = state.ValWords().data() + off;
  const uint32_t* xw = state.XzWords().data() + off;
  const uint32_t wc = std::min<uint32_t>(lay.word_count, 8u);
  for (uint32_t i = 0u; i < wc; ++i) {
    const uint32_t shift = ((i & 1u) != 0u) ? 32u : 0u;
    out.aval[i >> 1u] |= static_cast<uint64_t>(vw[i]) << shift;
    out.bval[i >> 1u] |= static_cast<uint64_t>(xw[i]) << shift;
  }
  MaskFast4_256InPlace(out);
  return out;
}

/// Force-aware planar read of a certified `<= 256`-bit signal from `StateBuffer`.
[[nodiscard]] inline Fast4Val256 ReadEffective256Unchecked(const StateBuffer& state,
                                                           SignalId sig) noexcept {
  if (!state.HasAnyActiveForce() || !state.IsForced(sig)) {
    return ReadUnforced256Unchecked(state, sig);
  }
  if (const auto eff = state.ReadEffective(sig); eff.has_value()) {
    return UnpackLogic4ToFast4_256(*eff);
  }
  return MakeAllXFast4_256(1u, false);
}

/// Blends an intra-block blocking overlay value with any active force mask on @p sig.
[[nodiscard]] inline Fast4Val256 BlendForced256Unchecked(const StateBuffer& state, SignalId sig,
                                                         const Fast4Val256& ov) noexcept {
  if (!state.HasAnyActiveForce() || !state.IsForced(sig)) {
    return ov;
  }
  const auto eff = state.ReadEffective(sig);
  if (!eff.has_value()) {
    return ov;
  }
  const SignalLayout& lay = state.LayoutUnchecked(sig);
  const size_t off = static_cast<size_t>(lay.word_offset);
  const auto fm_span = state.ForceMaskWords();
  if (off + lay.word_count > fm_span.size()) {
    return ov;
  }
  const Fast4Val256 eff_w = UnpackLogic4ToFast4_256(*eff);
  Fast4Val256 out = ov;
  const uint32_t wc = std::min<uint32_t>(lay.word_count, 8u);
  std::array<uint64_t, 4> fm64{};
  for (uint32_t i = 0u; i < wc; ++i) {
    const uint32_t shift = ((i & 1u) != 0u) ? 32u : 0u;
    fm64[i >> 1u] |= static_cast<uint64_t>(fm_span[off + i]) << shift;
  }
  for (uint32_t w = 0u; w < 4u; ++w) {
    out.aval[w] = (ov.aval[w] & ~fm64[w]) | (eff_w.aval[w] & fm64[w]);
    out.bval[w] = (ov.bval[w] & ~fm64[w]) | (eff_w.bval[w] & fm64[w]);
  }
  MaskFast4_256InPlace(out);
  return out;
}

/// Folds any `X`/`Z` bits in @p v to `0` (2-state truncation).
constexpr void FoldTwoState256InPlace(Fast4Val256& v) noexcept {
  for (uint32_t i = 0u; i < 4u; ++i) {
    v.aval[i] &= ~v.bval[i];
    v.bval[i] = 0u;
  }
}

/// Shifts @p dst left by `src.width` bits and ORs @p src into the low bits.
constexpr void AppendBitsLeft256(Fast4Val256& dst, const Fast4Val256& src) noexcept {
  if (src.width >= 256u) {
    dst.aval = src.aval;
    dst.bval = src.bval;
    return;
  }
  dst.aval = ShiftLeft256(dst.aval, src.width);
  dst.bval = ShiftLeft256(dst.bval, src.width);
  for (uint32_t i = 0u; i < 4u; ++i) {
    dst.aval[i] |= src.aval[i];
    dst.bval[i] |= src.bval[i];
  }
}

/// Evaluates 4-state `case` / `casez` / `casex` pattern match on equal-width `Fast4Val256` values.
[[nodiscard]] constexpr bool MatchCaseFast4_256(ir::IrCaseKind kind, const Fast4Val256& s,
                                                const Fast4Val256& p, uint32_t pw) noexcept {
  if (kind == ir::IrCaseKind::kCase) return (s.aval == p.aval) && (s.bval == p.bval);
  const uint32_t nw = Fast4_256WordCount(pw);
  const uint64_t top = Fast4_256TopMask(pw);
  for (uint32_t i = 0u; i < nw; ++i) {
    const uint64_t wm = (i + 1u == nw) ? top : ~uint64_t{0};
    if (kind == ir::IrCaseKind::kCasez) {
      const uint64_t care = (~((s.aval[i] & s.bval[i]) | (p.aval[i] & p.bval[i]))) & wm;
      if ((((s.aval[i] ^ p.aval[i]) | (s.bval[i] ^ p.bval[i])) & care) != 0u) return false;
    } else {
      const uint64_t care = (~(s.bval[i] | p.bval[i])) & wm;
      if (((s.aval[i] ^ p.aval[i]) & care) != 0u) return false;
    }
  }
  return true;
}

/// Deposits a full-width `Fast4Val256` into @p state via `DepositWithChange`.
[[nodiscard]] inline Result<bool> DepositFast4_256WithChange(StateBuffer& state, SignalId sig,
                                                             const Fast4Val256& val,
                                                             Logic4& prev_eff, Logic4& new_eff) {
  return state.DepositWithChange(sig, PackFast4_256ToLogic4(val), prev_eff, new_eff);
}

/// Deposits a bit-slice `Fast4Val256` into @p state via `DepositSliceWithChange`.
[[nodiscard]] inline Result<bool> DepositSliceFast4_256WithChange(
    StateBuffer& state, SignalId sig, uint32_t slice_lsb, uint32_t slice_width,
    const Fast4Val256& slice_val, Logic4& prev_eff, Logic4& new_eff) {
  return state.DepositSliceWithChange(sig, slice_lsb, slice_width, PackFast4_256ToLogic4(slice_val),
                                      prev_eff, new_eff);
}

/// Internal width checker returning self-determined width in `[1, 256]` if @p expr
/// is certified pure 4-state wide (`<= 256`-bit, no locals/arrays/side effects), else `0`.
[[nodiscard]] inline uint32_t CheckFast4WidePureExprWidth(const ir::IrExpr* expr,
                                                          const ir::SimDesign& design) noexcept {
  if (expr == nullptr || expr->cached_width > 256u) {
    return 0u;
  }
  switch (expr->node.index()) {
    case kExprIdx<ir::ConstExpr>: {
      const auto& node = std::get<kExprIdx<ir::ConstExpr>>(expr->node);
      if (node.is_real) return 0u;
      if (node.is_unsized_fill) {
        return (node.value.Width() >= 1u && node.value.Width() <= 256u) ? 1u : 0u;
      }
      const uint32_t w = node.value.Width();
      return (w >= 1u && w <= 256u) ? w : 0u;
    }
    case kExprIdx<ir::SignalReadExpr>: {
      const auto& node = std::get<kExprIdx<ir::SignalReadExpr>>(expr->node);
      if (!node.signal.IsValid() || node.signal.Index() >= design.signals.size()) return 0u;
      const ir::SimSignal& s = design.signals[node.signal.Index()];
      if (s.hvl_kind != ir::HvlKind::kNone || !s.embedded_handle_offsets.empty() || s.is_real ||
          s.width == 0u || s.width > 256u) {
        return 0u;
      }
      return s.width;
    }
    case kExprIdx<ir::UnaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::UnaryIrExpr>>(expr->node);
      if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
          node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec ||
          node.operand == nullptr) {
        return 0u;
      }
      const uint32_t ow = CheckFast4WidePureExprWidth(node.operand.get(), design);
      if (ow == 0u) return 0u;
      return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot)
                 ? ow
                 : 1u;
    }
    case kExprIdx<ir::BinaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::BinaryIrExpr>>(expr->node);
      if (node.op == ir::IrBinaryOp::kDiv || node.op == ir::IrBinaryOp::kMod ||
          node.op == ir::IrBinaryOp::kPow || node.lhs == nullptr || node.rhs == nullptr) {
        return 0u;
      }
      const uint32_t lw = CheckFast4WidePureExprWidth(node.lhs.get(), design);
      const uint32_t rw = CheckFast4WidePureExprWidth(node.rhs.get(), design);
      if (lw == 0u || rw == 0u) return 0u;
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
    }
    case kExprIdx<ir::TernaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::TernaryIrExpr>>(expr->node);
      if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) return 0u;
      const uint32_t cw = CheckFast4WidePureExprWidth(node.cond.get(), design);
      const uint32_t tw = CheckFast4WidePureExprWidth(node.then_expr.get(), design);
      const uint32_t ew = CheckFast4WidePureExprWidth(node.else_expr.get(), design);
      return (cw > 0u && tw > 0u && ew > 0u) ? std::max(tw, ew) : 0u;
    }
    case kExprIdx<ir::SliceIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::SliceIrExpr>>(expr->node);
      if (node.tag_check != nullptr || node.is_real || node.is_string ||
          node.hvl_kind != ir::HvlKind::kNone || node.width == 0u || node.width > 256u ||
          node.base == nullptr || CheckFast4WidePureExprWidth(node.base.get(), design) == 0u) {
        return 0u;
      }
      if (node.lsb_expr != nullptr && CheckFast4PureExprWidth(node.lsb_expr.get(), design) == 0u) {
        return 0u;
      }
      return node.width;
    }
    case kExprIdx<ir::ConcatIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::ConcatIrExpr>>(expr->node);
      if (node.parts.empty()) return 0u;
      uint32_t sum = 0u;
      for (const ir::IrExprPtr& p : node.parts) {
        if (p == nullptr) return 0u;
        if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&p->node);
            rep != nullptr && rep->count == 0u) {
          return 0u;
        }
        const uint32_t pw = CheckFast4WidePureExprWidth(p.get(), design);
        if (pw == 0u || pw > 256u - sum) return 0u;
        sum += pw;
      }
      return (sum >= 1u && sum <= 256u) ? sum : 0u;
    }
    case kExprIdx<ir::ReplicateIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::ReplicateIrExpr>>(expr->node);
      if (node.dyn_count != nullptr || node.count == 0u || node.count > 256u ||
          node.parts.empty()) {
        return 0u;
      }
      uint32_t unit_w = 0u;
      const uint32_t max_unit = 256u / node.count;
      for (const ir::IrExprPtr& p : node.parts) {
        if (p == nullptr) return 0u;
        const uint32_t pw = CheckFast4WidePureExprWidth(p.get(), design);
        if (pw == 0u || pw > max_unit - unit_w) return 0u;
        unit_w += pw;
      }
      const uint32_t total = unit_w * node.count;
      return (total >= 1u && total <= 256u) ? total : 0u;
    }
    case kExprIdx<ir::CastIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::CastIrExpr>>(expr->node);
      if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
          node.target_width > 256u || node.operand == nullptr) {
        return 0u;
      }
      const uint32_t ow = CheckFast4WidePureExprWidth(node.operand.get(), design);
      return (ow == 0u) ? 0u : ((node.target_width > 0u) ? node.target_width : ow);
    }
    default:
      return 0u;
  }
}

/// Evaluates a statically certified wide (`<= 256`-bit) 4-state pure expression
/// using stack-resident 4-word registers. Caller must verify
/// `CertCoversSignalPlanes(cert, state)` and sample @p has_force. Sets @p bailout
/// to true if any unsupported node or width > 256 is encountered.
[[nodiscard]] Fast4Val256 EvalFast4WideExpr(const ir::IrExpr& expr, const StateBuffer& state,
                                            bool has_force, bool& bailout,
                                            const Fast4Context* ctx = nullptr) noexcept;

/// Evaluates a statically certified wide (`65..256`-bit) 4-state RTL process using
/// stack-resident `Fast4Val256` registers, returning false to fall back to the
/// general interpreter on any unsupported op or bailout condition.
[[nodiscard]] bool TryEvalFourStateWide256FastPathProcess(PureEvalCtx& pctx,
                                                          const ir::SimProcess& proc,
                                                          const DesignLayoutCertificate& cert,
                                                          bool is_eligible);

}  // namespace svpp::sim::detail
