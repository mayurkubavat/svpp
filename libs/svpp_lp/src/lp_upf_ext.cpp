// =============================================================================
// libs/svpp_lp/src/lp_upf_ext.cpp — UPF 3.1 Extension Preprocessor
// =============================================================================
//
// Expands IEEE 1801 UPF 3.1 commands not directly implemented in the underlying
// `systemc-lp` Tcl loader while preserving 100% compatibility with standard UPF:
//   - Hierarchical `load_upf <file> [-scope <hier_inst>] [-version <ver>]`
//   - `map_power_switch`, `map_isolation_cell`, `map_retention_cell`
//   - `bind_checker`
//   - `-clamp_value any` on `set_isolation`
//   - `-internal_supply_set` / `-shifter_supply_set` on `set_level_shifter`
//
// Tcl Tokenizer Invariant:
//   * Inside braced `{...}` tokens, backslash escapes (`\{`, `\}`, `\\`) are
//     skipped as pairs per Tcl rule 6 so escaped braces never corrupt nesting
//     depth and `\\}` properly terminates the braced word.
// =============================================================================

/// @file lp_upf_ext.cpp
/// @brief Recursive UPF 3.1 preprocessor for `load_upf`, cell mappings,
///        `bind_checker`, and Tcl brace/quote command tokenization.

#include <fmt/format.h>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

namespace {

/// @brief Reads a Tcl `{...}` braced token starting at `text[pos] == '{'`,
///        honoring backslash-escaped braces (`\{`, `\}`) and `\\`.
std::string ReadTclBracedToken(std::string_view text, size_t& pos) {
  const size_t n = text.size();
  ++pos;  // consume opening '{'
  int depth = 1;
  const size_t start = pos;
  while (pos < n && depth > 0) {
    if (text[pos] == '\\' && pos + 1u < n) {
      pos += 2u;
      continue;
    }
    if (text[pos] == '{') {
      ++depth;
    } else if (text[pos] == '}') {
      --depth;
      if (depth == 0) {
        break;
      }
    }
    ++pos;
  }
  std::string tok(text.substr(start, pos - start));
  if (pos < n && text[pos] == '}') {
    ++pos;
  }
  return tok;
}

/// @brief Reads a Tcl `"..."` quoted token starting at `text[pos] == '"'`,
///        honoring backslash escapes.
std::string ReadTclQuotedToken(std::string_view text, size_t& pos) {
  const size_t n = text.size();
  ++pos;  // consume opening '"'
  const size_t start = pos;
  while (pos < n && text[pos] != '"') {
    if (text[pos] == '\\' && pos + 1u < n) {
      pos += 2u;
    } else {
      ++pos;
    }
  }
  std::string tok(text.substr(start, pos - start));
  if (pos < n && text[pos] == '"') {
    ++pos;
  }
  return tok;
}

std::vector<std::string> SplitTclList(std::string_view text) {
  std::vector<std::string> out;
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    while (i < n && std::isspace(static_cast<unsigned char>(text[i])) != 0) {
      ++i;
    }
    if (i >= n) {
      break;
    }
    if (text[i] == '{') {
      out.push_back(ReadTclBracedToken(text, i));
    } else if (text[i] == '"') {
      out.push_back(ReadTclQuotedToken(text, i));
    } else {
      const size_t start = i;
      while (i < n && std::isspace(static_cast<unsigned char>(text[i])) == 0) {
        ++i;
      }
      out.emplace_back(text.substr(start, i - start));
    }
  }
  return out;
}

std::vector<std::vector<std::string>> ParseLogicalCommands(std::string_view script) {
  // Collapse `\<newline>` continuations first.
  std::string joined;
  joined.reserve(script.size());
  for (size_t i = 0; i < script.size(); ++i) {
    if (script[i] == '\\' && i + 1u < script.size() && script[i + 1u] == '\n') {
      joined.push_back(' ');
      ++i;
      continue;
    }
    if (script[i] == '\\' && i + 2u < script.size() && script[i + 1u] == '\r' &&
        script[i + 2u] == '\n') {
      joined.push_back(' ');
      i += 2u;
      continue;
    }
    joined.push_back(script[i]);
  }

  std::vector<std::vector<std::string>> cmds;
  size_t i = 0;
  const size_t n = joined.size();
  while (i < n) {
    while (i < n && (joined[i] == ' ' || joined[i] == '\t' || joined[i] == '\r' ||
                     joined[i] == '\n' || joined[i] == ';')) {
      ++i;
    }
    if (i >= n) {
      break;
    }
    if (joined[i] == '#') {
      while (i < n && joined[i] != '\n') {
        ++i;
      }
      continue;
    }

    std::vector<std::string> tokens;
    while (i < n && joined[i] != '\n' && joined[i] != ';') {
      while (i < n && (joined[i] == ' ' || joined[i] == '\t' || joined[i] == '\r')) {
        ++i;
      }
      if (i >= n || joined[i] == '\n' || joined[i] == ';') {
        break;
      }
      if (joined[i] == '#' && tokens.empty()) {
        while (i < n && joined[i] != '\n') {
          ++i;
        }
        break;
      }
      if (joined[i] == '{') {
        tokens.push_back(ReadTclBracedToken(joined, i));
      } else if (joined[i] == '"') {
        tokens.push_back(ReadTclQuotedToken(joined, i));
      } else {
        const size_t start = i;
        while (i < n && joined[i] != ' ' && joined[i] != '\t' && joined[i] != '\r' &&
               joined[i] != '\n' && joined[i] != ';') {
          ++i;
        }
        tokens.emplace_back(joined.substr(start, i - start));
      }
    }
    if (!tokens.empty()) {
      cmds.push_back(std::move(tokens));
    }
  }
  return cmds;
}

