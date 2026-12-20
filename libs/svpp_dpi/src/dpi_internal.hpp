#pragma once

#include <array>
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
  std::vector<float> buf_shortreal;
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

/// Anchors export-shim `extern "C"` symbols so dead-stripping never drops them.
void RetainFiberAbiSymbols() noexcept;

/// Looks up the active scoped export entry for `name` under `svGetScope()`.
[[nodiscard]] const ExportFullEntry* FindScopedExportForAbi(std::string_view name);

/// Allocates/returns a real C function pointer shim slot for `c_name`.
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
