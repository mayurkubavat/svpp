// =============================================================================
// svpp/base/diagnostic.hpp — Forwarding Shim to Shared `sv::DiagnosticBag` (`svlang/c++`)
// =============================================================================

/// @file diagnostic.hpp
/// @brief Re-exports `svlang/c++` diagnostic types and provides `sv++`-branded
///        JSON (`svpp.diagnostics/1`) and SARIF v2.1.0 renderers.

#pragma once

#include <string>
#include <string_view>

#include "sv/base/diagnostic.hpp"
#include "svpp/base/error.hpp"

namespace svpp {

using sv::AllDiagnosticCodes;
using sv::Diagnostic;
using sv::DiagnosticBag;
using sv::DiagnosticClause;
using sv::DiagnosticCode;
using sv::DiagnosticCodeId;
using sv::DiagnosticCodeSlug;
using sv::DiagnosticCodeToErrorCode;
using sv::DiagnosticCodeWaivability;
using sv::DiagnosticFilter;
using sv::DiagnosticFormat;
using sv::DiagnosticGroup;
using sv::DiagnosticMatchesTarget;
using sv::DiagnosticNote;
using sv::DiagnosticSeverity;
using sv::DiagnosticSeverityName;
using sv::DiagnosticSpan;
using sv::DiagnosticWaivability;
using sv::DiagnosticWaivabilityName;
using sv::ErrorCodeToDiagnosticCode;
using sv::FormatDiagnosticCatalogHuman;
using sv::FormatDiagnosticCatalogJson;
using sv::IsKnownDiagnosticTarget;
using sv::MacroExpansionFrame;
using sv::ParseDiagnosticFormat;
using sv::RenderHuman;
using sv::SourceLookup;
using sv::SourceSpan;
using sv::TargetMatchesAnyRelaxableError;
using sv::TargetMatchesOnlyHardError;

/// @brief Renders diagnostics as structured JSON (`svpp.diagnostics/1` frozen schema).
/// @param bag Collection of diagnostics to serialize.
/// @param src Optional source lookup table for line/column excerpts.
/// @return UTF-8 JSON document string.
[[nodiscard]] inline std::string RenderJson(const DiagnosticBag& bag,
                                            const SourceLookup& src = {}) {
  return sv::RenderJson(bag, src, "svpp.diagnostics/1");
}

/// @brief Renders diagnostics as OASIS SARIF v2.1.0 JSON attributed to `sv++`.
/// @param bag Collection of diagnostics to serialize.
/// @param src Optional source lookup table for line/column locations.
/// @param tool_version Semantic version string embedded in SARIF tool metadata.
/// @return UTF-8 SARIF v2.1.0 JSON document string.
[[nodiscard]] inline std::string RenderSarif(const DiagnosticBag& bag, const SourceLookup& src = {},
                                             std::string_view tool_version = "1.13.1") {
  return sv::RenderSarif(bag, src, tool_version, "sv++", "https://github.com/mayurkubavat/svpp");
}

}  // namespace svpp
