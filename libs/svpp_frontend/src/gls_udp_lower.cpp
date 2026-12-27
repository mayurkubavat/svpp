/// @file gls_udp_lower.cpp
/// @brief IEEE 1800-2023 §29 User-Defined Primitive (UDP) table extraction,
///        instance lowering, and timing-condition token binding.

#include <fmt/format.h>

#include <cctype>
#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "lower_internal.hpp"
#include "svpp/frontend/gls_sdf.hpp"

namespace svpp::frontend::detail {

namespace {

[[nodiscard]] std::string StripComments(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '/') {
      while (i < text.size() && text[i] != '\n') {
        ++i;
      }
    } else if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '*') {
      i += 2u;
      while (i < text.size()) {
        if (i + 1u < text.size() && text[i] == '*' && text[i + 1u] == '/') {
          i += 2u;
          break;
        }
        ++i;
      }
    } else {
      out.push_back(text[i++]);
    }
  }
  return out;
}

[[nodiscard]] std::optional<uint32_t> LocToByteOffset(const lang::SourceManager& sm,
                                                      SourceLoc loc) noexcept {
  if (!loc.IsKnown()) {
    return std::nullopt;
  }
  const lang::SourceFile* sf = sm.GetFile(loc.file);
  if (sf == nullptr || loc.line == 0u || loc.line > sf->line_offsets.size()) {
    return std::nullopt;
  }
  const uint32_t line_start = sf->line_offsets[loc.line - 1u];
  const uint32_t col_off = loc.column > 0u ? (loc.column - 1u) : 0u;
  if (static_cast<size_t>(line_start) + col_off > sf->content.size()) {
    return std::nullopt;
  }
  return line_start + col_off;
}

[[nodiscard]] uint8_t ParseUdpLevelMask(char c) noexcept {
  switch (c) {
    case '0':
      return ir::UdpSymbol::kBit0;
    case '1':
      return ir::UdpSymbol::kBit1;
    case 'x':
    case 'X':
      return ir::UdpSymbol::kBitX;
    case 'b':
    case 'B':
      return ir::UdpSymbol::kBitB;
    case '?':
      return ir::UdpSymbol::kBitQ;
    default:
      return 0u;
  }
}

[[nodiscard]] std::optional<ir::UdpSymbol> ParseUdpNextState(std::string_view s) noexcept {
  ir::UdpSymbol sym;
  if (s == "0") {
    sym.level_mask = ir::UdpSymbol::kBit0;
    return sym;
  }
  if (s == "1") {
    sym.level_mask = ir::UdpSymbol::kBit1;
    return sym;
  }
  if (s == "x" || s == "X") {
    sym.level_mask = ir::UdpSymbol::kBitX;
    return sym;
  }
  if (s == "-") {
    sym.is_no_change = true;
    return sym;
  }
  return std::nullopt;
}

