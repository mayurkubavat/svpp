// =============================================================================
// svl/base/error.hpp — Zero-Exception Error Handling (`std::expected`) & Spans
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Following the Google C++ Style Guide and LLVM compiler practice, all `svl`
// core libraries compile with `-fno-exceptions -fno-rtti`:
//
//   1. Recoverable errors (parse errors, unknown signal names, file I/O,
//      unsupported constructs, time limits) are returned explicitly by value
//      using `svl::Result<T>` (`std::expected<T, svl::Error>`).
//   2. Unrecoverable programmer bugs (out-of-range internal IDs, violated
//      invariants) fail loudly via `SVL_CHECK(cond, msg)` (aborting with file,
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

namespace svl {

/// Semantic CLI exit codes shared across `svl`, `svl mcp`, and automation scripts.
enum class ExitCode : uint8_t {
  kOk = 0,           ///< Simulation or query succeeded cleanly.
  kRuntimeIo = 1,    ///< Runtime fault, null dereference, or filesystem I/O error.
  kUsage = 2,        ///< Invalid CLI flag, malformed option, or unknown signal.
  kCompile = 3,      ///< SystemVerilog lex/parse/elaboration error.
  kUnsupported = 4,  ///< Explicitly unsupported LRM construct (e.g. `rand`/`covergroup`).
  kTimeLimit = 5,    ///< Simulation reached `--max-time` under `--strict-time-limit`.
};

/// Machine-readable error category emitted in JSON diagnostics (`svl.error/1`).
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
  kInternal,
};

/// Returns the stable machine string (e.g. `"E_COMPILE"`) for `code`.
[[nodiscard]] std::string_view ErrorCodeName(ErrorCode code) noexcept;

/// Maps an `ErrorCode` to its canonical CLI `ExitCode`.
[[nodiscard]] ExitCode ErrorCodeToExitCode(ErrorCode code) noexcept;

/// Compact source provenance preserved from `svl_lang` through IR and `WaveDb`.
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

/// Structured recoverable error returned inside `svl::Result<T>`.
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

}  // namespace svl

// Internal macro helpers for unique variable names.
#define SVL_CONCAT_IMPL_(a, b) a##b
#define SVL_CONCAT_(a, b) SVL_CONCAT_IMPL_(a, b)

/// Evaluates `expr` (returning `svl::Result<T>`), early-returns the `Error` on
/// failure, or moves the unwrapped value into `lhs`.
#define SVL_ASSIGN_OR_RETURN(lhs, expr)                                         \
  auto SVL_CONCAT_(svl_res_, __LINE__) = (expr);                                \
  if (!SVL_CONCAT_(svl_res_, __LINE__).has_value()) {                           \
    return std::unexpected(std::move(SVL_CONCAT_(svl_res_, __LINE__)).error()); \
  }                                                                             \
  lhs = std::move(*SVL_CONCAT_(svl_res_, __LINE__))  // NOLINT(bugprone-macro-parentheses)

/// Evaluates `expr` (returning `svl::Status` or `svl::Result<T>`), propagating any error.
#define SVL_RETURN_IF_ERROR(expr)                                                \
  do {                                                                           \
    auto SVL_CONCAT_(svl_st_, __LINE__) = (expr);                                \
    if (!SVL_CONCAT_(svl_st_, __LINE__).has_value()) {                           \
      return std::unexpected(std::move(SVL_CONCAT_(svl_st_, __LINE__)).error()); \
    }                                                                            \
  } while (false)

/// Google-style fatal invariant assertion for unrecoverable internal bugs.
#define SVL_CHECK(cond, msg)                                               \
  do {                                                                     \
    if (!(cond)) {                                                         \
      ::svl::detail::ReportCheckFailure(__FILE__, __LINE__, #cond, (msg)); \
    }                                                                      \
  } while (false)
