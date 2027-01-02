/// @file kernel_ops.cpp
/// @brief Pure 4-state `Logic4` unary/binary/shift/comparison/formatting/edge-matching helpers.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

Bit4 InvertBit4(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero:
      return Bit4::kOne;
    case Bit4::kOne:
      return Bit4::kZero;
    case Bit4::kX:
    case Bit4::kZ:
      return Bit4::kX;
  }
  return Bit4::kX;
}

Bit4 EvalTriBufBit(Bit4 d, Bit4 en, bool invert_data, bool invert_en) noexcept {
  const Bit4 eff_d = invert_data ? InvertBit4(d) : (d == Bit4::kZ ? Bit4::kX : d);
  const Bit4 eff_e = invert_en ? InvertBit4(en) : en;
  if (eff_e == Bit4::kZero) {
    return Bit4::kZ;
  }
  if (eff_e == Bit4::kOne) {
    return eff_d;
  }
  // Enable is X or Z: IEEE 1800 Table 28-6 produces X (L/H collapse to X in 4-state logic).
  return Bit4::kX;
}

Logic4 FillBits(uint32_t width, Bit4 bit, bool is_signed) {
  const uint32_t w = width == 0u ? 1u : width;
  if (bit == Bit4::kZero) return Logic4::Zero(w, is_signed);
  if (bit == Bit4::kX) return Logic4::AllX(w, is_signed);
  if (bit == Bit4::kZ) return Logic4::AllZ(w, is_signed);
  if (w <= 32u) return Logic4::FromWordPair(w, is_signed, TopWordMask(w), 0u);
  if (w <= 64u) {
    const uint64_t mask = (w == 64u) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1u);
    return Logic4::FromWordPair64(w, mask, 0u, is_signed);
  }
  const size_t wc = WordCount(w);
  constexpr size_t kInlineWords = 16u;
  if (wc <= kInlineWords) {
    std::array<uint32_t, kInlineWords> ones;
    std::fill_n(ones.data(), wc, 0xFFFF'FFFFu);
    return Logic4::FromPlanesSpan(w, is_signed, {ones.data(), wc}, {});
  }
  std::vector<uint32_t> ones(wc, 0xFFFF'FFFFu);
  return Logic4::FromPlanesSpan(w, is_signed, ones, {});
}

Logic4 Bit1(Bit4 b) {
  const uint32_t v = (b == Bit4::kOne || b == Bit4::kZ) ? 1u : 0u;
  const uint32_t x = (b == Bit4::kX || b == Bit4::kZ) ? 1u : 0u;
  return Logic4::FromWordPair(1u, false, v, x);
}

Logic4 Bool1(bool v) {
  return Logic4::FromU64(1, v ? 1u : 0u, false);
}

/// Signed/unsigned comparison for arbitrary-width known 4-state vectors.
/// Returns `std::nullopt` if either operand contains X/Z.
std::optional<int> CompareLogic4(const Logic4& a, const Logic4& b, bool as_signed) {
  if (!a.IsKnown() || !b.IsKnown()) {
    return std::nullopt;
  }
  const uint32_t w = std::max(a.Width(), b.Width());
  Logic4 sa_buf;
  Logic4 sb_buf;
  const Logic4& sa = AlignRef(a, w, as_signed && a.IsSigned(), sa_buf);
  const Logic4& sb = AlignRef(b, w, as_signed && b.IsSigned(), sb_buf);
  const auto av = sa.ValWords();
  const auto bv = sb.ValWords();
  const size_t wc = av.size();
  if (as_signed) {
    const uint32_t sbit = (w - 1u) & 31u;
    const bool neg_a = ((av[wc - 1u] >> sbit) & 1u) != 0u;
    const bool neg_b = ((bv[wc - 1u] >> sbit) & 1u) != 0u;
    if (neg_a != neg_b) {
      return neg_a ? -1 : 1;
    }
  }
  for (size_t i = wc; i-- > 0u;) {
    if (av[i] != bv[i]) {
      return (av[i] > bv[i]) ? 1 : -1;
    }
  }
  return 0;
}

namespace {

std::string TrimLeadingZeros(std::string s, bool trim) {
  if (!trim) {
    return s;
  }
  size_t pos = 0;
  while (pos + 1 < s.size() && s[pos] == '0') {
    ++pos;
  }
  return s.substr(pos);
}

}  // namespace

Logic4 EvalLogicalEq(const Logic4& a, const Logic4& b, bool negate) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  Logic4 sa_buf, sb_buf;
  const Logic4& sa = AlignRef(a, w, both_signed, sa_buf);
  const Logic4& sb = AlignRef(b, w, both_signed, sb_buf);
  const auto av = sa.ValWords(), ax = sa.XzWords();
  const auto bv = sb.ValWords(), bx = sb.XzWords();
  uint32_t unk = 0u;
  for (size_t i = 0u; i < av.size(); ++i) {
    if (((av[i] ^ bv[i]) & ~ax[i] & ~bx[i]) != 0u) {
      return Bool1(negate);
    }
    unk |= ax[i] | bx[i];
  }
  return (unk != 0u) ? Bit1(Bit4::kX) : Bool1(!negate);
}

