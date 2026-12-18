// =============================================================================
// config_libmap.cpp — IEEE 1800-2023 Clause 33 Config/lib.map & §33.7 Cell Search
// =============================================================================

#include "config_libmap.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <deque>
#include <fstream>
#include <sstream>

#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::string MakeLibMangledName(std::string_view lib, std::string_view cell) {
  std::string out;
  out.reserve(kLibManglePrefix.size() + lib.size() + 2u + cell.size());
  out.append(kLibManglePrefix);
  out.append(lib);
  out.append("__");
  out.append(cell);
  return out;
}

std::optional<std::pair<std::string_view, std::string_view>> SplitLibMangledName(
    std::string_view raw) noexcept {
  if (!raw.starts_with(kLibManglePrefix)) {
    return std::nullopt;
  }
  const std::string_view rest = raw.substr(kLibManglePrefix.size());
  const size_t sep = rest.find("__");
  if (sep == std::string_view::npos || sep == 0u || sep + 2u >= rest.size()) {
    return std::nullopt;
  }
  return std::pair<std::string_view, std::string_view>{rest.substr(0, sep), rest.substr(sep + 2u)};
}

std::string_view StripLibMangle(std::string_view raw) noexcept {
  if (const auto sp = SplitLibMangledName(raw); sp.has_value()) {
    return sp->second;
  }
  return raw;
}

std::optional<std::string> ConfigLibState::FindCellInLib(std::string_view lib,
                                                         std::string_view cell) const {
  const auto lit = lib_cells.find(std::string(lib));
  if (lit == lib_cells.end()) {
    return std::nullopt;
  }
  const auto cit = lit->second.find(std::string(cell));
  if (cit == lit->second.end()) {
    return std::nullopt;
  }
  return cit->second;
}

std::optional<std::string> ConfigLibState::ResolveCellInLiblist(
    std::string_view cell, const std::vector<std::string>& liblist) const {
  for (const std::string& lib : liblist) {
    if (auto found = FindCellInLib(lib, cell); found.has_value()) {
      return found;
    }
  }
  for (const std::string& lib : default_liblist) {
    if (auto found = FindCellInLib(lib, cell); found.has_value()) {
      return found;
    }
  }
  return std::nullopt;
}

namespace {

bool GlobMatch(std::string_view pat, std::string_view str) noexcept {
  size_t pi = 0u;
  size_t si = 0u;
  size_t star_p = std::string_view::npos;
  size_t star_s = 0u;
  while (si < str.size()) {
    if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == str[si])) {
      ++pi;
      ++si;
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_p = pi++;
      star_s = si;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1u;
      si = ++star_s;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') {
    ++pi;
  }
  return pi == pat.size();
}

std::vector<std::filesystem::path> ExpandFilePathSpec(const std::filesystem::path& base_dir,
                                                      std::string_view raw_spec) {
  std::filesystem::path spec(raw_spec);
  if (spec.is_relative()) {
    spec = base_dir / spec;
  }
  const std::string fname = spec.filename().string();
  if (fname.find('*') == std::string::npos && fname.find('?') == std::string::npos) {
    return {spec.lexically_normal()};
  }
  const std::filesystem::path dir = spec.parent_path().empty() ? base_dir : spec.parent_path();
  std::vector<std::filesystem::path> matched;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) {
    return matched;
  }
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.is_regular_file(ec) && GlobMatch(fname, entry.path().filename().string())) {
      matched.push_back(entry.path().lexically_normal());
    }
  }
  std::ranges::sort(matched);
  return matched;
}

std::vector<std::string> TokenizeLibMap(std::string_view text) {
  std::vector<std::string> toks;
  size_t i = 0u;
  while (i < text.size()) {
    const auto c = static_cast<unsigned char>(text[i]);
    if (std::isspace(c) != 0) {
      ++i;
      continue;
    }
    if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '/') {
      i += 2u;
      while (i < text.size() && text[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < text.size() && (text[i] != '*' || text[i + 1u] != '/')) {
        ++i;
      }
      i = std::min(i + 2u, text.size());
      continue;
    }
    if (text[i] == ',' || text[i] == ';') {
      toks.emplace_back(1u, text[i]);
      ++i;
      continue;
    }
    if (text[i] == '"') {
      ++i;
      std::string lit;
      while (i < text.size() && text[i] != '"') {
        if (text[i] == '\\' && i + 1u < text.size()) {
          ++i;
        }
        lit.push_back(text[i++]);
      }
      if (i < text.size() && text[i] == '"') {
        ++i;
      }
      toks.push_back(std::move(lit));
      continue;
    }
    const size_t start = i;
    while (i < text.size()) {
      const char ch = text[i];
      if (std::isspace(static_cast<unsigned char>(ch)) != 0 || ch == ',' || ch == ';') {
        break;
      }
      if (ch == '/' && i + 1u < text.size() && text[i + 1u] == '/') {
        break;
      }
      ++i;
    }
    toks.emplace_back(text.substr(start, i - start));
  }
  return toks;
}

