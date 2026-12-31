// =============================================================================
// svpp/vpi/vpi.hpp — IEEE 1800-2023 §36-§39 VPI Runtime & `cocotb` Bridge
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the IEEE 1800-2023 VPI C ABI over `svpp::ir::SimDesign` and
// `svpp::sim::Kernel`:
//   - Dense handle table mapping opaque `vpiHandle`s to scopes, signals,
//     arrays, constant ranges, assertions (§39), iterators, and registered
//     callbacks (`cbStartOfSimulation`, `cbEndOfSimulation`, `cbValueChange`,
//     `cbAfterDelay`, `cbReadWriteSynch`, `cbReadOnlySynch`, `cbNextSimTime`,
//     and §39 `cbAssertion*` assertion lifecycle/attempt callbacks).
//   - Dynamic VPI plugin loader (`dlopen` + `vlog_startup_routines`).
//   - Portable `cocotb` environment discovery (`DiscoverCocotbEnv`) and
//     end-to-end `LoadCocotb` runner so real Python `@cocotb.test()` suites
//     execute directly in-process via `libcocotbvpi` + `libgpi`.
// =============================================================================

/// @file vpi.hpp
/// @brief Public C++23 IEEE 1800-2023 §36-§39 VPI session manager, assertion
///        callback runtime, plugin loader, and Python `cocotb` bridge API.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi_user.h"

/// @brief IEEE 1800-2023 §36-§39 VPI runtime and `cocotb` bridge namespace.
namespace svpp::vpi {

/// @brief Discovered `cocotb` Python/VPI installation paths.
struct CocotbEnv {
  std::filesystem::path python_bin;  ///< Path to the discovered Python 3 executable.
  std::filesystem::path vpi_lib;     ///< Path to the `libcocotbvpi` shared library.
  std::filesystem::path libpython;   ///< Path to the matching `libpython` shared library.
  std::string pygpi_entry;           ///< `cocotb` 2.x PyGPI entry-point specification string.
  std::filesystem::path libs_dir;    ///< Directory containing `cocotb` native libraries.
  std::string cocotb_version;        ///< Reported `cocotb.__version__` string.
  bool is_cocotb_1x = false;         ///< `true` when running legacy `cocotb` 1.9.x layout.
};

/// @brief Discovers a host `cocotb` installation (2.x via `cocotb_tools.config` with
///        1.9.x `cocotb.config` fallback).
/// @param python_override Optional explicit path to a Python 3 interpreter to probe.
/// @return Populated `CocotbEnv` on success, or `ErrorCode::kIo` if not found.
[[nodiscard]] Result<CocotbEnv> DiscoverCocotbEnv(
    std::optional<std::filesystem::path> python_override = std::nullopt);

/// @brief Live VPI session binding `SimDesign` + `Kernel` to the `extern "C" vpi_*` ABI.
class VpiSession {
 public:
  /// @brief Constructs and activates a VPI session bound to @p design and @p kernel.
  /// @param design Elaborated simulation design metadata.
  /// @param kernel Live simulation kernel whose hooks and state are exposed via VPI.
  VpiSession(const ir::SimDesign& design, sim::Kernel& kernel);

  /// @brief Restores any prior `PhaseHook`, detaches VPI hooks, and unloads plugins if safe.
  ~VpiSession();

  VpiSession(const VpiSession&) = delete;
  VpiSession& operator=(const VpiSession&) = delete;

  /// @brief Sets the simulator command-line arguments (`argc`/`argv`) exposed via
  /// `vpi_get_vlog_info`
  ///        (used by `cocotb.plusargs` and `pyuvm` `+UVM_TESTNAME` / `+UVM_VERBOSITY`).
  /// @param args Command-line argument vector to expose.
  void SetVlogArgs(std::vector<std::string> args);

  /// @brief Sets the simulator version string returned by `vpi_get_vlog_info`.
  /// @param version Product version string (defaults to `"1.15.0"`).
  void SetProductVersion(std::string version);

  /// @brief Appends a search directory consulted when loading relative VPI plugins.
  /// @param root Directory path to append to the plugin search list.
  void AddSearchRoot(std::filesystem::path root);

  /// @brief Loads a compiled VPI plugin (`.so` / `.dylib` / `.dll`, extension optional per IEEE
  ///        §35.5, optional `:entry_symbol` suffix) and executes its startup routine(s).
  ///
  /// Pass `global_symbols = true` when loading `libcocotbvpi_*` so Python extensions resolve
  /// `libpython` symbols cleanly.
  /// @param plugin_path Path to the shared library (optionally suffixed with `:entry_symbol`).
  /// @param global_symbols Load with `RTLD_GLOBAL` instead of `RTLD_LOCAL`.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo`/`ErrorCode::kRuntime` on failure.
  [[nodiscard]] Status LoadPlugin(const std::filesystem::path& plugin_path,
                                  bool global_symbols = false);

  /// @brief Loads a compiled VPI plugin using explicit @p search_roots in addition to configured
  ///        search directories.
  /// @param plugin_path Path to the shared library (optionally suffixed with `:entry_symbol`).
  /// @param global_symbols Load with `RTLD_GLOBAL` instead of `RTLD_LOCAL`.
  /// @param search_roots Ordered search directories probed for relative plugin paths.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo`/`ErrorCode::kRuntime` on failure.
  [[nodiscard]] Status LoadPlugin(const std::filesystem::path& plugin_path, bool global_symbols,
                                  std::span<const std::filesystem::path> search_roots);

  /// @brief Configures environment variables (`COCOTB_TEST_MODULES`, `MODULE`, `PYTHONPATH`,
  ///        `LIBPYTHON_LOC`, `PYGPI_PYTHON_BIN`, `PYGPI_ENTRY_POINT`, `GPI_USERS`) and loads
  ///        `libcocotbvpi` for a real Python `@cocotb.test()` / `pyuvm` run.
  /// @param env Discovered `cocotb` environment paths.
  /// @param test_module Python test module name(s) to execute.
  /// @param pythonpath Optional directory prepended to `PYTHONPATH`.
  /// @return `OkStatus()` on success, or an error if loading fails.
  [[nodiscard]] Status LoadCocotb(
      const CocotbEnv& env, std::string_view test_module,
      const std::optional<std::filesystem::path>& pythonpath = std::nullopt);

  /// @brief Runs the simulation while firing `cbStartOfSimulation`, `cbValueChange`,
  /// `cbAfterDelay`,
  ///        `cbReadWriteSynch`, `cbReadOnlySynch`, and `cbEndOfSimulation` in IEEE 1800-2023 order.
  /// @return Kernel `RunResult` on success, or a runtime error.
  [[nodiscard]] Result<sim::RunResult> Run();

  /// @brief Returns all text captured through `vpi_printf()` during this session.
  /// @return Accumulated VPI log string.
  [[nodiscard]] const std::string& VpiLog() const noexcept;

  /// @brief Returns the number of currently live transient VPI handles.
  /// @return Active transient handle count.
  [[nodiscard]] size_t ActiveTransientHandleCount() const noexcept;

  /// @brief Returns the number of currently registered and active VPI callbacks.
  /// @return Active callback count.
  [[nodiscard]] size_t ActiveCallbackCount() const noexcept;

  /// @brief Opaque internal implementation state (PIMPL) shared across VPI translation units.
  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

/// @brief Ensures all `extern "C"` IEEE 1800 Annex K `vpi_*` symbols are retained in linked
///        binaries.
void RetainVpiAbiSymbols() noexcept;

}  // namespace svpp::vpi