Logic4 EvalCaseEq(const Logic4& a, const Logic4& b, bool negate) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  Logic4 sa_buf, sb_buf;
  const Logic4& sa = AlignRef(a, w, both_signed, sa_buf);
  const Logic4& sb = AlignRef(b, w, both_signed, sb_buf);
  const auto av = sa.ValWords(), ax = sa.XzWords();
  const auto bv = sb.ValWords(), bx = sb.XzWords();
  for (size_t i = 0u; i < av.size(); ++i) {
    if (av[i] != bv[i] || ax[i] != bx[i]) {
      return Bool1(negate);
    }
  }
  return Bool1(!negate);
}

Logic4 EvalCaseZEq(const Logic4& a, const Logic4& b) {
  // IEEE 1800-2023 §12.5.1: `casez` treats Z/? as don't-care in EITHER selector or item;
  // X is NOT a don't-care (matches only X or Z).
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  Logic4 sa_buf, sb_buf;
  const Logic4& sa = AlignRef(a, w, both_signed, sa_buf);
  const Logic4& sb = AlignRef(b, w, both_signed, sb_buf);
  const auto av = sa.ValWords(), ax = sa.XzWords();
  const auto bv = sb.ValWords(), bx = sb.XzWords();
  for (size_t i = 0u; i < av.size(); ++i) {
    const uint32_t z_wc = (av[i] & ax[i]) | (bv[i] & bx[i]);
    if ((((av[i] ^ bv[i]) | (ax[i] ^ bx[i])) & ~z_wc) != 0u) {
      return Bool1(false);
    }
  }
  return Bool1(true);
}

Logic4 EvalCaseXEq(const Logic4& a, const Logic4& b) {
  // IEEE 1800-2023 §12.5.1: `casex` treats BOTH X and Z/? as don't-care in EITHER operand.
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  Logic4 sa_buf, sb_buf;
  const Logic4& sa = AlignRef(a, w, both_signed, sa_buf);
  const Logic4& sb = AlignRef(b, w, both_signed, sb_buf);
  const auto av = sa.ValWords(), ax = sa.XzWords();
  const auto bv = sb.ValWords(), bx = sb.XzWords();
  for (size_t i = 0u; i < av.size(); ++i) {
    const uint32_t known_both = ~(ax[i] | bx[i]);
    if (((av[i] ^ bv[i]) & known_both) != 0u) {
      return Bool1(false);
    }
  }
  return Bool1(true);
}

Logic4 EvalWildEq(const Logic4& a, const Logic4& b, bool negate) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  Logic4 sa_buf, sb_buf;
  const Logic4& sa = AlignRef(a, w, both_signed, sa_buf);
  const Logic4& sb = AlignRef(b, w, both_signed, sb_buf);
  const auto av = sa.ValWords(), ax = sa.XzWords();
  const auto bv = sb.ValWords(), bx = sb.XzWords();
  uint32_t unk = 0u;
  for (size_t i = 0u; i < av.size(); ++i) {
    const uint32_t active = ~bx[i];  // RHS X/Z is wildcard don't-care (IEEE 1800 §11.4.6).
    if (((av[i] ^ bv[i]) & active & ~ax[i]) != 0u) {
      return Bool1(negate);
    }
    unk |= ax[i] & active;
  }
  return (unk != 0u) ? Bit1(Bit4::kX) : Bool1(!negate);
}

