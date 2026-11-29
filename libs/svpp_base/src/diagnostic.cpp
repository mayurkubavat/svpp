#include "svpp/base/diagnostic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <utility>

namespace svpp {

namespace {

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) {
      return false;
    }
  }
  return true;
}

std::string_view ResolveSpanPath(const DiagnosticSpan& span, const SourceLookup& src) {
  if (!span.file_path.empty()) {
    return span.file_path;
  }
  if (span.file_id != 0 && src.file_path) {
    const std::string_view p = src.file_path(span.file_id);
    if (!p.empty()) {
      return p;
    }
  }
  return "<unknown>";
}

std::string_view ResolveSpanLine(const DiagnosticSpan& span, const SourceLookup& src) {
  if (span.file_id != 0 && span.line != 0 && src.line_text) {
    return src.line_text(span.file_id, span.line);
  }
  return {};
}

void AppendSnippet(std::string& out, const DiagnosticSpan& span, const SourceLookup& src,
                   std::string_view caret_color, std::string_view reset_color) {
  const std::string_view line_text = ResolveSpanLine(span, src);
  if (line_text.empty() && span.line == 0) {
    return;
  }
  if (line_text.empty() && !src.line_text) {
    return;
  }
  const std::string line_num = std::to_string(span.line);
  const std::string gutter_pad(line_num.size(), ' ');

  // Expand tabs to single spaces when rendering so caret column matches cleanly.
  std::string display_line;
  display_line.reserve(line_text.size());
  for (char c : line_text) {
    display_line.push_back(c == '\t' ? ' ' : c);
  }

  out += fmt::format(" {} | {}\n", line_num, display_line);

  const uint32_t col = span.column > 0 ? span.column : 1u;
  const auto indent = static_cast<size_t>(col - 1u);
  const auto len = span.length > 0 ? static_cast<size_t>(span.length) : size_t{1};

  std::string underline;
  underline.reserve(len);
  if (len == 1u) {
    underline.push_back('^');
  } else {
    underline.append(len - 1u, '~');
    underline.push_back('^');
  }

  out += fmt::format(" {} | {}{}{}{}", gutter_pad, std::string(indent, ' '), caret_color, underline,
                     reset_color);
  if (!span.label.empty()) {
    out += fmt::format(" {}", span.label);
  }
  out.push_back('\n');
}

}  // namespace

std::string_view DiagnosticSeverityName(DiagnosticSeverity sev) noexcept {
  switch (sev) {
    case DiagnosticSeverity::kError:
      return "error";
    case DiagnosticSeverity::kWarning:
      return "warning";
    case DiagnosticSeverity::kNote:
      return "note";
  }
  return "error";
}

