/**
 * @file config_libmap_resolve.cpp
 * @brief Library name mangling, `ConfigLibState` lookup, and post-elaboration config/multi-library
 * bind refinement.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <deque>
#include <fstream>
#include <sstream>

#include "config_libmap.hpp"
#include "elab_bind_gen.hpp"
#include "svpp/ir/gls_timing.hpp"
#include "unit_cas_bridge.hpp"

namespace svpp::frontend::detail {

namespace {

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
    if (entry.is_regular_file(ec) && ir::GlobMatchHier(fname, entry.path().filename().string())) {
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
    const bool in_non_path_token =
        toks.empty() || toks.back() == ";" || toks.back() == "library" || toks.back() == "config";
    const size_t start = i;
    while (i < text.size()) {
      const char ch = text[i];
      if (std::isspace(static_cast<unsigned char>(ch)) != 0 || ch == ',' || ch == ';') {
        break;
      }
      if (ch == '/' && i + 1u < text.size() && text[i + 1u] == '/') {
        break;
      }
      if (ch == '/' && i + 1u < text.size() && text[i + 1u] == '*') {
        if (in_non_path_token) {
          break;
        }
        const size_t close = text.find("*/", i + 2u);
        if (close != std::string_view::npos) {
          const std::string_view body = text.substr(i + 2u, close - (i + 2u));
          if (body.find("/*") == std::string_view::npos &&
              body.find_first_of(" \t\r\n,;") == std::string_view::npos) {
            break;
          }
        }
      }
      ++i;
    }
    toks.emplace_back(text.substr(start, i - start));
  }
  return toks;
}

}  // namespace

Result<std::vector<LibMapEntry>> ParseLibMapFile(
    const std::filesystem::path& path, uint32_t depth,
    std::vector<std::string>* visited_map_files_out) {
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
  if (visited_map_files_out != nullptr) {
    std::string canon = CanonicalizeCachePath(path.string());
    if (!canon.empty() &&
        std::ranges::find(*visited_map_files_out, canon) == visited_map_files_out->end()) {
      visited_map_files_out->push_back(std::move(canon));
    }
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  const std::vector<std::string> toks = TokenizeLibMap(ss.str());
  std::filesystem::path base_dir = path.parent_path();
  if (base_dir.empty()) {
    std::error_code cwd_ec;
    base_dir = std::filesystem::current_path(cwd_ec);
  }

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
        SVPP_ASSIGN_OR_RETURN(auto sub,
                              ParseLibMapFile(inc_path, depth + 1u, visited_map_files_out));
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
        std::string default_lib = state.default_work_lib;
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
