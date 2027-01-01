// =============================================================================
// libs/svpp_dpi/src/dpi_struct_abi.cpp — IEEE 1800-2023 §35.5.5/§35.5.6
// Recursive Unpacked Struct & N-D Fixed-Size Array C-ABI Marshaling
// =============================================================================
//
// @file dpi_struct_abi.cpp
// @brief Computes exact host C-ABI field offsets, alignment, and tail padding
//        using native `sizeof`/`alignof` (LP64 & LLP64 portable) and marshals
//        unpacked structs and N-D fixed-size unpacked arrays between `sv++`
//        `Logic4`/`DpiOpenArrayData` representations and contiguous C memory.
// =============================================================================

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "dpi_internal.hpp"

namespace svpp::dpi::detail {

namespace {

[[nodiscard]] CTypeLayout ComputeDpiStructLayoutImpl(
    std::span<const ir::DpiStructFieldLayout> fields, uint32_t depth) noexcept;

[[nodiscard]] CTypeLayout ComputeLeafLayout(ir::DpiTypeKind kind, uint32_t width) noexcept {
  switch (kind) {
    case ir::DpiTypeKind::kInt8:
      return {.size = sizeof(int8_t), .align = alignof(int8_t)};
    case ir::DpiTypeKind::kInt16:
      return {.size = sizeof(int16_t), .align = alignof(int16_t)};
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kVoid:
      return {.size = sizeof(int32_t), .align = alignof(int32_t)};
    case ir::DpiTypeKind::kUint32:
      return {.size = sizeof(uint32_t), .align = alignof(uint32_t)};
    case ir::DpiTypeKind::kInt64:
      return {.size = sizeof(int64_t), .align = alignof(int64_t)};
    case ir::DpiTypeKind::kChandle:
      return {.size = sizeof(void*), .align = alignof(void*)};
    case ir::DpiTypeKind::kString:
      return {.size = sizeof(const char*), .align = alignof(const char*)};
    case ir::DpiTypeKind::kReal:
      return {.size = sizeof(double), .align = alignof(double)};
    case ir::DpiTypeKind::kShortReal:
      return {.size = sizeof(float), .align = alignof(float)};
    case ir::DpiTypeKind::kBitScalar:
      return {.size = sizeof(svBit), .align = alignof(svBit)};
    case ir::DpiTypeKind::kLogicScalar:
      return {.size = sizeof(svLogic), .align = alignof(svLogic)};
    case ir::DpiTypeKind::kBitVec: {
      const size_t nwords = std::max<size_t>(1u, (static_cast<size_t>(width) + 31u) / 32u);
      size_t sz = 0u;
      if (!CheckedMulSize(nwords, sizeof(svBitVecVal), sz) || sz > kMaxDpiCBytes) {
        return {.size = 0u, .align = 1u};
      }
      return {.size = sz, .align = alignof(svBitVecVal)};
    }
    case ir::DpiTypeKind::kLogicVec: {
      const size_t nwords = std::max<size_t>(1u, (static_cast<size_t>(width) + 31u) / 32u);
      size_t sz = 0u;
      if (!CheckedMulSize(nwords, sizeof(svLogicVecVal), sz) || sz > kMaxDpiCBytes) {
        return {.size = 0u, .align = 1u};
      }
      return {.size = sz, .align = alignof(svLogicVecVal)};
    }
    case ir::DpiTypeKind::kUnpackedStruct:
      return {.size = 1u, .align = 1u};
  }
  return {.size = sizeof(int32_t), .align = alignof(int32_t)};
}

[[nodiscard]] CTypeLayout ComputeFieldElemLayoutImpl(const ir::DpiStructFieldLayout& f,
                                                     uint32_t depth) noexcept {
  if (f.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
    return ComputeDpiStructLayoutImpl(f.fields, depth);
  }
  return ComputeLeafLayout(f.dpi_type, f.width);
}

[[nodiscard]] CTypeLayout ComputeDpiStructLayoutImpl(
    std::span<const ir::DpiStructFieldLayout> fields, uint32_t depth) noexcept {
  if (depth >= kMaxDpiStructDepth) {
    return {.size = 0u, .align = 1u};
  }
  size_t offset = 0u;
  size_t max_align = 1u;
  for (const ir::DpiStructFieldLayout& f : fields) {
    const CTypeLayout elem = ComputeFieldElemLayoutImpl(f, depth + 1u);
    if (elem.size == 0u || elem.align == 0u) {
      return {.size = 0u, .align = 1u};
    }
    const size_t count = f.unpacked_dims.empty() ? 1u : SafeDimProduct(f.unpacked_dims);
    if (count == 0u) {
      return {.size = 0u, .align = 1u};
    }
    size_t field_bytes = 0u;
    if (!CheckedAlignUp(offset, elem.align, offset) ||
        !CheckedMulSize(elem.size, count, field_bytes) ||
        !CheckedAddSize(offset, field_bytes, offset) || offset > kMaxDpiCBytes) {
      return {.size = 0u, .align = 1u};
    }
    max_align = std::max(max_align, elem.align);
  }
  size_t total = 0u;
  if (!CheckedAlignUp(std::max<size_t>(1u, offset), max_align, total) || total > kMaxDpiCBytes) {
    return {.size = 0u, .align = 1u};
  }
  return {.size = total, .align = max_align};
}

[[nodiscard]] Logic4 ExtractSliceBits(const Logic4& src, uint32_t lsb, uint32_t width,
                                      bool is_signed) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  Logic4 out(w, is_signed);
  for (uint32_t b = 0u; b < w; ++b) {
    out.SetBit(b, (lsb + b < src.Width()) ? src.Bit(lsb + b) : Bit4::kZero);
  }
  return out;
}

void InsertSliceBits(Logic4& dst, uint32_t lsb, uint32_t width, const Logic4& val) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  for (uint32_t b = 0u; b < w && (lsb + b) < dst.Width(); ++b) {
    dst.SetBit(lsb + b, (b < val.Width()) ? val.Bit(b) : Bit4::kZero);
  }
}

