// =============================================================================
// libs/svpp_dpi/src/dpi_internal.hpp — Private DPI-C Runtime & ABI Utilities
// =============================================================================
//
// @file dpi_internal.hpp
// @brief Shared private helpers, `OpenArrayBox` backing layout, scope guard,
//        and cross-TU declarations for `svpp_dpi`.
//
// Invariants:
//   - Shared scalar/alignment helpers (`Bit4ToSvLogic`, `SvLogicToBit4`,
//     `AlignUp`, `ScopedDpiScopeGuard`) live here once for `dpi.cpp`,
//     `dpi_fiber_abi.cpp`, and `dpi_export_shims.cpp`.
//   - `OpenArrayBox` keeps `buf_cstr` pointers backed by `buf_string_storage`
//     so `kString` open-array elements expose valid `const char**` storage.
// =============================================================================

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "svpp/dpi/dpi.hpp"

namespace svpp::dpi::detail {

/// Converts a 4-state `Bit4` value to an IEEE 1800 Annex I `svLogic` scalar.
[[nodiscard]] inline svLogic Bit4ToSvLogic(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero:
      return sv_0;
    case Bit4::kOne:
      return sv_1;
    case Bit4::kZ:
      return sv_z;
    case Bit4::kX:
      return sv_x;
  }
  return sv_x;
}

/// Converts an IEEE 1800 Annex I `svLogic` scalar to a 4-state `Bit4` value.
[[nodiscard]] inline Bit4 SvLogicToBit4(svLogic s) noexcept {
  switch (s & 3u) {
    case sv_0:
      return Bit4::kZero;
    case sv_1:
      return Bit4::kOne;
    case sv_z:
      return Bit4::kZ;
    default:
      return Bit4::kX;
  }
}

/// Maximum recursion depth for nested unpacked DPI-C structs.
inline constexpr uint32_t kMaxDpiStructDepth = 32u;

/// Maximum single C-ABI struct or fixed-array marshaling buffer size (64 MiB).
inline constexpr size_t kMaxDpiCBytes = 64u * 1024u * 1024u;

/// Checked `size_t` addition returning false on overflow.
[[nodiscard]] inline bool CheckedAddSize(size_t a, size_t b, size_t& out) noexcept {
  if (a > std::numeric_limits<size_t>::max() - b) {
    return false;
  }
  out = a + b;
  return true;
}

/// Checked `size_t` multiplication returning false on overflow.
[[nodiscard]] inline bool CheckedMulSize(size_t a, size_t b, size_t& out) noexcept {
  if (a != 0u && b > std::numeric_limits<size_t>::max() / a) {
    return false;
  }
  out = a * b;
  return true;
}

/// Checked power-of-two alignment rounding returning false on overflow.
[[nodiscard]] inline bool CheckedAlignUp(size_t offset, size_t align, size_t& out) noexcept {
  if (align <= 1u) {
    out = offset;
    return true;
  }
  const size_t mask = align - 1u;
  if (offset > std::numeric_limits<size_t>::max() - mask) {
    return false;
  }
  out = (offset + mask) & ~mask;
  return true;
}

/// Rounds @p offset up to the next multiple of power-of-two @p align.
[[nodiscard]] inline size_t AlignUp(size_t offset, size_t align) noexcept {
  return (offset + align - 1u) & ~(align - 1u);
}

/// RAII guard restoring the thread-local active DPI `svScope` on scope exit.
struct ScopedDpiScopeGuard {
  svScope prev = nullptr;

  explicit ScopedDpiScopeGuard(svScope next_scope) noexcept : prev(svGetScope()) {
    if (next_scope != nullptr) {
      svSetScope(next_scope);
    }
  }
  ScopedDpiScopeGuard() noexcept : prev(svGetScope()) {}
  ~ScopedDpiScopeGuard() noexcept { svSetScope(prev); }

  ScopedDpiScopeGuard(const ScopedDpiScopeGuard&) = delete;
  ScopedDpiScopeGuard& operator=(const ScopedDpiScopeGuard&) = delete;
};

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
  std::vector<int8_t> buf_i8;
  std::vector<int16_t> buf_i16;
  std::vector<int32_t> buf_i32;
  std::vector<uint32_t> buf_u32;
  std::vector<int64_t> buf_i64;
  std::vector<double> buf_real;
  std::vector<float> buf_shortreal;
  std::vector<svLogicVecVal> buf_logic_vec;
  std::vector<svBitVecVal> buf_bit_vec;
  std::vector<svLogic> buf_logic_scalar;
  std::vector<svBit> buf_bit_scalar;
  std::vector<std::string> buf_string_storage;
  std::vector<const char*> buf_cstr;
  std::vector<uint8_t> buf_raw;
  std::deque<std::string> buf_struct_strings;
  std::vector<ir::DpiStructFieldLayout> elem_struct_fields;

  [[nodiscard]] void* DataPtr() noexcept;
  [[nodiscard]] const void* DataPtr() const noexcept;
  [[nodiscard]] size_t WordsPerElem() const noexcept {
    return std::max<size_t>(1u, (static_cast<size_t>(elem_width) + 31u) / 32u);
  }
};

