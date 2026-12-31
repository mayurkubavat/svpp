// =============================================================================
// libs/svpp_dpi/src/dpi_open_array.cpp — IEEE 1800-2023 §35.5.6.1 Open-Array
// Marshaling & Element Transfer Helpers
// =============================================================================
//
// @file dpi_open_array.cpp
// @brief Implements `OpenArrayBox`, `ScopedOpenArrayHandle`, SV<->C open-array
//        marshaling, and type-checked element read/write transfer helpers.
//
// Invariants:
//   - `NormalizeDimIndex()` uses 64-bit differences so full `int32_t` index
//     bounds never suffer signed 32-bit overflow.
//   - `PutBitVecAtPtr()` / `GetBitVecAtPtr()` verify `elem_dpi_type` so 2-state
//     vector helpers never corrupt 4-state `{aval, bval}` storage on 2D/3D arrays.
//   - `kString` open-array elements marshal as contiguous `const char*` arrays
//     backed by owned `std::string` storage inside `OpenArrayBox`.
// =============================================================================

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>

#include "dpi_internal.hpp"

namespace svpp::dpi::detail {

namespace {

std::string Logic4ToPackedString(const Logic4& v) {
  const uint32_t nbytes = (v.Width() + 7u) / 8u;
  std::string out;
  out.reserve(nbytes);
  bool started = false;
  for (uint32_t bi = nbytes; bi-- > 0u;) {
    uint8_t ch = 0u;
    for (uint32_t bit = 0u; bit < 8u; ++bit) {
      const uint32_t idx = bi * 8u + bit;
      if (idx < v.Width() && v.Bit(idx) == Bit4::kOne) {
        ch = static_cast<uint8_t>(ch | static_cast<uint8_t>(1u << bit));
      }
    }
    if (ch != 0u || started) {
      started = true;
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

Logic4 PackedStringToLogic4(const char* s, uint32_t width) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  Logic4 out = Logic4::Zero(w, false);
  if (s == nullptr) {
    return out;
  }
  const size_t len = std::strlen(s);
  const size_t max_bytes = (static_cast<size_t>(w) + 7u) / 8u;
  const size_t nbytes = std::min(len, max_bytes);
  for (size_t i = 0u; i < nbytes; ++i) {
    const auto byte = static_cast<uint8_t>(s[len - 1u - i]);
    for (uint32_t bit = 0u; bit < 8u; ++bit) {
      const auto idx = static_cast<uint32_t>(i * 8u + bit);
      if (idx < w) {
        out.SetBit(idx,
                   ((static_cast<uint32_t>(byte) >> bit) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
      }
    }
  }
  return out;
}

}  // namespace

void* OpenArrayBox::DataPtr() noexcept {
  switch (elem_dpi_type) {
    case ir::DpiTypeKind::kLogicVec:
      return buf_logic_vec.empty() ? nullptr : static_cast<void*>(buf_logic_vec.data());
    case ir::DpiTypeKind::kBitVec:
      return buf_bit_vec.empty() ? nullptr : static_cast<void*>(buf_bit_vec.data());
    case ir::DpiTypeKind::kLogicScalar:
      return buf_logic_scalar.empty() ? nullptr : static_cast<void*>(buf_logic_scalar.data());
    case ir::DpiTypeKind::kBitScalar:
      return buf_bit_scalar.empty() ? nullptr : static_cast<void*>(buf_bit_scalar.data());
    case ir::DpiTypeKind::kInt8:
      return buf_i8.empty() ? nullptr : static_cast<void*>(buf_i8.data());
    case ir::DpiTypeKind::kInt16:
      return buf_i16.empty() ? nullptr : static_cast<void*>(buf_i16.data());
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle:
      return buf_i64.empty() ? nullptr : static_cast<void*>(buf_i64.data());
    case ir::DpiTypeKind::kReal:
      return buf_real.empty() ? nullptr : static_cast<void*>(buf_real.data());
    case ir::DpiTypeKind::kShortReal:
      return buf_shortreal.empty() ? nullptr : static_cast<void*>(buf_shortreal.data());
    case ir::DpiTypeKind::kUint32:
      return buf_u32.empty() ? nullptr : static_cast<void*>(buf_u32.data());
    case ir::DpiTypeKind::kString:
      return buf_cstr.empty() ? nullptr : static_cast<void*>(buf_cstr.data());
    case ir::DpiTypeKind::kUnpackedStruct:
      return (total_elems == 0u || buf_raw.empty()) ? nullptr : static_cast<void*>(buf_raw.data());
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kInt32:
      return buf_i32.empty() ? nullptr : static_cast<void*>(buf_i32.data());
  }
  return nullptr;
}

const void* OpenArrayBox::DataPtr() const noexcept {
  return const_cast<OpenArrayBox*>(this)->DataPtr();
}

void MarshalOpenArrayToBox(const sim::DpiOpenArrayData& src, OpenArrayBox& box) {
  box.dims = src.dims;
  box.elem_width = std::max<uint32_t>(1u, src.elem_width);
  box.elem_signed = src.elem_signed;
  box.elem_four_state = src.elem_four_state;
  box.elem_dpi_type = src.elem_dpi_type;
  box.total_elems = (box.elem_dpi_type == ir::DpiTypeKind::kString && !src.str_elements.empty())
                        ? src.str_elements.size()
                        : src.elements.size();

  if (box.dims.empty()) {
    const int32_t right_bound =
        (box.total_elems == 0u)
            ? -1
            : static_cast<int32_t>(std::min<size_t>(
                  box.total_elems - 1u, static_cast<size_t>(std::numeric_limits<int32_t>::max())));
    box.dims.push_back(ir::ArrayDimInfo{
        .left = 0,
        .right = right_bound,
        .count = static_cast<uint32_t>(
            std::min<size_t>(box.total_elems, std::numeric_limits<uint32_t>::max())),
    });
  }

  switch (box.elem_dpi_type) {
    case ir::DpiTypeKind::kLogicVec: {
      const size_t wpe = box.WordsPerElem();
      box.elem_stride_bytes = wpe * sizeof(svLogicVecVal);
      box.buf_logic_vec.assign(box.total_elems * wpe, svLogicVecVal{.aval = 0u, .bval = 0u});
      for (size_t i = 0; i < box.total_elems; ++i) {
        const auto vec =
            Logic4ToSvLogicVec(src.elements[i].Resize(box.elem_width, box.elem_signed));
        const size_t copy_n = std::min(wpe, vec.size());
        for (size_t w = 0; w < copy_n; ++w) {
          box.buf_logic_vec[i * wpe + w] = vec[w];
        }
      }
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const size_t wpe = box.WordsPerElem();
      box.elem_stride_bytes = wpe * sizeof(svBitVecVal);
      box.buf_bit_vec.assign(box.total_elems * wpe, 0u);
      for (size_t i = 0; i < box.total_elems; ++i) {
        const auto vec = Logic4ToSvBitVec(src.elements[i].Resize(box.elem_width, box.elem_signed));
        const size_t copy_n = std::min(wpe, vec.size());
        for (size_t w = 0; w < copy_n; ++w) {
          box.buf_bit_vec[i * wpe + w] = vec[w];
        }
      }
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      box.elem_stride_bytes = sizeof(svLogic);
      box.buf_logic_scalar.resize(box.total_elems, sv_x);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_logic_scalar[i] = Bit4ToSvLogic(src.elements[i].Bit(0));
      }
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      box.elem_stride_bytes = sizeof(svBit);
      box.buf_bit_scalar.resize(box.total_elems, 0u);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_bit_scalar[i] = (src.elements[i].Bit(0) == Bit4::kOne) ? sv_1 : sv_0;
      }
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle: {
      box.elem_stride_bytes = sizeof(int64_t);
      box.buf_i64.resize(box.total_elems, 0);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_i64[i] = static_cast<int64_t>(
            src.elements[i].ToTwoState().Resize(64, box.elem_signed).ToU64().value_or(0));
      }
      break;
    }
    case ir::DpiTypeKind::kReal: {
      box.elem_stride_bytes = sizeof(double);
      box.buf_real.resize(box.total_elems, 0.0);
      for (size_t i = 0; i < box.total_elems; ++i) {
        const uint64_t raw = src.elements[i].Resize(64, false).ToU64().value_or(0);
        double d = 0.0;
        std::memcpy(&d, &raw, sizeof(double));
        box.buf_real[i] = d;
      }
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      box.elem_stride_bytes = sizeof(float);
      box.buf_shortreal.resize(box.total_elems, 0.0F);
      for (size_t i = 0; i < box.total_elems; ++i) {
        const uint64_t raw = src.elements[i].Resize(64, false).ToU64().value_or(0);
        double d = 0.0;
        std::memcpy(&d, &raw, sizeof(double));
        box.buf_shortreal[i] = static_cast<float>(d);
      }
      break;
    }
    case ir::DpiTypeKind::kUint32: {
      box.elem_stride_bytes = sizeof(uint32_t);
      box.buf_u32.resize(box.total_elems, 0u);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_u32[i] = static_cast<uint32_t>(
            src.elements[i].ToTwoState().Resize(32, false).ToU64().value_or(0));
      }
      break;
    }
    case ir::DpiTypeKind::kString: {
      box.elem_stride_bytes = sizeof(const char*);
      box.buf_string_storage.resize(box.total_elems);
      box.buf_cstr.resize(box.total_elems, nullptr);
      for (size_t i = 0; i < box.total_elems; ++i) {
        if (i < src.str_elements.size()) {
          box.buf_string_storage[i] = src.str_elements[i];
        } else if (i < src.elements.size()) {
          box.buf_string_storage[i] = Logic4ToPackedString(src.elements[i]);
        } else {
          box.buf_string_storage[i].clear();
        }
        box.buf_cstr[i] = box.buf_string_storage[i].c_str();
      }
      break;
    }
    case ir::DpiTypeKind::kInt8: {
      box.elem_stride_bytes = sizeof(int8_t);
      box.buf_i8.resize(box.total_elems, 0);
      for (size_t i = 0; i < box.total_elems; ++i)
        box.buf_i8[i] = static_cast<int8_t>(
            src.elements[i].ToTwoState().Resize(8, box.elem_signed).ToU64().value_or(0));
      break;
    }
    case ir::DpiTypeKind::kInt16: {
      box.elem_stride_bytes = sizeof(int16_t);
      box.buf_i16.resize(box.total_elems, 0);
      for (size_t i = 0; i < box.total_elems; ++i)
        box.buf_i16[i] = static_cast<int16_t>(
            src.elements[i].ToTwoState().Resize(16, box.elem_signed).ToU64().value_or(0));
      break;
    }
    case ir::DpiTypeKind::kUnpackedStruct: {
      box.elem_stride_bytes = ComputeDpiStructLayout(box.elem_struct_fields).size;
      box.buf_struct_strings.clear();
      box.buf_raw.clear();
      if (box.total_elems > 0u) {
        ir::SubprogramArgMeta fake;
        fake.dpi_type = ir::DpiTypeKind::kUnpackedStruct;
        fake.width = box.elem_width;
        fake.dpi_struct_fields = box.elem_struct_fields;
        fake.dpi_fixed_dims = box.dims;
        MarshalFixedArrayToC(fake, src, box.buf_raw, box.buf_struct_strings);
      }
      break;
    }
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kInt32: {
      box.elem_stride_bytes = sizeof(int32_t);
      box.buf_i32.resize(box.total_elems, 0);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_i32[i] = static_cast<int32_t>(
            src.elements[i].ToTwoState().Resize(32, box.elem_signed).ToU64().value_or(0));
      }
      break;
    }
  }
}

void WritebackOpenArrayToBoxInPlace(const sim::DpiOpenArrayData& src, OpenArrayBox& box) {
  switch (box.elem_dpi_type) {
    case ir::DpiTypeKind::kLogicVec: {
      const size_t wpe = box.WordsPerElem();
      const size_t n = std::min(box.total_elems, src.elements.size());
      for (size_t i = 0; i < n; ++i) {
        const auto vec =
            Logic4ToSvLogicVec(src.elements[i].Resize(box.elem_width, box.elem_signed));
        const size_t copy_n = std::min(wpe, vec.size());
        for (size_t w = 0; w < copy_n && (i * wpe + w) < box.buf_logic_vec.size(); ++w) {
          box.buf_logic_vec[i * wpe + w] = vec[w];
        }
      }
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const size_t wpe = box.WordsPerElem();
      const size_t n = std::min(box.total_elems, src.elements.size());
      for (size_t i = 0; i < n; ++i) {
        const auto vec = Logic4ToSvBitVec(src.elements[i].Resize(box.elem_width, box.elem_signed));
        const size_t copy_n = std::min(wpe, vec.size());
        for (size_t w = 0; w < copy_n && (i * wpe + w) < box.buf_bit_vec.size(); ++w) {
          box.buf_bit_vec[i * wpe + w] = vec[w];
        }
      }
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      const size_t n =
          std::min({box.total_elems, box.buf_logic_scalar.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i) {
        box.buf_logic_scalar[i] = Bit4ToSvLogic(src.elements[i].Bit(0));
      }
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      const size_t n = std::min({box.total_elems, box.buf_bit_scalar.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i) {
        box.buf_bit_scalar[i] = (src.elements[i].Bit(0) == Bit4::kOne) ? sv_1 : sv_0;
      }
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle: {
      const size_t n = std::min({box.total_elems, box.buf_i64.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i) {
        box.buf_i64[i] = static_cast<int64_t>(
            src.elements[i].ToTwoState().Resize(64, box.elem_signed).ToU64().value_or(0));
      }
      break;
    }
    case ir::DpiTypeKind::kReal: {
      const size_t n = std::min({box.total_elems, box.buf_real.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i) {
        const uint64_t raw = src.elements[i].Resize(64, false).ToU64().value_or(0);
        double d = 0.0;
        std::memcpy(&d, &raw, sizeof(double));
        box.buf_real[i] = d;
      }
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      const size_t n = std::min({box.total_elems, box.buf_shortreal.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i) {
        const uint64_t raw = src.elements[i].Resize(64, false).ToU64().value_or(0);
        double d = 0.0;
        std::memcpy(&d, &raw, sizeof(double));
        box.buf_shortreal[i] = static_cast<float>(d);
      }
      break;
    }
    case ir::DpiTypeKind::kUint32: {
      const size_t n = std::min({box.total_elems, box.buf_u32.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i) {
        box.buf_u32[i] = static_cast<uint32_t>(
            src.elements[i].ToTwoState().Resize(32, false).ToU64().value_or(0));
      }
      break;
    }
    case ir::DpiTypeKind::kString: {
      const size_t n = std::min(box.total_elems, box.buf_string_storage.size());
      for (size_t i = 0; i < n; ++i) {
        if (i < src.str_elements.size()) {
          box.buf_string_storage[i] = src.str_elements[i];
        } else if (i < src.elements.size()) {
          box.buf_string_storage[i] = Logic4ToPackedString(src.elements[i]);
        }
        if (i < box.buf_cstr.size()) {
          box.buf_cstr[i] = box.buf_string_storage[i].c_str();
        }
      }
      break;
    }
    case ir::DpiTypeKind::kInt8: {
      const size_t n = std::min({box.total_elems, box.buf_i8.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i)
        box.buf_i8[i] = static_cast<int8_t>(
            src.elements[i].ToTwoState().Resize(8, box.elem_signed).ToU64().value_or(0));
      break;
    }
    case ir::DpiTypeKind::kInt16: {
      const size_t n = std::min({box.total_elems, box.buf_i16.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i)
        box.buf_i16[i] = static_cast<int16_t>(
            src.elements[i].ToTwoState().Resize(16, box.elem_signed).ToU64().value_or(0));
      break;
    }
    case ir::DpiTypeKind::kUnpackedStruct: {
      ir::SubprogramArgMeta fake;
      fake.dpi_type = ir::DpiTypeKind::kUnpackedStruct;
      fake.width = box.elem_width;
      fake.dpi_struct_fields = box.elem_struct_fields;
      fake.dpi_fixed_dims = box.dims;
      std::vector<uint8_t> tmp;
      MarshalFixedArrayToC(fake, src, tmp, box.buf_struct_strings);
      const size_t nb = std::min(box.buf_raw.size(), tmp.size());
      if (nb > 0u) std::memcpy(box.buf_raw.data(), tmp.data(), nb);
      break;
    }
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kInt32: {
      const size_t n = std::min({box.total_elems, box.buf_i32.size(), src.elements.size()});
      for (size_t i = 0; i < n; ++i) {
        box.buf_i32[i] = static_cast<int32_t>(
            src.elements[i].ToTwoState().Resize(32, box.elem_signed).ToU64().value_or(0));
      }
      break;
    }
  }
}

void MarshalBoxToOpenArray(const OpenArrayBox& box, sim::DpiOpenArrayData& dst) {
  dst.dims = box.dims;
  dst.elem_width = box.elem_width;
  dst.elem_signed = box.elem_signed;
  dst.elem_four_state = box.elem_four_state;
  dst.elem_dpi_type = box.elem_dpi_type;
  dst.elements.resize(box.total_elems);
  dst.str_elements.clear();
  switch (box.elem_dpi_type) {
    case ir::DpiTypeKind::kLogicVec: {
      const size_t wpe = box.WordsPerElem();
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] =
            SvLogicVecToLogic4(&box.buf_logic_vec[i * wpe], box.elem_width, box.elem_signed);
      }
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const size_t wpe = box.WordsPerElem();
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] =
            SvBitVecToLogic4(&box.buf_bit_vec[i * wpe], box.elem_width, box.elem_signed);
      }
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        Logic4 lv(1, false);
        lv.SetBit(0, SvLogicToBit4(box.buf_logic_scalar[i]));
        dst.elements[i] = std::move(lv);
      }
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromU64(1, (box.buf_bit_scalar[i] & 1u) != 0u ? 1u : 0u, false);
      }
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromI64(box.elem_width, box.buf_i64[i], box.elem_signed);
      }
      break;
    }
    case ir::DpiTypeKind::kReal: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        uint64_t raw = 0;
        std::memcpy(&raw, &box.buf_real[i], sizeof(uint64_t));
        dst.elements[i] = Logic4::FromU64(64, raw, false);
      }
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        const auto d = static_cast<double>(box.buf_shortreal[i]);
        uint64_t raw = 0;
        std::memcpy(&raw, &d, sizeof(uint64_t));
        dst.elements[i] = Logic4::FromU64(64, raw, false);
      }
      break;
    }
    case ir::DpiTypeKind::kUint32: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromU64(box.elem_width, box.buf_u32[i], false);
      }
      break;
    }
    case ir::DpiTypeKind::kString: {
      dst.str_elements.resize(box.total_elems);
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.str_elements[i] = (box.buf_cstr[i] != nullptr) ? std::string(box.buf_cstr[i]) : "";
        dst.elements[i] = PackedStringToLogic4(box.buf_cstr[i], box.elem_width);
      }
      break;
    }
    case ir::DpiTypeKind::kInt8: {
      for (size_t i = 0; i < box.total_elems; ++i)
        dst.elements[i] =
            box.elem_signed ? Logic4::FromI64(box.elem_width, box.buf_i8[i], true)
                            : Logic4::FromU64(box.elem_width, static_cast<uint8_t>(box.buf_i8[i]), false);
      break;
    }
    case ir::DpiTypeKind::kInt16: {
      for (size_t i = 0; i < box.total_elems; ++i)
        dst.elements[i] =
            box.elem_signed
                ? Logic4::FromI64(box.elem_width, box.buf_i16[i], true)
                : Logic4::FromU64(box.elem_width, static_cast<uint16_t>(box.buf_i16[i]), false);
      break;
    }
    case ir::DpiTypeKind::kUnpackedStruct: {
      ir::SubprogramArgMeta fake;
      fake.dpi_type = ir::DpiTypeKind::kUnpackedStruct;
      fake.width = box.elem_width;
      fake.dpi_struct_fields = box.elem_struct_fields;
      fake.dpi_fixed_dims = box.dims;
      UnmarshalCToFixedArray(fake, box.buf_raw.data(), box.buf_raw.size(), dst);
      break;
    }
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kInt32: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromI64(box.elem_width, box.buf_i32[i], box.elem_signed);
      }
      break;
    }
  }
}

