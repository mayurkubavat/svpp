/// @file ir_partition_stub.cpp
/// @brief Raw SystemVerilog source tokenizer and parametric header-stub synthesizer
///        (`GenerateParametricHeaderStub`) for per-module IR partition caching.

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "ir_partition_internal.hpp"
#include "svpp/frontend/ir_partition.hpp"

namespace svpp::frontend {

namespace ir_part_detail {

namespace {

[[nodiscard]] constexpr bool IsIdentStart(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

[[nodiscard]] constexpr bool IsIdentChar(char c) noexcept {
  return IsIdentStart(c) || (c >= '0' && c <= '9');
}

[[nodiscard]] size_t SkipKeywordBlockRaw(std::span<const RawTok> toks, size_t idx,
                                         std::string_view open_kw,
                                         std::string_view close_kw) noexcept {
  int depth = 0;
  for (; idx < toks.size(); ++idx) {
    if (toks[idx].kind == RawTok::Kind::kIdent) {
      if (toks[idx].text == open_kw) {
        ++depth;
      } else if (toks[idx].text == close_kw) {
        if (--depth <= 0) {
          ++idx;
          if (idx + 1u < toks.size() && toks[idx].text == ":") idx += 2u;
          return idx;
        }
      }
    }
  }
  return toks.size();
}

[[nodiscard]] size_t SkipProcStmtRaw(std::span<const RawTok> toks, size_t idx) noexcept;

[[nodiscard]] size_t SkipProcStmtRaw(std::span<const RawTok> toks, size_t idx) noexcept {
  while (idx < toks.size()) {
    if (idx + 1u < toks.size() && toks[idx].kind == RawTok::Kind::kIdent &&
        toks[idx + 1u].text == ":") {
      idx += 2u;
      continue;
    }
    const std::string_view t = toks[idx].text;
    if (t == "@" || t == "#") {
      ++idx;
      if (idx < toks.size() && toks[idx].text == "(") {
        idx = SkipBalancedRaw(toks, idx, "(", ")");
      } else if (idx < toks.size()) {
        ++idx;
      }
      continue;
    }
    if (t == "unique" || t == "unique0" || t == "priority") {
      ++idx;
      continue;
    }
    if (t == "wait") {
      ++idx;
      if (idx < toks.size() && toks[idx].text == "(") {
        idx = SkipBalancedRaw(toks, idx, "(", ")");
        return SkipProcStmtRaw(toks, idx);
      }
      return SkipToStmtSemiRaw(toks, idx);
    }
    if (t == "do") {
      idx = SkipProcStmtRaw(toks, idx + 1u);
      if (idx < toks.size() && toks[idx].kind == RawTok::Kind::kIdent &&
          toks[idx].text == "while") {
        return SkipToStmtSemiRaw(toks, idx + 1u);
      }
      return idx;
    }
    if (t == "begin") {
      int depth = 0;
      for (; idx < toks.size(); ++idx) {
        if (toks[idx].kind != RawTok::Kind::kIdent) continue;
        if (toks[idx].text == "begin") {
          ++depth;
        } else if (toks[idx].text == "end") {
          if (--depth <= 0) {
            ++idx;
            if (idx + 1u < toks.size() && toks[idx].text == ":") idx += 2u;
            return idx;
          }
        }
      }
      return toks.size();
    }
    if (t == "fork") {
      int depth = 0;
      for (; idx < toks.size(); ++idx) {
        if (toks[idx].kind != RawTok::Kind::kIdent) continue;
        if (toks[idx].text == "fork") {
          ++depth;
        } else if (toks[idx].text == "join" || toks[idx].text == "join_any" ||
                   toks[idx].text == "join_none") {
          if (--depth <= 0) {
            ++idx;
            if (idx + 1u < toks.size() && toks[idx].text == ":") idx += 2u;
            return idx;
          }
        }
      }
      return toks.size();
    }
    if (t == "case" || t == "casex" || t == "casez") {
      int depth = 0;
      for (; idx < toks.size(); ++idx) {
        if (toks[idx].kind != RawTok::Kind::kIdent) continue;
        if (toks[idx].text == "case" || toks[idx].text == "casex" || toks[idx].text == "casez") {
          ++depth;
        } else if (toks[idx].text == "endcase") {
          if (--depth <= 0) return idx + 1u;
        }
      }
      return toks.size();
    }
    if (t == "if") {
      ++idx;
      if (idx < toks.size() && toks[idx].text == "(") idx = SkipBalancedRaw(toks, idx, "(", ")");
      idx = SkipProcStmtRaw(toks, idx);
      if (idx < toks.size() && toks[idx].kind == RawTok::Kind::kIdent && toks[idx].text == "else") {
        idx = SkipProcStmtRaw(toks, idx + 1u);
      }
      return idx;
    }
    if (t == "for" || t == "while" || t == "repeat" || t == "foreach") {
      ++idx;
      if (idx < toks.size() && toks[idx].text == "(") idx = SkipBalancedRaw(toks, idx, "(", ")");
      return SkipProcStmtRaw(toks, idx);
    }
    if (t == "forever") return SkipProcStmtRaw(toks, idx + 1u);
    return SkipToStmtSemiRaw(toks, idx);
  }
  return idx;
}

[[nodiscard]] bool IsProcBlockStartKw(std::string_view t) noexcept {
  if (t == "always" || t == "always_ff" || t == "always_comb" || t == "always_latch" ||
      t == "initial") {
    return true;
  }
  return t.size() == 5u && t[0] == 'f' && t[1] == 'i' && t[2] == 'n' && t[3] == 'a' && t[4] == 'l';
}

}  // namespace

std::vector<RawTok> LexSourceRaw(std::string_view src) {
  std::vector<RawTok> out;
  const size_t n = src.size();
  size_t i = 0u;
  while (i < n) {
    const char c = src[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++i;
      continue;
    }
    if (c == '/' && i + 1u < n && src[i + 1u] == '/') {
      i += 2u;
      while (i < n && src[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1u < n && src[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < n && !(src[i] == '*' && src[i + 1u] == '/')) ++i;
      i = std::min(n, i + 2u);
      continue;
    }
    if (c == '"') {
      const size_t st = i++;
      while (i < n) {
        if (src[i] == '\\' && i + 1u < n) {
          i += 2u;
          continue;
        }
        if (src[i++] == '"') break;
      }
      out.push_back({RawTok::Kind::kOther, src.substr(st, i - st), st, i});
      continue;
    }
    if (c == '\\') {
      const size_t st = i++;
      while (i < n && src[i] != ' ' && src[i] != '\t' && src[i] != '\r' && src[i] != '\n') ++i;
      out.push_back({RawTok::Kind::kIdent, src.substr(st, i - st), st, i});
      continue;
    }
    if (c == '`') {
      const size_t st = i++;
      while (i < n && IsIdentChar(src[i])) ++i;
      out.push_back({RawTok::Kind::kDirective, src.substr(st, i - st), st, i});
      continue;
    }
    if (IsIdentStart(c)) {
      const size_t st = i++;
      while (i < n && IsIdentChar(src[i])) ++i;
      out.push_back({RawTok::Kind::kIdent, src.substr(st, i - st), st, i});
      continue;
    }
    if (c == ':' && i + 1u < n && src[i + 1u] == ':') {
      out.push_back({RawTok::Kind::kSymbol, src.substr(i, 2u), i, i + 2u});
      i += 2u;
      continue;
    }
    out.push_back({RawTok::Kind::kSymbol, src.substr(i, 1u), i, i + 1u});
    ++i;
  }
  return out;
}

size_t SkipBalancedRaw(std::span<const RawTok> toks, size_t idx, std::string_view open,
                       std::string_view close) noexcept {
  if (idx >= toks.size() || toks[idx].text != open) return idx;
  int depth = 0;
  for (; idx < toks.size(); ++idx) {
    if (toks[idx].text == open) {
      ++depth;
    } else if (toks[idx].text == close) {
      if (--depth == 0) return idx + 1u;
    }
  }
  return toks.size();
}

size_t SkipToStmtSemiRaw(std::span<const RawTok> toks, size_t idx) noexcept {
  int p = 0;
  int b = 0;
  int c = 0;
  for (; idx < toks.size(); ++idx) {
    const std::string_view t = toks[idx].text;
    if (t == "(") ++p;
    else if (t == ")" && p > 0) --p;
    else if (t == "[") ++b;
    else if (t == "]" && b > 0) --b;
    else if (t == "{") ++c;
    else if (t == "}" && c > 0) --c;
    else if (t == ";" && p == 0 && b == 0 && c == 0) return idx + 1u;
  }
  return toks.size();
}

bool IsPortTypeDeclKw(std::string_view t) noexcept {
  constexpr std::array<std::string_view, 14> kKws = {
      "reg", "logic", "wire", "tri", "tri0", "tri1", "wand",
      "wor", "triand", "trior", "bit", "integer", "int", "byte"};
  return std::ranges::find(kKws, t) != kKws.end();
}

}  // namespace ir_part_detail

std::optional<std::string> GenerateParametricHeaderStub(std::string_view unit_source,
                                                        std::string_view module_name) {
  using namespace ir_part_detail;
  const auto toks = LexSourceRaw(unit_source);
  const size_t n = toks.size();

  size_t mod_idx = n;
  std::string timescale_prefix;
  for (size_t i = 0u; i < n; ++i) {
    if (toks[i].kind == RawTok::Kind::kDirective && toks[i].text == "`timescale") {
      size_t eol = unit_source.find('\n', toks[i].start);
      eol = (eol == std::string_view::npos) ? unit_source.size() : (eol + 1u);
      timescale_prefix.assign(unit_source.substr(toks[i].start, eol - toks[i].start));
      continue;
    }
    if (toks[i].kind == RawTok::Kind::kIdent &&
        (toks[i].text == "module" || toks[i].text == "macromodule")) {
      size_t ni = i + 1u;
      if (ni < n && (toks[ni].text == "static" || toks[ni].text == "automatic")) ++ni;
      if (ni < n && toks[ni].kind == RawTok::Kind::kIdent && toks[ni].text == module_name) {
        mod_idx = i;
        break;
      }
    }
  }
  if (mod_idx >= n) return std::nullopt;

  size_t hdr_semi = mod_idx;
  int p_depth = 0;
  bool seen_header_paren = false;
  for (size_t i = mod_idx + 1u; i < n; ++i) {
    const std::string_view t = toks[i].text;
    if (t == "(") {
      ++p_depth;
      seen_header_paren = true;
    } else if (t == ")" && p_depth > 0) {
      --p_depth;
    } else if (t == ";" && p_depth == 0) {
      if (!seen_header_paren && i + 1u < n &&
          (toks[i + 1u].text == "import" || toks[i + 1u].text == "#" || toks[i + 1u].text == "(")) {
        continue;
      }
      hdr_semi = i;
      break;
    }
  }
  if (hdr_semi == mod_idx) return std::nullopt;

  size_t endmod_idx = n;
  std::unordered_set<std::string_view> local_funcs;
  for (size_t i = 0u; i < n; ++i) {
    if (toks[i].kind == RawTok::Kind::kDirective) {
      const std::string_view d = toks[i].text;
      if (d == "`ifdef" || d == "`ifndef" || d == "`elsif" || d == "`else" || d == "`endif" ||
          d == "`include") {
        return std::nullopt;
      }
    }
    if (i > hdr_semi && toks[i].kind == RawTok::Kind::kIdent) {
      const std::string_view w = toks[i].text;
      if (w == "module" || w == "macromodule" || w == "interface") return std::nullopt;
      if (w == "endmodule") {
        endmod_idx = i;
        break;
      }
      if (w == "function") {
        size_t fi = i + 1u;
        while (fi < n && toks[fi].text != "(" && toks[fi].text != ";") ++fi;
        if (fi > i + 1u && toks[fi - 1u].kind == RawTok::Kind::kIdent) {
          local_funcs.insert(toks[fi - 1u].text);
        }
      }
    }
  }
  if (endmod_idx >= n) return std::nullopt;

  // Preserve unit-level `import` / `typedef` / `localparam` / `parameter` / `timeunit` /
  // `timeprecision` declarations appearing before `module`, while rejecting unit-level
  // `define` macros or function-dependent localparams that cannot be faithfully preserved.
  std::string unit_preamble;
  std::unordered_set<std::string_view> unit_funcs;
  for (size_t i = 0u; i < mod_idx;) {
    if (toks[i].kind == RawTok::Kind::kDirective) {
      if (toks[i].text == "`define") return std::nullopt;
      ++i;
      continue;
    }
    if (toks[i].kind != RawTok::Kind::kIdent) {
      ++i;
      continue;
    }
    const std::string_view w = toks[i].text;
    if (w == "class" || ((w == "virtual" || w == "interface") && i + 1u < mod_idx &&
                         toks[i + 1u].text == "class")) {
      i = SkipKeywordBlockRaw(toks, (w == "class") ? i : (i + 1u), "class", "endclass");
    } else if (w == "function") {
      size_t fi = i + 1u;
      while (fi < mod_idx && toks[fi].text != "(" && toks[fi].text != ";") ++fi;
      if (fi > i + 1u && toks[fi - 1u].kind == RawTok::Kind::kIdent) {
        unit_funcs.insert(toks[fi - 1u].text);
      }
      i = SkipKeywordBlockRaw(toks, i, "function", "endfunction");
    } else if (w == "task") {
      i = SkipKeywordBlockRaw(toks, i, "task", "endtask");
    } else if (w == "covergroup") {
      i = SkipKeywordBlockRaw(toks, i, "covergroup", "endgroup");
    } else if (w == "package") {
      i = SkipKeywordBlockRaw(toks, i, "package", "endpackage");
    } else if (w == "import" || w == "typedef" || w == "parameter" || w == "localparam" ||
               w == "timeunit" || w == "timeprecision") {
      const size_t next = SkipToStmtSemiRaw(toks, i);
      if (next > mod_idx) return std::nullopt;
      if ((w == "parameter" || w == "localparam") && !unit_funcs.empty()) {
        for (size_t k = i + 1u; k + 1u < next; ++k) {
          if (toks[k].kind == RawTok::Kind::kIdent && unit_funcs.contains(toks[k].text) &&
              toks[k + 1u].text == "(") {
            return std::nullopt;
          }
        }
      }
      unit_preamble.append(unit_source.substr(toks[i].start, toks[next - 1u].end - toks[i].start));
      unit_preamble.push_back('\n');
      i = next;
    } else {
      i = SkipToStmtSemiRaw(toks, i);
    }
  }

  std::unordered_set<std::string_view> header_port_names;
  for (size_t i = mod_idx + 1u; i < hdr_semi; ++i) {
    if (toks[i].text == "#" && i + 1u < hdr_semi && toks[i + 1u].text == "(") {
      i = SkipBalancedRaw(toks, i + 1u, "(", ")") - 1u;
      continue;
    }
    if (toks[i].text == "(") {
      const size_t close_i = SkipBalancedRaw(toks, i, "(", ")");
      for (size_t k = i + 1u; k + 1u < close_i; ++k) {
        if (toks[k].kind == RawTok::Kind::kIdent &&
            (toks[k + 1u].text == "," || toks[k + 1u].text == ")")) {
          header_port_names.insert(toks[k].text);
        }
      }
      break;
    }
  }

  std::string out;
  out.reserve(unit_source.size());
  if (!timescale_prefix.empty()) out.append(timescale_prefix);
  if (!unit_preamble.empty()) out.append(unit_preamble);
  out.append(unit_source.substr(toks[mod_idx].start, toks[hdr_semi].end - toks[mod_idx].start));
  out.push_back('\n');

  auto has_forbidden_in_gen = [&](size_t from, size_t to) noexcept {
    for (size_t k = from; k < to && k < endmod_idx; ++k) {
      if (toks[k].kind == RawTok::Kind::kIdent &&
          (toks[k].text == "input" || toks[k].text == "output" || toks[k].text == "inout" ||
           toks[k].text == "ref" || toks[k].text == "alias" || toks[k].text == "clocking" ||
           toks[k].text == "defparam" || toks[k].text == "bind")) {
        return true;
      }
    }
    return false;
  };
  auto has_top_level_assign = [&](size_t from, size_t to) noexcept {
    int p = 0, b = 0, c = 0;
    for (size_t k = from; k < to; ++k) {
      const std::string_view t = toks[k].text;
      if (t == "(") ++p;
      else if (t == ")" && p > 0) --p;
      else if (t == "[") ++b;
      else if (t == "]" && b > 0) --b;
      else if (t == "{") ++c;
      else if (t == "}" && c > 0) --c;
      else if (t == "=" && p == 0 && b == 0 && c == 0) return true;
    }
    return false;
  };
  auto decl_names_port = [&](size_t from, size_t to) noexcept {
    int p = 0, b = 0, c = 0;
    for (size_t k = from; k + 1u < to; ++k) {
      const std::string_view t = toks[k].text;
      if (t == "(") ++p;
      else if (t == ")" && p > 0) --p;
      else if (t == "[") ++b;
      else if (t == "]" && b > 0) --b;
      else if (t == "{") ++c;
      else if (t == "}" && c > 0) --c;
      else if (p == 0 && b == 0 && c == 0 && toks[k].kind == RawTok::Kind::kIdent &&
               header_port_names.contains(t)) {
        const std::string_view nx = toks[k + 1u].text;
        if (nx == "," || nx == ";" || nx == "=" || nx == "[") return true;
      }
    }
    return false;
  };

  bool saw_non_ansi_port = false;
  for (size_t i = hdr_semi + 1u; i < endmod_idx;) {
    const std::string_view w = toks[i].text;
    if (toks[i].kind != RawTok::Kind::kIdent) {
      i = SkipToStmtSemiRaw(toks, i);
      continue;
    }
    if (w == "defparam" || w == "bind" || w == "alias" || w == "modport" || w == "clocking" ||
        w == "ref" || w == "end" || w == "join" || w == "join_any" || w == "join_none" ||
        w == "endcase") {
      return std::nullopt;
    }
    if (w == "timeunit" || w == "timeprecision" || w == "import" || w == "typedef" ||
        w == "parameter" || w == "localparam" || w == "input" || w == "output" || w == "inout") {
      const bool is_port_dir = (w == "input" || w == "output" || w == "inout");
      if (is_port_dir) saw_non_ansi_port = true;
      const size_t next = SkipToStmtSemiRaw(toks, i);
      if (next > endmod_idx) return std::nullopt;
      if (is_port_dir && has_top_level_assign(i + 1u, next)) return std::nullopt;
      if ((w == "parameter" || w == "localparam") && !local_funcs.empty()) {
        for (size_t k = i + 1u; k + 1u < next; ++k) {
          if (toks[k].kind == RawTok::Kind::kIdent && local_funcs.contains(toks[k].text) &&
              toks[k + 1u].text == "(") {
            return std::nullopt;
          }
        }
      }
      out.append("  ");
      out.append(unit_source.substr(toks[i].start, toks[next - 1u].end - toks[i].start));
      out.push_back('\n');
      i = next;
      continue;
    }
    if (w == "function") {
      i = SkipKeywordBlockRaw(toks, i, "function", "endfunction");
    } else if (w == "task") {
      i = SkipKeywordBlockRaw(toks, i, "task", "endtask");
    } else if (w == "class" || ((w == "virtual" || w == "interface") && i + 1u < endmod_idx &&
                                toks[i + 1u].text == "class")) {
      i = SkipKeywordBlockRaw(toks, (w == "class") ? i : (i + 1u), "class", "endclass");
    } else if (w == "covergroup") {
      i = SkipKeywordBlockRaw(toks, i, "covergroup", "endgroup");
    } else if (w == "specify") {
      i = SkipKeywordBlockRaw(toks, i, "specify", "endspecify");
    } else if (w == "property") {
      i = SkipKeywordBlockRaw(toks, i, "property", "endproperty");
    } else if (w == "sequence") {
      i = SkipKeywordBlockRaw(toks, i, "sequence", "endsequence");
    } else if (w == "checker") {
      i = SkipKeywordBlockRaw(toks, i, "checker", "endchecker");
    } else if (w == "generate") {
      const size_t next = SkipKeywordBlockRaw(toks, i, "generate", "endgenerate");
      if (has_forbidden_in_gen(i, next)) return std::nullopt;
      i = next;
    } else if (w == "if" || w == "for" || w == "case" || w == "casex" || w == "casez") {
      const size_t next = SkipProcStmtRaw(toks, i);
      if (has_forbidden_in_gen(i, next)) return std::nullopt;
      i = next;
    } else if (IsProcBlockStartKw(w)) {
      i = SkipProcStmtRaw(toks, i + 1u);
    } else if (saw_non_ansi_port && IsPortTypeDeclKw(w)) {
      const size_t next = SkipToStmtSemiRaw(toks, i);
      if (next > endmod_idx) return std::nullopt;
      if (decl_names_port(i + 1u, next)) {
        if (has_top_level_assign(i + 1u, next)) return std::nullopt;
        out.append("  ");
        out.append(unit_source.substr(toks[i].start, toks[next - 1u].end - toks[i].start));
        out.push_back('\n');
      }
      i = next;
    } else {
      const size_t next = SkipToStmtSemiRaw(toks, i);
      if (saw_non_ansi_port && w != "assign" && w != "genvar" && w != "assert" && w != "assume" &&
          w != "cover" && w != "restrict" && next <= endmod_idx && decl_names_port(i + 1u, next)) {
        return std::nullopt;
      }
      i = next;
    }
  }
  out.append("endmodule\n");
  return out;
}

}  // namespace svpp::frontend
