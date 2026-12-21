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
//     or `tcl.h` headers so core `svpp` libraries remain 100% `-fno-exceptions
//     -fno-rtti` and free of low-power runtime header leakage.
//   * `libs/svpp_lp/src/*.cpp` compiles with `-fexceptions -frtti` (inheriting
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

/// @file lp_engine.hpp
/// @brief Public factory, option parsers, summary formatters, and static UPF
///        lint/export entry points for the `svpp_lp` IEEE 1801 UPF 3.1 adapter.

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/sim/lp_port.hpp"

/// @brief IEEE 1801 UPF 3.1 low-power simulation adapter and static intent utilities.
namespace svpp::lp {

/// @brief Parses a corruption policy token into `sim::LpCorruptPolicy`.
///
/// Accepts `"x"` (or `"4state"`, `"all_x"`), `"flip"`, `"scramble"`,
/// `"jitter"`, `"zero"` (or `"0"`), and `"one"` (or `"1"`), case-insensitively.
///
/// @param name ASCII corruption policy string token.
/// @return Parsed `sim::LpCorruptPolicy`, or `std::nullopt` if @p name is unrecognized.
[[nodiscard]] std::optional<sim::LpCorruptPolicy> ParseLpCorruptPolicy(
    std::string_view name) noexcept;

/// @brief Parses a static UPF lint severity token into `sim::LpLintMode`.
///
/// Accepts `"off"` (`"0"`, `"false"`), `"warn"` (`"on"`, `"1"`, `"true"`), and
/// `"error"` (`"strict"`), case-insensitively.
///
/// @param name ASCII lint mode string token.
/// @return Parsed `sim::LpLintMode`, or `std::nullopt` if @p name is unrecognized.
[[nodiscard]] std::optional<sim::LpLintMode> ParseLpLintMode(std::string_view name) noexcept;

/// @brief Constructs a concrete `sim::PowerIntentEngine` backed by Accellera `systemc-lp`.
/// @param options Low-power configuration bundle (UPF source, corruption policy, lint mode, seed).
/// @return Owning pointer to the newly created `sim::PowerIntentEngine` instance.
[[nodiscard]] std::unique_ptr<sim::PowerIntentEngine> CreateLpEngine(sim::LpOptions options = {});

/// @brief Returns the filesystem path to the installed `systemc_lp_upf_pkg.sv` package file.
/// @return Path to `systemc_lp_upf_pkg.sv`, or an empty path if not found at configure time.
[[nodiscard]] std::filesystem::path SystemcLpUpfPkgPath() noexcept;

/// @brief Formats a `sim::PowerSummaryReport` as compact canonical JSON (`svpp.power/1`).
/// @param report Low-power simulation telemetry report to serialize.
/// @return Compact JSON string representing @p report.
[[nodiscard]] std::string FormatPowerSummaryJson(const sim::PowerSummaryReport& report);

/// @brief Formats a `sim::PowerSummaryReport` as concise human-readable text.
/// @param report Low-power simulation telemetry report to format.
/// @return Multi-line human-readable summary string.
[[nodiscard]] std::string FormatPowerSummaryText(const sim::PowerSummaryReport& report);

/// @brief Parses a UPF 3.1 file via the shared `sv::ir_power` spine and exports canonical JSON.
/// @param upf_path Filesystem path to the input UPF 3.1 file.
/// @return Canonical JSON string on success, or an `ErrorCode::kIo` error on parse/I/O failure.
[[nodiscard]] svpp::Result<std::string> ExportStaticUpfIntentJson(
    const std::filesystem::path& upf_path);

/// @brief Runs static IEEE 1801-2024 LP checks (`LP-DOM/SW/ISO/RET`) via `sv::ir_power`.
/// @param upf_path Filesystem path to the input UPF 3.1 file.
/// @return Formatted diagnostic strings for each violation on success, or an error on I/O failure.
[[nodiscard]] svpp::Result<std::vector<std::string>> StaticLintUpfFile(
    const std::filesystem::path& upf_path);

}  // namespace svpp::lp
