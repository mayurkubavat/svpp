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
//      third-party includes are isolated inside `src/fc4sc_collector.cpp` to
//      prevent `fc4sc.hpp`'s global `using fc4sc::...` pollution — FC4SC-02).
//   2. `libs/svpp_fc4sc` compiles with `-fexceptions -frtti` while core `svl`
//      libraries stay 100% `-fno-exceptions -fno-rtti`.
//   3. Every method catches `fc4sc::illegal_bin_sample_exception`,
//      `std::exception`, raw `std::string`, raw `const char*`, and `...` at the
//      boundary and returns `svpp::Status` / `svpp::Result<T>` (FC4SC-01).
//   4. Each collector instance owns an isolated `fc4sc::global` context so
//      multiple `sim::Kernel` instances run concurrently without cross-talk.
// =============================================================================

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/cov_port.hpp"

namespace svpp::fc4sc_adapter {

/// Constructs an isolated FC4SC-backed `sim::CoverageCollector`.
[[nodiscard]] std::unique_ptr<sim::CoverageCollector> CreateFc4scCollector() noexcept;

/// Merges one or more UCIS XML coverage files written by FC4SC into `output`.
[[nodiscard]] Status MergeUcisCoverageFiles(const std::vector<std::string>& inputs,
                                            std::string_view output) noexcept;

/// Parses a UCIS XML coverage file into a backend-neutral `sim::CoverageReport`.
[[nodiscard]] Result<sim::CoverageReport> ReadUcisCoverageReport(std::string_view path) noexcept;

/// Renders a human-readable text summary of `report`.
[[nodiscard]] std::string FormatCoverageReportText(const sim::CoverageReport& report);

/// Renders a deterministic JSON summary of `report`.
[[nodiscard]] std::string FormatCoverageReportJson(const sim::CoverageReport& report);

/// Writes a Unified UCIS 1.0 XML file combining FC4SC functional coverage and RTL code coverage.
/// Either pointer may be null (e.g. code-only or functional-only runs).
[[nodiscard]] Status SaveUnifiedUcis(const sim::CoverageCollector* func_cov,
                                     const sim::CodeCoverageReport* code_cov,
                                     std::string_view path) noexcept;

}  // namespace svpp::fc4sc_adapter
