// =============================================================================
// libs/svpp_lang/src/preprocessor_macro.cpp — Macro Definition & Substitution
// =============================================================================

#include <fmt/format.h>

#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "preprocessor_internal.hpp"
#include "svpp/lang/preprocessor.hpp"

namespace svpp::lang {

namespace pp_detail {

std::string ReadLogicalLine(std::string_view s, size_t& pos) {
  std::string line;
  bool in_str = false;
  while (pos < s.size()) {
    const char c = s[pos];
    if (in_str) {
      if (c == '\\') {
        if (pos + 1 < s.size() && s[pos + 1] == '\n') {
          pos += 2;
          line.push_back('\n');
          continue;
        }
        if (pos + 2 < s.size() && s[pos + 1] == '\r' && s[pos + 2] == '\n') {
          pos += 3;
          line.push_back('\n');
          continue;
        }
        line.push_back(c);
        ++pos;
        if (pos < s.size()) {
          line.push_back(s[pos++]);
        }
        continue;
      }
      if (c == '"') {
        in_str = false;
      } else if (c == '\n') {
        ++pos;
        break;
      }
      line.push_back(c);
      ++pos;
      continue;
    }
    if (c == '"') {
      in_str = true;
      line.push_back(c);
      ++pos;
      continue;
    }
    // Strip `//` comment to end of physical line; preserve `\<newline>` continuation if present
    // at end of the comment line (required by Accellera UVM 1.2 macros).
    if (c == '/' && pos + 1 < s.size() && s[pos + 1] == '/') {
      pos += 2;
      char last_non_ws = '\0';
      while (pos < s.size() && s[pos] != '\n') {
        if (s[pos] != '\r' && s[pos] != ' ' && s[pos] != '\t') {
          last_non_ws = s[pos];
        }
        ++pos;
      }
      if (pos < s.size() && s[pos] == '\n') {
        ++pos;
      }
      if (last_non_ws == '\\') {
        line.push_back(' ');
        continue;
      }
      break;
    }
    // Strip `/* ... */` block comments inside macro definitions.
    if (c == '/' && pos + 1 < s.size() && s[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < s.size() && (s[pos] != '*' || s[pos + 1] != '/')) {
        ++pos;
      }
      pos = (pos + 1 < s.size()) ? (pos + 2) : s.size();
      line.push_back(' ');
      continue;
    }
    // Line continuation `\<optional horizontal ws><newline>`.
    if (c == '\\') {
      size_t look = pos + 1;
      while (look < s.size() && (s[look] == ' ' || s[look] == '\t' || s[look] == '\r')) {
        ++look;
      }
      if (look < s.size() && s[look] == '\n') {
        pos = look + 1;
        line.push_back(' ');
        continue;
      }
    }
    if (c == '\n') {
      ++pos;
      break;
    }
    line.push_back(s[pos++]);
  }
  return line;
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

}  // namespace pp_detail

namespace {

using pp_detail::IsIdentCont;
using pp_detail::IsIdentStart;
using pp_detail::ReadLogicalLine;
using pp_detail::SkipSpacesNoNewline;
using pp_detail::Trim;

bool IsCompilerDirectiveName(std::string_view name) noexcept {
  return name == "define" || name == "undef" || name == "undefineall" || name == "include" ||
         name == "ifdef" || name == "ifndef" || name == "elsif" || name == "else" ||
         name == "endif" || name == "timescale" || name == "default_nettype" ||
         name == "resetall" || name == "celldefine" || name == "endcelldefine" ||
         name == "unconnected_drive" || name == "nounconnected_drive" || name == "line" ||
         name == "pragma" || name == "begin_keywords" || name == "end_keywords" ||
         name == "__FILE__" || name == "__LINE__";
}

void SkipDefineParamWs(std::string_view text, size_t& pos) noexcept {
  while (pos < text.size()) {
    if (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r') {
      ++pos;
      continue;
    }
    if (text[pos] == '\\') {
      size_t look = pos + 1;
      while (look < text.size() &&
             (text[look] == ' ' || text[look] == '\t' || text[look] == '\r')) {
        ++look;
      }
      if (look < text.size() && text[look] == '\n') {
        pos = look + 1;
        continue;
      }
    }
    if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
        ++pos;
      }
      pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
      continue;
    }
    break;
  }
}

}  // namespace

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
  if (IsCompilerDirectiveName(def.name)) {
    (void)ReadLogicalLine(text, pos);
    return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                      fmt::format("cannot redefine compiler directive '`{}' as macro", def.name),
                      loc, static_cast<uint32_t>(7 + def.name.size()));
  }

  // Function-like macro requires `(` IMMEDIATELY after the name (no whitespace, IEEE 1800 §22.5.1).
  if (pos < text.size() && text[pos] == '(') {
    def.function_like = true;
    ++pos;
    bool closed_params = false;
    while (pos < text.size()) {
      SkipDefineParamWs(text, pos);
      if (pos >= text.size() || text[pos] == '\n') {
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
      SkipDefineParamWs(text, pos);
      std::optional<std::string> dflt;
      if (pos < text.size() && text[pos] == '=') {
        ++pos;
        std::string dflt_buf;
        int pdepth = 0;
        int bdepth = 0;
        int kdepth = 0;
        bool in_str = false;
        while (pos < text.size()) {
          const char ch = text[pos];
          if (in_str) {
            dflt_buf.push_back(ch);
            ++pos;
            if (ch == '\\' && pos < text.size()) {
              dflt_buf.push_back(text[pos++]);
            } else if (ch == '"') {
              in_str = false;
            }
            continue;
          }
          if (ch == '\\' && pos + 1 < text.size() && text[pos + 1] == '\n') {
            pos += 2;
            dflt_buf.push_back(' ');
            continue;
          }
          if (ch == '\n' || ch == '\r') {
            break;
          }
          if (ch == '"') {
            in_str = true;
            dflt_buf.push_back(ch);
          } else if (ch == '(') {
            ++pdepth;
            dflt_buf.push_back(ch);
          } else if (ch == ')') {
            if (pdepth == 0 && bdepth == 0 && kdepth == 0) {
              break;
            }
            if (pdepth > 0) {
              --pdepth;
            }
            dflt_buf.push_back(ch);
          } else if (ch == '{') {
            ++bdepth;
            dflt_buf.push_back(ch);
          } else if (ch == '}') {
            if (bdepth > 0) {
              --bdepth;
            }
            dflt_buf.push_back(ch);
          } else if (ch == '[') {
            ++kdepth;
            dflt_buf.push_back(ch);
          } else if (ch == ']') {
            if (kdepth > 0) {
              --kdepth;
            }
            dflt_buf.push_back(ch);
          } else if (ch == ',' && pdepth == 0 && bdepth == 0 && kdepth == 0) {
            break;
          } else {
            dflt_buf.push_back(ch);
          }
          ++pos;
        }
        dflt = std::string(Trim(dflt_buf));
      }
      def.defaults.push_back(std::move(dflt));
      SkipDefineParamWs(text, pos);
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
  auto unit_exp = pp_detail::ParseTimeUnitSpec(std::string_view(line).substr(0, slash), loc);
  if (!unit_exp.has_value()) {
    return EmitOrFail(DiagnosticCode::kPpTimescale, unit_exp.error().message, loc, 10);
  }
  auto prec_exp = pp_detail::ParseTimeUnitSpec(std::string_view(line).substr(slash + 1), loc);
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
  std::unordered_map<std::string_view, std::string> bindings;
  if (def.function_like) {
    if (args.size() > def.params.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("macro '`{}' expects at most {} arguments, got {}", def.name,
                                  def.params.size(), args.size()),
                      call_loc));
    }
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
  } else if (def.body.find('`') == std::string::npos) {
    return def.body;
  }

  // Replace identifier tokens matching parameters, strip ` `` ` token-pasting,
  // turn `` `" `` into `"` and `` `\`" `` into `\"`, expand nested macros inside
  // `` `" ... `" `` stringification (e.g. Accellera `UVM_VERSION_STRING`), and
  // preserve plain `"..."` literals without formal-parameter substitution (IEEE 1800 §22.5.1).
  std::string out;
  out.reserve(def.body.size() + 32);
  size_t i = 0;
  bool in_plain_str = false;
  bool in_macro_str = false;
  const std::string_view body = def.body;
  while (i < body.size()) {
    if (in_plain_str) {
      const char ch = body[i++];
      out.push_back(ch);
      if (ch == '\\' && i < body.size()) {
        out.push_back(body[i++]);
      } else if (ch == '"') {
        in_plain_str = false;
      }
      continue;
    }
    if (body[i] == '`' && i + 2 < body.size() && body[i + 1] == '\\' && body[i + 2] == '"') {
      out.push_back('\\');
      out.push_back('"');
      i += 3;
      continue;
    }
    if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '`') {
      i += 2;
      continue;
    }
    if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '"') {
      in_macro_str = !in_macro_str;
      out.push_back('"');
      i += 2;
      continue;
    }
    if (in_macro_str && body[i] == '`' && i + 1 < body.size() && IsIdentStart(body[i + 1])) {
      size_t mpos = i + 1;
      while (mpos < body.size() && IsIdentCont(body[mpos])) {
        ++mpos;
      }
      const std::string_view mname = body.substr(i + 1, mpos - (i + 1));
      if (const auto mit = macros_.find(std::string(mname));
          mit != macros_.end() && !mit->second.function_like && mit->second.name != def.name) {
        auto sub = SubstituteMacro(mit->second, {}, call_loc);
        if (sub.has_value()) {
          out += *sub;
          i = mpos;
          continue;
        }
      }
    }
    if (body[i] == '"' && !in_macro_str) {
      in_plain_str = true;
      out.push_back('"');
      ++i;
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