Logic4 EvalInsideInclusiveRangeLogic4(const Logic4& lhs, const Logic4& lo, const Logic4& hi) {
  if (lo.IsKnown() && hi.IsKnown()) {
    const uint32_t bound_w = std::max(lo.Width(), hi.Width()) + 1u;
    if (EvalBinary(ir::IrBinaryOp::kGt, lo.Resize(bound_w, true), hi.Resize(bound_w, true))
            .IsTrue()) {
      return Bool1(false);
    }
  }
  const uint32_t w_lo = std::max(lhs.Width(), lo.Width()) + 1u;
  const uint32_t w_hi = std::max(lhs.Width(), hi.Width()) + 1u;
  const Logic4 ge = EvalBinary(ir::IrBinaryOp::kGe, lhs.Resize(w_lo, true), lo.Resize(w_lo, true));
  const Logic4 le = EvalBinary(ir::IrBinaryOp::kLe, lhs.Resize(w_hi, true), hi.Resize(w_hi, true));
  return EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le);
}

namespace {

bool IsKnownZero(const Logic4& v) noexcept {
  for (const uint32_t w : v.ValWords()) {
    if (w != 0u) {
      return false;
    }
  }
  return true;
}

bool IsKnownOne(const Logic4& v) noexcept {
  const auto words = v.ValWords();
  if (words.empty() || words[0] != 1u) {
    return false;
  }
  for (size_t i = 1u; i < words.size(); ++i) {
    if (words[i] != 0u) {
      return false;
    }
  }
  return true;
}

bool IsKnownAllOnes(const Logic4& v) noexcept {
  const auto vw = v.ValWords();
  const auto xw = v.XzWords();
  const size_t wc = vw.size();
  const uint32_t top = TopWordMask(v.Width());
  for (size_t i = 0u; i < wc; ++i) {
    const uint32_t m = (i + 1u == wc) ? top : 0xFFFF'FFFFu;
    if ((vw[i] & m) != m || (xw[i] & m) != 0u) {
      return false;
    }
  }
  return true;
}

std::optional<uint64_t> TrySmallU64(const Logic4& v) noexcept {
  if (!v.IsKnown()) {
    return std::nullopt;
  }
  const auto words = v.ValWords();
  for (size_t i = 2u; i < words.size(); ++i) {
    if (words[i] != 0u) {
      return std::nullopt;
    }
  }
  uint64_t out = words.empty() ? 0u : static_cast<uint64_t>(words[0]);
  if (words.size() >= 2u) {
    out |= (static_cast<uint64_t>(words[1]) << 32u);
  }
  return out;
}

bool UnsignedGte(const Logic4& a, const Logic4& b) noexcept {
  const auto av = a.ValWords();
  const auto bv = b.ValWords();
  const size_t wc = std::max(av.size(), bv.size());
  for (size_t i = wc; i-- > 0u;) {
    const uint32_t wa = (i < av.size()) ? av[i] : 0u;
    const uint32_t wb = (i < bv.size()) ? bv[i] : 0u;
    if (wa != wb) {
      return wa > wb;
    }
  }
  return true;
}

Logic4 NegateTwosComp(const Logic4& v) {
  return Logic4::Zero(v.Width(), v.IsSigned()).Sub(v);
}

Logic4 WideMulMod2W(const Logic4& a, const Logic4& b, uint32_t w, bool result_signed) {
  if (w <= 64u) {
    const uint64_t ua = a.ToU64().value_or(0u);
    const uint64_t ub = b.ToU64().value_or(0u);
    return Logic4::FromU64(w, ua * ub, result_signed);
  }
  const Logic4 sa =
      (a.Width() == w && a.IsSigned() == result_signed) ? a : a.Resize(w, result_signed);
  Logic4 acc = Logic4::Zero(w, result_signed);
  for (uint32_t i = 0u; i < w; ++i) {
    if (i < b.Width() && b.Bit(i) == Bit4::kOne) {
      acc = acc.Add(sa.Shl(i));
    }
  }
  return acc;
}

std::pair<Logic4, Logic4> WideUnsignedDivMod(const Logic4& dividend, const Logic4& divisor,
                                             uint32_t w) {
  Logic4 q = Logic4::Zero(w, false);
  // Use w+1 bits for remainder/divisor so `(r << 1) | bit` never overflows even when
  // `divisor` has its MSB set (`>= 2^(w-1)`).
  Logic4 r = Logic4::Zero(w + 1u, false);
  const Logic4 div_ext = divisor.Resize(w + 1u, false);
  for (uint32_t i = w; i-- > 0u;) {
    r = r.Shl(1u);
    r.SetBit(0u, dividend.Bit(i));
    if (UnsignedGte(r, div_ext)) {
      r = r.Sub(div_ext);
      q.SetBit(i, Bit4::kOne);
    }
  }
  return {std::move(q), r.Resize(w, false)};
}

}  // namespace

