// =============================================================================
// libs/svpp_lp/src/lp_bind.cpp — UPF Intent Loading & SV Signal Binding
// =============================================================================
//
// Handles UPF 3.1 script preprocessing & loading (`LoadUpfIntent`), domain and
// retention path matching (`FindDomainForPath`, `MatchesRetentionElements`,
// `IsElementRetained`), elaboration orchestration (`OnElaborateImpl`), packed
// SV signal binding onto `sc_lp::external_var_ops`, and `set_simstate_behavior`
// / `sim_corruption_control` overrides.
//
// Callback Safety Invariant:
//   * Every closure installed on `BoundSignal::ops` captures
//     `std::shared_ptr<CallbackGuard>` rather than raw `this`, so global
//     `sclp_simcontext` registrations cannot UAF after `SvppLpEngine` teardown
//     or re-elaboration.
// =============================================================================

/// @file lp_bind.cpp
/// @brief UPF intent loading, path/domain matching, signal binding, and
///        simstate/corruption-control overrides.

#include <fmt/format.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include "lp_internal.hpp"

namespace svpp::lp::detail {

std::string SvppLpEngine::FindDomainForPath(std::string_view hier_path) const {
  std::string best_dom;
  size_t best_len = 0;
  for (const auto& [dname, ddef] : intent_.domains) {
    if (ddef.include_scope) {
      const std::string sc = ddef.scope.empty() ? intent_.design_top : ddef.scope;
      if (sc.empty() || UpfPathMatches(hier_path, sc, intent_.design_top)) {
        const size_t l = sc.size();
        if (l > best_len || best_dom.empty()) {
          best_len = l;
          best_dom = dname;
        }
      }
    }
    for (const std::string& el : ddef.elements) {
      if (UpfPathMatches(hier_path, el, intent_.design_top)) {
        if (el.size() + 10u > best_len) {
          best_len = el.size() + 10u;
          best_dom = dname;
        }
      }
    }
  }
  return best_dom;
}

bool SvppLpEngine::MatchesRetentionElements(std::string_view hier_path,
                                            const std::vector<std::string>& elems,
                                            const std::vector<std::string>& excls) const {
  for (const std::string& ex : excls) {
    if (UpfPathMatches(hier_path, ex, intent_.design_top)) {
      return false;
    }
  }
  if (elems.empty()) {
    return true;
  }
  for (const std::string& el : elems) {
    if (UpfPathMatches(hier_path, el, intent_.design_top)) {
      return true;
    }
  }
  return false;
}

bool SvppLpEngine::IsElementRetained(std::string_view hier_path, std::string* domain_out) const {
  const std::string dom = FindDomainForPath(hier_path);
  if (domain_out != nullptr) {
    *domain_out = dom;
  }
  if (dom.empty()) {
    return false;
  }
  for (const auto& [rname, rdef] : intent_.retentions) {
    (void)rname;
    if (rdef.domain != dom) {
      continue;
    }
    std::vector<std::string> elems;
    std::vector<std::string> excls;
    intent_.expand_retention_strategy(rdef, elems, excls);
    if (MatchesRetentionElements(hier_path, elems, excls)) {
      return true;
    }
  }
  return false;
}

SignalId SvppLpEngine::FindSvSignal(std::string_view raw_path) const {
  if (raw_path.empty()) {
    return SignalId::Invalid();
  }
  for (const BoundSignal& bs : bound_signals_) {
    if (UpfPathMatches(bs.hier_path, raw_path, intent_.design_top)) {
      return bs.id;
    }
  }
  return SignalId::Invalid();
}

Status SvppLpEngine::LoadUpfIntent() {
  intent_.clear();
  ext_data_.Clear();
  std::string err;
  bool loaded = false;

  std::string raw_script;
  std::filesystem::path base_dir;
  bool have_script = false;
  if (!options_.upf_path.empty()) {
    upf_source_ = options_.upf_path.string();
    std::ifstream ifs(options_.upf_path);
    if (!ifs.is_open()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, fmt::format("failed to open UPF '{}'", upf_source_)));
    }
    std::ostringstream buf;
    buf << ifs.rdbuf();
    raw_script = buf.str();
    base_dir = options_.upf_path.parent_path();
    have_script = true;
  } else if (!options_.upf_inline.empty()) {
    upf_source_ = "<inline-upf>";
    raw_script = options_.upf_inline;
    base_dir = std::filesystem::current_path();
    have_script = true;
  }

  std::string expanded_script;
  if (have_script) {
    SVPP_ASSIGN_OR_RETURN(expanded_script,
                          PreprocessUpfExtensions(raw_script, base_dir, ext_data_));
  }

  {
    std::scoped_lock<std::mutex> lock(LpGlobalMutex());
    if (options_.use_global_simcontext) {
      auto& gctx = sc_lp::sclp_simcontext::instance();
      if (have_script) {
        if (!gctx.is_enabled()) {
          loaded = gctx.load_upf_string(expanded_script);
        } else {
          loaded = true;
        }
      } else {
        loaded = gctx.is_enabled();
        upf_source_ = "<global-sclp>";
      }
      if (loaded) {
        intent_ = gctx.intent();
      }
    } else {
      if (!have_script) {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption, "PowerIntentEngine requires --upf <file> or inline UPF"));
      }
      loaded = sc_lp::sclp_tcl_loader::load_string(expanded_script, intent_, &err);
    }
  }
  if (!loaded) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    fmt::format("failed to load UPF '{}': {}", upf_source_,
                                err.empty() ? "invalid UPF script or missing file" : err)));
  }
  enabled_ = !intent_.empty();
  return OkStatus();
}

