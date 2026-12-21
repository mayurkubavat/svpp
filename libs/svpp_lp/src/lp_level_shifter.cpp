// =============================================================================
// libs/svpp_lp/src/lp_level_shifter.cpp — UPF 3.1 Level Shifters, Cell Maps,
// Power-State Legality Checks & `bind_checker` Runtime Hooks
// =============================================================================
//
// Separation of Quiescent vs. Delta-Cycle Checks:
//   * `CheckPowerStateLegality` evaluates domain & supply-set `-illegal` states
//     and transition legality ONLY at quiescent `OnPreTimestepImpl` /
//     `OnPostStopImpl` settlement so transient intermediate delta states are
//     never falsely flagged.
//   * `EvaluateCrossDomainChecks(..., emit_violations)` enforces level-shifter
//     signal forces (`ls_corrupt_forced`) during `OnPostDeltaImpl` (with
//     `emit_violations = false`) so combinational fanout converges cleanly, and
//     emits deduplicated `kCrossDomainViolation` / `kLevelShifterViolation`
//     events at quiescent `OnPreTimestepImpl` / `OnPostStopImpl` (`true`).
// =============================================================================

/// @file lp_level_shifter.cpp
/// @brief Level-shifter binding & checking, cell-map lint, quiescent power
///        state legality, and `bind_checker` callback dispatch.

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

namespace {

constexpr const char* LsRuleName(sc_lp::ls_rule_e r) noexcept {
  switch (r) {
    case sc_lp::ls_rule_e::LOW_TO_HIGH:
      return "low_to_high";
    case sc_lp::ls_rule_e::HIGH_TO_LOW:
      return "high_to_low";
    case sc_lp::ls_rule_e::BOTH:
      return "both";
  }
  return "both";
}

}  // namespace

void SvppLpEngine::RegisterBindCheckerHook(std::string_view checker_module,
                                           sim::LpCheckerCallback callback) noexcept {
  try {
    checker_hooks_.insert_or_assign(std::string(checker_module), std::move(callback));
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // Boundary must remain noexcept.
    return;
  }
}

void SvppLpEngine::BindLevelShiftersAndExtensions() {
  level_shifters_.clear();
  bound_checkers_.clear();
  last_xdom_violation_.clear();
  last_illegal_state_.clear();

  // 1. Bind `set_level_shifter` strategies onto cross-domain boundary signals.
  for (const auto& [ls_name, ls_def] : intent_.level_shifters) {
    (void)ls_name;
    BoundLevelShifter bls;
    bls.def = ls_def;
    bls.domain = ls_def.domain;
    if (const auto sit = ext_data_.ls_shifter_supply.find(ls_def.name);
        sit != ext_data_.ls_shifter_supply.end()) {
      bls.shifter_supply_set = sit->second;
    }
    for (size_t idx = 0; idx < bound_signals_.size(); ++idx) {
      BoundSignal& bs = bound_signals_[idx];
      bool match = false;
      if (!ls_def.elements.empty()) {
        for (const std::string& el : ls_def.elements) {
          if (UpfPathMatches(bs.hier_path, el, intent_.design_top)) {
            match = true;
            break;
          }
        }
      } else if (bs.is_boundary) {
        const bool match_out = (bs.domain == ls_def.domain);
        const bool match_in = (bs.sink_domain == ls_def.domain);
        if (ls_def.applies_to == sc_lp::applies_to_e::OUTPUTS) {
          match = match_out;
        } else if (ls_def.applies_to == sc_lp::applies_to_e::INPUTS) {
          match = match_in;
        } else {
          match = match_out || match_in;
        }
      }
      if (match && bs.sink_domain.empty() && !ls_def.sink_supply_set.empty()) {
        for (const auto& [dn, rdom] : domains_) {
          if (dn != bs.domain && rdom.primary_supply_set == ls_def.sink_supply_set) {
            bs.sink_domain = dn;
            bs.is_boundary = true;
            break;
          }
        }
      }
      if (match && !ls_def.source_supply_set.empty()) {
        const auto sdom = domains_.find(bs.domain);
        if (sdom != domains_.end() && !sdom->second.primary_supply_set.empty() &&
            sdom->second.primary_supply_set != ls_def.source_supply_set) {
          match = false;
        }
      }
      if (match && !ls_def.sink_supply_set.empty()) {
        const auto ddom = domains_.find(bs.sink_domain);
        if (ddom != domains_.end() && !ddom->second.primary_supply_set.empty() &&
            ddom->second.primary_supply_set != ls_def.sink_supply_set) {
          match = false;
        }
      }
      for (const std::string& ex : ls_def.exclude_elements) {
        if (UpfPathMatches(bs.hier_path, ex, intent_.design_top)) {
          match = false;
          break;
        }
      }
      if (match) {
        bs.has_level_shifter = true;
        bls.bound_sig_indices.push_back(idx);
      }
    }
    level_shifters_.push_back(std::move(bls));
  }

  // 2. Validate `map_power_switch`, `map_isolation_cell`, and `map_retention_cell` bindings.
  for (UpfCellMapDef& cm : ext_data_.cell_maps) {
    cm.resolved = false;
    if (cm.kind == "power_switch") {
      for (const BoundSwitch& sw : switches_) {
        if (sw.def.name == cm.strategy_name && (cm.domain.empty() || sw.def.domain == cm.domain)) {
          cm.resolved = true;
          break;
        }
      }
    } else if (cm.kind == "isolation_cell") {
      for (const BoundIso& iso : isolations_) {
        if (iso.def.name == cm.strategy_name && (cm.domain.empty() || iso.domain == cm.domain)) {
          cm.resolved = true;
          break;
        }
      }
    } else if (cm.kind == "retention_cell") {
      for (const BoundRet& ret : retentions_) {
        if (ret.def.name == cm.strategy_name && (cm.domain.empty() || ret.domain == cm.domain)) {
          cm.resolved = true;
          break;
        }
      }
    }
  }

  // 3. Bind `bind_checker` power-aware monitor/assertion instances.
  for (const UpfBoundCheckerDef& chk : ext_data_.checkers) {
    BoundCheckerRuntime rt;
    rt.def = chk;
    if (!chk.elements.empty()) {
      rt.domain = FindDomainForPath(chk.elements.front());
    }
    if (rt.domain.empty() && !chk.target_scope.empty()) {
      rt.domain = FindDomainForPath(chk.target_scope);
    }
    for (const auto& [pname, sig_path] : chk.port_connections) {
      rt.bound_ports.emplace_back(pname, FindSvSignal(sig_path));
    }
    bound_checkers_.push_back(std::move(rt));
  }
}