[[nodiscard]] std::string FindStructString(
    std::span<const std::pair<uint32_t, std::string>> strs, uint32_t lsb) {
  for (const auto& [k, v] : strs) {
    if (k == lsb) return v;
  }
  return {};
}

[[nodiscard]] std::string FindArrayStructString(
    std::span<const std::pair<uint64_t, std::string>> strs, uint64_t key) {
  for (const auto& [k, v] : strs) {
    if (k == key) return v;
  }
  return {};
}

void WriteLeafToC(ir::DpiTypeKind kind, uint32_t width, bool is_signed, const Logic4& slice,
                  const std::string* str_opt, uint8_t* dst, size_t dst_cap,
                  const DpiStrInternFn& intern_str) {
  auto write_val = [&](const auto& v) {
    if (sizeof(v) <= dst_cap) std::memcpy(dst, &v, sizeof(v));
  };
  switch (kind) {
    case ir::DpiTypeKind::kInt8: {
      const auto v = static_cast<uint8_t>(slice.ToTwoState().Resize(8, is_signed).ToU64().value_or(0));
      write_val(v);
      break;
    }
    case ir::DpiTypeKind::kInt16: {
      const auto v =
          static_cast<uint16_t>(slice.ToTwoState().Resize(16, is_signed).ToU64().value_or(0));
      write_val(v);
      break;
    }
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kVoid: {
      const auto v =
          static_cast<int32_t>(slice.ToTwoState().Resize(32, is_signed).ToU64().value_or(0));
      write_val(v);
      break;
    }
    case ir::DpiTypeKind::kUint32: {
      const auto v =
          static_cast<uint32_t>(slice.ToTwoState().Resize(32, false).ToU64().value_or(0));
      write_val(v);
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle: {
      const uint64_t v = slice.ToTwoState().Resize(64, is_signed).ToU64().value_or(0);
      write_val(v);
      break;
    }
    case ir::DpiTypeKind::kReal: {
      const uint64_t raw = slice.Resize(64, false).ToU64().value_or(0);
      const double d = std::bit_cast<double>(raw);
      write_val(d);
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      const uint64_t raw = slice.Resize(64, false).ToU64().value_or(0);
      const auto f = static_cast<float>(std::bit_cast<double>(raw));
      write_val(f);
      break;
    }
    case ir::DpiTypeKind::kString: {
      const char* p = intern_str ? intern_str(str_opt != nullptr ? *str_opt : std::string{})
                                 : "";
      write_val(p);
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      const svBit b = (slice.Bit(0) == Bit4::kOne) ? sv_1 : sv_0;
      write_val(b);
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      const svLogic l = Bit4ToSvLogic(slice.Bit(0));
      write_val(l);
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const uint32_t eff_w = std::max<uint32_t>(1u, width);
      const size_t nw = WordCount(eff_w);
      const size_t nb = nw * sizeof(svBitVecVal);
      if (nb > dst_cap) break;
      const uint32_t top_m = TopWordMask(eff_w);
      auto emit = [&](const Logic4& lv) noexcept {
        const auto vw = lv.ValWords();
        const auto xw = lv.XzWords();
        for (size_t w = 0u; w < nw; ++w) {
          uint32_t word = (w < vw.size()) ? (vw[w] & ~xw[w]) : 0u;
          if (w + 1u == nw) word &= top_m;
          std::memcpy(dst + w * sizeof(svBitVecVal), &word, sizeof(svBitVecVal));
        }
      };
      if (slice.Width() == eff_w) emit(slice); else emit(slice.Resize(eff_w, is_signed));
      break;
    }
    case ir::DpiTypeKind::kLogicVec: {
      const uint32_t eff_w = std::max<uint32_t>(1u, width);
      const size_t nw = WordCount(eff_w);
      const size_t nb = nw * sizeof(svLogicVecVal);
      if (nb > dst_cap) break;
      const uint32_t top_m = TopWordMask(eff_w);
      auto emit = [&](const Logic4& lv) noexcept {
        const auto vw = lv.ValWords();
        const auto xw = lv.XzWords();
        for (size_t w = 0u; w < nw; ++w) {
          uint32_t val_w = (w < vw.size()) ? vw[w] : 0u;
          uint32_t xz_w = (w < xw.size()) ? xw[w] : 0u;
          if (w + 1u == nw) { val_w &= top_m; xz_w &= top_m; }
          const svLogicVecVal word{.aval = val_w ^ xz_w, .bval = xz_w};
          std::memcpy(dst + w * sizeof(svLogicVecVal), &word, sizeof(svLogicVecVal));
        }
      };
      if (slice.Width() == eff_w) emit(slice); else emit(slice.Resize(eff_w, is_signed));
      break;
    }
    case ir::DpiTypeKind::kUnpackedStruct:
      break;
  }
}

void ReadLeafFromC(ir::DpiTypeKind kind, uint32_t width, bool is_signed, const uint8_t* src,
                   size_t src_cap, Logic4& out_slice, std::string* out_str) {
  switch (kind) {
    case ir::DpiTypeKind::kInt8: {
      uint8_t v = 0;
      if (sizeof(v) <= src_cap) std::memcpy(&v, src, sizeof(v));
      out_slice = is_signed ? Logic4::FromI64(8, static_cast<int8_t>(v), true)
                            : Logic4::FromU64(8, v, false);
      break;
    }
    case ir::DpiTypeKind::kInt16: {
      uint16_t v = 0;
      if (sizeof(v) <= src_cap) std::memcpy(&v, src, sizeof(v));
      out_slice = is_signed ? Logic4::FromI64(16, static_cast<int16_t>(v), true)
                            : Logic4::FromU64(16, v, false);
      break;
    }
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kVoid: {
      int32_t v = 0;
      if (sizeof(v) <= src_cap) std::memcpy(&v, src, sizeof(v));
      out_slice = Logic4::FromI64(std::max<uint32_t>(1u, width), v, is_signed);
      break;
    }
    case ir::DpiTypeKind::kUint32: {
      uint32_t v = 0;
      if (sizeof(v) <= src_cap) std::memcpy(&v, src, sizeof(v));
      out_slice = Logic4::FromU64(std::max<uint32_t>(1u, width), v, false);
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle: {
      uint64_t v = 0;
      if (sizeof(v) <= src_cap) std::memcpy(&v, src, sizeof(v));
      out_slice = Logic4::FromU64(std::max<uint32_t>(1u, width), v, is_signed);
      break;
    }
    case ir::DpiTypeKind::kReal: {
      double d = 0.0;
      if (sizeof(d) <= src_cap) std::memcpy(&d, src, sizeof(d));
      out_slice = Logic4::FromU64(64, std::bit_cast<uint64_t>(d), false);
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      float f = 0.0F;
      if (sizeof(f) <= src_cap) std::memcpy(&f, src, sizeof(f));
      const auto d = static_cast<double>(f);
      out_slice = Logic4::FromU64(64, std::bit_cast<uint64_t>(d), false);
      break;
    }
    case ir::DpiTypeKind::kString: {
      const char* p = nullptr;
      if (sizeof(p) <= src_cap) std::memcpy(&p, src, sizeof(p));
      if (out_str != nullptr) *out_str = (p != nullptr) ? std::string(p) : std::string{};
      out_slice = Logic4::Zero(64, false);
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      svBit b = sv_0;
      if (sizeof(b) <= src_cap) std::memcpy(&b, src, sizeof(b));
      out_slice = Logic4::FromU64(1, (b & 1u) != 0u ? 1u : 0u, false);
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      svLogic l = sv_x;
      if (sizeof(l) <= src_cap) std::memcpy(&l, src, sizeof(l));
      Logic4 lv(1, false);
      lv.SetBit(0, SvLogicToBit4(l));
      out_slice = std::move(lv);
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const uint32_t eff_w = std::max<uint32_t>(1u, width);
      const size_t nw = WordCount(eff_w);
      const size_t nb = nw * sizeof(svBitVecVal);
      if (nb > src_cap) {
        out_slice = Logic4::Zero(eff_w, is_signed);
      } else if (nw == 1u) {
        uint32_t w0 = 0u;
        std::memcpy(&w0, src, sizeof(w0));
        out_slice = Logic4::FromWordPair(eff_w, is_signed, w0, 0u);
      } else if (nw <= 4u) {
        std::array<uint32_t, 4> vw{}, xw{};
        std::memcpy(vw.data(), src, nb);
        out_slice = Logic4::FromPlanesSpan(eff_w, is_signed, {vw.data(), nw}, {xw.data(), nw});
      } else {
        std::vector<uint32_t> vw(nw, 0u), xw(nw, 0u);
        std::memcpy(vw.data(), src, nb);
        out_slice = Logic4::FromPlanes(eff_w, is_signed, std::move(vw), std::move(xw));
      }
      break;
    }
    case ir::DpiTypeKind::kLogicVec: {
      const uint32_t eff_w = std::max<uint32_t>(1u, width);
      const size_t nw = WordCount(eff_w);
      const size_t nb = nw * sizeof(svLogicVecVal);
      if (nb > src_cap) {
        out_slice = Logic4::Zero(eff_w, is_signed);
      } else if (nw == 1u) {
        svLogicVecVal w0{.aval = 0u, .bval = 0u};
        std::memcpy(&w0, src, sizeof(w0));
        out_slice = Logic4::FromWordPair(eff_w, is_signed, w0.aval ^ w0.bval, w0.bval);
      } else if (nw <= 4u) {
        std::array<uint32_t, 4> vw{}, xw{};
        for (size_t w = 0u; w < nw; ++w) {
          svLogicVecVal lw{.aval = 0u, .bval = 0u};
          std::memcpy(&lw, src + w * sizeof(svLogicVecVal), sizeof(lw));
          vw[w] = lw.aval ^ lw.bval;
          xw[w] = lw.bval;
        }
        out_slice = Logic4::FromPlanesSpan(eff_w, is_signed, {vw.data(), nw}, {xw.data(), nw});
      } else {
        std::vector<uint32_t> vw(nw, 0u), xw(nw, 0u);
        for (size_t w = 0u; w < nw; ++w) {
          svLogicVecVal lw{.aval = 0u, .bval = 0u};
          std::memcpy(&lw, src + w * sizeof(svLogicVecVal), sizeof(lw));
          vw[w] = lw.aval ^ lw.bval;
          xw[w] = lw.bval;
        }
        out_slice = Logic4::FromPlanes(eff_w, is_signed, std::move(vw), std::move(xw));
      }
      break;
    }
    case ir::DpiTypeKind::kUnpackedStruct:
      break;
  }
}

void MarshalStructFieldsAt(std::span<const ir::DpiStructFieldLayout> fields, const Logic4& sv_bits,
                           uint32_t sv_base_lsb,
                           const std::function<std::string(uint32_t)>& find_str, uint8_t* c_base,
                           size_t c_cap, const DpiStrInternFn& intern_str, uint32_t depth) {
  if (depth >= kMaxDpiStructDepth) return;
  size_t c_off = 0u;
  for (const ir::DpiStructFieldLayout& f : fields) {
    const CTypeLayout elem_lay = ComputeFieldElemLayoutImpl(f, depth + 1u);
    const size_t count = f.unpacked_dims.empty() ? 1u : SafeDimProduct(f.unpacked_dims);
    size_t field_bytes = 0u;
    if (elem_lay.size == 0u || count == 0u || !CheckedAlignUp(c_off, elem_lay.align, c_off) ||
        !CheckedMulSize(elem_lay.size, count, field_bytes)) {
      return;
    }
    for (size_t ei = 0u; ei < count; ++ei) {
      size_t elem_off = 0u;
      size_t elem_c = 0u;
      if (!CheckedMulSize(ei, elem_lay.size, elem_off) || !CheckedAddSize(c_off, elem_off, elem_c) ||
          elem_c > c_cap || elem_lay.size > c_cap - elem_c) {
        break;
      }
      const uint64_t elem_sv64 = static_cast<uint64_t>(sv_base_lsb) + f.sv_lsb_offset +
                                 ei * static_cast<uint64_t>(f.width);
      if (elem_sv64 > std::numeric_limits<uint32_t>::max()) break;
      const auto elem_sv = static_cast<uint32_t>(elem_sv64);
      if (f.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
        MarshalStructFieldsAt(f.fields, sv_bits, elem_sv, find_str, c_base + elem_c,
                              elem_lay.size, intern_str, depth + 1u);
      } else if (f.dpi_type == ir::DpiTypeKind::kString) {
        const std::string s = find_str(elem_sv);
        WriteLeafToC(f.dpi_type, f.width, f.is_signed, Logic4::Zero(64, false), &s,
                     c_base + elem_c, elem_lay.size, intern_str);
      } else {
        const Logic4 slice = ExtractSliceBits(sv_bits, elem_sv, f.width, f.is_signed);
        WriteLeafToC(f.dpi_type, f.width, f.is_signed, slice, nullptr, c_base + elem_c,
                     elem_lay.size, intern_str);
      }
    }
    if (!CheckedAddSize(c_off, field_bytes, c_off)) return;
  }
}

void UnmarshalStructFieldsAt(std::span<const ir::DpiStructFieldLayout> fields, const uint8_t* c_base,
                             size_t c_cap, uint32_t sv_base_lsb, Logic4& out_bits,
                             const std::function<void(uint32_t, std::string)>& emit_str,
                             uint32_t depth) {
  if (depth >= kMaxDpiStructDepth) return;
  size_t c_off = 0u;
  for (const ir::DpiStructFieldLayout& f : fields) {
    const CTypeLayout elem_lay = ComputeFieldElemLayoutImpl(f, depth + 1u);
    const size_t count = f.unpacked_dims.empty() ? 1u : SafeDimProduct(f.unpacked_dims);
    size_t field_bytes = 0u;
    if (elem_lay.size == 0u || count == 0u || !CheckedAlignUp(c_off, elem_lay.align, c_off) ||
        !CheckedMulSize(elem_lay.size, count, field_bytes)) {
      return;
    }
    for (size_t ei = 0u; ei < count; ++ei) {
      size_t elem_off = 0u;
      size_t elem_c = 0u;
      if (!CheckedMulSize(ei, elem_lay.size, elem_off) || !CheckedAddSize(c_off, elem_off, elem_c) ||
          elem_c > c_cap || elem_lay.size > c_cap - elem_c) {
        break;
      }
      const uint64_t elem_sv64 = static_cast<uint64_t>(sv_base_lsb) + f.sv_lsb_offset +
                                 ei * static_cast<uint64_t>(f.width);
      if (elem_sv64 > std::numeric_limits<uint32_t>::max()) break;
      const auto elem_sv = static_cast<uint32_t>(elem_sv64);
      if (f.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
        UnmarshalStructFieldsAt(f.fields, c_base + elem_c, elem_lay.size, elem_sv, out_bits,
                                emit_str, depth + 1u);
      } else if (f.dpi_type == ir::DpiTypeKind::kString) {
        Logic4 dummy;
        std::string s;
        ReadLeafFromC(f.dpi_type, f.width, f.is_signed, c_base + elem_c, elem_lay.size, dummy, &s);
        emit_str(elem_sv, std::move(s));
      } else {
        Logic4 slice;
        ReadLeafFromC(f.dpi_type, f.width, f.is_signed, c_base + elem_c, elem_lay.size, slice,
                      nullptr);
        InsertSliceBits(out_bits, elem_sv, f.width, slice);
      }
    }
    if (!CheckedAddSize(c_off, field_bytes, c_off)) return;
  }
}

}  // namespace

size_t SafeDimProduct(std::span<const ir::ArrayDimInfo> dims) noexcept {
  if (dims.empty()) return 0u;
  size_t total = 1u;
  for (const ir::ArrayDimInfo& d : dims) {
    const size_t c = static_cast<size_t>(d.count);
    if (c == 0u) return 0u;
    if (!CheckedMulSize(total, c, total) || total > kMaxDpiCBytes) return 0u;
  }
  return total;
}

CTypeLayout ComputeDpiStructLayout(std::span<const ir::DpiStructFieldLayout> fields) noexcept {
  return ComputeDpiStructLayoutImpl(fields, 0u);
}

CTypeLayout ComputeDpiElemLayout(const ir::SubprogramArgMeta& meta) noexcept {
  if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
    return ComputeDpiStructLayout(meta.dpi_struct_fields);
  }
  return ComputeLeafLayout(meta.dpi_type, meta.width);
}

