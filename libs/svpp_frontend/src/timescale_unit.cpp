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

namespace svpp::frontend::detail {
namespace {

constexpr std::string_view kTimescaleDir = "`timescale";
constexpr std::string_view kResetallDir = "`resetall";

std::string_view TrimSv(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

std::optional<int32_t> ParseTimeUnitExponent(std::string_view raw) noexcept {
  raw = TrimSv(raw);
  size_t split = 0;
  while (split < raw.size() && std::isdigit(static_cast<unsigned char>(raw[split])) != 0) {
    ++split;
  }
  const std::string_view mag = raw.substr(0, split);
  const std::string_view unit = TrimSv(raw.substr(split));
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
        std::string_view rest = TrimSv(raw_line.substr(scan + 5u));
        size_t n_end = 0;
        while (n_end < rest.size() && std::isdigit(static_cast<unsigned char>(rest[n_end])) != 0) {
          ++n_end;
        }
        const std::string_view num_sv = rest.substr(0, n_end);
        uint32_t num = 0;
        const auto [ptr, ec] =
            std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), num, 10);
        if (ec == std::errc{} && ptr == num_sv.data() + num_sv.size() && num > 0u) {
          rest = TrimSv(rest.substr(n_end));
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
    if (options.timescale_override.has_value()) {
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

  if (cu_unit.has_value() || cu_prec.has_value()) {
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
