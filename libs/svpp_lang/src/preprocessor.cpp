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

Result<PreprocessOutput> Preprocessor::PreprocessFiles(const std::vector<uint32_t>& file_ids) {
  PreprocessOutput out;
  cond_stack_.clear();

  for (uint32_t fid : file_ids) {
    SVPP_RETURN_IF_ERROR(ProcessFile(fid, 0, out.tokens));
  }

  if (!cond_stack_.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       "unterminated `ifdef/`ifndef block (missing `endif)",
                                       cond_stack_.back().loc));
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
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       "`include nesting depth exceeded (possible include cycle)"));
  }
  const SourceFile* f = sources_.GetFile(file_id);
  if (f == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, fmt::format("unknown file_id {}", file_id)));
  }
  return ExpandText(f->content, file_id, 0, include_depth, 0, 0, 0, out);
}

Status Preprocessor::ExpandText(std::string_view text, uint32_t file_id, uint32_t base_offset,
                                uint32_t include_depth, uint32_t macro_depth, uint32_t exp_file,
                                uint32_t exp_line, std::vector<Token>& out) {
  size_t pos = 0;
  size_t chunk_start = 0;

  auto flush_chunk = [&](size_t end) -> Status {
    if (!IsActive() || end <= chunk_start) {
      return OkStatus();
    }
    const std::string_view slice = text.substr(chunk_start, end - chunk_start);
    const SourceLoc loc =
        (file_id != 0)
            ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(chunk_start),
                                 exp_file, exp_line)
            : SourceLoc{.file = exp_file,
                        .line = exp_line,
                        .column = 1,
                        .expansion_file = 0,
                        .expansion_line = 0};

    // When lexing directly from a registered source file with base_offset == 0 and no macro
    // expansion, preserve exact per-token line/col via LexSnippet only for sub-slices or
    // compute exact offsets per token.
    SVPP_ASSIGN_OR_RETURN(std::vector<Token> toks, LexSnippet(slice, loc));
    if (file_id != 0) {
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
        out.push_back(std::move(t));
      }
    } else {
      for (Token& t : toks) {
        if (!t.IsEof()) {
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
                                           macro_depth, exp_file, exp_line, out));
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
                                     std::vector<Token>& out) {
  const SourceLoc loc = (file_id != 0)
                            ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(pos),
                                                 exp_file, exp_line)
                            : SourceLoc{.file = exp_file,
                                        .line = exp_line,
                                        .column = 1,
                                        .expansion_file = 0,
                                        .expansion_line = 0};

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
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "misplaced `elsif without matching `ifdef", loc));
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
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "misplaced `else without matching `ifdef", loc));
    }
    CondFrame& top = cond_stack_.back();
    top.seen_else = true;
    top.current_active = top.parent_active && !top.any_branch_taken;
    top.any_branch_taken = true;
    return OkStatus();
  }
  if (name == "endif") {
    if (cond_stack_.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "misplaced `endif without matching `ifdef", loc));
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
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "expected \"filename\" after `include", loc));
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
    SVPP_ASSIGN_OR_RETURN(const uint32_t inc_fid, sources_.LoadInclude(fname, file_id, loc));
    return ProcessFile(inc_fid, include_depth + 1, out);
  }

  // Macro invocation (`NAME or `NAME(arg1, arg2)).
  const auto it = macros_.find(std::string(name));
  if (it == macros_.end()) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    fmt::format("undefined preprocessor macro or directive '`{}'", name), loc));
  }
  if (macro_depth >= options_.max_macro_depth) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, fmt::format("macro expansion depth exceeded for '`{}'", name), loc));
  }

  const MacroDef def = it->second;  // Copy so recursive macros cannot invalidate references.
  std::vector<std::string> args;
  if (def.function_like) {
    SkipSpacesNoNewline(text, pos);
    if (pos >= text.size() || text[pos] != '(') {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("expected '(' after function-like macro '`{}'", name), loc));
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
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unterminated argument list for macro '`{}'", name), loc));
    }
  }

  SVPP_ASSIGN_OR_RETURN(std::string expanded, SubstituteMacro(def, args, loc));
  const uint32_t next_exp_file = (exp_file != 0) ? exp_file : loc.file;
  const uint32_t next_exp_line = (exp_line != 0) ? exp_line : loc.line;
  return ExpandText(expanded, def.def_loc.file, 0, include_depth, macro_depth + 1, next_exp_file,
                    next_exp_line, out);
}

Status Preprocessor::ParseDefine(std::string_view text, size_t& pos, SourceLoc loc) {
  SkipSpacesNoNewline(text, pos);
  const size_t id_start = pos;
  if (pos >= text.size() || !IsIdentStart(text[pos])) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, "expected macro name after `define", loc));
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
    while (pos < text.size()) {
      SkipSpacesNoNewline(text, pos);
      if (pos < text.size() && text[pos] == ')') {
        ++pos;
        break;
      }
      const size_t pstart = pos;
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
        break;
      }
    }
  }

  SkipSpacesNoNewline(text, pos);
  def.body = std::string(Trim(ReadLogicalLine(text, pos)));
  macros_.insert_or_assign(def.name, std::move(def));
  return OkStatus();
}

Status Preprocessor::ParseTimescale(std::string_view text, size_t& pos, SourceLoc loc) {
  const std::string line = ReadLogicalLine(text, pos);
  const size_t slash = line.find('/');
  if (slash == std::string::npos) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, "expected '/' in `timescale directive", loc));
  }
  SVPP_ASSIGN_OR_RETURN(const int32_t unit_exp,
                        ParseTimeUnitSpec(std::string_view(line).substr(0, slash), loc));
  SVPP_ASSIGN_OR_RETURN(const int32_t prec_exp,
                        ParseTimeUnitSpec(std::string_view(line).substr(slash + 1), loc));
  if (prec_exp > unit_exp) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, "`timescale precision must not be coarser than time unit", loc));
  }
  timescale_ = Timescale{.unit_exp = unit_exp, .precision_exp = prec_exp};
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
      continue;
    }
    out.push_back(body[i++]);
  }
  return out;
}

}  // namespace svpp::lang
