// =============================================================================
// svpp/frontend/gls_sdf.hpp — GLS Specify / UDP Lowering & IEEE 1497 SDF API
// =============================================================================
//
// Public frontend utilities for parsing IEEE 1497-2001 SDF files and timing
// waiver (`tfile`) files, alongside the IEEE 1800-2023 §29-§31 `primitive`
// (UDP) and `specify` lowering entrypoints used by `svpp_frontend`.
// =============================================================================

/// @file gls_sdf.hpp
/// @brief Frontend re-exports and wrapper entrypoints for IEEE 1497-2001 SDF
///        and timing-waiver (`tfile`) parsing.

#pragma once

#include <filesystem>
#include <string_view>
#include <vector>

#include "svpp/ir/gls_timing.hpp"

namespace svpp::frontend {

using ir::DelayTriplet;
using ir::DelayTuple;
using ir::GlsEdgeKind;
using ir::GlsTimingIR;
using ir::MtmCorner;
using ir::PulseStyle;
using ir::SdfCell;
using ir::SdfDelayEntry;
using ir::SdfDiagKind;
using ir::SdfDiagnostic;
using ir::SdfDiagSeverity;
using ir::SdfFile;
using ir::SdfPortSpec;
using ir::SdfTimingCheckEntry;
using ir::SpecifyPathIR;
using ir::TfileAction;
using ir::TfileRule;
using ir::TfileTargetKind;
using ir::TimingCheckIR;
using ir::TimingCheckKind;
using ir::UdpDefIR;
using ir::UdpInstanceIR;
using ir::UdpSymbol;
using ir::UdpTableRowIR;

/// @brief Parses IEEE 1497-2001 SDF text (`DELAYFILE`, `CELL`, `DELAY`, `TIMINGCHECK`).
/// @param text Raw SDF source text.
/// @param virtual_name Display filename used in parse error diagnostics.
/// @return Parsed `SdfFile` AST, or `ErrorCode::kCompile` on syntax failure.
[[nodiscard]] inline Result<SdfFile> ParseSdfString(std::string_view text,
                                                    std::string_view virtual_name = "<sdf>") {
  return ir::ParseSdfString(text, virtual_name);
}

/// @brief Loads and parses an IEEE 1497-2001 SDF file from disk.
/// @param path Path to the `.sdf` file.
/// @return Parsed `SdfFile` AST, or an I/O / compile error.
[[nodiscard]] inline Result<SdfFile> ParseSdfFile(const std::filesystem::path& path) {
  return ir::ParseSdfFile(path);
}

/// @brief Parses a per-instance timing-check waiver file (`tfile`).
/// @param text Raw timing waiver file text.
/// @return Ordered vector of `TfileRule` entries, or `ErrorCode::kCompile` on failure.
[[nodiscard]] inline Result<std::vector<TfileRule>> ParseTfileString(std::string_view text) {
  return ir::ParseTfileString(text);
}

/// @brief Loads and parses a timing-check waiver file (`tfile`) from disk.
/// @param path Path to the waiver file.
/// @return Ordered vector of `TfileRule` entries, or an I/O / compile error.
[[nodiscard]] inline Result<std::vector<TfileRule>> ParseTfileFile(
    const std::filesystem::path& path) {
  return ir::ParseTfileFile(path);
}

}  // namespace svpp::frontend
