// =============================================================================
// libs/svpp_lp/src/lp_eval_domain.cpp — Domain Transitions, SRAMs & PST Checks
// =============================================================================
//
// Implements domain-level runtime transitions and quiescent table checks for
// `SvppLpEngine`:
//   * `ApplySimstateTransitions`: enforces IEEE 1801 state corruption on power
//     collapse, re-asserts corruption against ungated writes while unpowered,
//     and checks isolation sequencing at collapse entry.
//   * `CheckDualRailSrams`: models dual-rail SRAM periphery vs. array supply
//     collapse, retention snapshots, and write-disturb hazard detection.
//   * `CheckPsts`: evaluates quiescent Power State Table rows, state coverage,
//     and transition legality/coverage.
// =============================================================================

/// @file lp_eval_domain.cpp
/// @brief Domain simstate transition application, dual-rail SRAM checking, and
///        Power State Table (PST) legality/coverage evaluation.

#include <fmt/format.h>

#include <string>
#include <vector>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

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
                            options_.seed ^ base::Fnv1a64(bs.hier_path) ^ dom.collapse_epoch);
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
      bs.ops.corrupt_fn(ToSclpPolicy(options_.corrupt_policy), seed ^ base::Fnv1a64(bs.hier_path));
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
    const uint64_t seed = options_.seed ^ base::Fnv1a64(bm.hier_path) ^ epoch;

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
            const std::string exp_low = base::ToLowerAscii(exp_port_state);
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
            const std::string low = base::ToLowerAscii(exp_port_state);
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