void SvppLpEngine::ApplySimstateAndCorruptionOverrides() {
  for (const auto& sb : intent_.simstate_behaviors) {
    auto excluded = [&](std::string_view p) {
      return std::ranges::any_of(sb.exclude_elements, [&](const std::string& ex) {
        return UpfPathMatches(p, ex, intent_.design_top);
      });
    };
    if (sb.domain.empty() && sb.elements.empty()) {
      for (auto& [_, dom] : domains_) {
        if (sb.exclude_elements.empty()) {
          dom.simstate_behavior_enabled = sb.enable;
        }
      }
      for (BoundSignal& bs : bound_signals_) {
        if (!excluded(bs.hier_path)) {
          bs.simstate_enabled = sb.enable;
        }
      }
    } else if (!sb.domain.empty() && sb.elements.empty()) {
      if (const auto dit = domains_.find(sb.domain); dit != domains_.end()) {
        if (sb.exclude_elements.empty()) {
          dit->second.simstate_behavior_enabled = sb.enable;
        }
        for (BoundSignal& bs : bound_signals_) {
          if (bs.domain == sb.domain && !excluded(bs.hier_path)) {
            bs.simstate_enabled = sb.enable;
          }
        }
      }
    } else if (!sb.elements.empty()) {
      for (BoundSignal& bs : bound_signals_) {
        if (excluded(bs.hier_path)) {
          continue;
        }
        for (const std::string& el : sb.elements) {
          if (UpfPathMatches(bs.hier_path, el, intent_.design_top)) {
            bs.simstate_enabled = sb.enable;
            break;
          }
        }
      }
    }
  }

  for (const auto& cc : intent_.corruption_controls) {
    auto excluded = [&](std::string_view p) {
      return std::ranges::any_of(cc.exclude_elements, [&](const std::string& ex) {
        return UpfPathMatches(p, ex, intent_.design_top);
      });
    };
    if (cc.domain.empty() && cc.elements.empty()) {
      for (auto& [_, dom] : domains_) {
        if (cc.exclude_elements.empty()) {
          dom.corrupt_control = cc.mode;
        }
      }
      for (BoundSignal& bs : bound_signals_) {
        if (!excluded(bs.hier_path)) {
          bs.corrupt_control = cc.mode;
        }
      }
    } else if (!cc.domain.empty() && cc.elements.empty()) {
      if (const auto dit = domains_.find(cc.domain); dit != domains_.end()) {
        if (cc.exclude_elements.empty()) {
          dit->second.corrupt_control = cc.mode;
        }
        for (BoundSignal& bs : bound_signals_) {
          if (bs.domain == cc.domain && !excluded(bs.hier_path)) {
            bs.corrupt_control = cc.mode;
          }
        }
      }
    } else if (!cc.elements.empty()) {
      for (BoundSignal& bs : bound_signals_) {
        if (excluded(bs.hier_path)) {
          continue;
        }
        for (const std::string& el : cc.elements) {
          if (UpfPathMatches(bs.hier_path, el, intent_.design_top)) {
            bs.corrupt_control = cc.mode;
            break;
          }
        }
      }
    }
  }
}

