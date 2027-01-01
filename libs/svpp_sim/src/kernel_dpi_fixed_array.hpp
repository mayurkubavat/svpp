// =============================================================================
// kernel_dpi_fixed_array.hpp — Direct Contiguous C-ABI Fixed-Array Marshaling
// =============================================================================

/// @file kernel_dpi_fixed_array.hpp
/// @brief Zero-boxing flat C-ABI marshaling helpers for fixed-size unpacked
///        DPI-C array arguments (`byte`, `shortint`, `int`, `longint`, `real`,
///        `shortreal`, `bit`/`logic` scalars and packed vectors, 1-D and N-D).

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

inline constexpr size_t kMaxDpiFlatArrayBytes = 64u * 1024u * 1024u;
inline constexpr uint32_t kMaxDpiFlatArrayDepth = 32u;

/// Plan describing a contiguous C-ABI fixed-array fast-path buffer.
struct DpiFlatFixedArrayPlan {
  size_t elem_count = 0;
  size_t elem_stride = 0;
  size_t total_bytes = 0;
};

[[nodiscard]] constexpr bool IsTwoStateFlatDpiType(ir::DpiTypeKind kind) noexcept {
  switch (kind) {
    case ir::DpiTypeKind::kInt8:
    case ir::DpiTypeKind::kInt16:
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kUint32:
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kBitScalar:
    case ir::DpiTypeKind::kBitVec:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] constexpr size_t FlatDpiElemStrideBytes(ir::DpiTypeKind kind,
                                                      uint32_t width) noexcept {
  switch (kind) {
    case ir::DpiTypeKind::kInt8:
    case ir::DpiTypeKind::kBitScalar:
    case ir::DpiTypeKind::kLogicScalar:
      return 1u;
    case ir::DpiTypeKind::kInt16:
      return 2u;
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kUint32:
    case ir::DpiTypeKind::kShortReal:
      return 4u;
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kReal:
      return 8u;
    case ir::DpiTypeKind::kBitVec: {
      const size_t nw = WordCount(width);
      return (nw > kMaxDpiFlatArrayBytes / 4u) ? 0u : (nw * 4u);
    }
    case ir::DpiTypeKind::kLogicVec: {
      const size_t nw = WordCount(width);
      return (nw > kMaxDpiFlatArrayBytes / 8u) ? 0u : (nw * 8u);
    }
    case ir::DpiTypeKind::kUnpackedStruct:
    case ir::DpiTypeKind::kString:
    case ir::DpiTypeKind::kChandle:
    case ir::DpiTypeKind::kVoid:
      return 0u;
  }
  return 0u;
}

[[nodiscard]] inline std::optional<DpiFlatFixedArrayPlan> PlanFlatDpiFixedArray(
    const ir::SubprogramArgMeta& meta) noexcept {
  if (meta.is_open_array || meta.dpi_fixed_dims.empty()) {
    return std::nullopt;
  }
  const size_t stride = FlatDpiElemStrideBytes(meta.dpi_type, meta.width);
  if (stride == 0u) {
    return std::nullopt;
  }
  size_t count = 1u;
  for (const ir::ArrayDimInfo& d : meta.dpi_fixed_dims) {
    const size_t c = static_cast<size_t>(d.count);
    if (c == 0u || count > kMaxDpiFlatArrayBytes / c) {
      return std::nullopt;
    }
    count *= c;
  }
  if (count > kMaxDpiFlatArrayBytes / stride) {
    return std::nullopt;
  }
  return DpiFlatFixedArrayPlan{
      .elem_count = count,
      .elem_stride = stride,
      .total_bytes = count * stride,
  };
}

[[nodiscard]] constexpr uint64_t FlatWidthMask64(uint32_t w) noexcept {
  if (w == 0u) return 0ULL;
  if (w >= 64u) return ~0ULL;
  return (uint64_t{1} << w) - 1ULL;
}

[[nodiscard]] constexpr uint64_t FlatSignExtend64(uint64_t raw, uint32_t src_w) noexcept {
  const uint64_t m = raw & FlatWidthMask64(src_w);
  if (src_w == 0u || src_w >= 64u) return m;
  return ((m >> (src_w - 1u)) & 1ULL) != 0ULL ? (m | (~0ULL << src_w)) : m;
}

inline void WriteFlatElemAllX(ir::DpiTypeKind kind, uint32_t width, uint8_t* dst) noexcept {
  if (kind == ir::DpiTypeKind::kLogicScalar) {
    *dst = 3u;  // IEEE 1800 Annex I `sv_x`
    return;
  }
  if (kind == ir::DpiTypeKind::kLogicVec) {
    const uint32_t eff_w = std::max<uint32_t>(1u, width);
    const size_t nw = WordCount(eff_w);
    const uint32_t top_m = TopWordMask(eff_w);
    for (size_t w = 0u; w < nw; ++w) {
      const uint32_t m = (w + 1u == nw) ? top_m : 0xFFFF'FFFFu;
      const uint32_t pair[2] = {m, m};
      std::memcpy(dst + w * 8u, pair, sizeof(pair));
    }
  }
}

inline void WritePackedU64ToFlatElem(uint64_t raw, uint32_t src_w, bool src_signed,
                                     ir::DpiTypeKind kind, uint32_t meta_w, bool meta_signed,
                                     uint8_t* dst) noexcept {
  const bool se_int = (kind != ir::DpiTypeKind::kUint32) && src_signed && meta_signed;
  const uint64_t ext = (src_w > 0u && src_w < 64u && se_int) ? FlatSignExtend64(raw, src_w)
                                                             : (raw & FlatWidthMask64(src_w));
  switch (kind) {
    case ir::DpiTypeKind::kInt8: {
      const auto v = static_cast<uint8_t>(ext);
      std::memcpy(dst, &v, sizeof(v));
      break;
    }
    case ir::DpiTypeKind::kInt16: {
      const auto v = static_cast<uint16_t>(ext);
      std::memcpy(dst, &v, sizeof(v));
      break;
    }
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kUint32: {
      const auto v = static_cast<uint32_t>(ext);
      std::memcpy(dst, &v, sizeof(v));
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kReal: {
      const uint64_t v = (kind == ir::DpiTypeKind::kReal) ? raw : ext;
      std::memcpy(dst, &v, sizeof(v));
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      const float f = static_cast<float>(std::bit_cast<double>(raw));
      std::memcpy(dst, &f, sizeof(f));
      break;
    }
    case ir::DpiTypeKind::kBitScalar:
    case ir::DpiTypeKind::kLogicScalar: {
      *dst = static_cast<uint8_t>(raw & 1u);
      break;
    }
    case ir::DpiTypeKind::kBitVec:
    case ir::DpiTypeKind::kLogicVec: {
      const uint32_t eff_w = std::max<uint32_t>(1u, meta_w);
      const size_t nw = WordCount(eff_w);
      const uint32_t top_m = TopWordMask(eff_w);
      const bool neg =
          src_w > 0u && src_w <= 64u && src_signed && meta_signed &&
          (((raw & FlatWidthMask64(src_w)) >> (src_w - 1u)) & 1ULL) != 0ULL;
      const uint32_t hi_fill = neg ? 0xFFFF'FFFFu : 0u;
      for (size_t w = 0u; w < nw; ++w) {
        uint32_t word = (w == 0u) ? static_cast<uint32_t>(ext)
                                  : ((w == 1u) ? static_cast<uint32_t>(ext >> 32u) : hi_fill);
        if (w + 1u == nw) word &= top_m;
        if (kind == ir::DpiTypeKind::kBitVec) {
          std::memcpy(dst + w * 4u, &word, sizeof(word));
        } else {
          const uint32_t pair[2] = {word, 0u};
          std::memcpy(dst + w * 8u, pair, sizeof(pair));
        }
      }
      break;
    }
    default:
      break;
  }
}

inline void WriteLogic4ToFlatElem(const Logic4& v, ir::DpiTypeKind kind, uint32_t meta_w,
                                  bool meta_signed, uint8_t* dst) {
  switch (kind) {
    case ir::DpiTypeKind::kInt8:
    case ir::DpiTypeKind::kInt16:
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kUint32:
    case ir::DpiTypeKind::kInt64: {
      const auto vw = v.ValWords();
      const auto xw = v.XzWords();
      uint64_t raw = vw.empty() ? 0ULL : static_cast<uint64_t>(vw[0] & ~xw[0]);
      if (vw.size() > 1u) {
        raw |= static_cast<uint64_t>(vw[1] & ~xw[1]) << 32u;
      }
      WritePackedU64ToFlatElem(raw, std::min<uint32_t>(v.Width(), 64u), v.IsSigned(), kind, meta_w,
                               meta_signed, dst);
      break;
    }
    case ir::DpiTypeKind::kReal: {
      uint64_t raw = 0ULL;
      if (v.Width() == 64u && v.IsKnown()) {
        const auto vw = v.ValWords();
        raw = static_cast<uint64_t>(vw[0]) | (static_cast<uint64_t>(vw[1]) << 32u);
      } else {
        raw = v.Resize(64u, false).ToU64().value_or(0ULL);
      }
      std::memcpy(dst, &raw, sizeof(raw));
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      uint64_t raw = 0ULL;
      if (v.Width() == 64u && v.IsKnown()) {
        const auto vw = v.ValWords();
        raw = static_cast<uint64_t>(vw[0]) | (static_cast<uint64_t>(vw[1]) << 32u);
      } else {
        raw = v.Resize(64u, false).ToU64().value_or(0ULL);
      }
      const float f = static_cast<float>(std::bit_cast<double>(raw));
      std::memcpy(dst, &f, sizeof(f));
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      *dst = (v.Bit(0) == Bit4::kOne) ? uint8_t{1} : uint8_t{0};
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      const Bit4 b = v.Bit(0);
      *dst = (b == Bit4::kZero) ? 0u : ((b == Bit4::kOne) ? 1u : ((b == Bit4::kZ) ? 2u : 3u));
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const uint32_t eff_w = std::max<uint32_t>(1u, meta_w);
      const size_t nw = WordCount(eff_w);
      const uint32_t top_m = TopWordMask(eff_w);
      auto emit = [&](const Logic4& lv) noexcept {
        const auto vw = lv.ValWords();
        const auto xw = lv.XzWords();
        for (size_t w = 0u; w < nw; ++w) {
          uint32_t word = (w < vw.size()) ? (vw[w] & ~xw[w]) : 0u;
          if (w + 1u == nw) word &= top_m;
          std::memcpy(dst + w * 4u, &word, sizeof(word));
        }
      };
      if (v.Width() == eff_w) {
        emit(v);
      } else {
        emit(v.Resize(eff_w, meta_signed));
      }
      break;
    }
    case ir::DpiTypeKind::kLogicVec: {
      const uint32_t eff_w = std::max<uint32_t>(1u, meta_w);
      const size_t nw = WordCount(eff_w);
      const uint32_t top_m = TopWordMask(eff_w);
      auto emit = [&](const Logic4& lv) noexcept {
        const auto vw = lv.ValWords();
        const auto xw = lv.XzWords();
        for (size_t w = 0u; w < nw; ++w) {
          uint32_t val_w = (w < vw.size()) ? vw[w] : 0u;
          uint32_t xz_w = (w < xw.size()) ? xw[w] : 0u;
          if (w + 1u == nw) {
            val_w &= top_m;
            xz_w &= top_m;
          }
          const uint32_t pair[2] = {val_w ^ xz_w, xz_w};
          std::memcpy(dst + w * 8u, pair, sizeof(pair));
        }
      };
      if (v.Width() == eff_w) {
        emit(v);
      } else {
        emit(v.Resize(eff_w, meta_signed));
      }
      break;
    }
    default:
      break;
  }
}

[[nodiscard]] inline uint64_t ReadFlatElemToPackedU64(const uint8_t* src, ir::DpiTypeKind kind,
                                                      uint32_t meta_w, bool meta_signed,
                                                      uint32_t dst_w, bool dst_signed) noexcept {
  const bool se = meta_signed && dst_signed;
  switch (kind) {
    case ir::DpiTypeKind::kInt8: {
      uint8_t v = 0u;
      std::memcpy(&v, src, sizeof(v));
      return se ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(v)))
                : static_cast<uint64_t>(v);
    }
    case ir::DpiTypeKind::kInt16: {
      uint16_t v = 0u;
      std::memcpy(&v, src, sizeof(v));
      return se ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(v)))
                : static_cast<uint64_t>(v);
    }
    case ir::DpiTypeKind::kInt32: {
      int32_t v = 0;
      std::memcpy(&v, src, sizeof(v));
      const uint32_t mw = std::max<uint32_t>(1u, meta_w);
      if (mw == 32u) {
        return se ? static_cast<uint64_t>(static_cast<int64_t>(v))
                  : static_cast<uint64_t>(static_cast<uint32_t>(v));
      }
      return se ? FlatSignExtend64(static_cast<uint32_t>(v), mw)
                : (static_cast<uint64_t>(static_cast<uint32_t>(v)) & FlatWidthMask64(mw));
    }
    case ir::DpiTypeKind::kUint32: {
      uint32_t v = 0u;
      std::memcpy(&v, src, sizeof(v));
      const uint32_t mw = std::max<uint32_t>(1u, meta_w);
      return static_cast<uint64_t>(v) & FlatWidthMask64(mw);
    }
    case ir::DpiTypeKind::kInt64: {
      uint64_t v = 0ULL;
      std::memcpy(&v, src, sizeof(v));
      const uint32_t mw = std::max<uint32_t>(1u, meta_w);
      return (mw < 64u && se) ? FlatSignExtend64(v, mw) : (v & FlatWidthMask64(mw));
    }
    case ir::DpiTypeKind::kReal: {
      uint64_t raw = 0ULL;
      std::memcpy(&raw, src, sizeof(raw));
      return raw;
    }
    case ir::DpiTypeKind::kShortReal: {
      float f = 0.0F;
      std::memcpy(&f, src, sizeof(f));
      return std::bit_cast<uint64_t>(static_cast<double>(f));
    }
    case ir::DpiTypeKind::kBitScalar:
      return (*src & 1u) != 0u ? 1ULL : 0ULL;
    case ir::DpiTypeKind::kLogicScalar:
      return ((*src & 3u) == 1u) ? 1ULL : 0ULL;
    case ir::DpiTypeKind::kBitVec: {
      const uint32_t mw = std::max<uint32_t>(1u, meta_w);
      const size_t nw = WordCount(mw);
      uint32_t w0 = 0u, w1 = 0u;
      std::memcpy(&w0, src, 4u);
      if (nw >= 2u) std::memcpy(&w1, src + 4u, 4u);
      const uint64_t raw = (static_cast<uint64_t>(w0) | (static_cast<uint64_t>(w1) << 32u)) &
                           FlatWidthMask64(mw);
      return (mw < dst_w && se) ? FlatSignExtend64(raw, mw) : raw;
    }
    case ir::DpiTypeKind::kLogicVec: {
      const uint32_t mw = std::max<uint32_t>(1u, meta_w);
      const size_t nw = WordCount(mw);
      uint32_t p0[2] = {0u, 0u}, p1[2] = {0u, 0u};
      std::memcpy(p0, src, 8u);
      if (nw >= 2u) std::memcpy(p1, src + 8u, 8u);
      const uint64_t lo = static_cast<uint64_t>(p0[0] & ~p0[1]);
      const uint64_t hi = static_cast<uint64_t>(p1[0] & ~p1[1]);
      const uint64_t raw = (lo | (hi << 32u)) & FlatWidthMask64(mw);
      return (mw < dst_w && se) ? FlatSignExtend64(raw, mw) : raw;
    }
    default:
      return 0ULL;
  }
}

