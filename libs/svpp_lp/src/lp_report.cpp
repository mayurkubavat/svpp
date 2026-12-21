// =============================================================================
// libs/svpp_lp/src/lp_report.cpp — Static UPF Sign-Off Lint & Telemetry Reports
// =============================================================================
//
// Implements elaboration-time static UPF sign-off lint (`LINT_ISO_MISSING`,
// `LINT_ISO_SELF_SUPPLY`, `LINT_RET_SUPPLY_OFF`, `LINT_INRUSH_UNSTAGGERED`),
// structured `PowerSummaryReport` assembly, JSON (`svpp.power/1`) / plain-text
// report formatting, and standalone `sv::ir_power` static export/lint helpers.
// =============================================================================

/// @file lp_report.cpp
/// @brief Static UPF sign-off lint, telemetry summary construction, and JSON/text
///        formatters for `svpp_lp`.

#include <fmt/format.h>

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "lp_internal.hpp"
#include "sv/ir_power/upf.hpp"

namespace svpp::lp {

namespace detail {

void SvppLpEngine::RunStaticLint() {
  lint_findings_.clear();

  auto can_supply_turn_off = [&](const std::string& net) -> bool {
    if (net.empty()) {
      return false;
    }
    for (const auto& [_, sw_def] : intent_.power_switches) {
      if (sw_def.output_supply_port.second == net) {
        return true;
      }
    }
    auto port_has_off = [&](const std::string& pname) {
      const auto pit = intent_.supply_ports.find(pname);
      if (pit == intent_.supply_ports.end()) {
        return false;
      }
      return std::any_of(pit->second.states.begin(), pit->second.states.end(), [](const auto& kv) {
        return kv.second.state == sc_lp::supply_state_e::OFF;
      });
    };
    if (port_has_off(net)) {
      return true;
    }
    for (const auto& conn : intent_.connections) {
      if (conn.net_name == net) {
        for (const std::string& p : conn.port_names) {
          if (port_has_off(p)) {
            return true;
          }
        }
      }
    }
    return false;
  };

  auto can_domain_collapse = [&](const RuntimeDomain& dom) -> bool {
    if (!dom.simstate_behavior_enabled) {
      return false;
    }
    if (can_supply_turn_off(dom.primary_power_net)) {
      return true;
    }
    if (const auto dit = intent_.domains.find(dom.name); dit != intent_.domains.end()) {
      for (const auto& [_, st] : dit->second.states) {
        if (!st.illegal && st.has_explicit_simstate && st.simstate != sc_lp::simstate_e::NORMAL) {
          return true;
        }
      }
    }
    return false;
  };

  // Rule 1: LINT_ISO_MISSING (works natively on SV cross-domain boundary signals).
  for (const BoundSignal& bs : bound_signals_) {
    if (!bs.is_boundary || bs.domain.empty() || bs.sink_domain.empty() ||
        bs.domain == bs.sink_domain || bs.has_iso_rule || bs.no_isolation) {
      continue;
    }
    const auto src_it = domains_.find(bs.domain);
    const auto dst_it = domains_.find(bs.sink_domain);
    if (src_it == domains_.end() || dst_it == domains_.end()) {
      continue;
    }
    if (can_domain_collapse(src_it->second) &&
        src_it->second.primary_power_net != dst_it->second.primary_power_net) {
      lint_findings_.push_back(fmt::format(
          "[LINT_ISO_MISSING] Un-isolated boundary signal '{}' crosses from collapsible domain "
          "'{}' to domain '{}'",
          bs.hier_path, bs.domain, bs.sink_domain));
    }
  }

  // Rule 2: LINT_ISO_SELF_SUPPLY.
  for (const auto& [iso_name, iso_def] : intent_.isolations) {
    if (iso_def.no_isolation) {
      continue;
    }
    const auto dit = domains_.find(iso_def.domain);
    if (dit == domains_.end() || !can_domain_collapse(dit->second)) {
      continue;
    }
    std::string iso_net = iso_def.isolation_power_net;
    if (iso_net.empty() && !iso_def.isolation_supply_set.empty() &&
        intent_.supply_sets.contains(iso_def.isolation_supply_set)) {
      iso_net = intent_.supply_sets.at(iso_def.isolation_supply_set).power_net;
    }
    if (iso_net.empty()) {
      if (iso_def.location == sc_lp::location_e::SELF) {
        lint_findings_.push_back(fmt::format(
            "[LINT_ISO_SELF_SUPPLY] Isolation '{}' on collapsible domain '{}' uses -location "
            "self without an independent isolation supply",
            iso_name, iso_def.domain));
      }
    } else if (iso_net == dit->second.primary_power_net || can_supply_turn_off(iso_net)) {
      lint_findings_.push_back(fmt::format(
          "[LINT_ISO_SELF_SUPPLY] Isolation '{}' on collapsible domain '{}' is powered by "
          "collapsible rail '{}'",
          iso_name, iso_def.domain, iso_net));
    }
  }

  // Rule 3: LINT_RET_SUPPLY_OFF.
  for (const auto& [ret_name, ret_def] : intent_.retentions) {
    const auto dit = domains_.find(ret_def.domain);
    if (dit == domains_.end() || !can_domain_collapse(dit->second)) {
      continue;
    }
    std::string ret_net = ret_def.retention_power_net;
    if (ret_net.empty() && !ret_def.retention_supply_set.empty() &&
        intent_.supply_sets.contains(ret_def.retention_supply_set)) {
      ret_net = intent_.supply_sets.at(ret_def.retention_supply_set).power_net;
    }
    if (ret_net.empty() || ret_net == dit->second.primary_power_net ||
        can_supply_turn_off(ret_net)) {
      lint_findings_.push_back(fmt::format(
          "[LINT_RET_SUPPLY_OFF] Retention '{}' on collapsible domain '{}' uses collapsible or "
          "primary rail '{}'",
          ret_name, ret_def.domain, ret_net.empty() ? dit->second.primary_power_net : ret_net));
    }
  }

  // Rule 6: LINT_INRUSH_UNSTAGGERED.
  for (const auto& lim : intent_.inrush_limits) {
    size_t matched = 0;
    size_t zero_delay = 0;
    for (const auto& [_, sw_def] : intent_.power_switches) {
      if (!lim.domain.empty() && sw_def.domain != lim.domain) {
        continue;
      }
      ++matched;
      const bool has_pos =
          std::ranges::any_of(sw_def.ack_delays_ns, [](const auto& p) { return p.second > 0.0; });
      if (!has_pos) {
        ++zero_delay;
      }
    }
    if (matched > lim.max_concurrent && zero_delay > 0u) {
      lint_findings_.push_back(fmt::format(
          "[LINT_INRUSH_UNSTAGGERED] Inrush limit ({}) covers {} switches, {} lack -ack_delay",
          lim.max_concurrent, matched, zero_delay));
    }
  }

  RunExtensionLint();
}

sim::PowerSummaryReport SvppLpEngine::BuildSummaryImpl() const {
  sim::PowerSummaryReport rep;
  rep.enabled = enabled_;
  rep.upf_source = upf_source_;
  rep.corrupt_policy = std::string(sim::LpCorruptPolicyName(options_.corrupt_policy));
  rep.seed = options_.seed;
  rep.lint_count = lint_findings_.size();
  rep.lint_findings = lint_findings_;
  rep.events = all_events_;
  rep.pst_transitions = all_pst_transitions_;

  for (const auto& [dname, dom] : domains_) {
    sim::PowerDomainSummary ds;
    ds.name = dname;
    ds.primary_power_net = dom.primary_power_net;
    ds.primary_ground_net = dom.primary_ground_net;
    ds.simstate = std::string(sim::LpSimStateName(QueryDomainSimstate(dname)));
    ds.active_power_state = dom.active_power_state;
    ds.iso_asserted = dom.iso_asserted;
    ds.retention_valid = dom.retention_valid;
    ds.collapse_count = dom.collapse_epoch;
    rep.domains.push_back(std::move(ds));
  }
  for (const auto& [pname, rp] : psts_) {
    sim::PstSummary ps;
    ps.name = pname;
    ps.active_state = QueryActivePst(pname);
    ps.is_legal = rp.is_legal;
    ps.legal_states = rp.legal_states;
    rep.psts.push_back(std::move(ps));
  }
  AppendExtensionSummary(rep);
  return rep;
}

}  // namespace detail

std::string FormatPowerSummaryJson(const sim::PowerSummaryReport& report) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.power/1");
  yyjson_mut_obj_add_bool(doc, root, "enabled", report.enabled);
  yyjson_mut_obj_add_strncpy(doc, root, "upf_source", report.upf_source.data(),
                             report.upf_source.size());
  yyjson_mut_obj_add_strncpy(doc, root, "corrupt_policy", report.corrupt_policy.data(),
                             report.corrupt_policy.size());
  yyjson_mut_obj_add_uint(doc, root, "seed", report.seed);
  yyjson_mut_obj_add_uint(doc, root, "lint_count", report.lint_count);

