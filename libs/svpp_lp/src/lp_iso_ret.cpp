// =============================================================================
// libs/svpp_lp/src/lp_iso_ret.cpp — Isolation Clamping & Retention Evaluation
// =============================================================================
//
// Evaluates IEEE 1801 isolation strategies (`EvaluateIsolations`) and retention
// strategies (`EvaluateRetentions`) during post-delta convergence:
//   * Isolation clamps (`0`, `1`, `z`, `latch`, `any`) apply via
//     `StateBuffer::Force`/`Release` so the driven value plane remains intact.
//   * Retention checks supply brownout/drop, `retention_condition`, automatic
//     `use_retention_as_primary` save/restore, edge-triggered save/restore,
//     simultaneous save+restore hazards, and restore-without-save hazards.
// =============================================================================

/// @file lp_iso_ret.cpp
/// @brief Runtime isolation clamp and retention save/restore/hazard evaluation.

#include <fmt/format.h>

#include <algorithm>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

bool SvppLpEngine::SignalAllowsCorruption(const BoundSignal& bs) noexcept {
  if (!bs.simstate_enabled || bs.is_input_port) {
    return false;
  }
  switch (bs.corrupt_control) {
    case sc_lp::corruption_control_e::ALL:
      return true;
    case sc_lp::corruption_control_e::NONE:
      return false;
    case sc_lp::corruption_control_e::REGISTER_ONLY:
      return bs.is_sequential;
    case sc_lp::corruption_control_e::COMBINATIONAL_ONLY:
      return !bs.is_sequential;
  }
  return true;
}

