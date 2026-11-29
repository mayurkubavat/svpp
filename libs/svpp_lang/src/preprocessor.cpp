#include "svpp/lang/preprocessor.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <utility>

#include "preprocessor_internal.hpp"
#include "svpp/lang/lexer.hpp"

namespace svpp::lang {

using pp_detail::IsIdentCont;
using pp_detail::IsIdentStart;
using pp_detail::ReadLogicalLine;
using pp_detail::SkipSpacesNoNewline;
using pp_detail::Trim;

namespace {

bool IsSvOnlyKeyword(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwInterface:
    case TokenKind::kKwEndinterface:
    case TokenKind::kKwModport:
    case TokenKind::kKwClocking:
    case TokenKind::kKwEndclocking:
    case TokenKind::kKwPackage:
    case TokenKind::kKwEndpackage:
    case TokenKind::kKwProgram:
    case TokenKind::kKwEndprogram:
    case TokenKind::kKwClass:
    case TokenKind::kKwEndclass:
    case TokenKind::kKwExtends:
    case TokenKind::kKwVirtual:
    case TokenKind::kKwPure:
    case TokenKind::kKwExtern:
    case TokenKind::kKwNew:
    case TokenKind::kKwSuper:
    case TokenKind::kKwThis:
    case TokenKind::kKwNull:
    case TokenKind::kKwImport:
    case TokenKind::kKwExport:
    case TokenKind::kKwContext:
    case TokenKind::kKwTypedef:
    case TokenKind::kKwStruct:
    case TokenKind::kKwUnion:
    case TokenKind::kKwEnum:
    case TokenKind::kKwPacked:
    case TokenKind::kKwTagged:
    case TokenKind::kKwMatches:
    case TokenKind::kKwRef:
    case TokenKind::kKwConst:
    case TokenKind::kKwStatic:
    case TokenKind::kKwLocal:
    case TokenKind::kKwProtected:
    case TokenKind::kKwLogic:
    case TokenKind::kKwBit:
    case TokenKind::kKwInt:
    case TokenKind::kKwShortint:
    case TokenKind::kKwLongint:
    case TokenKind::kKwByte:
    case TokenKind::kKwShortreal:
    case TokenKind::kKwString:
    case TokenKind::kKwChandle:
    case TokenKind::kKwVoid:
    case TokenKind::kKwVar:
    case TokenKind::kKwType:
    case TokenKind::kKwFinal:
    case TokenKind::kKwAlwaysComb:
    case TokenKind::kKwAlwaysFf:
    case TokenKind::kKwAlwaysLatch:
    case TokenKind::kKwJoinAny:
    case TokenKind::kKwJoinNone:
    case TokenKind::kKwUnique:
    case TokenKind::kKwUnique0:
    case TokenKind::kKwPriority:
    case TokenKind::kKwInside:
    case TokenKind::kKwForeach:
    case TokenKind::kKwDo:
    case TokenKind::kKwReturn:
    case TokenKind::kKwBreak:
    case TokenKind::kKwContinue:
    case TokenKind::kKwIff:
    case TokenKind::kKwWith:
    case TokenKind::kKwAssert:
    case TokenKind::kKwAssume:
    case TokenKind::kKwCover:
    case TokenKind::kKwProperty:
    case TokenKind::kKwEndproperty:
    case TokenKind::kKwSequence:
    case TokenKind::kKwEndsequence:
    case TokenKind::kKwRand:
    case TokenKind::kKwRandc:
    case TokenKind::kKwConstraint:
    case TokenKind::kKwCovergroup:
    case TokenKind::kKwEndgroup:
    case TokenKind::kKwCoverpoint:
    case TokenKind::kKwCross:
      return true;
    default:
      return false;
  }
}

bool ValidateLineDirective(std::string_view raw) noexcept {
  const std::string_view s = Trim(raw);
  if (s.empty()) {
    return false;
  }
  size_t i = 0;
  // Positive integer line number (digits only, >= 1).
  if (std::isdigit(static_cast<unsigned char>(s[i])) == 0) {
    return false;
  }
  uint64_t line_num = 0;
  while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) != 0) {
    line_num = line_num * 10u + static_cast<uint64_t>(s[i] - '0');
    ++i;
  }
  if (line_num == 0 || i >= s.size() || std::isspace(static_cast<unsigned char>(s[i])) == 0) {
    return false;
  }
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
    ++i;
  }
  // Filename must be a double-quoted string literal.
  if (i >= s.size() || s[i] != '"') {
    return false;
  }
  ++i;
  while (i < s.size() && s[i] != '"') {
    if (s[i] == '\\' && i + 1 < s.size()) {
      i += 2;
    } else {
      ++i;
    }
  }
  if (i >= s.size() || s[i] != '"') {
    return false;
  }
  ++i;
  if (i >= s.size() || std::isspace(static_cast<unsigned char>(s[i])) == 0) {
    return false;
  }
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
    ++i;
  }
  // Level must be exactly 0, 1, or 2.
  if (i >= s.size() || (s[i] != '0' && s[i] != '1' && s[i] != '2')) {
    return false;
  }
  ++i;
  return Trim(s.substr(i)).empty();
}