bool NormalizeDimIndex(const ir::ArrayDimInfo& dim, int idx, size_t& out_norm) noexcept {
  if (dim.count == 0u) {
    return false;
  }
  const auto idx64 = static_cast<int64_t>(idx);
  const auto left64 = static_cast<int64_t>(dim.left);
  const auto right64 = static_cast<int64_t>(dim.right);
  if (left64 <= right64) {
    if (idx64 < left64 || idx64 > right64) {
      return false;
    }
    const auto norm = static_cast<uint64_t>(idx64 - left64);
    if (norm >= dim.count) {
      return false;
    }
    out_norm = static_cast<size_t>(norm);
    return true;
  }
  if (idx64 > left64 || idx64 < right64) {
    return false;
  }
  const auto norm = static_cast<uint64_t>(left64 - idx64);
  if (norm >= dim.count) {
    return false;
  }
  out_norm = static_cast<size_t>(norm);
  return true;
}

void* ElemPtrAtLinear(OpenArrayBox* box, size_t linear) noexcept {
  if (box == nullptr || linear >= box->total_elems) {
    return nullptr;
  }
  auto* base = static_cast<uint8_t*>(box->DataPtr());
  if (base == nullptr) {
    return nullptr;
  }
  return base + (linear * box->elem_stride_bytes);
}

