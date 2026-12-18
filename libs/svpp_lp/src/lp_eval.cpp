#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <fstream>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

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
  EvaluateCrossDomainChecks(time, delta, state, changed);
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

  // 1. Evaluate quiescent PST tables, transitions & cross-domain legality checks.
  CheckPsts(time);
  EvaluateCrossDomainChecks(time, last_delta_, state, changed);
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
          bs.ops.corrupt_fn(sc_lp::corrupt_policy_e::CORRUPT_JITTER,
                            options_.seed ^ Fnv1a64(bs.hier_path) ^ dom.collapse_epoch ^ j_salt);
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
    EvaluateCrossDomainChecks(last_time_, last_delta_, state, stop_changed);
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
    out << "    <covergroupCoverage name=\"cg_pst_" << pname << "\">\n"
        << "      <coverpoint name=\"cp_pst_state\">\n";
    for (const std::string& st : rp.legal_states) {
      const uint64_t hits = rp.hit_states.contains(st) ? 1u : 0u;
      out << "        <bin name=\"" << st << "\" count=\"" << hits << "\"/>\n";
    }
    out << "      </coverpoint>\n"
        << "      <coverpoint name=\"cp_pst_transition\">\n";
    for (const std::string& tr : rp.hit_transitions) {
      out << "        <bin name=\"" << tr << "\" count=\"1\"/>\n";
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
            ba.rise_ready_time = time + static_cast<uint64_t>(std::llround(ba.delay_ns));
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

void SvppLpEngine::ApplySimstateTransitions(
    uint64_t time, uint32_t delta,
    const std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates) {
  for (auto& [dname, dom] : domains_) {
    const sc_lp::simstate_e prev_st = dom.simstate;
    const sc_lp::simstate_e next_st = next_simstates.at(dname);
    if (prev_st == next_st) {
      // Keep unpowered registers/outputs corrupted if an ungated clock/assign overwrote them while
      // OFF/UNDETERMINED/PARTIAL_ON, without double-flipping under `kFlip`.
      if (next_st != sc_lp::simstate_e::NORMAL && live_state_ != nullptr) {
        const bool seq_only = (next_st == sc_lp::simstate_e::CORRUPT_STATE_ON_CHANGE ||
                               next_st == sc_lp::simstate_e::CORRUPT_ON_ACTIVITY);
        for (BoundSignal& bs : bound_signals_) {
          if (bs.domain != dname || !SignalAllowsCorruption(bs) || !bs.ops.corrupt_fn) {
            continue;
          }
          if (seq_only && !bs.is_sequential) {
            continue;
          }
          const auto cur = live_state_->ReadDriven(bs.id);
          if (cur.has_value() && bs.last_corrupted_val.has_value() &&
              !Logic4EqualsExact(*cur, *bs.last_corrupted_val)) {
            const auto res = live_state_->Deposit(bs.id, *bs.last_corrupted_val);
            if (res.has_value() && *res && active_changed_ != nullptr) {
              RecordChanged(bs.id, *active_changed_);
            }
          }
        }
      }
      continue;
    }

    dom.simstate = next_st;
    if (next_st != sc_lp::simstate_e::NORMAL) {
      if (prev_st == sc_lp::simstate_e::NORMAL) {
        ++dom.collapse_epoch;
        dom.jitter_step = 0;
        dom.restored_ok = false;
        dom.awaiting_restore = dom.retention_valid;
      }
      std::vector<SignalId> affected;
      std::vector<std::string> paths;
      const bool seq_only = (next_st == sc_lp::simstate_e::CORRUPT_ON_ACTIVITY ||
                             next_st == sc_lp::simstate_e::CORRUPT_STATE_ON_CHANGE);
      for (BoundSignal& bs : bound_signals_) {
        if (bs.domain != dname || !SignalAllowsCorruption(bs)) {
          continue;
        }
        if (seq_only && !bs.is_sequential) {
          continue;
        }
        if (bs.ops.corrupt_fn) {
          bs.ops.corrupt_fn(ToSclpPolicy(options_.corrupt_policy),
                            options_.seed ^ Fnv1a64(bs.hier_path) ^ dom.collapse_epoch);
          if (live_state_ != nullptr) {
            if (const auto after = live_state_->ReadDriven(bs.id); after.has_value()) {
              bs.last_corrupted_val = *after;
            }
          }
        }
        affected.push_back(bs.id);
        paths.push_back(bs.hier_path);
      }
      if (prev_st == sc_lp::simstate_e::NORMAL) {
        const std::string sw_note = dom.controlling_switch.empty()
                                        ? fmt::format("supply '{}' off", dom.primary_power_net)
                                        : fmt::format("switch '{}' off", dom.controlling_switch);
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = dname,
            .kind = sim::LpDomainEventKind::kEnterCorrupt,
            .switch_name = dom.controlling_switch,
            .detail = fmt::format("UPF power collapse of domain '{}' ({}, {})", dname, sw_note,
                                  sc_lp::to_cstr(next_st)),
            .affected_signals = std::move(affected),
            .affected_paths = std::move(paths),
        });
        for (const BoundIso& bi : isolations_) {
          if (bi.domain != dname || bi.def.no_isolation || bi.last_active) {
            continue;
          }
          std::vector<std::string> iso_paths;
          for (SignalId sid : bi.target_signals) {
            if (sid.IsValid() && sid.Index() < bound_signals_.size()) {
              iso_paths.push_back(bound_signals_[sid.Index()].hier_path);
            }
          }
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = dname,
              .kind = sim::LpDomainEventKind::kCrossDomainViolation,
              .switch_name = dom.controlling_switch,
              .detail = fmt::format(
                  "isolation sequence violation: domain '{}' shut off ({}) while isolation '{}' "
                  "is inactive",
                  dname, sc_lp::to_cstr(next_st), bi.def.name),
              .affected_signals = bi.target_signals,
              .affected_paths = std::move(iso_paths),
          });
        }
      }
    } else {
      for (BoundSignal& bs : bound_signals_) {
        if (bs.domain == dname) {
          bs.last_corrupted_val.reset();
        }
      }
      EmitEvent(sim::PowerDomainEvent{
          .time = time,
          .delta = delta,
          .domain = dname,
          .kind = sim::LpDomainEventKind::kExitCorrupt,
          .switch_name = dom.controlling_switch,
          .detail = fmt::format("domain '{}' powered ON (NORMAL)", dname),
          .affected_signals = {},
          .affected_paths = {},
      });
    }
  }
}

