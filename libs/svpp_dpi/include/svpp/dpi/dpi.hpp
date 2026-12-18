// =============================================================================
// svpp/dpi/dpi.hpp — IEEE 1800-2023 §35 DPI-C Runtime & Dynamic Loader
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the IEEE 1800-2023 §35 Direct Programming Interface (DPI-C):
//   - Bit-exact planar marshaling (`Logic4ToSvLogicVec` / `SvLogicVecToLogic4`
//     using `aval = val ^ xz, bval = xz` per IEEE 1800 §35.5.5, plus 2-state
//     `Logic4ToSvBitVec` / `SvBitVecToLogic4`).
//   - Open-array marshaling (`svOpenArrayHandle`: `svLeft`, `svRight`, `svLow`,
//     `svHigh`, `svIncrement`, `svLength`, `svSize`, `svDimensions`,
//     `svGetArrayPtr`, `svGetArrElemPtr1`..`3`).
//   - Active DPI scope context (`svGetScope`, `svSetScope`, `svGetScopeFromName`,
//     `svGetNameFromScope`, `svPutUserData`, `svGetUserData`).
//   - Portable POSIX `dlopen`/`dlsym`/`dlclose` shared-library loader (macOS &
//     Linux) for compiled C/C++ DPI libraries (`-sv_lib <path>`).
//   - `DpiRuntime`: implements `svpp::sim::DpiDispatcher` so live SV `import "DPI-C"`
//     calls execute directly inside `svpp::sim::Kernel` and scope-aware
//     `export "DPI-C"` functions & tasks dispatch from C back into live SV.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/dpi/svdpi.h"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::dpi {

/// Converts `svpp::Logic4` to IEEE 1800 §35.5.5 `svLogicVecVal` words (`aval`/`bval`).
[[nodiscard]] std::vector<svLogicVecVal> Logic4ToSvLogicVec(const Logic4& v);

/// Converts IEEE 1800 §35.5.5 `svLogicVecVal` words back to `svpp::Logic4`.
[[nodiscard]] Logic4 SvLogicVecToLogic4(const svLogicVecVal* vec, uint32_t width,
                                        bool is_signed = false);

/// Converts `svpp::Logic4` to IEEE 1800 §35.5.5 2-state `svBitVecVal` words.
[[nodiscard]] std::vector<svBitVecVal> Logic4ToSvBitVec(const Logic4& v);

/// Converts IEEE 1800 §35.5.5 2-state `svBitVecVal` words back to `svpp::Logic4`.
[[nodiscard]] Logic4 SvBitVecToLogic4(const svBitVecVal* vec, uint32_t width,
                                      bool is_signed = false);

/// RAII handle marshaling `sim::DpiOpenArrayData` to a live IEEE 1800 §35.5.6.1
/// `svOpenArrayHandle`.
class ScopedOpenArrayHandle {
 public:
  explicit ScopedOpenArrayHandle(const sim::DpiOpenArrayData& data);
  ~ScopedOpenArrayHandle();
  ScopedOpenArrayHandle(const ScopedOpenArrayHandle&) = delete;
  ScopedOpenArrayHandle& operator=(const ScopedOpenArrayHandle&) = delete;

  [[nodiscard]] svOpenArrayHandle Handle() const noexcept;
  void CopyBackTo(sim::DpiOpenArrayData& dst) const;

 private:
  struct BoxDeleter {
    void operator()(void* p) const noexcept;
  };
  std::unique_ptr<void, BoxDeleter> box_;
};

/// RAII wrapper around a dynamically loaded C/C++ DPI-C shared library (`dlopen`).
class DpiLibrary {
 public:
  DpiLibrary() = default;
  ~DpiLibrary();

  DpiLibrary(const DpiLibrary&) = delete;
  DpiLibrary& operator=(const DpiLibrary&) = delete;
  DpiLibrary(DpiLibrary&& other) noexcept;
  DpiLibrary& operator=(DpiLibrary&& other) noexcept;

  [[nodiscard]] static Result<DpiLibrary> Open(const std::filesystem::path& path);

  /// Looks up a C symbol by name and casts it to function pointer `Fn`.
  template <typename Fn>
  [[nodiscard]] Result<Fn> Lookup(std::string_view symbol) const {
    SVPP_ASSIGN_OR_RETURN(void* raw, LookupRaw(symbol));
    return reinterpret_cast<Fn>(raw);
  }

  /// Raw symbol lookup (used by `DpiRuntime`).
  [[nodiscard]] Result<void*> LookupSymbol(std::string_view symbol) const {
    return LookupRaw(symbol);
  }