void SvppLpEngine::EvaluateIsolations(uint64_t time, uint32_t delta, StateBuffer& state,
                                      std::vector<SignalId>& changed) {
  std::unordered_map<std::string, bool> dom_iso_conj;
  std::unordered_map<std::string, bool> dom_iso_seen;

  for (BoundIso& bi : isolations_) {
    if (bi.def.no_isolation) {
      continue;
    }
    bool active = false;
    bool ctrl_unknown = false;
    if (bi.ctrl_sig.IsValid()) {
      const auto raw_v = state.ReadEffective(bi.ctrl_sig);
      if (!raw_v.has_value() || !raw_v->IsKnown()) {
        ctrl_unknown = true;
        active = false;
      } else {
        const bool v = raw_v->IsTrue();
        active = (bi.def.isolation_sense == sc_lp::signal_sense_e::LOW) ? !v : v;
      }
    }
    if (ctrl_unknown) {
      if (const auto dit = domains_.find(bi.domain);
          dit != domains_.end() && dit->second.simstate != sc_lp::simstate_e::NORMAL &&
          !bi.ctrl_unknown_viol_fired) {
        bi.ctrl_unknown_viol_fired = true;
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = bi.domain,
            .kind = sim::LpDomainEventKind::kCrossDomainViolation,
            .switch_name = dit->second.controlling_switch,
            .detail = fmt::format("isolation '{}' control signal '{}' is X/Z while domain '{}' "
                                  "is non-NORMAL",
                                  bi.def.name, bi.def.isolation_signal, bi.domain),
            .affected_signals = bi.target_signals,
            .affected_paths = {},
        });
      }
    } else {
      bi.ctrl_unknown_viol_fired = false;
    }
    std::string iso_net = bi.def.isolation_power_net;
    if (iso_net.empty() && !bi.def.isolation_supply_set.empty()) {
      if (const auto sit = intent_.supply_sets.find(bi.def.isolation_supply_set);
          sit != intent_.supply_sets.end()) {
        iso_net = sit->second.power_net;
      }
    }
    if (iso_net.empty() && bi.def.has_explicit_location &&
        bi.def.location == sc_lp::location_e::SELF) {
      if (const auto dit = domains_.find(bi.domain); dit != domains_.end()) {
        iso_net = dit->second.primary_power_net;
      }
    }
    if (!iso_net.empty()) {
      const auto isup = GetSupplyImpl(iso_net);
      if (isup.state != sc_lp::supply_state_e::FULL_ON &&
          isup.state != sc_lp::supply_state_e::PARTIAL_ON) {
        active = false;
      }
    }

    if (!dom_iso_seen[bi.domain]) {
      dom_iso_seen[bi.domain] = true;
      dom_iso_conj[bi.domain] = active;
    } else {
      dom_iso_conj[bi.domain] = dom_iso_conj[bi.domain] && active;
    }
    if (const auto dit = domains_.find(bi.domain); dit != domains_.end()) {
      dit->second.iso_asserted = dom_iso_conj[bi.domain];
    }

    if (active != bi.last_active) {
      bi.last_active = active;
      std::vector<SignalId> affected;
      std::vector<std::string> affected_paths;
      for (SignalId sid : bi.target_signals) {
        if (!sid.IsValid() || sid.Index() >= bound_signals_.size()) {
          continue;
        }
        BoundSignal& bs = bound_signals_[sid.Index()];
        if (active) {
          Logic4 clamp = Logic4::Zero(bs.width, bs.is_signed);
          if (bi.clamp_any) {
            clamp = Logic4::Zero(bs.width, bs.is_signed);
          } else {
            switch (bi.def.clamp_value) {
              case sc_lp::clamp_value_e::ZERO:
                clamp = Logic4::Zero(bs.width, bs.is_signed);
                break;
              case sc_lp::clamp_value_e::ONE:
                clamp = MakeAllOnes(bs.width, bs.is_signed);
                break;
              case sc_lp::clamp_value_e::HIGH_Z:
                clamp = Logic4::AllZ(bs.width, bs.is_signed);
                break;
              case sc_lp::clamp_value_e::LATCH: {
                const Logic4 latched =
                    state.ReadEffective(sid).value_or(Logic4::Zero(bs.width, bs.is_signed));
                bi.latched_values.insert_or_assign(sid.raw, latched);
                clamp = latched;
                break;
              }
            }
          }
          bs.iso_clamped = true;
          bs.ls_corrupt_forced = false;
          const auto res = state.Force(sid, clamp);
          if (res.has_value() && *res) {
            RecordChanged(sid, changed);
          }
        } else {
          bs.iso_clamped = false;
          bs.ls_corrupt_forced = false;
          const auto res = state.Release(sid);
          if (res.has_value() && *res) {
            RecordChanged(sid, changed);
          }
        }
        affected.push_back(sid);
        affected_paths.push_back(bs.hier_path);
      }
      if (!active) {
        if (const auto dit = domains_.find(bi.domain);
            dit != domains_.end() && dit->second.simstate != sc_lp::simstate_e::NORMAL) {
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = bi.domain,
              .kind = sim::LpDomainEventKind::kCrossDomainViolation,
              .switch_name = dit->second.controlling_switch,
              .detail = fmt::format(
                  "isolation sequence violation: isolation '{}' deasserted while domain '{}' "
                  "is still non-NORMAL ({})",
                  bi.def.name, bi.domain, sc_lp::to_cstr(dit->second.simstate)),
              .affected_signals = affected,
              .affected_paths = affected_paths,
          });
        }
      }
      EmitEvent(sim::PowerDomainEvent{
          .time = time,
          .delta = delta,
          .domain = bi.domain,
          .kind =
              active ? sim::LpDomainEventKind::kIsoAssert : sim::LpDomainEventKind::kIsoDeassert,
          .switch_name = {},
          .detail = fmt::format("isolation '{}' {} on domain '{}'", bi.def.name,
                                active ? "asserted" : "deasserted", bi.domain),
          .affected_signals = std::move(affected),
          .affected_paths = std::move(affected_paths),
      });
    }
  }
}