Logic4 EvalShift(const Logic4& lhs, const Logic4& rhs, ir::IrBinaryOp op) {
  if (!rhs.IsKnown()) {
    return Logic4::AllX(lhs.Width(), lhs.IsSigned());
  }
  const auto sh_opt = TrySmallU64(rhs);
  const uint32_t w = lhs.Width();
  if (!sh_opt.has_value() || *sh_opt >= w) {
    if (op == ir::IrBinaryOp::kAShr && lhs.IsSigned()) {
      return FillBits(w, lhs.Bit(w - 1), true);
    }
    return Logic4::Zero(w, lhs.IsSigned());
  }
  const auto sh = static_cast<uint32_t>(*sh_opt);
  if (op == ir::IrBinaryOp::kShl || op == ir::IrBinaryOp::kAShl) {
    return lhs.Shl(sh);
  }
  if (op == ir::IrBinaryOp::kShr || !lhs.IsSigned()) {
    return lhs.Shr(sh);
  }
  // Arithmetic right shift (`>>>`) on signed operand: word-parallel sign-bit fill.
  Logic4 out = lhs.Shr(sh);
  const Bit4 sign = lhs.Bit(w - 1u);
  if (sh == 0u || sign == Bit4::kZero) {
    return out;
  }
  const uint32_t fill_v = (sign == Bit4::kOne || sign == Bit4::kZ) ? 0xFFFF'FFFFu : 0u;
  const uint32_t fill_x = (sign == Bit4::kX || sign == Bit4::kZ) ? 0xFFFF'FFFFu : 0u;
  const uint32_t start = w - sh;
  const uint32_t top = TopWordMask(w);
  const size_t wc = WordCount(w);
  if (wc == 1u) {
    const uint32_t hi_m = (~((uint32_t{1} << start) - 1u)) & top;
    return Logic4::FromWordPair(w, true, (out.ValWord(0u) & ~hi_m) | (fill_v & hi_m),
                                (out.XzWord(0u) & ~hi_m) | (fill_x & hi_m));
  }
  auto apply_fill = [&](uint32_t* dv, uint32_t* dx) {
    std::memcpy(dv, out.ValWords().data(), wc * sizeof(uint32_t));
    std::memcpy(dx, out.XzWords().data(), wc * sizeof(uint32_t));
    size_t wi = static_cast<size_t>(start >> 5u);
    const uint32_t fb = start & 31u;
    if (fb != 0u) {
      const uint32_t hi_m = ~((uint32_t{1} << fb) - 1u);
      dv[wi] = (dv[wi] & ~hi_m) | (fill_v & hi_m);
      dx[wi] = (dx[wi] & ~hi_m) | (fill_x & hi_m);
      ++wi;
    }
    for (; wi < wc; ++wi) {
      dv[wi] = fill_v;
      dx[wi] = fill_x;
    }
    dv[wc - 1u] &= top;
    dx[wc - 1u] &= top;
  };
  constexpr size_t kInlineWords = 16u;
  if (wc <= kInlineWords) {
    std::array<uint32_t, kInlineWords> dv{};
    std::array<uint32_t, kInlineWords> dx{};
    apply_fill(dv.data(), dx.data());
    return Logic4::FromPlanesSpan(w, true, {dv.data(), wc}, {dx.data(), wc});
  }
  std::vector<uint32_t> dv(wc);
  std::vector<uint32_t> dx(wc);
  apply_fill(dv.data(), dx.data());
  return Logic4::FromPlanesSpan(w, true, dv, dx);
}

