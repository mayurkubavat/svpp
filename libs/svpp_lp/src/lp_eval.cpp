// =============================================================================
// libs/svpp_lp/src/lp_eval.cpp — Post-Delta, Pre-Timestep & Switch Evaluation
// =============================================================================
//
// Implements the core simulation lifecycle hooks for `SvppLpEngine`:
//   * `OnPostDeltaImpl`: evaluates power switches, isolation clamps, power
//     states, retentions, simstate transitions, SRAM arrays, delta-cycle
//     level-shifter corruptions, and bound checkers.
//   * `OnPreTimestepImpl`: runs quiescent PST legality (`CheckPsts`), domain &
//     supply-set `-illegal` / transition legality (`CheckPowerStateLegality`),
//     quiescent cross-domain violation reporting, `kJitter` re-scrambling, and
//     SRAM write-disturb checks.
//   * `NextWakeupTime`: exposes the earliest pending power-switch `-ack_delay`
//     completion time (scaled by simulator timescale precision) so `Kernel`
//     schedules a wakeup even when RTL is otherwise idle.
//   * `OnPostStopImpl`: finalizes quiescent checks and emits XML-escaped UCIS
//     coverage XML (`svpp::base::EscapeXml`).
// =============================================================================

/// @file lp_eval.cpp
/// @brief `SvppLpEngine` delta/timestep/stop hooks, switch ack wakeup
///        scheduling, supply switch solving, and power-state evaluation.

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

uint64_t SvppLpEngine::NsToSimTicks(double delay_ns) const noexcept {
  if (delay_ns <= 0.0 || !std::isfinite(delay_ns)) {
    return 0u;
  }
  // 1 ns = 10^-9 s; one simulator precision tick = 10^(timescale_prec_exp_) s.
  const int32_t exp_diff = -9 - timescale_prec_exp_;
  double ticks_d = 0.0;
  if (exp_diff >= 0) {
    ticks_d = delay_ns * static_cast<double>(ir::TimescaleInfo::Pow10(exp_diff));
  } else {
    ticks_d = delay_ns / static_cast<double>(ir::TimescaleInfo::Pow10(-exp_diff));
  }
  if (ticks_d <= 0.0) {
    return 0u;
  }
  constexpr double kMaxTicks = 1.8e19;  // safely below uint64_t::max()
  if (ticks_d >= kMaxTicks) {
    return std::numeric_limits<uint64_t>::max();
  }
  return static_cast<uint64_t>(std::llround(ticks_d));
}

std::optional<uint64_t> SvppLpEngine::NextWakeupTime() const noexcept {
  if (!enabled_ || !elaborated_ || options_.use_global_simcontext) {
    return std::nullopt;
  }
  std::optional<uint64_t> earliest;
  for (const BoundSwitch& sw : switches_) {
    for (const BoundAck& ba : sw.acks) {
      if (!ba.pending_rise) {
        continue;
      }
      if (!earliest.has_value() || ba.rise_ready_time < *earliest) {
        earliest = ba.rise_ready_time;
      }
    }
  }
  return earliest;
}

Status SvppLpEngine::OnPostDeltaImpl(uint64_t time, uint32_t delta, StateBuffer& state,
                                     std::vector<SignalId>& changed) {
  if (!enabled_ || !elaborated_) {
    return OkStatus();
  }
  live_state_ = &state;
  active_changed_ = &changed;
  last_time_ = time;
  last_delta_ = delta;

  if (options_.use_global_simcontext) {
    {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      sc_lp::sclp_simcontext::instance().evaluate_power_network();
    }
    active_changed_ = nullptr;
    return OkStatus();
  }

  // --- Standalone SV UPF 3.1 Evaluation ---
  SolveSupplySwitches(time, state, changed);
  EvaluateIsolations(time, delta, state, changed);

  std::unordered_map<std::string, bool> logic_vars;
  std::unordered_map<std::string, sc_lp::simstate_e> next_simstates;
  EvaluatePowerStates(state, logic_vars, next_simstates);
  EvaluateRetentions(time, delta, state, logic_vars, next_simstates);
  ApplySimstateTransitions(time, delta, next_simstates);
  CheckDualRailSrams(time, delta);
  // Apply/release level-shifter signal forces in delta loop without flagging transient
  // intermediate delta states; quiescent violation events are emitted in `OnPreTimestepImpl`.
  EvaluateCrossDomainChecks(time, delta, state, changed, /*emit_violations=*/false);
  EvaluateBoundCheckers(time, delta, state);

  active_changed_ = nullptr;
  return OkStatus();
}

