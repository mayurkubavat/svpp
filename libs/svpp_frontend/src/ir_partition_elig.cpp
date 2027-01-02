/// @file ir_partition_elig.cpp
/// @brief Stage A static eligibility checks, `-mfcu` `$unit` mutable variable
///        guards, and cross-unit interaction scanning for IR partition caching.

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "ir_partition_internal.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/frontend/ir_partition.hpp"

namespace svpp::frontend {

namespace {

using namespace ir_part_detail;

[[nodiscard]] std::optional<lang::CompilationUnit> ParseSingleUnitAst(
    std::string_view src, std::string_view vname, const CompileOptions* comp_opts) {
  lang::SourceManager sm;
  lang::PreprocessOptions pp_opts;
  lang::FeatureFlags feats;
  if (comp_opts != nullptr) {
    for (const auto& dir : comp_opts->include_dirs) sm.AddIncludeDir(dir);
    pp_opts.initial_defines = comp_opts->defines;
    pp_opts.vcs_compat_ops = comp_opts->vcs_compat_ops;
    pp_opts.edition_policy = comp_opts->edition_policy;
    feats.enable_crv = comp_opts->features.enable_crv;
    feats.enable_coverage = comp_opts->features.enable_coverage;
    feats.edition = comp_opts->lrm_edition;
    feats.edition_policy = comp_opts->edition_policy;
  } else {
    feats.enable_crv = true;
    feats.enable_coverage = true;
  }
  const uint32_t fid = sm.AddBuffer(std::string(vname), std::string(src));
  lang::Preprocessor pp(sm, pp_opts);
  auto pp_out = pp.PreprocessFiles({fid});
  if (!pp_out.has_value()) return std::nullopt;
  auto cu = lang::ParseTokens(*pp_out, feats, &sm, nullptr);
  if (!cu.has_value()) return std::nullopt;
  return std::move(*cu);
}

[[nodiscard]] bool IsScalarOverridableParamType(const lang::ParamDecl& pd) noexcept {
  if (pd.is_type_param || !pd.unpacked_dims.empty()) return false;
  switch (pd.type.kind) {
    case lang::BaseTypeKind::kLogic:
    case lang::BaseTypeKind::kBit:
    case lang::BaseTypeKind::kInt:
    case lang::BaseTypeKind::kInteger:
    case lang::BaseTypeKind::kShortint:
    case lang::BaseTypeKind::kLongint:
    case lang::BaseTypeKind::kByte:
    case lang::BaseTypeKind::kTime:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] bool IsUnitVarFallbackKw(std::string_view w) noexcept {
  if (IsPortTypeDeclKw(w)) return true;
  constexpr std::array<std::string_view, 14> kExtra = {
      "shortint", "longint", "real",   "shortreal", "realtime", "time", "string",
      "event",    "chandle", "struct", "union",     "enum",     "var",  "static"};
  return std::ranges::find(kExtra, w) != kExtra.end();
}

struct CrossUnitScanSummary {
  std::unordered_set<std::string> known_interfaces;
  std::unordered_set<std::string> inst_names_of_target;
  bool has_config_decl = false;
  bool has_unit_mutable_var = false;
  bool has_external_defparam = false;
  bool has_external_bind = false;
  bool has_unexported_downward_xmr = false;
};

CrossUnitScanSummary ScanCrossUnitInteractions(
    std::string_view target_mod, const std::unordered_set<std::string>& closure_mods,
    const std::unordered_set<std::string>& target_ports,
    std::span<const std::pair<std::string, std::string>> all_unit_sources,
    CompilationUnitMode cu_mode, const HrefManifest* href_manifest,
    const CompileOptions* comp_opts) {
  CrossUnitScanSummary out;
  std::vector<std::pair<std::string_view, std::vector<RawTok>>> lexed;
  lexed.reserve(all_unit_sources.size());
  std::unordered_set<std::string_view> checked_mfcu_srcs;

  for (const auto& [uname, src] : all_unit_sources) {
    if (cu_mode == CompilationUnitMode::kMfcu && !out.has_unit_mutable_var &&
        checked_mfcu_srcs.insert(src).second) {
      if (auto ucu = ParseSingleUnitAst(src, uname, comp_opts); ucu.has_value()) {
        for (const lang::ModuleItem& uitem : ucu->unit_items) {
          if (const auto* vd = std::get_if<lang::VarDecl>(&uitem.node);
              vd != nullptr && !vd->is_const) {
            out.has_unit_mutable_var = true;
            break;
          }
        }
      } else {
        // Conservative fallback when a file cannot be parsed standalone under `-mfcu`.
        const auto mtoks = LexSourceRaw(src);
        int depth = 0;
        for (const RawTok& tk : mtoks) {
          if (tk.kind != RawTok::Kind::kIdent) continue;
          const std::string_view w = tk.text;
          if (w == "module" || w == "macromodule" || w == "interface" || w == "package" ||
              w == "program" || w == "checker" || w == "primitive" || w == "config" ||
              w == "class" || w == "function" || w == "task" || w == "covergroup") {
            ++depth;
          } else if (w == "endmodule" || w == "endinterface" || w == "endpackage" ||
                     w == "endprogram" || w == "endchecker" || w == "endprimitive" ||
                     w == "endconfig" || w == "endclass" || w == "endfunction" ||
                     w == "endtask" || w == "endgroup") {
            if (depth > 0) --depth;
          } else if (depth == 0 && IsUnitVarFallbackKw(w)) {
            out.has_unit_mutable_var = true;
            break;
          }
        }
      }
    }

    auto toks = LexSourceRaw(src);
    int scope_depth = 0;
    for (size_t i = 0u; i < toks.size(); ++i) {
      if (toks[i].kind != RawTok::Kind::kIdent) continue;
      const std::string_view w = toks[i].text;
      if (w == "module" || w == "macromodule" || w == "interface" || w == "package" ||
          w == "program" || w == "checker" || w == "primitive") {
        ++scope_depth;
        if (w == "interface" && i + 1u < toks.size() && toks[i + 1u].kind == RawTok::Kind::kIdent) {
          size_t ni = i + 1u;
          if (toks[ni].text == "static" || toks[ni].text == "automatic") ++ni;
          if (ni < toks.size() && toks[ni].kind == RawTok::Kind::kIdent) {
            out.known_interfaces.emplace(toks[ni].text);
          }
        }
        continue;
      }
      if (w == "endmodule" || w == "endinterface" || w == "endpackage" || w == "endprogram" ||
          w == "endchecker" || w == "endprimitive") {
        if (scope_depth > 0) --scope_depth;
        continue;
      }
      if (w == "config") {
        out.has_config_decl = true;
        ++scope_depth;
        continue;
      }
      if (w == "endconfig") {
        if (scope_depth > 0) --scope_depth;
        continue;
      }
      if (scope_depth > 0 && w == target_mod && uname != target_mod) {
        size_t j = i + 1u;
        if (j < toks.size() && toks[j].text == "#") {
          ++j;
          if (j < toks.size() && toks[j].text == "(") j = SkipBalancedRaw(toks, j, "(", ")");
        }
        while (j < toks.size() && toks[j].kind == RawTok::Kind::kIdent &&
               toks[j].text != "import") {
          const std::string_view cand_inst = toks[j].text;
          size_t k = j + 1u;
          while (k < toks.size() && toks[k].text == "[") k = SkipBalancedRaw(toks, k, "[", "]");
          if (k >= toks.size() || toks[k].text != "(") break;
          out.inst_names_of_target.emplace(cand_inst);
          k = SkipBalancedRaw(toks, k, "(", ")");
          if (k < toks.size() && toks[k].text == ",") {
            j = k + 1u;
            continue;
          }
          break;
        }
      }
    }
    lexed.emplace_back(uname, std::move(toks));
  }

  for (const auto& [uname, toks] : lexed) {
    if (uname == target_mod) continue;
    for (size_t i = 0u; i < toks.size(); ++i) {
      if (toks[i].kind != RawTok::Kind::kIdent) continue;
      const std::string_view w = toks[i].text;
      if (w == "defparam" || w == "bind") {
        const size_t end = SkipToStmtSemiRaw(toks, i + 1u);
        for (size_t k = i + 1u; k < end; ++k) {
          if (toks[k].kind == RawTok::Kind::kIdent &&
              (closure_mods.contains(std::string(toks[k].text)) ||
               out.inst_names_of_target.contains(std::string(toks[k].text)))) {
            if (w == "defparam") out.has_external_defparam = true;
            else out.has_external_bind = true;
          }
        }
        i = (end > 0u) ? (end - 1u) : i;
        continue;
      }
      if (out.inst_names_of_target.contains(std::string(w))) {
        size_t j = i + 1u;
        while (j < toks.size() && toks[j].text == "[") j = SkipBalancedRaw(toks, j, "[", "]");
        if (j + 1u < toks.size() && toks[j].text == "." &&
            toks[j + 1u].kind == RawTok::Kind::kIdent) {
          std::string rel;
          size_t m = j + 1u;
          while (m < toks.size() && toks[m].kind == RawTok::Kind::kIdent) {
            if (!rel.empty()) rel.push_back('.');
            rel.append(toks[m].text);
            ++m;
            while (m < toks.size() && toks[m].text == "[") m = SkipBalancedRaw(toks, m, "[", "]");
            if (m < toks.size() && toks[m].text == ".") {
              ++m;
              continue;
            }
            break;
          }
          const bool is_direct_port =
              (rel.find('.') == std::string::npos) && target_ports.contains(rel);
          const bool is_href_exported =
              (href_manifest != nullptr && href_manifest->MatchesPath(rel));
          if (!is_direct_port && !is_href_exported) out.has_unexported_downward_xmr = true;
        }
      }
    }
  }
  return out;
}

void CollectModuleLocalDecls(const lang::ModuleDecl& mod, ModuleAstScanState& st) {
  for (const lang::ParamDecl& p : mod.params) {
    if (!p.name.empty()) st.local_decls.insert(p.name);
  }
  for (const lang::PortDecl& pt : mod.ports) {
    if (!pt.name.empty()) st.local_decls.insert(pt.name);
  }
  auto walk_items = [&](auto&& self, std::span<const lang::ModuleItem> items) -> void {
    for (const lang::ModuleItem& item : items) {
      std::visit(
          [&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, lang::ParamDecl> || std::is_same_v<T, lang::VarDecl> ||
                          std::is_same_v<T, lang::TypedefDecl> ||
                          std::is_same_v<T, lang::ClockingDecl> ||
                          std::is_same_v<T, lang::ClassDecl> ||
                          std::is_same_v<T, lang::CovergroupDecl> ||
                          std::is_same_v<T, lang::SvaNamedDecl>) {
              if (!n.name.empty()) st.local_decls.insert(n.name);
            } else if constexpr (std::is_same_v<T, lang::SubprogramDecl>) {
              if (!n.name.empty()) {
                st.local_decls.insert(n.name);
                st.local_subprograms.insert(n.name);
              }
            } else if constexpr (std::is_same_v<T, lang::ModuleInstDecl> ||
                                 std::is_same_v<T, lang::GateInstDecl>) {
              if (!n.inst_name.empty()) st.local_decls.insert(n.inst_name);
            } else if constexpr (std::is_same_v<T, lang::GenvarDecl>) {
              for (const std::string& gn : n.names) st.local_decls.insert(gn);
            } else if constexpr (std::is_same_v<T, lang::ImportDecl>) {
              if (!n.package_name.empty()) {
                st.imported_pkgs.insert(n.package_name);
                st.local_decls.insert(n.package_name);
              }
            } else if constexpr (std::is_same_v<T, lang::GenerateIfDecl>) {
              if (!n.then_label.empty()) st.local_decls.insert(n.then_label);
              if (!n.else_label.empty()) st.local_decls.insert(n.else_label);
              self(self, n.then_items);
              self(self, n.else_items);
            } else if constexpr (std::is_same_v<T, lang::GenerateForDecl>) {
              if (!n.var_name.empty()) st.local_decls.insert(n.var_name);
              if (!n.block_label.empty()) st.local_decls.insert(n.block_label);
              self(self, n.body_items);
            } else if constexpr (std::is_same_v<T, lang::DefparamDecl>) {
              st.saw_defparam = true;
            } else if constexpr (std::is_same_v<T, lang::BindDecl>) {
              st.saw_bind = true;
            }
          },
          item.node);
    }
  };
  walk_items(walk_items, mod.items);
}

}  // namespace

ModulePartitionEligibility CheckModulePartitionEligibility(
    const AnalyzedUnitRecord& rec, std::string_view unit_source,
    std::span<const std::pair<std::string, std::string>> all_unit_sources,
    CompilationUnitMode cu_mode, const HrefManifest* href_manifest,
    const std::unordered_set<std::string>* known_packages, const CompileOptions* comp_opts,
    const std::unordered_set<std::string>* transitive_child_mods) {
  ModulePartitionEligibility res;
  auto reject = [&](std::string reason) -> ModulePartitionEligibility {
    res.eligible = false;
    res.reject_reason = std::move(reason);
    return res;
  };

  if (rec.kind != DesignUnitKind::kModule) return reject("non-module design unit");
  if (rec.has_protected_regions) return reject("IEEE 1735 protected region");
  if (cu_mode == CompilationUnitMode::kMfcu &&
      (rec.has_persistent_directives || rec.has_resetall_or_defnet)) {
    return reject("mfcu persistent directives or default_nettype/resetall");
  }

  auto cu = ParseSingleUnitAst(
      unit_source, rec.source_path.empty() ? rec.name : rec.source_path, comp_opts);
  if (!cu.has_value()) return reject("failed to parse unit AST");
  if (!cu->configs.empty()) return reject("Clause 33 config in unit");

  const lang::ModuleDecl* mod = nullptr;
  for (const lang::ModuleDecl& m : cu->modules) {
    if (m.name == rec.name) {
      mod = &m;
      break;
    }
  }
  if (mod == nullptr) return reject("target module declaration not found");
  if (mod->is_interface || mod->is_program || mod->is_checker || mod->is_primitive ||
      mod->is_extern || mod->is_nested) {
    return reject("non-plain module kind");
  }

  for (const lang::PortDecl& pt : mod->ports) {
    if (pt.dir == lang::PortDir::kRef) return reject("ref port");
    if (pt.dir == lang::PortDir::kNone) return reject("interface or untyped port");
    if (pt.is_untyped || !pt.type.modport_name.empty() ||
        pt.type.kind == lang::BaseTypeKind::kVirtualInterface) {
      return reject("interface/modport/untyped port");
    }
    if (!pt.unpacked_dims.empty()) return reject("unpacked-array port");
    if (!pt.name.empty()) res.port_names.insert(pt.name);
  }

  std::unordered_set<std::string> closure_mods;
  if (transitive_child_mods != nullptr) {
    closure_mods = *transitive_child_mods;
    closure_mods.insert(rec.name);
  } else {
    closure_mods.insert(rec.name);
    for (const std::string& ref : rec.referenced_units) closure_mods.insert(ref);
  }

  const CrossUnitScanSummary cross = ScanCrossUnitInteractions(
      rec.name, closure_mods, res.port_names, all_unit_sources, cu_mode, href_manifest, comp_opts);
  if (cross.has_config_decl) return reject("Clause 33 config override present");
  if (cross.has_unit_mutable_var) return reject("mfcu shared $unit mutable variable");
  if (cross.has_external_defparam) return reject("cross-boundary defparam");
  if (cross.has_external_bind) return reject("external bind targeting module or child");
  if (cross.has_unexported_downward_xmr) return reject("unexported downward XMR into module");

  for (const lang::PortDecl& pt : mod->ports) {
    if (pt.type.kind == lang::BaseTypeKind::kNamed &&
        (pt.type.type_name == "interface" || cross.known_interfaces.contains(pt.type.type_name))) {
      return reject("interface-typed port");
    }
  }

  for (const lang::ParamDecl& pd : mod->params) {
    if (!pd.is_localparam) {
      if (!IsScalarOverridableParamType(pd)) return reject("non-scalar overridable parameter");
      if (!pd.name.empty()) res.overridable_param_names.push_back(pd.name);
    }
  }
  for (const lang::ModuleItem& item : mod->items) {
    if (const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
        pd != nullptr && !pd->is_localparam) {
      if (!IsScalarOverridableParamType(*pd)) return reject("non-scalar body parameter");
      if (!pd->name.empty() &&
          std::ranges::find(res.overridable_param_names, pd->name) ==
              res.overridable_param_names.end()) {
        res.overridable_param_names.push_back(pd->name);
      }
    }
  }

  ModuleAstScanState ast_state;
  for (const std::string& p : rec.imported_packages) ast_state.imported_pkgs.insert(p);
  for (const lang::ModuleItem& uitem : cu->unit_items) {
    if (const auto* imp = std::get_if<lang::ImportDecl>(&uitem.node);
        imp != nullptr && !imp->package_name.empty()) {
      ast_state.imported_pkgs.insert(imp->package_name);
      ast_state.local_decls.insert(imp->package_name);
    } else if (const auto* pd = std::get_if<lang::ParamDecl>(&uitem.node);
               pd != nullptr && !pd->name.empty()) {
      ast_state.local_decls.insert(pd->name);
    } else if (const auto* td = std::get_if<lang::TypedefDecl>(&uitem.node);
               td != nullptr && !td->name.empty()) {
      ast_state.local_decls.insert(td->name);
    } else if (const auto* cd = std::get_if<lang::ClassDecl>(&uitem.node);
               cd != nullptr && !cd->name.empty()) {
      ast_state.local_decls.insert(cd->name);
    } else if (const auto* sub = std::get_if<lang::SubprogramDecl>(&uitem.node);
               sub != nullptr && !sub->name.empty()) {
      ast_state.local_decls.insert(sub->name);
    } else if (const auto* vd = std::get_if<lang::VarDecl>(&uitem.node); vd != nullptr) {
      if (cu_mode == CompilationUnitMode::kMfcu && !vd->is_const) {
        return reject("mfcu $unit variable in module file");
      }
      if (!vd->name.empty()) ast_state.local_decls.insert(vd->name);
    }
  }
  CollectModuleLocalDecls(*mod, ast_state);
  if (ast_state.saw_defparam) return reject("internal defparam");
  if (ast_state.saw_bind) return reject("internal bind");

  ScanModuleAstForPartition(*mod, cu->unit_items, ast_state);
  if (ast_state.saw_upward_xmr) return reject("upward or sibling XMR inside module");

  if (known_packages != nullptr) {
    for (const std::string& p : ast_state.const_eval_pkgs) {
      if (known_packages->contains(p)) res.const_eval_packages.insert(p);
    }
  } else {
    res.const_eval_packages = std::move(ast_state.const_eval_pkgs);
  }
  res.eligible = true;
  res.flags = 1u;
  return res;
}

}  // namespace svpp::frontend