void PutBitVecAtPtr(OpenArrayBox* box, void* ptr, const svBitVecVal* s) noexcept {
  if (box == nullptr || ptr == nullptr || s == nullptr) {
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = static_cast<svBit>(s[0] & 1u);
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar) {
    *static_cast<svLogic*>(ptr) = ((s[0] & 1u) != 0u) ? sv_1 : sv_0;
    return;
  }
  if (box->elem_dpi_type != ir::DpiTypeKind::kBitVec &&
      box->elem_dpi_type != ir::DpiTypeKind::kInt32 &&
      box->elem_dpi_type != ir::DpiTypeKind::kUint32) {
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svBitVecVal);
  if (box->elem_stride_bytes >= nbytes) {
    std::memcpy(ptr, s, nbytes);
  }
}

void GetBitVecAtPtr(const OpenArrayBox* box, const void* ptr, svBitVecVal* d) noexcept {
  if (box == nullptr || ptr == nullptr || d == nullptr) {
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar) {
    d[0] = static_cast<svBitVecVal>(*static_cast<const svBit*>(ptr) & 1u);
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar) {
    d[0] = (*static_cast<const svLogic*>(ptr) == sv_1) ? 1u : 0u;
    return;
  }
  if (box->elem_dpi_type != ir::DpiTypeKind::kBitVec &&
      box->elem_dpi_type != ir::DpiTypeKind::kInt32 &&
      box->elem_dpi_type != ir::DpiTypeKind::kUint32) {
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svBitVecVal);
  if (box->elem_stride_bytes >= nbytes) {
    std::memcpy(d, ptr, nbytes);
  }
}