Logic4 EvalUnary(ir::IrUnaryOp op, const Logic4& v) {
  switch (op) {
    case ir::IrUnaryOp::kPlus:
      return v;
    case ir::IrUnaryOp::kMinus: {
      if (!v.IsKnown()) {
        return Logic4::AllX(v.Width(), v.IsSigned());
      }
      return Logic4::Zero(v.Width(), v.IsSigned()).Sub(v);
    }
    case ir::IrUnaryOp::kBitNot:
      return v.BitNot();
    case ir::IrUnaryOp::kLogNot: {
      if (v.IsTrue())
        return Bool1(false);
      if (v.HasUnknown())
        return Bit1(Bit4::kX);
      return Bool1(true);
    }
    case ir::IrUnaryOp::kRedAnd:
    case ir::IrUnaryOp::kRedNand: {
      const auto vw = v.ValWords(), xw = v.XzWords();
      const size_t wc = vw.size();
      const uint32_t top = TopWordMask(v.Width());
      uint32_t unk = 0u;
      for (size_t i = 0u; i < wc; ++i) {
        const uint32_t m = (i + 1u == wc) ? top : 0xFFFF'FFFFu;
        if ((~vw[i] & ~xw[i] & m) != 0u) return Bool1(op == ir::IrUnaryOp::kRedNand);
        unk |= (xw[i] & m);
      }
      return (unk != 0u) ? Bit1(Bit4::kX) : Bool1(op == ir::IrUnaryOp::kRedAnd);
    }
    case ir::IrUnaryOp::kRedOr:
    case ir::IrUnaryOp::kRedNor: {
      const auto vw = v.ValWords(), xw = v.XzWords();
      const size_t wc = vw.size();
      const uint32_t top = TopWordMask(v.Width());
      uint32_t unk = 0u;
      for (size_t i = 0u; i < wc; ++i) {
        const uint32_t m = (i + 1u == wc) ? top : 0xFFFF'FFFFu;
        if ((vw[i] & ~xw[i] & m) != 0u) return Bool1(op == ir::IrUnaryOp::kRedOr);
        unk |= (xw[i] & m);
      }
      return (unk != 0u) ? Bit1(Bit4::kX) : Bool1(op == ir::IrUnaryOp::kRedNor);
    }
    case ir::IrUnaryOp::kRedXor:
    case ir::IrUnaryOp::kRedXnor: {
      const auto vw = v.ValWords(), xw = v.XzWords();
      const size_t wc = vw.size();
      const uint32_t top = TopWordMask(v.Width());
      uint32_t parity = 0u;
      for (size_t i = 0u; i < wc; ++i) {
        const uint32_t m = (i + 1u == wc) ? top : 0xFFFF'FFFFu;
        if ((xw[i] & m) != 0u) return Bit1(Bit4::kX);
        parity ^= (vw[i] & m);
      }
      const bool odd = (static_cast<uint32_t>(std::popcount(parity)) & 1u) != 0u;
      return Bool1(op == ir::IrUnaryOp::kRedXor ? odd : !odd);
    }
    case ir::IrUnaryOp::kPostInc:
    case ir::IrUnaryOp::kPreInc:
    case ir::IrUnaryOp::kPostDec:
    case ir::IrUnaryOp::kPreDec:
      return v;
  }
  return v;
}

