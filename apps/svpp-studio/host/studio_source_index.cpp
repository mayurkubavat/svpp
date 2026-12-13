// =============================================================================
// studio_source_index.cpp — Lightweight SystemVerilog Source Indexer & Code Tracer
// =============================================================================

#include "studio_source_index.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <queue>
#include <set>
#include <sstream>
#include <unordered_set>

#include "studio_controller_internal.hpp"

namespace svpp::studio {

namespace {

bool IsSvSourceExt(const std::filesystem::path& p) {
  const std::string ext = p.extension().string();
  return ext == ".sv" || ext == ".svh" || ext == ".v" || ext == ".vh";
}

bool IsFilelistExt(const std::filesystem::path& p) {
  const std::string ext = p.extension().string();
  return ext == ".f" || ext == ".flist" || ext == ".vc";
}

bool IsSkippedDirName(std::string_view name) {
  return name.empty() || name[0] == '.' || name == "build" || name == "node_modules" ||
         name == "obj_dir" || name == "repro" || name == "csrc" || name == "simv.daidir" ||
         name == "xcelium.d" || name == "work" || name == "dist" || name == "target" ||
         name == "third_party" || name == "__pycache__";
}

bool IsIdentStart(char c) {
  const auto u = static_cast<unsigned char>(c);
  return std::isalpha(u) != 0 || c == '_' || c == '$';
}

bool IsIdentChar(char c) {
  const auto u = static_cast<unsigned char>(c);
  return std::isalnum(u) != 0 || c == '_' || c == '$';
}

std::string Trim(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b])) != 0) {
    ++b;
  }
  size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) {
    --e;
  }
  return std::string(sv.substr(b, e - b));
}

std::string ExpandEnvVars(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '$' && i + 1u < raw.size()) {
      std::string var;
      size_t end = i + 1u;
      if (raw[end] == '{') {
        ++end;
        const size_t close = raw.find('}', end);
        if (close != std::string_view::npos) {
          var = std::string(raw.substr(end, close - end));
          end = close + 1u;
        }
      } else {
        while (end < raw.size() && IsIdentChar(raw[end])) {
          var.push_back(raw[end]);
          ++end;
        }
      }
      if (!var.empty()) {
        if (const char* val = std::getenv(var.c_str()); val != nullptr) {
          out.append(val);
        }
        i = end - 1u;
        continue;
      }
    }
    out.push_back(raw[i]);
  }
  return out;
}

bool IsSvKeyword(std::string_view w) {
  static const std::unordered_set<std::string_view> kKw = {
      "module",    "endmodule",   "interface",   "endinterface", "package",     "endpackage",
      "class",     "endclass",    "program",     "endprogram",   "function",    "endfunction",
      "task",      "endtask",     "begin",       "end",          "if",          "else",
      "case",      "casex",       "casez",       "endcase",      "default",     "for",
      "foreach",   "while",       "do",          "repeat",       "forever",     "return",
      "break",     "continue",    "fork",        "join",         "join_any",    "join_none",
      "always",    "always_ff",   "always_comb", "always_latch", "initial",     "final",
      "assign",    "force",       "release",     "posedge",      "negedge",     "edge",
      "input",     "output",      "inout",       "ref",          "logic",       "reg",
      "wire",      "bit",         "byte",        "shortint",     "int",         "longint",
      "integer",   "real",        "shortreal",   "realtime",     "time",        "string",
      "tri",       "tri0",        "tri1",        "var",          "const",       "signed",
      "unsigned",  "packed",      "struct",      "union",        "enum",        "typedef",
      "parameter", "localparam",  "specparam",   "genvar",       "generate",    "endgenerate",
      "import",    "export",      "extends",     "implements",   "virtual",     "static",
      "automatic", "protected",   "local",       "extern",       "pure",        "rand",
      "randc",     "constraint",  "covergroup",  "endgroup",     "coverpoint",  "cross",
      "property",  "endproperty", "sequence",    "endsequence",  "assert",      "assume",
      "cover",     "disable",     "iff",         "clocking",     "endclocking", "modport",
      "timescale", "include",     "define",      "ifdef",        "ifndef",      "endif",
      "elsif",     "undef",       "null",        "this",         "super",       "new",
      "void",      "chandle",     "event",       "wait",         "with",        "inside",
      "dist",      "solve",       "before",      "unique",       "priority",    "matches",
      "tagged",    "or",          "and",         "not",          "xor",         "nand",
      "nor",       "xnor",        "buf",         "supply0",      "supply1",     "pullup",
      "pulldown",
  };
  return kKw.contains(w);
}

bool IsTypeKeyword(std::string_view w) {
  return w == "logic" || w == "reg" || w == "wire" || w == "bit" || w == "int" || w == "integer" ||
         w == "tri" || w == "var" || w == "byte" || w == "shortint" || w == "longint" ||
         w == "real" || w == "time" || w == "signed" || w == "unsigned";
}