void SvppLpEngine::RunExtensionLint() {
  // 1. Validate cell mapping references (`map_power_switch` / `map_isolation_cell` /
  // `map_retention_cell`).
  for (const UpfCellMapDef& cm : ext_data_.cell_maps) {
    if (!cm.resolved) {
      lint_findings_.push_back(fmt::format(
          "[LINT_MAP_UNRESOLVED] map_{} '{}' references unknown strategy in domain '{}'", cm.kind,
          cm.strategy_name, cm.domain));
    }
    if (cm.lib_cells.empty()) {
      lint_findings_.push_back(
          fmt::format("[LINT_MAP_EMPTY_CELLS] map_{} '{}' specifies empty -lib_cells list", cm.kind,
                      cm.strategy_name));
    }
  }

  // 2. Static level-shifter missing & rule-direction checks across domains with distinct nominal
  //    voltages.
  for (const BoundSignal& bs : bound_signals_) {
    if (!bs.is_boundary || bs.domain.empty() || bs.sink_domain.empty() ||
        bs.domain == bs.sink_domain) {
      continue;
    }
    const auto src_it = domains_.find(bs.domain);
    const auto dst_it = domains_.find(bs.sink_domain);
    if (src_it == domains_.end() || dst_it == domains_.end()) {
      continue;
    }
    const auto src_sup = GetSupplyImpl(src_it->second.primary_power_net);
    const auto dst_sup = GetSupplyImpl(dst_it->second.primary_power_net);
    if (!src_sup.is_on() || !dst_sup.is_on()) {
      continue;
    }
    const int32_t diff_uv = std::abs(src_sup.voltage_uv - dst_sup.voltage_uv);
    if (diff_uv > 50'000 && !bs.has_level_shifter) {
      lint_findings_.push_back(fmt::format(
          "[LINT_LS_MISSING] Cross-domain signal '{}' crosses {} ({:.3f}V) -> {} ({:.3f}V) "
          "without set_level_shifter",
          bs.hier_path, bs.domain, src_sup.voltage_v(), bs.sink_domain, dst_sup.voltage_v()));
    }
  }

  for (const BoundLevelShifter& bls : level_shifters_) {
    for (size_t idx : bls.bound_sig_indices) {
      const BoundSignal& bs = bound_signals_[idx];
      const auto src_it = domains_.find(bs.domain);
      const auto dst_it = domains_.find(bs.sink_domain);
      if (src_it == domains_.end() || dst_it == domains_.end()) {
        continue;
      }
      const auto src_sup = GetSupplyImpl(src_it->second.primary_power_net);
      const auto dst_sup = GetSupplyImpl(dst_it->second.primary_power_net);
      if (!src_sup.is_on() || !dst_sup.is_on()) {
        continue;
      }
      if (bls.def.rule == sc_lp::ls_rule_e::LOW_TO_HIGH &&
          src_sup.voltage_uv > dst_sup.voltage_uv + bls.def.threshold_uv) {
        lint_findings_.push_back(fmt::format(
            "[LINT_LS_RULE_MISMATCH] Level shifter '{}' (-rule low_to_high) on '{}' sees "
            "high->low crossing ({:.3f}V -> {:.3f}V)",
            bls.def.name, bs.hier_path, src_sup.voltage_v(), dst_sup.voltage_v()));
      } else if (bls.def.rule == sc_lp::ls_rule_e::HIGH_TO_LOW &&
                 src_sup.voltage_uv + bls.def.threshold_uv < dst_sup.voltage_uv) {
        lint_findings_.push_back(fmt::format(
            "[LINT_LS_RULE_MISMATCH] Level shifter '{}' (-rule high_to_low) on '{}' sees "
            "low->high crossing ({:.3f}V -> {:.3f}V)",
            bls.def.name, bs.hier_path, src_sup.voltage_v(), dst_sup.voltage_v()));
      }
    }
  }
}