std::string CombineUpfScope(std::string_view cur_scope, std::string_view rel) {
  if (rel.empty() || rel == ".") {
    return std::string(cur_scope);
  }
  if (rel == "/") {
    return {};
  }
  if (rel.front() == '/') {
    std::string s(rel.substr(1));
    while (!s.empty() && s.back() == '/') {
      s.pop_back();
    }
    return s;
  }
  std::string out(cur_scope);
  size_t pos = 0;
  while (pos < rel.size()) {
    size_t slash = rel.find('/', pos);
    if (slash == std::string_view::npos) {
      slash = rel.size();
    }
    const std::string_view part = rel.substr(pos, slash - pos);
    pos = (slash < rel.size()) ? (slash + 1u) : rel.size();
    if (part.empty() || part == ".") {
      continue;
    }
    if (part == "..") {
      const size_t last = out.rfind('/');
      if (last == std::string::npos) {
        out.clear();
      } else {
        out.erase(last);
      }
      continue;
    }
    if (!out.empty()) {
      out.push_back('/');
    }
    out.append(part);
  }
  return out;
}

std::string QualifyScopedPath(std::string_view scope, std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  if (raw.front() == '/') {
    return std::string(raw.substr(1));
  }
  if (scope.empty()) {
    return std::string(raw);
  }
  if (raw == ".") {
    return std::string(scope);
  }
  if (raw.starts_with("../")) {
    return CombineUpfScope(scope, raw);
  }
  if (raw == scope || (raw.size() > scope.size() && raw.starts_with(scope) &&
                       (raw[scope.size()] == '/' || raw[scope.size()] == '.'))) {
    return std::string(raw);
  }
  return std::string(scope) + "/" + std::string(raw);
}

std::string FormatTclToken(std::string_view tok) {
  bool needs_braces = tok.empty();
  for (char c : tok) {
    if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == ';' || c == '$' || c == '[' ||
        c == ']' || c == '"') {
      needs_braces = true;
      break;
    }
  }
  if (!needs_braces) {
    return std::string(tok);
  }
  return "{" + std::string(tok) + "}";
}

std::string FormatCommandLine(const std::vector<std::string>& toks) {
  std::string line;
  for (size_t i = 0; i < toks.size(); ++i) {
    if (i > 0u) {
      line.push_back(' ');
    }
    line += FormatTclToken(toks[i]);
  }
  return line;
}

