// =============================================================================
// libs/svpp_lp/src/lp_bind_strategies.cpp — UPF Strategy, Array & Co-Sim Binding
// =============================================================================
//
// Completes elaboration-time binding for `SvppLpEngine`:
//   * Power switches (`BindPowerSwitches`)
//   * Isolation strategies (`BindIsolations`)
//   * Per-strategy retention bindings (`BindRetentions`) matching each strategy's
//     own element/exclude filter without cross-contaminating sibling strategies
//   * Dual-rail unpacked SRAM arrays (`BindMemories`) with `CallbackGuard`-safe
//     `memory_array_ops`
//   * Power State Table trackers (`BindPsts`)
//   * Global SystemC co-simulation registration (`RegisterGlobalSimcontextBindings`)
//     with `CallbackGuard`-guarded domain observers
// =============================================================================

/// @file lp_bind_strategies.cpp
/// @brief Elaboration-time binding of power switches, isolation/retention
///        strategies, dual-rail SRAM arrays, PST tables, and SystemC co-sim hooks.

#include <fmt/format.h>

#include <cctype>
#include <string>
#include <vector>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

void SvppLpEngine::BindPowerSwitches() {
  for (const auto& [sw_name, sw_def] : intent_.power_switches) {
    (void)sw_name;
    BoundSwitch bsw;
    bsw.def = sw_def;
    if (bsw.def.input_supply_ports.empty() && !bsw.def.input_supply_port.second.empty()) {
      bsw.def.input_supply_ports.push_back(bsw.def.input_supply_port);
    }
    for (const auto& [cp_name, cp_path] : sw_def.control_ports) {
      bsw.ctrls.emplace_back(cp_name, FindSvSignal(cp_path));
    }
    for (const auto& [ack_name, ack_path] : sw_def.ack_ports) {
      BoundAck ba;
      ba.port_name = ack_name;
      ba.ack_sig = FindSvSignal(ack_path);
      for (const auto& [dp_name, d_ns] : sw_def.ack_delays_ns) {
        if (dp_name == ack_name) {
          ba.delay_ns = d_ns;
          break;
        }
      }
      bsw.acks.push_back(std::move(ba));
    }
    switches_.push_back(std::move(bsw));
  }
}

void SvppLpEngine::BindIsolations() {
  for (const auto& [iso_name, iso_def] : intent_.isolations) {
    (void)iso_name;
    const auto dit = domains_.find(iso_def.domain);
    if (dit == domains_.end()) {
      continue;
    }
    BoundIso bi;
    bi.def = iso_def;
    bi.domain = iso_def.domain;
    bi.ctrl_sig = FindSvSignal(iso_def.isolation_signal);
    bi.clamp_any = ext_data_.any_clamp_isos.contains(iso_def.name);
    if (!iso_def.no_isolation) {
      dit->second.has_iso_strategy = true;
    }
    for (BoundSignal& bs : bound_signals_) {
      bool target_match = false;
      if (!iso_def.elements.empty()) {
        for (const std::string& el : iso_def.elements) {
          if (UpfPathMatches(bs.hier_path, el, intent_.design_top)) {
            target_match = true;
            break;
          }
        }
      } else if (bs.is_boundary) {
        const bool match_out = (bs.domain == iso_def.domain);
        const bool match_in = (bs.sink_domain == iso_def.domain);
        if (iso_def.applies_to == sc_lp::applies_to_e::OUTPUTS) {
          target_match = match_out;
        } else if (iso_def.applies_to == sc_lp::applies_to_e::INPUTS) {
          target_match = match_in;
        } else {
          target_match = match_out || match_in;
        }
      }
      for (const std::string& ex : iso_def.exclude_elements) {
        if (UpfPathMatches(bs.hier_path, ex, intent_.design_top)) {
          target_match = false;
          break;
        }
      }
      if (target_match) {
        bs.has_iso_rule = !iso_def.no_isolation;
        bs.no_isolation = iso_def.no_isolation;
        bi.target_signals.push_back(bs.id);
      }
    }
    isolations_.push_back(std::move(bi));
  }
}