[[nodiscard]] inline Logic4 ReadFlatElemToLogic4(const uint8_t* src, ir::DpiTypeKind kind,
                                                 uint32_t meta_w, bool meta_signed, uint32_t dst_w,
                                                 bool dst_signed) {
  const uint32_t ew = std::max<uint32_t>(1u, dst_w);
  switch (kind) {
    case ir::DpiTypeKind::kInt8:
    case ir::DpiTypeKind::kInt16:
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kUint32:
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kReal:
    case ir::DpiTypeKind::kShortReal:
    case ir::DpiTypeKind::kBitScalar: {
      const uint64_t v = ReadFlatElemToPackedU64(src, kind, meta_w, meta_signed, ew, dst_signed);
      if (ew <= 64u) {
        return Logic4::FromU64(ew, v, dst_signed);
      }
      const bool se = meta_signed && dst_signed && kind != ir::DpiTypeKind::kUint32 &&
                      kind != ir::DpiTypeKind::kReal && kind != ir::DpiTypeKind::kShortReal &&
                      kind != ir::DpiTypeKind::kBitScalar;
      return (se ? Logic4::FromI64(64u, static_cast<int64_t>(v), true)
                 : Logic4::FromU64(64u, v, false))
          .Resize(ew, dst_signed);
    }
    case ir::DpiTypeKind::kLogicScalar: {
      const uint8_t s = *src & 3u;
      const uint32_t vw = (s == 1u || s == 2u) ? 1u : 0u;
      const uint32_t xw = (s == 2u || s == 3u) ? 1u : 0u;
      Logic4 lv = Logic4::FromWordPair(1u, false, vw, xw);
      return (ew == 1u && !dst_signed) ? lv : lv.Resize(ew, dst_signed);
    }
    case ir::DpiTypeKind::kBitVec: {
      const uint32_t mw = std::max<uint32_t>(1u, meta_w);
      const size_t nw = WordCount(mw);
      if (nw == 1u) {
        uint32_t w0 = 0u;
        std::memcpy(&w0, src, 4u);
        Logic4 lv = Logic4::FromWordPair(mw, meta_signed, w0, 0u);
        return (ew == mw && dst_signed == meta_signed) ? lv : lv.Resize(ew, dst_signed);
      }
      if (nw <= 4u) {
        std::array<uint32_t, 4> vw{}, xw{};
        std::memcpy(vw.data(), src, nw * 4u);
        Logic4 lv = Logic4::FromPlanesSpan(mw, meta_signed, {vw.data(), nw}, {xw.data(), nw});
        return (ew == mw && dst_signed == meta_signed) ? lv : lv.Resize(ew, dst_signed);
      }
      std::vector<uint32_t> vw(nw, 0u), xw(nw, 0u);
      std::memcpy(vw.data(), src, nw * 4u);
      Logic4 lv = Logic4::FromPlanes(mw, meta_signed, std::move(vw), std::move(xw));
      return (ew == mw && dst_signed == meta_signed) ? lv : lv.Resize(ew, dst_signed);
    }
    case ir::DpiTypeKind::kLogicVec: {
      const uint32_t mw = std::max<uint32_t>(1u, meta_w);
      const size_t nw = WordCount(mw);
      if (nw == 1u) {
        uint32_t pair[2] = {0u, 0u};
        std::memcpy(pair, src, 8u);
        Logic4 lv = Logic4::FromWordPair(mw, meta_signed, pair[0] ^ pair[1], pair[1]);
        return (ew == mw && dst_signed == meta_signed) ? lv : lv.Resize(ew, dst_signed);
      }
      if (nw <= 4u) {
        std::array<uint32_t, 4> vw{}, xw{};
        for (size_t w = 0u; w < nw; ++w) {
          uint32_t pair[2] = {0u, 0u};
          std::memcpy(pair, src + w * 8u, 8u);
          vw[w] = pair[0] ^ pair[1];
          xw[w] = pair[1];
        }
        Logic4 lv = Logic4::FromPlanesSpan(mw, meta_signed, {vw.data(), nw}, {xw.data(), nw});
        return (ew == mw && dst_signed == meta_signed) ? lv : lv.Resize(ew, dst_signed);
      }
      std::vector<uint32_t> vw(nw, 0u), xw(nw, 0u);
      for (size_t w = 0u; w < nw; ++w) {
        uint32_t pair[2] = {0u, 0u};
        std::memcpy(pair, src + w * 8u, 8u);
        vw[w] = pair[0] ^ pair[1];
        xw[w] = pair[1];
      }
      Logic4 lv = Logic4::FromPlanes(mw, meta_signed, std::move(vw), std::move(xw));
      return (ew == mw && dst_signed == meta_signed) ? lv : lv.Resize(ew, dst_signed);
    }
    default:
      return Logic4::Zero(ew, dst_signed);
  }
}