size_t ComputeDpiFixedArrayBytes(const ir::SubprogramArgMeta& meta) noexcept {
  const size_t n = SafeDimProduct(meta.dpi_fixed_dims);
  if (n == 0u) return 0u;
  const CTypeLayout elem_lay = ComputeDpiElemLayout(meta);
  if (elem_lay.size == 0u) return 0u;
  size_t total_bytes = 0u;
  if (!CheckedMulSize(n, elem_lay.size, total_bytes) || total_bytes > kMaxDpiCBytes) {
    return 0u;
  }
  return total_bytes;
}

void MarshalUnpackedStructToC(std::span<const ir::DpiStructFieldLayout> fields,
                              const Logic4& sv_bits,
                              std::span<const std::pair<uint32_t, std::string>> struct_strings,
                              std::vector<uint8_t>& out_buf, const DpiStrInternFn& intern_str) {
  const CTypeLayout lay = ComputeDpiStructLayout(fields);
  if (lay.size == 0u || lay.size > kMaxDpiCBytes) {
    out_buf.clear();
    return;
  }
  out_buf.assign(lay.size, 0u);
  auto find_str = [&](uint32_t lsb) { return FindStructString(struct_strings, lsb); };
  MarshalStructFieldsAt(fields, sv_bits, 0u, find_str, out_buf.data(), out_buf.size(), intern_str,
                        0u);
}

