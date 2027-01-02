// =============================================================================
// svpp_sim/src/kernel_template_bc_ops.hpp — Extended Bytecode VM Operation Helpers
// =============================================================================

/// @file kernel_template_bc_ops.hpp
/// @brief Inline 4-state bytecode VM execution helpers for wide signal slices,
///        fixed unpacked array reads, pure bit-vector system functions, and
///        IEEE 1800-2023 §11.4.13 inclusive `inside` range checks.

#pragma once

#include <bit>
#include <cstdint>
#include <span>
#include <utility>

#include "kernel_fastpath_4s.hpp"
#include "kernel_internal.hpp"
#include "kernel_template_bc.hpp"

namespace svpp::sim::detail {

/// Extracts @p w bits (`1..64`) starting at @p bit_lo from contiguous 32-bit planar `(vw, xw)`.
[[nodiscard]] inline std::pair<uint64_t, uint64_t> ExtractBcSlice64FromWords(
    const uint32_t* vw, const uint32_t* xw, uint32_t bit_lo, uint32_t w) noexcept {
  const uint32_t first_word = bit_lo >> 5u;
  const uint32_t bit_in_word = bit_lo & 31u;
  const uint32_t last_word = (bit_lo + w - 1u) >> 5u;
  const uint32_t nwords = last_word - first_word + 1u;
  uint64_t rv = static_cast<uint64_t>(vw[first_word]) >> bit_in_word;
  uint64_t rx = static_cast<uint64_t>(xw[first_word]) >> bit_in_word;
  if (nwords >= 2u) {
    rv |= static_cast<uint64_t>(vw[first_word + 1u]) << (32u - bit_in_word);
    rx |= static_cast<uint64_t>(xw[first_word + 1u]) << (32u - bit_in_word);
  }
  if (nwords == 3u) {
    rv |= static_cast<uint64_t>(vw[first_word + 2u]) << (64u - bit_in_word);
    rx |= static_cast<uint64_t>(xw[first_word + 2u]) << (64u - bit_in_word);
  }
  const uint64_t m = Fast4Mask64(w);
  return {rv & m, rx & m};
}

/// Reads @p w bits (`1..64`) starting at @p bit_lo from wide signal @p wb (force-aware).
template <bool HasForce>
[[nodiscard]] inline std::pair<uint64_t, uint64_t> ReadBcWideSlice64(
    const StateBuffer& state, std::span<const uint32_t> val_w, std::span<const uint32_t> xz_w,
    const BcWideSigBinding& wb, uint32_t bit_lo, uint32_t w) noexcept {
  if constexpr (HasForce) {
    if (state.IsForced(wb.sig)) [[unlikely]] {
      uint64_t rv = 0u;
      uint64_t rx = 0u;
      for (uint32_t b = 0u; b < w; ++b) {
        const Bit4 bit = state.ReadEffectiveBit(wb.sig, static_cast<int64_t>(bit_lo + b));
        if (bit == Bit4::kOne || bit == Bit4::kZ) rv |= (uint64_t{1} << b);
        if (bit == Bit4::kX || bit == Bit4::kZ) rx |= (uint64_t{1} << b);
      }
      return {rv, rx};
    }
  }
  const size_t off = static_cast<size_t>(wb.word_offset);
  return ExtractBcSlice64FromWords(val_w.data() + off, xz_w.data() + off, bit_lo, w);
}

/// Executes `BcOp::kLoadWideSliceConst` into a normalized `BcReg`.
template <bool HasForce>
[[nodiscard]] inline BcReg EvalBcWideConstSlice(const StateBuffer& state,
                                                std::span<const uint32_t> val_w,
                                                std::span<const uint32_t> xz_w,
                                                std::span<const BcWideSigBinding> wide_bindings,
                                                const BcWideConstSliceMeta& meta) noexcept {
  const BcWideSigBinding& wb = wide_bindings[meta.wide_slot];
  const auto [sv, sx] =
      ReadBcWideSlice64<HasForce>(state, val_w, xz_w, wb, meta.bit_lo, meta.write_width);
  if (meta.src_bit_offset == 0u && meta.write_width == meta.width) [[likely]] {
    return {.val = sv, .xz = sx};
  }
  const uint64_t wm_full = Fast4Mask64(meta.width);
  const uint64_t dm = Fast4Mask64(meta.write_width) << meta.src_bit_offset;
  BcReg out{.val = 0u, .xz = (meta.four_state != 0u) ? wm_full : 0u};
  out.val = (out.val & ~dm) | (sv << meta.src_bit_offset);
  out.xz = (out.xz & ~dm) | (sx << meta.src_bit_offset);
  return out;
}

/// Executes `BcOp::kLoadWideSliceDyn` into a normalized `BcReg`.
template <bool HasForce>
[[nodiscard]] inline BcReg EvalBcWideDynSlice(const StateBuffer& state,
                                              std::span<const uint32_t> val_w,
                                              std::span<const uint32_t> xz_w,
                                              std::span<const BcWideSigBinding> wide_bindings,
                                              const BcWideDynSliceMeta& meta,
                                              const BcReg& idx) noexcept {
  const uint64_t wm_full = Fast4Mask64(meta.width);
  const bool is_4s = (meta.flags & BcSliceMeta::kFourState) != 0u;
  BcReg out{.val = 0u, .xz = is_4s ? wm_full : 0u};
  if (idx.xz != 0u) {
    return out;
  }
  const int64_t raw_idx = ((meta.flags & BcSliceMeta::kIdxSigned) != 0u)
                              ? Fast4SignExtend64(idx.val, meta.idx_width)
                              : static_cast<int64_t>(idx.val);
  const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(meta.index_offset));
  const int64_t phys_lsb =
      ((meta.flags & BcSliceMeta::kRawZeroBased) != 0u)
          ? adj
          : (((meta.flags & BcSliceMeta::kBaseDescending) != 0u)
                 ? SubI64Wrap(adj, static_cast<int64_t>(meta.base_lsb))
                 : SubI64Wrap(static_cast<int64_t>(meta.base_lsb), adj));
  const int64_t stage_lo = SaturatingAddI64(meta.cur_off, phys_lsb);
  if (const auto cl = ClipSliceWrite(stage_lo, meta.width, meta.clip_lo, meta.clip_hi);
      cl.has_value()) {
    const BcWideSigBinding& wb = wide_bindings[meta.wide_slot];
    const auto [sv, sx] = ReadBcWideSlice64<HasForce>(state, val_w, xz_w, wb, cl->dst_bit_offset,
                                                      cl->write_width);
    const uint64_t dm = Fast4Mask64(cl->write_width) << cl->src_bit_offset;
    out.val = (out.val & ~dm) | (sv << cl->src_bit_offset);
    out.xz = (out.xz & ~dm) | (sx << cl->src_bit_offset);
  }
  return out;
}