  yyjson_mut_val* larr = yyjson_mut_arr(doc);
  for (const std::string& f : report.lint_findings) {
    yyjson_mut_arr_add_strncpy(doc, larr, f.data(), f.size());
  }
  yyjson_mut_obj_add_val(doc, root, "lint_findings", larr);

  yyjson_mut_val* darr = yyjson_mut_arr(doc);
  for (const sim::PowerDomainSummary& d : report.domains) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "name", d.name.data(), d.name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "primary_power_net", d.primary_power_net.data(),
                               d.primary_power_net.size());
    yyjson_mut_obj_add_strncpy(doc, o, "primary_ground_net", d.primary_ground_net.data(),
                               d.primary_ground_net.size());
    yyjson_mut_obj_add_strncpy(doc, o, "simstate", d.simstate.data(), d.simstate.size());
    yyjson_mut_obj_add_strncpy(doc, o, "active_power_state", d.active_power_state.data(),
                               d.active_power_state.size());
    yyjson_mut_obj_add_bool(doc, o, "iso_asserted", d.iso_asserted);
    yyjson_mut_obj_add_bool(doc, o, "retention_valid", d.retention_valid);
    yyjson_mut_obj_add_uint(doc, o, "collapse_count", d.collapse_count);
    yyjson_mut_arr_append(darr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "domains", darr);

  yyjson_mut_val* parr = yyjson_mut_arr(doc);
  for (const sim::PstSummary& p : report.psts) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "name", p.name.data(), p.name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "active_state", p.active_state.data(),
                               p.active_state.size());
    yyjson_mut_obj_add_bool(doc, o, "is_legal", p.is_legal);
    yyjson_mut_val* lstates = yyjson_mut_arr(doc);
    for (const std::string& ls : p.legal_states) {
      yyjson_mut_arr_add_strncpy(doc, lstates, ls.data(), ls.size());
    }
    yyjson_mut_obj_add_val(doc, o, "legal_states", lstates);
    yyjson_mut_arr_append(parr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "psts", parr);

  yyjson_mut_val* earr = yyjson_mut_arr(doc);
  for (const sim::PowerDomainEvent& ev : report.events) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "time", ev.time);
    yyjson_mut_obj_add_uint(doc, o, "delta", ev.delta);
    yyjson_mut_obj_add_strncpy(doc, o, "domain", ev.domain.data(), ev.domain.size());
    const std::string_view kname = sim::LpDomainEventKindName(ev.kind);
    yyjson_mut_obj_add_strncpy(doc, o, "kind", kname.data(), kname.size());
    if (!ev.switch_name.empty()) {
      yyjson_mut_obj_add_strncpy(doc, o, "switch", ev.switch_name.data(), ev.switch_name.size());
    }
    yyjson_mut_obj_add_strncpy(doc, o, "detail", ev.detail.data(), ev.detail.size());
    yyjson_mut_arr_append(earr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "events", earr);

  yyjson_mut_val* tarr = yyjson_mut_arr(doc);
  for (const sim::PstTransitionEvent& tr : report.pst_transitions) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "time", tr.time);
    yyjson_mut_obj_add_strncpy(doc, o, "pst", tr.pst_name.data(), tr.pst_name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "from_state", tr.from_state.data(), tr.from_state.size());
    yyjson_mut_obj_add_strncpy(doc, o, "to_state", tr.to_state.data(), tr.to_state.size());
    yyjson_mut_obj_add_bool(doc, o, "is_legal", tr.is_legal);
    yyjson_mut_arr_append(tarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "pst_transitions", tarr);

  yyjson_mut_val* lsarr = yyjson_mut_arr(doc);
  for (const sim::LevelShifterSummary& ls : report.level_shifters) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "name", ls.name.data(), ls.name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "domain", ls.domain.data(), ls.domain.size());
    yyjson_mut_obj_add_strncpy(doc, o, "rule", ls.rule.data(), ls.rule.size());
    yyjson_mut_obj_add_real(doc, o, "threshold_v", ls.threshold_v);
    yyjson_mut_obj_add_uint(doc, o, "bound_signal_count", ls.bound_signal_count);
    yyjson_mut_arr_append(lsarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "level_shifters", lsarr);

  yyjson_mut_val* cmarr = yyjson_mut_arr(doc);
  for (const sim::CellMappingSummary& cm : report.cell_mappings) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "kind", cm.kind.data(), cm.kind.size());
    yyjson_mut_obj_add_strncpy(doc, o, "strategy", cm.strategy_name.data(),
                               cm.strategy_name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "domain", cm.domain.data(), cm.domain.size());
    yyjson_mut_obj_add_bool(doc, o, "resolved", cm.resolved);
    yyjson_mut_val* cells = yyjson_mut_arr(doc);
    for (const std::string& c : cm.lib_cells) {
      yyjson_mut_arr_add_strncpy(doc, cells, c.data(), c.size());
    }
    yyjson_mut_obj_add_val(doc, o, "lib_cells", cells);
    yyjson_mut_arr_append(cmarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "cell_mappings", cmarr);

  yyjson_mut_val* ckarr = yyjson_mut_arr(doc);
  for (const sim::BoundCheckerSummary& ck : report.bound_checkers) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "instance", ck.instance_name.data(),
                               ck.instance_name.size());
    yyjson_mut_obj_add_strncpy(doc, o, "module", ck.checker_module.data(),
                               ck.checker_module.size());
    yyjson_mut_obj_add_strncpy(doc, o, "domain", ck.domain.data(), ck.domain.size());
    yyjson_mut_obj_add_uint(doc, o, "eval_count", ck.eval_count);
    yyjson_mut_obj_add_uint(doc, o, "violation_count", ck.violation_count);
    yyjson_mut_arr_append(ckarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "bound_checkers", ckarr);

  return detail::WriteMutJson(doc);
}