std::string_view DiagnosticCodeId(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kLexUnterminatedString:
      return "E1001";
    case DiagnosticCode::kLexInvalidNumber:
      return "E1002";
    case DiagnosticCode::kLexUnexpectedChar:
      return "E1003";
    case DiagnosticCode::kPpIncludeNotFound:
      return "E1501";
    case DiagnosticCode::kPpIncludeDepth:
      return "E1502";
    case DiagnosticCode::kPpUndefinedMacro:
      return "E1503";
    case DiagnosticCode::kPpMacroDepth:
      return "E1504";
    case DiagnosticCode::kPpMacroArgs:
      return "E1505";
    case DiagnosticCode::kPpDirectiveSyntax:
      return "E1506";
    case DiagnosticCode::kPpConditionalMismatch:
      return "E1507";
    case DiagnosticCode::kPpTimescale:
      return "E1508";
    case DiagnosticCode::kPpRedefinedMacro:
      return "W1501";
    case DiagnosticCode::kParseUnexpectedToken:
      return "E2001";
    case DiagnosticCode::kParseExpectedToken:
      return "E2002";
    case DiagnosticCode::kParseExpectedIdent:
      return "E2003";
    case DiagnosticCode::kParseUnsupportedConstruct:
      return "E2004";
    case DiagnosticCode::kParseInvalidExpr:
      return "E2005";
    case DiagnosticCode::kParseInvalidDecl:
      return "E2006";
    case DiagnosticCode::kElabNoModules:
      return "E3001";
    case DiagnosticCode::kElabUnknownTop:
      return "E3002";
    case DiagnosticCode::kElabUnknownModule:
      return "E3003";
    case DiagnosticCode::kElabUnknownPackage:
      return "E3004";
    case DiagnosticCode::kElabUnknownIdent:
      return "E3005";
    case DiagnosticCode::kElabUnknownSubprogram:
      return "E3006";
    case DiagnosticCode::kElabConstExpr:
      return "E3007";
    case DiagnosticCode::kElabHierarchyDepth:
      return "E3008";
    case DiagnosticCode::kElabGenerateLimit:
      return "E3009";
    case DiagnosticCode::kElabUnsupportedTarget:
      return "E3010";
    case DiagnosticCode::kElabUnknownPort:
      return "E3011";
    case DiagnosticCode::kElabUnknownParam:
      return "E3012";
    case DiagnosticCode::kElabGeneral:
      return "E3099";
    case DiagnosticCode::kWarnUnusedSignal:
      return "W3001";
    case DiagnosticCode::kWarnDuplicatePortConn:
      return "W3002";
    case DiagnosticCode::kWarnEmptyModule:
      return "W3003";
    case DiagnosticCode::kIoError:
      return "E4001";
    case DiagnosticCode::kCliUsage:
      return "E4002";
    case DiagnosticCode::kRuntimeError:
      return "E5001";
    case DiagnosticCode::kWatchdogError:
      return "E5002";
    case DiagnosticCode::kInternalError:
      return "E9001";
    case DiagnosticCode::kNote:
      return "N0001";
  }
  return "E9001";
}

std::string_view DiagnosticCodeSlug(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kLexUnterminatedString:
      return "unterminated-string";
    case DiagnosticCode::kLexInvalidNumber:
      return "invalid-number";
    case DiagnosticCode::kLexUnexpectedChar:
      return "unexpected-char";
    case DiagnosticCode::kPpIncludeNotFound:
      return "include-not-found";
    case DiagnosticCode::kPpIncludeDepth:
      return "include-depth";
    case DiagnosticCode::kPpUndefinedMacro:
      return "undefined-macro";
    case DiagnosticCode::kPpMacroDepth:
      return "macro-depth";
    case DiagnosticCode::kPpMacroArgs:
      return "macro-args";
    case DiagnosticCode::kPpDirectiveSyntax:
      return "directive-syntax";
    case DiagnosticCode::kPpConditionalMismatch:
      return "conditional-mismatch";
    case DiagnosticCode::kPpTimescale:
      return "invalid-timescale";
    case DiagnosticCode::kPpRedefinedMacro:
      return "macro-redefined";
    case DiagnosticCode::kParseUnexpectedToken:
      return "unexpected-token";
    case DiagnosticCode::kParseExpectedToken:
      return "expected-token";
    case DiagnosticCode::kParseExpectedIdent:
      return "expected-identifier";
    case DiagnosticCode::kParseUnsupportedConstruct:
      return "unsupported-construct";
    case DiagnosticCode::kParseInvalidExpr:
      return "invalid-expr";
    case DiagnosticCode::kParseInvalidDecl:
      return "invalid-decl";
    case DiagnosticCode::kElabNoModules:
      return "no-modules";
    case DiagnosticCode::kElabUnknownTop:
      return "unknown-top";
    case DiagnosticCode::kElabUnknownModule:
      return "unknown-module";
    case DiagnosticCode::kElabUnknownPackage:
      return "unknown-package";
    case DiagnosticCode::kElabUnknownIdent:
      return "unknown-identifier";
    case DiagnosticCode::kElabUnknownSubprogram:
      return "unknown-subprogram";
    case DiagnosticCode::kElabConstExpr:
      return "const-expr";
    case DiagnosticCode::kElabHierarchyDepth:
      return "hierarchy-depth";
    case DiagnosticCode::kElabGenerateLimit:
      return "generate-limit";
    case DiagnosticCode::kElabUnsupportedTarget:
      return "unsupported-target";
    case DiagnosticCode::kElabUnknownPort:
      return "unknown-port";
    case DiagnosticCode::kElabUnknownParam:
      return "unknown-param";
    case DiagnosticCode::kElabGeneral:
      return "elaboration";
    case DiagnosticCode::kWarnUnusedSignal:
      return "unused-signal";
    case DiagnosticCode::kWarnDuplicatePortConn:
      return "duplicate-port-connection";
    case DiagnosticCode::kWarnEmptyModule:
      return "empty-module";
    case DiagnosticCode::kIoError:
      return "io-error";
    case DiagnosticCode::kCliUsage:
      return "cli-usage";
    case DiagnosticCode::kRuntimeError:
      return "runtime-error";
    case DiagnosticCode::kWatchdogError:
      return "watchdog-error";
    case DiagnosticCode::kInternalError:
      return "internal-error";
    case DiagnosticCode::kNote:
      return "note";
  }
  return "internal-error";
}

