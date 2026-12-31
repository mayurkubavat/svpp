/// @file cli_build_stages.hpp
/// @brief Multi-stage build helpers: binary IR snapshot sidecars, executable simulation
///        launchers (`-o`), library setup file parsing, C/C++ DPI compilation, `-cm_hier`
///        coverage filtering, HTML coverage reports, KDB build output, and native AOT export
///        (`apps/svpp`).

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/sim/ucis_db.hpp"

namespace svpp::cli {

/// Parsed logical-library mapping setup file (`WORK > <lib>`, `<lib> : <dir>`, `TIMEBASE`).
struct LibrarySetupConfig {
  std::optional<std::filesystem::path> source_path;
  std::optional<std::string> work_library;
  std::unordered_map<std::string, std::filesystem::path> library_paths;
  std::optional<int32_t> timebase_exp;
  std::optional<int32_t> time_resolution_exp;
};

/// Returns true iff `design` can be round-tripped losslessly through `SaveSimDesignCache`.
[[nodiscard]] bool CanUseBinaryIrCache(const svpp::ir::SimDesign& design) noexcept;

/// Returns the binary IR cache sidecar path `<snap>.ircache` for `snap_path`.
[[nodiscard]] std::filesystem::path BinaryIrCachePathForSnapshot(
    const std::filesystem::path& snap_path);

/// Writes `.svppsnap` and, when eligible, its SHA-256-verified binary IR sidecar `.ircache`.
[[nodiscard]] svpp::Status SaveSnapshotWithBinaryCache(
    const svpp::frontend::ElaboratedSnapshot& snap, const std::filesystem::path& snap_path,
    bool* wrote_binary_cache_out = nullptr);

/// Loads `.svppsnap` using the binary `.ircache` sidecar when valid (zero re-parse/re-elab),
/// falling back seamlessly to `LoadElaboratedSnapshot()` otherwise unless `require_binary_cache`
/// is set.
[[nodiscard]] svpp::Result<svpp::frontend::ElaboratedSnapshot> LoadSnapshotFast(
    const std::filesystem::path& snap_path, bool* used_binary_cache_out = nullptr,
    std::string* miss_reason_out = nullptr, bool require_binary_cache = false);

/// Captures build-time UPF/SDF/DPI/X-prop/coverage defaults into `SnapshotRuntimeDefaults`.
void PopulateSnapshotRuntimeDefaults(const ParsedInputs& in, const CovUvmCliOptions& cov_uvm_opts,
                                     svpp::frontend::SnapshotRuntimeDefaults& out);

/// Applies persisted snapshot build-time defaults into `ParsedInputs` / `CovUvmCliOptions`
/// without overriding explicit runtime CLI flags.
void MergeSnapshotRuntimeDefaults(const svpp::frontend::SnapshotRuntimeDefaults& rd,
                                  ParsedInputs& in, CovUvmCliOptions& cov_uvm_opts);

/// Builds an `ElaboratedSnapshot` from a direct 2-step compile (`sv++ -o <simv>`).
[[nodiscard]] svpp::Result<svpp::frontend::ElaboratedSnapshot> BuildSnapshotFromDirectCompile(
    const ParsedInputs& in, const CovUvmCliOptions& cov_uvm_opts,
    const svpp::ir::SimDesign& design);

/// Emits a runnable simulation launcher script at `launcher_path` bound to `snapshot_path`.
[[nodiscard]] svpp::Status EmitExecutableSimLauncher(const std::filesystem::path& launcher_path,
                                                     std::string_view svpp_argv0,
                                                     const std::filesystem::path& snapshot_path);

/// Parses a library setup file mapping logical libraries to physical directories.
[[nodiscard]] svpp::Result<LibrarySetupConfig> LoadLibrarySetupFile(
    const std::filesystem::path& path);

/// Discovers and loads a library setup file from explicit `--setup`, environment variables
/// (`SVPP_SIM_SETUP` / `SYNOPSYS_SIM_SETUP`), or `<cwd>/synopsys_sim.setup`.
[[nodiscard]] svpp::Result<std::optional<LibrarySetupConfig>> DiscoverLibrarySetup(
    const std::optional<std::filesystem::path>& cli_cwd,
    const std::optional<std::filesystem::path>& explicit_setup_path);

/// Compiles user C/C++ DPI source files into a loadable shared library under `build_dir`.
[[nodiscard]] svpp::Result<std::filesystem::path> CompileUserDpiSources(
    const std::vector<std::filesystem::path>& c_sources, const std::vector<std::string>& c_flags,
    const std::vector<std::string>& ld_flags, const std::filesystem::path& build_dir,
    std::string_view svpp_argv0);

/// Parses a hierarchy coverage filter file (`-cm_hier`) into `svpp::sim::ExclusionSet` rules.
[[nodiscard]] svpp::Result<svpp::sim::ExclusionSet> ParseCmHierFile(
    const std::filesystem::path& path, const svpp::ir::SimDesign& design);

/// Formats a standalone HTML coverage report from a `UnifiedCoverageDb`.
[[nodiscard]] std::string FormatCoverageReportHtml(const svpp::sim::UnifiedCoverageDb& db);

/// Emits a `.svkdb` knowledge database file for the current compiled inputs.
[[nodiscard]] svpp::Status EmitKdbSnapshotFile(const ParsedInputs& in,
                                               const std::filesystem::path& kdb_out);

/// Emits and compiles a standalone native AOT model shared library under `out_dir`.
[[nodiscard]] svpp::Result<std::filesystem::path> EmitNativeCompiledModel(
    const svpp::ir::SimDesign& design, const std::filesystem::path& out_dir);

/// Emits a portable C DPI-C export stub source file when `--dpi-export-stub-out` is set.
[[nodiscard]] svpp::Status EmitDpiExportStubIfRequested(const ParsedInputs& in,
                                                        const svpp::ir::SimDesign& design);

}  // namespace svpp::cli