void QualifyChildCommandTokens(std::vector<std::string>& toks, std::string_view scope) {
  if (scope.empty() || toks.empty()) {
    return;
  }
  const std::string& cmd = toks[0];
  if (cmd == "create_power_domain") {
    bool has_include_scope = false;
    bool has_elements = false;
    for (size_t i = 1u; i < toks.size(); ++i) {
      if (toks[i] == "-include_scope") {
        has_include_scope = true;
        toks.erase(toks.begin() + static_cast<std::ptrdiff_t>(i));
        --i;
      } else if (toks[i] == "-elements") {
        has_elements = true;
      }
    }
    if (has_include_scope) {
      if (has_elements) {
        for (size_t i = 1u; i + 1u < toks.size(); ++i) {
          if (toks[i] == "-elements") {
            toks[i + 1u] = std::string(scope) + " " + toks[i + 1u];
            break;
          }
        }
      } else {
        toks.emplace_back("-elements");
        toks.emplace_back(scope);
      }
    }
  }
  for (size_t i = 1u; i < toks.size(); ++i) {
    const std::string& flag = toks[i];
    if ((flag == "-elements" || flag == "-exclude_elements") && i + 1u < toks.size()) {
      auto elems = SplitTclList(toks[i + 1u]);
      std::string rebuilt;
      for (size_t k = 0; k < elems.size(); ++k) {
        if (k > 0u) {
          rebuilt.push_back(' ');
        }
        rebuilt += QualifyScopedPath(scope, elems[k]);
      }
      toks[i + 1u] = std::move(rebuilt);
      ++i;
    } else if (flag == "-isolation_signal" && i + 1u < toks.size()) {
      toks[i + 1u] = QualifyScopedPath(scope, toks[i + 1u]);
      ++i;
    } else if ((flag == "-save_signal" || flag == "-restore_signal") && i + 1u < toks.size()) {
      auto parts = SplitTclList(toks[i + 1u]);
      if (!parts.empty()) {
        parts[0] = QualifyScopedPath(scope, parts[0]);
        toks[i + 1u] = FormatCommandLine(parts);
      }
      ++i;
    } else if ((flag == "-control_port" || flag == "-ack_port") && i + 1u < toks.size()) {
      auto parts = SplitTclList(toks[i + 1u]);
      if (parts.size() >= 2u) {
        parts[1] = QualifyScopedPath(scope, parts[1]);
        toks[i + 1u] = FormatCommandLine(parts);
      }
      ++i;
    }
  }
}

void ParseCellMapping(const std::vector<std::string>& toks, std::string kind,
                      std::string_view cur_scope, UpfExtData& ext_out) {
  UpfCellMapDef def;
  def.kind = std::move(kind);
  def.scope = std::string(cur_scope);
  if (toks.size() >= 2u && !toks[1].starts_with('-')) {
    def.strategy_name = toks[1];
  }
  for (size_t i = 1u; i < toks.size(); ++i) {
    if (toks[i] == "-domain" && i + 1u < toks.size()) {
      def.domain = toks[++i];
    } else if (toks[i] == "-lib_cells" && i + 1u < toks.size()) {
      def.lib_cells = SplitTclList(toks[++i]);
    } else if (toks[i] == "-lib_cell_type" && i + 1u < toks.size()) {
      def.lib_cell_type = toks[++i];
    } else if (toks[i] == "-elements" && i + 1u < toks.size()) {
      for (const std::string& el : SplitTclList(toks[++i])) {
        def.elements.push_back(QualifyScopedPath(cur_scope, el));
      }
    } else if (toks[i] == "-port_map" && i + 1u < toks.size()) {
      for (const std::string& pair_str : SplitTclList(toks[++i])) {
        auto kv = SplitTclList(pair_str);
        if (kv.size() >= 2u) {
          def.port_map.emplace_back(std::move(kv[0]), std::move(kv[1]));
        }
      }
    }
  }
  ext_out.cell_maps.push_back(std::move(def));
}

void ParseBindChecker(const std::vector<std::string>& toks, std::string_view cur_scope,
                      UpfExtData& ext_out) {
  UpfBoundCheckerDef def;
  def.target_scope = std::string(cur_scope);
  if (toks.size() >= 2u && !toks[1].starts_with('-')) {
    def.instance_name = toks[1];
  }
  for (size_t i = 1u; i < toks.size(); ++i) {
    if (toks[i] == "-module" && i + 1u < toks.size()) {
      def.checker_module = toks[++i];
    } else if (toks[i] == "-bind_to" && i + 1u < toks.size()) {
      def.target_scope = QualifyScopedPath(cur_scope, toks[++i]);
    } else if (toks[i] == "-elements" && i + 1u < toks.size()) {
      for (const std::string& el : SplitTclList(toks[++i])) {
        def.elements.push_back(QualifyScopedPath(cur_scope, el));
      }
    } else if (toks[i] == "-ports" && i + 1u < toks.size()) {
      for (const std::string& pentry : SplitTclList(toks[++i])) {
        auto kv = SplitTclList(pentry);
        if (kv.size() >= 2u) {
          def.port_connections.emplace_back(kv[0], QualifyScopedPath(cur_scope, kv[1]));
        }
      }
    }
  }
  ext_out.checkers.push_back(std::move(def));
}