void SvppLpEngine::CheckPowerStateLegality(uint64_t time, uint32_t delta) {
  // Check `add_power_state ... -illegal` states & illegal transitions on domains & supply sets
  // at quiescent timestep settlement so intermediate delta-cycle states are never flagged.
  for (const auto& [dname, ddef] : intent_.domains) {
    const auto dom_it = domains_.find(dname);
    if (dom_it == domains_.end()) {
      continue;
    }
    const std::string& active = dom_it->second.active_power_state;
    const auto sit = ddef.states.find(active);
    if (sit != ddef.states.end() && sit->second.illegal) {
      const std::string key = fmt::format("{}:{}", dname, active);
      if (last_illegal_state_[dname] != key) {
        last_illegal_state_[dname] = key;
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dname,
            .kind = sim::LpDomainEventKind::kPstViolation,
            .switch_name = dom_it->second.controlling_switch,
            .detail = fmt::format("illegal power state '{}' active on domain '{}'", active, dname),
            .affected_signals = {},
            .affected_paths = {},
        });
      }
    } else {
      last_illegal_state_.erase(dname);
    }
    if (!active.empty() && !dom_it->second.prev_active_power_state.empty() &&
        active != dom_it->second.prev_active_power_state) {
      if (!sc_lp::is_upf_transition_legal(ddef.transitions, dom_it->second.prev_active_power_state,
                                          active)) {
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dname,
            .kind = sim::LpDomainEventKind::kPstViolation,
            .switch_name = dom_it->second.controlling_switch,
            .detail = fmt::format("illegal domain power transition '{}' -> '{}' on '{}'",
                                  dom_it->second.prev_active_power_state, active, dname),
            .affected_signals = {},
            .affected_paths = {},
        });
      }
    }
    if (!active.empty()) {
      dom_it->second.prev_active_power_state = active;
    }
  }

  for (const auto& [ss_name, ss_def] : intent_.supply_sets) {
    const auto ait = active_ss_states_.find(ss_name);
    if (ait == active_ss_states_.end() || ait->second.empty()) {
      continue;
    }
    const auto sit = ss_def.states.find(ait->second);
    const std::string map_key = "ss:" + ss_name;
    if (sit != ss_def.states.end() && sit->second.illegal) {
      if (last_illegal_state_[map_key] != ait->second) {
        last_illegal_state_[map_key] = ait->second;
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = ss_name,
            .kind = sim::LpDomainEventKind::kPstViolation,
            .switch_name = {},
            .detail = fmt::format("illegal supply_set power state '{}' active on '{}'", ait->second,
                                  ss_name),
            .affected_signals = {},
            .affected_paths = {},
        });
      }
    } else {
      last_illegal_state_.erase(map_key);
    }
    const auto pit = prev_ss_states_.find(ss_name);
    if (pit != prev_ss_states_.end() && !pit->second.empty() && pit->second != ait->second) {
      if (!sc_lp::is_upf_transition_legal(ss_def.transitions, pit->second, ait->second)) {
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = ss_name,
            .kind = sim::LpDomainEventKind::kPstViolation,
            .switch_name = {},
            .detail = fmt::format("illegal supply_set transition '{}' -> '{}' on '{}'", pit->second,
                                  ait->second, ss_name),
            .affected_signals = {},
            .affected_paths = {},
        });
      }
    }
    prev_ss_states_[ss_name] = ait->second;
  }
}