ErrorCode DiagnosticCodeToErrorCode(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kLexUnterminatedString:
    case DiagnosticCode::kLexInvalidNumber:
    case DiagnosticCode::kLexUnexpectedChar:
    case DiagnosticCode::kPpIncludeNotFound:
    case DiagnosticCode::kPpIncludeDepth:
    case DiagnosticCode::kPpUndefinedMacro:
    case DiagnosticCode::kPpMacroDepth:
    case DiagnosticCode::kPpMacroArgs:
    case DiagnosticCode::kPpDirectiveSyntax:
    case DiagnosticCode::kPpConditionalMismatch:
    case DiagnosticCode::kPpTimescale:
    case DiagnosticCode::kPpRedefinedMacro:
    case DiagnosticCode::kParseUnexpectedToken:
    case DiagnosticCode::kParseExpectedToken:
    case DiagnosticCode::kParseExpectedIdent:
    case DiagnosticCode::kParseInvalidExpr:
    case DiagnosticCode::kParseInvalidDecl:
      return ErrorCode::kCompile;
    case DiagnosticCode::kParseUnsupportedConstruct:
      return ErrorCode::kUnsupportedConstruct;
    case DiagnosticCode::kElabNoModules:
    case DiagnosticCode::kElabUnknownTop:
    case DiagnosticCode::kElabUnknownModule:
    case DiagnosticCode::kElabUnknownPackage:
    case DiagnosticCode::kElabUnknownIdent:
    case DiagnosticCode::kElabUnknownSubprogram:
    case DiagnosticCode::kElabConstExpr:
    case DiagnosticCode::kElabHierarchyDepth:
    case DiagnosticCode::kElabGenerateLimit:
    case DiagnosticCode::kElabUnsupportedTarget:
    case DiagnosticCode::kElabUnknownPort:
    case DiagnosticCode::kElabUnknownParam:
    case DiagnosticCode::kElabGeneral:
    case DiagnosticCode::kWarnUnusedSignal:
    case DiagnosticCode::kWarnDuplicatePortConn:
    case DiagnosticCode::kWarnEmptyModule:
      return ErrorCode::kElaboration;
    case DiagnosticCode::kIoError:
      return ErrorCode::kIo;
    case DiagnosticCode::kCliUsage:
      return ErrorCode::kInvalidOption;
    case DiagnosticCode::kRuntimeError:
      return ErrorCode::kRuntime;
    case DiagnosticCode::kWatchdogError:
      return ErrorCode::kTimeLimit;
    case DiagnosticCode::kInternalError:
    case DiagnosticCode::kNote:
      return ErrorCode::kInternal;
  }
  return ErrorCode::kInternal;
}

