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
    SetObjFieldAndNotify(oh, static_cast<uint32_t>(fit->second),
                         HvlValue::FromLogic(detail::ApplySliceWrite(old, hbits, total_lsb, 64u)));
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

Logic4 Kernel::Impl::CloneEmbeddedStructContainers(const Logic4& bits,
                                                   const std::vector<uint32_t>& offsets,
                                                   const std::vector<ir::HvlKind>& kinds,
                                                   uint32_t depth) {
  if (depth >= 32u || offsets.empty() || kinds.empty()) {
    return bits;
  }
  // Snapshot vectors before allocating containers: `offsets`/`kinds` may alias a heap slot
  // inside `hvl_heap` whose backing storage reallocates during `CloneContainerIfNeeded`.
  const std::vector<uint32_t> offs_snap = offsets;
  const std::vector<ir::HvlKind> kinds_snap = kinds;
  Logic4 out = bits;
  const size_t n = std::min(offs_snap.size(), kinds_snap.size());
  for (size_t i = 0; i < n; ++i) {
    const ir::HvlKind k = kinds_snap[i];
    if (k != ir::HvlKind::kQueue && k != ir::HvlKind::kDynArray && k != ir::HvlKind::kAssocArray) {
      continue;
    }
    if (static_cast<uint64_t>(offs_snap[i]) + 64u > static_cast<uint64_t>(out.Width())) {
      continue;
    }
    const Logic4 hbits = detail::ExtractSlice(out, static_cast<int64_t>(offs_snap[i]), 64u, false);
    const Logic4 cloned = CloneContainerIfNeeded(k, k, hbits, 0u, std::nullopt, depth + 1u);
    out = detail::ApplySliceWrite(out, cloned, static_cast<int64_t>(offs_snap[i]), 64u);
  }
  return out;
}