void SvppLpEngine::EvaluateCrossDomainChecks(uint64_t time, uint32_t delta, StateBuffer& state,
                                             std::vector<SignalId>& changed, bool emit_violations) {
  // Check cross-domain boundary signals for missing isolation & level-shifter violations.
  for (size_t idx = 0; idx < bound_signals_.size(); ++idx) {
    BoundSignal& bs = bound_signals_[idx];
    if (!bs.is_boundary || bs.domain.empty() || bs.sink_domain.empty() ||
        bs.domain == bs.sink_domain) {
      continue;
    }
    const auto src_it = domains_.find(bs.domain);
    const auto dst_it = domains_.find(bs.sink_domain);
    if (src_it == domains_.end() || dst_it == domains_.end()) {
      continue;
    }

    const RuntimeDomain& src_dom = src_it->second;
    const RuntimeDomain& dst_dom = dst_it->second;

    const BoundLevelShifter* matched_ls = nullptr;
    for (const BoundLevelShifter& bls : level_shifters_) {
      if (std::ranges::find(bls.bound_sig_indices, idx) != bls.bound_sig_indices.end()) {
        matched_ls = &bls;
        break;
      }
    }

    auto apply_ls_corrupt = [&](std::string ls_err, const std::string& vkey) {
      if (emit_violations) {
        const std::string ls_map_key = "ls:" + bs.hier_path;
        if (last_xdom_violation_[ls_map_key] != vkey) {
          last_xdom_violation_[ls_map_key] = vkey;
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = bs.domain,
              .kind = sim::LpDomainEventKind::kLevelShifterViolation,
              .switch_name = {},
              .detail = std::move(ls_err),
              .affected_signals = {bs.id},
              .affected_paths = {bs.hier_path},
          });
        }
      }
      if (!bs.iso_clamped) {
        const Logic4 cur =
            state.ReadEffective(bs.id).value_or(Logic4::Zero(bs.width, bs.is_signed));
        const Logic4 bad =
            ComputeCorruptValue(cur, bs.width, bs.is_signed, bs.four_state, options_.corrupt_policy,
                                options_.seed ^ base::Fnv1a64(bs.hier_path) ^ 0x1515'1515ULL);
        const auto res = state.Force(bs.id, bad);
        bs.ls_corrupt_forced = true;
        if (res.has_value() && *res) {
          RecordChanged(bs.id, changed);
        }
      }
    };

    auto release_ls_corrupt = [&]() {
      if (bs.ls_corrupt_forced) {
        bs.ls_corrupt_forced = false;
        if (!bs.iso_clamped) {
          const auto res = state.Release(bs.id);
          if (res.has_value() && *res) {
            RecordChanged(bs.id, changed);
          }
        }
      }
    };

    // 2a. Check level-shifter's own supply (`-internal_supply_set` / `-shifter_supply_set`).
    if (matched_ls != nullptr && !matched_ls->shifter_supply_set.empty() && !bs.iso_clamped) {
      const auto ls_sup = GetSupplyImpl(matched_ls->shifter_supply_set);
      if (ls_sup.state == sc_lp::supply_state_e::OFF ||
          ls_sup.state == sc_lp::supply_state_e::UNDETERMINED) {
        const std::string vkey =
            fmt::format("ls_sup:{}:{}", bs.hier_path, sc_lp::to_cstr(ls_sup.state));
        apply_ls_corrupt(
            fmt::format("level shifter '{}' supply '{}' is {} on '{}'", matched_ls->def.name,
                        matched_ls->shifter_supply_set, sc_lp::to_cstr(ls_sup.state), bs.hier_path),
            vkey);
        continue;
      }
    }

    // 2b. Un-isolated crossing from powered-OFF / non-NORMAL source domain into ON sink domain.
    if (src_dom.simstate != sc_lp::simstate_e::NORMAL &&
        dst_dom.simstate == sc_lp::simstate_e::NORMAL) {
      if (emit_violations && !bs.iso_clamped && !bs.no_isolation) {
        const std::string iso_map_key = "iso:" + bs.hier_path;
        const std::string vkey =
            fmt::format("iso:{}:{}:{}", bs.hier_path, src_dom.collapse_epoch, dst_dom.name);
        if (last_xdom_violation_[iso_map_key] != vkey) {
          last_xdom_violation_[iso_map_key] = vkey;
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = bs.domain,
              .kind = sim::LpDomainEventKind::kCrossDomainViolation,
              .switch_name = src_dom.controlling_switch,
              .detail = fmt::format("un-isolated crossing '{}' from {} domain '{}' into ON "
                                    "domain '{}'",
                                    bs.hier_path, sc_lp::to_cstr(src_dom.simstate), bs.domain,
                                    bs.sink_domain),
              .affected_signals = {bs.id},
              .affected_paths = {bs.hier_path},
          });
        }
      }
      if (bs.iso_clamped) {
        bs.ls_corrupt_forced = false;
        continue;
      }
    }

    // 2c. Voltage mismatch / level-shifter rule violation while both supplies are active (ON or
    //     PARTIAL_ON), or when a shifter's source/sink supply is UNDETERMINED while un-isolated.
    const auto src_sup = GetSupplyImpl(src_dom.primary_power_net);
    const auto dst_sup = GetSupplyImpl(dst_dom.primary_power_net);
    const bool src_active = (src_sup.state == sc_lp::supply_state_e::FULL_ON ||
                             src_sup.state == sc_lp::supply_state_e::PARTIAL_ON);
    const bool dst_active = (dst_sup.state == sc_lp::supply_state_e::FULL_ON ||
                             dst_sup.state == sc_lp::supply_state_e::PARTIAL_ON);

    if (matched_ls != nullptr && !bs.iso_clamped &&
        (src_sup.state == sc_lp::supply_state_e::UNDETERMINED ||
         dst_sup.state == sc_lp::supply_state_e::UNDETERMINED)) {
      const std::string vkey =
          fmt::format("ls_undet:{}:{}:{}", bs.hier_path, sc_lp::to_cstr(src_sup.state),
                      sc_lp::to_cstr(dst_sup.state));
      apply_ls_corrupt(
          fmt::format("level shifter '{}' sees UNDETERMINED supply crossing ({} -> {}) on '{}'",
                      matched_ls->def.name, sc_lp::to_cstr(src_sup.state),
                      sc_lp::to_cstr(dst_sup.state), bs.hier_path),
          vkey);
      continue;
    }

    if (src_active && dst_active && !bs.iso_clamped) {
      const int32_t thresh = (matched_ls != nullptr) ? matched_ls->def.threshold_uv : 50'000;
      const int32_t diff_uv = std::abs(src_sup.voltage_uv - dst_sup.voltage_uv);

      std::string ls_err;
      if (matched_ls == nullptr) {
        if (diff_uv > thresh) {
          ls_err = fmt::format(
              "missing level shifter on '{}' crossing {} ({:.3f}V) -> {} ({:.3f}V)", bs.hier_path,
              bs.domain, src_sup.voltage_v(), bs.sink_domain, dst_sup.voltage_v());
        }
      } else {
        if (matched_ls->def.rule == sc_lp::ls_rule_e::LOW_TO_HIGH &&
            src_sup.voltage_uv > dst_sup.voltage_uv + thresh) {
          ls_err = fmt::format(
              "level shifter '{}' (-rule low_to_high) violated on '{}': "
              "{:.3f}V -> {:.3f}V",
              matched_ls->def.name, bs.hier_path, src_sup.voltage_v(), dst_sup.voltage_v());
        } else if (matched_ls->def.rule == sc_lp::ls_rule_e::HIGH_TO_LOW &&
                   src_sup.voltage_uv + thresh < dst_sup.voltage_uv) {
          ls_err = fmt::format(
              "level shifter '{}' (-rule high_to_low) violated on '{}': "
              "{:.3f}V -> {:.3f}V",
              matched_ls->def.name, bs.hier_path, src_sup.voltage_v(), dst_sup.voltage_v());
        }
      }

      if (!ls_err.empty()) {
        const std::string ls_map_key = "ls:" + bs.hier_path;
        const std::string vkey =
            fmt::format("ls:{}:{}:{}", bs.hier_path, src_sup.voltage_uv, dst_sup.voltage_uv);
        if (matched_ls != nullptr) {
          apply_ls_corrupt(std::move(ls_err), vkey);
        } else {
          if (emit_violations && last_xdom_violation_[ls_map_key] != vkey) {
            last_xdom_violation_[ls_map_key] = vkey;
            EmitEvent(sim::PowerDomainEvent{
                .time = time,
                .delta = delta,
                .domain = bs.domain,
                .kind = sim::LpDomainEventKind::kLevelShifterViolation,
                .switch_name = {},
                .detail = std::move(ls_err),
                .affected_signals = {bs.id},
                .affected_paths = {bs.hier_path},
            });
          }
          release_ls_corrupt();
        }
      } else {
        release_ls_corrupt();
        if (emit_violations) {
          last_xdom_violation_.erase("ls:" + bs.hier_path);
        }
      }
    } else {
      release_ls_corrupt();
    }
  }
}