void PutLogicVecAtPtr(OpenArrayBox* box, void* ptr, const svLogicVecVal* s) noexcept {
  if (box == nullptr || ptr == nullptr || s == nullptr) {
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar) {
    const uint32_t a = s[0].aval & 1u;
    const uint32_t b = s[0].bval & 1u;
    *static_cast<svLogic*>(ptr) = static_cast<svLogic>((b << 1u) | a);
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = ((s[0].bval & 1u) == 0u && (s[0].aval & 1u) != 0u) ? sv_1 : sv_0;
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svLogicVecVal);
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicVec && box->elem_stride_bytes >= nbytes) {
    std::memcpy(ptr, s, nbytes);
  }
}

void GetLogicVecAtPtr(const OpenArrayBox* box, const void* ptr, svLogicVecVal* d) noexcept {
  if (box == nullptr || ptr == nullptr || d == nullptr) {
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar) {
    const auto v = static_cast<uint32_t>(*static_cast<const svLogic*>(ptr));
    d[0].aval = v & 1u;
    d[0].bval = (v >> 1u) & 1u;
    return;
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar) {
    d[0].aval = static_cast<uint32_t>(*static_cast<const svBit*>(ptr) & 1u);
    d[0].bval = 0u;
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svLogicVecVal);
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicVec && box->elem_stride_bytes >= nbytes) {
    std::memcpy(d, ptr, nbytes);
  }
}

