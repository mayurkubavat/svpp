// =============================================================================
// svpp/vpi/vpi.hpp — IEEE 1800-2023 §36-§38 VPI Runtime & `cocotb 2.1.0` Bridge
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the IEEE 1800-2023 VPI C ABI over `svpp::ir::SimDesign` and
// `svpp::sim::Kernel`:
//   - Dense handle table mapping opaque `vpiHandle`s to scopes, signals,
//     arrays, constant ranges, iterators, and registered callbacks
//     (`cbStartOfSimulation`, `cbEndOfSimulation`, `cbValueChange`,
//     `cbAfterDelay`, `cbReadWriteSynch`, `cbReadOnlySynch`, `cbNextSimTime`).
//   - Dynamic VPI plugin loader (`dlopen` + `vlog_startup_routines`).
//   - Portable `cocotb 2.1.0` environment discovery (`DiscoverCocotbEnv`) and
//     end-to-end `LoadCocotb` runner so real Python `@cocotb.test()` suites
//     execute directly in-process via `libcocotbvpi_icarus.so` + `libgpi.so`.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi_user.h"

namespace svpp::vpi {

/// Discovered `cocotb` Python/VPI installation paths.
struct CocotbEnv {
  std::filesystem::path python_bin;
  std::filesystem::path vpi_lib;
  std::filesystem::path libpython;
  std::string pygpi_entry;
  std::filesystem::path libs_dir;
  std::string cocotb_version;
  bool is_cocotb_1x = false;
};

/// Discovers `cocotb` (2.x via `cocotb_tools.config` with 1.9.x `cocotb.config` fallback).
[[nodiscard]] Result<CocotbEnv> DiscoverCocotbEnv(
    std::optional<std::filesystem::path> python_override = std::nullopt);

/// Live VPI session binding `SimDesign` + `Kernel` to the `extern "C" vpi_*` ABI.
class VpiSession {
 public:
  VpiSession(const ir::SimDesign& design, sim::Kernel& kernel);
  ~VpiSession();

  VpiSession(const VpiSession&) = delete;
  VpiSession& operator=(const VpiSession&) = delete;

  /// Sets the simulator command-line arguments (`argc`/`argv`) exposed via `vpi_get_vlog_info`
  /// (used by `cocotb.plusargs` and `pyuvm` `+UVM_TESTNAME` / `+UVM_VERBOSITY`).
  void SetVlogArgs(std::vector<std::string> args);

  /// Sets the simulator version string returned by `vpi_get_vlog_info`.
  void SetProductVersion(std::string version);

  /// Loads a compiled VPI plugin (`.so` / `.dylib`, optional `:entry_symbol` suffix) and
  /// executes its startup routine(s).
  /// Pass `global_symbols = true` when loading `libcocotbvpi_*` so Python extensions resolve
  /// `libpython` symbols cleanly.
  [[nodiscard]] Status LoadPlugin(const std::filesystem::path& plugin_path,
                                  bool global_symbols = false);

  /// Configures environment variables (`COCOTB_TEST_MODULES`, `MODULE`, `PYTHONPATH`,
  /// `LIBPYTHON_LOC`, `PYGPI_PYTHON_BIN`, `PYGPI_ENTRY_POINT`, `GPI_USERS`) and loads
  /// `libcocotbvpi` for a real Python `@cocotb.test()` / `pyuvm` run.
  [[nodiscard]] Status LoadCocotb(
      const CocotbEnv& env, std::string_view test_module,
      const std::optional<std::filesystem::path>& pythonpath = std::nullopt);

  /// Runs the simulation while firing `cbStartOfSimulation`, `cbValueChange`, `cbAfterDelay`,
  /// `cbReadWriteSynch`, `cbReadOnlySynch`, and `cbEndOfSimulation` in IEEE 1800-2023 order.
  [[nodiscard]] Result<sim::RunResult> Run();

  [[nodiscard]] const std::string& VpiLog() const noexcept;
  [[nodiscard]] size_t ActiveTransientHandleCount() const noexcept;
  [[nodiscard]] size_t ActiveCallbackCount() const noexcept;

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

/// Ensures all `extern "C"` IEEE 1800 Annex K `vpi_*` symbols are retained in linked binaries.
void RetainVpiAbiSymbols() noexcept;

}  // namespace svpp::vpi