bool IsDirKeyword(std::string_view w) {
  return w == "input" || w == "output" || w == "inout";
}

struct Tok {
  std::string text;
  uint32_t line = 1;
  bool is_ident = false;
};

std::vector<Tok> TokenizeSv(std::string_view text) {
  std::vector<Tok> toks;
  toks.reserve(text.size() / 6u + 16u);
  uint32_t line = 1;
  const size_t n = text.size();
  size_t i = 0;
  while (i < n) {
    const char c = text[i];
    if (c == '\n') {
      ++line;
      ++i;
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      ++i;
      continue;
    }
    if (c == '/' && i + 1u < n && text[i + 1u] == '/') {
      i += 2u;
      while (i < n && text[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (c == '/' && i + 1u < n && text[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < n && !(text[i] == '*' && text[i + 1u] == '/')) {
        if (text[i] == '\n') {
          ++line;
        }
        ++i;
      }
      i = std::min(n, i + 2u);
      continue;
    }
    if (c == '"') {
      ++i;
      while (i < n && text[i] != '"') {
        if (text[i] == '\\' && i + 1u < n) {
          i += 2u;
          continue;
        }
        if (text[i] == '\n') {
          ++line;
        }
        ++i;
      }
      if (i < n) {
        ++i;
      }
      continue;
    }
    if (c == '`') {
      // Preprocessor directive: skip macro name token and keep scanning (skip rest of line for
      // `timescale / `include / `define / `ifdef / `ifndef / `endif).
      const size_t start = i + 1u;
      size_t j = start;
      while (j < n && IsIdentChar(text[j])) {
        ++j;
      }
      const std::string_view dir = text.substr(start, j - start);
      if (dir == "timescale" || dir == "include" || dir == "define" || dir == "ifdef" ||
          dir == "ifndef" || dir == "endif" || dir == "else" || dir == "elsif" || dir == "undef" ||
          dir == "default_nettype" || dir == "pragma") {
        while (j < n && text[j] != '\n') {
          if (text[j] == '\\' && j + 1u < n && text[j + 1u] == '\n') {
            ++line;
            j += 2u;
            continue;
          }
          ++j;
        }
      }
      i = j;
      continue;
    }
    if (IsIdentStart(c)) {
      const size_t start = i;
      ++i;
      while (i < n && IsIdentChar(text[i])) {
        ++i;
      }
      toks.push_back(Tok{
          .text = std::string(text.substr(start, i - start)),
          .line = line,
          .is_ident = true,
      });
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
      const size_t start = i;
      ++i;
      while (i < n && (std::isalnum(static_cast<unsigned char>(text[i])) != 0 || text[i] == '_' ||
                       text[i] == '\'')) {
        ++i;
      }
      toks.push_back(Tok{
          .text = std::string(text.substr(start, i - start)),
          .line = line,
          .is_ident = false,
      });
      continue;
    }
    // 2- and 3-char operators
    if (i + 2u < n) {
      const std::string_view s3 = text.substr(i, 3u);
      if (s3 == "===" || s3 == "!==" || s3 == "==?" || s3 == "!=?" || s3 == "<<<" || s3 == ">>>") {
        toks.push_back(Tok{.text = std::string(s3), .line = line, .is_ident = false});
        i += 3u;
        continue;
      }
    }
    if (i + 1u < n) {
      const std::string_view s2 = text.substr(i, 2u);
      if (s2 == "<=" || s2 == ">=" || s2 == "==" || s2 == "!=" || s2 == "&&" || s2 == "||" ||
          s2 == "::" || s2 == "->" || s2 == "|->" || s2 == "+=" || s2 == "-=" || s2 == "<<" ||
          s2 == ">>" || s2 == "+:" || s2 == "-:") {
        toks.push_back(Tok{.text = std::string(s2), .line = line, .is_ident = false});
        i += 2u;
        continue;
      }
    }
    toks.push_back(Tok{.text = std::string(1u, c), .line = line, .is_ident = false});
    ++i;
  }
  return toks;
}

std::vector<std::string> SplitLines(std::string_view text) {
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) {
      lines.push_back(Trim(text.substr(pos)));
      break;
    }
    lines.push_back(Trim(text.substr(pos, nl - pos)));
    pos = nl + 1u;
  }
  return lines;
}

std::string LineSnippet(const std::vector<std::string>& lines, uint32_t line_1based) {
  if (line_1based == 0u || static_cast<size_t>(line_1based) > lines.size()) {
    return "";
  }
  std::string s = lines[line_1based - 1u];
  if (s.size() > 140u) {
    s.resize(137u);
    s.append("...");
  }
  return s;
}

void CollectFilelistRecursive(const std::filesystem::path& flist_path,
                              std::vector<std::filesystem::path>& out,
                              std::unordered_set<std::string>& seen, int depth) {
  if (depth > 8 || out.size() >= 400u) {
    return;
  }
  std::ifstream in(flist_path);
  if (!in.is_open()) {
    return;
  }
  const std::filesystem::path base_dir = flist_path.parent_path();
  std::string line;
  while (std::getline(in, line)) {
    if (const size_t cpos = line.find("//"); cpos != std::string::npos) {
      line.resize(cpos);
    }
    if (const size_t hpos = line.find('#'); hpos != std::string::npos) {
      line.resize(hpos);
    }
    const std::string trimmed = Trim(line);
    if (trimmed.empty()) {
      continue;
    }
    std::istringstream iss(trimmed);
    std::string tok;
    while (iss >> tok) {
      if (tok == "-f" || tok == "-F") {
        std::string sub;
        if (iss >> sub) {
          std::filesystem::path sub_p(ExpandEnvVars(sub));
          if (sub_p.is_relative()) {
            sub_p = base_dir / sub_p;
          }
          std::error_code ec;
          const auto canon = std::filesystem::weakly_canonical(sub_p, ec);
          if (!ec && std::filesystem::is_regular_file(canon, ec)) {
            CollectFilelistRecursive(canon, out, seen, depth + 1);
          }
        }
        continue;
      }
      if (tok == "-y" || tok == "-v" || tok == "+incdir+" || tok == "-I" || tok == "-top" ||
          tok == "--top") {
        std::string skip;
        if (tok == "-y" || tok == "-v" || tok == "-I" || tok == "-top" || tok == "--top") {
          (void)(iss >> skip);
        }
        continue;
      }
      if (!tok.empty() && (tok[0] == '+' || tok[0] == '-')) {
        continue;
      }
      std::filesystem::path fp(ExpandEnvVars(tok));
      if (fp.is_relative()) {
        fp = base_dir / fp;
      }
      std::error_code ec;
      const auto canon = std::filesystem::weakly_canonical(fp, ec);
      if (!ec && std::filesystem::is_regular_file(canon, ec) && IsSvSourceExt(canon)) {
        const std::string key = canon.string();
        if (seen.insert(key).second && out.size() < 400u) {
          out.push_back(canon);
        }
      }
    }
  }
}

void CollectDirRecursive(const std::filesystem::path& dir, std::vector<std::filesystem::path>& out,
                         std::unordered_set<std::string>& seen, int depth) {
  if (depth > 5 || out.size() >= 400u) {
    return;
  }
  std::error_code ec;
  std::vector<std::filesystem::path> subdirs;
  for (const auto& entry : std::filesystem::directory_iterator(
           dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
    if (ec) {
      break;
    }
    std::error_code iec;
    const auto p = entry.path();
    const std::string fname = p.filename().string();
    if (entry.is_directory(iec)) {
      if (!IsSkippedDirName(fname)) {
        subdirs.push_back(p);
      }
    } else if (entry.is_regular_file(iec) && IsSvSourceExt(p)) {
      const auto canon = std::filesystem::weakly_canonical(p, iec);
      const auto& chosen = iec ? p : canon;
      const std::string key = chosen.string();
      if (seen.insert(key).second && out.size() < 400u) {
        out.push_back(chosen);
      }
    }
  }
  std::ranges::sort(subdirs);
  for (const auto& sub : subdirs) {
    CollectDirRecursive(sub, out, seen, depth + 1);
  }
}

bool FileDeclaresAnyScope(const std::filesystem::path& file,
                          const std::unordered_set<std::string>& targets) {
  std::ifstream in(file);
  if (!in.is_open()) {
    return false;
  }
  std::string line;
  uint32_t lines_read = 0;
  while (lines_read < 200u && std::getline(in, line)) {
    ++lines_read;
    const std::string t = Trim(line);
    if (t.empty() || t.starts_with("//")) {
      continue;
    }
    std::istringstream iss(t);
    std::string kw;
    std::string name;
    if (!(iss >> kw >> name)) {
      continue;
    }
    if (kw == "module" || kw == "interface" || kw == "program") {
      // Strip trailing `(` or `#` or `;`
      size_t end = 0;
      while (end < name.size() && IsIdentChar(name[end])) {
        ++end;
      }
      if (end > 0u && targets.contains(name.substr(0, end))) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

Result<std::vector<std::filesystem::path>> SourceCodeIndex::CollectFiles(
    const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("source path not found: '{}'", path.string())));
  }
  std::vector<std::filesystem::path> files;
  std::unordered_set<std::string> seen;
  if (std::filesystem::is_directory(path, ec)) {
    CollectDirRecursive(path, files, seen, 0);
  } else if (IsFilelistExt(path)) {
    CollectFilelistRecursive(path, files, seen, 0);
  } else if (IsSvSourceExt(path)) {
    const auto canon = std::filesystem::weakly_canonical(path, ec);
    files.push_back(ec ? path : canon);
  } else {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("unsupported source attachment '{}': expected directory, .f filelist, or "
                    ".sv/.svh/.v/.vh file",
                    path.filename().string())));
  }
  std::ranges::sort(files, [](const std::filesystem::path& a, const std::filesystem::path& b) {
    return a.string() < b.string();
  });
  if (files.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("no SystemVerilog/Verilog files found in '{}'", path.string())));
  }
  return files;
}

