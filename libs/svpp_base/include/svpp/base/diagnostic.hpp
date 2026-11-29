// =============================================================================
// svpp/base/diagnostic.hpp — Multi-Diagnostic Engine, Filtering & Renderers
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides rich, multi-error compiler diagnostics while keeping `svpp::Error`
// and `svpp::Result<T>` 100% backward-compatible:
//
//   1. Structured `Diagnostic` entries carry `DiagnosticSeverity` (`Error`,
//      `Warning`, `Note`), machine-readable `DiagnosticCode` (ID + slug),
//      `DiagnosticSpan` (file, line, column, length), secondary/macro-expansion
//      `DiagnosticNote` stacks, and `DidYouMean` Levenshtein suggestions.
//   2. `DiagnosticBag` collects multiple diagnostics across lexing,
//      preprocessing, parsing, elaboration, and lowering, applying `-Werror`
//      promotion and `-Wno-<id>` warning suppression.
//   3. Pluggable renderers emit:
//        - `RenderHuman(...)`: source line snippets + `~~~^` carets + notes
//        - `RenderJson(...)` : structured JSON (`svpp.diagnostics/1`)
//        - `RenderSarif(...)`: OASIS SARIF v2.1.0 for CI & IDE code scanning
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"

namespace svpp {

/// Severity level of an individual compiler or CLI diagnostic.
enum class DiagnosticSeverity : uint8_t {
  kError = 0,
  kWarning = 1,
  kNote = 2,
};

/// Returns lowercase severity label (`"error"`, `"warning"`, or `"note"`).
[[nodiscard]] std::string_view DiagnosticSeverityName(DiagnosticSeverity sev) noexcept;

/// Stable machine-readable diagnostic taxonomy across compiler and CLI stages.
enum class DiagnosticCode : uint16_t {
  // Lexer (E10xx)
  kLexUnterminatedString = 1001,
  kLexInvalidNumber = 1002,
  kLexUnexpectedChar = 1003,

  // Preprocessor (E15xx / W15xx)
  kPpIncludeNotFound = 1501,
  kPpIncludeDepth = 1502,
  kPpUndefinedMacro = 1503,
  kPpMacroDepth = 1504,
  kPpMacroArgs = 1505,
  kPpDirectiveSyntax = 1506,
  kPpConditionalMismatch = 1507,
  kPpTimescale = 1508,
  kPpRedefinedMacro = 1551,

  // Parser (E20xx)
  kParseUnexpectedToken = 2001,
  kParseExpectedToken = 2002,
  kParseExpectedIdent = 2003,
  kParseUnsupportedConstruct = 2004,
  kParseInvalidExpr = 2005,
  kParseInvalidDecl = 2006,

  // Elaboration & Lowering (E30xx / W30xx)
  kElabNoModules = 3001,
  kElabUnknownTop = 3002,
  kElabUnknownModule = 3003,
  kElabUnknownPackage = 3004,
  kElabUnknownIdent = 3005,
  kElabUnknownSubprogram = 3006,
  kElabConstExpr = 3007,
  kElabHierarchyDepth = 3008,
  kElabGenerateLimit = 3009,
  kElabUnsupportedTarget = 3010,
  kElabUnknownPort = 3011,
  kElabUnknownParam = 3012,
  kElabGeneral = 3099,
  kWarnUnusedSignal = 3501,
  kWarnDuplicatePortConn = 3502,
  kWarnEmptyModule = 3503,