Status PreprocessRecursive(std::string_view script, const std::filesystem::path& base_dir,
                           std::string cur_scope, int depth, UpfExtData& ext_out,
                           std::ostringstream& out) {
  if (depth > 16) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, "UPF load_upf recursion depth limit (16) exceeded"));
  }
  const auto cmds = ParseLogicalCommands(script);
  for (auto toks : cmds) {
    if (toks.empty()) {
      continue;
    }
    const std::string& cmd = toks[0];
    if (depth > 0 && (cmd == "upf_version" || cmd == "set_design_top")) {
      continue;
    }
    if (cmd == "set_scope") {
      if (toks.size() >= 2u) {
        cur_scope = CombineUpfScope(cur_scope, toks[1]);
      }
      out << FormatCommandLine(toks) << "\n";
      continue;
    }
    if (cmd == "load_upf") {
      std::string rel_file;
      std::string scope_arg;
      for (size_t i = 1u; i < toks.size(); ++i) {
        if (toks[i] == "-scope" && i + 1u < toks.size()) {
          scope_arg = toks[++i];
        } else if (toks[i] == "-version" && i + 1u < toks.size()) {
          ++i;
        } else if (!toks[i].starts_with('-') && rel_file.empty()) {
          rel_file = toks[i];
        }
      }
      if (rel_file.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, "UPF load_upf requires a file path"));
      }
      std::filesystem::path child_path(rel_file);
      if (child_path.is_relative() && !base_dir.empty()) {
        child_path = base_dir / child_path;
      }
      std::ifstream ifs(child_path);
      if (!ifs.is_open()) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("UPF load_upf could not open '{}'", child_path.string())));
      }
      std::ostringstream child_buf;
      child_buf << ifs.rdbuf();
      const std::string child_scope = CombineUpfScope(cur_scope, scope_arg);
      SVPP_RETURN_IF_ERROR(PreprocessRecursive(child_buf.str(), child_path.parent_path(),
                                               child_scope, depth + 1, ext_out, out));
      continue;
    }
    if (cmd == "map_power_switch") {
      ParseCellMapping(toks, "power_switch", cur_scope, ext_out);
      continue;
    }
    if (cmd == "map_isolation_cell") {
      ParseCellMapping(toks, "isolation_cell", cur_scope, ext_out);
      continue;
    }
    if (cmd == "map_retention_cell") {
      ParseCellMapping(toks, "retention_cell", cur_scope, ext_out);
      continue;
    }
    if (cmd == "bind_checker") {
      ParseBindChecker(toks, cur_scope, ext_out);
      continue;
    }
    if (cmd == "add_power_state" && toks.size() >= 4u) {
      for (size_t i = 2u; i + 2u < toks.size(); ++i) {
        if (toks[i] == "-state" && !toks[i + 1u].starts_with('-') &&
            toks[i + 1u].find(' ') == std::string::npos &&
            toks[i + 2u].find('-') != std::string::npos && !toks[i + 2u].starts_with("-state") &&
            !toks[i + 2u].starts_with("-transition") && !toks[i + 2u].starts_with("-complete") &&
            !toks[i + 2u].starts_with("-update")) {
          toks[i + 1u] = toks[i + 1u] + " " + toks[i + 2u];
          toks.erase(toks.begin() + static_cast<std::ptrdiff_t>(i + 2u));
          ++i;
        }
      }
    }
    if (cmd == "set_isolation" && toks.size() >= 2u) {
      const std::string& iso_name = toks[1];
      for (size_t i = 2u; i + 1u < toks.size(); ++i) {
        if (toks[i] == "-clamp_value" && base::ToLowerAscii(toks[i + 1u]) == "any") {
          ext_out.any_clamp_isos.insert(iso_name);
          toks[i + 1u] = "0";
          break;
        }
      }
    }
    if (cmd == "set_level_shifter" && toks.size() >= 2u) {
      const std::string& ls_name = toks[1];
      for (size_t i = 2u; i + 1u < toks.size(); ++i) {
        if (toks[i] == "-internal_supply_set" || toks[i] == "-shifter_supply_set" ||
            toks[i] == "-supply_set") {
          ext_out.ls_shifter_supply[ls_name] = toks[i + 1u];
          toks.erase(toks.begin() + static_cast<std::ptrdiff_t>(i),
                     toks.begin() + static_cast<std::ptrdiff_t>(i + 2u));
          --i;
        } else if (toks[i] == "-input_supply_set") {
          toks[i] = "-source";
        } else if (toks[i] == "-output_supply_set") {
          toks[i] = "-sink";
        }
      }
    }

    if (depth > 0 && !cur_scope.empty()) {
      QualifyChildCommandTokens(toks, cur_scope);
    }
    out << FormatCommandLine(toks) << "\n";
  }
  return OkStatus();
}

}  // namespace

Result<std::string> PreprocessUpfExtensions(std::string_view script,
                                            const std::filesystem::path& base_dir,
                                            UpfExtData& ext_out) {
  ext_out.Clear();
  std::ostringstream out;
  SVPP_RETURN_IF_ERROR(PreprocessRecursive(script, base_dir, {}, 0, ext_out, out));
  return out.str();
}

}  // namespace svpp::lp::detail