void UnmarshalCToUnpackedStruct(std::span<const ir::DpiStructFieldLayout> fields,
                                const uint8_t* c_buf, size_t c_buf_size, uint32_t total_sv_width,
                                Logic4& out_bits,
                                std::vector<std::pair<uint32_t, std::string>>& out_strings) {
  out_bits = Logic4::Zero(std::max<uint32_t>(1u, total_sv_width), false);
  out_strings.clear();
  if (c_buf == nullptr || c_buf_size == 0u) return;
  if (ComputeDpiStructLayout(fields).size == 0u) return;
  auto emit_str = [&](uint32_t lsb, std::string s) { out_strings.emplace_back(lsb, std::move(s)); };
  UnmarshalStructFieldsAt(fields, c_buf, c_buf_size, 0u, out_bits, emit_str, 0u);
}

void MarshalFixedArrayToC(const ir::SubprogramArgMeta& meta, const sim::DpiOpenArrayData& src,
                          std::vector<uint8_t>& out_buf, const DpiStrInternFn& intern_str) {
  const size_t n = SafeDimProduct(meta.dpi_fixed_dims);
  const CTypeLayout elem_lay = ComputeDpiElemLayout(meta);
  size_t total_bytes = 0u;
  if (n == 0u || elem_lay.size == 0u || !CheckedMulSize(n, elem_lay.size, total_bytes) ||
      total_bytes > kMaxDpiCBytes) {
    out_buf.clear();
    return;
  }
  out_buf.assign(total_bytes, 0u);
  for (size_t i = 0u; i < n; ++i) {
    size_t off = 0u;
    if (!CheckedMulSize(i, elem_lay.size, off) || off > out_buf.size() ||
        elem_lay.size > out_buf.size() - off) {
      break;
    }
    if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
      const Logic4& elem_bits =
          (i < src.elements.size()) ? src.elements[i] : Logic4::Zero(meta.width, false);
      const uint64_t key_base = static_cast<uint64_t>(i) * meta.width;
      auto find_str = [&](uint32_t lsb) {
        return FindArrayStructString(src.struct_strings, key_base + lsb);
      };
      MarshalStructFieldsAt(meta.dpi_struct_fields, elem_bits, 0u, find_str, out_buf.data() + off,
                            elem_lay.size, intern_str, 0u);
    } else if (meta.dpi_type == ir::DpiTypeKind::kString) {
      const std::string s = (i < src.str_elements.size()) ? src.str_elements[i] : std::string{};
      WriteLeafToC(meta.dpi_type, meta.width, meta.is_signed, Logic4::Zero(1, false), &s,
                   out_buf.data() + off, elem_lay.size, intern_str);
    } else {
      const Logic4& elem_bits =
          (i < src.elements.size()) ? src.elements[i] : Logic4::Zero(meta.width, meta.is_signed);
      WriteLeafToC(meta.dpi_type, meta.width, meta.is_signed, elem_bits, nullptr,
                   out_buf.data() + off, elem_lay.size, intern_str);
    }
  }
}