void ScanCelldefineModulesInText(std::string_view text, std::unordered_set<std::string>& out) {
  bool in_cell = false;
  size_t i = 0u;
  auto is_id_start = [](char ch) {
    const auto u = static_cast<unsigned char>(ch);
    return std::isalpha(u) != 0 || ch == '_';
  };
  auto is_id_char = [](char ch) {
    const auto u = static_cast<unsigned char>(ch);
    return std::isalnum(u) != 0 || ch == '_' || ch == '$';
  };
  while (i < text.size()) {
    if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '/') {
      while (i < text.size() && text[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < text.size() && (text[i] != '*' || text[i + 1u] != '/')) {
        ++i;
      }
      i = std::min(i + 2u, text.size());
      continue;
    }
    if (text[i] == '"') {
      ++i;
      while (i < text.size() && text[i] != '"') {
        if (text[i] == '\\' && i + 1u < text.size()) {
          ++i;
        }
        ++i;
      }
      if (i < text.size()) {
        ++i;
      }
      continue;
    }
    if (text[i] == '`') {
      ++i;
      const size_t start = i;
      while (i < text.size() && is_id_char(text[i])) {
        ++i;
      }
      const std::string_view dir = text.substr(start, i - start);
      if (dir == "celldefine") {
        in_cell = true;
      } else if (dir == "endcelldefine") {
        in_cell = false;
      }
      continue;
    }
    if (in_cell && is_id_start(text[i])) {
      const size_t start = i;
      while (i < text.size() && is_id_char(text[i])) {
        ++i;
      }
      const std::string_view kw = text.substr(start, i - start);
      if (kw == "module" || kw == "macromodule") {
        size_t j = i;
        while (j < text.size() && std::isspace(static_cast<unsigned char>(text[j])) != 0) {
          ++j;
        }
        // Skip optional `static` / `automatic` lifetime qualifier.
        if (j < text.size() && is_id_start(text[j])) {
          const size_t nstart = j;
          while (j < text.size() && is_id_char(text[j])) {
            ++j;
          }
          std::string_view name = text.substr(nstart, j - nstart);
          if (name == "static" || name == "automatic") {
            while (j < text.size() && std::isspace(static_cast<unsigned char>(text[j])) != 0) {
              ++j;
            }
            const size_t n2 = j;
            while (j < text.size() && is_id_char(text[j])) {
              ++j;
            }
            name = text.substr(n2, j - n2);
          }
          if (!name.empty()) {
            out.emplace(name);
          }
        }
      }
      continue;
    }
    ++i;
  }
}

Result<lang::CompilationUnit> ParseSingleFileIntoCu(lang::SourceManager& sources,
                                                    const std::filesystem::path& file_path,
                                                    const lang::PreprocessOptions& pp_opts,
                                                    const lang::FeatureFlags& parse_features,
                                                    DiagnosticBag& diags) {
  auto fid = sources.LoadFile(file_path);
  if (!fid.has_value()) {
    return std::unexpected(fid.error());
  }
  lang::PreprocessOptions local_pp = pp_opts;
  local_pp.diagnostics = &diags;
  lang::Preprocessor pp(sources, local_pp);
  SVPP_ASSIGN_OR_RETURN(auto pp_out, pp.PreprocessFiles({*fid}));
  SVPP_ASSIGN_OR_RETURN(auto sub_cu, lang::ParseTokens(pp_out, parse_features, &sources, &diags));
  SVPP_RETURN_IF_ERROR(ResolveClassConstants(sub_cu, pp_out.tokens));
  NormalizeSequenceEvents(sub_cu);
  return sub_cu;
}

void CollectReferencedModulesInItems(const std::vector<lang::ModuleItem>& items,
                                     std::vector<std::string>& out,
                                     std::unordered_set<std::string>& seen) {
  auto add = [&](const std::string& name) {
    if (!name.empty() && seen.insert(name).second) {
      out.push_back(name);
    }
  };
  for (const lang::ModuleItem& item : items) {
    if (const auto* mi = std::get_if<lang::ModuleInstDecl>(&item.node); mi != nullptr) {
      add(mi->module_type);
    } else if (const auto* bd = std::get_if<lang::BindDecl>(&item.node); bd != nullptr) {
      add(bd->inst.module_type);
    } else if (const auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectReferencedModulesInItems(gif->then_items, out, seen);
      CollectReferencedModulesInItems(gif->else_items, out, seen);
    } else if (const auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectReferencedModulesInItems(gfor->body_items, out, seen);
    }
  }
}

