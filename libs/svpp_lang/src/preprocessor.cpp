#include "svpp/lang/preprocessor.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <utility>

#include "svpp/lang/lexer.hpp"

namespace svpp::lang {

namespace {

bool IsIdentStart(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalpha(uc) != 0 || c == '_';
}

bool IsIdentCont(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '$';
}

void SkipSpacesNoNewline(std::string_view s, size_t& pos) noexcept {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r')) {
    ++pos;
  }
}

std::string ReadLogicalLine(std::string_view s, size_t& pos) {
  std::string line;
  while (pos < s.size()) {
    // Strip `//` comment to end of physical line.
    if (s[pos] == '/' && pos + 1 < s.size() && s[pos + 1] == '/') {
      while (pos < s.size() && s[pos] != '\n') {
        ++pos;
      }
      if (pos < s.size() && s[pos] == '\n') {
        ++pos;
      }
      break;
    }
    // Line continuation `\<newline>` (or `\r\n`).
    if (s[pos] == '\\') {
      if (pos + 1 < s.size() && s[pos + 1] == '\n') {
        pos += 2;
        line.push_back(' ');
        continue;
      }
      if (pos + 2 < s.size() && s[pos + 1] == '\r' && s[pos + 2] == '\n') {
        pos += 3;
        line.push_back(' ');
        continue;
      }
    }
    if (s[pos] == '\n') {
      ++pos;
      break;
    }
    line.push_back(s[pos++]);
  }
  return line;
}

std::string_view Trim(std::string_view sv) noexcept {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
    sv.remove_suffix(1);
  }
  return sv;
}

Result<int32_t> ParseTimeUnitSpec(std::string_view spec, SourceLoc loc) {
  spec = Trim(spec);
  size_t i = 0;
  while (i < spec.size() && std::isdigit(static_cast<unsigned char>(spec[i])) != 0) {
    ++i;
  }
  const std::string_view mag_str = spec.substr(0, i);
  const std::string_view unit_str = Trim(spec.substr(i));

  int32_t mag_exp = 0;
  if (mag_str == "1") {
    mag_exp = 0;
  } else if (mag_str == "10") {
    mag_exp = 1;
  } else if (mag_str == "100") {
    mag_exp = 2;
  } else {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("invalid `timescale magnitude '{}' (expected 1, 10, or 100)", mag_str), loc));
  }

  int32_t base_exp = -9;
  if (unit_str == "s") {
    base_exp = 0;
  } else if (unit_str == "ms") {
    base_exp = -3;
  } else if (unit_str == "us") {
    base_exp = -6;
  } else if (unit_str == "ns") {
    base_exp = -9;
  } else if (unit_str == "ps") {
    base_exp = -12;
  } else if (unit_str == "fs") {
    base_exp = -15;
  } else {
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       fmt::format("invalid `timescale unit '{}'", unit_str), loc));
  }
  return base_exp + mag_exp;
}

}  // namespace

Preprocessor::Preprocessor(SourceManager& sources, PreprocessOptions options)
    : sources_(sources), options_(std::move(options)) {
  for (const auto& [name, val] : options_.initial_defines) {
    Define(name, val);
  }
}

void Preprocessor::Define(std::string name, std::string body) {
  MacroDef def{
      .name = name,
      .function_like = false,
      .params = {},
      .defaults = {},
      .body = std::move(body),
      .def_loc = SourceLoc::Unknown(),
  };
  macros_.insert_or_assign(std::move(name), std::move(def));
}

bool Preprocessor::IsDefined(std::string_view name) const noexcept {
  return macros_.contains(std::string(name));
}

Status Preprocessor::EmitOrFail(DiagnosticCode code, std::string message, SourceLoc loc,
                                uint32_t span_len, std::vector<std::string> suggestions) const {
  if (options_.diagnostics == nullptr) {
    return std::unexpected(Error::Make(DiagnosticCodeToErrorCode(code), std::move(message), loc)
                               .WithSuggestions(std::move(suggestions)));
  }
  Diagnostic d = Diagnostic::MakeError(code, std::move(message), sources_.MakeSpan(loc, span_len));
  d.suggestions = std::move(suggestions);
  sources_.EnrichDiagnostic(d, loc, current_expansion_id_);
  options_.diagnostics->Emit(std::move(d));
  return OkStatus();
}