DiagnosticCode ErrorCodeToDiagnosticCode(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kIo:
      return DiagnosticCode::kIoError;
    case ErrorCode::kInvalidOption:
    case ErrorCode::kSignalNotFound:
    case ErrorCode::kScopeNotFound:
    case ErrorCode::kInvalidWidth:
      return DiagnosticCode::kCliUsage;
    case ErrorCode::kCompile:
      return DiagnosticCode::kParseUnexpectedToken;
    case ErrorCode::kElaboration:
      return DiagnosticCode::kElabGeneral;
    case ErrorCode::kUnsupportedConstruct:
      return DiagnosticCode::kParseUnsupportedConstruct;
    case ErrorCode::kRuntime:
      return DiagnosticCode::kRuntimeError;
    case ErrorCode::kTimeLimit:
    case ErrorCode::kMemoryBudgetExceeded:
    case ErrorCode::kWatchdogTimeout:
    case ErrorCode::kResourceLimit:
      return DiagnosticCode::kWatchdogError;
    case ErrorCode::kInternal:
      return DiagnosticCode::kInternalError;
  }
  return DiagnosticCode::kInternalError;
}

Diagnostic Diagnostic::MakeError(DiagnosticCode code, std::string message, DiagnosticSpan span) {
  return Diagnostic{
      .severity = DiagnosticSeverity::kError,
      .code = code,
      .message = std::move(message),
      .span = std::move(span),
      .notes = {},
      .suggestions = {},
      .promoted_from_warning = false,
  };
}

Diagnostic Diagnostic::MakeWarning(DiagnosticCode code, std::string message, DiagnosticSpan span) {
  return Diagnostic{
      .severity = DiagnosticSeverity::kWarning,
      .code = code,
      .message = std::move(message),
      .span = std::move(span),
      .notes = {},
      .suggestions = {},
      .promoted_from_warning = false,
  };
}

Diagnostic Diagnostic::FromError(const Error& err, uint32_t span_len) {
  Diagnostic d = MakeError(ErrorCodeToDiagnosticCode(err.code), err.message,
                           DiagnosticSpan::FromSourceLoc(err.loc, span_len));
  d.suggestions = err.suggestions;
  return d;
}

Diagnostic Diagnostic::WithNote(std::string note_msg, DiagnosticSpan note_span) && {
  notes.push_back(DiagnosticNote{.message = std::move(note_msg), .span = std::move(note_span)});
  return std::move(*this);
}

Diagnostic Diagnostic::WithSuggestions(std::vector<std::string> hints) && {
  suggestions = std::move(hints);
  return std::move(*this);
}

void Diagnostic::AttachMacroStack(std::span<const MacroExpansionFrame> frames) {
  for (const MacroExpansionFrame& f : frames) {
    notes.push_back(DiagnosticNote{
        .message = fmt::format("in expansion of macro '{}'", f.macro_name),
        .span = f.call_site,
    });
    if (f.def_site.IsKnown()) {
      notes.push_back(DiagnosticNote{
          .message = fmt::format("macro '{}' defined here", f.macro_name),
          .span = f.def_site,
      });
    }
  }
}

void DiagnosticFilter::AddSuppress(std::string id) {
  if (!id.empty()) {
    suppressed_warnings.push_back(std::move(id));
  }
}

bool DiagnosticFilter::IsSuppressed(DiagnosticCode code) const noexcept {
  const std::string_view cid = DiagnosticCodeId(code);
  const std::string_view slug = DiagnosticCodeSlug(code);
  for (const std::string& raw : suppressed_warnings) {
    if (EqualsIgnoreCase(raw, "all") || EqualsIgnoreCase(raw, cid) || EqualsIgnoreCase(raw, slug)) {
      return true;
    }
  }
  return false;
}

std::optional<DiagnosticFormat> ParseDiagnosticFormat(std::string_view text) noexcept {
  if (EqualsIgnoreCase(text, "human")) {
    return DiagnosticFormat::kHuman;
  }
  if (EqualsIgnoreCase(text, "json")) {
    return DiagnosticFormat::kJson;
  }
  if (EqualsIgnoreCase(text, "sarif")) {
    return DiagnosticFormat::kSarif;
  }
  return std::nullopt;
}