void SvppLpEngine::EvaluateBoundCheckers(uint64_t time, uint32_t delta, const StateBuffer& state) {
  for (BoundCheckerRuntime& chk : bound_checkers_) {
    ++chk.eval_count;
    sim::LpCheckerSample sample;
    sample.time = time;
    sample.delta = delta;
    sample.instance_name = chk.def.instance_name;
    sample.checker_module = chk.def.checker_module;
    sample.domain = chk.domain;
    if (const auto dit = domains_.find(chk.domain); dit != domains_.end()) {
      sample.domain_simstate = FromSclpSimstate(dit->second.simstate);
      sample.iso_asserted = dit->second.iso_asserted;
      sample.retention_valid = dit->second.retention_valid;
    }
    sample.port_values.reserve(chk.bound_ports.size());
    for (const auto& [pname, sid] : chk.bound_ports) {
      if (sid.IsValid()) {
        sample.port_values.emplace_back(pname, state.ReadEffective(sid).value_or(Logic4::AllX(1)));
      }
    }

    std::optional<std::string> violation;
    if (const auto hit = checker_hooks_.find(chk.def.checker_module);
        hit != checker_hooks_.end() && hit->second) {
      violation = hit->second(sample);
    } else if (sample.domain_simstate != sim::LpSimState::kNormal && !sample.iso_asserted) {
      // Built-in default power-aware monitor check: flag un-isolated collapse on watched domain.
      violation = fmt::format("checker '{}' ({}) detected domain '{}' collapsed without isolation",
                              chk.def.instance_name, chk.def.checker_module, chk.domain);
    }

    if (violation.has_value() && !violation->empty()) {
      const std::string vkey = fmt::format("{}:{}", chk.def.instance_name, *violation);
      if (chk.last_violation_key != vkey) {
        chk.last_violation_key = vkey;
        ++chk.violation_count;
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = chk.domain,
            .kind = sim::LpDomainEventKind::kCheckerViolation,
            .switch_name = {},
            .detail = std::move(*violation),
            .affected_signals = {},
            .affected_paths = chk.def.elements,
        });
      }
    } else {
      chk.last_violation_key.clear();
    }
  }
}