Result<PreprocessOutput> Preprocessor::PreprocessFiles(const std::vector<uint32_t>& file_ids) {
  PreprocessOutput out;
  cond_stack_.clear();
  current_expansion_id_ = 0;
  active_macros_.clear();
  macro_expansion_count_ = 0;
  macro_limit_reported_ = false;

  for (uint32_t fid : file_ids) {
    SVPP_RETURN_IF_ERROR(ProcessFile(fid, 0, out.tokens));
  }

  if (!cond_stack_.empty()) {
    SVPP_RETURN_IF_ERROR(EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                                    "unterminated `ifdef/`ifndef block (missing `endif)",
                                    cond_stack_.back().loc, 6));
  }

  out.tokens.push_back(Token{
      .kind = TokenKind::kEof,
      .text = {},
      .loc = SourceLoc::Unknown(),
      .at_line_start = true,
  });
  out.timescale = timescale_;
  out.default_nettype = default_nettype_;
  return out;
}

Status Preprocessor::ProcessFile(uint32_t file_id, uint32_t include_depth,
                                 std::vector<Token>& out) {
  if (include_depth > options_.max_include_depth) {
    return EmitOrFail(DiagnosticCode::kPpIncludeDepth,
                      "`include nesting depth exceeded (possible include cycle)",
                      SourceLoc::Unknown(), 8);
  }
  const SourceFile* f = sources_.GetFile(file_id);
  if (f == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, fmt::format("unknown file_id {}", file_id)));
  }
  return ExpandText(f->content, file_id, 0, include_depth, 0, 0, 0, SourceLoc::Unknown(), out);
}

