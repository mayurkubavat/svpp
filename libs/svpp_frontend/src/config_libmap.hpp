/**
 * @file config_libmap.hpp
 * @brief IEEE 1800-2023 Clause 33 `lib.map`, multi-library config binding, and `-v`/`-y`/`+libext+`
 * search declarations.
 */
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "timescale_unit.hpp"

namespace svpp::frontend::detail {

inline constexpr std::string_view kLibManglePrefix = "__svpp_lib__";

/// Builds the internal canonical module name for `(lib, cell)`.
[[nodiscard]] std::string MakeLibMangledName(std::string_view lib, std::string_view cell);

/// Splits `__svpp_lib__<lib>__<cell>` into `{lib, cell}` or returns `std::nullopt`.
[[nodiscard]] std::optional<std::pair<std::string_view, std::string_view>> SplitLibMangledName(
    std::string_view raw) noexcept;

/// Returns the logical cell name (stripping `__svpp_lib__<lib>__` when present).
[[nodiscard]] std::string_view StripLibMangle(std::string_view raw) noexcept;

/// One parsed `library <name> <files...> [-incdir <dirs...>];` entry from `lib.map`.
struct LibMapEntry {
  std::string name;
  std::vector<std::filesystem::path> files;
  std::vector<std::filesystem::path> incdirs;
};

/// Parsed multi-library registry and active IEEE Clause 33 configuration state.
struct ConfigLibState {
  /// Default logical library name for primary compilation-unit modules (`-work`).
  std::string default_work_lib = "work";
  /// Library declaration order (includes `default_work_lib` for primary files).
  std::vector<std::string> lib_order;
  /// `library_name -> (logical_cell_name -> canonical_module_name_in_cu)`.
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> lib_cells;
  /// `logical_cell_name -> list of canonical module names across all libraries`.
  std::unordered_map<std::string, std::vector<std::string>> logical_to_canonical;
  /// Primary-file module names (`"work"` library).
  std::unordered_set<std::string> primary_modules;
  /// Modules declared inside `` `celldefine `` ... `` `endcelldefine `` in primary files.
  std::unordered_set<std::string> celldefine_modules;
  /// Active Clause 33 config snapshot (before rule synthesis), if any.
  std::optional<lang::ConfigDecl> original_active_config;
  /// Index of the active config inside `cu.configs`, if any.
  std::optional<size_t> active_config_idx;
  /// Default library search order (config `default liblist` -> `-L` -> `work` + `lib.map` order).
  std::vector<std::string> default_liblist;
  /// Synthesized exact `instance <path> use <canonical_cell>` bindings discovered across passes.
  std::unordered_map<std::string, std::string> resolved_inst_bindings;
  /// Logical-module `bind` directives stashed before Pass 1 when multiple library views exist.
  std::vector<lang::BindDecl> stashed_multilib_binds;

  [[nodiscard]] bool HasMultiLibrary() const noexcept { return lib_cells.size() > 1u; }

  /// Looks up `cell` in `lib`, returning its canonical module name in `cu.modules`.
  [[nodiscard]] std::optional<std::string> FindCellInLib(std::string_view lib,
                                                         std::string_view cell) const;

  /// Searches `liblist` (then `default_liblist`) in order for `cell`.
  [[nodiscard]] std::optional<std::string> ResolveCellInLiblist(
      std::string_view cell, const std::vector<std::string>& liblist) const;
};

/// Parses a Clause 33 `lib.map` file (supporting `library`, `-incdir`, `include`, globs).
/// When @p visited_map_files_out is non-null, appends each canonical visited `.map` file path
/// (deduplicated in encounter order) including nested `include` files.
[[nodiscard]] Result<std::vector<LibMapEntry>> ParseLibMapFile(
    const std::filesystem::path& path, uint32_t depth = 0,
    std::vector<std::string>* visited_map_files_out = nullptr);

/// Loads `lib.map` libraries, resolves `-v`/`-y`/`+libext+` on-demand cells, tracks
/// `` `celldefine `` cells, and prepares Clause 33 `config` rules on `cu` before elaboration.
[[nodiscard]] Status PrepareConfigAndLibraries(
    CompileResult& result, const std::vector<uint32_t>& primary_fids,
    PreparedCompilationUnits& prepared, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, const lang::FeatureFlags& parse_features,
    ConfigLibState& state, std::vector<ProtectedEnvelopeMeta>* ip_envelopes = nullptr,
    std::vector<std::pair<std::string, std::string>>* redacted_buffers = nullptr,
    InlineWaiverScannerState* inline_scanner = nullptr);

/// Runs IEEE §33.4.1 hierarchical config resolution (`instance`/`cell` `liblist`/`use`,
/// including generate-scope prefixes) against `elab`. Returns `true` if `cu` was updated
/// and requires re-elaboration to reach fixed point.
[[nodiscard]] bool RefineConfigBindingsFromElab(const lang::ElaboratedDesign& elab,
                                                lang::CompilationUnit& cu, ConfigLibState& state);

/// Expands logical-name `bind <mod> ...` directives to materialized library-mangled views
/// present in `elab`. Returns `true` if any bind was added to `cu` (requiring re-elaboration).
[[nodiscard]] bool ExpandMultiLibraryBinds(const lang::ElaboratedDesign& elab,
                                           lang::CompilationUnit& cu, ConfigLibState& state);

}  // namespace svpp::frontend::detail
