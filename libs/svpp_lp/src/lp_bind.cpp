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
    bool excluded = false;
    for (const std::string& ex : excls) {
      if (UpfPathMatches(hier_path, ex, intent_.design_top)) {
        excluded = true;
        break;
      }
    }
    if (excluded) {
      continue;
    }
    if (elems.empty()) {
      return true;
    }
    for (const std::string& el : elems) {
      if (UpfPathMatches(hier_path, el, intent_.design_top)) {
        return true;
      }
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

Status SvppLpEngine::OnElaborateImpl(const ir::SimDesign& design, StateBuffer& state) {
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
  active_group_states_.clear();
  prev_group_states_.clear();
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
      const std::string low = ToLowerCopy(nname);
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

  // 4. Bind every packed SV signal onto `sc_lp::external_var_ops`.
  bound_signals_.reserve(design.signals.size());
  for (const ir::SimSignal& sig : design.signals) {
    BoundSignal bs;
    bs.id = sig.id;
    bs.hier_path = sig.full_path;
    bs.width = sig.width;
    bs.is_signed = sig.is_signed;
    bs.four_state = sig.four_state;
    bs.is_sequential = (sig.id.Index() < is_seq.size()) && is_seq[sig.id.Index()];
    bs.domain = FindDomainForPath(sig.full_path);
    bs.is_input_port = sig.is_input_port;
    bs.is_retained = IsElementRetained(sig.full_path);
    bs.retained_shadow = std::make_shared<Logic4>(
        state.ReadDriven(sig.id).value_or(Logic4::Zero(sig.width, sig.is_signed)));

    // Determine cross-domain sink if a process in another power domain reads this signal.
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
    bs.ops.read_bool_fn = [this, sid]() -> bool {
      if (live_state_ == nullptr) {
        return false;
      }
      const auto v = live_state_->ReadEffective(sid);
      return v.has_value() && v->IsKnown() && v->IsTrue();
    };
    bs.ops.write_bool_fn = [this, sid, w, sg](bool v) {
      if (live_state_ == nullptr) {
        return;
      }
      const auto res = live_state_->Deposit(sid, Logic4::FromU64(w, v ? 1u : 0u, sg));
      if (res.has_value() && *res && active_changed_ != nullptr) {
        RecordChanged(sid, *active_changed_);
      }
    };
    bs.ops.save_fn = [this, sid, shadow]() {
      if (live_state_ == nullptr) {
        return;
      }
      if (const auto v = live_state_->ReadDriven(sid); v.has_value()) {
        *shadow = *v;
      }
    };
    bs.ops.restore_fn = [this, sid, shadow]() {
      if (live_state_ == nullptr) {
        return;
      }
      const auto res = live_state_->Deposit(sid, *shadow);
      if (res.has_value() && *res && active_changed_ != nullptr) {
        RecordChanged(sid, *active_changed_);
      }
    };
    bs.ops.corrupt_fn = [this, sid, w, sg, fs](sc_lp::corrupt_policy_e /*pol*/, uint64_t seed) {
      if (live_state_ == nullptr) {
        return;
      }
      const Logic4 cur = live_state_->ReadDriven(sid).value_or(Logic4::Zero(w, sg));
      const Logic4 corrupted = ComputeCorruptValue(cur, w, sg, fs, options_.corrupt_policy, seed);
      const auto res = live_state_->Deposit(sid, corrupted);
      if (res.has_value() && *res && active_changed_ != nullptr) {
        RecordChanged(sid, *active_changed_);
      }
    };
    bs.ops.clamp_fn = [this, sid, w, sg](sc_lp::clamp_value_e cv) {
      if (live_state_ == nullptr) {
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
          clamp = live_state_->ReadEffective(sid).value_or(Logic4::Zero(w, sg));
          break;
      }
      const auto res = live_state_->Force(sid, clamp);
      if (res.has_value() && *res && active_changed_ != nullptr) {
        RecordChanged(sid, *active_changed_);
      }
    };
    bs.ops.release_clamp_fn = [this, sid]() {
      if (live_state_ == nullptr) {
        return;
      }
      const auto res = live_state_->Release(sid);
      if (res.has_value() && *res && active_changed_ != nullptr) {
        RecordChanged(sid, *active_changed_);
      }
    };
    bs.ops.sink_domain = bs.sink_domain;

    bound_signals_.push_back(std::move(bs));
  }

  // 5. Apply `set_simstate_behavior` and `sim_corruption_control` overrides.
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

  // 6. Bind power switches.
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

  // 7. Bind isolation strategies onto SV signals (`StateBuffer::Force`/`Release`).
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

  // 8. Bind retention strategies onto SV registers.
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
        const std::string low = ToLowerCopy(tok);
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

    for (size_t idx = 0; idx < bound_signals_.size(); ++idx) {
      std::string edom;
      if (IsElementRetained(bound_signals_[idx].hier_path, &edom) && edom == ret_def.domain) {
        br.bound_sig_indices.push_back(idx);
      }
    }
    retentions_.push_back(std::move(br));
  }

  // 9. Bind SV unpacked arrays onto dual-rail SRAM `sc_lp::memory_array_ops`.
  bound_memories_.reserve(design.arrays.size());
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
        bool excluded = false;
        for (const std::string& ex : excls) {
          if (UpfPathMatches(arr.full_path, ex, intent_.design_top)) {
            excluded = true;
            break;
          }
        }
        if (excluded) {
          continue;
        }
        bool elem_ok = elems.empty();
        for (const std::string& el : elems) {
          if (UpfPathMatches(arr.full_path, el, intent_.design_top)) {
            elem_ok = true;
            break;
          }
        }
        if (elem_ok) {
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
    bm.ops.snapshot_fn = [this, aid, ec, ew, es, snap]() {
      if (live_state_ == nullptr) {
        return;
      }
      snap->clear();
      snap->reserve(ec);
      for (uint32_t i = 0; i < ec; ++i) {
        snap->push_back(live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es)));
      }
    };
    bm.ops.check_write_disturb_fn = [this, aid, ec, ew, es, efs, snap](
                                        sc_lp::corrupt_policy_e /*pol*/, uint64_t seed) -> bool {
      if (live_state_ == nullptr || snap->size() != ec) {
        return false;
      }
      bool disturbed = false;
      for (uint32_t i = 0; i < ec; ++i) {
        const Logic4 cur = live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es));
        if (!Logic4EqualsExact(cur, (*snap)[i])) {
          disturbed = true;
          const Logic4 bad = ComputeCorruptValue(cur, ew, es, efs, options_.corrupt_policy,
                                                 seed ^ (static_cast<uint64_t>(i) + 1u));
          [[maybe_unused]] const auto wr = live_state_->WriteArrayElem(aid, i, bad);
          (*snap)[i] = bad;
        }
      }
      return disturbed;
    };
    bm.ops.corrupt_array_fn = [this, aid, ec, ew, es, efs](sc_lp::corrupt_policy_e /*pol*/,
                                                           uint64_t seed) {
      if (live_state_ == nullptr) {
        return;
      }
      for (uint32_t i = 0; i < ec; ++i) {
        const Logic4 cur = live_state_->ReadArrayElem(aid, i).value_or(Logic4::Zero(ew, es));
        const Logic4 bad = ComputeCorruptValue(cur, ew, es, efs, options_.corrupt_policy,
                                               seed ^ (static_cast<uint64_t>(i) + 1u));
        [[maybe_unused]] const auto wr = live_state_->WriteArrayElem(aid, i, bad);
      }
    };

    bound_memories_.push_back(std::move(bm));
  }

  // 10. Initialize PST tracking tables.
  for (const auto& [pname, pdef] : intent_.psts) {
    RuntimePst rp;
    rp.name = pname;
    for (const auto& [row_name, _] : pdef.states) {
      rp.legal_states.push_back(row_name);
    }
    psts_.emplace(pname, std::move(rp));
  }

  // 10b. Bind UPF 3.1 level shifters, cell mappings (`map_*`), and `bind_checker` hooks.
  BindLevelShiftersAndExtensions();

  // 11. In global SystemC co-sim mode, register all SV `external_var_ops` & `memory_array_ops`
  //     into `sc_lp::sclp_simcontext::instance()` and install a domain observer so SystemC
  //     UPF transitions emit `PowerDomainEvent`s into `svl`'s `WaveDb`!
  if (options_.use_global_simcontext) {
    std::scoped_lock<std::mutex> lock(LpGlobalMutex());
    auto& gctx = sc_lp::sclp_simcontext::instance();
    gctx.set_corrupt_policy(ToSclpPolicy(options_.corrupt_policy), options_.seed);
    for (const BoundSignal& bs : bound_signals_) {
      gctx.register_external_var(bs.ops);
    }
    for (const BoundMemory& bm : bound_memories_) {
      gctx.register_memory_array(bm.ops);
    }
    gctx.add_domain_observer(
        [this](const sc_lp::sclp_runtime_domain& dom, sc_lp::domain_event_e ev) {
          sim::PowerDomainEvent pev;
          pev.time = last_time_;
          pev.delta = last_delta_;
          pev.domain = dom.name;
          if (const auto dit = domains_.find(dom.name); dit != domains_.end()) {
            pev.switch_name = dit->second.controlling_switch;
          }
          switch (ev) {
            case sc_lp::domain_event_e::ENTER_CORRUPT:
              pev.kind = sim::LpDomainEventKind::kEnterCorrupt;
              pev.detail = fmt::format("UPF power collapse of domain '{}' ({})", dom.name,
                                       sc_lp::to_cstr(dom.simstate));
              CollectDomainSignals(dom.name, pev.affected_signals, pev.affected_paths);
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
              CollectDomainSignals(dom.name, pev.affected_signals, pev.affected_paths);
              break;
          }
          EmitEvent(std::move(pev));
        });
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