inline void FlattenDynArrayToFlatBuf(const HvlHeap& heap, uint32_t handle, size_t dim_idx,
                                     const std::vector<ir::ArrayDimInfo>& dims,
                                     const ir::SubprogramArgMeta& meta, bool elem_four_state,
                                     uint8_t* flat_dst, size_t elem_stride, size_t elem_cap,
                                     size_t& cursor) {
  if (dim_idx >= dims.size() || dim_idx >= kMaxDpiFlatArrayDepth) return;
  const uint32_t cnt = dims[dim_idx].count;
  const DynArraySlot* slot = (handle != 0u) ? heap.GetDynArray(handle) : nullptr;
  if (dim_idx + 1u == dims.size()) {
    const size_t avail = (slot != nullptr) ? std::min<size_t>(cnt, slot->Size()) : 0u;
    if (slot != nullptr && slot->IsPacked()) {
      const uint32_t sw = slot->elem_width;
      const bool ss = slot->elem_signed;
      for (size_t i = 0u; i < avail && cursor < elem_cap; ++i, ++cursor) {
        WritePackedU64ToFlatElem(slot->GetU64(i), sw, ss, meta.dpi_type, meta.width, meta.is_signed,
                                 flat_dst + cursor * elem_stride);
      }
    } else if (slot != nullptr) {
      for (size_t i = 0u; i < avail && cursor < elem_cap; ++i, ++cursor) {
        WriteLogic4ToFlatElem(slot->Get(i).bits, meta.dpi_type, meta.width, meta.is_signed,
                              flat_dst + cursor * elem_stride);
      }
    }
    for (size_t i = avail; i < cnt && cursor < elem_cap; ++i, ++cursor) {
      if (elem_four_state) {
        WriteFlatElemAllX(meta.dpi_type, meta.width, flat_dst + cursor * elem_stride);
      }
    }
    return;
  }
  for (uint32_t i = 0u; i < cnt; ++i) {
    const uint32_t ch = (slot != nullptr && i < slot->Size()) ? slot->GetHandle(i) : 0u;
    FlattenDynArrayToFlatBuf(heap, ch, dim_idx + 1u, dims, meta, elem_four_state, flat_dst,
                             elem_stride, elem_cap, cursor);
  }
}