Logic4 EvalBinary(ir::IrBinaryOp op, const Logic4& a, const Logic4& b) {
  // Comparisons & logical ops produce 1-bit unsigned results.
  switch (op) {
    case ir::IrBinaryOp::kLogAnd: {
      const bool a_zero = a.IsKnown() && !a.IsTrue();
      const bool b_zero = b.IsKnown() && !b.IsTrue();
      if (a_zero || b_zero)
        return Bool1(false);
      if (a.IsTrue() && b.IsTrue())
        return Bool1(true);
      return Bit1(Bit4::kX);
    }
    case ir::IrBinaryOp::kLogOr: {
      if (a.IsTrue() || b.IsTrue())
        return Bool1(true);
      if (a.IsKnown() && b.IsKnown())
        return Bool1(false);
      return Bit1(Bit4::kX);
    }
    case ir::IrBinaryOp::kImplies: {
      if ((a.IsKnown() && !a.IsTrue()) || b.IsTrue())
        return Bool1(true);
      if (a.IsTrue() && b.IsKnown() && !b.IsTrue())
        return Bool1(false);
      return Bit1(Bit4::kX);
    }
    case ir::IrBinaryOp::kIff: {
      const bool a_det = a.IsTrue() || a.IsKnown();
      const bool b_det = b.IsTrue() || b.IsKnown();
      if (!a_det || !b_det)
        return Bit1(Bit4::kX);
      return Bool1(a.IsTrue() == b.IsTrue());
    }
    case ir::IrBinaryOp::kEq:
      return EvalLogicalEq(a, b, false);
    case ir::IrBinaryOp::kNeq:
      return EvalLogicalEq(a, b, true);
    case ir::IrBinaryOp::kCaseEq:
      return EvalCaseEq(a, b, false);
    case ir::IrBinaryOp::kCaseNeq:
      return EvalCaseEq(a, b, true);
    case ir::IrBinaryOp::kWildEq:
      return EvalWildEq(a, b, false);
    case ir::IrBinaryOp::kWildNeq:
      return EvalWildEq(a, b, true);
    case ir::IrBinaryOp::kLt:
    case ir::IrBinaryOp::kLe:
    case ir::IrBinaryOp::kGt:
    case ir::IrBinaryOp::kGe: {
      const bool both_signed = a.IsSigned() && b.IsSigned();
      const auto cmp = CompareLogic4(a, b, both_signed);
      if (!cmp.has_value())
        return Bit1(Bit4::kX);
      if (op == ir::IrBinaryOp::kLt)
        return Bool1(*cmp < 0);
      if (op == ir::IrBinaryOp::kLe)
        return Bool1(*cmp <= 0);
      if (op == ir::IrBinaryOp::kGt)
        return Bool1(*cmp > 0);
      return Bool1(*cmp >= 0);
    }
    case ir::IrBinaryOp::kShl:
    case ir::IrBinaryOp::kShr:
    case ir::IrBinaryOp::kAShl:
    case ir::IrBinaryOp::kAShr:
      return EvalShift(a, b, op);
    case ir::IrBinaryOp::kPow: {
      // IEEE 1800-2023 §11.4.3 / §11.8.1 / Table 11-4 & Table 11-21:
      // Result width and signedness follow LHS only (RHS is self-determined).
      const uint32_t w = a.Width();
      const bool sg = a.IsSigned();
      if (!a.IsKnown() || !b.IsKnown())
        return Logic4::AllX(w, sg);
      if (b.IsSigned() && b.Bit(b.Width() - 1u) == Bit4::kOne) {
        // IEEE 1800-2023 Table 11-4: negative exponent rules (distinguish signed vs unsigned base).
        if (IsKnownZero(a))
          return Logic4::AllX(w, sg);
        if (IsKnownOne(a))
          return Logic4::FromU64(w, 1u, sg);
        if (a.IsSigned() && IsKnownAllOnes(a))
          return Logic4::FromI64(w, (b.Bit(0u) == Bit4::kOne) ? -1 : 1, sg);
        return Logic4::Zero(w, sg);
      }
      // Arbitrary-width binary exponentiation-by-squaring mod 2^w.
      Logic4 res = Logic4::FromU64(w, 1u, sg);
      Logic4 base = a.Resize(w, sg);
      uint32_t exp_bits = b.Width();
      while (exp_bits > 0u && b.Bit(exp_bits - 1u) == Bit4::kZero) {
        --exp_bits;
      }
      for (uint32_t bit = 0u; bit < exp_bits; ++bit) {
        if (b.Bit(bit) == Bit4::kOne) {
          res = WideMulMod2W(res, base, w, sg);
        }
        if (bit + 1u < exp_bits) {
          base = WideMulMod2W(base, base, w, sg);
        }
      }
      return res;
    }
    default:
      break;
  }

  const uint32_t w = std::max(a.Width(), b.Width());
  const bool both_signed = a.IsSigned() && b.IsSigned();
  Logic4 sa_buf, sb_buf;
  const Logic4& sa = AlignRef(a, w, both_signed, sa_buf);
  const Logic4& sb = AlignRef(b, w, both_signed, sb_buf);

  switch (op) {
    case ir::IrBinaryOp::kBitAnd:
      return sa.BitAnd(sb);
    case ir::IrBinaryOp::kBitOr:
      return sa.BitOr(sb);
    case ir::IrBinaryOp::kBitXor:
      return sa.BitXor(sb);
    case ir::IrBinaryOp::kBitXnor:
      return sa.BitXor(sb).BitNot();
    case ir::IrBinaryOp::kAdd:
      return sa.Add(sb);
    case ir::IrBinaryOp::kSub:
      return sa.Sub(sb);
    case ir::IrBinaryOp::kMul: {
      if (!sa.IsKnown() || !sb.IsKnown())
        return Logic4::AllX(w, both_signed);
      return WideMulMod2W(sa, sb, w, both_signed);
    }
    case ir::IrBinaryOp::kDiv:
    case ir::IrBinaryOp::kMod: {
      if (!sa.IsKnown() || !sb.IsKnown())
        return Logic4::AllX(w, both_signed);
      if (w <= 64u) {
        if (both_signed) {
          const auto ia = static_cast<int64_t>(sa.Resize(64, true).ToU64().value_or(0));
          const auto ib = static_cast<int64_t>(sb.Resize(64, true).ToU64().value_or(0));
          if (ib == 0)
            return Logic4::AllX(w, true);
          if (ia == std::numeric_limits<int64_t>::min() && ib == -1) {
            return (op == ir::IrBinaryOp::kDiv) ? Logic4::FromI64(w, ia, true)
                                                : Logic4::Zero(w, true);
          }
          const int64_t res = (op == ir::IrBinaryOp::kDiv) ? (ia / ib) : (ia % ib);
          return Logic4::FromI64(w, res, true);
        }
        const uint64_t ua = sa.ToU64().value_or(0);
        const uint64_t ub = sb.ToU64().value_or(0);
        if (ub == 0)
          return Logic4::AllX(w, false);
        const uint64_t res = (op == ir::IrBinaryOp::kDiv) ? (ua / ub) : (ua % ub);
        return Logic4::FromU64(w, res, false);
      }
      if (IsKnownZero(sb))
        return Logic4::AllX(w, both_signed);
      if (both_signed) {
        const bool neg_a = (sa.Bit(w - 1u) == Bit4::kOne);
        const bool neg_b = (sb.Bit(w - 1u) == Bit4::kOne);
        const Logic4 abs_a = (neg_a ? NegateTwosComp(sa) : sa).Resize(w, false);
        const Logic4 abs_b = (neg_b ? NegateTwosComp(sb) : sb).Resize(w, false);
        auto [q_u, r_u] = WideUnsignedDivMod(abs_a, abs_b, w);
        const Logic4 q = (neg_a != neg_b) ? NegateTwosComp(q_u) : std::move(q_u);
        const Logic4 r = neg_a ? NegateTwosComp(r_u) : std::move(r_u);
        return (op == ir::IrBinaryOp::kDiv ? q : r).Resize(w, true);
      }
      auto [q_u, r_u] = WideUnsignedDivMod(sa, sb, w);
      return (op == ir::IrBinaryOp::kDiv) ? std::move(q_u) : std::move(r_u);
    }
    default:
      return Logic4::AllX(w, both_signed);
  }
}