void CollectReferencedModules(const lang::CompilationUnit& cu, std::vector<std::string>& out,
                              std::unordered_set<std::string>& seen) {
  auto add = [&](const std::string& name) {
    if (!name.empty() && seen.insert(name).second) {
      out.push_back(name);
    }
  };
  CollectReferencedModulesInItems(cu.unit_items, out, seen);
  for (const lang::ModuleDecl& m : cu.modules) {
    CollectReferencedModulesInItems(m.items, out, seen);
  }
  for (const lang::ConfigDecl& cfg : cu.configs) {
    for (const auto& [lib, cell] : cfg.design_cells) {
      (void)lib;
      add(cell);
    }
    for (const lang::ConfigRuleDecl& rule : cfg.rules) {
      if (!rule.use_cell.empty()) {
        add(rule.use_cell);
      }
    }
  }
}

std::optional<size_t> SelectActiveConfigIndex(const lang::CompilationUnit& cu,
                                              const CompileOptions& options,
                                              const ConfigLibState& state) {
  if (options.config_name.has_value()) {
    for (size_t i = 0u; i < cu.configs.size(); ++i) {
      if (cu.configs[i].name == *options.config_name) {
        return i;
      }
    }
    return std::nullopt;
  }
  if (options.top_module.has_value()) {
    const bool top_is_mod = state.primary_modules.contains(*options.top_module) ||
                            state.logical_to_canonical.contains(*options.top_module);
    if (!top_is_mod) {
      for (size_t i = 0u; i < cu.configs.size(); ++i) {
        if (cu.configs[i].name == *options.top_module) {
          return i;
        }
      }
    } else if (cu.configs.size() == 1u) {
      for (const auto& [lib, cell] : cu.configs.front().design_cells) {
        (void)lib;
        if (cell == *options.top_module) {
          return 0u;
        }
      }
    }
  } else if (cu.configs.size() == 1u) {
    return 0u;
  }
  return std::nullopt;
}

void RegisterLibOrder(ConfigLibState& state, const std::string& lib) {
  if (std::ranges::find(state.lib_order, lib) == state.lib_order.end()) {
    state.lib_order.push_back(lib);
  }
}

void MergePackagesIfMissing(lang::CompilationUnit& dst, lang::CompilationUnit& src) {
  std::unordered_set<std::string> existing;
  for (const lang::PackageDecl& p : dst.packages) {
    existing.insert(p.name);
  }
  for (lang::PackageDecl& p : src.packages) {
    if (existing.insert(p.name).second) {
      dst.packages.push_back(std::move(p));
    }
  }
}

std::string NormalizeLibExt(std::string_view ext) {
  if (ext.empty() || ext.front() == '.') {
    return std::string(ext);
  }
  return "." + std::string(ext);
}

void CollectMaterializedModules(const lang::ElaboratedInstance& inst,
                                std::unordered_set<std::string>& out) {
  out.insert(inst.module_name);
  for (const lang::ElaboratedInstance& ch : inst.children) {
    CollectMaterializedModules(ch, out);
  }
}

bool BindAlreadyExists(const std::vector<lang::ModuleItem>& items, std::string_view target_scope,
                       std::string_view mod_type, std::string_view inst_name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* bd = std::get_if<lang::BindDecl>(&it.node); bd != nullptr) {
      if (bd->target_scope == target_scope && bd->inst.module_type == mod_type &&
          bd->inst.inst_name == inst_name) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

Result<std::vector<LibMapEntry>> ParseLibMapFile(const std::filesystem::path& path,
                                                 uint32_t depth) {
  if (depth > 16u) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("lib.map include depth exceeded while reading '{}'", path.string())));
  }
  std::ifstream ifs(path);
  if (!ifs.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("cannot open lib.map '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  const std::vector<std::string> toks = TokenizeLibMap(ss.str());
  const std::filesystem::path base_dir =
      path.parent_path().empty() ? std::filesystem::current_path() : path.parent_path();

  std::vector<LibMapEntry> entries;
  size_t i = 0u;
  while (i < toks.size()) {
    if (toks[i] == ";") {
      ++i;
      continue;
    }
    if (toks[i] == "include") {
      ++i;
      if (i >= toks.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, "expected file path after 'include' in lib.map"));
      }
      const std::string& inc_spec = toks[i++];
      if (i < toks.size() && toks[i] == ";") {
        ++i;
      }
      const auto expanded = ExpandFilePathSpec(base_dir, inc_spec);
      for (const auto& inc_path : expanded) {
        SVPP_ASSIGN_OR_RETURN(auto sub, ParseLibMapFile(inc_path, depth + 1u));
        for (auto& e : sub) {
          entries.push_back(std::move(e));
        }
      }
      continue;
    }
    if (toks[i] == "library") {
      ++i;
      if (i >= toks.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, "expected library name after 'library' in lib.map"));
      }
      LibMapEntry entry;
      entry.name = toks[i++];
      bool in_incdir = false;
      while (i < toks.size() && toks[i] != ";") {
        if (toks[i] == ",") {
          ++i;
          continue;
        }
        if (toks[i] == "-incdir") {
          in_incdir = true;
          ++i;
          continue;
        }
        if (in_incdir) {
          std::filesystem::path d(toks[i++]);
          if (d.is_relative()) {
            d = base_dir / d;
          }
          entry.incdirs.push_back(d.lexically_normal());
        } else {
          auto matched = ExpandFilePathSpec(base_dir, toks[i++]);
          for (auto& fp : matched) {
            entry.files.push_back(std::move(fp));
          }
        }
      }
      if (i < toks.size() && toks[i] == ";") {
        ++i;
      }
      entries.push_back(std::move(entry));
      continue;
    }
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    fmt::format("unexpected token '{}' in lib.map '{}'", toks[i], path.string())));
  }
  return entries;
}

