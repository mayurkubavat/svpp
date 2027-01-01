// =============================================================================
// svpp/fc4sc/fc4sc_collector.hpp — Leaf Accellera FC4SC Functional Coverage Adapter
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `libs/svpp_fc4sc` is a strict LEAF adapter implementing `sim::CoverageCollector`
// on top of the Accellera FC4SC header-only functional coverage library.
//
// Architectural invariants:
//   1. This public header includes ZERO FC4SC / XML / SystemC headers (all
//      third-party includes are isolated inside `libs/svpp_fc4sc/src/` to
//      prevent `fc4sc.hpp`'s global `using fc4sc::...` pollution — FC4SC-02).
//   2. `libs/svpp_fc4sc` compiles with `-fexceptions -frtti` while core `svpp`
//      libraries stay 100% `-fno-exceptions -fno-rtti`.
//   3. Every `noexcept` boundary catches `fc4sc::illegal_bin_sample_exception`,
//      `std::exception`, and `...`, returning `svpp::Status` / `svpp::Result<T>`
//      (FC4SC-01).
//   4. Each collector instance owns an isolated `fc4sc::global` context so
//      multiple `sim::Kernel` instances run concurrently without cross-talk.
// =============================================================================

/// @file fc4sc_collector.hpp
/// @brief Public leaf-adapter entry points for the Accellera FC4SC functional
///        coverage collector, UCIS XML persistence/merging, and report rendering.

#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/cov_port.hpp"
#include "svpp/sim/ucis_db.hpp"

/// @brief Leaf adapter namespace isolating Accellera FC4SC behind `sim::CoverageCollector`.
namespace svpp::fc4sc_adapter {

/// @brief Constructs an isolated FC4SC-backed `sim::CoverageCollector`.
///
/// Each returned collector owns an independent `fc4sc::global` context so
/// concurrent simulation kernels never share coverage tables or DB names.
///
/// @return Newly allocated collector, or `nullptr` if allocation fails.
[[nodiscard]] std::unique_ptr<sim::CoverageCollector> CreateFc4scCollector() noexcept;

/// @brief Merges one or more UCIS 1.0 XML coverage files into @p output.
///
/// When any input file contains RTL code-coverage sections, delegates to the
/// unified UCIS merger (`sim::MergeUnifiedUcisFiles`). Otherwise validates
/// covergroup/bin schema compatibility before invoking FC4SC's native UCIS
/// database merger.
///
/// @param inputs Non-empty list of source UCIS XML file paths to merge.
/// @param output Destination UCIS XML file path.
/// @return `OkStatus()` on success, or an error (`kInvalidOption` / `kIo`) on failure.
[[nodiscard]] Status MergeUcisCoverageFiles(const std::vector<std::string>& inputs,
                                            std::string_view output) noexcept;

/// @brief Parses a UCIS 1.0 XML coverage file into a backend-neutral `sim::CoverageReport`.
///
/// Recomputes per-bin, per-coverpoint, per-cross, per-instance, per-type
/// (honoring `type_option.merge_instances`), and total coverage percentages.
///
/// @param path Path to the input UCIS XML file.
/// @return Populated `sim::CoverageReport` on success, or an I/O / parse error.
[[nodiscard]] Result<sim::CoverageReport> ReadUcisCoverageReport(std::string_view path) noexcept;

/// @brief Renders a human-readable plain-text summary of @p report.
///
/// @param report Structured functional coverage report to render.
/// @return Multi-line text summary listing total, covergroup, coverpoint, bin,
///         cross, and illegal-bin hit counts.
[[nodiscard]] std::string FormatCoverageReportText(const sim::CoverageReport& report);

/// @brief Renders a deterministic JSON summary of @p report.
///
/// @param report Structured functional coverage report to serialize.
/// @return Compact RFC 8259 JSON string representing @p report.
[[nodiscard]] std::string FormatCoverageReportJson(const sim::CoverageReport& report);

/// @brief Writes a Unified UCIS 1.0 XML file combining functional, RTL code, and SVA assertion
///        coverage.
///
/// Any of @p func_cov, @p code_cov, or @p assertions may be empty or `nullptr`, but at least one
/// coverage source must be present.
///
/// @param func_cov Optional functional coverage collector (may be `nullptr`).
/// @param code_cov Optional RTL code coverage report (may be `nullptr`).
/// @param path Destination UCIS XML file path.
/// @param assertions Optional SVA assertion coverage items serialized under `<assertionCoverage>`.
/// @return `OkStatus()` on success, or an error (`kInvalidOption` / `kIo`) on failure.
[[nodiscard]] Status SaveUnifiedUcis(
    const sim::CoverageCollector* func_cov, const sim::CodeCoverageReport* code_cov,
    std::string_view path, std::span<const sim::AssertionCovItem> assertions = {}) noexcept;

}  // namespace svpp::fc4sc_adapter