std::optional<std::filesystem::path> SourceCodeIndex::DetectCompanionSourceDir(
    const std::filesystem::path& wave_path, const std::vector<std::string>& top_scopes) {
  std::unordered_set<std::string> targets;
  for (const std::string& s : top_scopes) {
    if (!s.empty() && s != "top" && s != "$root" && s != "uvm_pkg") {
      targets.insert(s);
    }
  }
  if (targets.empty()) {
    return std::nullopt;
  }
  std::vector<std::filesystem::path> candidates;
  const auto parent = wave_path.parent_path();
  if (!parent.empty()) {
    candidates.push_back(parent);
    const std::string pname = parent.filename().string();
    if ((pname == "sim" || pname == "out" || pname == "waves" || pname == "run" ||
         pname == "build") &&
        parent.has_parent_path()) {
      candidates.push_back(parent.parent_path());
    }
  }
  for (const auto& dir : candidates) {
    auto files_res = CollectFiles(dir);
    if (!files_res.has_value()) {
      continue;
    }
    for (const auto& f : *files_res) {
      if (FileDeclaresAnyScope(f, targets)) {
        return dir;
      }
    }
  }
  return std::nullopt;
}

void SourceCodeIndex::Clear() noexcept {
  files_.clear();
  units_.clear();
  unit_by_name_.clear();
  scope_to_unit_.clear();
  unit_to_scopes_.clear();
}