Status Preprocessor::ExpandText(std::string_view text, uint32_t file_id, uint32_t base_offset,
                                uint32_t include_depth, uint32_t macro_depth, uint32_t exp_file,
                                uint32_t exp_line, SourceLoc macro_def_loc,
                                std::vector<Token>& out) {
  size_t pos = 0;
  size_t chunk_start = 0;

  auto flush_chunk = [&](size_t end) -> Status {
    if (!IsActive() || end <= chunk_start) {
      return OkStatus();
    }
    const std::string_view slice = text.substr(chunk_start, end - chunk_start);
    const bool in_macro = (macro_depth > 0);
    const SourceLoc loc =
        (!in_macro && file_id != 0)
            ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(chunk_start),
                                 exp_file, exp_line)
            : SourceLoc{.file = macro_def_loc.file != 0 ? macro_def_loc.file : exp_file,
                        .line = macro_def_loc.line != 0 ? macro_def_loc.line : exp_line,
                        .column = macro_def_loc.column != 0 ? macro_def_loc.column : 1u,
                        .expansion_file = exp_file,
                        .expansion_line = exp_line};

    // When lexing directly from a registered source file with base_offset == 0 and no macro
    // expansion, preserve exact per-token line/col via LexSnippet only for sub-slices or
    // compute exact offsets per token.
    SVPP_ASSIGN_OR_RETURN(std::vector<Token> toks, LexSnippet(slice, loc, options_.diagnostics,
                                                              &sources_, current_expansion_id_));
    if (!in_macro && file_id != 0) {
      // Refine per-token line/col by counting newlines inside `slice` if needed; for exact
      // fidelity on multi-line chunks, scan line starts inside `slice` relative to `loc`.
      uint32_t cur_line = loc.line;
      uint32_t cur_col = loc.column;
      size_t scan = 0;
      for (Token& t : toks) {
        if (t.IsEof()) {
          continue;
        }
        // Advance scan to token text start (skipping whitespace/comments) for accurate line/col.
        while (scan < slice.size()) {
          if (slice[scan] == '/' && scan + 1 < slice.size() && slice[scan + 1] == '/') {
            while (scan < slice.size() && slice[scan] != '\n') {
              ++scan;
              ++cur_col;
            }
            continue;
          }
          if (slice[scan] == '/' && scan + 1 < slice.size() && slice[scan + 1] == '*') {
            scan += 2;
            cur_col += 2;
            while (scan + 1 < slice.size() && (slice[scan] != '*' || slice[scan + 1] != '/')) {
              if (slice[scan] == '\n') {
                ++cur_line;
                cur_col = 1;
              } else {
                ++cur_col;
              }
              ++scan;
            }
            if (scan + 1 < slice.size()) {
              scan += 2;
              cur_col += 2;
            }
            continue;
          }
          if (slice[scan] == '\n') {
            ++scan;
            ++cur_line;
            cur_col = 1;
            continue;
          }
          if (std::isspace(static_cast<unsigned char>(slice[scan])) != 0) {
            ++scan;
            ++cur_col;
            continue;
          }
          break;
        }
        t.loc = SourceLoc{
            .file = file_id,
            .line = cur_line,
            .column = cur_col,
            .expansion_file = exp_file,
            .expansion_line = exp_line,
        };
        // Advance past token bytes (approximately token text length, handling quotes).
        size_t adv = t.text.size();
        if (t.kind == TokenKind::kStringLiteral) {
          if (scan < slice.size() && slice[scan] == '"') {
            ++scan;
            ++cur_col;
            while (scan < slice.size() && slice[scan] != '"') {
              if (slice[scan] == '\\' && scan + 1 < slice.size()) {
                if (slice[scan + 1] == '\n') {
                  ++cur_line;
                  cur_col = 1;
                } else {
                  cur_col += 2;
                }
                scan += 2;
              } else {
                if (slice[scan] == '\n') {
                  ++cur_line;
                  cur_col = 1;
                } else {
                  ++cur_col;
                }
                ++scan;
              }
            }
            if (scan < slice.size()) {
              ++scan;
              ++cur_col;
            }
          }
        } else {
          const size_t step = std::min(adv, slice.size() - scan);
          for (size_t k = 0; k < step; ++k) {
            if (slice[scan + k] == '\n') {
              ++cur_line;
              cur_col = 1;
            } else {
              ++cur_col;
            }
          }
          scan += step;
        }
        t.expansion_id = current_expansion_id_;
        out.push_back(std::move(t));
      }
    } else {
      for (Token& t : toks) {
        if (!t.IsEof()) {
          t.expansion_id = current_expansion_id_;
          out.push_back(std::move(t));
        }
      }
    }
    return OkStatus();
  };

  while (pos < text.size()) {
    const char c = text[pos];
    // Skip comments and string literals without scanning directives inside them.
    if (c == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
      pos += 2;
      while (pos < text.size() && text[pos] != '\n') {
        ++pos;
      }
      continue;
    }
    if (c == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
        ++pos;
      }
      pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
      continue;
    }
    if (c == '"') {
      ++pos;
      while (pos < text.size() && text[pos] != '"') {
        if (text[pos] == '\\' && pos + 1 < text.size()) {
          pos += 2;
        } else {
          ++pos;
        }
      }
      if (pos < text.size()) {
        ++pos;
      }
      continue;
    }
    if (c == '`') {
      SVPP_RETURN_IF_ERROR(flush_chunk(pos));
      SVPP_RETURN_IF_ERROR(HandleDirective(text, pos, file_id, base_offset, include_depth,
                                           macro_depth, exp_file, exp_line, macro_def_loc, out));
      chunk_start = pos;
      continue;
    }
    ++pos;
  }

  return flush_chunk(pos);
}