void UnmarshalCToFixedArray(const ir::SubprogramArgMeta& meta, const uint8_t* c_buf,
                            size_t c_buf_size, sim::DpiOpenArrayData& dst) {
  const size_t n = SafeDimProduct(meta.dpi_fixed_dims);
  const CTypeLayout elem_lay = ComputeDpiElemLayout(meta);
  dst.dims = meta.dpi_fixed_dims;
  dst.elem_width = meta.width;
  dst.elem_signed = meta.is_signed;
  dst.elem_four_state = meta.four_state;
  dst.elem_dpi_type = meta.dpi_type;
  dst.elements.clear();
  dst.str_elements.clear();
  dst.struct_strings.clear();
  size_t total_bytes = 0u;
  if (n == 0u || elem_lay.size == 0u || !CheckedMulSize(n, elem_lay.size, total_bytes) ||
      total_bytes > kMaxDpiCBytes) {
    return;
  }
  dst.elements.resize(n);
  if (meta.dpi_type == ir::DpiTypeKind::kString) {
    dst.str_elements.resize(n);
  }
  if (c_buf == nullptr) return;
  for (size_t i = 0u; i < n; ++i) {
    size_t off = 0u;
    if (!CheckedMulSize(i, elem_lay.size, off) || off > c_buf_size ||
        elem_lay.size > c_buf_size - off) {
      break;
    }
    if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
      dst.elements[i] = Logic4::Zero(std::max<uint32_t>(1u, meta.width), false);
      const uint64_t key_base = static_cast<uint64_t>(i) * meta.width;
      auto emit_str = [&](uint32_t lsb, std::string s) {
        dst.struct_strings.emplace_back(key_base + lsb, std::move(s));
      };
      UnmarshalStructFieldsAt(meta.dpi_struct_fields, c_buf + off, elem_lay.size, 0u,
                              dst.elements[i], emit_str, 0u);
    } else if (meta.dpi_type == ir::DpiTypeKind::kString) {
      Logic4 dummy;
      ReadLeafFromC(meta.dpi_type, meta.width, meta.is_signed, c_buf + off, elem_lay.size, dummy,
                    &dst.str_elements[i]);
      dst.elements[i] = Logic4::Zero(1, false);
    } else {
      ReadLeafFromC(meta.dpi_type, meta.width, meta.is_signed, c_buf + off, elem_lay.size,
                    dst.elements[i], nullptr);
    }
  }
}

}  // namespace svpp::dpi::detail
