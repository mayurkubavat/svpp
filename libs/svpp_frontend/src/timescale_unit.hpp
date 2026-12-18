// =============================================================================
// timescale_unit.hpp — IEEE 1800-2023 §3.12.1 / §3.14.2 / §22.7 / §22.12 Helpers
// =============================================================================
//
// Collects per-design-element timescales (`timescale`, `timeunit`, `timeprecision`,
// `resetall` resets), applies `` `line `` virtual file/line overrides to `__FILE__`
// and `__LINE__`, and orchestrates `-mfcu` vs. `-sfcu` compilation-unit isolation.
// =============================================================================

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

struct UnitDirectiveInfo {
  std::unordered_map<std::string, lang::NetKind> net_types;
  std::unordered_map<std::string, ir::TimescaleInfo> element_timescales;
  std::optional<ir::TimescaleInfo> unit_timescale;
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
                             PreparedCompilationUnits& out);

/// Under `-sfcu`, rejects references to `$unit` typedefs defined only in another file.
void ValidateSfcuForeignTypedefs(CompileResult& result, const lang::ElaboratedDesign& elab,
                                 const UnitDirectiveInfo& directives);

}  // namespace svpp::frontend::detail