svBit GetBitScalarAtPtr(const OpenArrayBox* box, const void* ptr) noexcept {
  if (box == nullptr || ptr == nullptr) return sv_0;
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar)
    return static_cast<svBit>(*static_cast<const svBit*>(ptr) & 1u);
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar)
    return (*static_cast<const svLogic*>(ptr) == sv_1) ? sv_1 : sv_0;
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitVec ||
      box->elem_dpi_type == ir::DpiTypeKind::kInt32 ||
      box->elem_dpi_type == ir::DpiTypeKind::kUint32) {
    svBitVecVal v = 0u;
    std::memcpy(&v, ptr, sizeof(v));
    return static_cast<svBit>(v & 1u);
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicVec) {
    svLogicVecVal v{};
    std::memcpy(&v, ptr, sizeof(v));
    return ((v.bval & 1u) == 0u && (v.aval & 1u) != 0u) ? sv_1 : sv_0;
  }
  return sv_0;
}

void PutBitScalarAtPtr(OpenArrayBox* box, void* ptr, svBit value) noexcept {
  if (box == nullptr || ptr == nullptr) return;
  const svBit b = static_cast<svBit>(value & 1u);
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = b;
  } else if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar) {
    *static_cast<svLogic*>(ptr) = (b != 0u) ? sv_1 : sv_0;
  } else if (box->elem_dpi_type == ir::DpiTypeKind::kBitVec ||
             box->elem_dpi_type == ir::DpiTypeKind::kInt32 ||
             box->elem_dpi_type == ir::DpiTypeKind::kUint32) {
    svBitVecVal v = 0u;
    std::memcpy(&v, ptr, sizeof(v));
    v = (v & ~1u) | static_cast<svBitVecVal>(b);
    std::memcpy(ptr, &v, sizeof(v));
  } else if (box->elem_dpi_type == ir::DpiTypeKind::kLogicVec) {
    svLogicVecVal v{};
    std::memcpy(&v, ptr, sizeof(v));
    v.aval = (v.aval & ~1u) | static_cast<uint32_t>(b);
    v.bval &= ~1u;
    std::memcpy(ptr, &v, sizeof(v));
  }
}