void DiagnosticBag::Emit(Diagnostic diag) {
  if (diag.severity == DiagnosticSeverity::kWarning) {
    if (filter_.IsSuppressed(diag.code)) {
      ++suppressed_count_;
      return;
    }
    if (filter_.warnings_as_errors) {
      diag.severity = DiagnosticSeverity::kError;
      diag.promoted_from_warning = true;
    }
  }

  if (diag.severity == DiagnosticSeverity::kError) {
    if (max_errors_ > 0 && error_count_ >= max_errors_) {
      if (!truncated_) {
        truncated_ = true;
        diagnostics_.push_back(Diagnostic{
            .severity = DiagnosticSeverity::kNote,
            .code = DiagnosticCode::kNote,
            .message = fmt::format("too many errors emitted (limit {}); stopping diagnostics",
                                   max_errors_),
            .span = {},
            .notes = {},
            .suggestions = {},
            .promoted_from_warning = false,
        });
      }
      return;
    }
    ++error_count_;
  } else if (diag.severity == DiagnosticSeverity::kWarning) {
    ++warning_count_;
  }

  diagnostics_.push_back(std::move(diag));
}

void DiagnosticBag::EmitError(DiagnosticCode code, std::string message, DiagnosticSpan span,
                              std::vector<std::string> suggestions) {
  Diagnostic d = Diagnostic::MakeError(code, std::move(message), std::move(span));
  d.suggestions = std::move(suggestions);
  Emit(std::move(d));
}

void DiagnosticBag::EmitWarning(DiagnosticCode code, std::string message, DiagnosticSpan span,
                                std::vector<std::string> suggestions) {
  Diagnostic d = Diagnostic::MakeWarning(code, std::move(message), std::move(span));
  d.suggestions = std::move(suggestions);
  Emit(std::move(d));
}

void DiagnosticBag::MergeFrom(const DiagnosticBag& other) {
  for (const Diagnostic& d : other.diagnostics_) {
    Emit(d);
  }
}

void DiagnosticBag::Clear() noexcept {
  diagnostics_.clear();
  error_count_ = 0;
  warning_count_ = 0;
  suppressed_count_ = 0;
  truncated_ = false;
}

ExitCode DiagnosticBag::DetermineExitCode() const noexcept {
  if (!HasErrors()) {
    return ExitCode::kOk;
  }
  bool saw_unsupported = false;
  bool saw_usage_io = false;
  bool saw_watchdog = false;
  bool saw_runtime = false;
  for (const Diagnostic& d : diagnostics_) {
    if (d.severity != DiagnosticSeverity::kError) {
      continue;
    }
    if (d.code == DiagnosticCode::kParseUnsupportedConstruct) {
      saw_unsupported = true;
    } else if (d.code == DiagnosticCode::kIoError || d.code == DiagnosticCode::kCliUsage) {
      saw_usage_io = true;
    } else if (d.code == DiagnosticCode::kWatchdogError ||
               d.code == DiagnosticCode::kInternalError) {
      saw_watchdog = true;
    } else if (d.code == DiagnosticCode::kRuntimeError) {
      saw_runtime = true;
    }
  }
  if (saw_unsupported) {
    return ExitCode::kUnsupported;
  }
  if (saw_usage_io) {
    return ExitCode::kUsage;
  }
  if (saw_watchdog) {
    return ExitCode::kWatchdog;
  }
  if (saw_runtime) {
    return ExitCode::kRuntime;
  }
  return ExitCode::kCompile;
}

Error DiagnosticBag::FirstError() const {
  const Diagnostic* chosen = nullptr;
  for (const Diagnostic& d : diagnostics_) {
    if (d.severity != DiagnosticSeverity::kError) {
      continue;
    }
    if (chosen == nullptr || d.code == DiagnosticCode::kParseUnsupportedConstruct) {
      chosen = &d;
      if (d.code == DiagnosticCode::kParseUnsupportedConstruct) {
        break;
      }
    }
  }
  if (chosen == nullptr) {
    return Error::Make(ErrorCode::kInternal, "no error in diagnostic bag");
  }
  Error e = Error::Make(DiagnosticCodeToErrorCode(chosen->code), chosen->message,
                        SourceLoc{
                            .file = chosen->span.file_id,
                            .line = chosen->span.line,
                            .column = chosen->span.column,
                            .expansion_file = 0,
                            .expansion_line = 0,
                        });
  e.suggestions = chosen->suggestions;
  return e;
}