Status PrepareConfigAndLibraries(lang::SourceManager& sources,
                                 const std::vector<uint32_t>& primary_fids,
                                 lang::CompilationUnit& cu, const CompileOptions& options,
                                 const lang::PreprocessOptions& pp_opts,
                                 const lang::FeatureFlags& parse_features, DiagnosticBag& diags,
                                 ConfigLibState& state) {
  // 1. Scan primary files for `` `celldefine `` / `` `endcelldefine `` module markers.
  for (uint32_t fid : primary_fids) {
    if (fid < sources.Files().size()) {
      ScanCelldefineModulesInText(sources.Files()[fid].content, state.celldefine_modules);
    }
  }

  // 2. Register primary compilation-unit modules under `"work"`.
  RegisterLibOrder(state, "work");
  for (const lang::ModuleDecl& m : cu.modules) {
    state.primary_modules.insert(m.name);
    state.lib_cells["work"][m.name] = m.name;
    state.logical_to_canonical[m.name].push_back(m.name);
  }

  // 3. Parse and load any Clause 33 `lib.map` libraries.
  for (const std::filesystem::path& lm_path : options.libmap_files) {
    SVPP_ASSIGN_OR_RETURN(const auto entries, ParseLibMapFile(lm_path));
    for (const LibMapEntry& entry : entries) {
      RegisterLibOrder(state, entry.name);
      for (const auto& inc : entry.incdirs) {
        sources.AddIncludeDir(inc);
      }
      for (const auto& fpath : entry.files) {
        SVPP_ASSIGN_OR_RETURN(
            auto lib_cu, ParseSingleFileIntoCu(sources, fpath, pp_opts, parse_features, diags));
        MergePackagesIfMissing(cu, lib_cu);
        for (lang::ConfigDecl& cfg : lib_cu.configs) {
          cu.configs.push_back(std::move(cfg));
        }
        for (lang::ModuleItem& ui : lib_cu.unit_items) {
          cu.unit_items.push_back(std::move(ui));
        }
        for (lang::ModuleDecl& mod : lib_cu.modules) {
          const std::string logical = mod.name;
          const std::string mangled = MakeLibMangledName(entry.name, logical);
          mod.name = mangled;
          state.lib_cells[entry.name][logical] = mangled;
          auto& vec = state.logical_to_canonical[logical];
          if (std::ranges::find(vec, mangled) == vec.end()) {
            vec.push_back(mangled);
          }
          cu.modules.push_back(std::move(mod));
        }
      }
    }
  }

  // 4. Identify active Clause 33 config and compute effective default liblist.
  state.active_config_idx = SelectActiveConfigIndex(cu, options, state);
  if (state.active_config_idx.has_value()) {
    state.original_active_config = cu.configs[*state.active_config_idx];
    for (const lang::ConfigRuleDecl& rule : state.original_active_config->rules) {
      if (rule.kind == lang::ConfigRuleDecl::Kind::kDefaultLiblist) {
        state.default_liblist = rule.liblist;
      }
    }
  }
  if (state.default_liblist.empty() && !options.lib_search_order.empty()) {
    state.default_liblist = options.lib_search_order;
  }
  for (const std::string& lib : state.lib_order) {
    if (std::ranges::find(state.default_liblist, lib) == state.default_liblist.end()) {
      state.default_liblist.push_back(lib);
    }
  }

  // 5. Ensure top design cells keep their unmangled logical name so `full_path` starts at `top`.
  if (state.active_config_idx.has_value()) {
    lang::ConfigDecl& cfg = cu.configs[*state.active_config_idx];
    for (auto& [dlib, dcell] : cfg.design_cells) {
      std::string target_lib = dlib;
      if (target_lib.empty()) {
        for (const std::string& lib : state.default_liblist) {
          if (state.FindCellInLib(lib, dcell).has_value()) {
            target_lib = lib;
            break;
          }
        }
      }
      const auto canon = state.FindCellInLib(target_lib, dcell);
      if (canon.has_value() && *canon != dcell) {
        // Move any existing unmangled `"work"` cell out of the way so `target_lib`'s cell takes
        // the unmangled top name `dcell`.
        for (lang::ModuleDecl& m : cu.modules) {
          if (m.name == dcell) {
            const std::string work_mangled = MakeLibMangledName("work", dcell);
            m.name = work_mangled;
            state.lib_cells["work"][dcell] = work_mangled;
            auto& vec = state.logical_to_canonical[dcell];
            std::ranges::replace(vec, dcell, work_mangled);
            break;
          }
        }
        for (lang::ModuleDecl& m : cu.modules) {
          if (m.name == *canon) {
            m.name = dcell;
            state.lib_cells[target_lib][dcell] = dcell;
            auto& vec = state.logical_to_canonical[dcell];
            std::ranges::replace(vec, *canon, dcell);
            break;
          }
        }
      }
      dlib.clear();
    }
  }

  // 6. On-demand IEEE §33.7 library cell search (`-v` files and `-y` dirs with `+libext+`).
  if (!options.lib_files.empty() || !options.lib_dirs.empty()) {
    std::unordered_set<std::string> defined_logical;
    for (const auto& [logical, _] : state.logical_to_canonical) {
      defined_logical.insert(logical);
    }
    std::vector<std::string> initial_refs;
    std::unordered_set<std::string> seen_refs;
    CollectReferencedModules(cu, initial_refs, seen_refs);
    std::deque<std::string> worklist(initial_refs.begin(), initial_refs.end());

    // Parse `-v` files lazily into a per-file cache so unreferenced cells never collide.
    std::vector<std::optional<lang::CompilationUnit>> vfile_cache(options.lib_files.size());
    std::vector<std::string> exts;
    if (options.lib_exts.empty()) {
      exts = {".sv", ".v", ".vg", ""};
    } else {
      exts.reserve(options.lib_exts.size());
      for (const std::string& e : options.lib_exts) {
        exts.push_back(NormalizeLibExt(e));
      }
    }

    auto pull_module = [&](lang::CompilationUnit& src_cu, const std::string& target) -> bool {
      for (auto it = src_cu.modules.begin(); it != src_cu.modules.end(); ++it) {
        if (it->name == target) {
          MergePackagesIfMissing(cu, src_cu);
          std::vector<std::string> new_refs;
          CollectReferencedModulesInItems(it->items, new_refs, seen_refs);
          for (const std::string& r : new_refs) {
            worklist.push_back(r);
          }
          defined_logical.insert(target);
          state.lib_cells["work"][target] = target;
          state.logical_to_canonical[target].push_back(target);
          cu.modules.push_back(std::move(*it));
          src_cu.modules.erase(it);
          return true;
        }
      }
      return false;
    };

    while (!worklist.empty()) {
      const std::string missing = std::move(worklist.front());
      worklist.pop_front();
      if (defined_logical.contains(missing)) {
        continue;
      }
      bool resolved = false;
      for (size_t vi = 0u; vi < options.lib_files.size() && !resolved; ++vi) {
        if (!vfile_cache[vi].has_value()) {
          auto parsed =
              ParseSingleFileIntoCu(sources, options.lib_files[vi], pp_opts, parse_features, diags);
          if (!parsed.has_value()) {
            return std::unexpected(std::move(parsed).error());
          }
          vfile_cache[vi] = std::move(*parsed);
        }
        resolved = pull_module(*vfile_cache[vi], missing);
      }
      if (!resolved) {
        std::error_code ec;
        for (const std::filesystem::path& dir : options.lib_dirs) {
          for (const std::string& ext : exts) {
            const std::filesystem::path cand = dir / (missing + ext);
            if (!std::filesystem::is_regular_file(cand, ec)) {
              continue;
            }
            auto parsed = ParseSingleFileIntoCu(sources, cand, pp_opts, parse_features, diags);
            if (!parsed.has_value()) {
              return std::unexpected(std::move(parsed).error());
            }
            if (pull_module(*parsed, missing)) {
              resolved = true;
              break;
            }
          }
          if (resolved) {
            break;
          }
        }
      }
    }
  }

  // 7. Prune unreferenced `` `celldefine `` cells when a non-cell root module exists so
  //    auto-inferred top selection never treats unused library cells as spurious roots.
  if (!state.celldefine_modules.empty() && !options.top_module.has_value() &&
      !state.active_config_idx.has_value()) {
    std::vector<std::string> refs;
    std::unordered_set<std::string> ref_set;
    CollectReferencedModules(cu, refs, ref_set);
    bool has_non_cell = false;
    for (const lang::ModuleDecl& m : cu.modules) {
      if (!m.is_interface && !m.is_checker && !m.is_nested && !m.is_extern &&
          !state.celldefine_modules.contains(m.name) && !ref_set.contains(m.name)) {
        has_non_cell = true;
        break;
      }
    }
    if (has_non_cell) {
      std::erase_if(cu.modules, [&](const lang::ModuleDecl& m) {
        return state.celldefine_modules.contains(m.name) && !ref_set.contains(m.name);
      });
    }
  }

  // 8. Resolve library-qualified config rules and default library fallbacks for Pass 1.
  if (state.active_config_idx.has_value()) {
    lang::ConfigDecl& cfg = cu.configs[*state.active_config_idx];
    std::vector<lang::ConfigRuleDecl> rewritten;
    // Emit lowest-priority default-liblist `cell use` rules for every logical cell that lives in
    // a library so unqualified instantiations resolve cleanly in Pass 1.
    for (const auto& [logical, canon_list] : state.logical_to_canonical) {
      (void)canon_list;
      if (const auto def = state.ResolveCellInLiblist(logical, state.default_liblist);
          def.has_value() && *def != logical) {
        rewritten.push_back(lang::ConfigRuleDecl{
            .kind = lang::ConfigRuleDecl::Kind::kCellUse,
            .target = logical,
            .use_lib = {},
            .use_cell = *def,
            .liblist = {},
            .loc = cfg.loc,
        });
      }
    }
    for (const lang::ConfigRuleDecl& rule : state.original_active_config->rules) {
      lang::ConfigRuleDecl copy = rule;
      if (copy.kind == lang::ConfigRuleDecl::Kind::kInstanceUse ||
          copy.kind == lang::ConfigRuleDecl::Kind::kCellUse) {
        if (!copy.use_lib.empty()) {
          if (const auto c = state.FindCellInLib(copy.use_lib, copy.use_cell); c.has_value()) {
            copy.use_cell = *c;
            copy.use_lib.clear();
          }
        } else if (const auto c = state.ResolveCellInLiblist(copy.use_cell, state.default_liblist);
                   c.has_value()) {
          copy.use_cell = *c;
        }
      } else if (copy.kind == lang::ConfigRuleDecl::Kind::kCellLiblist) {
        std::string cell_name = copy.target;
        if (const size_t dot = cell_name.rfind('.'); dot != std::string::npos) {
          cell_name = cell_name.substr(dot + 1u);
        }
        if (const auto c = state.ResolveCellInLiblist(cell_name, copy.liblist); c.has_value()) {
          copy.kind = lang::ConfigRuleDecl::Kind::kCellUse;
          copy.use_cell = *c;
        }
      }
      rewritten.push_back(std::move(copy));
    }
    cfg.rules = std::move(rewritten);
  } else if (state.HasMultiLibrary()) {
    // No explicit `config`, but `-libmap` / `-L` supplied libraries: alias the winning library
    // cell to its unmangled logical name for any cell not already defined in primary `"work"`.
    for (const auto& [logical, canon_list] : state.logical_to_canonical) {
      (void)canon_list;
      if (state.primary_modules.contains(logical)) {
        continue;
      }
      if (const auto win = state.ResolveCellInLiblist(logical, state.default_liblist);
          win.has_value() && *win != logical) {
        for (lang::ModuleDecl& m : cu.modules) {
          if (m.name == *win) {
            m.name = logical;
            break;
          }
        }
      }
    }
  }

  // 9. Stash logical-module `bind` directives whose target has library-mangled views so Pass 1
  //    config resolution completes before expanding the bind across all materialized views.
  if (state.HasMultiLibrary()) {
    auto stash_from = [&](std::vector<lang::ModuleItem>& items) {
      std::vector<lang::ModuleItem> kept;
      kept.reserve(items.size());
      for (lang::ModuleItem& item : items) {
        if (auto* bd = std::get_if<lang::BindDecl>(&item.node); bd != nullptr) {
          if (bd->target_scope.find('.') == std::string::npos &&
              bd->target_scope.find('[') == std::string::npos) {
            const auto it = state.logical_to_canonical.find(bd->target_scope);
            if (it != state.logical_to_canonical.end() &&
                std::ranges::any_of(it->second,
                                    [&](const std::string& c) { return c != bd->target_scope; })) {
              state.stashed_multilib_binds.push_back(std::move(*bd));
              continue;
            }
          }
        }
        kept.push_back(std::move(item));
      }
      items = std::move(kept);
    };
    stash_from(cu.unit_items);
    for (lang::ModuleDecl& m : cu.modules) {
      stash_from(m.items);
    }
  }

  return OkStatus();
}

