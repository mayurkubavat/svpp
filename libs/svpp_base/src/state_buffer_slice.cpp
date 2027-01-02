/// @file state_buffer_slice.cpp
/// @brief Word-parallel force-aware bit-slice extraction directly from
///        `svpp::StateBuffer` planar word buffers.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "svpp/base/state_buffer.hpp"

namespace svpp {

namespace {

constexpr size_t kInlineSliceWords = 16u;  // 512 bits with zero heap allocation.

[[nodiscard]] constexpr uint32_t Mask32Bits(uint32_t n) noexcept {
  return (n >= 32u) ? 0xFFFF'FFFFu : ((n == 0u) ? 0u : ((uint32_t{1} << n) - 1u));
}

[[nodiscard]] constexpr uint64_t Mask64Bits(uint32_t n) noexcept {
  return (n >= 64u) ? ~uint64_t{0} : ((n == 0u) ? 0u : ((uint64_t{1} << n) - 1u));
}

struct ClippedRange {
  uint32_t src_bit_offset = 0;  ///< Canonical bit offset in source signal `[0, sig_width)`.
  uint32_t dst_bit_offset = 0;  ///< Bit offset in destination slice `[0, width)`.
  uint32_t copy_width = 0;      ///< Number of in-bounds bits to copy (`>= 1`).
};

/// Overflow-free intersection of `[phys_lsb, phys_lsb + width)` with
/// `[max(0, clip_lo), clamp(clip_hi, 0, sig_width))`. Negative `clip_hi`
/// clamps to `0` (empty) and never acts as unbounded.
[[nodiscard]] std::optional<ClippedRange> ClipSliceRange(int64_t phys_lsb, uint32_t width,
                                                         int64_t clip_lo, int64_t clip_hi,
                                                         uint32_t sig_width) noexcept {
  if (width == 0u || sig_width == 0u) {
    return std::nullopt;
  }
  const int64_t sw = static_cast<int64_t>(sig_width);
  const int64_t eff_lo = std::max<int64_t>(0, clip_lo);
  const int64_t eff_hi = std::max<int64_t>(0, std::min<int64_t>(clip_hi, sw));
  if (eff_lo >= eff_hi) {
    return std::nullopt;
  }
  const int64_t w64 = static_cast<int64_t>(width);
  if (phys_lsb >= eff_hi || phys_lsb <= eff_lo - w64) {
    return std::nullopt;
  }
  const int64_t lo = std::max<int64_t>(phys_lsb, eff_lo);
  const int64_t hi = std::min<int64_t>(phys_lsb + w64, eff_hi);
  if (lo >= hi) {
    return std::nullopt;
  }
  return ClippedRange{
      .src_bit_offset = static_cast<uint32_t>(lo),
      .dst_bit_offset = static_cast<uint32_t>(lo - phys_lsb),
      .copy_width = static_cast<uint32_t>(hi - lo),
  };
}

[[nodiscard]] inline std::pair<uint32_t, uint32_t> LoadEffWord(
    const uint32_t* val_w, const uint32_t* xz_w, const uint32_t* fm_w, const uint32_t* fv_w,
    const uint32_t* fx_w, bool forced, size_t widx) noexcept {
  if (!forced) {
    return {val_w[widx], xz_w[widx]};
  }
  const uint32_t fm = fm_w[widx];
  return {(val_w[widx] & ~fm) | (fv_w[widx] & fm), (xz_w[widx] & ~fm) | (fx_w[widx] & fm)};
}

/// Copies `bit_count` effective bits from signal words into `(dst_v, dst_x)` starting at
/// `dst_bit`, blending force planes on-the-fly only for touched source words.
void CopyEffectiveBitRange(uint32_t* dst_v, uint32_t* dst_x, uint32_t dst_bit,
                           const uint32_t* val_w, const uint32_t* xz_w, const uint32_t* fm_w,
                           const uint32_t* fv_w, const uint32_t* fx_w, bool forced,
                           uint32_t src_word_count, uint32_t src_bit, uint32_t bit_count) noexcept {
  if (bit_count == 0u) {
    return;
  }

  // Word-aligned fast path: bulk `std::memcpy` when unforced, per-word blend when forced.
  if ((dst_bit & 31u) == 0u && (src_bit & 31u) == 0u) {
    const size_t dw = static_cast<size_t>(dst_bit >> 5u);
    const size_t sw = static_cast<size_t>(src_bit >> 5u);
    const uint32_t full_words = bit_count >> 5u;
    const uint32_t rem_bits = bit_count & 31u;
    if (!forced) {
      if (full_words > 0u) {
        const size_t bytes = static_cast<size_t>(full_words) * sizeof(uint32_t);
        std::memcpy(dst_v + dw, val_w + sw, bytes);
        std::memcpy(dst_x + dw, xz_w + sw, bytes);
      }
      if (rem_bits > 0u) {
        const uint32_t m = Mask32Bits(rem_bits);
        const size_t d_tail = dw + static_cast<size_t>(full_words);
        const size_t s_tail = sw + static_cast<size_t>(full_words);
        dst_v[d_tail] = (dst_v[d_tail] & ~m) | (val_w[s_tail] & m);
        dst_x[d_tail] = (dst_x[d_tail] & ~m) | (xz_w[s_tail] & m);
      }
    } else {
      for (uint32_t k = 0u; k < full_words; ++k) {
        const auto [bv, bx] = LoadEffWord(val_w, xz_w, fm_w, fv_w, fx_w, true, sw + k);
        dst_v[dw + k] = bv;
        dst_x[dw + k] = bx;
      }
      if (rem_bits > 0u) {
        const uint32_t m = Mask32Bits(rem_bits);
        const size_t d_tail = dw + static_cast<size_t>(full_words);
        const size_t s_tail = sw + static_cast<size_t>(full_words);
        const auto [bv, bx] = LoadEffWord(val_w, xz_w, fm_w, fv_w, fx_w, true, s_tail);
        dst_v[d_tail] = (dst_v[d_tail] & ~m) | (bv & m);
        dst_x[d_tail] = (dst_x[d_tail] & ~m) | (bx & m);
      }
    }
    return;
  }

  // General unaligned word-by-word copy with shifts strictly in `[0..31]`.
  uint64_t d_pos = static_cast<uint64_t>(dst_bit);
  uint64_t s_pos = static_cast<uint64_t>(src_bit);
  uint32_t remaining = bit_count;
  while (remaining > 0u) {
    const size_t dw = static_cast<size_t>(d_pos >> 5u);
    const uint32_t d_off = static_cast<uint32_t>(d_pos & 31u);
    const uint32_t chunk = std::min(remaining, 32u - d_off);

    const size_t sw = static_cast<size_t>(s_pos >> 5u);
    const uint32_t s_off = static_cast<uint32_t>(s_pos & 31u);
    const auto [v0, x0] = LoadEffWord(val_w, xz_w, fm_w, fv_w, fx_w, forced, sw);
    uint32_t v_bits = v0 >> s_off;
    uint32_t x_bits = x0 >> s_off;
    if (s_off + chunk > 32u && (sw + 1u) < static_cast<size_t>(src_word_count)) {
      const auto [v1, x1] = LoadEffWord(val_w, xz_w, fm_w, fv_w, fx_w, forced, sw + 1u);
      const uint32_t lshift = 32u - s_off;  // Guaranteed in [1..31].
      v_bits |= (v1 << lshift);
      x_bits |= (x1 << lshift);
    }
    const uint32_t cmask = Mask32Bits(chunk);
    v_bits &= cmask;
    x_bits &= cmask;

    if (chunk == 32u) {
      dst_v[dw] = v_bits;
      dst_x[dw] = x_bits;
    } else {
      const uint32_t dmask = cmask << d_off;
      dst_v[dw] = (dst_v[dw] & ~dmask) | (v_bits << d_off);
      dst_x[dw] = (dst_x[dw] & ~dmask) | (x_bits << d_off);
    }

    d_pos += chunk;
    s_pos += chunk;
    remaining -= chunk;
  }
}

}  // namespace

std::pair<uint64_t, uint64_t> StateBuffer::ReadEffectiveSlice64Unchecked(
    SignalId id, uint32_t phys_lsb, uint32_t width) const noexcept {
  if (width == 0u) {
    return {0u, 0u};
  }
  const SignalLayout& lay = signals_[id.Index()];
  const size_t off = static_cast<size_t>(lay.word_offset);
  const uint32_t first_word = phys_lsb >> 5u;
  const uint32_t bit_in_word = phys_lsb & 31u;
  const uint32_t last_word = (phys_lsb + width - 1u) >> 5u;
  const uint32_t nwords = last_word - first_word + 1u;
  const bool forced = IsSignalForcedFast(id);
  const uint32_t* const vw = val_words_.data() + off;
  const uint32_t* const xw = xz_words_.data() + off;
  const uint32_t* const fm = forced ? (force_mask_.data() + off) : nullptr;
  const uint32_t* const fv = forced ? (force_val_.data() + off) : nullptr;
  const uint32_t* const fx = forced ? (force_xz_.data() + off) : nullptr;

  const auto [v0, x0] = LoadEffWord(vw, xw, fm, fv, fx, forced, first_word);
  uint64_t rv = static_cast<uint64_t>(v0) >> bit_in_word;
  uint64_t rx = static_cast<uint64_t>(x0) >> bit_in_word;
  if (nwords >= 2u) {
    const auto [v1, x1] = LoadEffWord(vw, xw, fm, fv, fx, forced, first_word + 1u);
    rv |= static_cast<uint64_t>(v1) << (32u - bit_in_word);
    rx |= static_cast<uint64_t>(x1) << (32u - bit_in_word);
  }
  if (nwords == 3u) {
    const auto [v2, x2] = LoadEffWord(vw, xw, fm, fv, fx, forced, first_word + 2u);
    rv |= static_cast<uint64_t>(v2) << (64u - bit_in_word);
    rx |= static_cast<uint64_t>(x2) << (64u - bit_in_word);
  }
  const uint64_t m = Mask64Bits(width);
  return {rv & m, rx & m};
}

Result<Logic4> StateBuffer::ReadEffectiveClippedSlice(SignalId id, int64_t phys_lsb, uint32_t width,
                                                      int64_t clip_lo, int64_t clip_hi,
                                                      bool result_signed, bool four_state) const {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  if (width == 0u) {
    return four_state ? Logic4::AllX(1u, result_signed) : Logic4::Zero(1u, result_signed);
  }
  const SignalLayout& lay = signals_[id.Index()];
  const auto cl = ClipSliceRange(phys_lsb, width, clip_lo, clip_hi, lay.width);
  if (!cl.has_value()) {
    return four_state ? Logic4::AllX(width, result_signed) : Logic4::Zero(width, result_signed);
  }

  const size_t off = static_cast<size_t>(lay.word_offset);
  const bool forced = IsSignalForcedFast(id);
  const uint32_t* const vw = val_words_.data() + off;
  const uint32_t* const xw = xz_words_.data() + off;
  const uint32_t* const fm = forced ? (force_mask_.data() + off) : nullptr;
  const uint32_t* const fv = forced ? (force_val_.data() + off) : nullptr;
  const uint32_t* const fx = forced ? (force_xz_.data() + off) : nullptr;

  // 1-bit fast path.
  if (width == 1u) {
    const size_t sw = static_cast<size_t>(cl->src_bit_offset >> 5u);
    const uint32_t sbit = cl->src_bit_offset & 31u;
    const auto [sv, sx] = LoadEffWord(vw, xw, fm, fv, fx, forced, sw);
    return Logic4::FromWordPair(1u, result_signed, (sv >> sbit) & 1u, (sx >> sbit) & 1u);
  }

  // <= 32-bit fast path.
  if (width <= 32u) {
    const size_t first_sw = static_cast<size_t>(cl->src_bit_offset >> 5u);
    const uint32_t s_off = cl->src_bit_offset & 31u;
    const auto [v0, x0] = LoadEffWord(vw, xw, fm, fv, fx, forced, first_sw);
    uint32_t sv = v0 >> s_off;
    uint32_t sx = x0 >> s_off;
    if (s_off + cl->copy_width > 32u) {
      const auto [v1, x1] = LoadEffWord(vw, xw, fm, fv, fx, forced, first_sw + 1u);
      const uint32_t lshift = 32u - s_off;
      sv |= (v1 << lshift);
      sx |= (x1 << lshift);
    }
    const uint32_t cm = Mask32Bits(cl->copy_width);
    sv &= cm;
    sx &= cm;
    if (cl->dst_bit_offset == 0u && cl->copy_width == width) {
      return Logic4::FromWordPair(width, result_signed, sv, sx);
    }
    const uint32_t top = TopWordMask(width);
    const uint32_t dm = cm << cl->dst_bit_offset;
    const uint32_t out_v = (sv << cl->dst_bit_offset) & top;
    const uint32_t out_x = (((four_state ? top : 0u) & ~dm) | (sx << cl->dst_bit_offset)) & top;
    return Logic4::FromWordPair(width, result_signed, out_v, out_x);
  }

  // <= 64-bit fast path.
  if (width <= 64u) {
    const auto [sv, sx] = ReadEffectiveSlice64Unchecked(id, cl->src_bit_offset, cl->copy_width);
    if (cl->dst_bit_offset == 0u && cl->copy_width == width) {
      return Logic4::FromWordPair64(width, sv, sx, result_signed);
    }
    const uint64_t top64 = Mask64Bits(width);
    const uint64_t dm = Mask64Bits(cl->copy_width) << cl->dst_bit_offset;
    const uint64_t out_v = (sv << cl->dst_bit_offset) & top64;
    const uint64_t out_x = (((four_state ? top64 : 0u) & ~dm) | (sx << cl->dst_bit_offset)) & top64;
    return Logic4::FromWordPair64(width, out_v, out_x, result_signed);
  }

  // > 64-bit multi-word path: 512-bit inline stack buffer, heap fallback above 512 bits.
  const size_t out_wc = WordCount(width);
  std::array<uint32_t, kInlineSliceWords> inline_v{};
  std::array<uint32_t, kInlineSliceWords> inline_x{};
  std::vector<uint32_t> heap_v;
  std::vector<uint32_t> heap_x;
  uint32_t* dst_v = inline_v.data();
  uint32_t* dst_x = inline_x.data();
  const bool full_cover = (cl->dst_bit_offset == 0u && cl->copy_width == width);
  const bool fill_x = four_state && !full_cover;
  if (out_wc > kInlineSliceWords) {
    heap_v.assign(out_wc, 0u);
    heap_x.assign(out_wc, fill_x ? 0xFFFF'FFFFu : 0u);
    dst_v = heap_v.data();
    dst_x = heap_x.data();
  } else if (fill_x) {
    std::fill_n(dst_x, out_wc, 0xFFFF'FFFFu);
  }

  CopyEffectiveBitRange(dst_v, dst_x, cl->dst_bit_offset, vw, xw, fm, fv, fx, forced,
                        lay.word_count, cl->src_bit_offset, cl->copy_width);
  const uint32_t top = TopWordMask(width);
  dst_v[out_wc - 1u] &= top;
  dst_x[out_wc - 1u] &= top;
  return Logic4::FromPlanesSpan(width, result_signed, {dst_v, out_wc}, {dst_x, out_wc});
}

Result<Logic4> StateBuffer::ReadEffectiveSlice(SignalId id, int64_t phys_lsb, uint32_t width,
                                               bool result_signed, bool four_state) const {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  return ReadEffectiveClippedSlice(id, phys_lsb, width, 0, static_cast<int64_t>(lay.width),
                                   result_signed, four_state);
}

}  // namespace svpp
