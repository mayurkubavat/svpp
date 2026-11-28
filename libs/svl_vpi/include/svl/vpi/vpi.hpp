// =============================================================================
// svl/vpi/vpi.hpp — IEEE 1800-2023 §36-§38 VPI Runtime & `cocotb 2.1.0` Bridge
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the IEEE 1800-2023 VPI C ABI over `svl::ir::SimDesign` and
// `svl::sim::Kernel`:
//   - Dense handle table mapping opaque `vpiHandle`s to scopes, signals,
//     iterators, and registered callbacks (`cbStartOfSimulation`,
//     `cbValueChange`, `cbEndOfSimulation`, `cbAfterDelay`).
//   - Dynamic VPI plugin loader (`dlopen` + `vlog_startup_routines`).
//   - Portable `cocotb 2.1.0` environment discovery (`DiscoverCocotbEnv`) for
//     running Python `@cocotb.test()` suites on macOS & Linux.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "svl/base/error.hpp"
#include "svl/ir/design.hpp"
#include "svl/sim/kernel.hpp"
#include "svl/vpi/vpi_user.h"

namespace svl::vpi {

/// Discovered `cocotb` Python/VPI installation paths.
struct CocotbEnv {
  std::filesystem::path python_bin;
  std::filesystem::path vpi_lib;
  std::filesystem::path libpython;
  std::string pygpi_entry;
  std::filesystem::path libs_dir;
};

/// Discovers `cocotb 2.1.0` paths via Python `cocotb_tools.config` + `find_libpython`.
[[nodiscard]] Result<CocotbEnv> DiscoverCocotbEnv(
    std::optional<std::filesystem::path> python_override = std::nullopt);

/// Live VPI session binding `SimDesign` + `Kernel` to the `extern "C" vpi_*` ABI.
class VpiSession {
 public:
  VpiSession(const ir::SimDesign& design, sim::Kernel& kernel);
  ~VpiSession();

  VpiSession(const VpiSession&) = delete;
  VpiSession& operator=(const VpiSession&) = delete;

  /// Loads a compiled VPI plugin (`.so` / `.dylib`) and executes its `vlog_startup_routines`.
  [[nodiscard]] Status LoadPlugin(const std::filesystem::path& plugin_path);

  /// Runs the simulation while firing `cbStartOfSimulation`, `cbValueChange`, and
  /// `cbEndOfSimulation` callbacks in IEEE 1800-2023 order.
  [[nodiscard]] Result<sim::RunResult> Run();

  [[nodiscard]] const std::string& VpiLog() const noexcept;

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace svl::vpi
