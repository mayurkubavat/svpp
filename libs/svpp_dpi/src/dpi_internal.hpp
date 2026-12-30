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