Logic4 Kernel::Impl::CloneContainerIfNeeded(
    ir::HvlKind dst_hk, ir::HvlKind src_hk, const Logic4& rhs, uint32_t capacity,
    std::optional<std::pair<int64_t, bool>> dst_fixed_bounds, uint32_t depth,
    std::optional<bool> dst_elem_four_state, std::span<const ir::ClassFieldDim> dst_dims,
    bool src_is_fresh_temp) {
  if (depth >= 32u || (dst_hk != ir::HvlKind::kAssocArray && dst_hk != ir::HvlKind::kQueue &&
                       dst_hk != ir::HvlKind::kDynArray)) {
    return rhs;
  }
  const auto src_h = static_cast<uint32_t>(rhs.ToU64().value_or(0));
  if (src_h == 0u) {
    return rhs;
  }
  const auto is_container = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray || k == ir::HvlKind::kAssocArray;
  };
  if (!dst_fixed_bounds.has_value() && !dst_dims.empty() &&
      dst_dims[0].kind == ir::HvlKind::kDynArray &&
      (dst_dims[0].fixed_size > 0u || dst_dims[0].fixed_lo != 0 || dst_dims[0].fixed_descending)) {
    dst_fixed_bounds = std::pair{dst_dims[0].fixed_lo, dst_dims[0].fixed_descending};
  }
  if (capacity == 0u && !dst_dims.empty() && dst_dims[0].kind == ir::HvlKind::kQueue) {
    capacity = dst_dims[0].queue_capacity;
  }
  const std::span<const ir::ClassFieldDim> next_dims =
      (dst_dims.size() > 1u) ? dst_dims.subspan(1u) : std::span<const ir::ClassFieldDim>{};
  const auto next_dst_kind = [&](ir::HvlKind src_ek) noexcept -> ir::HvlKind {
    if (!next_dims.empty() && is_container(next_dims[0].kind)) {
      return next_dims[0].kind;
    }
    return src_ek;
  };
  const auto next_fixed_bounds = [&]() noexcept -> std::optional<std::pair<int64_t, bool>> {
    if (!next_dims.empty() && next_dims[0].kind == ir::HvlKind::kDynArray &&
        (next_dims[0].fixed_size > 0u || next_dims[0].fixed_lo != 0 ||
         next_dims[0].fixed_descending)) {
      return std::pair{next_dims[0].fixed_lo, next_dims[0].fixed_descending};
    }
    return std::nullopt;
  };
  const auto next_queue_cap = [&](uint32_t src_emax) noexcept -> uint32_t {
    if (!next_dims.empty() && next_dims[0].kind == ir::HvlKind::kQueue) {
      return next_dims[0].queue_capacity;
    }
    return src_emax;
  };
  const auto clone_elem = [&](const HvlValue& ev, ir::HvlKind ek, uint32_t emax, bool eh, bool estr,
                              const std::vector<uint32_t>& eoffs,
                              const std::vector<ir::HvlKind>& ekinds) -> HvlValue {
    if (ev.is_string) {
      return ev;
    }
    const ir::HvlKind dst_ek = next_dst_kind(ek);
    if (is_container(ek) || is_container(dst_ek)) {
      const ir::HvlKind eff_src_ek = is_container(ek) ? ek : dst_ek;
      return HvlValue::FromLogic(CloneContainerIfNeeded(
          dst_ek, eff_src_ek, ev.bits, next_queue_cap(emax), next_fixed_bounds(), depth + 1u,
          dst_elem_four_state, next_dims));
    }
    if (!ekinds.empty() && !eoffs.empty()) {
      return HvlValue::FromLogic(CloneEmbeddedStructContainers(ev.bits, eoffs, ekinds, depth + 1u));
    }
    if (!eh && !estr && dst_elem_four_state.has_value() && !*dst_elem_four_state &&
        !ev.bits.IsKnown()) {
      return HvlValue::FromLogic(ev.bits.ToTwoState());
    }
    return ev;
  };
  const ir::HvlKind eff_src = is_container(src_hk) ? src_hk : dst_hk;
  if (dst_hk == ir::HvlKind::kAssocArray) {
    const auto* src = hvl_heap.GetAssocArray(src_h);
    if (src == nullptr) {
      return rhs;
    }
    const auto snap = *src;
    const ir::HvlKind dst_ek = next_dst_kind(snap.elem_kind);
    const bool is_nested = (snap.elem_fixed_size > 0u) || is_container(dst_ek);
    const bool e4s = (is_nested || snap.elem_is_handle || snap.elem_string)
                         ? false
                         : dst_elem_four_state.value_or(snap.elem_four_state);
    const std::optional<bool> leaf_4s =
        dst_elem_four_state.has_value() ? dst_elem_four_state : std::optional<bool>(snap.elem_four_state);
    auto clone_assoc_val = [&](const HvlValue& v) -> HvlValue {
      if (snap.elem_fixed_size > 0u) {
        const auto inner_b = next_fixed_bounds().value_or(
            std::pair{snap.elem_fixed_lo, snap.elem_fixed_descending});
        return HvlValue::FromLogic(CloneContainerIfNeeded(ir::HvlKind::kDynArray,
                                                          ir::HvlKind::kDynArray, v.bits, 0u,
                                                          inner_b, depth + 1u, leaf_4s, next_dims));
      }
      return clone_elem(v, snap.elem_kind, snap.elem_max_bound, snap.elem_is_handle,
                        snap.elem_string, snap.elem_handle_offsets, snap.elem_handle_kinds);
    };
    std::map<int64_t, HvlValue> new_int;
    for (const auto& [k, v] : snap.int_map) {
      new_int.emplace(k, clone_assoc_val(v));
    }
    std::map<std::string, HvlValue> new_str;
    for (const auto& [k, v] : snap.str_map) {
      new_str.emplace(k, clone_assoc_val(v));
    }
    std::optional<HvlValue> new_def;
    if (snap.default_value.has_value()) {
      new_def = clone_assoc_val(*snap.default_value);
    }
    const uint32_t dst_h = hvl_heap.AllocAssocArray(
        snap.elem_width, snap.elem_signed, snap.key_is_string, snap.elem_is_handle,
        snap.key_is_handle, snap.elem_handle_offsets, snap.elem_string,
        next_queue_cap(snap.elem_max_bound), dst_ek, snap.elem_handle_kinds, snap.key_width,
        snap.key_signed, snap.elem_fixed_size > 0u ? *leaf_4s : e4s, snap.elem_default_val,
        snap.elem_fixed_size, snap.elem_fixed_lo, snap.elem_fixed_descending,
        snap.elem_fixed_is_handle);
    if (auto* dst = hvl_heap.GetAssocArray(dst_h); dst != nullptr) {
      dst->int_map = std::move(new_int);
      dst->str_map = std::move(new_str);
      dst->default_value = std::move(new_def);
    } else {
      ReportHeapLimitIfExceeded();
    }
    return Logic4::FromU64(64u, dst_h, false);
  }
  if (dst_hk == ir::HvlKind::kQueue) {
    const auto clone_seq = [&](const auto* src, bool src_is_da) {
      const uint32_t ew = src->elem_width, emax = src->elem_max_bound;
      const ir::HvlKind ek = src->elem_kind, dst_ek = next_dst_kind(ek);
      const uint32_t dst_emax = next_queue_cap(emax);
      const bool es = src->elem_signed, estr = src->elem_string;
      const bool eh = src->elem_is_handle || is_container(dst_ek);
      const bool e4s =
          (eh || estr) ? false : dst_elem_four_state.value_or(src->elem_four_state);
      const auto eoffs = src->elem_handle_offsets;
      const auto ekinds = src->elem_handle_kinds;
      const size_t orig_sz = src->Size(),
                   count = capacity ? std::min<size_t>(capacity, orig_sz) : orig_sz;
      const bool needs_clone =
          is_container(ek) || is_container(dst_ek) || (!ekinds.empty() && !eoffs.empty());
      const PackedElemKind dst_pk =
          ComputePackedElemKind(ew, e4s, estr, eh, dst_ek, !eoffs.empty());
      if (!needs_clone && dst_pk != PackedElemKind::kBoxed) {
        const uint64_t bytes = static_cast<uint64_t>(count) * PackedElemStrideBytes(dst_pk);
        if (!CheckHeapBudget(bytes)) {
          return Logic4::Zero(64, false);
        }
        const uint32_t dst_h = hvl_heap.AllocQueue(ew, es, estr, capacity, eh, eoffs, dst_emax,
                                                   dst_ek, ekinds, e4s);
        auto* dst = hvl_heap.GetQueue(dst_h);
        if (dst == nullptr) {
          hvl_heap.ReleaseBytes(bytes);
          ReportHeapLimitIfExceeded();
          return Logic4::Zero(64, false);
        }
        if (src_is_da) {
          if (const auto* s2 = hvl_heap.GetDynArray(src_h)) dst->CopyStorageFrom(*s2, count);
        } else {
          if (const auto* s2 = hvl_heap.GetQueue(src_h)) dst->CopyStorageFrom(*s2, count);
        }
        if (count != orig_sz) {
          EmitStdout(
              "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
        }
        return Logic4::FromU64(64u, dst_h, false);
      }
      std::vector<HvlValue> copied;
      copied.reserve(count);
      for (size_t i = 0u; i < count; ++i) {
        copied.push_back(src->Get(i));
      }
      for (HvlValue& ev : copied) {
        ev = clone_elem(ev, ek, emax, eh, estr, eoffs, ekinds);
      }
      const uint32_t dst_h = hvl_heap.AllocQueue(ew, es, estr, capacity, eh, eoffs, dst_emax,
                                                 dst_ek, ekinds, e4s);
      auto* dst = hvl_heap.GetQueue(dst_h);
      if (dst == nullptr) {
        ReportHeapLimitIfExceeded();
        return Logic4::Zero(64, false);
      }
      for (HvlValue& ev : copied) {
        if (!CheckHeapBudget(dst->PushDeltaBytes(ev))) return Logic4::Zero(64, false);
        dst->PushBack(std::move(ev));
      }
      if (count != orig_sz) {
        EmitStdout(
            "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      }
      return Logic4::FromU64(64u, dst_h, false);
    };
    if (eff_src == ir::HvlKind::kDynArray) {
      if (const auto* src = hvl_heap.GetDynArray(src_h)) {
        return clone_seq(src, true);
      }
    } else if (const auto* src = hvl_heap.GetQueue(src_h)) {
      return clone_seq(src, false);
    }
    return rhs;
  }
  const auto clone_da = [&](const auto* src, bool src_is_q, int64_t dst_lo, bool dst_desc) {
    const uint32_t ew = src->elem_width, emax = src->elem_max_bound;
    const ir::HvlKind ek = src->elem_kind, dst_ek = next_dst_kind(ek);
    const uint32_t dst_emax = next_queue_cap(emax);
    const bool es = src->elem_signed, estr = src->elem_string;
    const bool eh = src->elem_is_handle || is_container(dst_ek);
    const bool e4s = (eh || estr) ? false : dst_elem_four_state.value_or(src->elem_four_state);
    const auto eoffs = src->elem_handle_offsets;
    const auto ekinds = src->elem_handle_kinds;
    const size_t count = src->Size();
    const bool needs_clone =
        is_container(ek) || is_container(dst_ek) || (!ekinds.empty() && !eoffs.empty());
    const PackedElemKind dst_pk = ComputePackedElemKind(ew, e4s, estr, eh, dst_ek, !eoffs.empty());
    const uint64_t bytes = static_cast<uint64_t>(count) * PackedElemStrideBytes(dst_pk);
    if (!needs_clone && dst_pk != PackedElemKind::kBoxed) {
      if (!CheckHeapBudget(bytes)) {
        return Logic4::Zero(64, false);
      }
      const uint32_t dst_h = hvl_heap.AllocDynArray(ew, es, estr, 0u, e4s, dst_lo, dst_desc, eh,
                                                    eoffs, dst_emax, dst_ek, ekinds);
      auto* dst = hvl_heap.GetDynArray(dst_h);
      if (dst == nullptr) {
        hvl_heap.ReleaseBytes(bytes);
        ReportHeapLimitIfExceeded();
        return Logic4::Zero(64, false);
      }
      if (src_is_q) {
        if (const auto* s2 = hvl_heap.GetQueue(src_h)) dst->CopyStorageFrom(*s2);
      } else {
        if (const auto* s2 = hvl_heap.GetDynArray(src_h)) dst->CopyStorageFrom(*s2);
      }
      return Logic4::FromU64(64u, dst_h, false);
    }
    std::vector<HvlValue> copied = src->SnapshotBoxed();
    for (HvlValue& ev : copied) {
      ev = clone_elem(ev, ek, emax, eh, estr, eoffs, ekinds);
    }
    const uint32_t dst_h = hvl_heap.AllocDynArray(ew, es, estr, 0u, e4s, dst_lo, dst_desc, eh,
                                                  eoffs, dst_emax, dst_ek, ekinds);
    if (auto* dst = hvl_heap.GetDynArray(dst_h); dst != nullptr) {
      dst->AssignFromBoxed(std::move(copied));
      if (!CheckHeapBudget(dst->ElemBytes())) {
        dst->Clear();
        return Logic4::Zero(64, false);
      }
    } else {
      ReportHeapLimitIfExceeded();
      return Logic4::Zero(64, false);
    }
    return Logic4::FromU64(64u, dst_h, false);
  };
  if (eff_src == ir::HvlKind::kQueue) {
    if (const auto* src = hvl_heap.GetQueue(src_h)) {
      return clone_da(src, true, dst_fixed_bounds ? dst_fixed_bounds->first : 0,
                      dst_fixed_bounds ? dst_fixed_bounds->second : false);
    }
  } else if (auto* src = hvl_heap.GetDynArray(src_h)) {
    const int64_t dst_lo = dst_fixed_bounds ? dst_fixed_bounds->first : src->index_lo;
    const bool dst_desc = dst_fixed_bounds ? dst_fixed_bounds->second : src->index_descending;
    if (src_is_fresh_temp && depth == 0u) {
      const ir::HvlKind dst_ek = next_dst_kind(src->elem_kind);
      const bool eh = src->elem_is_handle || is_container(dst_ek);
      const bool e4s = (eh || src->elem_string) ? false : dst_elem_four_state.value_or(src->elem_four_state);
      const bool no_nest = !is_container(src->elem_kind) && !is_container(dst_ek) &&
                           (src->elem_handle_kinds.empty() || src->elem_handle_offsets.empty());
      if (no_nest && dst_ek == src->elem_kind && next_queue_cap(src->elem_max_bound) == src->elem_max_bound &&
          e4s == src->elem_four_state &&
          src->ExpectedPackedKind() == ComputePackedElemKind(src->elem_width, e4s, src->elem_string, eh, dst_ek,
                                                             !src->elem_handle_offsets.empty())) {
        src->index_lo = dst_lo; src->index_descending = dst_desc; return rhs;
      }
    }
    return clone_da(src, false, dst_lo, dst_desc);
  }
  return rhs;
}

void Kernel::Impl::CommitCapturedContainerElemOut(const CapturedOutTarget& cap, const Logic4& rhs,
                                                  const Logic4& slice_rhs,
                                                  std::optional<std::string_view> rhs_str,
                                                  ir::HvlKind rhs_hvl_kind) {
  if (cap.has_slice && cap.slice.unknown) {
    return;
  }
  HvlValue hv = (rhs_str.has_value() && !cap.has_slice)
                    ? HvlValue::FromString(std::string(*rhs_str))
                    : HvlValue::FromLogic(rhs);
  const auto prep_elem = [&](const auto& c, bool resize_scalar) -> HvlValue {
    if (c.elem_kind == ir::HvlKind::kQueue || c.elem_kind == ir::HvlKind::kDynArray ||
        c.elem_kind == ir::HvlKind::kAssocArray) {
      return HvlValue::FromLogic(CloneContainerIfNeeded(
          c.elem_kind, rhs_hvl_kind, rhs, c.elem_max_bound, std::nullopt, 0u,
          c.elem_four_state ? std::optional<bool>(true) : std::nullopt));
    }
    return PrepareContainerElemWrite(c.elem_kind, c.elem_max_bound, c.elem_handle_offsets,
                                     c.elem_handle_kinds, rhs_hvl_kind, rhs, c.elem_width,
                                     c.elem_signed, resize_scalar);
  };
  const auto check_set = [&](const auto& c, size_t idx, const HvlValue& val) -> bool {
    const auto [old_b, new_b] = c.SetBytesTransition(idx, val);
    if (new_b > old_b && !CheckHeapBudget(new_b - old_b)) return false;
    if (old_b > new_b) hvl_heap.ReleaseBytes(old_b - new_b);
    return true;
  };
  if (cap.hvl_kind == ir::HvlKind::kQueue) {
    if (auto* q = hvl_heap.GetQueue(cap.handle); q != nullptr) {
      if (!cap.key_valid || cap.u64_pos > q->Size()) {
        EmitStdout("Warning: invalid queue write index\n");
      } else if (cap.u64_pos < q->Size()) {
        if (cap.has_slice) {
          const Logic4 cur = q->Get(cap.u64_pos).bits.Resize(q->elem_width, q->elem_signed);
          HvlValue new_v = HvlValue::FromLogic(detail::ApplySliceWrite(
              cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
              cap.slice.clip_hi));
          if (check_set(*q, cap.u64_pos, new_v)) q->Set(cap.u64_pos, std::move(new_v));
          return;
        }
        if (!hv.is_string) {
          hv = prep_elem(*q, true);
          q = hvl_heap.GetQueue(cap.handle);
          if (q == nullptr || cap.u64_pos >= q->Size()) return;
        }
        if (!check_set(*q, cap.u64_pos, hv)) return;
        q->Set(cap.u64_pos, std::move(hv));
      } else if (q->max_bound && cap.u64_pos >= q->max_bound) {
        EmitStdout(
            "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      } else {
        if (!hv.is_string) {
          hv = prep_elem(*q, true);
          q = hvl_heap.GetQueue(cap.handle);
          if (q == nullptr) return;
        }
        if (CheckHeapBudget(q->PushDeltaBytes(hv))) q->PushBack(std::move(hv));
      }
    }
  } else if (cap.hvl_kind == ir::HvlKind::kDynArray ||
             cap.hvl_kind == ir::HvlKind::kFixedArrayRef) {
    if (auto* da = hvl_heap.GetDynArray(cap.handle); da != nullptr && cap.key_valid) {
      if (const auto pos = da->ResolveIndex(cap.int_key); pos.has_value()) {
        if (cap.has_slice) {
          const Logic4 cur = da->Get(*pos).bits.Resize(da->elem_width, da->elem_signed);
          HvlValue new_v = HvlValue::FromLogic(detail::ApplySliceWrite(
              cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
              cap.slice.clip_hi));
          if (check_set(*da, *pos, new_v)) da->Set(*pos, std::move(new_v));
        } else {
          if (!hv.is_string) {
            hv = prep_elem(*da, false);
            da = hvl_heap.GetDynArray(cap.handle);
            if (da == nullptr || *pos >= da->Size()) return;
          }
          if (check_set(*da, *pos, hv)) da->Set(*pos, std::move(hv));
        }
      }
    }
  } else if (cap.hvl_kind == ir::HvlKind::kAssocArray) {
    if (auto* aa = hvl_heap.GetAssocArray(cap.handle); aa != nullptr && cap.key_valid) {
      if (!cap.has_slice && !hv.is_string) {
        if (aa->elem_fixed_size > 0u) {
          hv = HvlValue::FromLogic(CloneContainerIfNeeded(
              ir::HvlKind::kDynArray, rhs_hvl_kind, rhs, 0u,
              std::pair{aa->elem_fixed_lo, aa->elem_fixed_descending}, 0u, aa->elem_four_state));
        } else {
          hv = prep_elem(*aa, false);
        }
        aa = hvl_heap.GetAssocArray(cap.handle);
        if (aa == nullptr) {
          return;
        }
      }
      auto write_aa = [&](auto& map, const auto& key, size_t extra_bytes) {
        const auto it = map.find(key);
        if (cap.has_slice) {
          const Logic4 cur = (it != map.end())
                                 ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                 : Logic4::Zero(aa->elem_width, aa->elem_signed);
          hv = HvlValue::FromLogic(detail::ApplySliceWrite(
              cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
              cap.slice.clip_hi));
        }
        if (it == map.end() && !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + extra_bytes)) {
          return;
        }
        map.insert_or_assign(key, std::move(hv));
      };
      if (aa->key_is_string) {
        write_aa(aa->str_map, cap.str_key, cap.str_key.size() + 64u);
      } else {
        write_aa(aa->int_map, cap.int_key, 64u);
      }
    }
  }
}

}  // namespace svpp::sim