[[nodiscard]] std::vector<ir::UdpSymbol> ParseUdpSymbolList(std::string_view chunk) {
  std::vector<ir::UdpSymbol> out;
  for (size_t i = 0; i < chunk.size();) {
    const char c = chunk[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    if (c == '(') {
      size_t j = i + 1u;
      std::string inner;
      while (j < chunk.size() && chunk[j] != ')') {
        if (!std::isspace(static_cast<unsigned char>(chunk[j]))) {
          inner.push_back(chunk[j]);
        }
        ++j;
      }
      if (j < chunk.size()) {
        ++j;
      }
      if (inner.size() == 2u) {
        ir::UdpSymbol sym;
        sym.is_edge = true;
        sym.edge_from_mask = ParseUdpLevelMask(inner[0]);
        sym.edge_to_mask = ParseUdpLevelMask(inner[1]);
        out.push_back(sym);
      }
      i = j;
      continue;
    }
    ir::UdpSymbol sym;
    switch (c) {
      case '0':
      case '1':
      case 'x':
      case 'X':
      case 'b':
      case 'B':
      case '?':
        sym.level_mask = ParseUdpLevelMask(c);
        out.push_back(sym);
        break;
      case 'r':
      case 'R':
        sym.is_edge = true;
        sym.edge_from_mask = ir::UdpSymbol::kBit0;
        sym.edge_to_mask = ir::UdpSymbol::kBit1;
        out.push_back(sym);
        break;
      case 'f':
      case 'F':
        sym.is_edge = true;
        sym.edge_from_mask = ir::UdpSymbol::kBit1;
        sym.edge_to_mask = ir::UdpSymbol::kBit0;
        out.push_back(sym);
        break;
      case 'p':
      case 'P':
        sym.is_edge = true;
        sym.edge_from_mask = ir::UdpSymbol::kBit0 | ir::UdpSymbol::kBitX;
        sym.edge_to_mask = ir::UdpSymbol::kBit1 | ir::UdpSymbol::kBitX;
        out.push_back(sym);
        break;
      case 'n':
      case 'N':
        sym.is_edge = true;
        sym.edge_from_mask = ir::UdpSymbol::kBit1 | ir::UdpSymbol::kBitX;
        sym.edge_to_mask = ir::UdpSymbol::kBit0 | ir::UdpSymbol::kBitX;
        out.push_back(sym);
        break;
      case '*':
        sym.is_edge = true;
        sym.edge_from_mask = ir::UdpSymbol::kBitQ;
        sym.edge_to_mask = ir::UdpSymbol::kBitQ;
        out.push_back(sym);
        break;
      case '-':
        sym.is_no_change = true;
        out.push_back(sym);
        break;
      default:
        break;
    }
    ++i;
  }
  return out;
}

void ParseUdpTableText(std::string_view raw_table, ir::UdpDefIR& def) {
  const std::string clean = StripComments(raw_table);
  size_t pos = 0;
  while (pos < clean.size()) {
    const size_t semi = clean.find(';', pos);
    const std::string_view row_sv = (semi == std::string::npos)
                                        ? std::string_view(clean).substr(pos)
                                        : std::string_view(clean).substr(pos, semi - pos);
    pos = (semi == std::string::npos) ? clean.size() : (semi + 1u);

    const size_t c1 = row_sv.find(':');
    if (c1 == std::string_view::npos) {
      continue;
    }
    const size_t c2 = row_sv.find(':', c1 + 1u);
    ir::UdpTableRowIR row;
    row.inputs = ParseUdpSymbolList(row_sv.substr(0, c1));
    if (row.inputs.empty()) {
      continue;
    }
    const std::string_view ns_raw =
        (c2 != std::string_view::npos) ? row_sv.substr(c2 + 1u) : row_sv.substr(c1 + 1u);
    if (c2 != std::string_view::npos) {
      def.is_sequential = true;
      const auto cur = ParseUdpSymbolList(row_sv.substr(c1 + 1u, c2 - c1 - 1u));
      if (!cur.empty()) {
        row.current_state = cur[0];
      }
    }
    std::string ns_trim;
    for (char c : ns_raw) {
      if (!std::isspace(static_cast<unsigned char>(c))) {
        ns_trim.push_back(c);
      }
    }
    if (const auto ns = ParseUdpNextState(ns_trim); ns.has_value()) {
      row.next_state = *ns;
      def.rows.push_back(std::move(row));
    }
  }
}

}  // namespace

