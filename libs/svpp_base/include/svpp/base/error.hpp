// =============================================================================
// svpp/base/error.hpp — Zero-Exception Error Handling (`std::expected`) & Spans
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Following the Google C++ Style Guide and LLVM compiler practice, all `svl`
// core libraries compile with `-fno-exceptions -fno-rtti`:
//
//   1. Recoverable errors (parse errors, unknown signal names, file I/O,
//      unsupported constructs, time limits) are returned explicitly by value
//      using `svpp::Result<T>` (`std::expected<T, svpp::Error>`).
//   2. Unrecoverable programmer bugs (out-of-range internal IDs, violated
//      invariants) fail loudly via `SVPP_CHECK(cond, msg)` (aborting with file,
//      line, and message) rather than silently corrupting simulation state.
//   3. Every `Error` maps deterministically to a semantic CLI exit code (`0..5`)
//      and structured machine code (`E_COMPILE`, `E_SIGNAL_NOT_FOUND`, etc.)
//      with fuzzy Levenshtein `DidYouMean` suggestions for agent/human DX.
// =============================================================================

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace svpp {

/// Semantic CLI exit codes frozen for `sv++` (`v0.9.0`), `sv++ mcp`, and automation scripts.
///
/// Frozen contract:
///   0 = pass
///   1 = compile / elaboration / lowering error
///   2 = runtime error, `$fatal`, or SVA assertion failure
///   3 = CLI usage error, bad option, unknown signal, or filesystem I/O error
///   4 = explicitly unsupported LRM construct (e.g. `rand`/`covergroup` in `--sim-only`)
///   5 = watchdog / time-limit / resource-cap / internal error
enum class ExitCode : uint8_t {
  kOk = 0,           ///< Simulation or check succeeded cleanly.
  kCompile = 1,      ///< SystemVerilog lex/preprocess/parse/elaboration/lowering error.
  kRuntime = 2,      ///< Runtime fault, `$fatal`, or SVA assertion failure.
  kUsage = 3,        ///< Invalid CLI flag, malformed option, unknown signal, or I/O error.
  kUnsupported = 4,  ///< Explicitly unsupported LRM construct (e.g. `rand`/`covergroup`).
  kWatchdog = 5,     ///< Watchdog, time-limit, resource-cap, or internal error.
  // Backward-compatible aliases:
  kRuntimeIo = kRuntime,
  kTimeLimit = kWatchdog,
};

/// Machine-readable error category emitted in JSON diagnostics (`svpp.error/1`).
enum class ErrorCode : uint8_t {
  kIo,
  kInvalidOption,
  kCompile,
  kElaboration,
  kUnsupportedConstruct,
  kSignalNotFound,
  kScopeNotFound,
  kInvalidWidth,
  kMemoryBudgetExceeded,
  kRuntime,
  kTimeLimit,
  kWatchdogTimeout,
  kResourceLimit,
  kInternal,
};

/// Returns the stable machine string (e.g. `"E_COMPILE"`) for `code`.
[[nodiscard]] std::string_view ErrorCodeName(ErrorCode code) noexcept;

/// Maps an `ErrorCode` to its canonical CLI `ExitCode`.
[[nodiscard]] ExitCode ErrorCodeToExitCode(ErrorCode code) noexcept;

/// Compact source provenance preserved from `svpp_lang` through IR and `WaveDb`.
///
/// `file == 0` represents an unknown location. Valid files are 1-based indices
/// into `SourceManager` / `SimDesign::files`.
struct SourceLoc {
  uint32_t file = 0;
  uint32_t line = 0;
  uint32_t column = 0;
  uint32_t expansion_file = 0;  ///< Optional macro expansion origin file (`0` = none).
  uint32_t expansion_line = 0;  ///< Optional macro expansion origin line (`0` = none).

  [[nodiscard]] static constexpr SourceLoc Unknown() noexcept { return SourceLoc{}; }
  [[nodiscard]] constexpr bool IsKnown() const noexcept { return file != 0 && line != 0; }
  [[nodiscard]] constexpr bool HasExpansion() const noexcept {
    return expansion_file != 0 && expansion_line != 0;
  }

  constexpr bool operator==(const SourceLoc&) const noexcept = default;
};

/// Structured recoverable error returned inside `svpp::Result<T>`.
struct Error {
  ErrorCode code = ErrorCode::kInternal;
  std::string message;
  SourceLoc loc = SourceLoc::Unknown();
  std::vector<std::string> suggestions;  ///< Optional `did_you_mean` candidates.

  [[nodiscard]] static Error Make(ErrorCode code, std::string message,
                                  SourceLoc loc = SourceLoc::Unknown()) {
    return Error{.code = code, .message = std::move(message), .loc = loc, .suggestions = {}};
  }

  [[nodiscard]] Error WithSuggestions(std::vector<std::string> hints) && {
    suggestions = std::move(hints);
    return std::move(*this);
  }

  [[nodiscard]] ExitCode CliExitCode() const noexcept { return ErrorCodeToExitCode(code); }
  [[nodiscard]] std::string Format() const;
};

/// Value-or-Error return type for all fallible `svl` APIs.
template <typename T>
using Result = std::expected<T, Error>;

/// Unit status return type (`Result<void>`).
using Status = std::expected<void, Error>;

/// Returns a succeeded `Status`.
[[nodiscard]] inline Status OkStatus() noexcept {
  return {};
}

/// Computes edit distance and returns up to `max_results` closest matches to `needle`.
[[nodiscard]] std::vector<std::string> DidYouMean(std::string_view needle,
                                                  std::span<const std::string_view> candidates,
                                                  size_t max_results = 3);

namespace detail {
[[noreturn]] void ReportCheckFailure(const char* file, int line, const char* expr,
                                     const char* msg) noexcept;
}  // namespace detail

}  // namespace svpp

// Internal macro helpers for unique variable names.
#define SVPP_CONCAT_IMPL_(a, b) a##b
#define SVPP_CONCAT_(a, b) SVPP_CONCAT_IMPL_(a, b)

/// Evaluates `expr` (returning `svpp::Result<T>`), early-returns the `Error` on
/// failure, or moves the unwrapped value into `lhs`.
#define SVPP_ASSIGN_OR_RETURN(lhs, expr)                                          \
  auto SVPP_CONCAT_(svpp_res_, __LINE__) = (expr);                                \
  if (!SVPP_CONCAT_(svpp_res_, __LINE__).has_value()) {                           \
    return std::unexpected(std::move(SVPP_CONCAT_(svpp_res_, __LINE__)).error()); \
  }                                                                               \
  lhs = std::move(*SVPP_CONCAT_(svpp_res_, __LINE__))  // NOLINT(bugprone-macro-parentheses)

/// Evaluates `expr` (returning `svpp::Status` or `svpp::Result<T>`), propagating any error.
#define SVPP_RETURN_IF_ERROR(expr)                                                 \
  do {                                                                             \
    auto SVPP_CONCAT_(svpp_st_, __LINE__) = (expr);                                \
    if (!SVPP_CONCAT_(svpp_st_, __LINE__).has_value()) {                           \
      return std::unexpected(std::move(SVPP_CONCAT_(svpp_st_, __LINE__)).error()); \
    }                                                                              \
  } while (false)

/// Google-style fatal invariant assertion for unrecoverable internal bugs.
#define SVPP_CHECK(cond, msg)                                               \
  do {                                                                      \
    if (!(cond)) {                                                          \
      ::svpp::detail::ReportCheckFailure(__FILE__, __LINE__, #cond, (msg)); \
    }                                                                       \
  } while (false)