std::string FormatBinary(const Logic4& v, bool trim_zeros) {
  std::string s;
  s.reserve(v.Width());
  for (uint32_t i = v.Width(); i-- > 0;) {
    s.push_back(Bit4ToChar(v.Bit(i)));
  }
  return TrimLeadingZeros(std::move(s), trim_zeros);
}

std::string FormatHex(const Logic4& v, bool trim_zeros) {
  const uint32_t nibbles = (v.Width() + 3u) / 4u;
  std::string s;
  s.reserve(nibbles);
  for (uint32_t n = nibbles; n-- > 0;) {
    uint32_t val = 0;
    uint32_t x_cnt = 0;
    uint32_t z_cnt = 0;
    uint32_t active = 0;
    for (uint32_t b = 0; b < 4u; ++b) {
      const uint32_t bit_idx = n * 4u + b;
      if (bit_idx >= v.Width()) {
        continue;
      }
      ++active;
      const Bit4 bit = v.Bit(bit_idx);
      if (bit == Bit4::kOne)
        val |= (1u << b);
      else if (bit == Bit4::kX)
        ++x_cnt;
      else if (bit == Bit4::kZ)
        ++z_cnt;
    }
    if (x_cnt > 0u) {
      s.push_back((x_cnt == active) ? 'x' : 'X');
    } else if (z_cnt > 0u) {
      s.push_back((z_cnt == active) ? 'z' : 'Z');
    } else {
      static constexpr std::string_view kHex = "0123456789abcdef";
      s.push_back(kHex[val]);
    }
  }
  return TrimLeadingZeros(std::move(s), trim_zeros);
}