  // CLI / I/O / Runtime / Watchdog / Internal
  kIoError = 4001,
  kCliUsage = 4002,
  kRuntimeError = 5001,
  kWatchdogError = 5002,
  kInternalError = 9001,
  kNote = 1,
};

/// Returns stable short code string (e.g. `"E2002"`, `"W1501"`, `"N0001"`).
[[nodiscard]] std::string_view DiagnosticCodeId(DiagnosticCode code) noexcept;

/// Returns stable kebab-case slug used with `-Wno-<id>` (e.g. `"macro-redefined"`).
[[nodiscard]] std::string_view DiagnosticCodeSlug(DiagnosticCode code) noexcept;

/// Maps a `DiagnosticCode` to its legacy `svpp::ErrorCode` for backward compatibility.
[[nodiscard]] ErrorCode DiagnosticCodeToErrorCode(DiagnosticCode code) noexcept;

/// Maps a legacy `svpp::ErrorCode` to a default `DiagnosticCode`.
[[nodiscard]] DiagnosticCode ErrorCodeToDiagnosticCode(ErrorCode code) noexcept;

/// Source span anchored to a file, 1-based line/column, and highlight length.
struct DiagnosticSpan {
  uint32_t file_id = 0;   ///< 1-based `SourceManager` file ID (`0` = unknown).
  std::string file_path;  ///< Optional resolved path (takes precedence if non-empty).
  uint32_t line = 0;      ///< 1-based start line (`0` = unknown).
  uint32_t column = 0;    ///< 1-based start column (`0` = unknown).
  uint32_t length = 1;    ///< Highlight span length in characters (>= 1).
  uint32_t end_line = 0;  ///< Optional 1-based end line (`0` = same as `line`).
  uint32_t end_column = 0;
  std::string label;  ///< Optional inline note printed beside the caret.

  [[nodiscard]] bool IsKnown() const noexcept {
    return (file_id != 0 || !file_path.empty()) && line != 0;
  }

  [[nodiscard]] static DiagnosticSpan FromSourceLoc(SourceLoc loc, uint32_t len = 1,
                                                    std::string lbl = {}) {
    return DiagnosticSpan{
        .file_id = loc.file,
        .file_path = {},
        .line = loc.line,
        .column = loc.column > 0 ? loc.column : 1u,
        .length = len > 0 ? len : 1u,
        .end_line = 0,
        .end_column = 0,
        .label = std::move(lbl),
    };
  }
};

/// Secondary note or macro-expansion backtrace frame attached to a `Diagnostic`.
struct DiagnosticNote {
  std::string message;
  DiagnosticSpan span;
};

/// Single macro expansion frame used to construct a macro-expansion note stack.
struct MacroExpansionFrame {
  std::string macro_name;
  DiagnosticSpan call_site;
  DiagnosticSpan def_site;
};

/// Full structured compiler/CLI diagnostic.
struct Diagnostic {
  DiagnosticSeverity severity = DiagnosticSeverity::kError;
  DiagnosticCode code = DiagnosticCode::kParseUnexpectedToken;
  std::string message;
  DiagnosticSpan span;
  std::vector<DiagnosticNote> notes;
  std::vector<std::string> suggestions;
  bool promoted_from_warning = false;

  [[nodiscard]] static Diagnostic MakeError(DiagnosticCode code, std::string message,
                                            DiagnosticSpan span = {});
  [[nodiscard]] static Diagnostic MakeWarning(DiagnosticCode code, std::string message,
                                              DiagnosticSpan span = {});
  [[nodiscard]] static Diagnostic FromError(const Error& err, uint32_t span_len = 1);

  [[nodiscard]] Diagnostic WithNote(std::string note_msg, DiagnosticSpan note_span = {}) &&;
  [[nodiscard]] Diagnostic WithSuggestions(std::vector<std::string> hints) &&;
  void AttachMacroStack(std::span<const MacroExpansionFrame> frames);
};

/// Filter configuration implementing `-Werror` and `-Wno-<id>` flags.
struct DiagnosticFilter {
  bool warnings_as_errors = false;
  std::vector<std::string> suppressed_warnings;