void SvppLpEngine::BindRetentions() {
  for (const auto& [ret_name, ret_def] : intent_.retentions) {
    (void)ret_name;
    const auto dit = domains_.find(ret_def.domain);
    if (dit == domains_.end()) {
      continue;
    }
    BoundRet br;
    br.def = ret_def;
    br.domain = ret_def.domain;
    dit->second.has_ret_strategy = true;
    br.save_sig = FindSvSignal(ret_def.save_signal);
    br.restore_sig = FindSvSignal(ret_def.restore_signal);

    auto bind_cond_tokens = [&](const std::string& expr) {
      size_t pos = 0;
      while (pos < expr.size()) {
        while (pos < expr.size() && std::isalnum(static_cast<unsigned char>(expr[pos])) == 0 &&
               expr[pos] != '_' && expr[pos] != '.' && expr[pos] != '/') {
          ++pos;
        }
        const size_t s = pos;
        while (pos < expr.size() && (std::isalnum(static_cast<unsigned char>(expr[pos])) != 0 ||
                                     expr[pos] == '_' || expr[pos] == '.' || expr[pos] == '/')) {
          ++pos;
        }
        const std::string tok = expr.substr(s, pos - s);
        const std::string low = base::ToLowerAscii(tok);
        if (tok.empty() || tok == "0" || tok == "1" || low == "true" || low == "false") {
          continue;
        }
        const std::string norm_tok =
            sc_lp::upf_design_intent::normalize_path(tok, intent_.design_top);
        SignalId cs = FindSvSignal(norm_tok);
        if (!cs.IsValid()) {
          cs = FindSvSignal(tok);
        }
        if (cs.IsValid()) {
          br.cond_vars.emplace_back(tok, cs);
          if (norm_tok != tok) {
            br.cond_vars.emplace_back(norm_tok, cs);
          }
        }
      }
    };
    bind_cond_tokens(ret_def.save_condition);
    bind_cond_tokens(ret_def.restore_condition);
    bind_cond_tokens(ret_def.retention_condition);

    // Match each retention strategy's own expanded element/exclude filters so sibling
    // strategies in the same power domain never cross-contaminate one another.
    std::vector<std::string> elems;
    std::vector<std::string> excls;
    intent_.expand_retention_strategy(ret_def, elems, excls);
    for (size_t idx = 0; idx < bound_signals_.size(); ++idx) {
      const BoundSignal& bs = bound_signals_[idx];
      if (bs.domain == ret_def.domain && MatchesRetentionElements(bs.hier_path, elems, excls)) {
        br.bound_sig_indices.push_back(idx);
      }
    }
    retentions_.push_back(std::move(br));
  }
}

void SvppLpEngine::BindMemories(const ir::SimDesign& design,
                                const std::vector<std::vector<SignalId>>& array_comb_readers) {
  bound_memories_.reserve(design.arrays.size());
  auto guard = callback_guard_;
  for (const ir::SimArray& arr : design.arrays) {
    BoundMemory bm;
    bm.id = arr.id;
    bm.hier_path = arr.full_path;
    bm.elem_width = arr.elem_width;
    bm.elem_count = arr.total_elems;
    bm.elem_signed = arr.elem_signed;
    bm.elem_four_state = arr.elem_four_state;
    bm.periph_domain = FindDomainForPath(arr.full_path);
    if (arr.id.IsValid() && arr.id.Index() < array_comb_readers.size()) {
      bm.comb_readers = array_comb_readers[arr.id.Index()];
    }
    bm.snapshot_words = std::make_shared<std::vector<Logic4>>();

    if (!bm.periph_domain.empty() && domains_.contains(bm.periph_domain)) {
      for (const auto& [rname, rdef] : intent_.retentions) {
        (void)rname;
        if (rdef.domain != bm.periph_domain) {
          continue;
        }
        std::vector<std::string> elems;
        std::vector<std::string> excls;
        intent_.expand_retention_strategy(rdef, elems, excls);
        if (MatchesRetentionElements(arr.full_path, elems, excls)) {
          if (!rdef.retention_power_net.empty()) {
            bm.array_net = rdef.retention_power_net;
          } else if (!rdef.retention_supply_set.empty() &&
                     intent_.supply_sets.contains(rdef.retention_supply_set)) {
            bm.array_net = intent_.supply_sets.at(rdef.retention_supply_set).power_net;
          }
          if (!bm.array_net.empty()) {
            bm.has_retention_rail =
                (bm.array_net != domains_.at(bm.periph_domain).primary_power_net);
            break;
          }
        }
      }
      if (bm.array_net.empty()) {
        bm.array_net = domains_.at(bm.periph_domain).primary_power_net;
      }
    }

    const ArrayId aid = bm.id;
    const uint32_t ew = bm.elem_width;
    const uint32_t ec = bm.elem_count;
    const bool es = bm.elem_signed;
    const bool efs = bm.elem_four_state;
    auto snap = bm.snapshot_words;

    bm.ops.hier_path = bm.hier_path;
    bm.ops.periphery_domain = bm.periph_domain;
    bm.ops.array_supply_net = bm.array_net;
    bm.ops.snapshot_fn = [guard, aid, ec, ew, es, snap]() {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      snap->clear();
      snap->reserve(ec);
      for (uint32_t i = 0; i < ec; ++i) {
        snap->push_back(self->live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es)));
      }
    };
    bm.ops.check_write_disturb_fn = [guard, aid, ec, ew, es, efs, snap](
                                        sc_lp::corrupt_policy_e /*pol*/, uint64_t seed) -> bool {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr || snap->size() != ec) {
        return false;
      }
      bool disturbed = false;
      for (uint32_t i = 0; i < ec; ++i) {
        const Logic4 cur = self->live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es));
        if (!Logic4EqualsExact(cur, (*snap)[i])) {
          disturbed = true;
          const Logic4 bad = ComputeCorruptValue(cur, ew, es, efs, self->options_.corrupt_policy,
                                                 seed ^ (static_cast<uint64_t>(i) + 1u));
          [[maybe_unused]] const auto wr = self->live_state_->WriteArrayElem(aid, i, bad);
          (*snap)[i] = bad;
        }
      }
      return disturbed;
    };
    bm.ops.corrupt_array_fn = [guard, aid, ec, ew, es, efs](sc_lp::corrupt_policy_e /*pol*/,
                                                            uint64_t seed) {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      for (uint32_t i = 0; i < ec; ++i) {
        const Logic4 cur = self->live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es));
        const Logic4 bad = ComputeCorruptValue(cur, ew, es, efs, self->options_.corrupt_policy,
                                               seed ^ (static_cast<uint64_t>(i) + 1u));
        [[maybe_unused]] const auto wr = self->live_state_->WriteArrayElem(aid, i, bad);
      }
    };

    bound_memories_.push_back(std::move(bm));
  }
}