void SourceCodeIndex::Build(const std::unordered_map<std::string, std::string>& source_texts,
                            const wavedb::WaveDb& wavedb) {
  Clear();
  std::vector<std::string> sorted_paths;
  sorted_paths.reserve(source_texts.size());
  for (const auto& [p, _] : source_texts) {
    sorted_paths.push_back(p);
  }
  std::ranges::sort(sorted_paths);
  for (const std::string& p : sorted_paths) {
    if (const auto it = source_texts.find(p); it != source_texts.end()) {
      IndexSingleFile(p, it->second);
    }
  }
  BuildScopeBindings(wavedb);
}

void SourceCodeIndex::IndexSingleFile(const std::string& path, const std::string& text) {
  const std::vector<std::string> lines = SplitLines(text);
  const std::vector<Tok> toks = TokenizeSv(text);

  const std::filesystem::path fs_p(path);
  IndexedFileInfo finfo;
  finfo.path = path;
  finfo.name = fs_p.filename().string();
  finfo.dir = fs_p.parent_path().filename().string();
  finfo.line_count = static_cast<uint32_t>(lines.size());

  const size_t file_idx = files_.size();
  files_.push_back(std::move(finfo));

  std::vector<size_t> unit_stack;
  std::string cur_proc_kind;
  bool proc_awaiting_body = false;
  int proc_begin_depth = 0;
  int paren_depth = 0;

  auto add_signal_unique = [&](IndexedUnit& u, std::string name, std::string dir, uint32_t ln) {
    if (name.empty() || IsSvKeyword(name)) {
      return;
    }
    for (auto& existing : u.signals) {
      if (existing.name == name) {
        if (existing.direction == "internal" && dir != "internal") {
          existing.direction = std::move(dir);
        }
        return;
      }
    }
    u.signals.push_back(IndexedSignalDecl{
        .name = std::move(name),
        .direction = std::move(dir),
        .line = ln,
        .snippet = LineSnippet(lines, ln),
    });
  };

  const size_t n = toks.size();
  for (size_t i = 0; i < n; ++i) {
    const Tok& tk = toks[i];

    // Track unit boundaries (`module` / `interface` / `package` / `class` / `program`)
    if (tk.is_ident && (tk.text == "module" || tk.text == "interface" || tk.text == "package" ||
                        tk.text == "class" || tk.text == "program")) {
      // Skip `virtual interface` or `typedef class`
      const bool prev_is_virtual = (i > 0u && toks[i - 1u].text == "virtual");
      const bool prev_is_typedef = (i > 0u && toks[i - 1u].text == "typedef");
      if (!prev_is_virtual && !prev_is_typedef) {
        size_t name_idx = i + 1u;
        std::string unit_kind = tk.text;
        if (name_idx < n && (toks[name_idx].text == "automatic" ||
                             toks[name_idx].text == "static" || toks[name_idx].text == "class")) {
          if (tk.text == "interface" && toks[name_idx].text == "class") {
            unit_kind = "class";
          }
          ++name_idx;
        }
        if (name_idx < n && toks[name_idx].is_ident && !IsSvKeyword(toks[name_idx].text)) {
          IndexedUnit u;
          u.kind = std::move(unit_kind);
          u.name = toks[name_idx].text;
          u.file = path;
          u.line = tk.line;
          u.end_line = static_cast<uint32_t>(lines.size());
          const size_t uidx = units_.size();
          unit_by_name_.emplace(u.name, uidx);
          units_.push_back(std::move(u));
          files_[file_idx].unit_indices.push_back(uidx);
          unit_stack.push_back(uidx);
          cur_proc_kind.clear();
          proc_awaiting_body = false;
          proc_begin_depth = 0;
          paren_depth = 0;
          i = name_idx;
          continue;
        }
      }
    }

    if (tk.is_ident &&
        (tk.text == "endmodule" || tk.text == "endinterface" || tk.text == "endpackage" ||
         tk.text == "endclass" || tk.text == "endprogram")) {
      const std::string_view expected_kind = std::string_view(tk.text).substr(3u);
      while (!unit_stack.empty()) {
        const size_t top_idx = unit_stack.back();
        units_[top_idx].end_line = tk.line;
        unit_stack.pop_back();
        if (units_[top_idx].kind == expected_kind) {
          break;
        }
      }
      cur_proc_kind.clear();
      proc_awaiting_body = false;
      proc_begin_depth = 0;
      paren_depth = 0;
      continue;
    }

    if (unit_stack.empty()) {
      continue;
    }
    IndexedUnit& unit = units_[unit_stack.back()];

    // Track parentheses & begin/end depth for procedural blocks
    if (tk.text == "(") {
      ++paren_depth;
      continue;
    }
    if (tk.text == ")") {
      paren_depth = std::max(0, paren_depth - 1);
      continue;
    }
    if (tk.is_ident && tk.text == "begin") {
      if (!cur_proc_kind.empty()) {
        proc_awaiting_body = false;
        ++proc_begin_depth;
      }
      continue;
    }
    if (tk.is_ident && tk.text == "end") {
      if (proc_begin_depth > 0) {
        --proc_begin_depth;
        if (proc_begin_depth == 0 && cur_proc_kind != "task" && cur_proc_kind != "function") {
          cur_proc_kind.clear();
          proc_awaiting_body = false;
        }
      }
      continue;
    }
    if (tk.is_ident && (tk.text == "endtask" || tk.text == "endfunction")) {
      cur_proc_kind.clear();
      proc_awaiting_body = false;
      proc_begin_depth = 0;
      continue;
    }
    if (tk.text == ";" && proc_awaiting_body && proc_begin_depth == 0 && paren_depth == 0) {
      const bool followed_by_else = (i + 1u < n && toks[i + 1u].text == "else");
      if (!followed_by_else) {
        cur_proc_kind.clear();
        proc_awaiting_body = false;
      }
      continue;
    }

    // Virtual interface field declaration: `virtual [interface] <iface_type> <var_name>;`
    if (tk.is_ident && tk.text == "virtual" && i + 2u < n) {
      size_t j = i + 1u;
      if (j < n && toks[j].text == "interface") {
        ++j;
      }
      if (j + 1u < n && toks[j].is_ident && !IsSvKeyword(toks[j].text) && toks[j + 1u].is_ident &&
          !IsSvKeyword(toks[j + 1u].text)) {
        unit.vif_fields.emplace_back(toks[j + 1u].text, toks[j].text);
        add_signal_unique(unit, toks[j + 1u].text, "internal", tk.line);
      }
      continue;
    }

    // Procedural block headers
    if (tk.is_ident && (tk.text == "always_ff" || tk.text == "always_comb" ||
                        tk.text == "always_latch" || tk.text == "always" || tk.text == "initial" ||
                        tk.text == "task" || tk.text == "function")) {
      cur_proc_kind = tk.text;
      proc_awaiting_body = (tk.text != "task" && tk.text != "function");
      proc_begin_depth = 0;
      continue;
    }

    // Signal & port declarations (`input`/`output`/`inout`/`logic`/`reg`/`wire`/`bit`/`parameter`)
    if (tk.is_ident && (IsDirKeyword(tk.text) || IsTypeKeyword(tk.text) || tk.text == "parameter" ||
                        tk.text == "localparam")) {
      std::string dir =
          IsDirKeyword(tk.text)
              ? tk.text
              : ((tk.text == "parameter" || tk.text == "localparam") ? "param" : "internal");
      // Skip `function logic ...` / `task ...` return types when `cur_proc_kind` just started at
      // same line? Keep simple: scan forward until `;` or `,` (inside port list) or `)`
      size_t j = i + 1u;
      while (j < n && (IsDirKeyword(toks[j].text) || IsTypeKeyword(toks[j].text) ||
                       toks[j].text == "var" || toks[j].text == "const")) {
        if (IsDirKeyword(toks[j].text)) {
          dir = toks[j].text;
        }
        ++j;
      }
      // Skip optional packed dimensions `[...]` or type name before identifier
      int brk = 0;
      std::vector<std::pair<std::string, uint32_t>> decl_names;
      bool saw_eq = false;
      while (j < n) {
        const std::string& t = toks[j].text;
        if (t == "[") {
          ++brk;
        } else if (t == "]") {
          brk = std::max(0, brk - 1);
        } else if (brk == 0) {
          if (t == ";") {
            break;
          }
          if (paren_depth > 0 && t == ")") {
            break;
          }
          if (t == "=") {
            saw_eq = true;
          } else if (t == ",") {
            saw_eq = false;
            // In ANSI port list `(input logic a, output logic b)`, stop at next direction/type
            if (paren_depth > 0 && j + 1u < n &&
                (IsDirKeyword(toks[j + 1u].text) || IsTypeKeyword(toks[j + 1u].text) ||
                 toks[j + 1u].text == "parameter")) {
              break;
            }
          } else if (!saw_eq && toks[j].is_ident && !IsSvKeyword(t)) {
            // If followed by another identifier (user-defined typedef like `tlp_t my_sig`), skip
            // the typedef and take the variable name.
            if (j + 1u < n && toks[j + 1u].is_ident && !IsSvKeyword(toks[j + 1u].text)) {
              ++j;
              continue;
            }
            decl_names.emplace_back(t, toks[j].line);
          }
        }
        ++j;
      }
      for (const auto& [nm, ln] : decl_names) {
        add_signal_unique(unit, nm, dir, ln);
      }
      // Don't jump past `=` initializer if it's a `logic x = expr;`? Safe to advance to `j` if
      // no `=`, or leave `i` at `j` for pure declarations.
      if (!saw_eq) {
        i = (j < n && toks[j].text == ")") ? (j - 1u) : j;
      }
      continue;
    }

    // Continuous assignment: `assign <lhs> = <rhs>;`
    if (tk.is_ident && tk.text == "assign") {
      size_t j = i + 1u;
      std::string lhs_base;
      std::string lhs_member;
      if (j < n && toks[j].is_ident && !IsSvKeyword(toks[j].text)) {
        lhs_base = toks[j].text;
        ++j;
        if (j + 1u < n && toks[j].text == "." && toks[j + 1u].is_ident) {
          lhs_member = toks[j + 1u].text;
          j += 2u;
        }
      }
      while (j < n && toks[j].text != "=" && toks[j].text != ";") {
        ++j;
      }
      if (j < n && toks[j].text == "=") {
        const uint32_t assign_line = tk.line;
        ++j;
        IndexedWriteSite ws;
        ws.lhs_base = lhs_base;
        ws.lhs_member = lhs_member;
        ws.process_kind = "assign";
        ws.line = assign_line;
        ws.snippet = LineSnippet(lines, assign_line);
        std::unordered_set<std::string> seen_rhs;
        while (j < n && toks[j].text != ";") {
          if (toks[j].is_ident && !IsSvKeyword(toks[j].text)) {
            std::string ref_base = toks[j].text;
            std::string ref_member;
            if (j + 2u < n && toks[j + 1u].text == "." && toks[j + 2u].is_ident) {
              ref_member = toks[j + 2u].text;
              j += 2u;
            }
            const std::string full =
                ref_member.empty() ? ref_base : fmt::format("{}.{}", ref_base, ref_member);
            if (seen_rhs.insert(full).second) {
              ws.rhs_tokens.push_back(full);
              unit.reads.push_back(IndexedReadSite{
                  .target_base = std::move(ref_base),
                  .target_member = std::move(ref_member),
                  .write_target =
                      lhs_member.empty() ? lhs_base : fmt::format("{}.{}", lhs_base, lhs_member),
                  .process_kind = "assign",
                  .line = assign_line,
                  .snippet = ws.snippet,
              });
            }
          }
          ++j;
        }
        if (!ws.lhs_base.empty()) {
          unit.writes.push_back(std::move(ws));
        }
        i = j;
      }
      continue;
    }

    // Procedural assignment (`lhs <= rhs;` or `lhs = rhs;`) inside a procedural block (`paren_depth
    // == 0` so we never mistake `if (a <= b)` for a non-blocking assignment!)
    if (!cur_proc_kind.empty() && paren_depth == 0 && tk.is_ident && !IsSvKeyword(tk.text)) {
      size_t j = i + 1u;
      std::string lhs_base = tk.text;
      std::string lhs_member;
      if (j + 1u < n && toks[j].text == "." && toks[j + 1u].is_ident) {
        lhs_member = toks[j + 1u].text;
        j += 2u;
      }
      // Skip optional bit/array select `[...]` on LHS
      while (j < n && toks[j].text == "[") {
        int b = 1;
        ++j;
        while (j < n && b > 0) {
          if (toks[j].text == "[") {
            ++b;
          } else if (toks[j].text == "]") {
            --b;
          }
          ++j;
        }
      }
      if (j < n && (toks[j].text == "<=" || toks[j].text == "=")) {
        const uint32_t stmt_line = tk.line;
        ++j;
        IndexedWriteSite ws;
        ws.lhs_base = lhs_base;
        ws.lhs_member = lhs_member;
        ws.process_kind = cur_proc_kind;
        ws.line = stmt_line;
        ws.snippet = LineSnippet(lines, stmt_line);
        std::unordered_set<std::string> seen_rhs;
        while (j < n && toks[j].text != ";") {
          if (toks[j].is_ident && !IsSvKeyword(toks[j].text)) {
            std::string ref_base = toks[j].text;
            std::string ref_member;
            if (j + 2u < n && toks[j + 1u].text == "." && toks[j + 2u].is_ident) {
              ref_member = toks[j + 2u].text;
              j += 2u;
            }
            const std::string full =
                ref_member.empty() ? ref_base : fmt::format("{}.{}", ref_base, ref_member);
            if (seen_rhs.insert(full).second) {
              ws.rhs_tokens.push_back(full);
              unit.reads.push_back(IndexedReadSite{
                  .target_base = std::move(ref_base),
                  .target_member = std::move(ref_member),
                  .write_target =
                      lhs_member.empty() ? lhs_base : fmt::format("{}.{}", lhs_base, lhs_member),
                  .process_kind = cur_proc_kind,
                  .line = stmt_line,
                  .snippet = ws.snippet,
              });
            }
          }
          ++j;
        }
        unit.writes.push_back(std::move(ws));
        if (proc_awaiting_body && proc_begin_depth == 0) {
          const bool followed_by_else = (j + 1u < n && toks[j + 1u].text == "else");
          if (!followed_by_else) {
            cur_proc_kind.clear();
            proc_awaiting_body = false;
          }
        }
        i = j;
        continue;
      }
    }

    // Condition / control reads inside `if (...)` / `case (...)`
    if (!cur_proc_kind.empty() && tk.is_ident &&
        (tk.text == "if" || tk.text == "case" || tk.text == "casex" || tk.text == "casez") &&
        i + 1u < n && toks[i + 1u].text == "(") {
      size_t j = i + 2u;
      int p = 1;
      std::unordered_set<std::string> seen_cond;
      while (j < n && p > 0) {
        if (toks[j].text == "(") {
          ++p;
        } else if (toks[j].text == ")") {
          --p;
        } else if (toks[j].is_ident && !IsSvKeyword(toks[j].text)) {
          std::string ref_base = toks[j].text;
          std::string ref_member;
          if (j + 2u < n && toks[j + 1u].text == "." && toks[j + 2u].is_ident) {
            ref_member = toks[j + 2u].text;
            j += 2u;
          }
          const std::string full =
              ref_member.empty() ? ref_base : fmt::format("{}.{}", ref_base, ref_member);
          if (seen_cond.insert(full).second) {
            unit.reads.push_back(IndexedReadSite{
                .target_base = std::move(ref_base),
                .target_member = std::move(ref_member),
                .write_target = "",
                .process_kind = cur_proc_kind,
                .line = toks[j].line,
                .snippet = LineSnippet(lines, toks[j].line),
            });
          }
        }
        ++j;
      }
      continue;
    }

    // Module / interface instantiation at structural scope:
    // `<target_unit> [#(...)] <inst_name> ( .port(expr), ... );`
    if (cur_proc_kind.empty() && paren_depth == 0 &&
        (unit.kind == "module" || unit.kind == "interface" || unit.kind == "program") &&
        tk.is_ident && !IsSvKeyword(tk.text)) {
      size_t j = i + 1u;
      if (j < n && toks[j].text == "#" && j + 1u < n && toks[j + 1u].text == "(") {
        j += 2u;
        int p = 1;
        while (j < n && p > 0) {
          if (toks[j].text == "(") {
            ++p;
          } else if (toks[j].text == ")") {
            --p;
          }
          ++j;
        }
      }
      if (j + 1u < n && toks[j].is_ident && !IsSvKeyword(toks[j].text) &&
          toks[j + 1u].text == "(") {
        IndexedInstantiation inst;
        inst.target_unit = tk.text;
        inst.inst_name = toks[j].text;
        inst.line = tk.line;
        j += 2u;
        int p = 1;
        while (j < n && p > 0) {
          if (toks[j].text == "(") {
            ++p;
            ++j;
            continue;
          }
          if (toks[j].text == ")") {
            --p;
            ++j;
            continue;
          }
          // Named port connection `.port_name ( actual_expr )`
          if (p == 1 && toks[j].text == "." && j + 2u < n && toks[j + 1u].is_ident &&
              toks[j + 2u].text == "(") {
            const std::string port_name = toks[j + 1u].text;
            const uint32_t conn_line = toks[j + 1u].line;
            j += 3u;
            int ep = 1;
            std::string expr;
            while (j < n && ep > 0) {
              if (toks[j].text == "(") {
                ++ep;
                expr.push_back('(');
              } else if (toks[j].text == ")") {
                --ep;
                if (ep > 0) {
                  expr.push_back(')');
                }
              } else {
                expr.append(toks[j].text);
              }
              ++j;
            }
            if (!expr.empty()) {
              inst.ports.push_back(IndexedPortConn{
                  .port_name = port_name,
                  .actual_expr = std::move(expr),
                  .line = conn_line,
                  .snippet = LineSnippet(lines, conn_line),
              });
            }
            continue;
          }
          ++j;
        }
        if (j < n && toks[j].text == ";") {
          unit.instances.push_back(std::move(inst));
          i = j;
        }
      }
    }
  }
}