void SvppLpEngine::CheckDualRailSrams(uint64_t time, uint32_t delta) {
  auto corrupt_comb_readers = [&](const BoundMemory& bm, uint64_t seed) {
    if (live_state_ == nullptr) {
      return;
    }
    for (SignalId rsig : bm.comb_readers) {
      if (!rsig.IsValid() || rsig.Index() >= bound_signals_.size()) {
        continue;
      }
      BoundSignal& bs = bound_signals_[rsig.Index()];
      if (bs.iso_clamped || !bs.ops.corrupt_fn) {
        continue;
      }
      bs.ops.corrupt_fn(ToSclpPolicy(options_.corrupt_policy), seed ^ Fnv1a64(bs.hier_path));
      if (const auto after = live_state_->ReadDriven(bs.id); after.has_value()) {
        bs.last_corrupted_val = *after;
      }
    }
  };

  for (BoundMemory& bm : bound_memories_) {
    const bool periph_on = bm.periph_domain.empty() || !domains_.contains(bm.periph_domain) ||
                           domains_.at(bm.periph_domain).simstate == sc_lp::simstate_e::NORMAL;
    const auto arr_sup = bm.array_net.empty()
                             ? MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000)
                             : GetSupplyImpl(bm.array_net);
    const bool array_on = (arr_sup.state == sc_lp::supply_state_e::FULL_ON ||
                           arr_sup.state == sc_lp::supply_state_e::PARTIAL_ON);
    const uint64_t epoch = (!bm.periph_domain.empty() && domains_.contains(bm.periph_domain))
                               ? domains_.at(bm.periph_domain).collapse_epoch
                               : 1ULL;
    const uint64_t seed = options_.seed ^ Fnv1a64(bm.hier_path) ^ epoch;

    if (!array_on || (!bm.has_retention_rail && !periph_on)) {
      if (!bm.array_was_off && bm.ops.corrupt_array_fn) {
        bm.ops.corrupt_array_fn(ToSclpPolicy(options_.corrupt_policy), seed);
        if (bm.ops.snapshot_fn) {
          bm.ops.snapshot_fn();
        }
        corrupt_comb_readers(bm, seed);
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = delta,
            .domain = bm.periph_domain,
            .kind = sim::LpDomainEventKind::kEnterCorrupt,
            .switch_name = {},
            .detail = fmt::format("SRAM array '{}' rail '{}' entered {} (array corrupted)",
                                  bm.hier_path, bm.array_net, sc_lp::to_cstr(arr_sup.state)),
            .affected_signals = {},
            .affected_paths = {bm.hier_path},
        });
      } else if (bm.array_was_off && bm.ops.check_write_disturb_fn) {
        // Keep unpowered SRAM words corrupted if written while OFF/UNDETERMINED/PARTIAL_ON.
        if (bm.ops.check_write_disturb_fn(ToSclpPolicy(options_.corrupt_policy), seed)) {
          corrupt_comb_readers(bm, seed);
        }
      }
      bm.array_was_off = true;
      bm.in_retention = false;
    } else {
      bm.array_was_off = false;
      if (!periph_on) {
        if (!bm.in_retention) {
          if (bm.ops.snapshot_fn) {
            bm.ops.snapshot_fn();
          }
          bm.in_retention = true;
        } else if (bm.ops.check_write_disturb_fn &&
                   bm.ops.check_write_disturb_fn(ToSclpPolicy(options_.corrupt_policy), seed)) {
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = bm.periph_domain,
              .kind = sim::LpDomainEventKind::kSramDisturb,
              .switch_name = {},
              .detail = fmt::format("SRAM write-disturb hazard on '{}' while periphery '{}' OFF",
                                    bm.hier_path, bm.periph_domain),
              .affected_signals = {},
              .affected_paths = {bm.hier_path},
          });
        }
      } else {
        if (bm.in_retention && bm.ops.check_write_disturb_fn &&
            bm.ops.check_write_disturb_fn(ToSclpPolicy(options_.corrupt_policy), seed)) {
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = delta,
              .domain = bm.periph_domain,
              .kind = sim::LpDomainEventKind::kSramDisturb,
              .switch_name = {},
              .detail = fmt::format("SRAM write-disturb hazard on '{}' while periphery '{}' OFF",
                                    bm.hier_path, bm.periph_domain),
              .affected_signals = {},
              .affected_paths = {bm.hier_path},
          });
        }
        bm.in_retention = false;
      }
    }
  }
}