Status Lowerer::LowerUdpInstance(size_t parent_sidx, size_t child_sidx) {
  const ScopeContext& parent_ctx = scopes_[parent_sidx];
  const ScopeContext& child_ctx = scopes_[child_sidx];
  const lang::ElaboratedInstance& celab = *child_ctx.elab;
  if (celab.inst_ast == nullptr || celab.inst_ast->port_conns.empty()) {
    return OkStatus();
  }
  const auto& conns = celab.inst_ast->port_conns;
  const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, celab.gen_ctx.get(),
                               parent_sidx);

  // Port 0 is always the single 1-bit UDP output (IEEE 1800-2023 §29.3).
  SignalId out_sig = SignalId::Invalid();
  if (conns[0].expr != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&conns[0].expr->node); id != nullptr) {
      if (const auto ait = parent_ctx.inout_aliases.find(id->name);
          ait != parent_ctx.inout_aliases.end() && !ait->second.empty()) {
        out_sig = ait->second[0].phys_sig;
      } else if (const auto sig = LookupScopeSignal(parent_sidx, id->name); sig.has_value()) {
        out_sig = *sig;
      }
    }
  }
  if (!out_sig.IsValid()) {
    return OkStatus();
  }

  std::vector<SignalId> in_sigs;
  in_sigs.reserve(conns.size() - 1u);
  for (size_t i = 1u; i < conns.size(); ++i) {
    SignalId isig = SignalId::Invalid();
    if (conns[i].expr != nullptr) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&conns[i].expr->node); id != nullptr) {
        if (const auto ait = parent_ctx.inout_aliases.find(id->name);
            ait != parent_ctx.inout_aliases.end() && !ait->second.empty()) {
          isig = ait->second[0].phys_sig;
        } else if (const auto sig = LookupScopeSignal(parent_sidx, id->name); sig.has_value()) {
          isig = *sig;
        }
      }
      if (!isig.IsValid()) {
        auto lowered = LowerExpr(*conns[i].expr, parent_sidx, nullptr, nullptr, "");
        if (!lowered.has_value()) {
          return std::unexpected(std::move(lowered).error());
        }
        isig = SignalId(static_cast<uint32_t>(design_.signals.size()));
        const std::string tmp_name = fmt::format("__udp_in_{}_{}", child_sidx, i);
        design_.signals.push_back(ir::SimSignal{
            .id = isig,
            .scope = parent_ctx.scope_id,
            .name = tmp_name,
            .full_path = fmt::format("{}.{}", design_.scopes[parent_ctx.scope_id.Index()].full_path,
                                     tmp_name),
            .width = 1,
            .is_signed = false,
            .four_state = true,
            .net_kind = NetKind::kWire,
            .init_val = Logic4::AllX(1, false),
        });
        AddDirectContAssign(parent_ctx.scope_id, isig, std::move(*lowered), celab.inst_ast->loc);
      }
    }
    in_sigs.push_back(isig);
  }

  const ir::SimScope& psc = design_.scopes[parent_ctx.scope_id.Index()];
  const int32_t scope_unit =
      psc.has_timescale ? psc.timescale.unit_exp : design_.timescale.unit_exp;
  const double scale =
      std::pow(10.0, static_cast<double>(scope_unit - design_.timescale.precision_exp));
  ir::DelayTuple udp_delays = ExtractDelayTupleAfterLoc(celab.inst_ast->loc, parent_sidx,
                                                        /*stop_at_lparen_non_strength=*/true);

  design_.gls.udp_instances.push_back(ir::UdpInstanceIR{
      .udp_def_idx = UINT32_MAX,
      .parent_scope = parent_ctx.scope_id,
      .udp_scope = child_ctx.scope_id,
      .output_sig = out_sig,
      .input_sigs = std::move(in_sigs),
      .inst_path = celab.full_path,
      .delays = std::move(udp_delays),
      .unit_to_precision_scale = scale,
  });
  return OkStatus();
}

