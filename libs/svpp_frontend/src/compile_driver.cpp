/**
 * @file compile_driver.cpp
 * @brief Top-level frontend compilation driver (`CompileFiles`, `CompileString`,
 * `PreprocessFilesWithDiagnostics`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <fstream>
#include <optional>
#include <sstream>
#include <unordered_set>
#include <utility>
#include <vector>

#include "config_libmap.hpp"
#include "diag_setup.hpp"
#include "directive_check.hpp"
#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"
#include "svpp/ir/partition.hpp"
#include "timescale_unit.hpp"
#include "unit_cas_bridge.hpp"
#include "upf_builtin_pkg.hpp"

namespace svpp::frontend {

Result<ir::SimDesign> LowerToIr(const lang::SourceManager& sources,
                                const lang::ElaboratedDesign& elaborated, DiagnosticBag* diags) {
  detail::Lowerer lowerer(sources, elaborated, diags);
  return lowerer.Run();
}

namespace {

/// Reads a source file directly into a single string without intermediate `ostringstream` copies,
/// falling back cleanly to streaming `rdbuf()` on non-seekable inputs (pipes, FIFOs, `/dev/stdin`).
[[nodiscard]] std::optional<std::string> ReadFileDirect(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::nullopt;
  }
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  if (ifs.good() && end_pos > 0) {
    std::string raw(static_cast<size_t>(end_pos), '\0');
    ifs.seekg(0, std::ios::beg);
    if (ifs.read(raw.data(), static_cast<std::streamsize>(raw.size())) || ifs.eof()) {
      raw.resize(static_cast<size_t>(ifs.gcount()));
      return raw;
    }
  }
  ifs.clear();
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return std::move(ss).str();
}

/// Drops preprocessed tokens not needed by `Lowerer` (`PortSyntax`, `IndexClassSyntax`,
/// `RegisterGlobalVars`, and `#delay`/gate/net-delay scans) and frees the full token buffer
/// BEFORE elaboration runs. Inserts a synthetic `;` with unknown loc across dropped gaps so
/// local backward/forward scans never cross unrelated statements.
void CompactTokensForLowerer(std::vector<lang::Token>& tokens, const lang::CompilationUnit& cu) {
  const size_t n = tokens.size();
  if (n == 0u) {
    return;
  }
  std::unordered_set<std::string_view> unit_var_names;
  for (const lang::ModuleItem& item : cu.unit_items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&item.node); vd != nullptr) {
      unit_var_names.insert(vd->name);
    }
  }

  using K = lang::TokenKind;
  std::vector<uint8_t> keep(n, 0u);
  size_t kept_count = 0u;
  auto mark = [&](size_t idx) {
    if (idx < n && keep[idx] == 0u) {
      keep[idx] = 1u;
      ++kept_count;
    }
  };

  for (size_t i = 0u; i < n; ++i) {
    const lang::Token& tok = tokens[i];
    // 1. PortSyntax qualifiers (§23.2.2).
    if (tok.kind == K::kKwVar || tok.kind == K::kKwSigned || tok.kind == K::kKwUnsigned ||
        tok.kind == K::kKwInput || tok.kind == K::kKwOutput || tok.kind == K::kKwInout ||
        tok.kind == K::kKwRef) {
      mark(i);
    }
    // 2. IndexClassSyntax: class headers (`class`/`interface`/`virtual` .. `;`/`endclass`) and
    //    `ident ::` scope prefixes.
    if (tok.kind == K::kKwClass || tok.kind == K::kKwInterface || tok.kind == K::kKwVirtual) {
      if (i > 0u) {
        mark(i - 1u);
      }
      mark(i);
      const bool is_cls_hdr =
          (tok.kind == K::kKwClass &&
           (i == 0u || (tokens[i - 1u].kind != K::kKwVirtual &&
                        tokens[i - 1u].kind != K::kKwInterface))) ||
          ((tok.kind == K::kKwVirtual || tok.kind == K::kKwInterface) && i + 1u < n &&
           tokens[i + 1u].kind == K::kKwClass);
      if (is_cls_hdr) {
        uint32_t paren_depth = 0u;
        const size_t start = (tok.kind == K::kKwClass) ? (i + 1u) : (i + 2u);
        if (tok.kind != K::kKwClass) {
          mark(i + 1u);
        }
        for (size_t j = start; j < n; ++j) {
          mark(j);
          if (tokens[j].kind == K::kLParen) {
            ++paren_depth;
          } else if (tokens[j].kind == K::kRParen && paren_depth > 0u) {
            --paren_depth;
          } else if (paren_depth == 0u &&
                     (tokens[j].kind == K::kSemicolon || tokens[j].kind == K::kKwEndclass)) {
            break;
          }
        }
      }
    }
    if (tok.kind == K::kIdent && i + 1u < n && tokens[i + 1u].kind == K::kDoubleColon) {
      mark(i);
      mark(i + 1u);
      mark(i + 2u);
      mark(i + 3u);
    }
    // 3. RegisterGlobalVars: `$unit` variable declaration/use order.
    if (!unit_var_names.empty() && tok.kind == K::kIdent && unit_var_names.contains(tok.text)) {
      mark(i);
    }
    // 4. LowerGlsSpecifyAndUdps: `primitive ... endprimitive`, `specify ... endspecify`, and
    //    enclosing `module`/`macromodule` ... `endmodule` headers.
    if ((tok.text == "module" || tok.text == "macromodule") && i + 1u < n) {
      mark(i);
      size_t name_i = i + 1u;
      if (tokens[name_i].text == "static" || tokens[name_i].text == "automatic") {
        mark(name_i);
        ++name_i;
      }
      if (name_i < n) {
        mark(name_i);
      }
    } else if (tok.kind == K::kKwEndmodule || tok.text == "endmodule") {
      mark(i);
    } else if (tok.text == "primitive" && i + 1u < n && tokens[i + 1u].kind == K::kIdent) {
      for (size_t j = i; j < n; ++j) {
        mark(j);
        if (tokens[j].text == "endprimitive") {
          break;
        }
      }
    } else if (tok.text == "specify") {
      for (size_t j = i; j < n; ++j) {
        mark(j);
        if (tokens[j].text == "endspecify") {
          break;
        }
      }
    }
    // 5. Delay/gate/net/port-delay scans: preserve the enclosing statement around every `#`.
    if (tok.kind == K::kHash || tok.text == "#") {
      mark(i);
      int b_paren = 0;
      int b_brack = 0;
      const size_t b_min = (i > 256u) ? (i - 256u) : 0u;
      for (size_t b = i; b > b_min;) {
        --b;
        mark(b);
        const K bk = tokens[b].kind;
        if (bk == K::kRParen) {
          ++b_paren;
        } else if (bk == K::kLParen) {
          if (b_paren > 0) {
            --b_paren;
          }
        } else if (bk == K::kRBracket) {
          ++b_brack;
        } else if (bk == K::kLBracket) {
          if (b_brack > 0) {
            --b_brack;
          }
        } else if (b_paren == 0 && b_brack == 0 &&
                   (bk == K::kSemicolon || bk == K::kKwBegin || bk == K::kKwEnd ||
                    bk == K::kKwModule || bk == K::kKwEndmodule)) {
          break;
        }
      }
      int f_paren = 0;
      int f_brack = 0;
      const size_t f_max = std::min(n, i + 256u);
      for (size_t f = i + 1u; f < f_max; ++f) {
        mark(f);
        const K fk = tokens[f].kind;
        if (fk == K::kLParen) {
          ++f_paren;
        } else if (fk == K::kRParen) {
          if (f_paren > 0) {
            --f_paren;
          }
        } else if (fk == K::kLBracket) {
          ++f_brack;
        } else if (fk == K::kRBracket) {
          if (f_brack > 0) {
            --f_brack;
          }
        } else if (f_paren == 0 && f_brack == 0 &&
                   (fk == K::kSemicolon || fk == K::kKwEndmodule)) {
          break;
        }
      }
    }
  }

  std::vector<lang::Token> compacted;
  compacted.reserve(kept_count + std::min<size_t>(kept_count, 64u));
  size_t last_kept = n;
  for (size_t i = 0u; i < n; ++i) {
    if (keep[i] == 0u) {
      continue;
    }
    if (last_kept < n && last_kept + 1u < i) {
      lang::Token sep;
      sep.kind = K::kSemicolon;
      sep.text = ";";
      sep.loc = SourceLoc::Unknown();
      compacted.push_back(std::move(sep));
    }
    compacted.push_back(std::move(tokens[i]));
    last_kept = i;
  }
  tokens.swap(compacted);
}

Result<uint32_t> AddSourceBufferWith1735(
    lang::SourceManager& sm, std::string virtual_path, std::string raw,
    const CompileOptions& options, std::vector<ProtectedEnvelopeMeta>* ip_envelopes,
    std::vector<std::pair<std::string, std::string>>* redacted_buffers) {
  if (raw.contains("`pragma protect")) {
    auto dec = DecryptSource1735(virtual_path, raw, options.ip_key_resolver);
    if (!dec.has_value()) {
      return std::unexpected(std::move(dec).error());
    }
    const bool has_envelopes = !dec->envelopes.empty();
    if (redacted_buffers != nullptr && has_envelopes && redacted_buffers->empty() &&
        !sm.Files().empty()) {
      redacted_buffers->reserve(sm.Files().size() + 1u);
      for (const auto& f : sm.Files()) {
        redacted_buffers->emplace_back(f.path, f.content);
      }
    }
    const uint32_t fid = sm.AddBuffer(virtual_path, std::move(dec->decrypted_source));
    if (ip_envelopes != nullptr) {
      for (ProtectedEnvelopeMeta& env : dec->envelopes) {
        env.file_id = fid;
        ip_envelopes->push_back(std::move(env));
      }
    }
    if (redacted_buffers != nullptr && (has_envelopes || !redacted_buffers->empty())) {
      redacted_buffers->emplace_back(std::move(virtual_path), std::move(dec->redacted_source));
    }
    return fid;
  }
  if (redacted_buffers != nullptr && !redacted_buffers->empty()) {
    redacted_buffers->emplace_back(virtual_path, raw);
  }
  return sm.AddBuffer(std::move(virtual_path), std::move(raw));
}

void PopulateResolvedDepFiles(CompileResult& res, const CompileOptions& options) {
  std::unordered_set<std::string> seen;
  std::vector<std::string> deps;
  auto add_path = [&](std::string_view raw) {
    if (raw.empty() || (raw.size() >= 2u && raw.front() == '<' && raw.back() == '>')) {
      return;
    }
    std::string canon = detail::CanonicalizeCachePath(raw);
    if (!canon.empty() && seen.insert(canon).second) {
      deps.push_back(std::move(canon));
    }
  };
  for (const std::string& pre : res.resolved_dep_files) {
    add_path(pre);
  }
  if (res.sources != nullptr) {
    for (const lang::SourceFile& sf : res.sources->Files()) {
      add_path(sf.path);
    }
  }
  if (!options.libmap_files.empty()) {
    if (auto closure = ResolveLibMapClosure(options.libmap_files); closure.has_value()) {
      for (const std::string& mf : closure->map_files) {
        add_path(mf);
      }
    }
  }
  std::ranges::sort(deps);
  res.resolved_dep_files = std::move(deps);
}

CompileResult RunCompilePipeline(
    std::shared_ptr<lang::SourceManager> sm, const std::vector<uint32_t>& fids,
    const CompileOptions& options, DiagnosticBag diags, bool preprocess_only = false,
    std::vector<ProtectedEnvelopeMeta>* ip_envelopes = nullptr,
    std::vector<std::pair<std::string, std::string>>* redacted_buffers = nullptr) {
  CompileResult res;
  res.sources = std::move(sm);
  res.diagnostics = std::move(diags);
  detail::InlineWaiverScannerState inline_scanner;
  detail::ConfigureDiagnosticBag(res.diagnostics, options, res.sources.get(), &inline_scanner);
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
  if (options.max_macro_depth > 0u) {
    pp_opts.max_macro_depth = options.max_macro_depth;
  }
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
                                       prepared, &inline_scanner)) {
    PopulateResolvedDepFiles(res, options);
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
  if (auto st = detail::PrepareConfigAndLibraries(res, fids, prepared, options, pp_opts,
                                                  parse_features, cfg_state, ip_envelopes,
                                                  redacted_buffers, &inline_scanner);
      !st.has_value() || res.diagnostics.HasErrors()) {
    if (!res.diagnostics.HasErrors() && !st.has_value()) {
      Diagnostic d = Diagnostic::FromError(st.error());
      res.sources->EnrichDiagnostic(d, st.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    PopulateResolvedDepFiles(res, options);
    return res;
  }
  if (std::ranges::any_of(prepared.directives.net_types,
                          [](const auto& entry) { return entry.second != lang::NetKind::kNone; })) {
    cu->default_nettype = "wire";
  }
  inline_scanner.Sync(*res.sources, res.diagnostics);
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

  // Release unused preprocessed tokens before elaboration begins to cut peak transient RAM.
  CompactTokensForLowerer(prepared.tokens, *cu);

  lang::ElaborateOptions elab_opts;
  elab_opts.top_module = options.top_module;
  elab_opts.top_modules = options.top_modules;
  elab_opts.config_name = options.config_name;
  elab_opts.param_overrides = options.param_overrides;
  elab_opts.allow_no_modules = options.allow_no_modules;
  elab_opts.vcs_compat = options.vcs_compat_ops;
  elab_opts.sources = res.sources.get();

  struct AstLifetimePin {
    std::shared_ptr<lang::CompilationUnit> cu;
    std::shared_ptr<lang::SourceManager> sources;
  };
  std::shared_ptr<lang::CompilationUnit> shared_cu;
  if (options.partition_cache != nullptr) {
    shared_cu = std::make_shared<lang::CompilationUnit>(std::move(*cu));
    cu = shared_cu.get();
    elab_opts.partition_cache = options.partition_cache;
    elab_opts.ast_owner = std::make_shared<AstLifetimePin>(AstLifetimePin{
        .cu = shared_cu,
        .sources = res.sources,
    });
  }

  std::optional<lang::ElaboratedDesign> elab_opt;
  {
    const DiagnosticBag pre_elab_diags = res.diagnostics;
    for (uint32_t pass = 0u; pass < 6u; ++pass) {
      DiagnosticBag pass_diags = pre_elab_diags;
      elab_opts.diagnostics = &pass_diags;
      auto elab = lang::Elaborate(*cu, elab_opts);
      if (!elab.has_value() || pass_diags.HasErrors()) {
        res.diagnostics = std::move(pass_diags);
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
        res.diagnostics = std::move(pass_diags);
        break;
      }
    }
  }
  auto& elab = elab_opt;

  if (!elab.has_value()) {
    return res;
  }
  // Release elaboration-only library parse trees and stashed generate-binds before lowering.
  cfg_state = {};
  stashed_gen_binds = {};
  res.sema_partition_cache_hits = elab->partition_cache_hits;
  res.sema_partition_cache_misses = elab->partition_cache_misses;

  detail::ValidateSfcuForeignTypedefs(res, *elab, prepared.directives);
  if (res.diagnostics.HasErrors()) {
    return res;
  }

  if (options.override_timescale.has_value()) {
    prepared.directives.forced_override_timescale = *options.override_timescale;
    prepared.directives.unit_timescale = *options.override_timescale;
    prepared.directives.finest_precision_exp = options.override_timescale->precision_exp;
    prepared.directives.has_any_timescale = true;
    for (auto& [ename, ets] : prepared.directives.element_timescales) {
      (void)ename;
      ets = *options.override_timescale;
    }
    elab->timescale = lang::Timescale{
        .unit_exp = options.override_timescale->unit_exp,
        .precision_exp = options.override_timescale->precision_exp,
    };
  } else if (options.timescale_override.has_value() && !prepared.directives.has_any_timescale) {
    elab->timescale = lang::Timescale{
        .unit_exp = options.timescale_override->unit_exp,
        .precision_exp = options.timescale_override->precision_exp,
    };
  }
  // ElaboratedDesign retains $unit classes and subprograms but omits variable declarations.
  // Borrow the parsed items for lowering while the compilation unit is still alive.
  std::unordered_set<std::string> protected_mods;
  if (ip_envelopes != nullptr) {
    for (const ProtectedEnvelopeMeta& env : *ip_envelopes) {
      for (const std::string& mn : env.module_names) {
        protected_mods.insert(mn);
      }
    }
  }
  const bool has_upf_pkg =
      std::ranges::any_of(cu->packages, [](const lang::PackageDecl& p) { return p.name == "UPF"; });
  std::optional<ir::SimDesign> lowered_design;
  {
    detail::Lowerer lowerer(
        *res.sources, *elab, &res.diagnostics, options.vcs_compat_ops,
        options.preserve_port_signals || has_upf_pkg, std::move(protected_mods),
        options.href_manifest ? &*options.href_manifest : nullptr,
        options.stub_port_preserve_modules.empty() ? nullptr
                                                   : &options.stub_port_preserve_modules,
        options.force_single_instance_templates);
    auto design = lowerer.Run(cu->unit_items, prepared.tokens, net_types, &prepared.directives);
    if (!design.has_value() || res.diagnostics.HasErrors()) {
      if (!res.diagnostics.HasErrors() && !design.has_value()) {
        Diagnostic d = Diagnostic::FromError(design.error());
        res.sources->EnrichDiagnostic(d, design.error().loc);
        res.diagnostics.Emit(std::move(d));
      }
      return res;
    }
    lowered_design = std::move(*design);
  }
  // Promptly free ElaboratedDesign, CompilationUnit AST, and remaining tokens now that
  // `SimDesign` is fully owned and self-contained.
  elab_opt.reset();
  elab_opts.ast_owner.reset();
  shared_cu.reset();
  prepared.tokens.clear();
  prepared.tokens.shrink_to_fit();
  prepared = {};
  inline_scanner = {};

  res.design = std::move(*lowered_design);
  PopulateResolvedDepFiles(res, options);
  return res;
}

CompileResult RunFilePipeline(const std::vector<std::filesystem::path>& files,
                              const CompileOptions& options, bool preprocess_only) {
  auto sm = std::make_shared<lang::SourceManager>();
  for (const auto& dir : options.include_dirs) {
    sm->AddIncludeDir(dir);
  }
  DiagnosticBag diags(detail::BuildEffectiveDiagFilter(options));
  if (options.max_errors.has_value()) {
    diags.SetMaxErrors(*options.max_errors);
  }
  std::vector<uint32_t> fids;
  fids.reserve(files.size());
  std::vector<ProtectedEnvelopeMeta> ip_envelopes;
  std::vector<std::pair<std::string, std::string>> redacted_buffers;
  for (const auto& path : files) {
    auto raw = ReadFileDirect(path);
    if (!raw.has_value()) {
      diags.EmitError(DiagnosticCode::kIoError, fmt::format("failed to open '{}'", path.string()),
                      DiagnosticSpan{.file_path = path.string()});
      continue;
    }
    auto fid = AddSourceBufferWith1735(*sm, path.string(), std::move(*raw), options, &ip_envelopes,
                                       &redacted_buffers);
    if (!fid.has_value()) {
      diags.EmitError(DiagnosticCode::kParseInvalidDecl, fid.error().message,
                      DiagnosticSpan{.file_path = path.string()});
      continue;
    }
    fids.push_back(*fid);
  }
  CompileResult res = RunCompilePipeline(std::move(sm), fids, options, std::move(diags),
                                         preprocess_only, &ip_envelopes, &redacted_buffers);
  FinalizeProtectedCompilation(res, ip_envelopes, redacted_buffers);
  return res;
}

}  // namespace

namespace detail {

Result<LibraryFileParseOutput> ParseSingleLibraryFile(
    CompileResult& result, const std::filesystem::path& file_path, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, const lang::FeatureFlags& parse_features,
    std::vector<ProtectedEnvelopeMeta>* ip_envelopes,
    std::vector<std::pair<std::string, std::string>>* redacted_buffers,
    InlineWaiverScannerState* inline_scanner) {
  auto raw = ReadFileDirect(file_path);
  if (!raw.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}'", file_path.string())));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t fid,
                        AddSourceBufferWith1735(*result.sources, file_path.string(),
                                                std::move(*raw), options, ip_envelopes,
                                                redacted_buffers));
  if (inline_scanner != nullptr) {
    inline_scanner->Sync(*result.sources, result.diagnostics);
  } else if (options.enable_inline_waivers) {
    InlineWaiverScannerState fallback;
    fallback.Sync(*result.sources, result.diagnostics);
  }
  lang::PreprocessOptions local_pp = pp_opts;
  local_pp.diagnostics = &result.diagnostics;
  PreparedCompilationUnits sub_prepared;
  if (!PrepareCompilationUnits(result, {fid}, options, local_pp, parse_features,
                               /*preprocess_only=*/false, sub_prepared, inline_scanner)) {
    return std::unexpected(result.diagnostics.FirstError());
  }
  NormalizeSequenceEvents(sub_prepared.cu);
  return LibraryFileParseOutput{
      .file_id = fid,
      .cu = std::move(sub_prepared.cu),
      .tokens = std::move(sub_prepared.tokens),
      .directives = std::move(sub_prepared.directives),
  };
}