inline void WritebackFlatBufToNestedDynArray(HvlHeap& heap, uint32_t handle, size_t dim_idx,
                                             const std::vector<ir::ArrayDimInfo>& dims,
                                             const ir::SubprogramArgMeta& meta,
                                             const DpiOpenArrayData& oa, const uint8_t* flat_src,
                                             size_t& cursor) {
  if (handle == 0u || dim_idx >= dims.size() || dim_idx >= kMaxDpiFlatArrayDepth) return;
  const uint32_t cnt = dims[dim_idx].count;
  DynArraySlot* slot = heap.GetDynArray(handle);
  if (slot == nullptr) return;
  const uint32_t elem_w = std::max<uint32_t>(1u, oa.elem_width);
  if (dim_idx + 1u == dims.size()) {
    const uint64_t old_bytes = slot->ElemBytes();
    if (slot->Size() == 0u) {
      slot->index_lo = std::min(dims[dim_idx].left, dims[dim_idx].right);
      slot->index_descending = (dims[dim_idx].left > dims[dim_idx].right);
    }
    if (slot->Size() < cnt) {
      if (slot->IsPacked()) {
        slot->ResizeZero(cnt);
      } else {
        slot->Resize(cnt, HvlValue::FromLogic(oa.elem_four_state
                                                  ? Logic4::AllX(elem_w, oa.elem_signed)
                                                  : Logic4::Zero(elem_w, oa.elem_signed)));
      }
    }
    const size_t n = std::min<size_t>(slot->Size(), cnt);
    if (slot->IsPacked()) {
      const uint32_t dw = slot->elem_width;
      const bool ds = slot->elem_signed;
      for (size_t i = 0u; i < n; ++i) {
        const size_t elem_idx = cursor++;
        if (elem_idx < oa.flat_elem_count) {
          slot->SetU64(i, ReadFlatElemToPackedU64(flat_src + elem_idx * oa.flat_elem_stride,
                                                  meta.dpi_type, meta.width, meta.is_signed, dw,
                                                  ds));
        }
      }
    } else {
      for (size_t i = 0u; i < n; ++i) {
        const size_t elem_idx = cursor++;
        if (elem_idx < oa.flat_elem_count) {
          slot->Set(i, HvlValue::FromLogic(ReadFlatElemToLogic4(
                           flat_src + elem_idx * oa.flat_elem_stride, meta.dpi_type, meta.width,
                           meta.is_signed, elem_w, oa.elem_signed)));
        }
      }
    }
    (void)heap.AdjustSlotBytes(old_bytes, slot->ElemBytes());
    if (cnt > n) cursor += (cnt - n);
    return;
  }
  if (slot->Size() == 0u) {
    slot->index_lo = std::min(dims[dim_idx].left, dims[dim_idx].right);
    slot->index_descending = (dims[dim_idx].left > dims[dim_idx].right);
    slot->elem_is_handle = true;
    slot->elem_kind = ir::HvlKind::kDynArray;
  }
  if (slot->Size() < cnt) {
    const uint64_t old_bytes = slot->ElemBytes();
    slot->Resize(cnt, HvlValue::FromHandle(0u));
    (void)heap.AdjustSlotBytes(old_bytes, slot->ElemBytes());
  }
  const size_t n = std::min<size_t>(slot->Size(), cnt);
  for (size_t i = 0u; i < n; ++i) {
    uint32_t child_h = slot->GetHandle(i);
    if (child_h == 0u) {
      const ir::ArrayDimInfo& nd = dims[dim_idx + 1u];
      const bool next_leaf = (dim_idx + 2u == dims.size());
      child_h = heap.AllocDynArray(
          next_leaf ? elem_w : 64u, next_leaf ? oa.elem_signed : false, false, nd.count,
          next_leaf && oa.elem_four_state, std::min(nd.left, nd.right), nd.left > nd.right,
          !next_leaf, {}, 0u, next_leaf ? ir::HvlKind::kNone : ir::HvlKind::kDynArray, {});
      slot = heap.GetDynArray(handle);
      if (slot == nullptr || child_h == 0u) return;
      slot->Set(i, HvlValue::FromHandle(child_h));
    }
    WritebackFlatBufToNestedDynArray(heap, child_h, dim_idx + 1u, dims, meta, oa, flat_src, cursor);
    slot = heap.GetDynArray(handle);
    if (slot == nullptr) return;
  }
  if (cnt > n) {
    size_t sub_stride = 1u;
    for (size_t d = dim_idx + 1u; d < dims.size(); ++d) {
      const size_t c = static_cast<size_t>(dims[d].count);
      if (c == 0u || sub_stride > kMaxDpiFlatArrayBytes / c) {
        sub_stride = 0u;
        break;
      }
      sub_stride *= c;
    }
    const size_t rem = static_cast<size_t>(cnt) - n;
    if (sub_stride > 0u && rem <= std::numeric_limits<size_t>::max() / sub_stride) {
      cursor += rem * sub_stride;
    }
  }
}

