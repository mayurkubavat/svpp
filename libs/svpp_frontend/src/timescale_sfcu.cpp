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
#include "unit_cas_bridge.hpp"

namespace svpp::frontend::detail {
namespace {

void NormalizeUnitScopeTokens(lang::PreprocessOutput& pp_out) {
  auto& toks = pp_out.tokens;
  for (size_t i = 0; i + 1u < toks.size(); ++i) {
    if (toks[i].Is(lang::TokenKind::kSystemIdent) && toks[i].text == "$unit" &&
        toks[i + 1u].text == "::") {
      toks[i].kind = lang::TokenKind::kIdent;
    }
  }
}

std::optional<int32_t> ParseCachedTimeUnitExp(std::string_view raw) noexcept {
  raw = svpp::base::TrimAscii(raw);
  size_t split = 0u;
  while (split < raw.size() && std::isdigit(static_cast<unsigned char>(raw[split])) != 0) {
    ++split;
  }
  const std::string_view mag = raw.substr(0u, split);
  const std::string_view unit = svpp::base::TrimAscii(raw.substr(split));
  int32_t mag_exp = 0;
  if (mag == "1") {
    mag_exp = 0;
  } else if (mag == "10") {
    mag_exp = 1;
  } else if (mag == "100") {
    mag_exp = 2;
  } else {
    return std::nullopt;
  }
  int32_t unit_exp = 0;
  if (unit == "s") {
    unit_exp = 0;
  } else if (unit == "ms") {
    unit_exp = -3;
  } else if (unit == "us") {
    unit_exp = -6;
  } else if (unit == "ns") {
    unit_exp = -9;
  } else if (unit == "ps") {
    unit_exp = -12;
  } else if (unit == "fs") {
    unit_exp = -15;
  } else {
    return std::nullopt;
  }
  return unit_exp + mag_exp;
}

bool ConsumeCachedTimeTokens(std::span<const lang::Token> tokens, size_t& idx, int32_t& exp_out) {
  if (idx >= tokens.size()) {
    return false;
  }
  if (tokens[idx].Is(lang::TokenKind::kTimeLiteral)) {
    const auto p = ParseCachedTimeUnitExp(tokens[idx].text);
    if (!p.has_value()) {
      return false;
    }
    exp_out = *p;
    ++idx;
    return true;
  }
  if (tokens[idx].Is(lang::TokenKind::kIntLiteral) && idx + 1u < tokens.size() &&
      tokens[idx + 1u].Is(lang::TokenKind::kIdent)) {
    const auto p = ParseCachedTimeUnitExp(tokens[idx].text + tokens[idx + 1u].text);
    if (!p.has_value()) {
      return false;
    }
    exp_out = *p;
    idx += 2u;
    return true;
  }
  return false;
}

std::string_view CachedElementCloseKw(std::span<const lang::Token> tokens, size_t index) {
  using K = lang::TokenKind;
  const auto prev = (index == 0u) ? K::kEof : tokens[index - 1u].kind;
  const auto next = (index + 1u == tokens.size()) ? K::kEof : tokens[index + 1u].kind;
  if (prev == K::kKwExtern || prev == K::kKwVirtual) {
    return {};
  }
  const auto& tok = tokens[index];
  switch (tok.kind) {
    case K::kKwModule:
      return "endmodule";
    case K::kKwPackage:
      return "endpackage";
    case K::kKwProgram:
      return "endprogram";
    case K::kKwInterface:
      return (next == K::kKwClass || prev == K::kLParen || prev == K::kComma) ? "" : "endinterface";
    case K::kIdent:
      if (tok.byte_length != tok.text.size() || (next != K::kIdent && next != K::kSystemIdent)) {
        return {};
      }
      if (tok.text == "macromodule") {
        return "endmodule";
      }
      if (tok.text == "checker") {
        return "endchecker";
      }
      break;
    default:
      break;
  }
  return {};
}

}  // namespace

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
      size_t p = 0u;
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
  auto norm_out = norm_pp.PreprocessFiles(fids);
  if (norm_out.has_value()) {
    sources = std::move(norm_sm);
  }
  return norm_out;
}