void SourceCodeIndex::BuildScopeBindings(const wavedb::WaveDb& wavedb) {
  scope_to_unit_.clear();
  unit_to_scopes_.clear();

  std::set<std::string> scopes;
  for (const auto& sig : wavedb.Signals()) {
    size_t dot = sig.path.find('.');
    while (dot != std::string::npos) {
      scopes.insert(sig.path.substr(0, dot));
      dot = sig.path.find('.', dot + 1u);
    }
  }

  auto bind_scope = [&](const std::string& scope, size_t uidx) {
    if (scope_to_unit_.contains(scope)) {
      return;
    }
    scope_to_unit_.emplace(scope, uidx);
    unit_to_scopes_[uidx].push_back(scope);
  };

  // Seed direct name matches (e.g. `tb_pcie7_uvm` or `top.tb_pcie7_uvm`)
  std::queue<std::pair<std::string, size_t>> bfs;
  for (const std::string& sc : scopes) {
    const size_t last_dot = sc.rfind('.');
    const std::string_view leaf = (last_dot == std::string::npos)
                                      ? std::string_view(sc)
                                      : std::string_view(sc).substr(last_dot + 1u);
    if (const auto uidx = FindUnitByName(leaf); uidx.has_value()) {
      bind_scope(sc, *uidx);
      bfs.emplace(sc, *uidx);
    }
  }

  // Propagate downward through module/interface instantiations
  while (!bfs.empty()) {
    const auto [parent_scope, parent_uidx] = bfs.front();
    bfs.pop();
    const IndexedUnit& parent = units_[parent_uidx];
    for (const IndexedInstantiation& inst : parent.instances) {
      const auto child_uidx = FindUnitByName(inst.target_unit);
      if (!child_uidx.has_value()) {
        continue;
      }
      const std::string child_scope = fmt::format("{}.{}", parent_scope, inst.inst_name);
      if (scopes.contains(child_scope) && !scope_to_unit_.contains(child_scope)) {
        bind_scope(child_scope, *child_uidx);
        bfs.emplace(child_scope, *child_uidx);
      }
    }
  }
}

