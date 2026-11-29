// =============================================================================
// svpp/sim/uvm_runtime.hpp — Plusargs & Native SV UVM 1.2 Runtime Helpers
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides IEEE 1800-2023 §21.6 command-line plusargs evaluation
// (`$test$plusargs`, `$value$plusargs`, including `+UVM_TESTNAME=<name>`)
// and synchronous HVL/OOP method dispatch helpers for native SystemVerilog
// UVM 1.2 execution inside `libs/svpp_sim`.
//
// Pure C++23 `-fno-exceptions -fno-rtti`, zero third-party UVM C++ headers.
// =============================================================================

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/logic4.hpp"

namespace svpp::sim {

/// Result of evaluating IEEE 1800-2023 §21.6 `$value$plusargs(fmt, var)`.
struct ParsedPlusargValue {
  bool matched = false;
  bool is_string = false;
  std::string str;
  Logic4 bits = Logic4::Zero(32, true);
};

/// Evaluates `$test$plusargs(prefix)` against `RunOptions::plusargs` (entries stored without `+`).
[[nodiscard]] bool EvalTestPlusargs(const std::vector<std::string>& plusargs,
                                    std::string_view prefix) noexcept;

/// Evaluates `$value$plusargs(fmt, var)` against `RunOptions::plusargs` supporting
/// `%s`, `%d`, `%u`, `%h`/`%x`, `%o`, and `%b` format specifiers.
[[nodiscard]] ParsedPlusargValue EvalValuePlusargs(const std::vector<std::string>& plusargs,
                                                   std::string_view fmt_str, uint32_t target_width,
                                                   bool target_signed);

}  // namespace svpp::sim