/// Reads a single element at flattened index @p linear from fixed unpacked array @p ab.
/// Preserves lazy unallocated `--initreg` defaults (`ReadArrayElemDriven`) and element forces.
[[nodiscard]] inline BcReg ReadBcArrayElem64(const StateBuffer& state, const BcArrayBinding& ab,
                                             uint32_t linear) noexcept {
  const BcReg oob = ab.IsFourState() ? BcReg{0u, ab.width_mask} : BcReg{0u, 0u};
  if (ab.array.Index() >= state.ArrayCount()) {
    return oob;
  }
  const ArrayLayout& lay = state.ArrayLayouts()[ab.array.Index()];
  if (linear >= lay.elem_count) {
    return oob;
  }
  if (state.IsArrayElemForced(ab.array, linear)) [[unlikely]] {
    const auto fv = state.ReadArrayElem(ab.array, linear);
    if (!fv.has_value()) return oob;
    const Fast4Val u = UnpackLogic4ToFast4(*fv);
    return {.val = u.val & ab.width_mask, .xz = u.xz & ab.width_mask};
  }
  if (!lay.storage_allocated) [[unlikely]] {
    const auto dv = state.ReadArrayElemDriven(ab.array, linear);
    if (!dv.has_value()) return oob;
    const Fast4Val u = UnpackLogic4ToFast4(*dv);
    return {.val = u.val & ab.width_mask, .xz = u.xz & ab.width_mask};
  }
  const size_t base = static_cast<size_t>(lay.word_offset) +
                      static_cast<size_t>(linear) * static_cast<size_t>(lay.elem_word_count);
  const auto av = state.ArrayValWords();
  const auto ax = state.ArrayXzWords();
  if (base + lay.elem_word_count > av.size() || base + lay.elem_word_count > ax.size()) {
    return oob;
  }
  uint64_t v = static_cast<uint64_t>(av[base]);
  uint64_t x = static_cast<uint64_t>(ax[base]);
  if (lay.elem_word_count == 2u) {
    v |= static_cast<uint64_t>(av[base + 1u]) << 32u;
    x |= static_cast<uint64_t>(ax[base + 1u]) << 32u;
  }
  return {.val = v & ab.width_mask, .xz = x & ab.width_mask};
}