/// Populates an `OpenArrayBox` from `sim::DpiOpenArrayData` prior to invoking C.
void MarshalOpenArrayToBox(const sim::DpiOpenArrayData& src, OpenArrayBox& box);

/// Updates an existing `OpenArrayBox`'s element values in-place without clobbering caller metadata.
void WritebackOpenArrayToBoxInPlace(const sim::DpiOpenArrayData& src, OpenArrayBox& box);

/// Marshals potentially mutated C elements from `OpenArrayBox` back into `sim::DpiOpenArrayData`.
void MarshalBoxToOpenArray(const OpenArrayBox& box, sim::DpiOpenArrayData& dst);

/// Normalizes an SV dimension index into `[0, dim.count)` using 64-bit arithmetic.
[[nodiscard]] bool NormalizeDimIndex(const ir::ArrayDimInfo& dim, int idx,
                                     size_t& out_norm) noexcept;

/// Computes the byte address of linear element @p linear inside @p box.
[[nodiscard]] void* ElemPtrAtLinear(OpenArrayBox* box, size_t linear) noexcept;

/// Writes a 2-state canonical vector @p s into element @p ptr (checking `elem_dpi_type`).
void PutBitVecAtPtr(OpenArrayBox* box, void* ptr, const svBitVecVal* s) noexcept;

/// Reads element @p ptr into 2-state canonical vector @p d (checking `elem_dpi_type`).
void GetBitVecAtPtr(const OpenArrayBox* box, const void* ptr, svBitVecVal* d) noexcept;

/// Writes a 4-state canonical vector @p s into element @p ptr (checking `elem_dpi_type`).
void PutLogicVecAtPtr(OpenArrayBox* box, void* ptr, const svLogicVecVal* s) noexcept;

/// Reads element @p ptr into 4-state canonical vector @p d (checking `elem_dpi_type`).
void GetLogicVecAtPtr(const OpenArrayBox* box, const void* ptr, svLogicVecVal* d) noexcept;

/// Reads a single 2-state scalar `svBit` from open-array element @p ptr.
[[nodiscard]] svBit GetBitScalarAtPtr(const OpenArrayBox* box, const void* ptr) noexcept;

/// Writes a single 2-state scalar `svBit` into open-array element @p ptr.
void PutBitScalarAtPtr(OpenArrayBox* box, void* ptr, svBit value) noexcept;

/// Reads a single 4-state scalar `svLogic` from open-array element @p ptr.
[[nodiscard]] svLogic GetLogicScalarAtPtr(const OpenArrayBox* box, const void* ptr) noexcept;

/// Writes a single 4-state scalar `svLogic` into open-array element @p ptr.
void PutLogicScalarAtPtr(OpenArrayBox* box, void* ptr, svLogic value) noexcept;

/// Host C-ABI size and alignment pair computed from native `sizeof`/`alignof`.
struct CTypeLayout {
  size_t size = 1;
  size_t align = 1;
};

/// String-interner callback returning a C string pointer valid for the target ABI lifetime.
using DpiStrInternFn = std::function<const char*(std::string)>;

/// Builds a `DpiStrInternFn` backed by a caller-owned `std::deque<std::string>` arena.
[[nodiscard]] inline DpiStrInternFn MakeArenaStrInterner(std::deque<std::string>& arena) {
  return [&arena](std::string s) -> const char* {
    arena.push_back(std::move(s));
    return arena.back().c_str();
  };
}

/// Computes the checked element count product of @p dims (returns 0 on empty, zero, or overflow).
[[nodiscard]] size_t SafeDimProduct(std::span<const ir::ArrayDimInfo> dims) noexcept;

/// Computes the exact host C-ABI `(size, align)` of a leaf or recursive struct DPI-C type
/// (returns `size == 0` on recursion-depth exhaustion or size overflow).
[[nodiscard]] CTypeLayout ComputeDpiStructLayout(
    std::span<const ir::DpiStructFieldLayout> fields) noexcept;

/// Computes the exact host C-ABI `(size, align)` of one element described by `meta`.
[[nodiscard]] CTypeLayout ComputeDpiElemLayout(const ir::SubprogramArgMeta& meta) noexcept;

/// Computes the checked total C-ABI byte size of a fixed-size unpacked array (0 on overflow/empty).
[[nodiscard]] size_t ComputeDpiFixedArrayBytes(const ir::SubprogramArgMeta& meta) noexcept;