std::optional<size_t> SourceCodeIndex::FindUnitByName(std::string_view name) const {
  if (const auto it = unit_by_name_.find(std::string(name)); it != unit_by_name_.end()) {
    return it->second;
  }
  return std::nullopt;
}

std::optional<size_t> SourceCodeIndex::FindUnitAtLocation(std::string_view file,
                                                          uint32_t line) const {
  std::optional<size_t> best;
  uint32_t best_span = UINT32_MAX;
  for (size_t i = 0; i < units_.size(); ++i) {
    const IndexedUnit& u = units_[i];
    if (u.file != file) {
      continue;
    }
    if (line == 0u) {
      return i;
    }
    if (line >= u.line && line <= u.end_line) {
      const uint32_t span = u.end_line - u.line;
      if (!best.has_value() || span <= best_span) {
        best = i;
        best_span = span;
      }
    }
  }
  return best;
}

std::vector<std::string> SourceCodeIndex::ScopesForUnit(size_t unit_idx) const {
  if (const auto it = unit_to_scopes_.find(unit_idx); it != unit_to_scopes_.end()) {
    return it->second;
  }
  return {};
}

std::string SourceCodeIndex::LookupPortDirection(std::string_view unit_name,
                                                 std::string_view port_name) const {
  const auto uidx = FindUnitByName(unit_name);
  if (!uidx.has_value()) {
    return "";
  }
  for (const IndexedSignalDecl& sd : units_[*uidx].signals) {
    if (sd.name == port_name) {
      return sd.direction;
    }
  }
  return "";
}

}  // namespace svpp::studio