bool RefineConfigBindingsFromElab(const lang::ElaboratedDesign& elab, lang::CompilationUnit& cu,
                                  ConfigLibState& state) {
  if (!state.active_config_idx.has_value() || !state.original_active_config.has_value()) {
    return false;
  }
  const lang::ConfigDecl& orig = *state.original_active_config;

  // Index original config rules by kind for IEEE 1800-2023 §33.4.1 precedence lookup.
  std::unordered_map<std::string, const lang::ConfigRuleDecl*> inst_use;
  std::unordered_map<std::string, const lang::ConfigRuleDecl*> inst_liblist;
  std::unordered_map<std::string, const lang::ConfigRuleDecl*> cell_use_lib;
  std::unordered_map<std::string, const lang::ConfigRuleDecl*> cell_use_any;
  std::unordered_map<std::string, const lang::ConfigRuleDecl*> cell_ll_lib;
  std::unordered_map<std::string, const lang::ConfigRuleDecl*> cell_ll_any;

  for (const lang::ConfigRuleDecl& r : orig.rules) {
    switch (r.kind) {
      case lang::ConfigRuleDecl::Kind::kInstanceUse:
        inst_use[r.target] = &r;
        break;
      case lang::ConfigRuleDecl::Kind::kInstanceLiblist:
        inst_liblist[r.target] = &r;
        break;
      case lang::ConfigRuleDecl::Kind::kCellUse:
        if (r.target.find('.') != std::string::npos) {
          cell_use_lib[r.target] = &r;
        } else {
          cell_use_any[r.target] = &r;
        }
        break;
      case lang::ConfigRuleDecl::Kind::kCellLiblist:
        if (r.target.find('.') != std::string::npos) {
          cell_ll_lib[r.target] = &r;
        } else {
          cell_ll_any[r.target] = &r;
        }
        break;
      case lang::ConfigRuleDecl::Kind::kDefaultLiblist:
        break;
    }
  }

  bool changed = false;

  auto walk = [&](auto&& self, const lang::ElaboratedInstance& inst,
                  const std::vector<std::string>& inherited_ll) -> void {
    std::vector<std::string> cur_ll = inherited_ll;
    if (const auto il = inst_liblist.find(inst.full_path); il != inst_liblist.end()) {
      cur_ll = il->second->liblist;
    }

    for (const lang::ElaboratedInstance& ch : inst.children) {
      const std::string orig_mod = (ch.inst_ast != nullptr && !ch.inst_ast->module_type.empty())
                                       ? ch.inst_ast->module_type
                                       : std::string(StripLibMangle(ch.module_name));

      // Check intermediate generate-scope prefixes (e.g. `top.lane[0]` for `top.lane[0].u_alu`).
      std::vector<std::string> child_ll = cur_ll;
      if (ch.full_path.size() > inst.full_path.size() + 1u &&
          ch.full_path.starts_with(inst.full_path + ".")) {
        size_t pos = inst.full_path.size() + 1u;
        while (true) {
          const size_t dot = ch.full_path.find('.', pos);
          if (dot == std::string::npos) {
            break;
          }
          const std::string gen_path = ch.full_path.substr(0, dot);
          if (const auto gil = inst_liblist.find(gen_path); gil != inst_liblist.end()) {
            child_ll = gil->second->liblist;
          }
          pos = dot + 1u;
        }
      }

      // IEEE §33.4.1 precedence: instance use > instance liblist > cell use/liblist > inherited.
      std::optional<std::string> desired;
      if (const auto iu = inst_use.find(ch.full_path); iu != inst_use.end()) {
        const lang::ConfigRuleDecl& r = *iu->second;
        if (!r.use_lib.empty()) {
          desired = state.FindCellInLib(r.use_lib, r.use_cell);
        } else {
          desired = state.ResolveCellInLiblist(r.use_cell, child_ll);
        }
      } else if (const auto il = inst_liblist.find(ch.full_path); il != inst_liblist.end()) {
        child_ll = il->second->liblist;
        desired = state.ResolveCellInLiblist(orig_mod, child_ll);
      } else {
        // Determine default library for `orig_mod` in `child_ll` to match `cell lib.cell` rules.
        const auto default_canon = state.ResolveCellInLiblist(orig_mod, child_ll);
        std::string default_lib = "work";
        if (default_canon.has_value()) {
          if (const auto sp = SplitLibMangledName(*default_canon); sp.has_value()) {
            default_lib = std::string(sp->first);
          }
        }
        const std::string lib_cell_key = fmt::format("{}.{}", default_lib, orig_mod);
        const lang::ConfigRuleDecl* matched_cell_use = nullptr;
        const lang::ConfigRuleDecl* matched_cell_ll = nullptr;
        if (const auto it = cell_use_lib.find(lib_cell_key); it != cell_use_lib.end()) {
          matched_cell_use = it->second;
        } else if (const auto it2 = cell_use_any.find(orig_mod); it2 != cell_use_any.end()) {
          matched_cell_use = it2->second;
        }
        if (const auto it = cell_ll_lib.find(lib_cell_key); it != cell_ll_lib.end()) {
          matched_cell_ll = it->second;
        } else if (const auto it2 = cell_ll_any.find(orig_mod); it2 != cell_ll_any.end()) {
          matched_cell_ll = it2->second;
        }

        if (matched_cell_use != nullptr) {
          if (!matched_cell_use->use_lib.empty()) {
            desired = state.FindCellInLib(matched_cell_use->use_lib, matched_cell_use->use_cell);
          } else {
            desired = state.ResolveCellInLiblist(matched_cell_use->use_cell, child_ll);
          }
        } else if (matched_cell_ll != nullptr) {
          child_ll = matched_cell_ll->liblist;
          desired = state.ResolveCellInLiblist(orig_mod, child_ll);
        } else {
          desired = default_canon;
        }
      }

      if (desired.has_value() && *desired != ch.module_name) {
        state.resolved_inst_bindings[ch.full_path] = *desired;
        changed = true;
      }
      self(self, ch, child_ll);
    }
  };

  for (const lang::ElaboratedInstance& root : elab.roots) {
    walk(walk, root, state.default_liblist);
  }

  if (changed) {
    lang::ConfigDecl& cfg = cu.configs[*state.active_config_idx];
    for (const auto& [ipath, canon_cell] : state.resolved_inst_bindings) {
      bool updated = false;
      for (lang::ConfigRuleDecl& r : cfg.rules) {
        if (r.kind == lang::ConfigRuleDecl::Kind::kInstanceUse && r.target == ipath) {
          r.use_cell = canon_cell;
          r.use_lib.clear();
          updated = true;
          break;
        }
      }
      if (!updated) {
        cfg.rules.push_back(lang::ConfigRuleDecl{
            .kind = lang::ConfigRuleDecl::Kind::kInstanceUse,
            .target = ipath,
            .use_lib = {},
            .use_cell = canon_cell,
            .liblist = {},
            .loc = cfg.loc,
        });
      }
    }
  }
  return changed;
}