std::string FormatDecimal(const Logic4& v, bool zero_width) {
  if (!v.IsKnown()) {
    bool all_z = true;
    for (uint32_t i = 0; i < v.Width(); ++i) {
      if (v.Bit(i) != Bit4::kZ) {
        all_z = false;
        break;
      }
    }
    return all_z ? "z" : "x";
  }
  if (v.Width() > 64u) {
    // Divide the unsigned magnitude in base 2^32, preserving all bits (including
    // the most negative signed value, whose magnitude needs the sign bit).
    const bool negative = v.IsSigned() && v.Bit(v.Width() - 1u) == Bit4::kOne;
    const Logic4 magnitude = negative ? NegateTwosComp(v) : v;
    const auto words = magnitude.ValWords();
    std::vector<uint32_t> quotient(words.begin(), words.end());
    std::string digits;
    do {
      uint64_t rem = 0;
      for (size_t i = quotient.size(); i > 0; --i) {
        const uint64_t dividend = (rem << 32u) | quotient[i - 1];
        quotient[i - 1] = static_cast<uint32_t>(dividend / 10u);
        rem = dividend % 10u;
      }
      digits.push_back(static_cast<char>('0' + rem));
      while (!quotient.empty() && quotient.back() == 0u) {
        quotient.pop_back();
      }
    } while (!quotient.empty());
    if (negative) {
      digits.push_back('-');
    }
    std::ranges::reverse(digits);
    return digits;
  }
  std::string s;
  if (v.IsSigned()) {
    const auto wide = v.Resize(64, true).ToU64().value_or(0);
    s = fmt::format("{}", static_cast<int64_t>(wide));
  } else {
    s = fmt::format("{}", v.ToU64().value_or(0));
  }
  (void)zero_width;
  return s;
}

bool MatchesEdge(ir::IrEdge edge, Bit4 old_lsb, Bit4 new_lsb) noexcept {
  switch (edge) {
    case ir::IrEdge::kLevel:
      return true;
    case ir::IrEdge::kPosedge:
      return (old_lsb == Bit4::kZero && new_lsb != Bit4::kZero) ||
             (old_lsb != Bit4::kOne && new_lsb == Bit4::kOne);
    case ir::IrEdge::kNegedge:
      return (old_lsb == Bit4::kOne && new_lsb != Bit4::kOne) ||
             (old_lsb != Bit4::kZero && new_lsb == Bit4::kZero);
    case ir::IrEdge::kEdge:
      // IEEE 1800-2023 §9.4.2: `edge` triggers on any posedge or negedge (not x<->z).
      return MatchesEdge(ir::IrEdge::kPosedge, old_lsb, new_lsb) ||
             MatchesEdge(ir::IrEdge::kNegedge, old_lsb, new_lsb);
  }
  return false;
}

bool IsAmbiguousEdge(ir::IrEdge edge, Bit4 old_lsb, Bit4 new_lsb) noexcept {
  if (edge == ir::IrEdge::kLevel || !MatchesEdge(edge, old_lsb, new_lsb)) {
    return false;
  }
  return old_lsb == Bit4::kX || old_lsb == Bit4::kZ || new_lsb == Bit4::kX || new_lsb == Bit4::kZ;
}

Bit4 MergeTMergeBit(Bit4 a, Bit4 b) noexcept {
  return (a == b && (a == Bit4::kZero || a == Bit4::kOne)) ? a : Bit4::kX;
}

Logic4 MergeTMergeLogic4(const Logic4& a, const Logic4& b) {
  return Logic4::TMerge(a, b);
}

bool MatchesKnownBits(const Logic4& pat, int64_t val) noexcept {
  return pat.MatchesKnownBits(val);
}

Logic4 EvalTolRangeLogic4(const Logic4& lhs, const Logic4& val, const Logic4& tol, bool is_pct) {
  if (!lhs.IsKnown() || !val.IsKnown() || !tol.IsKnown()) {
    return Bit1(Bit4::kX);
  }
  const uint32_t w = is_pct ? (std::max(lhs.Width(), val.Width() + tol.Width()) + 16u)
                            : (std::max({lhs.Width(), val.Width(), tol.Width()}) + 2u);
  Logic4 x = lhs.Resize(w, lhs.IsSigned()).Resize(w, true);
  Logic4 center = val.Resize(w, val.IsSigned()).Resize(w, true);
  Logic4 delta = tol.Resize(w, tol.IsSigned()).Resize(w, true);
  if (is_pct) {
    const Logic4 abs_v = (center.Bit(w - 1u) == Bit4::kOne) ? NegateTwosComp(center) : center;
    const Logic4 c100 = Logic4::FromI64(w, 100, true);
    x = x.Mul(c100);
    center = center.Mul(c100);
    delta = abs_v.Mul(delta);
  }
  return EvalBinary(ir::IrBinaryOp::kLogAnd, EvalBinary(ir::IrBinaryOp::kGe, x, center.Sub(delta)),
                    EvalBinary(ir::IrBinaryOp::kLe, x, center.Add(delta)));
}

}  // namespace svpp::sim::detail