void CollectUnitTimescalesFromCachedOutput(CompileResult& result, const CompileOptions& options,
                                           const lang::PreprocessOutput& pp_out,
                                           UnitDirectiveInfo& out) {
  auto update_finest = [&](int32_t p_exp) {
    out.finest_precision_exp =
        out.finest_precision_exp.has_value() ? std::min(*out.finest_precision_exp, p_exp) : p_exp;
  };
  const bool has_time_decl = std::ranges::any_of(pp_out.tokens, [](const auto& tok) {
    return tok.Is(lang::TokenKind::kIdent) &&
           (tok.text == "timeunit" || tok.text == "timeprecision");
  });
  if (pp_out.timescales.empty() && !has_time_decl) {
    if (options.override_timescale.has_value()) {
      out.forced_override_timescale = *options.override_timescale;
      out.unit_timescale = *options.override_timescale;
      out.has_any_timescale = true;
      out.finest_precision_exp = options.override_timescale->precision_exp;
    } else if (options.timescale_override.has_value()) {
      out.unit_timescale = *options.timescale_override;
      out.has_any_timescale = true;
      update_finest(options.timescale_override->precision_exp);
    }
    return;
  }

  struct ElementFrame {
    std::string name;
    std::string_view end_kw;
    std::optional<int32_t> local_unit;
    std::optional<int32_t> local_prec;
    std::optional<ir::TimescaleInfo> entry_directive_ts;
    SourceLoc loc = SourceLoc::Unknown();
  };

  const ir::TimescaleInfo fallback_ts =
      options.timescale_override.value_or(ir::TimescaleInfo{.unit_exp = -9, .precision_exp = -9});
  std::optional<ir::TimescaleInfo> active_directive_ts;
  std::optional<int32_t> cu_unit;
  std::optional<int32_t> cu_prec;
  std::vector<ElementFrame> stack;
  size_t ts_cursor = 0u;

  auto emit_ts_error = [&](std::string msg, SourceLoc loc) {
    auto diag = Diagnostic::MakeError(DiagnosticCode::kPpTimescale, std::move(msg),
                                      result.sources->MakeSpan(loc, 8u));
    result.sources->EnrichDiagnostic(diag, loc);
    result.diagnostics.Emit(std::move(diag));
  };

  const std::span<const lang::Token> scan_tokens = pp_out.tokens;
  for (size_t i = 0u; i < scan_tokens.size(); ++i) {
    while (ts_cursor < pp_out.timescales.size() && pp_out.timescales[ts_cursor].first <= i) {
      const auto& ts_opt = pp_out.timescales[ts_cursor].second;
      if (ts_opt.has_value()) {
        active_directive_ts =
            ir::TimescaleInfo{.unit_exp = ts_opt->unit_exp, .precision_exp = ts_opt->precision_exp};
        out.has_any_timescale = true;
        update_finest(ts_opt->precision_exp);
      } else if (stack.empty()) {
        active_directive_ts.reset();
      }
      ++ts_cursor;
    }

    const auto& tok = scan_tokens[i];
    if (tok.Is(lang::TokenKind::kIdent) &&
        (tok.text == "timeunit" || tok.text == "timeprecision") &&
        tok.byte_length == tok.text.size()) {
      const bool is_unit = (tok.text == "timeunit");
      size_t j = i + 1u;
      int32_t first_exp = -9;
      if (!ConsumeCachedTimeTokens(scan_tokens, j, first_exp)) {
        emit_ts_error(fmt::format("invalid {} literal (IEEE 1800-2023 §3.14.2.2)", tok.text),
                      tok.loc);
        continue;
      }
      std::optional<int32_t> second_prec;
      if (is_unit && j < scan_tokens.size() && scan_tokens[j].Is(lang::TokenKind::kSlash)) {
        ++j;
        int32_t p_exp = -9;
        if (!ConsumeCachedTimeTokens(scan_tokens, j, p_exp)) {
          emit_ts_error("invalid timeprecision literal after '/' (IEEE 1800-2023 §3.14.2.2)",
                        tok.loc);
          continue;
        }
        second_prec = p_exp;
      }
      if (j < scan_tokens.size() && scan_tokens[j].Is(lang::TokenKind::kSemicolon)) {
        i = j;
      }
      if (stack.empty()) {
        if (is_unit) {
          if (cu_unit.has_value() && *cu_unit != first_exp) {
            emit_ts_error("conflicting compilation-unit timeunit declaration (IEEE §3.14.2.2)",
                          tok.loc);
          }
          cu_unit = first_exp;
          if (second_prec.has_value()) {
            if (cu_prec.has_value() && *cu_prec != *second_prec) {
              emit_ts_error(
                  "conflicting compilation-unit timeprecision declaration (IEEE §3.14.2.2)",
                  tok.loc);
            }
            cu_prec = second_prec;
          }
        } else {
          if (cu_prec.has_value() && *cu_prec != first_exp) {
            emit_ts_error("conflicting compilation-unit timeprecision declaration (IEEE §3.14.2.2)",
                          tok.loc);
          }
          cu_prec = first_exp;
        }
        if (cu_unit.has_value() && cu_prec.has_value() && *cu_prec > *cu_unit) {
          emit_ts_error(
              "timeprecision must not be coarser than timeunit (IEEE 1800-2023 §3.14.2.2)",
              tok.loc);
        }
      } else {
        auto& frame = stack.back();
        if (is_unit) {
          if (frame.local_unit.has_value() && *frame.local_unit != first_exp) {
            emit_ts_error(fmt::format("conflicting timeunit declaration in '{}' (IEEE §3.14.2.2)",
                                      frame.name),
                          tok.loc);
          }
          frame.local_unit = first_exp;
          if (second_prec.has_value()) {
            if (frame.local_prec.has_value() && *frame.local_prec != *second_prec) {
              emit_ts_error(
                  fmt::format("conflicting timeprecision declaration in '{}' (IEEE §3.14.2.2)",
                              frame.name),
                  tok.loc);
            }
            frame.local_prec = second_prec;
          }
        } else {
          if (frame.local_prec.has_value() && *frame.local_prec != first_exp) {
            emit_ts_error(
                fmt::format("conflicting timeprecision declaration in '{}' (IEEE §3.14.2.2)",
                            frame.name),
                tok.loc);
          }
          frame.local_prec = first_exp;
        }
      }
      continue;
    }

    if (!stack.empty() && tok.text == stack.back().end_kw && tok.byte_length == tok.text.size() &&
        tok.Is(lang::LookupKeyword(stack.back().end_kw))) {
      const ElementFrame finished = std::move(stack.back());
      stack.pop_back();
      int32_t u_exp = cu_unit.value_or(fallback_ts.unit_exp);
      int32_t p_exp = cu_prec.value_or(fallback_ts.precision_exp);
      if (finished.entry_directive_ts.has_value()) {
        u_exp = finished.entry_directive_ts->unit_exp;
        p_exp = finished.entry_directive_ts->precision_exp;
      }
      if (!stack.empty()) {
        const auto& parent = stack.back();
        if (parent.local_unit.has_value()) {
          u_exp = *parent.local_unit;
        }
        if (parent.local_prec.has_value()) {
          p_exp = *parent.local_prec;
        }
      }
      if (finished.local_unit.has_value()) {
        u_exp = *finished.local_unit;
      }
      if (finished.local_prec.has_value()) {
        p_exp = *finished.local_prec;
      }
      if (p_exp > u_exp) {
        emit_ts_error(fmt::format("timeprecision in '{}' must not be coarser than timeunit "
                                  "(IEEE 1800-2023 §3.14.2.2)",
                                  finished.name),
                      finished.loc);
      } else if (!finished.name.empty()) {
        out.element_timescales.insert_or_assign(
            finished.name, ir::TimescaleInfo{.unit_exp = u_exp, .precision_exp = p_exp});
        out.has_any_timescale = true;
        update_finest(p_exp);
      }
      continue;
    }

    const std::string_view close_kw = CachedElementCloseKw(scan_tokens, i);
    if (!close_kw.empty()) {
      size_t j = i + 1u;
      if (j < scan_tokens.size() && (scan_tokens[j].Is(lang::TokenKind::kKwStatic) ||
                                     scan_tokens[j].Is(lang::TokenKind::kKwAutomatic))) {
        ++j;
      }
      std::string ename;
      if (j < scan_tokens.size()) {
        ename = scan_tokens[j].text;
      }
      stack.push_back(ElementFrame{
          .name = std::move(ename),
          .end_kw = close_kw,
          .local_unit = std::nullopt,
          .local_prec = std::nullopt,
          .entry_directive_ts = active_directive_ts,
          .loc = tok.loc,
      });
    }
  }

  if (options.override_timescale.has_value()) {
    out.forced_override_timescale = *options.override_timescale;
    out.unit_timescale = *options.override_timescale;
    out.finest_precision_exp = options.override_timescale->precision_exp;
    out.has_any_timescale = true;
    for (auto& [ename, ets] : out.element_timescales) {
      (void)ename;
      ets = *options.override_timescale;
    }
  } else if (cu_unit.has_value() || cu_prec.has_value()) {
    const int32_t u = cu_unit.value_or(fallback_ts.unit_exp);
    const int32_t p = cu_prec.value_or(std::min(u, fallback_ts.precision_exp));
    out.unit_timescale = ir::TimescaleInfo{.unit_exp = u, .precision_exp = p};
    out.has_any_timescale = true;
    update_finest(p);
  } else if (active_directive_ts.has_value()) {
    out.unit_timescale = *active_directive_ts;
  } else if (options.timescale_override.has_value()) {
    out.unit_timescale = *options.timescale_override;
    out.has_any_timescale = true;
    update_finest(options.timescale_override->precision_exp);
  }
}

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
    auto cas_res = TryLoadOrPreprocessUnitWithCas(result, fids, options, pp_opts, inline_scanner);
    if (!cas_res.has_value()) {
      emit_err(cas_res.error());
      return false;
    }
    auto& pp_out = cas_res->pp_out;
    if (!cas_res->line_overrides_applied) {
      ApplyLineDirectiveOverrides(*result.sources, pp_out);
    }
    if (!cas_res->cas_hit || !cas_res->has_included_files) {
      CheckResetallPlacement(result, fids, options, pp_opts, pp_out, out.directives.net_types);
    }
    if (cas_res->cas_hit && cas_res->has_included_files) {
      CollectUnitTimescalesFromCachedOutput(result, options, pp_out, out.directives);
    } else {
      CollectUnitTimescales(result, fids, options, pp_opts, pp_out, out.directives);
    }
    if (!result.diagnostics.HasErrors() && cas_res->pending_commit.has_value()) {
      CommitPendingUnitCas(*cas_res->pending_commit);
    }
    if (result.diagnostics.HasErrors() || preprocess_only) {
      return false;
    }
    NormalizeCovergroupTransitionTokens(pp_out);
    if (parse_features.edition >= lang::LrmEdition::kSv2009) {
      NormalizeSvaConstructTokens(pp_out);
    }
    NormalizeMatchesCaseGuardTokens(pp_out);
    NormalizeUnitScopeTokens(pp_out);
    auto cu = lang::ParseTokens(pp_out, parse_features, result.sources.get(), &result.diagnostics);
    if (!cu.has_value() || result.diagnostics.HasErrors()) {
      if (!cu.has_value()) {
        emit_err(cu.error());
      }
      return false;
    }
    if (auto resolved = ResolveClassConstants(*cu, pp_out.tokens); !resolved.has_value()) {
      emit_err(resolved.error());
      return false;
    }
    out.cu = std::move(*cu);
    out.tokens = std::move(pp_out.tokens);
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
    auto cas_res =
        TryLoadOrPreprocessUnitWithCas(result, single_fid, options, pp_opts, inline_scanner);
    if (!cas_res.has_value()) {
      emit_err(cas_res.error());
      return false;
    }
    auto& pp_out = cas_res->pp_out;
    if (!cas_res->line_overrides_applied) {
      ApplyLineDirectiveOverrides(*result.sources, pp_out);
    }
    if (!cas_res->cas_hit || !cas_res->has_included_files) {
      CheckResetallPlacement(result, single_fid, options, pp_opts, pp_out,
                             out.directives.net_types);
    }
    UnitDirectiveInfo file_dir;
    if (cas_res->cas_hit && cas_res->has_included_files) {
      CollectUnitTimescalesFromCachedOutput(result, options, pp_out, file_dir);
    } else {
      CollectUnitTimescales(result, single_fid, options, pp_opts, pp_out, file_dir);
    }
    if (!result.diagnostics.HasErrors() && cas_res->pending_commit.has_value()) {
      CommitPendingUnitCas(*cas_res->pending_commit);
    }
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
    NormalizeCovergroupTransitionTokens(pp_out);
    if (parse_features.edition >= lang::LrmEdition::kSv2009) {
      NormalizeSvaConstructTokens(pp_out);
    }
    NormalizeMatchesCaseGuardTokens(pp_out);
    NormalizeUnitScopeTokens(pp_out);
    auto cu = lang::ParseTokens(pp_out, parse_features, result.sources.get(), &result.diagnostics);
    if (!cu.has_value() || result.diagnostics.HasErrors()) {
      if (!cu.has_value()) {
        emit_err(cu.error());
      }
      return false;
    }
    if (auto resolved = ResolveClassConstants(*cu, pp_out.tokens); !resolved.has_value()) {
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
    for (const auto& t : pp_out.tokens) {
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
