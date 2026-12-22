/**
 * @file timescale_unit.cpp
 * @brief IEEE 1800-2023 §3.14.2 timescale/timeunit/timeprecision collection and §22.12 `line
 * overrides.
 */
/// @file timescale_unit.cpp
/// @brief IEEE 1800-2023 §3.14 timescale directive scanning, `-mfcu`/`-sfcu`
///        compilation-unit preparation, and SFCU typedef isolation validation.

#include "timescale_unit.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <span>
#include <string_view>

#include "directive_check.hpp"
#include "lower_internal.hpp"
#include "sv/base/vfs.hpp"
#include "sv/syntax/lexer.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::frontend::detail {
namespace {

using svpp::base::TrimAscii;

constexpr std::string_view kTimescaleDir = "`timescale";
constexpr std::string_view kResetallDir = "`resetall";

std::optional<int32_t> ParseTimeUnitExponent(std::string_view raw) noexcept {
  raw = TrimAscii(raw);
  size_t split = 0;
  while (split < raw.size() && std::isdigit(static_cast<unsigned char>(raw[split])) != 0) {
    ++split;
  }
  const std::string_view mag = raw.substr(0, split);
  const std::string_view unit = TrimAscii(raw.substr(split));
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

std::string_view DesignElementCloseKw(std::span<const lang::Token> tokens, size_t index) {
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

bool ConsumeTimeUnitTokens(std::span<const lang::Token> tokens, size_t& idx, int32_t& exp_out) {
  if (idx >= tokens.size()) {
    return false;
  }
  if (tokens[idx].Is(lang::TokenKind::kTimeLiteral)) {
    const auto parsed = ParseTimeUnitExponent(tokens[idx].text);
    if (!parsed.has_value()) {
      return false;
    }
    exp_out = *parsed;
    ++idx;
    return true;
  }
  if (tokens[idx].Is(lang::TokenKind::kIntLiteral) && idx + 1u < tokens.size() &&
      tokens[idx + 1u].Is(lang::TokenKind::kIdent)) {
    const std::string combined = tokens[idx].text + tokens[idx + 1u].text;
    const auto parsed = ParseTimeUnitExponent(combined);
    if (!parsed.has_value()) {
      return false;
    }
    exp_out = *parsed;
    idx += 2u;
    return true;
  }
  return false;
}

struct LineOverrideEntry {
  uint32_t directive_phys_line = 0;
  uint32_t logical_line = 1;
  std::string logical_file;
};

std::vector<LineOverrideEntry> ExtractLineOverrides(std::string_view content) {
  std::vector<LineOverrideEntry> out;
  size_t pos = 0;
  uint32_t line = 1;
  bool in_block_comment = false;
  while (pos < content.size()) {
    const size_t line_start = pos;
    size_t line_end = content.find('\n', pos);
    if (line_end == std::string_view::npos) {
      line_end = content.size();
    }
    const std::string_view raw_line = content.substr(line_start, line_end - line_start);
    pos = (line_end < content.size()) ? (line_end + 1u) : content.size();

    // Track multi-line block comments minimally so commented `line is ignored.
    size_t scan = 0;
    while (scan < raw_line.size()) {
      if (in_block_comment) {
        if (scan + 1u < raw_line.size() && raw_line[scan] == '*' && raw_line[scan + 1u] == '/') {
          in_block_comment = false;
          scan += 2u;
        } else {
          ++scan;
        }
        continue;
      }
      if (raw_line[scan] == ' ' || raw_line[scan] == '\t' || raw_line[scan] == '\r') {
        ++scan;
        continue;
      }
      if (scan + 1u < raw_line.size() && raw_line[scan] == '/' && raw_line[scan + 1u] == '*') {
        in_block_comment = true;
        scan += 2u;
        continue;
      }
      if (scan + 1u < raw_line.size() && raw_line[scan] == '/' && raw_line[scan + 1u] == '/') {
        break;
      }
      if (raw_line.substr(scan).starts_with("`line") &&
          (scan + 5u >= raw_line.size() ||
           std::isspace(static_cast<unsigned char>(raw_line[scan + 5u])) != 0)) {
        std::string_view rest = TrimAscii(raw_line.substr(scan + 5u));
        size_t n_end = 0;
        while (n_end < rest.size() && std::isdigit(static_cast<unsigned char>(rest[n_end])) != 0) {
          ++n_end;
        }
        const std::string_view num_sv = rest.substr(0, n_end);
        uint32_t num = 0;
        const auto [ptr, ec] =
            std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), num, 10);
        if (ec == std::errc{} && ptr == num_sv.data() + num_sv.size() && num > 0u) {
          rest = TrimAscii(rest.substr(n_end));
          if (!rest.empty() && rest.front() == '"') {
            rest.remove_prefix(1u);
            const size_t q_end = rest.find('"');
            if (q_end != std::string_view::npos) {
              out.push_back(LineOverrideEntry{
                  .directive_phys_line = line,
                  .logical_line = num,
                  .logical_file = std::string(rest.substr(0, q_end)),
              });
            }
          }
        }
      }
      break;
    }
    ++line;
  }
  return out;
}

}  // namespace