void ExtractUdpDefsFromTokens(const lang::SourceManager& sources,
                              std::span<const lang::Token> tokens, ir::SimDesign& design) {
  for (size_t i = 0; i < tokens.size();) {
    if (tokens[i].text == "primitive" && i + 1u < tokens.size() &&
        tokens[i + 1u].kind == lang::TokenKind::kIdent) {
      ir::UdpDefIR def;
      def.name = tokens[i + 1u].text;
      size_t j = i + 2u;
      if (j < tokens.size() && tokens[j].text == "(") {
        ++j;
        while (j < tokens.size() && tokens[j].text != ")") {
          if (tokens[j].kind == lang::TokenKind::kIdent && tokens[j].text != "output" &&
              tokens[j].text != "input" && tokens[j].text != "reg" && tokens[j].text != "logic" &&
              tokens[j].text != "wire") {
            def.port_names.push_back(tokens[j].text);
          }
          ++j;
        }
        if (j < tokens.size()) {
          ++j;
        }
      }
      size_t table_idx = tokens.size();
      size_t endtable_idx = tokens.size();
      while (j < tokens.size() && tokens[j].text != "endprimitive") {
        if (tokens[j].text == "reg") {
          def.is_sequential = true;
        } else if (tokens[j].text == "initial") {
          while (j < tokens.size() && tokens[j].text != ";") {
            if (tokens[j].text == "0" || tokens[j].text == "1'b0" || tokens[j].text == "'0") {
              def.initial_val = Bit4::kZero;
            } else if (tokens[j].text == "1" || tokens[j].text == "1'b1" ||
                       tokens[j].text == "'1") {
              def.initial_val = Bit4::kOne;
            } else if (tokens[j].text == "1'bx" || tokens[j].text == "'x") {
              def.initial_val = Bit4::kX;
            }
            ++j;
          }
        } else if (tokens[j].text == "table") {
          table_idx = j;
        } else if (tokens[j].text == "endtable") {
          endtable_idx = j;
        }
        ++j;
      }
      if (table_idx < endtable_idx && endtable_idx < tokens.size()) {
        std::string table_text;
        const SourceLoc sl = tokens[table_idx].loc;
        const SourceLoc el = tokens[endtable_idx].loc;
        const auto s_off = LocToByteOffset(sources, sl);
        const auto e_off = LocToByteOffset(sources, el);
        if (s_off.has_value() && e_off.has_value() && sl.file == el.file && *s_off + 5u <= *e_off) {
          const lang::SourceFile* sf = sources.GetFile(sl.file);
          if (sf != nullptr) {
            table_text = sf->content.substr(*s_off + 5u, *e_off - (*s_off + 5u));
          }
        }
        if (table_text.empty()) {
          for (size_t k = table_idx + 1u; k < endtable_idx; ++k) {
            table_text += tokens[k].text;
            table_text.push_back(' ');
          }
        }
        ParseUdpTableText(table_text, def);
      }
      const auto def_idx = static_cast<uint32_t>(design.gls.udp_defs.size());
      design.gls.udp_def_by_name[def.name] = def_idx;
      design.gls.udp_defs.push_back(std::move(def));
      i = (j < tokens.size()) ? (j + 1u) : j;
      continue;
    }
    ++i;
  }

  for (ir::UdpInstanceIR& inst : design.gls.udp_instances) {
    if (inst.udp_scope.IsValid() && inst.udp_scope.Index() < design.scopes.size()) {
      const std::string& mname = design.scopes[inst.udp_scope.Index()].module_name;
      if (const auto it = design.gls.udp_def_by_name.find(mname);
          it != design.gls.udp_def_by_name.end()) {
        inst.udp_def_idx = it->second;
      }
    }
  }
}

std::optional<ir::TimingConditionIR> BindConditionTokens(const std::vector<std::string>& toks,
                                                         const ScopeContext& ctx) {
  if (toks.empty()) {
    return std::nullopt;
  }
  ir::TimingConditionIR cond;
  // Strip outer parens and split by `&&` or `||`.
  std::vector<std::string> flat;
  for (const std::string& t : toks) {
    if (t != "(" && t != ")") {
      flat.push_back(t);
    }
  }
  if (flat.empty()) {
    return std::nullopt;
  }
  size_t i = 0;
  while (i < flat.size()) {
    if (flat[i] == "&&") {
      ++i;
      continue;
    }
    if (flat[i] == "||") {
      cond.is_or = true;
      ++i;
      continue;
    }
    ir::TimingCondTerm term;
    if (flat[i] == "!" || flat[i] == "~") {
      term.negate = true;
      ++i;
    }
    if (i >= flat.size()) {
      break;
    }
    const auto sid = ctx.FindDirectSignal(flat[i]);
    if (!sid.has_value()) {
      ++i;
      continue;
    }
    term.sig = *sid;
    ++i;
    if (i + 1u < flat.size() &&
        (flat[i] == "==" || flat[i] == "===" || flat[i] == "!=" || flat[i] == "!==")) {
      term.has_cmp = true;
      term.is_ne = (flat[i] == "!=" || flat[i] == "!==");
      ++i;
      const std::string& rhs = flat[i++];
      if (rhs == "0" || rhs == "1'b0" || rhs == "'0") {
        term.cmp_val = Bit4::kZero;
      } else if (rhs == "1" || rhs == "1'b1" || rhs == "'1") {
        term.cmp_val = Bit4::kOne;
      } else {
        term.cmp_val = Bit4::kX;
      }
    }
    cond.terms.push_back(term);
  }
  if (cond.terms.empty()) {
    return std::nullopt;
  }
  return cond;
}

std::string JoinCondTokens(const std::vector<std::string>& toks) {
  std::string out;
  for (size_t i = 0; i < toks.size(); ++i) {
    if (i > 0u) {
      out.push_back(' ');
    }
    out += toks[i];
  }
  return out;
}

}  // namespace svpp::frontend::detail
