// =============================================================================
// svpp/sim/uvm_runtime.hpp — Plusargs & Native SV UVM 1.2 Runtime Helpers
// =============================================================================

/// @file uvm_runtime.hpp
/// @brief IEEE 1800-2023 §21.6 plusarg evaluation helpers for native
///        SystemVerilog UVM 1.2 execution inside `libs/svpp_sim`.
///
/// Provides `$test$plusargs` and `$value$plusargs` evaluation (including
/// `+UVM_TESTNAME=<name>`) in pure C++23 with `-fno-exceptions -fno-rtti` and
/// zero external UVM C++ headers.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/sim/debug_control.hpp"

namespace svpp::sim {

/// @brief Evaluates `$test$plusargs(prefix)` against `RunOptions::plusargs`.
/// @param plusargs Plusarg entries stored without the leading `'+'`.
/// @param prefix Prefix string to test against each entry.
/// @return True if any entry in @p plusargs starts with @p prefix.
[[nodiscard]] bool EvalTestPlusargs(const std::vector<std::string>& plusargs,
                                    std::string_view prefix) noexcept;

/// @brief Evaluates `$value$plusargs(fmt_str, var)` against `RunOptions::plusargs`, supporting
///        `%s`, `%d`, `%u`, `%h`/`%x`, `%o`, and `%b` format specifiers.
/// @param plusargs Plusarg entries stored without the leading `'+'`.
/// @param fmt_str Plusarg format string containing a conversion specifier.
/// @param target_width Bit-width of the destination integral variable.
/// @param target_signed True if the destination integral variable is signed.
/// @return Parsed `ParsedPlusargValue` when a matching plusarg is found, or `std::nullopt`.
[[nodiscard]] std::optional<ParsedPlusargValue> EvalValuePlusargs(
    const std::vector<std::string>& plusargs, std::string_view fmt_str, uint32_t target_width,
    bool target_signed);

}  // namespace svpp::sim