Status Preprocessor::HandleDirective(std::string_view text, size_t& pos, uint32_t file_id,
                                     uint32_t base_offset, uint32_t include_depth,
                                     uint32_t macro_depth, uint32_t exp_file, uint32_t exp_line,
                                     SourceLoc macro_def_loc, std::vector<Token>& out) {
  const bool in_macro = (macro_depth > 0);
  const SourceLoc loc =
      (!in_macro && file_id != 0)
          ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(pos), exp_file,
                               exp_line)
          : SourceLoc{.file = macro_def_loc.file != 0 ? macro_def_loc.file : exp_file,
                      .line = macro_def_loc.line != 0 ? macro_def_loc.line : exp_line,
                      .column = macro_def_loc.column != 0 ? macro_def_loc.column : 1u,
                      .expansion_file = exp_file,
                      .expansion_line = exp_line};

  ++pos;  // consume '`'
  const size_t name_start = pos;
  while (pos < text.size() && IsIdentCont(text[pos])) {
    ++pos;
  }
  const std::string_view name = text.substr(name_start, pos - name_start);

  // Conditional compilation directives execute even in inactive branches.
  if (name == "ifdef" || name == "ifndef") {
    SkipSpacesNoNewline(text, pos);
    const size_t id_start = pos;
    while (pos < text.size() && IsIdentCont(text[pos])) {
      ++pos;
    }
    const std::string_view macro_name = text.substr(id_start, pos - id_start);
    const bool parent_active = IsActive();
    const bool cond = (name == "ifdef") ? IsDefined(macro_name) : !IsDefined(macro_name);
    cond_stack_.push_back(CondFrame{
        .parent_active = parent_active,
        .any_branch_taken = cond,
        .current_active = parent_active && cond,
        .seen_else = false,
        .loc = loc,
    });
    return OkStatus();
  }
  if (name == "elsif") {
    if (cond_stack_.empty() || cond_stack_.back().seen_else) {
      return EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                        "misplaced `elsif without matching `ifdef", loc, 6);
    }
    SkipSpacesNoNewline(text, pos);
    const size_t id_start = pos;
    while (pos < text.size() && IsIdentCont(text[pos])) {
      ++pos;
    }
    const std::string_view macro_name = text.substr(id_start, pos - id_start);
    CondFrame& top = cond_stack_.back();
    const bool take = top.parent_active && !top.any_branch_taken && IsDefined(macro_name);
    top.current_active = take;
    top.any_branch_taken = top.any_branch_taken || take;
    return OkStatus();
  }
  if (name == "else") {
    if (cond_stack_.empty() || cond_stack_.back().seen_else) {
      return EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                        "misplaced `else without matching `ifdef", loc, 5);
    }
    CondFrame& top = cond_stack_.back();
    top.seen_else = true;
    top.current_active = top.parent_active && !top.any_branch_taken;
    top.any_branch_taken = true;
    return OkStatus();
  }
  if (name == "endif") {
    if (cond_stack_.empty()) {
      return EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                        "misplaced `endif without matching `ifdef", loc, 6);
    }
    cond_stack_.pop_back();
    return OkStatus();
  }

  // Inactive branch: ignore all remaining directives.
  if (!IsActive()) {
    if (name == "define" || name == "include" || name == "timescale" || name == "undef" ||
        name == "default_nettype" || name == "line" || name == "pragma") {
      (void)ReadLogicalLine(text, pos);
    }
    return OkStatus();
  }

  if (name == "define") {
    return ParseDefine(text, pos, loc);
  }
  if (name == "undef") {
    SkipSpacesNoNewline(text, pos);
    const size_t id_start = pos;
    while (pos < text.size() && IsIdentCont(text[pos])) {
      ++pos;
    }
    macros_.erase(std::string(text.substr(id_start, pos - id_start)));
    return OkStatus();
  }
  if (name == "undefineall") {
    macros_.clear();
    return OkStatus();
  }
  if (name == "timescale") {
    return ParseTimescale(text, pos, loc);
  }
  if (name == "default_nettype") {
    const std::string rest = ReadLogicalLine(text, pos);
    default_nettype_ = std::string(Trim(rest));
    return OkStatus();
  }
  if (name == "resetall") {
    default_nettype_ = "wire";
    return OkStatus();
  }
  if (name == "celldefine" || name == "endcelldefine") {
    return OkStatus();
  }
  if (name == "line" || name == "pragma" || name == "begin_keywords" || name == "end_keywords" ||
      name == "nounconnected_drive" || name == "unconnected_drive") {
    (void)ReadLogicalLine(text, pos);
    return OkStatus();
  }
  if (name == "include") {
    SkipSpacesNoNewline(text, pos);
    if (pos >= text.size() || (text[pos] != '"' && text[pos] != '<')) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax, "expected \"filename\" after `include",
                        loc, 8);
    }
    const char close = (text[pos] == '"') ? '"' : '>';
    ++pos;
    const size_t fstart = pos;
    while (pos < text.size() && text[pos] != close && text[pos] != '\n') {
      ++pos;
    }
    const std::string_view fname = text.substr(fstart, pos - fstart);
    if (pos < text.size() && text[pos] == close) {
      ++pos;
    }
    auto inc_fid = sources_.LoadInclude(fname, file_id, loc);
    if (!inc_fid.has_value()) {
      return EmitOrFail(DiagnosticCode::kPpIncludeNotFound, inc_fid.error().message, loc,
                        static_cast<uint32_t>(8 + fname.size()));
    }
    return ProcessFile(*inc_fid, include_depth + 1, out);
  }

  // Macro invocation (`NAME or `NAME(arg1, arg2)).
  const auto it = macros_.find(std::string(name));
  if (it == macros_.end()) {
    std::vector<std::string_view> defined;
    defined.reserve(macros_.size());
    for (const auto& [mname, _] : macros_) {
      defined.push_back(mname);
    }
    return EmitOrFail(DiagnosticCode::kPpUndefinedMacro,
                      fmt::format("undefined preprocessor macro or directive '`{}'", name), loc,
                      static_cast<uint32_t>(1 + name.size()), DidYouMean(name, defined));
  }
  if (std::ranges::find(active_macros_, name) != active_macros_.end()) {
    return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                      fmt::format("recursive macro expansion detected for '`{}'", name), loc,
                      static_cast<uint32_t>(1 + name.size()));
  }
  if (macro_depth >= options_.max_macro_depth) {
    return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                      fmt::format("macro expansion depth exceeded for '`{}'", name), loc,
                      static_cast<uint32_t>(1 + name.size()));
  }
  if (options_.max_macro_expansions > 0 &&
      macro_expansion_count_ >= options_.max_macro_expansions) {
    if (!macro_limit_reported_) {
      macro_limit_reported_ = true;
      return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                        fmt::format("macro expansion limit ({}) exceeded at '`{}'",
                                    options_.max_macro_expansions, name),
                        loc, static_cast<uint32_t>(1 + name.size()));
    }
    return OkStatus();
  }
  ++macro_expansion_count_;

  const MacroDef def = it->second;  // Copy so recursive macros cannot invalidate references.
  std::vector<std::string> args;
  if (def.function_like) {
    SkipSpacesNoNewline(text, pos);
    if (pos >= text.size() || text[pos] != '(') {
      return EmitOrFail(DiagnosticCode::kPpMacroArgs,
                        fmt::format("expected '(' after function-like macro '`{}'", name), loc,
                        static_cast<uint32_t>(1 + name.size()));
    }
    ++pos;  // consume '('
    int paren_depth = 1;
    std::string cur;
    bool in_str = false;
    while (pos < text.size() && paren_depth > 0) {
      const char ch = text[pos++];
      if (in_str) {
        cur.push_back(ch);
        if (ch == '\\' && pos < text.size()) {
          cur.push_back(text[pos++]);
        } else if (ch == '"') {
          in_str = false;
        }
        continue;
      }
      if (ch == '"') {
        in_str = true;
        cur.push_back(ch);
      } else if (ch == '(') {
        ++paren_depth;
        cur.push_back(ch);
      } else if (ch == ')') {
        --paren_depth;
        if (paren_depth == 0) {
          args.emplace_back(Trim(cur));
          break;
        }
        cur.push_back(ch);
      } else if (ch == ',' && paren_depth == 1) {
        args.emplace_back(Trim(cur));
        cur.clear();
      } else {
        cur.push_back(ch);
      }
    }
    if (paren_depth != 0) {
      return EmitOrFail(DiagnosticCode::kPpMacroArgs,
                        fmt::format("unterminated argument list for macro '`{}'", name), loc,
                        static_cast<uint32_t>(1 + name.size()));
    }
  }

  auto expanded = SubstituteMacro(def, args, loc);
  if (!expanded.has_value()) {
    return EmitOrFail(DiagnosticCode::kPpMacroArgs, expanded.error().message, loc,
                      static_cast<uint32_t>(1 + name.size()));
  }
  const uint32_t next_exp_file = (exp_file != 0) ? exp_file : loc.file;
  const uint32_t next_exp_line = (exp_line != 0) ? exp_line : loc.line;
  const uint32_t prev_exp_id = current_expansion_id_;
  current_expansion_id_ = sources_.AddMacroExpansion(def.name, loc, def.def_loc, prev_exp_id);
  active_macros_.push_back(def.name);
  const Status st = ExpandText(*expanded, def.def_loc.file, 0, include_depth, macro_depth + 1,
                               next_exp_file, next_exp_line, def.def_loc, out);
  active_macros_.pop_back();
  current_expansion_id_ = prev_exp_id;
  return st;
}