Status SvppLpEngine::OnPreTimestepImpl(uint64_t time, StateBuffer& state,
                                       std::vector<SignalId>& changed) {
  if (!enabled_ || !elaborated_) {
    return OkStatus();
  }
  live_state_ = &state;
  active_changed_ = &changed;
  last_time_ = time;

  if (options_.use_global_simcontext) {
    std::scoped_lock<std::mutex> lock(LpGlobalMutex());
    sc_lp::sclp_simcontext::instance().evaluate_power_network();
    active_changed_ = nullptr;
    return OkStatus();
  }

  // 1. Evaluate quiescent PST tables, domain/supply-set legality & cross-domain checks.
  CheckPsts(time);
  CheckPowerStateLegality(time, last_delta_);
  EvaluateCrossDomainChecks(time, last_delta_, state, changed, /*emit_violations=*/true);
  EvaluateBoundCheckers(time, last_delta_, state);

  // 2. Re-scramble `CORRUPT` domain registers on each timestep under `kJitter`.
  if (options_.corrupt_policy == sim::LpCorruptPolicy::kJitter) {
    for (auto& [dname, dom] : domains_) {
      if (dom.simstate != sc_lp::simstate_e::CORRUPT) {
        continue;
      }
      ++dom.jitter_step;
      const uint64_t j_salt = dom.jitter_step * 0x9e3779b97f4a7c15ULL;
      for (BoundSignal& bs : bound_signals_) {
        if (bs.is_sequential && bs.domain == dname && SignalAllowsCorruption(bs) &&
            bs.ops.corrupt_fn) {
          bs.ops.corrupt_fn(
              sc_lp::corrupt_policy_e::CORRUPT_JITTER,
              options_.seed ^ base::Fnv1a64(bs.hier_path) ^ dom.collapse_epoch ^ j_salt);
          if (live_state_ != nullptr) {
            if (const auto after = live_state_->ReadDriven(bs.id); after.has_value()) {
              bs.last_corrupted_val = *after;
            }
          }
        }
      }
    }
  }

  // 3. Re-check dual-rail SRAM write-disturb before advancing time.
  CheckDualRailSrams(time, last_delta_);

  active_changed_ = nullptr;
  return OkStatus();
}

Status SvppLpEngine::OnPostStopImpl(StateBuffer& state) {
  if (!enabled_) {
    return OkStatus();
  }
  if (!options_.use_global_simcontext && elaborated_) {
    live_state_ = &state;
    std::vector<SignalId> stop_changed;
    active_changed_ = &stop_changed;
    CheckPsts(last_time_);
    CheckPowerStateLegality(last_time_, last_delta_);
    EvaluateCrossDomainChecks(last_time_, last_delta_, state, stop_changed,
                              /*emit_violations=*/true);
    active_changed_ = nullptr;
  }
  if (options_.ucis_out.empty()) {
    return OkStatus();
  }
  std::ofstream out(options_.ucis_out);
  if (!out.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to open --lp-ucis '{}'", options_.ucis_out.string())));
  }
  out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      << "<UCIS xmlns:ucis=\"http://www.w3.org/2001/XMLSchema-instance\" ucisVersion=\"1.0\">\n"
      << "  <instanceCoverages name=\"svpp_lp\">\n";
  for (const auto& [pname, rp] : psts_) {
    out << "    <covergroupCoverage name=\"cg_pst_" << base::EscapeXml(pname) << "\">\n"
        << "      <coverpoint name=\"cp_pst_state\">\n";
    for (const std::string& st : rp.legal_states) {
      const uint64_t hits = rp.hit_states.contains(st) ? 1u : 0u;
      out << "        <bin name=\"" << base::EscapeXml(st) << "\" count=\"" << hits << "\"/>\n";
    }
    out << "      </coverpoint>\n"
        << "      <coverpoint name=\"cp_pst_transition\">\n";
    for (const std::string& tr : rp.hit_transitions) {
      out << "        <bin name=\"" << base::EscapeXml(tr) << "\" count=\"1\"/>\n";
    }
    out << "      </coverpoint>\n"
        << "    </covergroupCoverage>\n";
  }
  out << "  </instanceCoverages>\n</UCIS>\n";
  return OkStatus();
}