bool IsBaseSpecChar(char c) noexcept {
  return c == 'b' || c == 'B' || c == 'o' || c == 'O' || c == 'd' || c == 'D' || c == 'h' ||
         c == 'H';
}

bool IsBasedDigitStr(std::string_view s) noexcept {
  if (s.empty()) {
    return false;
  }
  for (const char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
                    c == '_' || c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?';
    if (!ok) {
      return false;
    }
  }
  return true;
}

/// Detects a dangling sized/unsized based-literal prefix right before a macro invocation
/// (e.g. `32'h`BOOT_ADDR`, `'h`MASK`, or `16'h00`LOW_MASK`, IEEE 1800-2023 §22.5.1).
/// Returns the start index within `text` of the prefix, or `pos` if none.
size_t FindDanglingBasedPrefix(std::string_view text, size_t chunk_start, size_t pos) noexcept {
  auto is_based_digit = [](char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return std::isxdigit(u) != 0 || c == '_' || c == 'x' || c == 'X' || c == 'z' || c == 'Z' ||
           c == '?';
  };
  size_t p = pos;
  const bool had_ws = (p > chunk_start && (text[p - 1] == ' ' || text[p - 1] == '\t'));
  if (had_ws) {
    while (p > chunk_start && (text[p - 1] == ' ' || text[p - 1] == '\t')) {
      --p;
    }
  } else {
    // Allow partial literal digits immediately adjacent to `` `MACRO `` (e.g. `16'h00`LOW_MASK`).
    while (p > chunk_start && is_based_digit(text[p - 1])) {
      // Stop if we've reached the base specifier immediately after `'` or `'s`.
      if (IsBaseSpecChar(text[p - 1])) {
        size_t q = p - 1;
        if (q > chunk_start && (text[q - 1] == 's' || text[q - 1] == 'S')) {
          --q;
        }
        if (q > chunk_start && text[q - 1] == '\'') {
          break;
        }
      }
      --p;
    }
    while (p > chunk_start && (text[p - 1] == ' ' || text[p - 1] == '\t')) {
      --p;
    }
  }
  if (p <= chunk_start || !IsBaseSpecChar(text[p - 1])) {
    return pos;
  }
  --p;
  if (p > chunk_start && (text[p - 1] == 's' || text[p - 1] == 'S')) {
    --p;
  }
  if (p <= chunk_start || text[p - 1] != '\'') {
    return pos;
  }
  --p;
  // Optional whitespace and decimal width digits preceding `'`.
  size_t w = p;
  while (w > chunk_start && (text[w - 1] == ' ' || text[w - 1] == '\t')) {
    --w;
  }
  size_t d = w;
  while (d > chunk_start &&
         (std::isdigit(static_cast<unsigned char>(text[d - 1])) != 0 || text[d - 1] == '_')) {
    --d;
  }
  if (d < w && (d == chunk_start || !IsIdentCont(text[d - 1]))) {
    return d;
  }
  return p;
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
  legacy_verilog_kw_stack_.clear();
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
    if (!legacy_verilog_kw_stack_.empty() && legacy_verilog_kw_stack_.back()) {
      for (Token& t : toks) {
        if (IsSvOnlyKeyword(t.kind)) {
          t.kind = TokenKind::kIdent;
        }
      }
    }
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
          if (slice[scan] == '(' && scan + 1 < slice.size() && slice[scan + 1] == '*') {
            size_t look = scan + 2;
            while (look < slice.size() &&
                   std::isspace(static_cast<unsigned char>(slice[look])) != 0) {
              ++look;
            }
            if (look < slice.size() && slice[look] != ')') {
              scan += 2;
              cur_col += 2;
              bool in_str = false;
              while (scan + 1 < slice.size()) {
                if (in_str) {
                  if (slice[scan] == '\\' && scan + 1 < slice.size()) {
                    scan += 2;
                    cur_col += 2;
                    continue;
                  }
                  if (slice[scan] == '"') {
                    in_str = false;
                  }
                  if (slice[scan] == '\n') {
                    ++cur_line;
                    cur_col = 1;
                  } else {
                    ++cur_col;
                  }
                  ++scan;
                  continue;
                }
                if (slice[scan] == '"') {
                  in_str = true;
                  ++scan;
                  ++cur_col;
                  continue;
                }
                if (slice[scan] == '*' && slice[scan + 1] == ')') {
                  scan += 2;
                  cur_col += 2;
                  break;
                }
                if (slice[scan] == '\n') {
                  ++cur_line;
                  cur_col = 1;
                } else {
                  ++cur_col;
                }
                ++scan;
              }
              continue;
            }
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
      const size_t prefix_start =
          IsActive() ? FindDanglingBasedPrefix(text, chunk_start, pos) : pos;
      if (prefix_start < pos) {
        SVPP_RETURN_IF_ERROR(flush_chunk(prefix_start));
        const std::string_view raw_prefix = text.substr(prefix_start, pos - prefix_start);
        const SourceLoc prefix_loc =
            (macro_depth == 0 && file_id != 0)
                ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(prefix_start),
                                     exp_file, exp_line)
                : macro_def_loc;
        std::vector<Token> macro_toks;
        SVPP_RETURN_IF_ERROR(HandleDirective(text, pos, file_id, base_offset, include_depth,
                                             macro_depth, exp_file, exp_line, macro_def_loc,
                                             macro_toks));
        size_t consumed = 0;
        std::string digits;
        while (consumed < macro_toks.size() &&
               (macro_toks[consumed].Is(TokenKind::kIntLiteral) ||
                macro_toks[consumed].Is(TokenKind::kIdent)) &&
               IsBasedDigitStr(macro_toks[consumed].text)) {
          digits += macro_toks[consumed].text;
          ++consumed;
        }
        if (consumed > 0) {
          std::string combined;
          combined.reserve(raw_prefix.size() + digits.size());
          for (const char pc : raw_prefix) {
            if (pc != ' ' && pc != '\t') {
              combined.push_back(pc);
            }
          }
          combined += digits;
          out.push_back(Token{
              .kind = TokenKind::kIntLiteral,
              .text = std::move(combined),
              .loc = prefix_loc,
              .expansion_id = current_expansion_id_,
          });
          for (size_t k = consumed; k < macro_toks.size(); ++k) {
            out.push_back(std::move(macro_toks[k]));
          }
        } else {
          // Fallback: lex the prefix normally so diagnostics report cleanly.
          chunk_start = prefix_start;
          SVPP_RETURN_IF_ERROR(flush_chunk(prefix_start + raw_prefix.size()));
          for (Token& mt : macro_toks) {
            out.push_back(std::move(mt));
          }
        }
      } else {
        SVPP_RETURN_IF_ERROR(flush_chunk(pos));
        SVPP_RETURN_IF_ERROR(HandleDirective(text, pos, file_id, base_offset, include_depth,
                                             macro_depth, exp_file, exp_line, macro_def_loc, out));
      }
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
  if (name == "line") {
    const std::string rest = ReadLogicalLine(text, pos);
    if (!ValidateLineDirective(rest)) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "invalid `line directive (expected `line <pos_int> \"<file>\" <0|1|2>)",
                        loc, 5);
    }
    return OkStatus();
  }
  if (name == "pragma") {
    const std::string rest = ReadLogicalLine(text, pos);
    const std::string_view trimmed = Trim(rest);
    if (trimmed.empty() || !IsIdentStart(trimmed[0])) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "expected pragma_name identifier after `pragma", loc, 7);
    }
    return OkStatus();
  }
  if (name == "unconnected_drive") {
    const std::string rest = ReadLogicalLine(text, pos);
    const std::string_view trimmed = Trim(rest);
    if (trimmed != "pull0" && trimmed != "pull1") {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "invalid `unconnected_drive argument (expected pull0 or pull1)", loc, 18);
    }
    return OkStatus();
  }
  if (name == "nounconnected_drive") {
    const std::string rest = ReadLogicalLine(text, pos);
    if (!Trim(rest).empty()) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "`nounconnected_drive takes no arguments", loc, 20);
    }
    return OkStatus();
  }
  if (name == "begin_keywords") {
    const std::string rest = ReadLogicalLine(text, pos);
    const std::string_view trimmed = Trim(rest);
    if (trimmed.size() < 2 || trimmed.front() != '"' || trimmed.back() != '"') {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "expected quoted version string after `begin_keywords", loc, 15);
    }
    const std::string_view ver = trimmed.substr(1, trimmed.size() - 2);
    const bool is_legacy = (ver == "1364-1995" || ver == "1364-2001" ||
                            ver == "1364-2001-noconfig" || ver == "1364-2005");
    const bool is_sv = (ver == "1800-2005" || ver == "1800-2009" || ver == "1800-2012" ||
                        ver == "1800-2017" || ver == "1800-2023");
    if (!is_legacy && !is_sv) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        fmt::format("unsupported `begin_keywords version \"{}\"", ver), loc, 15);
    }
    legacy_verilog_kw_stack_.push_back(is_legacy);
    return OkStatus();
  }
  if (name == "end_keywords") {
    (void)ReadLogicalLine(text, pos);
    if (legacy_verilog_kw_stack_.empty()) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "misplaced `end_keywords without matching `begin_keywords", loc, 13);
    }
    legacy_verilog_kw_stack_.pop_back();
    return OkStatus();
  }
  if (name == "include") {
    SkipSpacesNoNewline(text, pos);
    std::string fname_owned;
    if (pos < text.size() && text[pos] == '`') {
      // IEEE 1800-2023 §22.4 / §22.5.1: `include `MACRO(...) expands macro to string filename.
      std::vector<Token> inc_toks;
      SVPP_RETURN_IF_ERROR(HandleDirective(text, pos, file_id, base_offset, include_depth,
                                           macro_depth, exp_file, exp_line, macro_def_loc,
                                           inc_toks));
      if (inc_toks.size() == 1 && inc_toks[0].Is(TokenKind::kStringLiteral)) {
        fname_owned = inc_toks[0].text;
      } else {
        return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                          "expected \"filename\" after `include", loc, 8);
      }
    } else if (pos < text.size() && (text[pos] == '"' || text[pos] == '<')) {
      const char close = (text[pos] == '"') ? '"' : '>';
      ++pos;
      const size_t fstart = pos;
      while (pos < text.size() && text[pos] != close && text[pos] != '\n') {
        ++pos;
      }
      fname_owned = std::string(text.substr(fstart, pos - fstart));
      if (pos < text.size() && text[pos] == close) {
        ++pos;
      }
    } else {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax, "expected \"filename\" after `include",
                        loc, 8);
    }
    auto inc_fid = sources_.LoadInclude(fname_owned, file_id, loc);
    if (!inc_fid.has_value()) {
      return EmitOrFail(DiagnosticCode::kPpIncludeNotFound, inc_fid.error().message, loc,
                        static_cast<uint32_t>(8 + fname_owned.size()));
    }
    return ProcessFile(*inc_fid, include_depth + 1, out);
  }

  if (name == "__FILE__") {
    const uint32_t eff_fid = (exp_file != 0) ? exp_file : loc.file;
    std::string fpath;
    if (const SourceFile* sf = sources_.GetFile(eff_fid); sf != nullptr) {
      fpath = sf->path;
    }
    out.push_back(Token{
        .kind = TokenKind::kStringLiteral,
        .text = std::move(fpath),
        .loc = loc,
        .expansion_id = current_expansion_id_,
    });
    return OkStatus();
  }
  if (name == "__LINE__") {
    const uint32_t eff_line = (exp_line != 0) ? exp_line : loc.line;
    out.push_back(Token{
        .kind = TokenKind::kIntLiteral,
        .text = std::to_string(eff_line),
        .loc = loc,
        .expansion_id = current_expansion_id_,
    });
    return OkStatus();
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
    while (pos < text.size()) {
      if (std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
        ++pos;
      } else if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
        while (pos < text.size() && text[pos] != '\n') {
          ++pos;
        }
      } else if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
        pos += 2;
        while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
          ++pos;
        }
        pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
      } else {
        break;
      }
    }
    if (pos >= text.size() || text[pos] != '(') {
      return EmitOrFail(DiagnosticCode::kPpMacroArgs,
                        fmt::format("expected '(' after function-like macro '`{}'", name), loc,
                        static_cast<uint32_t>(1 + name.size()));
    }
    ++pos;  // consume '('
    int paren_depth = 1;
    int brace_depth = 0;
    int bracket_depth = 0;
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
      if (ch == '/' && pos < text.size() && text[pos] == '/') {
        ++pos;
        while (pos < text.size() && text[pos] != '\n') {
          ++pos;
        }
        cur.push_back(' ');
        continue;
      }
      if (ch == '/' && pos < text.size() && text[pos] == '*') {
        ++pos;
        while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
          ++pos;
        }
        pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
        cur.push_back(' ');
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
          if (!(def.params.empty() && args.empty() && Trim(cur).empty())) {
            args.emplace_back(Trim(cur));
          }
          break;
        }
        cur.push_back(ch);
      } else if (ch == '{') {
        ++brace_depth;
        cur.push_back(ch);
      } else if (ch == '}') {
        if (brace_depth > 0) {
          --brace_depth;
        }
        cur.push_back(ch);
      } else if (ch == '[') {
        ++bracket_depth;
        cur.push_back(ch);
      } else if (ch == ']') {
        if (bracket_depth > 0) {
          --bracket_depth;
        }
        cur.push_back(ch);
      } else if (ch == ',' && paren_depth == 1 && brace_depth == 0 && bracket_depth == 0) {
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

}  // namespace svpp::lang