svLogic GetLogicScalarAtPtr(const OpenArrayBox* box, const void* ptr) noexcept {
  if (box == nullptr || ptr == nullptr) return sv_x;
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar)
    return static_cast<svLogic>(*static_cast<const svLogic*>(ptr) & 3u);
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar)
    return ((*static_cast<const svBit*>(ptr) & 1u) != 0u) ? sv_1 : sv_0;
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicVec) {
    svLogicVecVal v{};
    std::memcpy(&v, ptr, sizeof(v));
    return static_cast<svLogic>(((v.bval & 1u) << 1u) | (v.aval & 1u));
  }
  if (box->elem_dpi_type == ir::DpiTypeKind::kBitVec ||
      box->elem_dpi_type == ir::DpiTypeKind::kInt32 ||
      box->elem_dpi_type == ir::DpiTypeKind::kUint32) {
    svBitVecVal v = 0u;
    std::memcpy(&v, ptr, sizeof(v));
    return ((v & 1u) != 0u) ? sv_1 : sv_0;
  }
  return sv_x;
}

void PutLogicScalarAtPtr(OpenArrayBox* box, void* ptr, svLogic value) noexcept {
  if (box == nullptr || ptr == nullptr) return;
  const svLogic lv = static_cast<svLogic>(value & 3u);
  if (box->elem_dpi_type == ir::DpiTypeKind::kLogicScalar) {
    *static_cast<svLogic*>(ptr) = lv;
  } else if (box->elem_dpi_type == ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = (lv == sv_1) ? sv_1 : sv_0;
  } else if (box->elem_dpi_type == ir::DpiTypeKind::kLogicVec) {
    svLogicVecVal v{};
    std::memcpy(&v, ptr, sizeof(v));
    v.aval = (v.aval & ~1u) | static_cast<uint32_t>(lv & 1u);
    v.bval = (v.bval & ~1u) | static_cast<uint32_t>((lv >> 1u) & 1u);
    std::memcpy(ptr, &v, sizeof(v));
  } else if (box->elem_dpi_type == ir::DpiTypeKind::kBitVec ||
             box->elem_dpi_type == ir::DpiTypeKind::kInt32 ||
             box->elem_dpi_type == ir::DpiTypeKind::kUint32) {
    svBitVecVal v = 0u;
    std::memcpy(&v, ptr, sizeof(v));
    v = (v & ~1u) | static_cast<svBitVecVal>(lv == sv_1 ? 1u : 0u);
    std::memcpy(ptr, &v, sizeof(v));
  }
}

}  // namespace svpp::dpi::detail

namespace svpp::dpi {

void ScopedOpenArrayHandle::BoxDeleter::operator()(void* p) const noexcept {
  delete static_cast<detail::OpenArrayBox*>(p);
}

ScopedOpenArrayHandle::ScopedOpenArrayHandle(const sim::DpiOpenArrayData& data)
    : box_(new detail::OpenArrayBox()) {
  detail::MarshalOpenArrayToBox(data, *static_cast<detail::OpenArrayBox*>(box_.get()));
}

ScopedOpenArrayHandle::~ScopedOpenArrayHandle() = default;

svOpenArrayHandle ScopedOpenArrayHandle::Handle() const noexcept {
  return box_.get();
}

void ScopedOpenArrayHandle::CopyBackTo(sim::DpiOpenArrayData& dst) const {
  if (box_ != nullptr) {
    detail::MarshalBoxToOpenArray(*static_cast<const detail::OpenArrayBox*>(box_.get()), dst);
  }
}

}  // namespace svpp::dpi