Status Preprocessor::ParseDefine(std::string_view text, size_t& pos, SourceLoc loc) {
  SkipSpacesNoNewline(text, pos);
  const size_t id_start = pos;
  if (pos >= text.size() || !IsIdentStart(text[pos])) {
    return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax, "expected macro name after `define", loc,
                      7);
  }
  while (pos < text.size() && IsIdentCont(text[pos])) {
    ++pos;
  }
  MacroDef def;
  def.name = std::string(text.substr(id_start, pos - id_start));
  def.def_loc = loc;

  // Function-like macro requires `(` IMMEDIATELY after the name (no whitespace, IEEE 1800 §22.5.1).
  if (pos < text.size() && text[pos] == '(') {
    def.function_like = true;
    ++pos;
    bool closed_params = false;
    while (pos < text.size()) {
      SkipSpacesNoNewline(text, pos);
      if (pos >= text.size() || text[pos] == '\n' || text[pos] == '\r') {
        break;
      }
      if (text[pos] == ')') {
        ++pos;
        closed_params = true;
        break;
      }
      const size_t pstart = pos;
      if (!IsIdentStart(text[pos])) {
        (void)ReadLogicalLine(text, pos);
        return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                          fmt::format("expected parameter name in `define '{}'", def.name), loc,
                          static_cast<uint32_t>(7 + def.name.size()));
      }
      while (pos < text.size() && IsIdentCont(text[pos])) {
        ++pos;
      }
      def.params.emplace_back(text.substr(pstart, pos - pstart));
      SkipSpacesNoNewline(text, pos);
      std::optional<std::string> dflt;
      if (pos < text.size() && text[pos] == '=') {
        ++pos;
        const size_t vstart = pos;
        int depth = 0;
        while (pos < text.size()) {
          if (text[pos] == '\n' || text[pos] == '\r') {
            break;
          }
          if (text[pos] == '(') {
            ++depth;
          } else if (text[pos] == ')') {
            if (depth == 0) {
              break;
            }
            --depth;
          } else if (text[pos] == ',' && depth == 0) {
            break;
          }
          ++pos;
        }
        dflt = std::string(Trim(text.substr(vstart, pos - vstart)));
      }
      def.defaults.push_back(std::move(dflt));
      SkipSpacesNoNewline(text, pos);
      if (pos < text.size() && text[pos] == ',') {
        ++pos;
      } else if (pos < text.size() && text[pos] == ')') {
        ++pos;
        closed_params = true;
        break;
      } else {
        break;
      }
    }
    if (!closed_params) {
      (void)ReadLogicalLine(text, pos);
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        fmt::format("unterminated parameter list in `define '{}'", def.name), loc,
                        static_cast<uint32_t>(7 + def.name.size()));
    }
  }

  SkipSpacesNoNewline(text, pos);
  def.body = std::string(Trim(ReadLogicalLine(text, pos)));
  if (options_.diagnostics != nullptr) {
    if (const auto prev = macros_.find(def.name);
        prev != macros_.end() && prev->second.body != def.body) {
      Diagnostic w = Diagnostic::MakeWarning(
          DiagnosticCode::kPpRedefinedMacro, fmt::format("macro '{}' redefined", def.name),
          sources_.MakeSpan(loc, static_cast<uint32_t>(7 + def.name.size())));
      if (prev->second.def_loc.IsKnown()) {
        w.notes.push_back(DiagnosticNote{
            .message = fmt::format("previous definition of '{}' was here", def.name),
            .span =
                sources_.MakeSpan(prev->second.def_loc, static_cast<uint32_t>(7 + def.name.size())),
        });
      }
      options_.diagnostics->Emit(std::move(w));
    }
  }
  macros_.insert_or_assign(def.name, std::move(def));
  return OkStatus();
}