/// Executes `BcOp::kLoadArrDyn` across 1..8 dimensions with bounds/X checking.
[[nodiscard]] inline BcReg EvalBcArrayDynRead(const StateBuffer& state, const BcProgram& prog,
                                              std::span<const BcArrayBinding> arr_bindings,
                                              const BcReg* regs,
                                              const BcArrReadMeta& meta) noexcept {
  const BcArrayBinding& ab = arr_bindings[meta.arr_slot];
  const BcReg oob = ab.IsFourState() ? BcReg{0u, ab.width_mask} : BcReg{0u, 0u};
  const uint32_t dim_base = prog.arr_metas[meta.arr_slot].dim_offset;
  uint32_t linear = 0u;
  for (uint8_t d = 0u; d < meta.num_dims; ++d) {
    const BcReg& iv = regs[meta.idx_regs[d]];
    if (iv.xz != 0u) {
      return oob;
    }
    const bool sg = ((meta.idx_signed_mask >> d) & 1u) != 0u;
    const int64_t idx_i64 = sg ? Fast4SignExtend64(iv.val, meta.idx_widths[d])
                               : static_cast<int64_t>(iv.val);
    const BcArrayDim& dim = prog.array_dims[dim_base + d];
    uint32_t norm = 0u;
    if (dim.left <= dim.right) {
      if (idx_i64 < dim.left || idx_i64 > dim.right) return oob;
      norm = static_cast<uint32_t>(idx_i64 - dim.left);
    } else {
      if (idx_i64 > dim.left || idx_i64 < dim.right) return oob;
      norm = static_cast<uint32_t>(dim.left - idx_i64);
    }
    linear = linear * dim.count + norm;
  }
  return ReadBcArrayElem64(state, ab, linear);
}

/// Evaluates pure bit-vector system functions matching IEEE 1800-2023 §20.8 / §20.9
/// and `kernel_expr_sysfunc.cpp`.
[[nodiscard]] constexpr BcReg EvalBcSysFunc(BcSysFuncOp op, const BcReg& s,
                                            uint8_t width) noexcept {
  const uint64_t m = Fast4Mask64(width);
  const uint64_t v = s.val & m;
  const uint64_t x = s.xz & m;
  switch (op) {
    case BcSysFuncOp::kOneHot: {
      const uint32_t ones = static_cast<uint32_t>(std::popcount(v & ~x));
      return {.val = (ones == 1u) ? 1u : 0u, .xz = 0u};
    }
    case BcSysFuncOp::kOneHot0: {
      const uint32_t ones = static_cast<uint32_t>(std::popcount(v & ~x));
      return {.val = (ones <= 1u) ? 1u : 0u, .xz = 0u};
    }
    case BcSysFuncOp::kCountOnes: {
      const uint32_t ones = static_cast<uint32_t>(std::popcount(v & ~x));
      return {.val = static_cast<uint64_t>(ones), .xz = 0u};
    }
    case BcSysFuncOp::kIsUnknown:
      return {.val = (x != 0u) ? 1u : 0u, .xz = 0u};
    case BcSysFuncOp::kClog2: {
      const uint64_t clean = v & ~x;
      const uint32_t bits =
          (clean <= 1u) ? 0u : (64u - static_cast<uint32_t>(std::countl_zero(clean - 1u)));
      return {.val = static_cast<uint64_t>(bits), .xz = 0u};
    }
  }
  return {.val = 0u, .xz = 1u};
}