  void AddSuppress(std::string id);
  [[nodiscard]] bool IsSuppressed(DiagnosticCode code) const noexcept;
};

/// Output serialization format selected by `--diag-format=human|json|sarif`.
enum class DiagnosticFormat : uint8_t {
  kHuman = 0,
  kJson = 1,
  kSarif = 2,
};

/// Parses `"human"`, `"json"`, or `"sarif"` (case-insensitive).
[[nodiscard]] std::optional<DiagnosticFormat> ParseDiagnosticFormat(std::string_view text) noexcept;

/// Callback adapter supplying file paths and 1-based source lines without coupling
/// `svpp_base` to `svpp_lang::SourceManager`.
struct SourceLookup {
  std::function<std::string_view(uint32_t file_id)> file_path;
  std::function<std::string_view(uint32_t file_id, uint32_t line)> line_text;
};

/// Collects multiple diagnostics across compilation stages with `-Werror`/`-Wno-<id>` filtering.
class DiagnosticBag {
 public:
  DiagnosticBag() = default;
  explicit DiagnosticBag(DiagnosticFilter filter) : filter_(std::move(filter)) {}

  void SetFilter(DiagnosticFilter filter) { filter_ = std::move(filter); }
  [[nodiscard]] const DiagnosticFilter& Filter() const noexcept { return filter_; }

  void SetMaxErrors(size_t max_errors) noexcept { max_errors_ = max_errors; }
  [[nodiscard]] size_t MaxErrors() const noexcept { return max_errors_; }

  void Emit(Diagnostic diag);
  void EmitError(DiagnosticCode code, std::string message, DiagnosticSpan span = {},
                 std::vector<std::string> suggestions = {});
  void EmitWarning(DiagnosticCode code, std::string message, DiagnosticSpan span = {},
                   std::vector<std::string> suggestions = {});
  void MergeFrom(const DiagnosticBag& other);

  [[nodiscard]] bool HasErrors() const noexcept { return error_count_ > 0; }
  [[nodiscard]] size_t ErrorCount() const noexcept { return error_count_; }
  [[nodiscard]] size_t WarningCount() const noexcept { return warning_count_; }
  [[nodiscard]] size_t SuppressedCount() const noexcept { return suppressed_count_; }
  [[nodiscard]] size_t Size() const noexcept { return diagnostics_.size(); }
  [[nodiscard]] bool Empty() const noexcept { return diagnostics_.empty(); }
  [[nodiscard]] bool Truncated() const noexcept { return truncated_; }

  [[nodiscard]] const std::vector<Diagnostic>& Diagnostics() const noexcept { return diagnostics_; }
  [[nodiscard]] std::vector<Diagnostic>& MutableDiagnostics() noexcept { return diagnostics_; }
  void Clear() noexcept;

  /// Resolves the frozen CLI exit code (`0..5`) for all collected diagnostics.
  [[nodiscard]] ExitCode DetermineExitCode() const noexcept;

  /// Converts the first collected error into a legacy `svpp::Error`.
  [[nodiscard]] Error FirstError() const;

 private:
  std::vector<Diagnostic> diagnostics_;
  DiagnosticFilter filter_;
  size_t max_errors_ = 100;
  size_t error_count_ = 0;
  size_t warning_count_ = 0;
  size_t suppressed_count_ = 0;
  bool truncated_ = false;
};

/// Renders diagnostics in human-readable compiler format with source snippets and `~~~^` carets.
[[nodiscard]] std::string RenderHuman(const DiagnosticBag& bag, const SourceLookup& src = {},
                                      bool use_color = false);

/// Renders diagnostics as structured JSON (`svpp.diagnostics/1`).
[[nodiscard]] std::string RenderJson(const DiagnosticBag& bag, const SourceLookup& src = {});

/// Renders diagnostics as OASIS SARIF v2.1.0 JSON for CI / IDE code scanning.
[[nodiscard]] std::string RenderSarif(const DiagnosticBag& bag, const SourceLookup& src = {},
                                      std::string_view tool_version = "1.0.0");

}  // namespace svpp
