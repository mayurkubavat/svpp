/**
 * @file gls_sdf_timing.cpp
 * @brief Pass 4d lowering of parsed `specify` blocks and UDP definitions into `ir::SimDesign`.
 */
#include <fmt/format.h>

#include <algorithm>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "gls_specify_internal.hpp"
#include "lower_internal.hpp"
#include "svpp/frontend/gls_sdf.hpp"

namespace svpp::frontend::detail {

std::optional<ir::TimingConditionIR> BindConditionTokens(const std::vector<std::string>& toks,
                                                         const ScopeContext& ctx);
std::string JoinCondTokens(const std::vector<std::string>& toks);

void ExtractUdpDefsFromTokens(const lang::SourceManager& sources,
                              std::span<const lang::Token> tokens, ir::SimDesign& design);

void Lowerer::LowerGlsSpecifyAndUdps(std::span<const lang::Token> tokens) {
  if (tokens.empty()) {
    return;
  }

  // 1. Scan preprocessed tokens for `primitive ... endprimitive` UDP defs and `specify` blocks.
  std::unordered_map<std::string, ParsedModuleSpecify> mod_specifies;
  std::vector<std::string> mod_stack;

  for (size_t i = 0; i < tokens.size();) {
    const std::string& txt = tokens[i].text;
    if ((txt == "module" || txt == "macromodule") && i + 1u < tokens.size()) {
      size_t name_i = i + 1u;
      if (tokens[name_i].text == "static" || tokens[name_i].text == "automatic") {
        ++name_i;
      }
      if (name_i < tokens.size() && tokens[name_i].kind == lang::TokenKind::kIdent) {
        mod_stack.push_back(tokens[name_i].text);
      }
      i = name_i + 1u;
      continue;
    }
    if (txt == "endmodule") {
      if (!mod_stack.empty()) {
        mod_stack.pop_back();
      }
      ++i;
      continue;
    }
    if (txt == "specify" && !mod_stack.empty()) {
      const size_t spec_start = i + 1u;
      size_t j = spec_start;
      while (j < tokens.size() && tokens[j].text != "endspecify") {
        ++j;
      }
      ParseSpecifyTokenBlock(tokens, spec_start, j, mod_specifies[mod_stack.back()]);
      i = (j < tokens.size()) ? (j + 1u) : j;
      continue;
    }
    ++i;
  }

  ExtractUdpDefsFromTokens(sources_, tokens, design_);

  // 3. Instantiate parsed `specify` paths and timing checks for every matching elaborated scope.
  for (const ScopeContext& ctx : scopes_) {
    const ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
    const auto mit = mod_specifies.find(sc.module_name);
    if (mit == mod_specifies.end()) {
      continue;
    }
    const ParsedModuleSpecify& ps = mit->second;
    const int32_t scope_unit =
        sc.has_timescale ? sc.timescale.unit_exp : design_.timescale.unit_exp;
    const int32_t exp_diff = scope_unit - design_.timescale.precision_exp;
    const double scale = std::pow(10.0, static_cast<double>(exp_diff));

    auto lookup_sig = [&](const std::string& name) -> SignalId {
      if (name.empty()) {
        return SignalId::Invalid();
      }
      if (const auto ait = ctx.inout_aliases.find(name);
          ait != ctx.inout_aliases.end() && !ait->second.empty()) {
        return ait->second[0].phys_sig;
      }
      if (const auto it = ctx.signals.find(name); it != ctx.signals.end()) {
        return it->second;
      }
      return SignalId::Invalid();
    };

    for (const ParsedSpecifyPath& pp : ps.paths) {
      const auto cond_ir = BindConditionTokens(pp.cond_tokens, ctx);
      const std::string cond_str = JoinCondTokens(pp.cond_tokens);
      const size_t n_src = pp.src_ports.size();
      const size_t n_dst = pp.dst_ports.size();

      auto emit_path = [&](const std::string& sp_name, const std::string& dp_name) {
        ir::SpecifyPathIR sp;
        sp.scope = ctx.scope_id;
        sp.scope_path = sc.full_path;
        sp.module_name = sc.module_name;
        sp.src_port = sp_name;
        sp.dst_port = dp_name;
        sp.src_sig = lookup_sig(sp_name);
        sp.dst_sig = lookup_sig(dp_name);
        sp.src_edge = pp.src_edge;
        sp.is_full_connection = pp.is_full;
        sp.is_edge_sensitive = pp.is_edge_sensitive;
        sp.is_ifnone = pp.is_ifnone;
        sp.cond = cond_ir;
        sp.cond_text = cond_str;
        sp.delays = pp.delays;
        sp.unit_to_precision_scale = scale;

        const std::string pair_key = fmt::format("{}${}", sp_name, dp_name);
        if (const auto pit = ps.pair_pathpulse.find(pair_key); pit != ps.pair_pathpulse.end()) {
          sp.has_pathpulse = true;
          sp.pulse_reject = pit->second.first;
          sp.pulse_error = pit->second.second;
        } else if (ps.default_pathpulse.has_value()) {
          sp.has_pathpulse = true;
          sp.pulse_reject = ps.default_pathpulse->first;
          sp.pulse_error = ps.default_pathpulse->second;
        }
        if (const auto stit = ps.pulse_styles.find(dp_name); stit != ps.pulse_styles.end()) {
          sp.pulse_style = stit->second;
        }
        if (sp.dst_sig.IsValid()) {
          design_.gls.specify_paths.push_back(std::move(sp));
        }
      };

      if (pp.is_full || n_src != n_dst) {
        for (const std::string& sp_name : pp.src_ports) {
          for (const std::string& dp_name : pp.dst_ports) {
            emit_path(sp_name, dp_name);
          }
        }
      } else {
        for (size_t k = 0; k < n_src; ++k) {
          emit_path(pp.src_ports[k], pp.dst_ports[k]);
        }
      }
    }

    for (const ParsedTimingCheck& ptc : ps.timing_checks) {
      ir::TimingCheckIR tc;
      tc.scope = ctx.scope_id;
      tc.scope_path = sc.full_path;
      tc.module_name = sc.module_name;
      tc.kind = ptc.kind;
      tc.ref_port = ptc.ref_ev.port;
      tc.data_port = ptc.data_ev.port;
      tc.ref_sig = lookup_sig(ptc.ref_ev.port);
      tc.data_sig = lookup_sig(ptc.data_ev.port);
      tc.ref_edge = ptc.ref_ev.edge;
      tc.data_edge = ptc.data_ev.edge;
      tc.ref_cond = BindConditionTokens(ptc.ref_ev.cond_tokens, ctx);
      tc.data_cond = BindConditionTokens(ptc.data_ev.cond_tokens, ctx);
      tc.timestamp_cond = BindConditionTokens(ptc.timestamp_cond_tokens, ctx);
      tc.timecheck_cond = BindConditionTokens(ptc.timecheck_cond_tokens, ctx);
      tc.limit1 = ptc.limit1;
      tc.limit2 = ptc.limit2;
      tc.unit_to_precision_scale = scale;
      tc.notifier_name = ptc.notifier;
      tc.notifier_sig = lookup_sig(ptc.notifier);
      tc.delayed_ref_name = ptc.delayed_ref;
      tc.delayed_data_name = ptc.delayed_data;
      tc.delayed_ref_sig = lookup_sig(ptc.delayed_ref);
      tc.delayed_data_sig = lookup_sig(ptc.delayed_data);
      tc.event_based_flag = ptc.event_based_flag;
      tc.remain_active_flag = ptc.remain_active_flag;
      if (tc.ref_sig.IsValid()) {
        design_.gls.timing_checks.push_back(std::move(tc));
      }
    }
  }
}

}  // namespace svpp::frontend::detail
