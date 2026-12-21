/**
 * @file compile_driver.cpp
 * @brief Top-level frontend compilation driver (`CompileFiles`, `CompileString`,
 * `PreprocessFilesWithDiagnostics`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <utility>

#include "config_libmap.hpp"
#include "directive_check.hpp"
#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"
#include "svpp/ir/partition.hpp"
#include "timescale_unit.hpp"
#include "upf_builtin_pkg.hpp"

namespace svpp::frontend {

Result<ir::SimDesign> LowerToIr(const lang::SourceManager& sources,
                                const lang::ElaboratedDesign& elaborated, DiagnosticBag* diags) {
  detail::Lowerer lowerer(sources, elaborated, diags);
  return lowerer.Run();
}

namespace {

CompileResult RunCompilePipeline(std::shared_ptr<lang::SourceManager> sm,
                                 const std::vector<uint32_t>& fids, const CompileOptions& options,
                                 DiagnosticBag diags, bool preprocess_only = false) {
  CompileResult res;
  res.sources = std::move(sm);
  res.diagnostics = std::move(diags);
  if (res.diagnostics.HasErrors()) {
    return res;
  }

  lang::LrmEdition effective_edition = options.lrm_edition;
  if (effective_edition == lang::LrmEdition::kSv2023 &&
      options.features.edition != lang::LrmEdition::kSv2023) {
    effective_edition = options.features.edition;
  }
  lang::EditionPolicy effective_policy = options.edition_policy;
  if (effective_policy == lang::EditionPolicy::All() &&
      options.features.edition_policy != lang::EditionPolicy::All()) {
    effective_policy = options.features.edition_policy;
  }
  effective_policy.default_edition = effective_edition;

  lang::PreprocessOptions pp_opts;
  pp_opts.initial_defines = options.defines;
  pp_opts.max_macro_expansions = options.max_macro_expansions;
  pp_opts.max_expanded_bytes = options.max_expanded_bytes;
  pp_opts.vcs_compat_ops = options.vcs_compat_ops;
  pp_opts.edition_policy = effective_policy;
  pp_opts.diagnostics = &res.diagnostics;

  lang::FeatureFlags parse_features = options.features;
  parse_features.edition = effective_edition;
  parse_features.edition_policy = effective_policy;

  detail::PreparedCompilationUnits prepared;
  if (!detail::PrepareCompilationUnits(res, fids, options, pp_opts, parse_features, preprocess_only,
                                       prepared)) {
    return res;
  }
  auto& cu_ref = prepared.cu;
  auto* cu = &cu_ref;
  const auto& net_types = prepared.directives.net_types;
  // The SDK only retains the last directive. Mixed compilation units are
  // checked per design element when implicit nets are allocated.
  if (std::ranges::any_of(net_types,
                          [](const auto& entry) { return entry.second != lang::NetKind::kNone; })) {
    cu->default_nettype = "wire";
  }
  detail::NormalizeSequenceEvents(*cu);
  detail::ConfigLibState cfg_state;
  if (auto st = detail::PrepareConfigAndLibraries(*res.sources, fids, *cu, options, pp_opts,
                                                  parse_features, res.diagnostics, cfg_state);
      !st.has_value() || res.diagnostics.HasErrors()) {
    if (!res.diagnostics.HasErrors() && !st.has_value()) {
      Diagnostic d = Diagnostic::FromError(st.error());
      res.sources->EnrichDiagnostic(d, st.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    return res;
  }
  detail::NormalizeUnnamedGenerateBlocks(*cu);
  detail::StashedGenerateBinds stashed_gen_binds;
  detail::ExtractGenerateNestedBinds(*cu, stashed_gen_binds);
  if (auto st = detail::InjectBuiltinUpfPackageIfNeeded(*res.sources, *cu, prepared.tokens, pp_opts,
                                                        parse_features, res.diagnostics);
      !st.has_value() || res.diagnostics.HasErrors()) {
    if (!res.diagnostics.HasErrors() && !st.has_value()) {
      Diagnostic d = Diagnostic::FromError(st.error());
      res.sources->EnrichDiagnostic(d, st.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    return res;
  }

  lang::ElaborateOptions elab_opts;
  elab_opts.top_module = options.top_module;
  elab_opts.config_name = options.config_name;
  elab_opts.param_overrides = options.param_overrides;
  elab_opts.allow_no_modules = options.allow_no_modules;
  elab_opts.sources = res.sources.get();

  std::optional<lang::ElaboratedDesign> elab_opt;
  DiagnosticBag final_elab_diags(options.diag_filter);
  for (uint32_t pass = 0u; pass < 6u; ++pass) {
    DiagnosticBag pass_diags(options.diag_filter);
    elab_opts.diagnostics = &pass_diags;
    auto elab = lang::Elaborate(*cu, elab_opts);
    if (!elab.has_value() || pass_diags.HasErrors()) {
      for (const Diagnostic& d : pass_diags.Diagnostics()) {
        res.diagnostics.Emit(d);
      }
      if (!res.diagnostics.HasErrors() && !elab.has_value()) {
        Diagnostic d = Diagnostic::FromError(elab.error());
        res.sources->EnrichDiagnostic(d, elab.error().loc);
        res.diagnostics.Emit(std::move(d));
      }
      return res;
    }
    bool need_reelab = false;
    if (detail::HoistCrossBranchDefparams(*elab, *cu)) {
      need_reelab = true;
    }
    if (detail::RefineConfigBindingsFromElab(*elab, *cu, cfg_state)) {
      need_reelab = true;
    }
    if (!need_reelab) {
      if (detail::MaterializeGenerateNestedBinds(*elab, stashed_gen_binds, *cu)) {
        need_reelab = true;
      }
      if (detail::ExpandMultiLibraryBinds(*elab, *cu, cfg_state)) {
        need_reelab = true;
      }
    }
    if (!need_reelab || pass == 5u) {
      if (need_reelab && pass == 5u) {
        pass_diags.Emit(Diagnostic::MakeWarning(
            DiagnosticCode::kElabGeneral,
            "elaboration re-convergence hit maximum pass limit (6) with pending "
            "defparam/config/bind updates",
            DiagnosticSpan{}));
      }
      elab_opt = std::move(*elab);
      final_elab_diags = std::move(pass_diags);
      break;
    }
  }
  for (const Diagnostic& d : final_elab_diags.Diagnostics()) {
    res.diagnostics.Emit(d);
  }
  auto& elab = elab_opt;

  if (!elab.has_value()) {
    return res;
  }

  detail::ValidateSfcuForeignTypedefs(res, *elab, prepared.directives);
  if (res.diagnostics.HasErrors()) {
    return res;
  }

  if (options.timescale_override.has_value() && !prepared.directives.has_any_timescale) {
    elab->timescale = lang::Timescale{
        .unit_exp = options.timescale_override->unit_exp,
        .precision_exp = options.timescale_override->precision_exp,
    };
  }
  // ElaboratedDesign retains $unit classes and subprograms but omits variable declarations.
  // Borrow the parsed items for lowering while the compilation unit is still alive.
  detail::Lowerer lowerer(*res.sources, *elab, &res.diagnostics);
  auto design = lowerer.Run(cu->unit_items, prepared.tokens, net_types, &prepared.directives);
  if (!design.has_value() || res.diagnostics.HasErrors()) {
    if (!res.diagnostics.HasErrors() && !design.has_value()) {
      Diagnostic d = Diagnostic::FromError(design.error());
      res.sources->EnrichDiagnostic(d, design.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    return res;
  }

  res.design = std::move(*design);
  return res;
}

CompileResult RunFilePipeline(const std::vector<std::filesystem::path>& files,
                              const CompileOptions& options, bool preprocess_only) {
  auto sm = std::make_shared<lang::SourceManager>();
  for (const auto& dir : options.include_dirs) {
    sm->AddIncludeDir(dir);
  }
  DiagnosticBag diags(options.diag_filter);
  std::vector<uint32_t> fids;
  fids.reserve(files.size());
  std::vector<ProtectedEnvelopeMeta> ip_envelopes;
  std::vector<std::pair<std::string, std::string>> redacted_buffers;
  for (const auto& path : files) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
      diags.EmitError(DiagnosticCode::kIoError, fmt::format("failed to open '{}'", path.string()),
                      DiagnosticSpan{.file_path = path.string()});
      continue;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string raw = ss.str();
    if (raw.contains("`pragma protect")) {
      auto dec = DecryptSource1735(path.string(), raw, options.ip_key_resolver);
      if (!dec.has_value()) {
        diags.EmitError(DiagnosticCode::kParseInvalidDecl, dec.error().message,
                        DiagnosticSpan{.file_path = path.string()});
        continue;
      }
      const uint32_t fid = sm->AddBuffer(path.string(), std::move(dec->decrypted_source));
      fids.push_back(fid);
      for (ProtectedEnvelopeMeta& env : dec->envelopes) {
        env.file_id = fid;
        ip_envelopes.push_back(std::move(env));
      }
      redacted_buffers.emplace_back(path.string(), std::move(dec->redacted_source));
    } else {
      const uint32_t fid = sm->AddBuffer(path.string(), raw);
      fids.push_back(fid);
      redacted_buffers.emplace_back(path.string(), std::move(raw));
    }
  }
  CompileResult res =
      RunCompilePipeline(std::move(sm), fids, options, std::move(diags), preprocess_only);
  FinalizeProtectedCompilation(res, ip_envelopes, redacted_buffers);
  return res;
}

}  // namespace

PreprocessResult PreprocessFilesWithDiagnostics(const std::vector<std::filesystem::path>& files,
                                                const CompileOptions& options) {
  auto result = RunFilePipeline(files, options, true);
  return {.diagnostics = std::move(result.diagnostics), .sources = std::move(result.sources)};
}

CompileResult CompileFilesWithDiagnostics(const std::vector<std::filesystem::path>& files,
                                          const CompileOptions& options) {
  return RunFilePipeline(files, options, false);
}

CompileResult CompileStringWithDiagnostics(std::string virtual_path, std::string content,
                                           const CompileOptions& options) {
  auto sm = std::make_shared<lang::SourceManager>();
  for (const auto& dir : options.include_dirs) {
    sm->AddIncludeDir(dir);
  }
  if (content.contains("`pragma protect")) {
    DiagnosticBag diags(options.diag_filter);
    auto dec = DecryptSource1735(virtual_path, content, options.ip_key_resolver);
    if (!dec.has_value()) {
      diags.EmitError(DiagnosticCode::kParseInvalidDecl, dec.error().message,
                      DiagnosticSpan{.file_path = virtual_path});
      return CompileResult{.design = std::nullopt, .diagnostics = std::move(diags), .sources = sm};
    }
    const uint32_t fid = sm->AddBuffer(virtual_path, std::move(dec->decrypted_source));
    for (ProtectedEnvelopeMeta& env : dec->envelopes) {
      env.file_id = fid;
    }
    std::vector<std::pair<std::string, std::string>> redacted;
    redacted.emplace_back(virtual_path, std::move(dec->redacted_source));
    CompileResult res = RunCompilePipeline(std::move(sm), {fid}, options, std::move(diags));
    FinalizeProtectedCompilation(res, dec->envelopes, redacted);
    return res;
  }
  const uint32_t fid = sm->AddBuffer(std::move(virtual_path), std::move(content));
  return RunCompilePipeline(std::move(sm), {fid}, options, DiagnosticBag(options.diag_filter));
}

Result<ir::SimDesign> CompileFiles(const std::vector<std::filesystem::path>& files,
                                   const CompileOptions& options) {
  CompileResult res = CompileFilesWithDiagnostics(files, options);
  if (!res.design.has_value() || res.diagnostics.HasErrors()) {
    return std::unexpected(res.diagnostics.FirstError());
  }
  return std::move(*res.design);
}

Result<ir::SimDesign> CompileString(std::string virtual_path, std::string content,
                                    const CompileOptions& options) {
  CompileResult res =
      CompileStringWithDiagnostics(std::move(virtual_path), std::move(content), options);
  if (!res.design.has_value() || res.diagnostics.HasErrors()) {
    return std::unexpected(res.diagnostics.FirstError());
  }
  return std::move(*res.design);
}

}  // namespace svpp::frontend