void SvppLpEngine::SolveSupplySwitches(uint64_t time, const StateBuffer& state,
                                       std::vector<SignalId>& changed) {
  for (size_t iter = 0; iter < switches_.size() + 1u; ++iter) {
    bool any_changed = false;
    std::unordered_map<std::string, std::vector<sc_lp::supply_net_type>> net_drivers;

    for (BoundSwitch& sw : switches_) {
      std::unordered_map<std::string, bool> vars;
      for (const auto& [cname, csig] : sw.ctrls) {
        vars[cname] = ReadBoolSignal(csig, state);
      }

      bool has_err = false;
      for (const auto& es : sw.def.error_states) {
        if (BoolExprEval(es.boolean_expr, vars).Eval()) {
          has_err = true;
          break;
        }
      }
      bool any_off = false;
      for (const auto& os : sw.def.off_states) {
        if (BoolExprEval(os.boolean_expr, vars).Eval()) {
          any_off = true;
          break;
        }
      }

      auto find_in_net = [&](const std::string& in_port_name) -> std::string {
        for (const auto& [pn, nn] : sw.def.input_supply_ports) {
          if (pn == in_port_name) {
            return nn;
          }
        }
        return sw.def.input_supply_ports.empty() ? sw.def.input_supply_port.second
                                                 : sw.def.input_supply_ports.front().second;
      };

      std::vector<std::string> active_in_nets;
      for (const auto& ons : sw.def.on_states) {
        if (BoolExprEval(ons.boolean_expr, vars).Eval()) {
          const std::string net = find_in_net(ons.input_supply_port);
          if (std::ranges::find(active_in_nets, net) == active_in_nets.end()) {
            active_in_nets.push_back(net);
          }
        }
      }
      std::vector<std::string> partial_in_nets;
      for (const auto& ps : sw.def.on_partial_states) {
        if (BoolExprEval(ps.boolean_expr, vars).Eval()) {
          const std::string net = find_in_net(ps.input_supply_port);
          if (std::ranges::find(partial_in_nets, net) == partial_in_nets.end()) {
            partial_in_nets.push_back(net);
          }
        }
      }

      const bool any_on = !active_in_nets.empty();
      const bool any_partial = !partial_in_nets.empty();
      const bool contention = (active_in_nets.size() > 1u) || (any_on && any_partial) ||
                              ((any_on || any_partial) && any_off);

      sc_lp::supply_net_type next_out = MakeSupplyNet(sc_lp::supply_state_e::OFF, 0);
      if (has_err || contention) {
        next_out = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
        sw.fault_latched = true;
      } else {
        sw.fault_latched = false;
        if (any_on) {
          const auto in_val = GetSupplyImpl(active_in_nets.front());
          if (in_val.state == sc_lp::supply_state_e::FULL_ON ||
              in_val.state == sc_lp::supply_state_e::PARTIAL_ON) {
            next_out = in_val;
          } else if (in_val.state == sc_lp::supply_state_e::UNDETERMINED) {
            next_out = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
          }
        } else if (any_partial) {
          const auto in_val = GetSupplyImpl(partial_in_nets.front());
          if (in_val.state == sc_lp::supply_state_e::FULL_ON ||
              in_val.state == sc_lp::supply_state_e::PARTIAL_ON) {
            next_out = MakeSupplyNet(sc_lp::supply_state_e::PARTIAL_ON, in_val.voltage_uv);
          }
        } else if (!sw.def.off_states.empty() && !any_off) {
          next_out = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
        }
      }

      const std::string& out_net = sw.def.output_supply_port.second;
      if (!out_net.empty()) {
        net_drivers[out_net].push_back(next_out);
        net_values_[sw.def.name + "/" + sw.def.output_supply_port.first] = next_out;
      }

      const bool sw_ready = (next_out.state == sc_lp::supply_state_e::FULL_ON ||
                             next_out.state == sc_lp::supply_state_e::PARTIAL_ON);
      for (BoundAck& ba : sw.acks) {
        bool next_ack = ba.actual_high;
        if (!ba.initialized || ba.delay_ns <= 0.0) {
          ba.target_high = sw_ready;
          ba.pending_rise = false;
          next_ack = sw_ready;
        } else if (!sw_ready) {
          ba.target_high = false;
          ba.pending_rise = false;
          next_ack = false;
        } else {
          if (!ba.target_high) {
            ba.target_high = true;
            ba.pending_rise = true;
            const uint64_t delay_ticks = NsToSimTicks(ba.delay_ns);
            ba.rise_ready_time = (delay_ticks > std::numeric_limits<uint64_t>::max() - time)
                                     ? std::numeric_limits<uint64_t>::max()
                                     : (time + delay_ticks);
          }
          if (ba.pending_rise && time >= ba.rise_ready_time) {
            ba.pending_rise = false;
            next_ack = true;
          }
        }
        if (!ba.initialized || ba.actual_high != next_ack) {
          ba.initialized = true;
          ba.actual_high = next_ack;
          if (ba.ack_sig.IsValid() && ba.ack_sig.Index() < bound_signals_.size()) {
            const auto& bs = bound_signals_[ba.ack_sig.Index()];
            if (bs.ops.write_bool_fn) {
              bs.ops.write_bool_fn(next_ack);
            }
            RecordChanged(ba.ack_sig, changed);
          }
        }
      }
    }

    for (const auto& [out_net, drvs] : net_drivers) {
      sc_lp::supply_resolve_e res_mode = sc_lp::supply_resolve_e::UNRESOLVED;
      if (const auto nit = intent_.supply_nets.find(out_net); nit != intent_.supply_nets.end()) {
        res_mode = nit->second.resolve;
      }
      sc_lp::supply_net_type resolved = MakeSupplyNet(sc_lp::supply_state_e::OFF, 0);
      if (drvs.size() == 1u) {
        resolved = drvs.front();
      } else {
        std::vector<sc_lp::supply_net_type> active_drvs;
        bool any_undet = false;
        for (const auto& d : drvs) {
          if (d.state == sc_lp::supply_state_e::UNDETERMINED) {
            any_undet = true;
          } else if (d.state != sc_lp::supply_state_e::OFF) {
            active_drvs.push_back(d);
          }
        }
        if (any_undet) {
          resolved = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
        } else if (active_drvs.empty()) {
          resolved = MakeSupplyNet(sc_lp::supply_state_e::OFF, 0);
        } else if (active_drvs.size() == 1u) {
          resolved = active_drvs.front();
        } else if (res_mode == sc_lp::supply_resolve_e::PARALLEL) {
          resolved = active_drvs.front();
          for (size_t k = 1u; k < active_drvs.size(); ++k) {
            if (active_drvs[k].state != resolved.state ||
                std::abs(active_drvs[k].voltage_uv - resolved.voltage_uv) > 1'000) {
              resolved = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
              break;
            }
          }
        } else {
          resolved = MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
        }
      }

      if (net_values_[out_net] != resolved) {
        net_values_[out_net] = resolved;
        for (const auto& conn : intent_.connections) {
          if (conn.net_name == out_net) {
            for (const std::string& p : conn.port_names) {
              net_values_[p] = resolved;
            }
          }
        }
        any_changed = true;
      }
    }
    if (!any_changed) {
      break;
    }
  }
}