std::string FormatPowerSummaryText(const sim::PowerSummaryReport& report) {
  std::ostringstream os;
  os << "UPF Low-Power Summary (" << (report.enabled ? "enabled" : "disabled") << ")\n";
  if (!report.upf_source.empty()) {
    os << "  Source:  " << report.upf_source << "\n";
  }
  os << "  Corrupt: " << report.corrupt_policy << " (seed=" << report.seed << ")\n";
  os << "  Lint:    " << report.lint_count << " finding(s)\n";
  for (const sim::PowerDomainSummary& d : report.domains) {
    os << "  Domain " << d.name << ": simstate=" << d.simstate
       << " iso=" << (d.iso_asserted ? "1" : "0") << " ret=" << (d.retention_valid ? "1" : "0")
       << " collapses=" << d.collapse_count << "\n";
  }
  for (const sim::PstSummary& p : report.psts) {
    os << "  PST " << p.name << ": active=" << p.active_state
       << " legal=" << (p.is_legal ? "true" : "false") << "\n";
  }
  return os.str();
}

svpp::Result<std::string> ExportStaticUpfIntentJson(const std::filesystem::path& upf_path) {
  auto intent = sv::ir_power::ParseUpfFile(upf_path);
  if (!intent.has_value()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kIo, intent.error().Format()));
  }
  return sv::ir_power::DumpPowerIntentJson(*intent);
}

svpp::Result<std::vector<std::string>> StaticLintUpfFile(const std::filesystem::path& upf_path) {
  auto intent = sv::ir_power::ParseUpfFile(upf_path);
  if (!intent.has_value()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kIo, intent.error().Format()));
  }
  const auto violations = sv::ir_power::ValidatePowerIntent(*intent);
  std::vector<std::string> out;
  out.reserve(violations.size());
  for (const auto& v : violations) {
    const char* sev = (v.severity == sv::ir_power::LpViolationSeverity::kError) ? "error" : "warn";
    out.push_back(fmt::format("[{}:{}] {} ({})", v.rule_id, sev, v.message,
                              v.target.empty() ? v.domain : v.target));
  }
  return out;
}

}  // namespace svpp::lp