void SvppLpEngine::CheckPsts(uint64_t time) {
  for (const auto& [pst_name, pst_def] : intent_.psts) {
    RuntimePst& st_out = psts_.at(pst_name);
    st_out.active_state.clear();
    st_out.is_legal = false;

    for (const auto& [row_name, row_states] : pst_def.states) {
      if (row_states.size() != pst_def.supplies.size()) {
        continue;
      }
      bool row_matches = true;
      for (size_t i = 0; i < pst_def.supplies.size(); ++i) {
        const std::string& sup_name = pst_def.supplies[i];
        const std::string& exp_port_state = row_states[i];
        const sc_lp::supply_net_type actual = GetSupplyImpl(sup_name);
        const std::string resolved_sup = ResolveSupplyTarget(sup_name);
        bool cell_ok = false;
        const auto ss_it = active_ss_states_.find(sup_name);
        if (ss_it != active_ss_states_.end() && !ss_it->second.empty() &&
            ss_it->second == exp_port_state) {
          cell_ok = true;
        } else {
          auto pit = intent_.supply_ports.find(sup_name);
          if (pit == intent_.supply_ports.end() && resolved_sup != sup_name) {
            pit = intent_.supply_ports.find(resolved_sup);
          }
          if (pit != intent_.supply_ports.end() && pit->second.states.contains(exp_port_state)) {
            const auto& ps = pit->second.states.at(exp_port_state);
            const std::string exp_low = ToLowerCopy(exp_port_state);
            if (ps.state == sc_lp::supply_state_e::OFF) {
              cell_ok = (actual.state == sc_lp::supply_state_e::OFF);
            } else if (actual.state == sc_lp::supply_state_e::PARTIAL_ON &&
                       (ps.state == sc_lp::supply_state_e::PARTIAL_ON ||
                        exp_low.find("partial") != std::string::npos ||
                        exp_low.find("ret") != std::string::npos)) {
              cell_ok = (actual.voltage_uv >= ps.min_voltage_uv &&
                         actual.voltage_uv <= ps.max_voltage_uv);
            } else {
              cell_ok = (actual.state == ps.state && actual.voltage_uv >= ps.min_voltage_uv &&
                         actual.voltage_uv <= ps.max_voltage_uv);
            }
          } else {
            const std::string low = ToLowerCopy(exp_port_state);
            if (low == "off") {
              cell_ok = (actual.state == sc_lp::supply_state_e::OFF);
            } else if (low == "undetermined" || low == "undet") {
              cell_ok = (actual.state == sc_lp::supply_state_e::UNDETERMINED);
            } else if (low == "partial" || low == "partial_on") {
              cell_ok = (actual.state == sc_lp::supply_state_e::PARTIAL_ON);
            } else {
              cell_ok = (actual.state == sc_lp::supply_state_e::FULL_ON);
            }
          }
        }
        if (!cell_ok) {
          row_matches = false;
          break;
        }
      }
      if (row_matches) {
        st_out.active_state = row_name;
        st_out.is_legal = true;
        break;
      }
    }

    if (!st_out.is_legal && !pst_def.states.empty()) {
      if (st_out.prev_active_state != "<ILLEGAL>") {
        EmitPstTransition(sim::PstTransitionEvent{
            .time = time,
            .pst_name = pst_name,
            .from_state = st_out.prev_active_state,
            .to_state = "<ILLEGAL>",
            .is_legal = false,
        });
        EmitEvent(sim::PowerDomainEvent{
            .time = time,
            .delta = last_delta_,
            .domain = pst_name,
            .kind = sim::LpDomainEventKind::kPstViolation,
            .switch_name = {},
            .detail =
                fmt::format("PST '{}' entered illegal cross-domain supply combination", pst_name),
            .affected_signals = {},
            .affected_paths = {},
        });
        st_out.prev_active_state = "<ILLEGAL>";
      }
    } else if (st_out.is_legal && !st_out.active_state.empty()) {
      st_out.hit_states.insert(st_out.active_state);
      if (st_out.prev_active_state != st_out.active_state) {
        const bool trans_legal =
            st_out.prev_active_state.empty() || st_out.prev_active_state == "<ILLEGAL>" ||
            sc_lp::is_upf_transition_legal(pst_def.transitions, st_out.prev_active_state,
                                           st_out.active_state);
        if (!st_out.prev_active_state.empty()) {
          st_out.hit_transitions.insert(st_out.prev_active_state + "_to_" + st_out.active_state);
        }
        EmitPstTransition(sim::PstTransitionEvent{
            .time = time,
            .pst_name = pst_name,
            .from_state = st_out.prev_active_state,
            .to_state = st_out.active_state,
            .is_legal = trans_legal,
        });
        if (!trans_legal) {
          EmitEvent(sim::PowerDomainEvent{
              .time = time,
              .delta = last_delta_,
              .domain = pst_name,
              .kind = sim::LpDomainEventKind::kPstViolation,
              .switch_name = {},
              .detail = fmt::format("PST '{}' illegal transition '{}' -> '{}'", pst_name,
                                    st_out.prev_active_state, st_out.active_state),
              .affected_signals = {},
              .affected_paths = {},
          });
        }
        st_out.prev_active_state = st_out.active_state;
      }
    }
  }
}

}  // namespace svpp::lp::detail