inline uint8_t* InitDpiFlatFixedArrayBuf(DpiOpenArrayData& oa,
                                         const DpiFlatFixedArrayPlan& plan) {
  oa.flat_buf.assign((plan.total_bytes + 7u) / 8u, 0ULL);
  oa.flat_byte_size = plan.total_bytes;
  oa.flat_elem_count = plan.elem_count;
  oa.flat_elem_stride = plan.elem_stride;
  oa.has_flat_buf = true;
  return reinterpret_cast<uint8_t*>(oa.flat_buf.data());
}

inline void ResetDpiFlatFixedArrayBuf(DpiOpenArrayData& oa) noexcept {
  oa.flat_buf.clear();
  oa.flat_byte_size = 0u;
  oa.flat_elem_count = 0u;
  oa.flat_elem_stride = 0u;
  oa.has_flat_buf = false;
}

template <typename ReadElemFn>
inline void PopulateSimArrayToFlatBuf(const ir::SubprogramArgMeta& meta,
                                      const DpiFlatFixedArrayPlan& plan, uint32_t arr_total_elems,
                                      bool arr_four_state, uint8_t* dst, ReadElemFn&& read_elem) {
  if (meta.dir == ir::ArgDir::kOutput) return;
  const size_t n = std::min<size_t>(plan.elem_count, arr_total_elems);
  for (size_t idx = 0u; idx < n; ++idx) {
    if (const auto ev = read_elem(static_cast<uint32_t>(idx)); ev.has_value()) {
      WriteLogic4ToFlatElem(*ev, meta.dpi_type, meta.width, meta.is_signed,
                            dst + idx * plan.elem_stride);
    } else if (arr_four_state) {
      WriteFlatElemAllX(meta.dpi_type, meta.width, dst + idx * plan.elem_stride);
    }
  }
  if (arr_four_state) {
    for (size_t idx = n; idx < plan.elem_count; ++idx) {
      WriteFlatElemAllX(meta.dpi_type, meta.width, dst + idx * plan.elem_stride);
    }
  }
}

}  // namespace svpp::sim::detail
