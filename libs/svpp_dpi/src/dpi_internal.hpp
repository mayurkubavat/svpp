#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "svpp/dpi/dpi.hpp"

namespace svpp::dpi::detail {

/// Concrete backing storage for an IEEE 1800-2023 §35.5.6.1 `svOpenArrayHandle`.
struct OpenArrayBox {
  std::vector<ir::ArrayDimInfo> dims;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_four_state = false;
  ir::DpiTypeKind elem_dpi_type = ir::DpiTypeKind::kInt32;
  size_t elem_stride_bytes = 4;
  size_t total_elems = 0;

  // Contiguous C-ABI backing storage (only one active matching `elem_dpi_type`).
  std::vector<int32_t> buf_i32;
  std::vector<uint32_t> buf_u32;
  std::vector<int64_t> buf_i64;
  std::vector<double> buf_real;
  std::vector<svLogicVecVal> buf_logic_vec;
  std::vector<svBitVecVal> buf_bit_vec;
  std::vector<svLogic> buf_logic_scalar;
  std::vector<svBit> buf_bit_scalar;

  [[nodiscard]] void* DataPtr() noexcept;
  [[nodiscard]] const void* DataPtr() const noexcept;
  [[nodiscard]] size_t WordsPerElem() const noexcept {
    return std::max<size_t>(1u, (static_cast<size_t>(elem_width) + 31u) / 32u);
  }
};

/// Populates an `OpenArrayBox` from `sim::DpiOpenArrayData` prior to invoking C.
void MarshalOpenArrayToBox(const sim::DpiOpenArrayData& src, OpenArrayBox& box);

/// Marshals potentially mutated C elements from `OpenArrayBox` back into `sim::DpiOpenArrayData`.
void MarshalBoxToOpenArray(const OpenArrayBox& box, sim::DpiOpenArrayData& dst);

/// Anchors open-array & part-select `extern "C"` symbols so dead-stripping never drops them.
void RetainOpenArrayAbiSymbols() noexcept;

}  // namespace svpp::dpi::detail
