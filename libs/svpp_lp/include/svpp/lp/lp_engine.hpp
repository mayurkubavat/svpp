// =============================================================================
// svpp/lp/lp_engine.hpp — Leaf Accellera systemc-lp UPF 3.1 Adapter (IEEE 1801)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `libs/svpp_lp` is a strict leaf adapter implementing `svpp::sim::PowerIntentEngine`
// on top of the installed Accellera `systemc-lp` library (`sclp_tcl_loader`,
// `upf_design_intent`, `sclp_simcontext`, `external_var_ops`, `memory_array_ops`,
// and `systemc_lp_upf_pkg.sv` DPI-C semantics).
//
// Separation-of-concerns boundary:
//   * This public header includes ZERO `systemc-lp`, `SystemC`, `uvm-systemc`,
//     or `tcl.h` headers so core `svl` libraries remain 100% `-fno-exceptions
//     -fno-rtti` and free of third-party low-power contamination.
//   * `src/lp_engine.cpp` compiles with `-fexceptions -frtti` (inheriting
//     `SC_CPLUSPLUS` from `SystemC::systemc`), catches EVERY exception
//     (`std::exception`, `std::string`, `const char*`, `...`) at the boundary,
//     and translates it into `svpp::Error` / `svpp::Status`.
//   * Supports two execution modes:
//       - Standalone SV mode (`use_global_simcontext = false`, default):
//         completely isolated per-`Kernel` runtime (multi-run & TSan safe)
//         while using real `sc_lp::sclp_tcl_loader` UPF 3.1 Tcl parsing.
//       - Unified SystemC + UVM-SystemC Co-Sim mode (`use_global_simcontext = true`):
//         binds SV `external_var_ops` & `memory_array_ops` directly onto
//         `sc_lp::sclp_simcontext::instance()` so one `.upf` governs both SV RTL
//         and SystemC `sc_power_policy_if` + UVM-SystemC RAL + TLM-2.0 DMI.
// =============================================================================

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/sim/lp_port.hpp"

namespace svpp::lp {

/// Parses `"x"|"flip"|"scramble"|"jitter"|"zero"|"one"` (case-insensitive) into `LpCorruptPolicy`.
[[nodiscard]] std::optional<sim::LpCorruptPolicy> ParseLpCorruptPolicy(
    std::string_view name) noexcept;

/// Parses `"off"|"warn"|"error"|"strict"` (case-insensitive) into `LpLintMode`.
[[nodiscard]] std::optional<sim::LpLintMode> ParseLpLintMode(std::string_view name) noexcept;

/// Constructs a concrete `sim::PowerIntentEngine` backed by Accellera `systemc-lp`.
[[nodiscard]] std::unique_ptr<sim::PowerIntentEngine> CreateLpEngine(sim::LpOptions options = {});

/// Returns the filesystem path to the installed `systemc_lp_upf_pkg.sv` (if found).
[[nodiscard]] std::filesystem::path SystemcLpUpfPkgPath() noexcept;

/// Formats a `sim::PowerSummaryReport` as compact JSON (`svpp.power/1`).
[[nodiscard]] std::string FormatPowerSummaryJson(const sim::PowerSummaryReport& report);

/// Formats a `sim::PowerSummaryReport` as concise human-readable text.
[[nodiscard]] std::string FormatPowerSummaryText(const sim::PowerSummaryReport& report);

/// Parses a UPF 3.1 file via the shared `sv::ir_power` spine and exports canonical JSON.
[[nodiscard]] svpp::Result<std::string> ExportStaticUpfIntentJson(
    const std::filesystem::path& upf_path);

/// Runs static IEEE 1801-2024 LP checks (`LP-DOM/SW/ISO/RET`) via `sv::ir_power`.
[[nodiscard]] svpp::Result<std::vector<std::string>> StaticLintUpfFile(
    const std::filesystem::path& upf_path);

}  // namespace svpp::lp