void SvppLpEngine::EvaluateRetentions(
    uint64_t time, uint32_t delta, const StateBuffer& state,
    const std::unordered_map<std::string, bool>& logic_vars,
    const std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates) {
  auto is_sense_active = [](bool val, sc_lp::signal_sense_e s) noexcept {
    return (s == sc_lp::signal_sense_e::LOW || s == sc_lp::signal_sense_e::NEGEDGE) ? !val : val;
  };
  auto trigger_edge = [](bool cur, bool prev, sc_lp::signal_sense_e sense,
                         bool first_sample) noexcept -> bool {
    switch (sense) {
      case sc_lp::signal_sense_e::HIGH:
      case sc_lp::signal_sense_e::POSEDGE:
        return !first_sample && cur && !prev;
      case sc_lp::signal_sense_e::LOW:
      case sc_lp::signal_sense_e::NEGEDGE:
        return !first_sample && !cur && prev;
    }
    return false;
  };

  auto min_retention_floor_uv = [&](const std::string& net, sc_lp::supply_state_e st) -> int32_t {
    if (net.empty() ||
        (st != sc_lp::supply_state_e::PARTIAL_ON && st != sc_lp::supply_state_e::FULL_ON)) {
      return 0;
    }
    int32_t min_matching = 0;
    int32_t min_any_on = 0;
    auto inspect_port = [&](const std::string& pname) {
      const auto pit = intent_.supply_ports.find(pname);
      if (pit == intent_.supply_ports.end()) {
        return;
      }
      for (const auto& [_, ps] : pit->second.states) {
        if (ps.state == sc_lp::supply_state_e::OFF || ps.min_voltage_uv <= 0) {
          continue;
        }
        if (min_any_on == 0 || ps.min_voltage_uv < min_any_on) {
          min_any_on = ps.min_voltage_uv;
        }
        if (ps.state == st && (min_matching == 0 || ps.min_voltage_uv < min_matching)) {
          min_matching = ps.min_voltage_uv;
        }
      }
    };
    inspect_port(net);
    for (const auto& conn : intent_.connections) {
      if (conn.net_name == net) {
        for (const std::string& p : conn.port_names) {
          inspect_port(p);
        }
      }
    }
    return (min_matching > 0) ? min_matching : min_any_on;
  };

  for (BoundRet& br : retentions_) {
    RuntimeDomain& dom = domains_.at(br.domain);
    std::string ret_net = br.def.retention_power_net;
    if (ret_net.empty() && !br.def.retention_supply_set.empty()) {
      if (const auto sit = intent_.supply_sets.find(br.def.retention_supply_set);
          sit != intent_.supply_sets.end()) {
        ret_net = sit->second.power_net;
      }
    }
    const auto ret_sup = ret_net.empty() ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000)
                                         : GetSupplyImpl(ret_net);
    const bool ret_state_on = (ret_sup.state == sc_lp::supply_state_e::FULL_ON ||
                               ret_sup.state == sc_lp::supply_state_e::PARTIAL_ON);
    const int32_t min_floor_uv = min_retention_floor_uv(ret_net, ret_sup.state);
    const bool ret_brownout =
        (ret_state_on && min_floor_uv > 0 && ret_sup.voltage_uv < min_floor_uv);
    const bool ret_supply_ok = (ret_state_on && ret_sup.voltage_uv > 0 && !ret_brownout);

    auto corrupt_retained_regs = [&](uint64_t salt, std::string detail) {
      std::vector<SignalId> affected;
      std::vector<std::string> paths;
      for (size_t idx : br.bound_sig_indices) {
        BoundSignal& bs = bound_signals_[idx];
        const uint64_t s = options_.seed ^ base::Fnv1a64(bs.hier_path) ^ salt;
        if (bs.retained_shadow != nullptr) {
          *bs.retained_shadow = ComputeCorruptValue(*bs.retained_shadow, bs.width, bs.is_signed,
                                                    bs.four_state, options_.corrupt_policy, s);
        }
        if (bs.ops.corrupt_fn) {
          bs.ops.corrupt_fn(ToSclpPolicy(options_.corrupt_policy), s);
          if (live_state_ != nullptr) {
            if (const auto after = live_state_->ReadDriven(bs.id); after.has_value()) {
              bs.last_corrupted_val = *after;
            }
          }
        }
        affected.push_back(bs.id);
        paths.push_back(bs.hier_path);
      }
      EmitEvent(sim::PowerDomainEvent{
          .time = time,
          .delta = delta,
          .domain = dom.name,
          .kind = sim::LpDomainEventKind::kRetentionHazard,
          .switch_name = dom.controlling_switch,
          .detail = std::move(detail),
          .affected_signals = std::move(affected),
          .affected_paths = std::move(paths),
      });
    };

    if (ret_brownout) {
      if (dom.retention_valid && !br.brownout_hazard_fired) {
        br.brownout_hazard_fired = true;
        dom.retention_valid = false;
        dom.awaiting_restore = false;
        corrupt_retained_regs(
            0xB80AE007ULL,
            fmt::format("retention supply '{}' brownout ({} mV < {} mV) on domain '{}'", ret_net,
                        ret_sup.voltage_uv / 1000, min_floor_uv / 1000, dom.name));
      }
      dom.retention_valid = false;
    } else if (!ret_supply_ok) {
      br.brownout_hazard_fired = false;
      if ((dom.retention_valid || dom.awaiting_restore) && !br.ret_supply_off_hazard_fired) {
        br.ret_supply_off_hazard_fired = true;
        dom.retention_valid = false;
        dom.awaiting_restore = false;
        corrupt_retained_regs(
            0x9E70FF01ULL, fmt::format("retention supply '{}' dropped {} on domain '{}'", ret_net,
                                       sc_lp::to_cstr(ret_sup.state), dom.name));
      }
      dom.retention_valid = false;
    } else {
      br.brownout_hazard_fired = false;
      br.ret_supply_off_hazard_fired = false;
    }

    const sc_lp::simstate_e next_dom_st = next_simstates.at(dom.name);
    std::unordered_map<std::string, bool> cond_map = logic_vars;
    for (const auto& [ck, csig] : br.cond_vars) {
      cond_map[ck] = ReadBoolSignal(csig, state);
    }
    const bool ret_cond_ok = br.def.retention_condition.empty() ||
                             BoolExprEval(br.def.retention_condition, cond_map).Eval();

    if (dom.retention_valid && (next_dom_st != sc_lp::simstate_e::NORMAL || dom.awaiting_restore) &&
        !ret_cond_ok) {
      if (!br.ret_cond_hazard_fired) {
        br.ret_cond_hazard_fired = true;
        dom.retention_valid = false;
        dom.awaiting_restore = false;
        corrupt_retained_regs(0xC04DFA11ULL,
                              fmt::format("retention condition '{}' violated on domain '{}'",
                                          br.def.retention_condition, dom.name));
      }
    } else if (ret_cond_ok || (next_dom_st == sc_lp::simstate_e::NORMAL && !dom.awaiting_restore)) {
      br.ret_cond_hazard_fired = false;
    }

    if (br.def.use_retention_as_primary && !br.save_sig.IsValid() && !br.restore_sig.IsValid()) {
      const sc_lp::simstate_e prev_st = dom.simstate;
      if (prev_st == sc_lp::simstate_e::NORMAL && next_dom_st != sc_lp::simstate_e::NORMAL &&
          ret_supply_ok) {
        if (!ret_cond_ok) {
          dom.retention_valid = false;
          corrupt_retained_regs(
              0xC04DFA12ULL,
              fmt::format("retention condition violated on sleep entry '{}'", dom.name));
        } else {
          for (size_t idx : br.bound_sig_indices) {
            if (bound_signals_[idx].ops.save_fn) {
              bound_signals_[idx].ops.save_fn();
            }
          }
          dom.retention_valid = true;
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = dom.name,
              .kind = sim::LpDomainEventKind::kRetentionSave,
              .switch_name = dom.controlling_switch,
              .detail = fmt::format("automatic retention save on domain '{}'", dom.name),
              .affected_signals = {},
              .affected_paths = {},
          });
        }
      } else if (prev_st != sc_lp::simstate_e::NORMAL && next_dom_st == sc_lp::simstate_e::NORMAL &&
                 ret_supply_ok && dom.retention_valid) {
        for (size_t idx : br.bound_sig_indices) {
          if (bound_signals_[idx].ops.restore_fn) {
            bound_signals_[idx].ops.restore_fn();
          }
        }
        dom.awaiting_restore = false;
        dom.restored_ok = true;
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dom.name,
            .kind = sim::LpDomainEventKind::kRetentionRestore,
            .switch_name = dom.controlling_switch,
            .detail = fmt::format("automatic retention restore on domain '{}'", dom.name),
            .affected_signals = {},
            .affected_paths = {},
        });
      }
      continue;
    }

    const bool cur_save = ReadBoolSignal(br.save_sig, state);
    const bool cur_restore = ReadBoolSignal(br.restore_sig, state);
    const bool save_active_lvl =
        br.save_sig.IsValid() && is_sense_active(cur_save, br.def.save_sense);
    const bool rest_active_lvl =
        br.restore_sig.IsValid() && is_sense_active(cur_restore, br.def.restore_sense);
    const bool save_cond_ok =
        br.def.save_condition.empty() || BoolExprEval(br.def.save_condition, cond_map).Eval();
    const bool rest_cond_ok =
        br.def.restore_condition.empty() || BoolExprEval(br.def.restore_condition, cond_map).Eval();

    if (br.initialized && save_active_lvl && rest_active_lvl) {
      if (!br.sim_sr_hazard_fired) {
        br.sim_sr_hazard_fired = true;
        dom.retention_valid = false;
        corrupt_retained_regs(
            0x5A7E5E5ULL,
            fmt::format("simultaneous retention save and restore on domain '{}'", dom.name));
      }
      br.prev_save = cur_save;
      br.prev_restore = cur_restore;
      continue;
    }
    br.sim_sr_hazard_fired = false;

    const bool save_edge = br.save_sig.IsValid() &&
                           trigger_edge(cur_save, br.prev_save, br.def.save_sense, !br.initialized);
    const bool rest_edge =
        br.restore_sig.IsValid() &&
        trigger_edge(cur_restore, br.prev_restore, br.def.restore_sense, !br.initialized);
    br.prev_save = cur_save;
    br.prev_restore = cur_restore;
    br.initialized = true;

    if (save_edge) {
      if (!save_cond_ok) {
        dom.retention_valid = false;
        corrupt_retained_regs(0x5A7EC04DULL,
                              fmt::format("retention save condition '{}' violated on domain '{}'",
                                          br.def.save_condition, dom.name));
      } else if (dom.simstate != sc_lp::simstate_e::NORMAL ||
                 next_dom_st != sc_lp::simstate_e::NORMAL || !ret_supply_ok) {
        dom.retention_valid = false;
        corrupt_retained_regs(
            0x5A7E0FFULL,
            fmt::format("retention save triggered while primary/retention supply OFF on '{}'",
                        dom.name));
      } else {
        std::vector<SignalId> affected;
        std::vector<std::string> paths;
        for (size_t idx : br.bound_sig_indices) {
          if (bound_signals_[idx].ops.save_fn) {
            bound_signals_[idx].ops.save_fn();
          }
          affected.push_back(bound_signals_[idx].id);
          paths.push_back(bound_signals_[idx].hier_path);
        }
        dom.retention_valid = true;
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dom.name,
            .kind = sim::LpDomainEventKind::kRetentionSave,
            .switch_name = dom.controlling_switch,
            .detail = fmt::format("retention save '{}' on domain '{}'", br.def.name, dom.name),
            .affected_signals = std::move(affected),
            .affected_paths = std::move(paths),
        });
      }
    }

    if (rest_edge) {
      if (!rest_cond_ok) {
        dom.retention_valid = false;
        corrupt_retained_regs(
            0x9E57C04DULL, fmt::format("retention restore condition '{}' violated on domain '{}'",
                                       br.def.restore_condition, dom.name));
      } else if (next_dom_st != sc_lp::simstate_e::NORMAL || !dom.retention_valid ||
                 !ret_supply_ok) {
        dom.retention_valid = false;
        corrupt_retained_regs(
            0x9E5709EULL,
            fmt::format("retention restore triggered while primary OFF or without valid saved "
                        "state on '{}'",
                        dom.name));
      } else {
        std::vector<SignalId> affected;
        std::vector<std::string> paths;
        for (size_t idx : br.bound_sig_indices) {
          if (bound_signals_[idx].ops.restore_fn) {
            bound_signals_[idx].ops.restore_fn();
          }
          bound_signals_[idx].last_corrupted_val.reset();
          affected.push_back(bound_signals_[idx].id);
          paths.push_back(bound_signals_[idx].hier_path);
        }
        dom.awaiting_restore = false;
        dom.restored_ok = true;
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dom.name,
            .kind = sim::LpDomainEventKind::kRetentionRestore,
            .switch_name = dom.controlling_switch,
            .detail = fmt::format("retention restore '{}' on domain '{}'", br.def.name, dom.name),
            .affected_signals = std::move(affected),
            .affected_paths = std::move(paths),
        });
      }
    }
  }
}

}  // namespace svpp::lp::detail
