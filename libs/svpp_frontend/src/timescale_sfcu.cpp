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

#include "diag_setup.hpp"
#include "directive_check.hpp"
#include "lower_internal.hpp"
#include "sv/base/vfs.hpp"
#include "sv/syntax/lexer.hpp"
#include "svpp/base/text_util.hpp"
#include "timescale_unit.hpp"

namespace svpp::frontend::detail {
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
  if (norm_opts.diagnostics != nullptr) {
    norm_opts.diagnostics->Clear();
  }
  lang::Preprocessor norm_pp(norm_sm, std::move(norm_opts));
  return norm_pp.PreprocessFiles(fids);
}

Result<lang::PreprocessOutput> PreprocessAndSyncInlineWaivers(
    CompileResult& result, const std::vector<uint32_t>& fids, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, InlineWaiverScannerState* inline_scanner) {
  DiagnosticBag pp_diags;
  pp_diags.SetMaxErrors(0u);
  pp_diags.SetSourceLookup(result.sources->MakeSourceLookup());
  lang::PreprocessOptions local_pp = pp_opts;
  local_pp.diagnostics = &pp_diags;
  auto pp_out = PreprocessFilesWithMacroEscapes(*result.sources, fids, options, local_pp);
  if (inline_scanner != nullptr) {
    inline_scanner->Sync(*result.sources, result.diagnostics);
  } else if (options.enable_inline_waivers) {
    InlineWaiverScannerState fallback;
    fallback.Sync(*result.sources, result.diagnostics);
  }
  result.diagnostics.MergeFrom(pp_diags);
  return pp_out;
}

void NormalizeUnitScopeTokens(lang::PreprocessOutput& pp_out) {
  auto& toks = pp_out.tokens;
  for (size_t i = 0; i + 1u < toks.size(); ++i) {
    if (toks[i].Is(lang::TokenKind::kSystemIdent) && toks[i].text == "$unit" &&
        toks[i + 1u].text == "::") {
      toks[i].kind = lang::TokenKind::kIdent;
    }
  }
}

}  // namespace

bool PrepareCompilationUnits(CompileResult& result, const std::vector<uint32_t>& fids,
                             const CompileOptions& options, const lang::PreprocessOptions& pp_opts,
                             const lang::FeatureFlags& parse_features, bool preprocess_only,
                             PreparedCompilationUnits& out,
                             InlineWaiverScannerState* inline_scanner) {
  auto emit_err = [&](const Error& err) {
    if (!result.diagnostics.HasErrors()) {
      Diagnostic d = Diagnostic::FromError(err);
      result.sources->EnrichDiagnostic(d, err.loc);
      result.diagnostics.Emit(std::move(d));
    }
  };

  if (options.cu_mode == CompilationUnitMode::kMfcu || fids.size() <= 1u) {
    auto pp_out = PreprocessAndSyncInlineWaivers(result, fids, options, pp_opts, inline_scanner);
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
    NormalizeUnitScopeTokens(*pp_out);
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
    auto pp_out =
        PreprocessAndSyncInlineWaivers(result, single_fid, options, pp_opts, inline_scanner);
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
    if (file_dir.forced_override_timescale.has_value()) {
      out.directives.forced_override_timescale = file_dir.forced_override_timescale;
      out.directives.unit_timescale = file_dir.forced_override_timescale;
      out.directives.finest_precision_exp = file_dir.forced_override_timescale->precision_exp;
    } else if (file_dir.finest_precision_exp.has_value()) {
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
    NormalizeUnitScopeTokens(*pp_out);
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
    const ir::TimescaleInfo file_default_ts = options.override_timescale.value_or(
        file_dir.unit_timescale.value_or(options.timescale_override.value_or(
            ir::TimescaleInfo{.unit_exp = -9, .precision_exp = -9})));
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

  // Emit each file's isolated synthetic `$unit` package BEFORE that file's user packages so
  // `import __svpp_sfcu_unit_<fi>::*;` inside user packages elaborates cleanly while still
  // allowing earlier files' user packages to be imported by later files' `$unit` items.
  for (auto& u : units) {
    const bool has_synth = !u.isolated_unit_items.empty();
    if (has_synth) {
      lang::PackageDecl synth_pkg;
      synth_pkg.name = u.unit_pkg_name;
      synth_pkg.items = std::move(u.isolated_unit_items);
      out.cu.packages.push_back(std::move(synth_pkg));
    }
    for (auto& pkg : u.cu.packages) {
      if (has_synth) {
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
          for (auto& ud : p.unpacked_dims) {
            RewriteUnitScopeRangeDim(ud, u.unit_pkg_name);
          }
          if (p.default_value != nullptr) {
            RewriteUnitScopeExpr(*p.default_value, u.unit_pkg_name);
          }
        }
        for (auto& p : mod.ports) {
          RewriteUnitScopeType(p.type, u.unit_pkg_name);
          for (auto& ud : p.unpacked_dims) {
            RewriteUnitScopeRangeDim(ud, u.unit_pkg_name);
          }
          if (p.default_value != nullptr) {
            RewriteUnitScopeExpr(*p.default_value, u.unit_pkg_name);
          }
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
            inst.FindTypedef(s.type.type_name) == nullptr &&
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
      for (const auto& p : inst.Ports()) {
        check_sig(p);
      }
      for (const auto& s : inst.Signals()) {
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