/// Marshals an SV unpacked struct `Logic4` (plus embedded strings) into a contiguous C-ABI buffer.
void MarshalUnpackedStructToC(std::span<const ir::DpiStructFieldLayout> fields,
                              const Logic4& sv_bits,
                              std::span<const std::pair<uint32_t, std::string>> struct_strings,
                              std::vector<uint8_t>& out_buf, const DpiStrInternFn& intern_str);

inline void MarshalUnpackedStructToC(
    std::span<const ir::DpiStructFieldLayout> fields, const Logic4& sv_bits,
    std::span<const std::pair<uint32_t, std::string>> struct_strings, std::vector<uint8_t>& out_buf,
    std::deque<std::string>& str_arena) {
  MarshalUnpackedStructToC(fields, sv_bits, struct_strings, out_buf,
                           MakeArenaStrInterner(str_arena));
}

/// Unmarshals a contiguous C-ABI struct buffer back into an SV `Logic4` and embedded strings.
void UnmarshalCToUnpackedStruct(std::span<const ir::DpiStructFieldLayout> fields,
                                const uint8_t* c_buf, size_t c_buf_size, uint32_t total_sv_width,
                                Logic4& out_bits,
                                std::vector<std::pair<uint32_t, std::string>>& out_strings);

/// Marshals an N-D fixed-size unpacked array into a contiguous row-major C-ABI buffer.
void MarshalFixedArrayToC(const ir::SubprogramArgMeta& meta, const sim::DpiOpenArrayData& src,
                          std::vector<uint8_t>& out_buf, const DpiStrInternFn& intern_str);

inline void MarshalFixedArrayToC(const ir::SubprogramArgMeta& meta,
                                 const sim::DpiOpenArrayData& src, std::vector<uint8_t>& out_buf,
                                 std::deque<std::string>& str_arena) {
  MarshalFixedArrayToC(meta, src, out_buf, MakeArenaStrInterner(str_arena));
}

/// Unmarshals a contiguous row-major C-ABI buffer back into an N-D fixed-size `DpiOpenArrayData`.
void UnmarshalCToFixedArray(const ir::SubprogramArgMeta& meta, const uint8_t* c_buf,
                            size_t c_buf_size, sim::DpiOpenArrayData& dst);

/// Sets the thread-local IEEE 1800-2023 §35.9 disabled state flag (`svIsDisabledState`).
void SetThreadDpiDisabledState(bool disabled) noexcept;

/// Anchors open-array & part-select `extern "C"` symbols so dead-stripping never drops them.
void RetainOpenArrayAbiSymbols() noexcept;

/// Anchors export-shim `extern "C"` symbols so dead-stripping never drops them.
void RetainFiberAbiSymbols() noexcept;

/// Looks up a thread-safe copy of the active scoped export entry for `name` under `svGetScope()`.
[[nodiscard]] std::optional<ExportFullEntry> FindScopedExportForAbi(std::string_view name);

/// Allocates/returns a real C function pointer shim slot for `c_name`.
[[nodiscard]] std::optional<uint32_t> RegisterExportShimSlotIndex(std::string c_name);
[[nodiscard]] void* RegisterExportShimSlot(std::string c_name);
[[nodiscard]] void* LookupExportShimSlot(std::string_view c_name) noexcept;
[[nodiscard]] size_t ExportShimCapacity() noexcept;
void ClearExportShimSlots() noexcept;

/// Invokes an arbitrary C function symbol with full multi-arg (>6) & IEEE-754 real/shortreal ABI.
[[nodiscard]] Result<sim::DpiArgVal> InvokeNativeDpiImport(void* sym, const ir::SimSubprogram& sub,
                                                           std::vector<sim::DpiArgVal>& args);

/// Runs an `import "DPI-C" context task` on a cooperative lockstep fiber.
[[nodiscard]] std::unique_ptr<sim::DpiTaskFiberSession> StartNativeDpiTaskFiber(
    void* sym, const ir::SimSubprogram& sub, svScope call_scope, std::vector<sim::DpiArgVal> args,
    sim::DpiFiberYield& first_yield);

/// Returns true if the current thread is executing inside a cooperative DPI task fiber and
/// yields to the kernel to execute an `export "DPI-C" task` (which may block on `#delay`/`@`).
[[nodiscard]] bool TryYieldActiveFiberForExport(uint32_t export_sub_id,
                                                std::vector<sim::DpiArgVal>& args,
                                                sim::DpiArgVal& out_ret, bool& out_failed);

/// Shares the parent thread's active DPI scope/export registry with a lockstep fiber thread.
[[nodiscard]] void* CaptureActiveDpiStatePtr() noexcept;
void BindFiberActiveDpiStatePtr(void* state_ptr) noexcept;

}  // namespace svpp::dpi::detail