Status SvppLpEngine::OnElaborateImpl(const ir::SimDesign& design, StateBuffer& state) {
  // Detach any prior global simcontext callbacks before resetting internal tables.
  DetachGlobalCallbacks();
  callback_guard_ = std::make_shared<CallbackGuard>();
  callback_guard_->engine = this;
  timescale_prec_exp_ = design.timescale.precision_exp;

  SVPP_RETURN_IF_ERROR(LoadUpfIntent());
  if (!enabled_) {
    return OkStatus();
  }

  live_state_ = &state;
  active_changed_ = nullptr;
  domains_.clear();
  psts_.clear();
  net_values_.clear();
  active_ss_states_.clear();
  prev_ss_states_.clear();
  bound_signals_.clear();
  bound_memories_.clear();
  switches_.clear();
  isolations_.clear();
  retentions_.clear();
  lint_findings_.clear();
  all_events_.clear();
  pending_events_.clear();
  all_pst_transitions_.clear();
  pending_pst_transitions_.clear();

  // 1. Seed initial supply states from `add_port_state` & supply nets.
  for (const auto& [pname, pdef] : intent_.supply_ports) {
    if (pdef.is_output || net_values_.contains(pname)) {
      continue;
    }
    if (!pdef.default_on_state.empty() && pdef.states.contains(pdef.default_on_state)) {
      SetSupplyImpl(pname, sc_lp::supply_state_e::FULL_ON,
                    pdef.states.at(pdef.default_on_state).nom_voltage_uv);
      continue;
    }
    for (const auto& [sname, sdef] : pdef.states) {
      (void)sname;
      if (sdef.state == sc_lp::supply_state_e::FULL_ON) {
        SetSupplyImpl(pname, sc_lp::supply_state_e::FULL_ON, sdef.nom_voltage_uv);
        break;
      }
    }
  }
  for (const auto& [nname, ndef] : intent_.supply_nets) {
    (void)ndef;
    if (!net_values_.contains(nname)) {
      const std::string low = base::ToLowerAscii(nname);
      if (low.find("vss") != std::string::npos || low.find("gnd") != std::string::npos) {
        net_values_[nname] = MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 0);
      } else {
        net_values_[nname] = MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000);
      }
    }
  }

  // 2. Build runtime domains & link primary power/ground nets and controlling switches.
  for (const auto& [dname, ddef] : intent_.domains) {
    RuntimeDomain rdom;
    rdom.name = dname;
    rdom.primary_supply_set = ddef.primary_supply_set;
    rdom.primary_power_net = ddef.primary_power_net;
    rdom.primary_ground_net = ddef.primary_ground_net;
    if (!ddef.primary_supply_set.empty()) {
      if (const auto sit = intent_.supply_sets.find(ddef.primary_supply_set);
          sit != intent_.supply_sets.end()) {
        if (!sit->second.power_net.empty()) {
          rdom.primary_power_net = sit->second.power_net;
        }
        if (!sit->second.ground_net.empty()) {
          rdom.primary_ground_net = sit->second.ground_net;
        }
      }
    }
    for (const auto& [sw_name, sw_def] : intent_.power_switches) {
      if (sw_def.domain == dname || (!rdom.primary_power_net.empty() &&
                                     sw_def.output_supply_port.second == rdom.primary_power_net)) {
        rdom.controlling_switch = sw_name;
        break;
      }
    }
    domains_.emplace(dname, std::move(rdom));
  }

  // 3. Classify SV signals as sequential vs combinational and detect cross-domain boundaries.
  std::vector<bool> is_seq(design.signals.size(), false);
  std::vector<std::unordered_set<std::string>> reader_domains(design.signals.size());
  std::vector<std::vector<SignalId>> array_comb_readers(design.arrays.size());
  // Map `(scope_idx << 32) | target_sig_idx` -> true when `scope` accesses `target` through a
  // collapsed input port alias (so the port connection's reader domain is the parent scope).
  std::unordered_set<uint64_t> scope_input_alias_targets;
  std::vector<std::string> canonical_out_path(design.signals.size());
  for (const ir::SimSignalAlias& alias : design.signal_aliases) {
    if (!alias.is_port || alias.is_inout || !alias.target.IsValid() ||
        alias.target.Index() >= design.signals.size()) {
      continue;
    }
    if (alias.is_input_port) {
      if (alias.scope.IsValid()) {
        scope_input_alias_targets.insert((static_cast<uint64_t>(alias.scope.Index()) << 32u) |
                                         static_cast<uint64_t>(alias.target.Index()));
      }
    } else {
      std::string& slot = canonical_out_path[alias.target.Index()];
      if (alias.full_path.size() > slot.size()) {
        slot = alias.full_path;
      }
      if (alias.scope.IsValid() && alias.scope.Index() < design.scopes.size()) {
        const ScopeId parent_sc = design.scopes[alias.scope.Index()].parent;
        if (parent_sc.IsValid() && parent_sc.Index() < design.scopes.size()) {
          const std::string pdom = FindDomainForPath(design.scopes[parent_sc.Index()].full_path);
          if (!pdom.empty()) {
            reader_domains[alias.target.Index()].insert(pdom);
          }
        }
      }
    }
  }

  for (const ir::SimProcess& proc : design.processes) {
    const bool proc_seq =
        (proc.kind == ir::SimProcessKind::kAlwaysFf) ||
        (proc.kind == ir::SimProcessKind::kAlwaysLatch) ||
        (proc.kind == ir::SimProcessKind::kAlways &&
         std::ranges::any_of(proc.sensitivity, [](const auto& s) {
           return s.edge == ir::IrEdge::kPosedge || s.edge == ir::IrEdge::kNegedge;
         }));
    const bool proc_comb = (proc.kind == ir::SimProcessKind::kContinuousAssign) ||
                           (proc.kind == ir::SimProcessKind::kAlwaysComb);
    std::string proc_dom;
    if (proc.scope.IsValid() && proc.scope.Index() < design.scopes.size()) {
      proc_dom = FindDomainForPath(design.scopes[proc.scope.Index()].full_path);
    }
    for (SignalId w : proc.write_signals) {
      if (w.IsValid() && w.Index() < design.signals.size() && proc_seq) {
        is_seq[w.Index()] = true;
      }
    }
    const bool proc_rtl =
        (proc.kind != ir::SimProcessKind::kInitial && proc.kind != ir::SimProcessKind::kFinal);
    if (proc_rtl) {
      for (SignalId r : proc.read_signals) {
        if (r.IsValid() && r.Index() < design.signals.size() && !proc_dom.empty()) {
          if (proc.scope.IsValid() && scope_input_alias_targets.contains(
                                          (static_cast<uint64_t>(proc.scope.Index()) << 32u) |
                                          static_cast<uint64_t>(r.Index()))) {
            continue;
          }
          reader_domains[r.Index()].insert(proc_dom);
        }
      }
    }
    if (proc_comb) {
      for (ArrayId aid : proc.read_arrays) {
        if (aid.IsValid() && aid.Index() < array_comb_readers.size()) {
          for (SignalId w : proc.write_signals) {
            if (w.IsValid() && std::ranges::find(array_comb_readers[aid.Index()], w) ==
                                   array_comb_readers[aid.Index()].end()) {
              array_comb_readers[aid.Index()].push_back(w);
            }
          }
        }
      }
    }
  }

  // 4. Bind every packed SV signal onto `sc_lp::external_var_ops` via `callback_guard_`.
  bound_signals_.reserve(design.signals.size());
  auto guard = callback_guard_;
  for (const ir::SimSignal& sig : design.signals) {
    BoundSignal bs;
    bs.id = sig.id;
    bs.hier_path = !canonical_out_path[sig.id.Index()].empty() ? canonical_out_path[sig.id.Index()]
                                                               : sig.full_path;
    bs.width = sig.width;
    bs.is_signed = sig.is_signed;
    bs.four_state = sig.four_state;
    bs.is_sequential = (sig.id.Index() < is_seq.size()) && is_seq[sig.id.Index()];
    bs.domain = FindDomainForPath(bs.hier_path);
    bs.is_input_port = sig.is_input_port;
    bs.is_retained = IsElementRetained(bs.hier_path);
    bs.retained_shadow = std::make_shared<Logic4>(
        state.ReadDriven(sig.id).value_or(Logic4::Zero(sig.width, sig.is_signed)));

    if (!bs.domain.empty() && sig.id.Index() < reader_domains.size()) {
      for (const std::string& rdom : reader_domains[sig.id.Index()]) {
        if (rdom != bs.domain) {
          bs.sink_domain = rdom;
          bs.is_boundary = true;
          break;
        }
      }
    }

    const SignalId sid = bs.id;
    const uint32_t w = bs.width;
    const bool sg = bs.is_signed;
    const bool fs = bs.four_state;
    auto shadow = bs.retained_shadow;

    bs.ops.hier_path = bs.hier_path;
    bs.ops.is_sequential = bs.is_sequential;
    bs.ops.read_bool_fn = [guard, sid]() -> bool {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return false;
      }
      const auto v = self->live_state_->ReadEffective(sid);
      return v.has_value() && v->IsKnown() && v->IsTrue();
    };
    bs.ops.write_bool_fn = [guard, sid, w, sg](bool v) {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      const auto res = self->live_state_->Deposit(sid, Logic4::FromU64(w, v ? 1u : 0u, sg));
      if (res.has_value() && *res && self->active_changed_ != nullptr) {
        self->RecordChanged(sid, *self->active_changed_);
      }
    };
    bs.ops.save_fn = [guard, sid, shadow]() {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      if (const auto v = self->live_state_->ReadDriven(sid); v.has_value()) {
        *shadow = *v;
      }
    };
    bs.ops.restore_fn = [guard, sid, shadow]() {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      const auto res = self->live_state_->Deposit(sid, *shadow);
      if (res.has_value() && *res && self->active_changed_ != nullptr) {
        self->RecordChanged(sid, *self->active_changed_);
      }
    };
    bs.ops.corrupt_fn = [guard, sid, w, sg, fs](sc_lp::corrupt_policy_e /*pol*/, uint64_t seed) {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      const Logic4 cur = self->live_state_->ReadDriven(sid).value_or(Logic4::Zero(w, sg));
      const Logic4 corrupted =
          ComputeCorruptValue(cur, w, sg, fs, self->options_.corrupt_policy, seed);
      const auto res = self->live_state_->Deposit(sid, corrupted);
      if (res.has_value() && *res && self->active_changed_ != nullptr) {
        self->RecordChanged(sid, *self->active_changed_);
      }
    };
    bs.ops.clamp_fn = [guard, sid, w, sg](sc_lp::clamp_value_e cv) {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      Logic4 clamp = Logic4::Zero(w, sg);
      switch (cv) {
        case sc_lp::clamp_value_e::ZERO:
          clamp = Logic4::Zero(w, sg);
          break;
        case sc_lp::clamp_value_e::ONE:
          clamp = MakeAllOnes(w, sg);
          break;
        case sc_lp::clamp_value_e::HIGH_Z:
          clamp = Logic4::AllZ(w, sg);
          break;
        case sc_lp::clamp_value_e::LATCH:
          clamp = self->live_state_->ReadEffective(sid).value_or(Logic4::Zero(w, sg));
          break;
      }
      const auto res = self->live_state_->Force(sid, clamp);
      if (res.has_value() && *res && self->active_changed_ != nullptr) {
        self->RecordChanged(sid, *self->active_changed_);
      }
    };
    bs.ops.release_clamp_fn = [guard, sid]() {
      std::scoped_lock<std::mutex> lk(guard->mu);
      SvppLpEngine* self = guard->engine;
      if (self == nullptr || self->live_state_ == nullptr) {
        return;
      }
      const auto res = self->live_state_->Release(sid);
      if (res.has_value() && *res && self->active_changed_ != nullptr) {
        self->RecordChanged(sid, *self->active_changed_);
      }
    };
    bs.ops.sink_domain = bs.sink_domain;

    bound_signals_.push_back(std::move(bs));
  }

  // 5-11. Apply overrides and bind switches, isolations, retentions, memories, PSTs, extensions,
  //       and optional global SystemC co-simulation callbacks.
  ApplySimstateAndCorruptionOverrides();
  BindPowerSwitches();
  BindIsolations();
  BindRetentions();
  BindMemories(design, array_comb_readers);
  BindPsts();
  BindLevelShiftersAndExtensions();
  if (options_.use_global_simcontext) {
    RegisterGlobalSimcontextBindings();
  }

  // 12. Run static UPF sign-off lint if enabled (`--lp-lint=warn|error`).
  if (options_.lint_mode != sim::LpLintMode::kOff) {
    RunStaticLint();
    if (options_.lint_mode == sim::LpLintMode::kError && !lint_findings_.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, fmt::format("UPF static lint failed with {} finding(s): {}",
                                               lint_findings_.size(), lint_findings_.front())));
    }
  }

  elaborated_ = true;
  return OkStatus();
}

void SvppLpEngine::CollectDomainSignals(std::string_view domain_name,
                                        std::vector<SignalId>& ids_out,
                                        std::vector<std::string>& paths_out) const {
  for (const BoundSignal& bs : bound_signals_) {
    if (bs.domain == domain_name && SignalAllowsCorruption(bs)) {
      ids_out.push_back(bs.id);
      paths_out.push_back(bs.hier_path);
    }
  }
}

}  // namespace svpp::lp::detail
