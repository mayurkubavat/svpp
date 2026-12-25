/**
 * @file timescale_unit.hpp
 * @brief Internal declarations for per-element timescale collection, `` `line `` overrides, and
 * `-mfcu`/`-sfcu` orchestration.
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

struct InlineWaiverScannerState;

struct UnitDirectiveInfo {
  std::unordered_map<std::string, lang::NetKind> net_types;
  std::unordered_map<std::string, ir::TimescaleInfo> element_timescales;
  std::optional<ir::TimescaleInfo> unit_timescale;
  std::optional<ir::TimescaleInfo> forced_override_timescale;
  std::optional<int32_t> finest_precision_exp;
  bool has_any_timescale = false;
  /// Under `-sfcu`: maps module/interface/program name -> set of `$unit` typedef
  /// names declared in OTHER compilation units (must not leak into this unit).
  std::unordered_map<std::string, std::unordered_set<std::string>> foreign_unit_typedefs;
};

struct PreparedCompilationUnits {
  lang::CompilationUnit cu;
  std::vector<lang::Token> tokens;
  UnitDirectiveInfo directives;
};

/// Rewrites `__FILE__` / `__LINE__` tokens according to IEEE 1800-2023 §22.12 `` `line ``.
void ApplyLineDirectiveOverrides(const lang::SourceManager& sources,
                                 lang::PreprocessOutput& pp_out);

/// Extracts per-element timescales (`timescale`, `resetall`, `timeunit`, `timeprecision`)
/// and validates IEEE §3.14.2.2 precision <= unit and duplicate consistency rules.
void CollectUnitTimescales(CompileResult& result, const std::vector<uint32_t>& inputs,
                           const CompileOptions& options, const lang::PreprocessOptions& policy,
                           const lang::PreprocessOutput& original, UnitDirectiveInfo& out);

/// Preprocesses & parses input files under `-mfcu` (shared unit) or `-sfcu` (isolated per-file
/// compilation units) and populates `out`. Returns `false` if errors were emitted or
/// `preprocess_only` completed.
bool PrepareCompilationUnits(CompileResult& result, const std::vector<uint32_t>& fids,
                             const CompileOptions& options, const lang::PreprocessOptions& pp_opts,
                             const lang::FeatureFlags& parse_features, bool preprocess_only,
                             PreparedCompilationUnits& out,
                             InlineWaiverScannerState* inline_scanner = nullptr);

/// Under `-sfcu`, rejects references to `$unit` typedefs defined only in another file.
void ValidateSfcuForeignTypedefs(CompileResult& result, const lang::ElaboratedDesign& elab,
                                 const UnitDirectiveInfo& directives);

/// Rewrites `$unit::` references in a range dimension to @p unit_pkg.
void RewriteUnitScopeRangeDim(lang::RangeDim& dim, std::string_view unit_pkg);

/// Rewrites `$unit::` references in a data type to @p unit_pkg.
void RewriteUnitScopeType(lang::DataType& dt, std::string_view unit_pkg);

/// Rewrites `$unit::` references in an expression to @p unit_pkg.
void RewriteUnitScopeExpr(lang::Expr& expr, std::string_view unit_pkg);

/// Rewrites `$unit::` references in a statement to @p unit_pkg.
void RewriteUnitScopeStmt(lang::Stmt& stmt, std::string_view unit_pkg);

/// Rewrites `$unit::` references in a module/package item to @p unit_pkg.
void RewriteUnitScopeItem(lang::ModuleItem& item, std::string_view unit_pkg);

/// Parsed output for one single library source file (`-v`, `-y`, or `-libmap`) processed through
/// the full IEEE 1735 / preprocessor / timescale / `line` / SVA / covergroup pipeline.
struct LibraryFileParseOutput {
  uint32_t file_id = 0;
  lang::CompilationUnit cu;
  std::vector<lang::Token> tokens;
  UnitDirectiveInfo directives;
};

/// Runs the full single-file frontend pipeline (IEEE 1735 decryption, preprocessing, `` `line ``,
/// timescale/nettype collection, covergroup/SVA/matches normalization, parsing, class constants,
/// and sequence-event normalization) on one library file on disk.
[[nodiscard]] Result<LibraryFileParseOutput> ParseSingleLibraryFile(
    CompileResult& result, const std::filesystem::path& file_path, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, const lang::FeatureFlags& parse_features,
    std::vector<ProtectedEnvelopeMeta>* ip_envelopes,
    std::vector<std::pair<std::string, std::string>>* redacted_buffers,
    InlineWaiverScannerState* inline_scanner = nullptr);

/// Compiles multiple in-memory `(virtual_path, content)` buffers as distinct `SourceManager`
/// files, preserving per-file `` `__FILE__ `` / `` `__LINE__ ``, IEEE 1735 envelopes, and `-sfcu`.
[[nodiscard]] CompileResult CompileVirtualFilesWithDiagnostics(
    const std::vector<std::pair<std::string, std::string>>& virtual_files,
    const CompileOptions& options = {});

}  // namespace svpp::frontend::detail
