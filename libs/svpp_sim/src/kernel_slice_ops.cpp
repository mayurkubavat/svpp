// =============================================================================
// svpp_sim/src/kernel_slice_ops.cpp — Word-Wise Dual-Plane 4-State Slice Ops
// =============================================================================

/// @file kernel_slice_ops.cpp
/// @brief Word-parallel dual-plane (`val`, `xz`) implementations of
///        `ExtractSlice`, `ExtractClippedSlice`, and `ApplySliceWrite`.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

namespace {

constexpr size_t kInlineScratchWords = 16u;  // 512 bits with zero heap allocation.

[[nodiscard]] constexpr uint32_t Mask32Bits(uint32_t n) noexcept {
  return (n >= 32u) ? 0xFFFF'FFFFu : ((n == 0u) ? 0u : ((uint32_t{1} << n) - 1u));
}

/// Copies `bit_count` bits from `(src_v, src_x)[src_bit ..)` into `(dst_v, dst_x)[dst_bit ..)`.
/// All bit shifts are strictly in `[0..31]` and bit cursors use 64-bit arithmetic.
void CopyDualPlaneBitRange(uint32_t* dst_v, uint32_t* dst_x, uint32_t dst_bit,
                           const uint32_t* src_v, const uint32_t* src_x, uint32_t src_word_count,
                           uint32_t src_bit, uint32_t bit_count) noexcept {
  if (bit_count == 0u) {
    return;
  }

  // Word-aligned fast path: bulk `std::memcpy` + optional trailing partial word.
  if ((dst_bit & 31u) == 0u && (src_bit & 31u) == 0u) {
    const size_t dw = static_cast<size_t>(dst_bit >> 5u);
    const size_t sw = static_cast<size_t>(src_bit >> 5u);
    const uint32_t full_words = bit_count >> 5u;
    const uint32_t rem_bits = bit_count & 31u;
    if (full_words > 0u) {
      const size_t bytes = static_cast<size_t>(full_words) * sizeof(uint32_t);
      std::memcpy(dst_v + dw, src_v + sw, bytes);
      std::memcpy(dst_x + dw, src_x + sw, bytes);
    }
    if (rem_bits > 0u) {
      const uint32_t m = Mask32Bits(rem_bits);
      const size_t d_tail = dw + static_cast<size_t>(full_words);
      const size_t s_tail = sw + static_cast<size_t>(full_words);
      dst_v[d_tail] = (dst_v[d_tail] & ~m) | (src_v[s_tail] & m);
      dst_x[d_tail] = (dst_x[d_tail] & ~m) | (src_x[s_tail] & m);
    }
    return;
  }

  // General unaligned path: aligns destination on first iteration, then runs full 32-bit words.
  uint64_t d_pos = static_cast<uint64_t>(dst_bit);
  uint64_t s_pos = static_cast<uint64_t>(src_bit);
  uint32_t remaining = bit_count;
  while (remaining > 0u) {
    const size_t dw = static_cast<size_t>(d_pos >> 5u);
    const uint32_t d_off = static_cast<uint32_t>(d_pos & 31u);
    const uint32_t chunk = std::min(remaining, 32u - d_off);

    const size_t sw = static_cast<size_t>(s_pos >> 5u);
    const uint32_t s_off = static_cast<uint32_t>(s_pos & 31u);

    uint32_t v_bits = src_v[sw] >> s_off;
    uint32_t x_bits = src_x[sw] >> s_off;
    if (s_off + chunk > 32u && (sw + 1u) < static_cast<size_t>(src_word_count)) {
      const uint32_t lshift = 32u - s_off;  // Guaranteed in [1..31].
      v_bits |= (src_v[sw + 1u] << lshift);
      x_bits |= (src_x[sw + 1u] << lshift);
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

/// Clears `bit_count` bits in both `(dst_v, dst_x)` starting at `dst_bit` (known 0 fill).
void ZeroFillDualPlaneBitRange(uint32_t* dst_v, uint32_t* dst_x, uint32_t dst_bit,
                               uint32_t bit_count) noexcept {
  uint64_t d_pos = static_cast<uint64_t>(dst_bit);
  uint32_t remaining = bit_count;
  while (remaining > 0u) {
    const size_t dw = static_cast<size_t>(d_pos >> 5u);
    const uint32_t d_off = static_cast<uint32_t>(d_pos & 31u);
    const uint32_t chunk = std::min(remaining, 32u - d_off);
    if (chunk == 32u) {
      dst_v[dw] = 0u;
      dst_x[dw] = 0u;
    } else {
      const uint32_t inv_mask = ~(Mask32Bits(chunk) << d_off);
      dst_v[dw] &= inv_mask;
      dst_x[dw] &= inv_mask;
    }
    d_pos += chunk;
    remaining -= chunk;
  }
}

}  // namespace

Logic4 ExtractClippedSlice(const Logic4& base, int64_t lsb, uint32_t width, int64_t clip_lo,
                           int64_t clip_hi, bool result_signed, bool four_state) {
  const int64_t bw = static_cast<int64_t>(base.Width());
  const int64_t eff_lo = std::max<int64_t>(0, clip_lo);
  const int64_t eff_hi = (clip_hi < 0) ? bw : std::min<int64_t>(clip_hi, bw);
  const auto cl = ClipSliceWrite(lsb, width, eff_lo, eff_hi);
  if (!cl.has_value()) {
    return four_state ? Logic4::AllX(width, result_signed) : Logic4::Zero(width, result_signed);
  }

  const auto base_v = base.ValWords();
  const auto base_x = base.XzWords();
  const auto base_wc = static_cast<uint32_t>(base_v.size());

  // 1-bit fast path.
  if (width == 1u) {
    const size_t sw = static_cast<size_t>(cl->dst_bit_offset >> 5u);
    const uint32_t sbit = cl->dst_bit_offset & 31u;
    return Logic4::FromWordPair(1u, result_signed, (base_v[sw] >> sbit) & 1u,
                                (base_x[sw] >> sbit) & 1u);
  }

  // 1-word (<= 32b) fast path.
  if (width <= 32u) {
    const uint32_t top = TopWordMask(width);
    uint32_t out_v = 0u;
    uint32_t out_x = four_state ? top : 0u;
    CopyDualPlaneBitRange(&out_v, &out_x, cl->src_bit_offset, base_v.data(), base_x.data(), base_wc,
                          cl->dst_bit_offset, cl->write_width);
    return Logic4::FromWordPair(width, result_signed, out_v & top, out_x & top);
  }

  // Multi-word path: inline 512-bit scratch, heap fallback only above 512 bits.
  const size_t out_wc = WordCount(width);
  std::array<uint32_t, kInlineScratchWords> inline_v{};
  std::array<uint32_t, kInlineScratchWords> inline_x{};
  std::vector<uint32_t> heap_v;
  std::vector<uint32_t> heap_x;
  uint32_t* dst_v = inline_v.data();
  uint32_t* dst_x = inline_x.data();
  const bool full_cover = (cl->src_bit_offset == 0u && cl->write_width == width);
  const bool fill_x = four_state && !full_cover;
  if (out_wc > kInlineScratchWords) {
    heap_v.assign(out_wc, 0u);
    heap_x.assign(out_wc, fill_x ? 0xFFFF'FFFFu : 0u);
    dst_v = heap_v.data();
    dst_x = heap_x.data();
  } else if (fill_x) {
    std::fill_n(dst_x, out_wc, 0xFFFF'FFFFu);
  }

  CopyDualPlaneBitRange(dst_v, dst_x, cl->src_bit_offset, base_v.data(), base_x.data(), base_wc,
                        cl->dst_bit_offset, cl->write_width);
  const uint32_t top = TopWordMask(width);
  dst_v[out_wc - 1u] &= top;
  dst_x[out_wc - 1u] &= top;
  return Logic4::FromPlanesSpan(width, result_signed, {dst_v, out_wc}, {dst_x, out_wc});
}

Logic4 ExtractSlice(const Logic4& base, int64_t lsb, uint32_t width, bool result_signed,
                    bool four_state) {
  return ExtractClippedSlice(base, lsb, width, 0, static_cast<int64_t>(base.Width()), result_signed,
                             four_state);
}

Logic4 ApplySliceWrite(const Logic4& current, const Logic4& rhs, int64_t lsb, uint32_t width) {
  return ApplySliceWrite(current, rhs, lsb, width, 0, -1);
}

Logic4 ApplySliceWrite(const Logic4& current, const Logic4& rhs, int64_t lsb, uint32_t width,
                       int64_t clip_lo, int64_t clip_hi) {
  const uint32_t out_w = current.Width();
  const int64_t eff_hi = (clip_hi < 0) ? static_cast<int64_t>(out_w)
                                       : std::min<int64_t>(clip_hi, static_cast<int64_t>(out_w));
  const auto cl = ClipSliceWrite(lsb, width, clip_lo, eff_hi);
  if (!cl.has_value()) {
    return current;
  }

  const auto cur_v = current.ValWords();
  const auto cur_x = current.XzWords();
  const auto rhs_v = rhs.ValWords();
  const auto rhs_x = rhs.XzWords();
  const auto rhs_wc = static_cast<uint32_t>(rhs_v.size());
  const uint32_t rhs_w = rhs.Width();
  const size_t out_wc = cur_v.size();

  // 1-word (<= 32b) fast path.
  if (out_wc == 1u) {
    uint32_t dv = cur_v[0];
    uint32_t dx = cur_x[0];
    if (cl->src_bit_offset < rhs_w) {
      const uint32_t avail = std::min(cl->write_width, rhs_w - cl->src_bit_offset);
      CopyDualPlaneBitRange(&dv, &dx, cl->dst_bit_offset, rhs_v.data(), rhs_x.data(), rhs_wc,
                            cl->src_bit_offset, avail);
      if (avail < cl->write_width) {
        ZeroFillDualPlaneBitRange(&dv, &dx, cl->dst_bit_offset + avail, cl->write_width - avail);
      }
    } else {
      ZeroFillDualPlaneBitRange(&dv, &dx, cl->dst_bit_offset, cl->write_width);
    }
    const uint32_t top = TopWordMask(out_w);
    return Logic4::FromWordPair(out_w, current.IsSigned(), dv & top, dx & top);
  }

  // Multi-word path: inline 512-bit scratch, heap fallback only above 512 bits.
  std::array<uint32_t, kInlineScratchWords> inline_v{};
  std::array<uint32_t, kInlineScratchWords> inline_x{};
  std::vector<uint32_t> heap_v;
  std::vector<uint32_t> heap_x;
  uint32_t* dst_v = inline_v.data();
  uint32_t* dst_x = inline_x.data();
  if (out_wc > kInlineScratchWords) {
    heap_v.resize(out_wc);
    heap_x.resize(out_wc);
    dst_v = heap_v.data();
    dst_x = heap_x.data();
  }
  const size_t bytes = out_wc * sizeof(uint32_t);
  std::memcpy(dst_v, cur_v.data(), bytes);
  std::memcpy(dst_x, cur_x.data(), bytes);

  if (cl->src_bit_offset < rhs_w) {
    const uint32_t avail = std::min(cl->write_width, rhs_w - cl->src_bit_offset);
    CopyDualPlaneBitRange(dst_v, dst_x, cl->dst_bit_offset, rhs_v.data(), rhs_x.data(), rhs_wc,
                          cl->src_bit_offset, avail);
    if (avail < cl->write_width) {
      ZeroFillDualPlaneBitRange(dst_v, dst_x, cl->dst_bit_offset + avail, cl->write_width - avail);
    }
  } else {
    ZeroFillDualPlaneBitRange(dst_v, dst_x, cl->dst_bit_offset, cl->write_width);
  }

  const uint32_t top = TopWordMask(out_w);
  dst_v[out_wc - 1u] &= top;
  dst_x[out_wc - 1u] &= top;
  return Logic4::FromPlanesSpan(out_w, current.IsSigned(), {dst_v, out_wc}, {dst_x, out_wc});
}

}  // namespace svpp::sim::detail

namespace svpp::sim {

bool Kernel::Impl::TryWriteBackSliceHandle(const ir::SimDesign& design, StateBuffer& state,
                                           const ir::IrExpr& expr, uint32_t handle,
                                           std::vector<Logic4>& locals, uint64_t now,
                                           ProcessId driver) {
  const ir::IrExpr* cur = &expr;
  int64_t total_lsb = 0;
  bool saw_slice = false;
  for (uint32_t guard = 0u; guard < 32u && cur != nullptr; ++guard) {
    if (const auto* tn = std::get_if<ir::TernaryIrExpr>(&cur->node)) {
      if (!tn->cond || !EvalExpr(design, state, *tn->cond, locals, now, 0).logic.IsTrue()) {
        return false;
      }
      cur = tn->then_expr.get();
      continue;
    }
    if (const auto* sl = std::get_if<ir::SliceIrExpr>(&cur->node)) {
      if (!sl->lsb_expr || !sl->base) {
        return false;
      }
      const EvalVal lv = EvalExpr(design, state, *sl->lsb_expr, locals, now, 0);
      if (!lv.logic.IsKnown()) {
        return false;
      }
      total_lsb +=
          static_cast<int64_t>(lv.logic.Resize(64, lv.logic.IsSigned()).ToU64().value_or(0));
      saw_slice = true;
      cur = sl->base.get();
      continue;
    }
    break;
  }
  if (!saw_slice || cur == nullptr || total_lsb < 0) {
    return false;
  }
  const Logic4 hbits = Logic4::FromU64(64u, handle, false);
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&cur->node)) {
    const SignalId rs = ResolveActiveSignal(sr->signal);
    const auto old = state.ReadDriven(rs);
    if (!old.has_value()) {
      return false;
    }
    CommitSignalWrite(design, state, rs, detail::ApplySliceWrite(*old, hbits, total_lsb, 64u),
                      driver);
    return true;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&cur->node)) {
    if (active_ref_bindings_ != nullptr && lr->slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[lr->slot].has_value()) {
      const ir::OptionalBox<ir::BitSliceTarget> sl(
          ir::BitSliceTarget{.lsb = static_cast<uint32_t>(total_lsb), .width = 64u});
      WriteRefBinding(design, state, *(*active_ref_bindings_)[lr->slot], sl, hbits, std::nullopt,
                      locals, now, driver);
      return true;
    }
    const Logic4 old = ReadLocalSlot(lr->slot, locals);
    WriteLocalLval(ir::LocalLval{.slot = lr->slot,
                                 .width = old.Width(),
                                 .is_signed = old.IsSigned(),
                                 .four_state = true},
                   detail::ApplySliceWrite(old, hbits, total_lsb, 64u), locals, design, state, now,
                   0);
    return true;
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&cur->node)) {
    const auto oh = static_cast<uint32_t>(
        EvalExpr(design, state, *of->obj_expr, locals, now, 0).logic.ToU64().value_or(0));
    auto* obj = hvl_heap.GetObject(ObjectId(oh));
    if (!obj || obj->class_id.Index() >= design.classes.size()) {
      return false;
    }
    const auto& cdef = design.classes[obj->class_id.Index()];
    const auto fit = cdef.field_index.find(of->field_name);
    if (fit == cdef.field_index.end() || fit->second >= obj->fields.size()) {
      return false;
    }
    const auto& fm = cdef.fields[fit->second];
    const Logic4 old = obj->fields[fit->second].bits.Resize(fm.width, fm.is_signed);
    obj->fields[fit->second] =
        HvlValue::FromLogic(detail::ApplySliceWrite(old, hbits, total_lsb, 64u));
    return true;
  }
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&cur->node)) {
    const ArrayId ra = ResolveActiveArray(ar->array);
    if (!ra.IsValid() || ra.Index() >= design.arrays.size()) {
      return false;
    }
    const auto lin =
        EvalArrayLinearIndex(design, state, design.arrays[ra.Index()], ar->indices, locals, now, 0);
    if (!lin.has_value()) {
      return false;
    }
    CommitArrayWrite(state, ra, *lin, hbits, total_lsb, 64u);
    return true;
  }
  if (const auto* hr = std::get_if<ir::HvlIndexReadIrExpr>(&cur->node)) {
    uint32_t oh = 0u;
    if (hr->handle_expr) {
      oh = static_cast<uint32_t>(
          EvalExpr(design, state, *hr->handle_expr, locals, now, 0).logic.ToU64().value_or(0));
    } else if (hr->handle_sig.IsValid()) {
      oh = static_cast<uint32_t>(ReadEffectiveSignal(state, ResolveActiveSignal(hr->handle_sig))
                                     .value_or(Logic4::Zero(64))
                                     .ToU64()
                                     .value_or(0));
    } else if (hr->local_slot.has_value()) {
      oh = static_cast<uint32_t>(ReadLocalSlot(*hr->local_slot, locals).ToU64().value_or(0));
    }
    if (oh == 0u || !hr->key_expr) {
      return false;
    }
    const EvalVal okv = EvalExpr(design, state, *hr->key_expr, locals, now, 0);
    CommitHvlContainerIndexWrite(hr->kind, oh, okv, hbits, hbits, std::nullopt, ir::HvlKind::kNone,
                                 total_lsb, 64u, {0, -1});
    return true;
  }
  return false;
}

}  // namespace svpp::sim
