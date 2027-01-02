// =============================================================================
// svpp/frontend/lower.hpp — Lowering `sv::sema::ElaboratedDesign` -> `svpp::ir::SimDesign`
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_frontend` bridges the `svlang/c++` compiler frontend
// (`sv::syntax` / `sv::sema`) and the format-neutral simulation IR
// (`libs/svpp_ir`). It is the ONLY library that imports both `sv::syntax`/`sv::sema`
// and `svpp/ir/*`.
//
// Key lowering transformations:
//   1. Flattens elaborated module/interface instances into dense `ScopeId`,
//      `SignalId`, `ArrayId`, and `NetId` tables.
//   2. Resolves bidirectional `inout` port bindings (full, slice, concat, and
//      multi-level `.*` hierarchies) directly to shared multi-driver `SimNet`s
//      with IEEE 1800 §23.3.3.2 `tri0`/`tri1` pull propagation.
//   3. Lowers packed struct field reads, writes, bit/part-selects, and `'{...}`
//      assignment patterns into exact LSB-zero bit slices and concatenations.
//   4. Lowers package & instance `function`/`task` bodies (including `static`
//      locals backed by persistent `SignalId`s and `output`/`inout`/`ref` args).
//   5. Extracts complete read-signal sensitivity sets (including module signals
//      captured by functions invoked from continuous `assign`s).
// =============================================================================

/// @file lower.hpp
/// @brief Public compilation and lowering API transforming `sv::syntax`/`sv::sema`
///        sources and elaborated designs into `svpp::ir::SimDesign`.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "sv/sema/elab.hpp"
#include "sv/syntax/edition.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/frontend/ip_protect.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::lang {
using namespace sv::syntax;  // NOLINT(google-build-using-namespace)
using namespace sv::sema;    // NOLINT(google-build-using-namespace)
using sv::syntax::NetKind;
}  // namespace svpp::lang

namespace svpp::frontend {

/// @brief IEEE 1800-2023 §3.12.1 compilation-unit partitioning mode (`-mfcu` vs `-sfcu`).
enum class CompilationUnitMode : uint8_t {
  kMfcu = 0,  ///< Multi-file single shared compilation unit (`$unit` & macros shared across files).
  kSfcu = 1,  ///< Single-file isolated compilation unit per file (shared `package`/`module`s only).
};

/// @brief Permission bitmask for cross-snapshot hierarchical references (HREF).
enum class HrefPermission : uint8_t {
  kRead = 1u << 0u,   ///< Read-only hierarchical probe.
  kDrive = 1u << 1u,  ///< Procedural/XMR write or continuous drive.
  kForce = 1u << 2u,  ///< `force` / `release` target.
  kScope = 1u << 3u,  ///< Scope / `bind` / `virtual interface` target.
};

/// @brief Single rule in a cross-snapshot HREF boundary manifest.
struct HrefRule {
  std::string path_pattern;  ///< DUT-relative hierarchical path or trailing `.*` wildcard.
  uint8_t permissions =
      static_cast<uint8_t>(HrefPermission::kRead);  ///< Bitmask of `HrefPermission` flags.
};

/// @brief Cross-snapshot hierarchical reference permission manifest (MSIE-Lite).
struct HrefManifest {
  std::vector<HrefRule> rules;  ///< Declared boundary access rules.

  /// @brief Returns true when no HREF rules are declared.
  /// @return True iff @ref rules is empty.
  [[nodiscard]] bool Empty() const noexcept { return rules.empty(); }

  /// @brief Tests whether DUT-relative signal path @p rel_path matches any rule carrying all bits
  ///        in @p required_perm.
  /// @param rel_path DUT-relative dot-delimited signal path (root scope prefix stripped).
  /// @param required_perm Required `HrefPermission` bitmask (`0` matches any permission).
  /// @return True iff a matching rule grants every bit in @p required_perm.
  [[nodiscard]] bool MatchesPath(std::string_view rel_path,
                                 uint8_t required_perm = 0u) const noexcept;

  /// @brief Tests whether DUT-relative scope path @p rel_scope is exposed by any HREF rule.
  /// @param rel_scope DUT-relative dot-delimited scope path (empty for root scope).
  /// @return True iff @p rel_scope matches a rule directly or via wildcard.
  [[nodiscard]] bool MatchesScope(std::string_view rel_scope) const noexcept;
};

/// @brief End-to-end compile options (preprocessor, parser feature flags, elaboration,
/// diagnostics).
struct CompileOptions {
  std::vector<std::filesystem::path> include_dirs;       ///< `+incdir+` / `-I` search paths.
  std::unordered_map<std::string, std::string> defines;  ///< `+define+` / `-D` macros.
  std::optional<std::string> top_module;                 ///< Explicit single top module name.
  std::vector<std::string> top_modules;                  ///< Explicit multi-top module names.
  std::optional<std::string> config_name;                ///< Explicit IEEE §33 `config`.
  std::vector<std::filesystem::path> libmap_files;       ///< `-libmap` library map files.
  std::vector<std::string> lib_search_order;             ///< `-L` logical library order.
  std::string default_work_lib = "work";  ///< Default logical library name for primary units.
  std::vector<std::filesystem::path> lib_files;                     ///< `-v` library files.
  std::vector<std::filesystem::path> lib_dirs;                      ///< `-y` library directories.
  std::vector<std::string> lib_exts;                                ///< `+libext+` file extensions.
  std::unordered_map<std::string, std::string> param_overrides;     ///< `-G` parameter overrides.
  lang::FeatureFlags features{};                                    ///< Language feature toggles.
  lang::LrmEdition lrm_edition = lang::LrmEdition::kSv2023;         ///< IEEE 1800 target edition.
  lang::EditionPolicy edition_policy = lang::EditionPolicy::All();  ///< Edition enforcement policy.
  DiagnosticFilter diag_filter{};         ///< Warning/error severity filter.
  std::optional<uint32_t> max_errors;     ///< Error limit (`std::nullopt` = 100, `0` = unlimited).
  std::vector<std::string> waiver_files;  ///< Layer 2 TOML waiver files (`--waivers`).
  bool enable_inline_waivers = true;      ///< Enable Layer 3 inline comment pragma waivers.
  /// Default timescale applied only to scopes lacking explicit `` `timescale `` or `timeunit`.
  std::optional<ir::TimescaleInfo> timescale_override;
  /// Unconditional timescale override applied uniformly to all scopes (`-override_timescale`).
  std::optional<ir::TimescaleInfo> override_timescale;
  CompilationUnitMode cu_mode = CompilationUnitMode::kMfcu;  ///< `-mfcu` vs `-sfcu` mode.
  /// Maximum preprocessor macro expansion nesting depth (0 inherits SDK default).
  uint32_t max_macro_depth = lang::PreprocessOptions{}.max_macro_depth;
  /// Maximum preprocessor macro expansion count guard.
  uint64_t max_macro_expansions = lang::PreprocessOptions{}.max_macro_expansions;
  /// Maximum preprocessed source buffer size in bytes.
  size_t max_expanded_bytes = lang::PreprocessOptions{}.max_expanded_bytes;
  bool vcs_compat_ops = false;    ///< Enable compatibility relaxation for legacy syntax idioms.
  bool allow_no_modules = false;  ///< Permit compilation of package-only inputs without top module.
  /// Preserve all module input/output port signals as distinct `SimSignal`s (disables port
  /// feedthrough collapsing, e.g. for UPF power-domain boundary preservation).
  bool preserve_port_signals = false;
  /// Optional cross-snapshot HREF boundary manifest preserving only listed internal signals/scopes
  /// from port collapsing while keeping all other internal DUT ports collapsed.
  std::optional<HrefManifest> href_manifest;
  /// Module definition names whose `input`/`output` boundary ports must be preserved as real
  /// continuous-assign drivers (disabling port feedthrough collapsing while keeping `inout` and
  /// `ref` aliasing intact, e.g. for MSIE-Lite blackbox stubs).
  std::unordered_set<std::string> stub_port_preserve_modules;
  IpKeyResolver ip_key_resolver;  ///< Optional IEEE 1735-2014 key-store callback.
  /// Optional persistent `sv::sema` partitioned elaboration cache reused across builds.
  lang::PartitionedElabCache* partition_cache = nullptr;
  /// Optional persistent CAS directory for binary preprocessed units & `uvm_pkg`.
  std::optional<std::filesystem::path> unit_cache_dir;
  /// Emit `ProcessTemplate` entries even for single-instance scopes so standalone cached
  /// module partitions mounted across multiple instances share one template set.
  bool force_single_instance_templates = false;
};

/// @brief Multi-diagnostic compilation output retaining `SourceManager` for snippet/caret
/// rendering.
struct CompileResult {
  std::optional<ir::SimDesign> design;           ///< Lowered design when compilation succeeded.
  DiagnosticBag diagnostics;                     ///< Collected compiler/elaboration diagnostics.
  std::shared_ptr<lang::SourceManager> sources;  ///< Source buffers for diagnostic rendering.
  size_t sema_partition_cache_hits = 0;          ///< `PartitionedElabCache` hits during elab.
  size_t sema_partition_cache_misses = 0;        ///< `PartitionedElabCache` misses during elab.
  std::vector<std::string> resolved_dep_files;   ///< Canonical paths visited by preprocessor.
  size_t unit_cas_hits = 0;                      ///< Binary unit CAS hits during preprocess.
  size_t unit_cas_misses = 0;                    ///< Binary unit CAS misses during preprocess.

  /// @brief Returns true when a lowered design was produced without any error diagnostics.
  /// @return True iff `design.has_value() && !diagnostics.HasErrors()`.
  [[nodiscard]] bool Ok() const noexcept { return design.has_value() && !diagnostics.HasErrors(); }

  /// @brief Computes the canonical CLI exit code corresponding to this compilation result.
  /// @return `ExitCode::kOk` when `Ok()`, otherwise `diagnostics.DetermineExitCode()`.
  [[nodiscard]] ExitCode CliExitCode() const noexcept {
    return Ok() ? ExitCode::kOk : diagnostics.DetermineExitCode();
  }
};

/// @brief Lowers an already-elaborated `ElaboratedDesign` into an immutable `SimDesign`.
/// @param sources Source manager owning all parsed files and macro buffers.
/// @param elaborated Elaborated semantic design graph from `sv::sema`.
/// @param diags Optional diagnostic bag receiving warnings and lowering errors.
/// @return Immutable `SimDesign`, or an error on unsupported/invalid constructs.
[[nodiscard]] Result<ir::SimDesign> LowerToIr(const lang::SourceManager& sources,
                                              const lang::ElaboratedDesign& elaborated,
                                              DiagnosticBag* diags = nullptr);

/// @brief Result of running preprocessing alone (retains sources for diagnostic rendering).
struct PreprocessResult {
  DiagnosticBag diagnostics;                     ///< Diagnostics emitted during preprocessing.
  std::shared_ptr<lang::SourceManager> sources;  ///< Preprocessed source buffers.
};

/// @brief Preprocesses one or more SystemVerilog source files and collects diagnostics.
/// @param files Input SystemVerilog file paths in compilation order.
/// @param options Preprocessor and compilation-unit options.
/// @return `PreprocessResult` containing diagnostics and loaded sources.
[[nodiscard]] PreprocessResult PreprocessFilesWithDiagnostics(
    const std::vector<std::filesystem::path>& files, const CompileOptions& options = {});

/// @brief Compiles one or more SystemVerilog source files on disk collecting multi-error
///        diagnostics.
/// @param files Input SystemVerilog file paths in compilation order.
/// @param options Preprocessor, parser, elaboration, and lowering options.
/// @return `CompileResult` containing optional `SimDesign`, diagnostics, and sources.
[[nodiscard]] CompileResult CompileFilesWithDiagnostics(
    const std::vector<std::filesystem::path>& files, const CompileOptions& options = {});

/// @brief Compiles an in-memory SystemVerilog source string collecting multi-error diagnostics.
/// @param virtual_path Synthetic filename shown in diagnostics and source spans.
/// @param content SystemVerilog source text.
/// @param options Preprocessor, parser, elaboration, and lowering options.
/// @return `CompileResult` containing optional `SimDesign`, diagnostics, and sources.
[[nodiscard]] CompileResult CompileStringWithDiagnostics(std::string virtual_path,
                                                         std::string content,
                                                         const CompileOptions& options = {});

/// @brief Compiles one or more SystemVerilog source files on disk directly into `SimDesign`.
/// @param files Input SystemVerilog file paths in compilation order.
/// @param options Compilation options.
/// @return Lowered `SimDesign`, or the first fatal `svpp::Error`.
[[nodiscard]] Result<ir::SimDesign> CompileFiles(const std::vector<std::filesystem::path>& files,
                                                 const CompileOptions& options = {});

/// @brief Compiles an in-memory SystemVerilog source string directly into `SimDesign`.
/// @param virtual_path Synthetic filename shown in diagnostics.
/// @param content SystemVerilog source text.
/// @param options Compilation options.
/// @return Lowered `SimDesign`, or the first fatal `svpp::Error`.
[[nodiscard]] Result<ir::SimDesign> CompileString(std::string virtual_path, std::string content,
                                                  const CompileOptions& options = {});

/// @brief Single resolved library entry extracted from `-libmap` files.
struct LibMapCacheEntry {
  std::string name;                  ///< Logical library name.
  std::vector<std::string> incdirs;  ///< Library-scoped include directories.
  std::vector<std::string> files;    ///< Resolved member file paths.
};

/// @brief Complete `-libmap` closure for deterministic cache key calculation.
struct LibMapCacheClosure {
  std::vector<std::string> map_files;     ///< All visited `.map` files (including nested `include`).
  std::vector<LibMapCacheEntry> entries;  ///< Resolved library entries in declaration order.
};

/// @brief Parses `-libmap` files (following nested `include` directives) into a deterministic closure.
/// @param libmap_files Top-level `-libmap` file paths.
/// @return Resolved closure of map files and library entries, or error on parse/I/O failure.
[[nodiscard]] Result<LibMapCacheClosure> ResolveLibMapClosure(
    std::span<const std::filesystem::path> libmap_files);

}  // namespace svpp::frontend