Status Preprocessor::ParseTimescale(std::string_view text, size_t& pos, SourceLoc loc) {
  const std::string line = ReadLogicalLine(text, pos);
  const size_t slash = line.find('/');
  if (slash == std::string::npos) {
    return EmitOrFail(DiagnosticCode::kPpTimescale, "expected '/' in `timescale directive", loc,
                      10);
  }
  auto unit_exp = ParseTimeUnitSpec(std::string_view(line).substr(0, slash), loc);
  if (!unit_exp.has_value()) {
    return EmitOrFail(DiagnosticCode::kPpTimescale, unit_exp.error().message, loc, 10);
  }
  auto prec_exp = ParseTimeUnitSpec(std::string_view(line).substr(slash + 1), loc);
  if (!prec_exp.has_value()) {
    return EmitOrFail(DiagnosticCode::kPpTimescale, prec_exp.error().message, loc, 10);
  }
  if (*prec_exp > *unit_exp) {
    return EmitOrFail(DiagnosticCode::kPpTimescale,
                      "`timescale precision must not be coarser than time unit", loc, 10);
  }
  timescale_ = Timescale{.unit_exp = *unit_exp, .precision_exp = *prec_exp};
  return OkStatus();
}

Result<std::string> Preprocessor::SubstituteMacro(const MacroDef& def,
                                                  const std::vector<std::string>& args,
                                                  SourceLoc call_loc) const {
  if (!def.function_like) {
    return def.body;
  }

  std::unordered_map<std::string_view, std::string> bindings;
  for (size_t i = 0; i < def.params.size(); ++i) {
    if (i < args.size() && !args[i].empty()) {
      bindings.emplace(def.params[i], args[i]);
    } else if (i < def.defaults.size() && def.defaults[i].has_value()) {
      const std::optional<std::string>& dflt = def.defaults[i];
      if (dflt.has_value()) {
        bindings.emplace(def.params[i], *dflt);
      }
    } else if (i < args.size()) {
      bindings.emplace(def.params[i], "");
    } else {
      return std::unexpected(Error::Make(ErrorCode::kCompile,
                                         fmt::format("macro '`{}' expects {} arguments, got {}",
                                                     def.name, def.params.size(), args.size()),
                                         call_loc));
    }
  }

  // Replace identifier tokens matching parameters, strip ` `` ` token-pasting,
  // and turn `` `" `` into `"` (IEEE 1800 §22.5.1).
  std::string out;
  out.reserve(def.body.size() + 32);
  size_t i = 0;
  const std::string_view body = def.body;
  while (i < body.size()) {
    if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '`') {
      i += 2;
      continue;
    }
    if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '"') {
      out.push_back('"');
      i += 2;
      continue;
    }
    if (IsIdentStart(body[i])) {
      const size_t start = i;
      while (i < body.size() && IsIdentCont(body[i])) {
        ++i;
      }
      const std::string_view word = body.substr(start, i - start);
      if (const auto bit = bindings.find(word); bit != bindings.end()) {
        out += bit->second;
      } else {
        out.append(word);
      }
      if (options_.max_expanded_bytes > 0 && out.size() > options_.max_expanded_bytes) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        fmt::format("expanded macro '`{}' exceeds {} bytes limit", def.name,
                                    options_.max_expanded_bytes),
                        call_loc));
      }
      continue;
    }
    out.push_back(body[i++]);
    if (options_.max_expanded_bytes > 0 && out.size() > options_.max_expanded_bytes) {
      return std::unexpected(Error::Make(ErrorCode::kCompile,
                                         fmt::format("expanded macro '`{}' exceeds {} bytes limit",
                                                     def.name, options_.max_expanded_bytes),
                                         call_loc));
    }
  }
  return out;
}

}  // namespace svpp::lang
