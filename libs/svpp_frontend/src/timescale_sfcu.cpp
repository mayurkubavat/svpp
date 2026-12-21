/**
 * @file timescale_sfcu.cpp
 * @brief Compilation-unit orchestration (`-mfcu` vs. `-sfcu`), `$unit` rewriting, and foreign
 * typedef checks.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <span>
#include <string_view>

#include "directive_check.hpp"
#include "lower_internal.hpp"
#include "sv/base/vfs.hpp"
#include "sv/syntax/lexer.hpp"
#include "svpp/base/text_util.hpp"
#include "timescale_unit.hpp"

namespace svpp::frontend::detail {
namespace {

void RewriteUnitScopeExpr(lang::Expr& expr, std::string_view unit_pkg);
void RewriteUnitScopeType(lang::DataType& dt, std::string_view unit_pkg);
void RewriteUnitScopeStmt(lang::Stmt& stmt, std::string_view unit_pkg);
void RewriteUnitScopeItem(lang::ModuleItem& item, std::string_view unit_pkg);

void RewriteUnitScopeType(lang::DataType& dt, std::string_view unit_pkg) {
  if (dt.package_name == "$unit") {
    dt.package_name = std::string(unit_pkg);
  }
  if (dt.type_name.starts_with("$unit::")) {
    dt.type_name = std::string(unit_pkg) + dt.type_name.substr(5u);
  }
  for (auto& d : dt.packed_dims) {
    if (d.msb != nullptr) {
      RewriteUnitScopeExpr(*d.msb, unit_pkg);
    }
    if (d.lsb != nullptr) {
      RewriteUnitScopeExpr(*d.lsb, unit_pkg);
    }
  }
  for (auto& m : dt.struct_fields) {
    if (m.type != nullptr) {
      RewriteUnitScopeType(*m.type, unit_pkg);
    }
    if (m.default_init != nullptr) {
      RewriteUnitScopeExpr(*m.default_init, unit_pkg);
    }
  }
  for (auto& em : dt.enum_members) {
    if (em.value != nullptr) {
      RewriteUnitScopeExpr(*em.value, unit_pkg);
    }
  }
  if (dt.type_op_expr != nullptr) {
    RewriteUnitScopeExpr(*dt.type_op_expr, unit_pkg);
  }
}

void RewriteUnitScopeExpr(lang::Expr& expr, std::string_view unit_pkg) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (n.package_scope == "$unit") {
            n.package_scope = std::string(unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          if (n.operand != nullptr) {
            RewriteUnitScopeExpr(*n.operand, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          if (n.lhs != nullptr) {
            RewriteUnitScopeExpr(*n.lhs, unit_pkg);
          }
          if (n.rhs != nullptr) {
            RewriteUnitScopeExpr(*n.rhs, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          if (n.cond != nullptr) {
            RewriteUnitScopeExpr(*n.cond, unit_pkg);
          }
          if (n.then_expr != nullptr) {
            RewriteUnitScopeExpr(*n.then_expr, unit_pkg);
          }
          if (n.else_expr != nullptr) {
            RewriteUnitScopeExpr(*n.else_expr, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          if (n.callee != nullptr) {
            RewriteUnitScopeExpr(*n.callee, unit_pkg);
          }
          for (auto& a : n.args) {
            if (a != nullptr) {
              RewriteUnitScopeExpr(*a, unit_pkg);
            }
          }
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          if (n.base != nullptr) {
            RewriteUnitScopeExpr(*n.base, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          if (n.base != nullptr) {
            RewriteUnitScopeExpr(*n.base, unit_pkg);
          }
          if (n.index != nullptr) {
            RewriteUnitScopeExpr(*n.index, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          if (n.base != nullptr) {
            RewriteUnitScopeExpr(*n.base, unit_pkg);
          }
          if (n.lhs != nullptr) {
            RewriteUnitScopeExpr(*n.lhs, unit_pkg);
          }
          if (n.rhs != nullptr) {
            RewriteUnitScopeExpr(*n.rhs, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          for (auto& el : n.elements) {
            if (el != nullptr) {
              RewriteUnitScopeExpr(*el, unit_pkg);
            }
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          if (n.count != nullptr) {
            RewriteUnitScopeExpr(*n.count, unit_pkg);
          }
          for (auto& el : n.elements) {
            if (el != nullptr) {
              RewriteUnitScopeExpr(*el, unit_pkg);
            }
          }
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          if (n.package_scope == "$unit") {
            n.package_scope = std::string(unit_pkg);
          }
          if (n.target_data_type != nullptr) {
            RewriteUnitScopeType(*n.target_data_type, unit_pkg);
          }
          if (n.width_expr != nullptr) {
            RewriteUnitScopeExpr(*n.width_expr, unit_pkg);
          }
          if (n.operand != nullptr) {
            RewriteUnitScopeExpr(*n.operand, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          for (auto& it : n.items) {
            if (it.value != nullptr) {
              RewriteUnitScopeExpr(*it.value, unit_pkg);
            }
          }
        }
      },
      expr.node);
}

void RewriteUnitScopeStmt(lang::Stmt& stmt, std::string_view unit_pkg) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          for (auto& lv : n.local_vars) {
            RewriteUnitScopeType(lv.type, unit_pkg);
            if (lv.init != nullptr) {
              RewriteUnitScopeExpr(*lv.init, unit_pkg);
            }
          }
          for (auto& s : n.stmts) {
            if (s != nullptr) {
              RewriteUnitScopeStmt(*s, unit_pkg);
            }
          }
        } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
          if (n.lhs != nullptr) {
            RewriteUnitScopeExpr(*n.lhs, unit_pkg);
          }
          if (n.rhs != nullptr) {
            RewriteUnitScopeExpr(*n.rhs, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
          if (n.expr != nullptr) {
            RewriteUnitScopeExpr(*n.expr, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          if (n.cond != nullptr) {
            RewriteUnitScopeExpr(*n.cond, unit_pkg);
          }
          if (n.then_branch != nullptr) {
            RewriteUnitScopeStmt(*n.then_branch, unit_pkg);
          }
          if (n.else_branch != nullptr) {
            RewriteUnitScopeStmt(*n.else_branch, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          for (auto& iv : n.init_vars) {
            RewriteUnitScopeType(iv.type, unit_pkg);
            if (iv.init != nullptr) {
              RewriteUnitScopeExpr(*iv.init, unit_pkg);
            }
          }
          for (auto& s : n.init_stmts) {
            if (s != nullptr) {
              RewriteUnitScopeStmt(*s, unit_pkg);
            }
          }
          if (n.cond != nullptr) {
            RewriteUnitScopeExpr(*n.cond, unit_pkg);
          }
          for (auto& s : n.step_stmts) {
            if (s != nullptr) {
              RewriteUnitScopeStmt(*s, unit_pkg);
            }
          }
          if (n.body != nullptr) {
            RewriteUnitScopeStmt(*n.body, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::WhileStmt>) {
          if (n.cond != nullptr) {
            RewriteUnitScopeExpr(*n.cond, unit_pkg);
          }
          if (n.body != nullptr) {
            RewriteUnitScopeStmt(*n.body, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
          if (n.count != nullptr) {
            RewriteUnitScopeExpr(*n.count, unit_pkg);
          }
          if (n.body != nullptr) {
            RewriteUnitScopeStmt(*n.body, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ForeverStmt>) {
          if (n.body != nullptr) {
            RewriteUnitScopeStmt(*n.body, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::DelayStmt>) {
          if (n.delay != nullptr) {
            RewriteUnitScopeExpr(*n.delay, unit_pkg);
          }
          if (n.body != nullptr) {
            RewriteUnitScopeStmt(*n.body, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
          if (n.body != nullptr) {
            RewriteUnitScopeStmt(*n.body, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
          if (n.value != nullptr) {
            RewriteUnitScopeExpr(*n.value, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          for (auto& b : n.branches) {
            if (b != nullptr) {
              RewriteUnitScopeStmt(*b, unit_pkg);
            }
          }
        }
      },
      stmt.node);
}

void RewriteUnitScopeItem(lang::ModuleItem& item, std::string_view unit_pkg) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::VarDecl>) {
          RewriteUnitScopeType(n.type, unit_pkg);
          if (n.init != nullptr) {
            RewriteUnitScopeExpr(*n.init, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ParamDecl>) {
          RewriteUnitScopeType(n.type, unit_pkg);
          if (n.default_value != nullptr) {
            RewriteUnitScopeExpr(*n.default_value, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::TypedefDecl>) {
          RewriteUnitScopeType(n.type, unit_pkg);
        } else if constexpr (std::is_same_v<T, lang::ContinuousAssignDecl>) {
          if (n.lhs != nullptr) {
            RewriteUnitScopeExpr(*n.lhs, unit_pkg);
          }
          if (n.rhs != nullptr) {
            RewriteUnitScopeExpr(*n.rhs, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::ProcessDecl>) {
          if (n.body != nullptr) {
            RewriteUnitScopeStmt(*n.body, unit_pkg);
          }
        } else if constexpr (std::is_same_v<T, lang::SubprogramDecl>) {
          RewriteUnitScopeType(n.return_type, unit_pkg);
          for (auto& a : n.args) {
            RewriteUnitScopeType(a.type, unit_pkg);
          }
          for (auto& s : n.body) {
            if (s != nullptr) {
              RewriteUnitScopeStmt(*s, unit_pkg);
            }
          }
        }
      },
      item.node);
}

}  // namespace

namespace {

/// IEEE 1800-2023 §22.5.1: inside macro stringification (`` `" ... `" ``), the 4-character
/// escape `` `\`" `` produces `\"`. Normalize `` `\`" `` -> `` `\" `` in a replay VFS overlay
/// only when at least one source buffer actually contains `` `\`" ``.
Result<lang::PreprocessOutput> PreprocessFilesWithMacroEscapes(
    lang::SourceManager& sources, const std::vector<uint32_t>& fids, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts) {
  lang::Preprocessor pp(sources, pp_opts);
  auto pp_out = pp.PreprocessFiles(fids);
  if (!pp_out.has_value()) {
    return pp_out;
  }
  constexpr std::string_view kIeeeEscQuote = "`\\`\"";
  const auto& files = sources.Files();
  const bool needs_norm =
      std::ranges::any_of(files, [&](const auto& f) { return f.content.contains(kIeeeEscQuote); });
  if (!needs_norm) {
    return pp_out;
  }

  lang::SourceManager norm_sm;
  for (const auto& dir : options.include_dirs) {
    norm_sm.AddIncludeDir(dir);
  }
  sv::VfsOverlay overlay;
  for (const auto& f : files) {
    std::string text = f.content;
    if (text.contains(kIeeeEscQuote)) {
      std::string out_s;
      out_s.reserve(text.size());
      size_t p = 0;
      while (p < text.size()) {
        if (p + 3u < text.size() && text[p] == '`' && text[p + 1u] == '\\' && text[p + 2u] == '`' &&
            text[p + 3u] == '"') {
          out_s += "`\\\"";
          p += 4u;
        } else {
          out_s.push_back(text[p++]);
        }
      }
      text = std::move(out_s);
    }
    overlay.SetFile(f.path, text);
    (void)norm_sm.AddBuffer(f.path, std::move(text));
  }
  auto norm_opts = pp_opts;
  norm_opts.vfs = overlay.Freeze(0);
  lang::Preprocessor norm_pp(norm_sm, std::move(norm_opts));
  return norm_pp.PreprocessFiles(fids);
}

}  // namespace

bool PrepareCompilationUnits(CompileResult& result, const std::vector<uint32_t>& fids,
                             const CompileOptions& options, const lang::PreprocessOptions& pp_opts,
                             const lang::FeatureFlags& parse_features, bool preprocess_only,
                             PreparedCompilationUnits& out) {
  auto emit_err = [&](const Error& err) {
    if (!result.diagnostics.HasErrors()) {
      Diagnostic d = Diagnostic::FromError(err);
      result.sources->EnrichDiagnostic(d, err.loc);
      result.diagnostics.Emit(std::move(d));
    }
  };

  if (options.cu_mode == CompilationUnitMode::kMfcu || fids.size() <= 1u) {
    auto pp_out = PreprocessFilesWithMacroEscapes(*result.sources, fids, options, pp_opts);
    if (!pp_out.has_value()) {
      emit_err(pp_out.error());
      return false;
    }
    ApplyLineDirectiveOverrides(*result.sources, *pp_out);
    CheckResetallPlacement(result, fids, options, pp_opts, *pp_out, out.directives.net_types);
    CollectUnitTimescales(result, fids, options, pp_opts, *pp_out, out.directives);
    if (result.diagnostics.HasErrors() || preprocess_only) {
      return false;
    }
    NormalizeCovergroupTransitionTokens(*pp_out);
    if (parse_features.edition >= lang::LrmEdition::kSv2009) {
      NormalizeSvaConstructTokens(*pp_out);
    }
    NormalizeMatchesCaseGuardTokens(*pp_out);
    auto cu = lang::ParseTokens(*pp_out, parse_features, result.sources.get(), &result.diagnostics);
    if (!cu.has_value() || result.diagnostics.HasErrors()) {
      if (!cu.has_value()) {
        emit_err(cu.error());
      }
      return false;
    }
    if (auto resolved = ResolveClassConstants(*cu, pp_out->tokens); !resolved.has_value()) {
      emit_err(resolved.error());
      return false;
    }
    out.cu = std::move(*cu);
    out.tokens = std::move(pp_out->tokens);
    return true;
  }

  // IEEE 1800-2023 §3.12.1 `-sfcu`: preprocess & parse each file in its own isolated
  // compilation unit (independent macros, timescales, default_nettype, and $unit scopes),
  // while merging shared design elements (`package`, `module`, `interface`, `program`, `config`).
  struct FileUnitData {
    std::string unit_pkg_name;
    lang::CompilationUnit cu;
    std::unordered_set<std::string> unit_typedefs;
    std::vector<lang::ImportDecl> unit_imports;
    std::vector<lang::ModuleItem> isolated_unit_items;

    FileUnitData() = default;
    FileUnitData(const FileUnitData&) = delete;
    FileUnitData& operator=(const FileUnitData&) = delete;
    FileUnitData(FileUnitData&&) = default;
    FileUnitData& operator=(FileUnitData&&) = default;
  };
  std::vector<FileUnitData> units;
  units.reserve(fids.size());
  std::unordered_set<std::string> all_unit_typedefs;

  for (size_t fi = 0; fi < fids.size(); ++fi) {
    const std::vector<uint32_t> single_fid{fids[fi]};
    auto pp_out = PreprocessFilesWithMacroEscapes(*result.sources, single_fid, options, pp_opts);
    if (!pp_out.has_value()) {
      emit_err(pp_out.error());
      return false;
    }
    ApplyLineDirectiveOverrides(*result.sources, *pp_out);
    CheckResetallPlacement(result, single_fid, options, pp_opts, *pp_out, out.directives.net_types);
    UnitDirectiveInfo file_dir;
    CollectUnitTimescales(result, single_fid, options, pp_opts, *pp_out, file_dir);
    for (const auto& [ename, ets] : file_dir.element_timescales) {
      out.directives.element_timescales.insert_or_assign(ename, ets);
    }
    if (file_dir.has_any_timescale) {
      out.directives.has_any_timescale = true;
    }
    if (file_dir.finest_precision_exp.has_value()) {
      out.directives.finest_precision_exp =
          out.directives.finest_precision_exp.has_value()
              ? std::min(*out.directives.finest_precision_exp, *file_dir.finest_precision_exp)
              : *file_dir.finest_precision_exp;
    }
    if (result.diagnostics.HasErrors()) {
      return false;
    }
    if (preprocess_only) {
      continue;
    }
    NormalizeCovergroupTransitionTokens(*pp_out);
    if (parse_features.edition >= lang::LrmEdition::kSv2009) {
      NormalizeSvaConstructTokens(*pp_out);
    }
    NormalizeMatchesCaseGuardTokens(*pp_out);
    auto cu = lang::ParseTokens(*pp_out, parse_features, result.sources.get(), &result.diagnostics);
    if (!cu.has_value() || result.diagnostics.HasErrors()) {
      if (!cu.has_value()) {
        emit_err(cu.error());
      }
      return false;
    }
    if (auto resolved = ResolveClassConstants(*cu, pp_out->tokens); !resolved.has_value()) {
      emit_err(resolved.error());
      return false;
    }
    // Under -sfcu, ensure elements in files with no `timescale`/`timeunit` keep their own
    // unit default instead of inheriting another file's `timescale`.
    const ir::TimescaleInfo file_default_ts =
        file_dir.unit_timescale.value_or(options.timescale_override.value_or(
            ir::TimescaleInfo{.unit_exp = -9, .precision_exp = -9}));
    for (const auto& mod : cu->modules) {
      if (!out.directives.element_timescales.contains(mod.name)) {
        out.directives.element_timescales.emplace(mod.name, file_default_ts);
      }
    }
    for (const auto& pkg : cu->packages) {
      if (!out.directives.element_timescales.contains(pkg.name)) {
        out.directives.element_timescales.emplace(pkg.name, file_default_ts);
      }
    }
    // Accumulate non-EOF tokens for downstream syntax helpers.
    for (const auto& t : pp_out->tokens) {
      if (!t.Is(lang::TokenKind::kEof)) {
        out.tokens.push_back(t);
      }
    }

    FileUnitData fud;
    fud.unit_pkg_name = fmt::format("__svpp_sfcu_unit_{}", fi);
    for (auto& item : cu->unit_items) {
      if (std::holds_alternative<lang::BindDecl>(item.node)) {
        out.cu.unit_items.push_back(std::move(item));
        continue;
      }
      if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node); td != nullptr) {
        fud.unit_typedefs.insert(td->name);
        all_unit_typedefs.insert(td->name);
      } else if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node); imp != nullptr) {
        fud.unit_imports.push_back(*imp);
      }
      RewriteUnitScopeItem(item, fud.unit_pkg_name);
      fud.isolated_unit_items.push_back(std::move(item));
    }
    cu->unit_items.clear();
    fud.cu = std::move(*cu);
    units.push_back(std::move(fud));
  }
  if (preprocess_only) {
    return false;
  }

  // First append all user-declared packages across all files so synthetic `$unit` packages can
  // reference any shared `package` regardless of file order.
  for (auto& u : units) {
    for (auto& pkg : u.cu.packages) {
      if (!u.isolated_unit_items.empty()) {
        for (auto& it : pkg.items) {
          RewriteUnitScopeItem(it, u.unit_pkg_name);
        }
        pkg.items.insert(pkg.items.begin(),
                         lang::ModuleItem{.node = lang::ImportDecl{.package_name = u.unit_pkg_name,
                                                                   .symbol_name = "*"},
                                          .loc = pkg.loc});
        for (const auto& imp : u.unit_imports) {
          pkg.items.insert(pkg.items.begin(), lang::ModuleItem{.node = imp, .loc = pkg.loc});
        }
      }
      out.cu.packages.push_back(std::move(pkg));
    }
  }
  // Then append each file's isolated synthetic `$unit` package.
  for (auto& u : units) {
    if (!u.isolated_unit_items.empty()) {
      lang::PackageDecl synth_pkg;
      synth_pkg.name = u.unit_pkg_name;
      synth_pkg.items = std::move(u.isolated_unit_items);
      out.cu.packages.push_back(std::move(synth_pkg));
    }
  }
  // Merge modules, interfaces, programs, checkers, and configs with per-file unit imports.
  for (auto& u : units) {
    const bool has_unit_pkg =
        !u.unit_typedefs.empty() || std::ranges::any_of(out.cu.packages, [&](const auto& p) {
          return p.name == u.unit_pkg_name;
        });
    for (auto& mod : u.cu.modules) {
      if (has_unit_pkg) {
        for (auto& p : mod.params) {
          RewriteUnitScopeType(p.type, u.unit_pkg_name);
          if (p.default_value != nullptr) {
            RewriteUnitScopeExpr(*p.default_value, u.unit_pkg_name);
          }
        }
        for (auto& p : mod.ports) {
          RewriteUnitScopeType(p.type, u.unit_pkg_name);
        }
        for (auto& it : mod.items) {
          RewriteUnitScopeItem(it, u.unit_pkg_name);
        }
        mod.items.insert(mod.items.begin(),
                         lang::ModuleItem{.node = lang::ImportDecl{.package_name = u.unit_pkg_name,
                                                                   .symbol_name = "*"},
                                          .loc = mod.loc});
        for (const auto& imp : u.unit_imports) {
          mod.items.insert(mod.items.begin(), lang::ModuleItem{.node = imp, .loc = mod.loc});
        }
      }
      // Track foreign `$unit` typedef names that must not leak into this module.
      if (!all_unit_typedefs.empty()) {
        std::unordered_set<std::string> foreign;
        for (const auto& td_name : all_unit_typedefs) {
          if (!u.unit_typedefs.contains(td_name)) {
            foreign.insert(td_name);
          }
        }
        if (!foreign.empty()) {
          out.directives.foreign_unit_typedefs.emplace(mod.name, std::move(foreign));
        }
      }
      out.cu.modules.push_back(std::move(mod));
    }
    for (auto& cfg : u.cu.configs) {
      out.cu.configs.push_back(std::move(cfg));
    }
  }
  return true;
}

void ValidateSfcuForeignTypedefs(CompileResult& result, const lang::ElaboratedDesign& elab,
                                 const UnitDirectiveInfo& directives) {
  if (directives.foreign_unit_typedefs.empty()) {
    return;
  }
  auto check_inst = [&](const auto& self, const lang::ElaboratedInstance& inst) -> void {
    const auto fit = directives.foreign_unit_typedefs.find(inst.module_name);
    if (fit != directives.foreign_unit_typedefs.end()) {
      const auto& foreign = fit->second;
      auto check_sig = [&](const lang::ElaboratedSignal& s) {
        if (s.type.kind == lang::BaseTypeKind::kNamed && foreign.contains(s.type.type_name) &&
            !inst.typedefs.contains(s.type.type_name) &&
            !elab.module_decls.contains(s.type.type_name)) {
          auto diag = Diagnostic::MakeError(
              DiagnosticCode::kElabGeneral,
              fmt::format("compilation-unit typedef '{}' from another file is not visible "
                          "in '{}' under -sfcu (IEEE 1800-2023 §3.12.1)",
                          s.type.type_name, inst.module_name),
              result.sources->MakeSpan(s.loc, static_cast<uint32_t>(s.type.type_name.size())));
          result.sources->EnrichDiagnostic(diag, s.loc);
          result.diagnostics.Emit(std::move(diag));
        }
      };
      for (const auto& p : inst.ports) {
        check_sig(p);
      }
      for (const auto& s : inst.signals) {
        check_sig(s);
      }
    }
    for (const auto& child : inst.children) {
      self(self, child);
    }
  };
  for (const auto& root : elab.roots) {
    check_inst(check_inst, root);
  }
}

}  // namespace svpp::frontend::detail