/// Exact mathematical comparison of two known `Fast4Val`s (handling mixed 64-bit signed/unsigned).
[[nodiscard]] constexpr int CompareBcFast4Exact(const Fast4Val& a, const Fast4Val& b) noexcept {
  const bool a_neg = a.is_signed && (((a.val >> (a.width - 1u)) & 1u) != 0u);
  const bool b_neg = b.is_signed && (((b.val >> (b.width - 1u)) & 1u) != 0u);
  if (a_neg != b_neg) return a_neg ? -1 : 1;
  if (a_neg) {
    const int64_t sa = Fast4SignExtend64(a.val, a.width);
    const int64_t sb = Fast4SignExtend64(b.val, b.width);
    return (sa < sb) ? -1 : ((sa > sb) ? 1 : 0);
  }
  const uint64_t ua = a.val & Fast4Mask64(a.width);
  const uint64_t ub = b.val & Fast4Mask64(b.width);
  return (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
}

/// Evaluates IEEE 1800-2023 §11.4.13 inclusive range `[lo:hi]` and accumulates `prev || in_r`.
[[nodiscard]] constexpr BcReg EvalBcInsideRangeAccum(const BcReg& prev, const BcReg& lhs_r,
                                                     const BcReg& lo_r, const BcReg& hi_r,
                                                     const BcInsideRangeMeta& meta) noexcept {
  const Fast4Val lhs =
      MakeFast4(lhs_r.val, lhs_r.xz, meta.lhs_width, (meta.flags & BcInsideRangeMeta::kLhsSigned) != 0u);
  const Fast4Val lo =
      MakeFast4(lo_r.val, lo_r.xz, meta.lo_width, (meta.flags & BcInsideRangeMeta::kLoSigned) != 0u);
  const Fast4Val hi =
      MakeFast4(hi_r.val, hi_r.xz, meta.hi_width, (meta.flags & BcInsideRangeMeta::kHiSigned) != 0u);

  Fast4Val in_r{};
  if (Fast4IsKnown(lo) && Fast4IsKnown(hi) && CompareBcFast4Exact(lo, hi) > 0) {
    in_r = MakeBoolFast4(false);
  } else {
    const Fast4Val ge = (!Fast4IsKnown(lhs) || !Fast4IsKnown(lo))
                            ? MakeBitFast4(Bit4::kX)
                            : MakeBoolFast4(CompareBcFast4Exact(lhs, lo) >= 0);
    const Fast4Val le = (!Fast4IsKnown(lhs) || !Fast4IsKnown(hi))
                            ? MakeBitFast4(Bit4::kX)
                            : MakeBoolFast4(CompareBcFast4Exact(lhs, hi) <= 0);
    in_r = EvalLogicalBinaryFast4(ir::IrBinaryOp::kLogAnd, ge, le);
  }
  const Fast4Val acc = EvalLogicalBinaryFast4(ir::IrBinaryOp::kLogOr,
                                              Fast4Val{prev.val, prev.xz, 1u, false}, in_r);
  return {.val = acc.val, .xz = acc.xz};
}

}  // namespace svpp::sim::detail
