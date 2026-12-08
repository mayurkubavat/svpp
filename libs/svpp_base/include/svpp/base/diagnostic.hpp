// =============================================================================
// svpp/base/diagnostic.hpp — Forwarding Shim to Shared `sv::DiagnosticBag` (`svlang/c++`)
// =============================================================================

#pragma once

#include <string>
#include <string_view>

#include "sv/base/diagnostic.hpp"
#include "svpp/base/error.hpp"

namespace svpp {

using sv::Diagnostic;
using sv::DiagnosticBag;
using sv::DiagnosticCode;
using sv::DiagnosticCodeId;
using sv::DiagnosticCodeSlug;
using sv::DiagnosticCodeToErrorCode;
using sv::DiagnosticFilter;
using sv::DiagnosticFormat;
using sv::DiagnosticNote;
using sv::DiagnosticSeverity;
using sv::DiagnosticSeverityName;
using sv::DiagnosticSpan;
using sv::ErrorCodeToDiagnosticCode;
using sv::MacroExpansionFrame;
using sv::ParseDiagnosticFormat;
using sv::RenderHuman;
using sv::SourceLookup;
using sv::SourceSpan;

/// Renders diagnostics as structured JSON (`svpp.diagnostics/1` frozen schema).
[[nodiscard]] inline std::string RenderJson(const DiagnosticBag& bag,
                                            const SourceLookup& src = {}) {
  return sv::RenderJson(bag, src, "svpp.diagnostics/1");
}

/// Renders diagnostics as OASIS SARIF v2.1.0 JSON attributed to `sv++`.
[[nodiscard]] inline std::string RenderSarif(const DiagnosticBag& bag, const SourceLookup& src = {},
                                             std::string_view tool_version = "1.0.0") {
  return sv::RenderSarif(bag, src, tool_version, "sv++", "https://github.com/svpp-sim/svpp");
}

}  // namespace svpp