void SvppLpEngine::EvaluatePowerStates(
    const StateBuffer& state, std::unordered_map<std::string, bool>& logic_vars_out,
    std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates_out) {
  logic_vars_out.clear();
  next_simstates_out.clear();
  for (const BoundSwitch& sw : switches_) {
    for (const auto& [cn, cs] : sw.ctrls) {
      logic_vars_out[cn] = ReadBoolSignal(cs, state);
    }
  }
  for (const BoundIso& bi : isolations_) {
    if (!bi.def.isolation_signal.empty() && bi.ctrl_sig.IsValid()) {
      logic_vars_out[bi.def.isolation_signal] = ReadBoolSignal(bi.ctrl_sig, state);
    }
  }

  for (const auto& [ss_name, ss_def] : intent_.supply_sets) {
    active_ss_states_[ss_name].clear();
    for (const auto& [st_name, entry] : ss_def.states) {
      auto sup_lookup = [&](const std::string& tok) -> sc_lp::supply_net_type {
        if (tok == "power") {
          return GetSupplyImpl(ss_def.power_net);
        }
        if (tok == "ground") {
          return ss_def.ground_net.empty() ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 0)
                                           : GetSupplyImpl(ss_def.ground_net);
        }
        return GetSupplyImpl(tok);
      };
      auto st_lookup = [&](const std::string& tok) -> std::string {
        const auto it = active_ss_states_.find(tok);
        return (it != active_ss_states_.end()) ? it->second : std::string{};
      };
      bool ok = true;
      if (!entry.supply_expr.empty()) {
        ok = SupplyExprEval(entry.supply_expr, sup_lookup, st_lookup).Eval();
      }
      if (ok && !entry.logic_expr.empty()) {
        ok = BoolExprEval(entry.logic_expr, logic_vars_out).Eval();
      }
      if (ok) {
        active_ss_states_[ss_name] = st_name;
        break;
      }
    }
  }

  for (auto& [dname, dom] : domains_) {
    const auto& ddef = intent_.domains.at(dname);
    sc_lp::supply_net_type pwr = MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000);
    if (!dom.primary_power_net.empty()) {
      pwr = GetSupplyImpl(dom.primary_power_net);
    }
    bool gnd_ok = true;
    if (!dom.primary_ground_net.empty()) {
      const auto gnd = GetSupplyImpl(dom.primary_ground_net);
      gnd_ok = (gnd.state == sc_lp::supply_state_e::FULL_ON && gnd.voltage_uv == 0);
    }
    sc_lp::simstate_e next_st = sc_lp::simstate_e::NORMAL;
    if (!gnd_ok || pwr.state == sc_lp::supply_state_e::OFF ||
        pwr.state == sc_lp::supply_state_e::UNDETERMINED || pwr.voltage_uv <= 0) {
      next_st = sc_lp::simstate_e::CORRUPT;
    } else if (pwr.state == sc_lp::supply_state_e::PARTIAL_ON) {
      next_st = sc_lp::simstate_e::CORRUPT_STATE_ON_CHANGE;
    }

    const std::map<std::string, sc_lp::upf_power_state_entry>* state_map = &ddef.states;
    if (state_map->empty() && !dom.primary_supply_set.empty() &&
        intent_.supply_sets.contains(dom.primary_supply_set)) {
      state_map = &intent_.supply_sets.at(dom.primary_supply_set).states;
    }
    dom.active_power_state.clear();
    for (const auto& [st_name, entry] : *state_map) {
      auto sup_lookup = [&](const std::string& tok) -> sc_lp::supply_net_type {
        if (tok == "power" || tok == "primary.power") {
          return pwr;
        }
        if (tok == "ground" || tok == "primary.ground") {
          return dom.primary_ground_net.empty() ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 0)
                                                : GetSupplyImpl(dom.primary_ground_net);
        }
        if (intent_.supply_sets.contains(tok)) {
          return GetSupplyImpl(intent_.supply_sets.at(tok).power_net);
        }
        return GetSupplyImpl(tok);
      };
      auto st_lookup = [&](const std::string& tok) -> std::string {
        if (tok == "primary" && !dom.primary_supply_set.empty()) {
          return active_ss_states_[dom.primary_supply_set];
        }
        if (const auto it = active_ss_states_.find(tok); it != active_ss_states_.end()) {
          return it->second;
        }
        if (const auto dit = domains_.find(tok); dit != domains_.end()) {
          return dit->second.active_power_state;
        }
        return {};
      };
      bool ok = true;
      if (!entry.supply_expr.empty()) {
        ok = SupplyExprEval(entry.supply_expr, sup_lookup, st_lookup).Eval();
      }
      if (ok && !entry.logic_expr.empty()) {
        ok = BoolExprEval(entry.logic_expr, logic_vars_out).Eval();
      }
      if (ok) {
        dom.active_power_state = st_name;
        if (entry.has_explicit_simstate) {
          next_st = entry.simstate;
        }
        break;
      }
    }
    if (!dom.simstate_behavior_enabled) {
      next_st = sc_lp::simstate_e::NORMAL;
    }
    next_simstates_out[dname] = next_st;
  }
}

}  // namespace svpp::lp::detail
