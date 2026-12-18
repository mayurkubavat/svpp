// =============================================================================
// svpp/frontend/lower.hpp — Lowering `svpp_lang::ElaboratedDesign` -> `svpp_ir::SimDesign`
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_frontend` bridges the compiler frontend (`libs/svpp_lang`) and the
// format-neutral simulation IR (`libs/svpp_ir`). It is the ONLY library that
// imports both `svpp/lang/*` and `svpp/ir/*`.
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

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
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

/// IEEE 1800-2023 §3.12.1 compilation-unit partitioning mode (`-mfcu` vs `-sfcu`).
enum class CompilationUnitMode : uint8_t {
  kMfcu = 0,  ///< Multi-file single shared compilation unit (`$unit` & macros shared across files).
  kSfcu = 1,  ///< Single-file isolated compilation unit per file (shared `package`/`module`s only).
};

/// End-to-end compile options (preprocessor + parser feature flags + elaboration + diagnostics).
struct CompileOptions {
  std::vector<std::filesystem::path> include_dirs;
  std::unordered_map<std::string, std::string> defines;
  std::optional<std::string> top_module;
  std::optional<std::string> config_name;
  std::vector<std::filesystem::path> libmap_files;
  std::vector<std::string> lib_search_order;
  std::vector<std::filesystem::path> lib_files;
  std::vector<std::filesystem::path> lib_dirs;
  std::vector<std::string> lib_exts;
  std::unordered_map<std::string, std::string> param_overrides;
  lang::FeatureFlags features{};
  lang::LrmEdition lrm_edition = lang::LrmEdition::kSv2023;
  lang::EditionPolicy edition_policy = lang::EditionPolicy::All();
  DiagnosticFilter diag_filter{};
  std::optional<ir::TimescaleInfo> timescale_override;
  CompilationUnitMode cu_mode = CompilationUnitMode::kMfcu;
  uint64_t max_macro_expansions = lang::PreprocessOptions{}.max_macro_expansions;
  size_t max_expanded_bytes = lang::PreprocessOptions{}.max_expanded_bytes;
  bool vcs_compat_ops = false;
  bool allow_no_modules = false;
  IpKeyResolver
      ip_key_resolver;  ///< Optional IEEE 1735-2014 key-store callback for `pragma protect`.
};

/// Multi-diagnostic compilation output retaining `SourceManager` for snippet/caret rendering.
struct CompileResult {
  std::optional<ir::SimDesign> design;
  DiagnosticBag diagnostics;
  std::shared_ptr<lang::SourceManager> sources;

  [[nodiscard]] bool Ok() const noexcept { return design.has_value() && !diagnostics.HasErrors(); }
  [[nodiscard]] ExitCode CliExitCode() const noexcept {
    return Ok() ? ExitCode::kOk : diagnostics.DetermineExitCode();
  }
};

/// Lowers an already-elaborated `ElaboratedDesign` into an immutable `SimDesign`.
[[nodiscard]] Result<ir::SimDesign> LowerToIr(const lang::SourceManager& sources,
                                              const lang::ElaboratedDesign& elaborated,
                                              DiagnosticBag* diags = nullptr);

/// Preprocessing has no simulation design. Retain sources for diagnostic rendering.
struct PreprocessResult {
  DiagnosticBag diagnostics;
  std::shared_ptr<lang::SourceManager> sources;
};

[[nodiscard]] PreprocessResult PreprocessFilesWithDiagnostics(
    const std::vector<std::filesystem::path>& files, const CompileOptions& options = {});

/// Compiles one or more SystemVerilog source files on disk collecting multi-error diagnostics.
[[nodiscard]] CompileResult CompileFilesWithDiagnostics(
    const std::vector<std::filesystem::path>& files, const CompileOptions& options = {});

/// Compiles an in-memory SystemVerilog source string collecting multi-error diagnostics.
[[nodiscard]] CompileResult CompileStringWithDiagnostics(std::string virtual_path,
                                                         std::string content,
                                                         const CompileOptions& options = {});

/// Compiles one or more SystemVerilog source files on disk directly into `SimDesign`.
[[nodiscard]] Result<ir::SimDesign> CompileFiles(const std::vector<std::filesystem::path>& files,
                                                 const CompileOptions& options = {});

/// Compiles an in-memory SystemVerilog source string directly into `SimDesign`.
[[nodiscard]] Result<ir::SimDesign> CompileString(std::string virtual_path, std::string content,
                                                  const CompileOptions& options = {});

}  // namespace svpp::frontend