  [[nodiscard]] bool IsOpen() const noexcept { return handle_ != nullptr; }

 private:
  [[nodiscard]] Result<void*> LookupRaw(std::string_view symbol) const;

  void* handle_ = nullptr;
};

/// Registers named hierarchical scopes for `svGetScopeFromName` / `svSetScope` / `svGetScope`.
class DpiScopeTable {
 public:
  DpiScopeTable() = default;
  ~DpiScopeTable();

  svScope RegisterScope(std::string full_path);
  void Activate();
  void Deactivate();

 private:
  struct ScopeEntry {
    std::string name;
    std::unordered_map<void*, void*> user_data;
  };

  std::vector<std::unique_ptr<ScopeEntry>> scopes_;
};

/// C->SV `export "DPI-C"` scalar callback registry.
using ExportCallback = std::function<int64_t(int64_t)>;

/// Full multi-arg / 4-state / IEEE-754 / output-writeback C->SV export entry metadata.
struct ExportFullEntry {
  uint32_t subprogram_id = 0;
  const ir::SimSubprogram* sub = nullptr;
  std::function<Result<Logic4>(std::vector<Logic4>&)> invoke;
  std::function<Result<sim::DpiArgVal>(std::vector<sim::DpiArgVal>&)> invoke_dpi;
};

void RegisterExportCallback(std::string name, ExportCallback cb);
void RegisterScopedExport(svScope scope, std::string name, ExportFullEntry entry);
[[nodiscard]] Result<int64_t> InvokeExportCallback(std::string_view name, int64_t arg);
[[nodiscard]] Result<Logic4> InvokeExportFull(std::string_view name, std::vector<Logic4>& args);
void ClearExportCallbacks();

/// Live DPI-C runtime attaching one or more `-sv_lib` libraries to a `Kernel`.
class DpiRuntime final : public sim::DpiDispatcher {
 public:
  DpiRuntime() = default;
  ~DpiRuntime() override;

  DpiRuntime(const DpiRuntime&) = delete;
  DpiRuntime& operator=(const DpiRuntime&) = delete;

  /// Registers an in-process built-in DPI-C handler (e.g., `sclp_dpi_*` from `svpp_lp`)
  /// without requiring an external `-sv_lib` dynamic library.
  using BuiltinHandler = std::function<Result<sim::DpiArgVal>(std::string_view scope_path,
                                                              std::vector<sim::DpiArgVal>& args)>;
  void RegisterBuiltinHandler(std::string c_name, BuiltinHandler handler);

  /// Loads a compiled C/C++ shared library (`.dylib`/`.so`) for `import "DPI-C"` resolution.
  [[nodiscard]] Status LoadLibrary(const std::filesystem::path& path);

  /// Binds all design scopes, registers `export "DPI-C"` callbacks into `kernel`,
  /// and installs this runtime as `kernel.SetDpiDispatcher(this)`.
  void Attach(const ir::SimDesign& design, sim::Kernel& kernel);

  /// Detaches from the kernel and clears registered export callbacks.
  void Detach();

  [[nodiscard]] Result<sim::DpiArgVal> CallImport(const ir::SimSubprogram& sub,
                                                  std::string_view scope_path,
                                                  std::vector<sim::DpiArgVal>& args) override;
  [[nodiscard]] std::unique_ptr<sim::DpiTaskFiberSession> StartImportTaskFiber(
      const ir::SimSubprogram& sub, std::string_view scope_path, std::vector<sim::DpiArgVal>& args,
      sim::DpiFiberYield& first_yield) override;

  /// Returns a real callable C function pointer shim for an attached `export "DPI-C"` symbol
  /// (honoring `svSetScope`/`svGetScope` and full IEEE 1800 §35 C ABI types).
  [[nodiscard]] void* GetExportShim(std::string_view c_name) const noexcept;
  [[nodiscard]] Result<std::vector<uint8_t>> SerializeMetadata() const noexcept override;
  [[nodiscard]] Status RestoreMetadata(std::span<const uint8_t> data) noexcept override;

 private:
  [[nodiscard]] Result<void*> ResolveImportSymbol(std::string_view c_name) const;

  std::vector<DpiLibrary> libs_;
  std::vector<std::string> lib_paths_;
  std::unordered_map<std::string, BuiltinHandler> builtins_;
  DpiScopeTable scopes_;
  sim::Kernel* kernel_ = nullptr;
  std::unordered_map<std::string, svScope> scope_handles_;
};

/// Ensures all `extern "C"` IEEE 1800 §35 `svdpi.h` symbols are retained in linked binaries.
void RetainDpiAbiSymbols() noexcept;

}  // namespace svpp::dpi
