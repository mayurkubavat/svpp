/// @file config_libmap.cpp
/// @brief IEEE 1800-2023 Clause 33 `config`/`lib.map` parsing, library cell
///        resolution, `-v`/`-y`/`+libext+` search, and `ResolveLibMapClosure`.

#include "config_libmap.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <deque>
#include <fstream>
#include <sstream>
#include <system_error>

#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"
#include "svpp/ir/gls_timing.hpp"
#include "unit_cas_bridge.hpp"

namespace svpp::frontend::detail {

namespace {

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

Result<LibraryFileParseOutput> ParseSingleFileIntoCu(
    CompileResult& result, const std::filesystem::path& file_path, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, const lang::FeatureFlags& parse_features,
    std::vector<ProtectedEnvelopeMeta>* ip_envelopes,
    std::vector<std::pair<std::string, std::string>>* redacted_buffers,
    InlineWaiverScannerState* inline_scanner) {
  return ParseSingleLibraryFile(result, file_path, options, pp_opts, parse_features, ip_envelopes,
                                redacted_buffers, inline_scanner);
}

void AppendNonEofTokens(std::vector<lang::Token>& dst, const std::vector<lang::Token>& src) {
  for (const auto& t : src) {
    if (!t.Is(lang::TokenKind::kEof)) {
      dst.push_back(t);
    }
  }
}

void MergeElementDirectives(UnitDirectiveInfo& dst, const UnitDirectiveInfo& src,
                            const std::string& logical_name, const std::string& canonical_name) {
  if (const auto nt = src.net_types.find(logical_name); nt != src.net_types.end()) {
    dst.net_types.insert_or_assign(canonical_name, nt->second);
  }
  std::optional<ir::TimescaleInfo> elem_ts;
  if (const auto ts = src.element_timescales.find(logical_name);
      ts != src.element_timescales.end()) {
    elem_ts = ts->second;
  } else if (src.unit_timescale.has_value()) {
    elem_ts = *src.unit_timescale;
  }
  if (elem_ts.has_value()) {
    dst.element_timescales.insert_or_assign(canonical_name, *elem_ts);
    dst.has_any_timescale = true;
    dst.finest_precision_exp = dst.finest_precision_exp.has_value()
                                   ? std::min(*dst.finest_precision_exp, elem_ts->precision_exp)
                                   : elem_ts->precision_exp;
  }
}

void CollectReferencedInterfacePorts(const std::vector<lang::PortDecl>& ports,
                                     std::vector<std::string>& out,
                                     std::unordered_set<std::string>& seen) {
  for (const lang::PortDecl& p : ports) {
    if (p.type.kind != lang::BaseTypeKind::kNamed &&
        p.type.kind != lang::BaseTypeKind::kVirtualInterface) {
      continue;
    }
    std::string tname(p.type.type_name);
    if (const size_t hpos = tname.find("#("); hpos != std::string::npos) {
      tname.resize(hpos);
    }
    if (!tname.empty() && tname != "interface" && seen.insert(tname).second) {
      out.push_back(std::move(tname));
    }
  }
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
      // Covers both `generate if` and `generate case` (lowered into chained `GenerateIfDecl`).
      CollectReferencedModulesInItems(gif->then_items, out, seen);
      CollectReferencedModulesInItems(gif->else_items, out, seen);
    } else if (const auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectReferencedModulesInItems(gfor->body_items, out, seen);
    } else if (const auto* vd = std::get_if<lang::VarDecl>(&item.node);
               vd != nullptr && vd->type.kind == lang::BaseTypeKind::kVirtualInterface) {
      std::string tname(vd->type.type_name);
      if (const size_t hpos = tname.find("#("); hpos != std::string::npos) {
        tname.resize(hpos);
      }
      if (tname != "interface") {
        add(tname);
      }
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
    CollectReferencedInterfacePorts(m.ports, out, seen);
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
  std::vector<std::string> tops;
  if (options.top_module.has_value() && !options.top_module->empty()) {
    tops.push_back(*options.top_module);
  }
  for (const std::string& tm : options.top_modules) {
    if (!tm.empty() && std::ranges::find(tops, tm) == tops.end()) {
      tops.push_back(tm);
    }
  }
  if (!tops.empty()) {
    if (tops.size() == 1u) {
      const bool top_is_mod = state.primary_modules.contains(tops.front()) ||
                              state.logical_to_canonical.contains(tops.front());
      if (!top_is_mod) {
        for (size_t i = 0u; i < cu.configs.size(); ++i) {
          if (cu.configs[i].name == tops.front()) {
            return i;
          }
        }
      }
    }
    if (cu.configs.size() == 1u) {
      const auto& dcells = cu.configs.front().design_cells;
      const bool all_match =
          !dcells.empty() && std::ranges::all_of(tops, [&](const std::string& t) {
            std::string_view cell = t;
            if (const size_t dot = cell.rfind('.'); dot != std::string_view::npos) {
              cell = cell.substr(dot + 1u);
            }
            return std::ranges::any_of(dcells, [&](const auto& lc) { return lc.second == cell; });
          });
      if (all_match) {
        return 0u;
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

}  // namespace

Status PrepareConfigAndLibraries(CompileResult& result, const std::vector<uint32_t>& primary_fids,
                                 PreparedCompilationUnits& prepared, const CompileOptions& options,
                                 const lang::PreprocessOptions& pp_opts,
                                 const lang::FeatureFlags& parse_features, ConfigLibState& state,
                                 std::vector<ProtectedEnvelopeMeta>* ip_envelopes,
                                 std::vector<std::pair<std::string, std::string>>* redacted_buffers,
                                 InlineWaiverScannerState* inline_scanner) {
  lang::SourceManager& sources = *result.sources;
  lang::CompilationUnit& cu = prepared.cu;
  const std::string work_lib =
      options.default_work_lib.empty() ? std::string("work") : options.default_work_lib;
  state.default_work_lib = work_lib;

  // 1. Scan primary files for `` `celldefine `` / `` `endcelldefine `` module markers.
  for (uint32_t fid : primary_fids) {
    if (const auto* sf = sources.GetFile(fid); sf != nullptr) {
      ScanCelldefineModulesInText(sf->content, state.celldefine_modules);
    }
  }

  // 2. Register primary compilation-unit modules under `work_lib`.
  RegisterLibOrder(state, work_lib);
  for (const lang::ModuleDecl& m : cu.modules) {
    state.primary_modules.insert(m.name);
    state.lib_cells[work_lib][m.name] = m.name;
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
            auto lib_parsed, ParseSingleFileIntoCu(result, fpath, options, pp_opts, parse_features,
                                                   ip_envelopes, redacted_buffers, inline_scanner));
        std::unordered_set<std::string> lib_cells;
        if (const auto* sf = sources.GetFile(lib_parsed.file_id); sf != nullptr) {
          ScanCelldefineModulesInText(sf->content, lib_cells);
        }
        AppendNonEofTokens(prepared.tokens, lib_parsed.tokens);
        auto& lib_cu = lib_parsed.cu;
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
          MergeElementDirectives(prepared.directives, lib_parsed.directives, logical, mangled);
          if (lib_cells.contains(logical)) {
            state.celldefine_modules.insert(mangled);
          }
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
        // Move any existing unmangled `work_lib` cell out of the way so `target_lib`'s cell takes
        // the unmangled top name `dcell`.
        for (lang::ModuleDecl& m : cu.modules) {
          if (m.name == dcell) {
            const std::string work_mangled = MakeLibMangledName(work_lib, dcell);
            m.name = work_mangled;
            state.lib_cells[work_lib][dcell] = work_mangled;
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
    std::vector<std::optional<LibraryFileParseOutput>> vfile_cache(options.lib_files.size());
    std::vector<bool> vfile_tokens_merged(options.lib_files.size(), false);
    std::vector<std::string> exts;
    if (options.lib_exts.empty()) {
      exts = {".sv", ".v", ".vg", ""};
    } else {
      exts.reserve(options.lib_exts.size());
      for (const std::string& e : options.lib_exts) {
        exts.push_back(NormalizeLibExt(e));
      }
    }

    auto pull_module = [&](LibraryFileParseOutput& src_out, const std::string& target,
                           bool merge_tokens) -> bool {
      auto& src_cu = src_out.cu;
      for (auto it = src_cu.modules.begin(); it != src_cu.modules.end(); ++it) {
        if (it->name == target) {
          MergePackagesIfMissing(cu, src_cu);
          MergeElementDirectives(prepared.directives, src_out.directives, target, target);
          if (const auto* sf = sources.GetFile(src_out.file_id); sf != nullptr) {
            std::unordered_set<std::string> file_cells;
            ScanCelldefineModulesInText(sf->content, file_cells);
            if (file_cells.contains(target)) {
              state.celldefine_modules.insert(target);
            }
          }
          if (merge_tokens) {
            AppendNonEofTokens(prepared.tokens, src_out.tokens);
          }
          std::vector<std::string> new_refs;
          CollectReferencedInterfacePorts(it->ports, new_refs, seen_refs);
          CollectReferencedModulesInItems(it->items, new_refs, seen_refs);
          for (const std::string& r : new_refs) {
            worklist.push_back(r);
          }
          defined_logical.insert(target);
          state.lib_cells[work_lib][target] = target;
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
              ParseSingleFileIntoCu(result, options.lib_files[vi], options, pp_opts, parse_features,
                                    ip_envelopes, redacted_buffers, inline_scanner);
          if (!parsed.has_value()) {
            return std::unexpected(std::move(parsed).error());
          }
          vfile_cache[vi] = std::move(*parsed);
        }
        const bool need_toks = !vfile_tokens_merged[vi];
        if (pull_module(*vfile_cache[vi], missing, need_toks)) {
          vfile_tokens_merged[vi] = true;
          resolved = true;
        }
      }
      if (!resolved) {
        std::error_code ec;
        for (const std::filesystem::path& dir : options.lib_dirs) {
          for (const std::string& ext : exts) {
            const std::filesystem::path cand = dir / (missing + ext);
            if (!std::filesystem::is_regular_file(cand, ec)) {
              continue;
            }
            auto parsed = ParseSingleFileIntoCu(result, cand, options, pp_opts, parse_features,
                                                ip_envelopes, redacted_buffers, inline_scanner);
            if (!parsed.has_value()) {
              return std::unexpected(std::move(parsed).error());
            }
            if (pull_module(*parsed, missing, /*merge_tokens=*/true)) {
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
      options.top_modules.empty() && !state.active_config_idx.has_value()) {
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

}  // namespace svpp::frontend::detail

namespace svpp::frontend {

Result<LibMapCacheClosure> ResolveLibMapClosure(
    std::span<const std::filesystem::path> libmap_files) {
  LibMapCacheClosure closure;
  for (const std::filesystem::path& lm_path : libmap_files) {
    SVPP_ASSIGN_OR_RETURN(const auto entries,
                          detail::ParseLibMapFile(lm_path, 0u, &closure.map_files));
    for (const detail::LibMapEntry& entry : entries) {
      LibMapCacheEntry ce{.name = entry.name};
      ce.incdirs.reserve(entry.incdirs.size());
      for (const std::filesystem::path& d : entry.incdirs) {
        ce.incdirs.push_back(detail::CanonicalizeCachePath(d.string()));
      }
      ce.files.reserve(entry.files.size());
      for (const std::filesystem::path& f : entry.files) {
        ce.files.push_back(detail::CanonicalizeCachePath(f.string()));
      }
      closure.entries.push_back(std::move(ce));
    }
  }
  return closure;
}

}  // namespace svpp::frontend