CompileResult CompileVirtualFilesWithDiagnostics(
    const std::vector<std::pair<std::string, std::string>>& virtual_files,
    const CompileOptions& options) {
  auto sm = std::make_shared<lang::SourceManager>();
  for (const auto& dir : options.include_dirs) {
    sm->AddIncludeDir(dir);
  }
  DiagnosticBag diags(detail::BuildEffectiveDiagFilter(options));
  if (options.max_errors.has_value()) {
    diags.SetMaxErrors(*options.max_errors);
  }
  std::vector<uint32_t> fids;
  fids.reserve(virtual_files.size());
  std::vector<ProtectedEnvelopeMeta> ip_envelopes;
  std::vector<std::pair<std::string, std::string>> redacted_buffers;
  for (const auto& [vpath, content] : virtual_files) {
    auto fid =
        AddSourceBufferWith1735(*sm, vpath, content, options, &ip_envelopes, &redacted_buffers);
    if (!fid.has_value()) {
      diags.EmitError(DiagnosticCode::kParseInvalidDecl, fid.error().message,
                      DiagnosticSpan{.file_path = vpath});
      continue;
    }
    fids.push_back(*fid);
  }
  CompileResult res =
      RunCompilePipeline(std::move(sm), fids, options, std::move(diags),
                         /*preprocess_only=*/false, &ip_envelopes, &redacted_buffers);
  FinalizeProtectedCompilation(res, ip_envelopes, redacted_buffers);
  return res;
}

}  // namespace detail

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
  return detail::CompileVirtualFilesWithDiagnostics({{std::move(virtual_path), std::move(content)}},
                                                    options);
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