void ApplyLineDirectiveOverrides(const lang::SourceManager& sources,
                                 lang::PreprocessOutput& pp_out) {
  const auto& files = sources.Files();
  std::unordered_map<uint32_t, std::vector<LineOverrideEntry>> overrides_by_file;
  for (const auto& f : files) {
    if (f.content.contains("`line")) {
      auto entries = ExtractLineOverrides(f.content);
      if (!entries.empty()) {
        overrides_by_file.emplace(f.id, std::move(entries));
      }
    }
  }
  if (overrides_by_file.empty()) {
    return;
  }

  for (lang::Token& tok : pp_out.tokens) {
    const uint32_t eff_fid = (tok.loc.expansion_file != 0u) ? tok.loc.expansion_file : tok.loc.file;
    const uint32_t eff_line =
        (tok.loc.expansion_line != 0u) ? tok.loc.expansion_line : tok.loc.line;
    if (eff_fid == 0u || eff_line == 0u) {
      continue;
    }
    const auto oit = overrides_by_file.find(eff_fid);
    if (oit == overrides_by_file.end()) {
      continue;
    }
    const LineOverrideEntry* active = nullptr;
    for (const auto& entry : oit->second) {
      if (entry.directive_phys_line < eff_line) {
        active = &entry;
      } else {
        break;
      }
    }
    if (active == nullptr) {
      continue;
    }
    const auto line_text = sources.LineText(tok.loc.file, tok.loc.line);
    if (tok.Is(lang::TokenKind::kStringLiteral)) {
      const lang::SourceFile* eff_sf = sources.GetFile(eff_fid);
      if (eff_sf != nullptr && tok.text == eff_sf->path && line_text.contains("`__FILE__")) {
        tok.text = active->logical_file;
      }
    } else if (tok.Is(lang::TokenKind::kIntLiteral)) {
      if (tok.text == std::to_string(eff_line) && line_text.contains("`__LINE__")) {
        const uint32_t remapped =
            active->logical_line + (eff_line - active->directive_phys_line - 1u);
        tok.text = std::to_string(remapped);
      }
    }
  }
}