std::string RenderHuman(const DiagnosticBag& bag, const SourceLookup& src, bool use_color) {
  const std::string_view bold = use_color ? "\033[1m" : "";
  const std::string_view red = use_color ? "\033[1;31m" : "";
  const std::string_view yellow = use_color ? "\033[1;33m" : "";
  const std::string_view cyan = use_color ? "\033[1;36m" : "";
  const std::string_view green = use_color ? "\033[1;32m" : "";
  const std::string_view reset = use_color ? "\033[0m" : "";

  std::string out;
  for (const Diagnostic& d : bag.Diagnostics()) {
    const std::string_view sev_color =
        (d.severity == DiagnosticSeverity::kError)
            ? red
            : ((d.severity == DiagnosticSeverity::kWarning) ? yellow : cyan);

    if (d.span.IsKnown()) {
      out += fmt::format("{}{}:{}:{}:{} ", bold, ResolveSpanPath(d.span, src), d.span.line,
                         d.span.column > 0 ? d.span.column : 1u, reset);
    }

    const std::string_view cid = DiagnosticCodeId(d.code);
    const std::string_view slug = DiagnosticCodeSlug(d.code);
    if (d.severity == DiagnosticSeverity::kNote) {
      out += fmt::format("{}note:{} {}\n", sev_color, reset, d.message);
    } else if (d.promoted_from_warning) {
      out +=
          fmt::format("{}error[{}]:{} {} [-Werror={}]\n", sev_color, cid, reset, d.message, slug);
    } else if (d.severity == DiagnosticSeverity::kWarning) {
      out += fmt::format("{}warning[{}]:{} {} [-W{}]\n", sev_color, cid, reset, d.message, slug);
    } else {
      out += fmt::format("{}error[{}]:{} {}\n", sev_color, cid, reset, d.message);
    }

    if (d.span.IsKnown()) {
      AppendSnippet(out, d.span, src, sev_color, reset);
    }

    if (!d.suggestions.empty()) {
      out += fmt::format("{}help:{} did you mean ", green, reset);
      for (size_t i = 0; i < d.suggestions.size(); ++i) {
        if (i > 0) {
          out += (i + 1 == d.suggestions.size()) ? " or " : ", ";
        }
        out += fmt::format("'{}'", d.suggestions[i]);
      }
      out += "?\n";
    }

    for (const DiagnosticNote& n : d.notes) {
      if (n.span.IsKnown()) {
        out += fmt::format("{}{}:{}:{}:{} {}note:{} {}\n", bold, ResolveSpanPath(n.span, src),
                           n.span.line, n.span.column > 0 ? n.span.column : 1u, reset, cyan, reset,
                           n.message);
        AppendSnippet(out, n.span, src, cyan, reset);
      } else {
        out += fmt::format("{}note:{} {}\n", cyan, reset, n.message);
      }
    }
  }

  if (bag.ErrorCount() > 0 || bag.WarningCount() > 0) {
    if (bag.ErrorCount() > 0 && bag.WarningCount() > 0) {
      out += fmt::format("{} {} and {} {} generated.\n", bag.ErrorCount(),
                         bag.ErrorCount() == 1 ? "error" : "errors", bag.WarningCount(),
                         bag.WarningCount() == 1 ? "warning" : "warnings");
    } else if (bag.ErrorCount() > 0) {
      out += fmt::format("{} {} generated.\n", bag.ErrorCount(),
                         bag.ErrorCount() == 1 ? "error" : "errors");
    } else {
      out += fmt::format("{} {} generated.\n", bag.WarningCount(),
                         bag.WarningCount() == 1 ? "warning" : "warnings");
    }
  }
  return out;
}

}  // namespace svpp