void SvppLpEngine::AppendExtensionSummary(sim::PowerSummaryReport& rep) const {
  for (const BoundLevelShifter& bls : level_shifters_) {
    rep.level_shifters.push_back(sim::LevelShifterSummary{
        .name = bls.def.name,
        .domain = bls.domain,
        .rule = LsRuleName(bls.def.rule),
        .threshold_v = static_cast<double>(bls.def.threshold_uv) * 1e-6,
        .bound_signal_count = bls.bound_sig_indices.size(),
    });
  }
  for (const UpfCellMapDef& cm : ext_data_.cell_maps) {
    rep.cell_mappings.push_back(sim::CellMappingSummary{
        .kind = cm.kind,
        .strategy_name = cm.strategy_name,
        .domain = cm.domain,
        .lib_cells = cm.lib_cells,
        .resolved = cm.resolved,
    });
  }
  for (const BoundCheckerRuntime& chk : bound_checkers_) {
    rep.bound_checkers.push_back(sim::BoundCheckerSummary{
        .instance_name = chk.def.instance_name,
        .checker_module = chk.def.checker_module,
        .target_scope = chk.def.target_scope,
        .domain = chk.domain,
        .eval_count = chk.eval_count,
        .violation_count = chk.violation_count,
    });
  }
}

}  // namespace svpp::lp::detail