bool ExpandMultiLibraryBinds(const lang::ElaboratedDesign& elab, lang::CompilationUnit& cu,
                             ConfigLibState& state) {
  if (!state.HasMultiLibrary()) {
    return false;
  }
  std::unordered_set<std::string> materialized;
  for (const lang::ElaboratedInstance& root : elab.roots) {
    CollectMaterializedModules(root, materialized);
  }

  std::vector<lang::BindDecl> to_add;
  auto process_bind = [&](const lang::BindDecl& bd, bool from_stash) {
    if (bd.target_scope.find('.') != std::string::npos ||
        bd.target_scope.find('[') != std::string::npos) {
      return;
    }
    const auto it = state.logical_to_canonical.find(bd.target_scope);
    if (it == state.logical_to_canonical.end()) {
      return;
    }
    bool matched_any = false;
    for (const std::string& canon : it->second) {
      if (!materialized.contains(canon)) {
        continue;
      }
      if (!from_stash && canon == bd.target_scope) {
        continue;
      }
      matched_any = true;
      if (BindAlreadyExists(cu.unit_items, canon, bd.inst.module_type, bd.inst.inst_name)) {
        continue;
      }
      lang::BindDecl cloned = CloneBindDecl(bd);
      cloned.target_scope = canon;
      to_add.push_back(std::move(cloned));
    }
    if (from_stash && !matched_any &&
        !BindAlreadyExists(cu.unit_items, bd.target_scope, bd.inst.module_type,
                           bd.inst.inst_name)) {
      to_add.push_back(CloneBindDecl(bd));
    }
  };

  for (const lang::BindDecl& sbd : state.stashed_multilib_binds) {
    process_bind(sbd, /*from_stash=*/true);
  }
  state.stashed_multilib_binds.clear();

  for (const lang::ModuleItem& ui : cu.unit_items) {
    if (const auto* bd = std::get_if<lang::BindDecl>(&ui.node); bd != nullptr) {
      process_bind(*bd, /*from_stash=*/false);
    }
  }
  for (const lang::ModuleDecl& m : cu.modules) {
    for (const lang::ModuleItem& mi : m.items) {
      if (const auto* bd = std::get_if<lang::BindDecl>(&mi.node); bd != nullptr) {
        process_bind(*bd, /*from_stash=*/false);
      }
    }
  }

  if (to_add.empty()) {
    return false;
  }
  for (lang::BindDecl& nb : to_add) {
    const SourceLoc loc = nb.loc;
    cu.unit_items.push_back(lang::ModuleItem{.node = std::move(nb), .loc = loc});
  }
  return true;
}

}  // namespace svpp::frontend::detail