void SvppLpEngine::BindPsts() {
  for (const auto& [pname, pdef] : intent_.psts) {
    RuntimePst rp;
    rp.name = pname;
    for (const auto& [row_name, _] : pdef.states) {
      rp.legal_states.push_back(row_name);
    }
    psts_.emplace(pname, std::move(rp));
  }
}

void SvppLpEngine::RegisterGlobalSimcontextBindings() {
  std::scoped_lock<std::mutex> lock(LpGlobalMutex());
  auto& gctx = sc_lp::sclp_simcontext::instance();
  gctx.set_corrupt_policy(ToSclpPolicy(options_.corrupt_policy), options_.seed);
  for (const BoundSignal& bs : bound_signals_) {
    gctx.register_external_var(bs.ops);
  }
  for (const BoundMemory& bm : bound_memories_) {
    gctx.register_memory_array(bm.ops);
  }
  auto guard = callback_guard_;
  gctx.add_domain_observer(
      [guard](const sc_lp::sclp_runtime_domain& dom, sc_lp::domain_event_e ev) {
        std::scoped_lock<std::mutex> lk(guard->mu);
        SvppLpEngine* self = guard->engine;
        if (self == nullptr) {
          return;
        }
        sim::PowerDomainEvent pev;
        pev.time = self->last_time_;
        pev.delta = self->last_delta_;
        pev.domain = dom.name;
        if (const auto dit = self->domains_.find(dom.name); dit != self->domains_.end()) {
          pev.switch_name = dit->second.controlling_switch;
        }
        switch (ev) {
          case sc_lp::domain_event_e::ENTER_CORRUPT:
            pev.kind = sim::LpDomainEventKind::kEnterCorrupt;
            pev.detail = fmt::format("UPF power collapse of domain '{}' ({})", dom.name,
                                     sc_lp::to_cstr(dom.simstate));
            self->CollectDomainSignals(dom.name, pev.affected_signals, pev.affected_paths);
            break;
          case sc_lp::domain_event_e::EXIT_CORRUPT:
            pev.kind = sim::LpDomainEventKind::kExitCorrupt;
            pev.detail = fmt::format("domain '{}' returned to NORMAL", dom.name);
            break;
          case sc_lp::domain_event_e::RETENTION_SAVE:
            pev.kind = sim::LpDomainEventKind::kRetentionSave;
            pev.detail = fmt::format("retention save on domain '{}'", dom.name);
            break;
          case sc_lp::domain_event_e::RETENTION_RESTORE:
            pev.kind = sim::LpDomainEventKind::kRetentionRestore;
            pev.detail = fmt::format("retention restore on domain '{}'", dom.name);
            break;
          case sc_lp::domain_event_e::RETENTION_HAZARD:
            pev.kind = sim::LpDomainEventKind::kRetentionHazard;
            pev.detail = fmt::format("retention hazard on domain '{}'", dom.name);
            self->CollectDomainSignals(dom.name, pev.affected_signals, pev.affected_paths);
            break;
        }
        self->EmitEvent(std::move(pev));
      });
}

}  // namespace svpp::lp::detail