void CollectUnitTimescales(CompileResult& result, const std::vector<uint32_t>& inputs,
                           const CompileOptions& options, const lang::PreprocessOptions& policy,
                           const lang::PreprocessOutput& original, UnitDirectiveInfo& out) {
  const auto& sources = *result.sources;
  const auto& files = sources.Files();
  const bool has_directive = std::ranges::any_of(files, [](const auto& f) {
    return f.content.contains(kTimescaleDir) || f.content.contains(kResetallDir);
  });
  const bool has_time_decl = std::ranges::any_of(original.tokens, [](const auto& tok) {
    return tok.Is(lang::TokenKind::kIdent) &&
           (tok.text == "timeunit" || tok.text == "timeprecision");
  });
  auto update_finest = [&](int32_t p_exp) {
    out.finest_precision_exp =
        out.finest_precision_exp.has_value() ? std::min(*out.finest_precision_exp, p_exp) : p_exp;
  };
  if (!has_directive && !has_time_decl) {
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

  std::span<const lang::Token> scan_tokens = original.tokens;
  std::optional<lang::PreprocessOutput> replayed;
  std::string ts_marker;
  std::string rst_marker;

  if (has_directive) {
    uint32_t id = 0;
    do {
      ts_marker = fmt::format("$t{:08x}", id);
      rst_marker = fmt::format("$r{:07x}", id++);
    } while (std::ranges::any_of(files,
                                 [&](const auto& file) {
                                   return file.content.contains(ts_marker) ||
                                          file.content.contains(rst_marker);
                                 }) ||
             std::ranges::any_of(original.tokens, [&](const auto& tok) {
               return tok.text == ts_marker || tok.text == rst_marker;
             }));

    lang::SourceManager replay_sm;
    for (const auto& dir : options.include_dirs) {
      replay_sm.AddIncludeDir(dir);
    }
    sv::VfsOverlay overlay;
    for (const auto& file : files) {
      std::string text = file.content;
      if (text.contains(kTimescaleDir) || text.contains(kResetallDir)) {
        DiagnosticBag ignored;
        auto raw = lang::LexBuffer(sources, file.id, 0, 0, &ignored);
        if (raw) {
          for (const auto& tok : *raw) {
            if (tok.Is(lang::TokenKind::kDirective) && tok.text == kTimescaleDir) {
              text.replace(tok.byte_offset, kTimescaleDir.size(), ts_marker);
            } else if (tok.Is(lang::TokenKind::kDirective) && tok.text == kResetallDir) {
              text.replace(tok.byte_offset, kResetallDir.size(), rst_marker);
            }
          }
        }
      }
      overlay.SetFile(file.path, text);
      (void)replay_sm.AddBuffer(file.path, std::move(text));
    }
    auto settings = policy;
    settings.diagnostics = nullptr;
    settings.vfs = overlay.Freeze(0);
    lang::Preprocessor pp(replay_sm, std::move(settings));
    auto exp = pp.PreprocessFiles(inputs);
    if (exp.has_value()) {
      replayed = std::move(*exp);
      scan_tokens = replayed->tokens;
    }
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

  auto emit_ts_error = [&](std::string msg, SourceLoc loc) {
    auto diag = Diagnostic::MakeError(DiagnosticCode::kPpTimescale, std::move(msg),
                                      sources.MakeSpan(loc, 8));
    sources.EnrichDiagnostic(diag, loc);
    result.diagnostics.Emit(std::move(diag));
  };

  for (size_t i = 0; i < scan_tokens.size(); ++i) {
    const auto& tok = scan_tokens[i];
    if (!ts_marker.empty() && tok.Is(lang::TokenKind::kSystemIdent) && tok.text == ts_marker) {
      size_t j = i + 1u;
      int32_t u_exp = -9;
      int32_t p_exp = -9;
      if (ConsumeTimeUnitTokens(scan_tokens, j, u_exp) && j < scan_tokens.size() &&
          scan_tokens[j].Is(lang::TokenKind::kSlash)) {
        ++j;
        if (ConsumeTimeUnitTokens(scan_tokens, j, p_exp)) {
          active_directive_ts = ir::TimescaleInfo{.unit_exp = u_exp, .precision_exp = p_exp};
          out.has_any_timescale = true;
          update_finest(p_exp);
          i = j - 1u;
        }
      }
      continue;
    }
    if (!rst_marker.empty() && tok.Is(lang::TokenKind::kSystemIdent) && tok.text == rst_marker) {
      if (stack.empty()) {
        active_directive_ts.reset();
      }
      continue;
    }

    if (tok.Is(lang::TokenKind::kIdent) &&
        (tok.text == "timeunit" || tok.text == "timeprecision") &&
        tok.byte_length == tok.text.size()) {
      const bool is_unit = (tok.text == "timeunit");
      size_t j = i + 1u;
      int32_t first_exp = -9;
      if (!ConsumeTimeUnitTokens(scan_tokens, j, first_exp)) {
        emit_ts_error(fmt::format("invalid {} literal (IEEE 1800-2023 §3.14.2.2)", tok.text),
                      tok.loc);
        continue;
      }
      std::optional<int32_t> second_prec;
      if (is_unit && j < scan_tokens.size() && scan_tokens[j].Is(lang::TokenKind::kSlash)) {
        ++j;
        int32_t p_exp = -9;
        if (!ConsumeTimeUnitTokens(scan_tokens, j, p_exp)) {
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
      int32_t u_exp = fallback_ts.unit_exp;
      int32_t p_exp = fallback_ts.precision_exp;

      if (cu_unit.has_value()) {
        u_exp = *cu_unit;
      }
      if (cu_prec.has_value()) {
        p_exp = *cu_prec;
      }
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
        const ir::TimescaleInfo ts{.unit_exp = u_exp, .precision_exp = p_exp};
        out.element_timescales.insert_or_assign(finished.name, ts);
        out.has_any_timescale = true;
        update_finest(p_exp);
      }
      continue;
    }

    const std::string_view close_kw = DesignElementCloseKw(scan_tokens, i);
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

}  // namespace svpp::frontend::detail
