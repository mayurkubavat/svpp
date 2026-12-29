// =============================================================================
// kernel_gate_switch_eval.cpp — Switch Evaluation, Delay Flush & Kernel Hooks
// =============================================================================

/// @file kernel_gate_switch_eval.cpp
/// @brief Transistor/switch network evaluation, inertial/transport delay flush, and Kernel bridge
/// hooks.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_gate_switch_internal.hpp"
#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] bool LogicExactEqEval(const Logic4& a, const Logic4& b) noexcept {
  if (a.Width() != b.Width()) {
    return false;
  }
  for (uint32_t i = 0; i < a.Width(); ++i) {
    if (a.Bit(i) != b.Bit(i)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::pair<Bit4, Bit4> FirstDiffBitEval(const Logic4& from,
                                                     const Logic4& to) noexcept {
  const uint32_t w = std::min(from.Width(), to.Width());
  for (uint32_t i = 0; i < w; ++i) {
    if (from.Bit(i) != to.Bit(i)) {
      return {from.Bit(i), to.Bit(i)};
    }
  }
  return {w > 0u ? from.Bit(0) : Bit4::kX, w > 0u ? to.Bit(0) : Bit4::kX};
}

[[nodiscard]] ir::StrengthBit EvalSingleMosChannel(ir::StrengthBit in_bit, Bit4 ctrl_bit,
                                                   bool active_low, bool resistive) noexcept {
  const Bit4 eff_on =
      active_low ? (ctrl_bit == Bit4::kZero ? Bit4::kOne
                                            : (ctrl_bit == Bit4::kOne ? Bit4::kZero : Bit4::kX))
                 : ((ctrl_bit == Bit4::kOne || ctrl_bit == Bit4::kZero) ? ctrl_bit : Bit4::kX);
  if (eff_on == Bit4::kZero || in_bit.val == Bit4::kZ || (in_bit.s0 == 0u && in_bit.s1 == 0u)) {
    return ir::StrengthBit::HighZ();
  }
  const auto atten = [&](uint8_t s) noexcept -> uint8_t {
    return resistive ? ir::AttenuateResistiveStrength(s) : ir::AttenuateNonResistiveMosStrength(s);
  };
  const uint8_t s0 = atten(in_bit.s0);
  const uint8_t s1 = atten(in_bit.s1);
  if (eff_on == Bit4::kOne) {
    return ir::StrengthBit{.val = in_bit.val, .s0 = s0, .s1 = s1};
  }
  return ir::StrengthBit{.val = Bit4::kX, .s0 = s0, .s1 = s1};
}

[[nodiscard]] ir::DelayTuple AddTuples(const ir::DelayTuple& base, double base_scale,
                                       const ir::DelayTuple& inc, double inc_scale,
                                       ir::MtmCorner corner) {
  const size_t n = std::max({base.values.size(), inc.values.size(), size_t{1}});
  ir::DelayTuple out;
  out.values.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const double bv =
        base.Empty()
            ? 0.0
            : base.values[std::min(i, base.values.size() - 1u)].Select(corner) * base_scale;
    const double iv =
        inc.Empty() ? 0.0
                    : inc.values[std::min(i, inc.values.size() - 1u)].Select(corner) * inc_scale;
    out.values.push_back(ir::DelayTriplet::Single(bv + iv));
  }
  return out;
}

}  // namespace

void GateSwitchEngine::CommitResolvedNet(StateBuffer& state, uint32_t net_idx,
                                         const Logic4& new_logic,
                                         const std::vector<ir::StrengthBit>& new_sbits,
                                         ProcessId driver, uint64_t now) {
  const ir::SimNet& net = design_.nets[net_idx];
  const ir::NetStrengthDelayIR* nmeta = nullptr;
  if (const auto mit = net_meta_by_net_.find(net_idx); mit != net_meta_by_net_.end()) {
    nmeta = &net_meta_[mit->second];
  }

  if (nmeta != nullptr && nmeta->has_net_delay && delay_mode_ != GlsDelayMode::kZero) {
    const Logic4& prev = net_last_scheduled_[net_idx];
    if (LogicExactEqEval(prev, new_logic)) {
      net_resolved_[net_idx] = new_sbits;
      return;
    }
    const auto [from_b, to_b] = FirstDiffBitEval(prev, new_logic);
    const uint64_t dt =
        ComputeTransitionTicks(nmeta->net_delay, nmeta->unit_to_precision_scale, from_b, to_b);
    net_last_scheduled_[net_idx] = new_logic;
    const uint64_t gen = ++net_commit_gen_[net_idx];
    if (dt > 0u) {
      const uint64_t deliver_t = now + dt;
      pending_net_commits_[deliver_t].push_back(PendingNetCommit{
          .net = NetId(net_idx),
          .gen = gen,
          .value = new_logic,
          .sbits = new_sbits,
      });
      wake_fn_(deliver_t);
      return;
    }
  }

  const bool strength_changed = (net_resolved_[net_idx] != new_sbits);
  const bool logic_changed = !LogicExactEqEval(net_last_committed_[net_idx], new_logic);
  net_resolved_[net_idx] = new_sbits;
  net_last_committed_[net_idx] = new_logic;
  net_last_scheduled_[net_idx] = new_logic;

  if (logic_changed) {
    commit_fn_(net.signal, new_logic, driver);
  }
  if (!logic_changed && strength_changed && initialized_ && net.signal.IsValid() &&
      net.signal.Index() < mos_by_sig_.size()) {
    for (size_t sw_idx : mos_by_sig_[net.signal.Index()]) {
      EvalMosSwitch(state, sw_idx, now);
    }
  }
}

ir::StrengthBit GateSwitchEngine::ReadTerminalStrengthBit(const StateBuffer& state,
                                                          const ir::SignalBitRef& ref,
                                                          uint32_t bit_offset) const noexcept {
  const uint32_t pos = ref.lsb + bit_offset;
  if (ref.net.IsValid() && ref.net.Index() < net_resolved_.size() &&
      pos < net_resolved_[ref.net.Index()].size()) {
    return net_resolved_[ref.net.Index()][pos];
  }
  const Bit4 b = ReadTerminalBit(state, ref, bit_offset);
  return ir::StrengthBit::FromBit(b, ir::DriveStrengthPair{});
}

Bit4 GateSwitchEngine::ReadTerminalBit(const StateBuffer& state, const ir::SignalBitRef& ref,
                                       uint32_t bit_offset) const noexcept {
  if (!ref.signal.IsValid()) {
    return Bit4::kZ;
  }
  const auto val = state.ReadEffective(ref.signal);
  if (!val.has_value() || val->Width() == 0u) {
    return Bit4::kX;
  }
  const uint32_t pos = (ref.width == 1u) ? ref.lsb : (ref.lsb + bit_offset);
  return (pos < val->Width()) ? val->Bit(pos) : val->Bit(0);
}

void GateSwitchEngine::EvalMosSwitch(StateBuffer& state, size_t sw_idx, uint64_t now) {
  const ir::SwitchPrimitiveIR& sw = design_.gate_switch.switches[sw_idx];
  if (ir::IsPassiveBidiSwitch(sw.kind) || !sw.term_a.net.IsValid() || !sw.out_driver.IsValid()) {
    return;
  }
  const bool res = ir::IsResistiveSwitch(sw.kind);
  const bool is_cmos =
      (sw.kind == ir::SwitchPrimKind::kCmos || sw.kind == ir::SwitchPrimKind::kRcmos);
  const bool is_pmos =
      (sw.kind == ir::SwitchPrimKind::kPmos || sw.kind == ir::SwitchPrimKind::kRpmos);

  std::vector<ir::StrengthBit> out_sbits(sw.width);
  Logic4 out_logic = Logic4::Zero(sw.width, false);
  for (uint32_t b = 0; b < sw.width; ++b) {
    const ir::StrengthBit in_sb = ReadTerminalStrengthBit(state, sw.term_b, b);
    ir::StrengthBit ob = ir::StrengthBit::HighZ();
    if (is_cmos) {
      const Bit4 cn = sw.ctrl_n.has_value() ? ReadTerminalBit(state, *sw.ctrl_n, b) : Bit4::kX;
      const Bit4 cp = sw.ctrl_p.has_value() ? ReadTerminalBit(state, *sw.ctrl_p, b) : Bit4::kX;
      ir::StrengthBitAccum acc;
      acc.Add(EvalSingleMosChannel(in_sb, cn, /*active_low=*/false, res));
      acc.Add(EvalSingleMosChannel(in_sb, cp, /*active_low=*/true, res));
      ob = acc.Resolve(NetKind::kWire);
    } else {
      const Bit4 c = sw.ctrl_n.has_value() ? ReadTerminalBit(state, *sw.ctrl_n, b) : Bit4::kX;
      ob = EvalSingleMosChannel(in_sb, c, is_pmos, res);
    }
    out_sbits[b] = ob;
    out_logic.SetBit(b, ob.val);
  }

  const uint64_t dkey = ir::GateSwitchIR::MakeDriverKey(sw.term_a.net, sw.out_driver);
  if (!switch_delays_[sw_idx].Empty() && delay_mode_ != GlsDelayMode::kZero) {
    Logic4 prev = Logic4::AllZ(sw.width, false);
    if (const auto lit = drv_last_scheduled_.find(dkey); lit != drv_last_scheduled_.end()) {
      prev = lit->second;
    } else {
      const auto& cur_s = driver_strengths_[sw.term_a.net.Index()][sw.out_driver.Index()];
      for (uint32_t b = 0; b < sw.width && b < cur_s.size(); ++b) {
        prev.SetBit(b, cur_s[b].val);
      }
    }
    const auto [from_b, to_b] = FirstDiffBitEval(prev, out_logic);
    const uint64_t dt =
        ComputeTransitionTicks(switch_delays_[sw_idx], switch_scales_[sw_idx], from_b, to_b);
    drv_last_scheduled_.insert_or_assign(dkey, out_logic);
    const uint64_t gen = ++drv_write_gen_[dkey];
    if (dt > 0u) {
      const uint64_t deliver_t = now + dt;
      pending_drv_writes_[deliver_t].push_back(PendingDriverWrite{
          .net = sw.term_a.net,
          .driver = sw.out_driver,
          .proc = ProcessId::Invalid(),
          .gen = gen,
          .sbits = std::move(out_sbits),
      });
      wake_fn_(deliver_t);
      return;
    }
  }

  ApplyDriverStrength(state, sw.term_a.net, sw.out_driver, out_sbits, ProcessId::Invalid(), now);
}

void GateSwitchEngine::UpdatePassiveSwitchCtrl(StateBuffer& state, size_t sw_idx, uint64_t now,
                                               bool immediate) {
  const ir::SwitchPrimitiveIR& sw = design_.gate_switch.switches[sw_idx];
  if (!ir::IsPassiveBidiSwitch(sw.kind) || !sw.ctrl_n.has_value()) {
    return;
  }
  const bool active_low =
      (sw.kind == ir::SwitchPrimKind::kTranif0 || sw.kind == ir::SwitchPrimKind::kRtranif0);
  bool any_immediate_change = false;
  for (uint32_t b = 0; b < sw.width; ++b) {
    const Bit4 raw = ReadTerminalBit(state, *sw.ctrl_n, b);
    Bit4 eff = Bit4::kX;
    if (raw == Bit4::kOne) {
      eff = active_low ? Bit4::kZero : Bit4::kOne;
    } else if (raw == Bit4::kZero) {
      eff = active_low ? Bit4::kOne : Bit4::kZero;
    }
    const Bit4 prev = passive_ctrl_state_[sw_idx][b];
    if (prev == eff) {
      continue;
    }
    const uint64_t dt = immediate ? 0u
                                  : ComputeTransitionTicks(switch_delays_[sw_idx],
                                                           switch_scales_[sw_idx], prev, eff);
    const uint64_t gen = ++passive_ctrl_gen_[sw_idx][b];
    if (dt > 0u) {
      const uint64_t deliver_t = now + dt;
      pending_sw_ctrls_[deliver_t].push_back(PendingSwitchCtrl{
          .sw_idx = sw_idx,
          .bit = b,
          .gen = gen,
          .ctrl_state = eff,
      });
      wake_fn_(deliver_t);
    } else {
      passive_ctrl_state_[sw_idx][b] = eff;
      any_immediate_change = true;
    }
  }
  if (any_immediate_change && !immediate && sw.term_a.net.IsValid()) {
    ResolveNetOrComponent(state, sw.term_a.net, ProcessId::Invalid(), now);
  }
}

void GateSwitchEngine::OnSignalChanged(StateBuffer& state, SignalId sig, uint64_t now) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return;
  }
  for (size_t sw_idx : mos_by_sig_[sig.Index()]) {
    EvalMosSwitch(state, sw_idx, now);
  }
  for (size_t sw_idx : passive_by_ctrl_sig_[sig.Index()]) {
    UpdatePassiveSwitchCtrl(state, sw_idx, now, /*immediate=*/false);
  }
}

void GateSwitchEngine::FlushEventsAtTime(StateBuffer& state, uint64_t now) {
  if (const auto it = pending_drv_writes_.find(now); it != pending_drv_writes_.end()) {
    std::vector<PendingDriverWrite> evs = std::move(it->second);
    pending_drv_writes_.erase(it);
    for (const PendingDriverWrite& ev : evs) {
      const uint64_t dkey = ir::GateSwitchIR::MakeDriverKey(ev.net, ev.driver);
      if (drv_write_gen_[dkey] == ev.gen) {
        ApplyDriverStrength(state, ev.net, ev.driver, ev.sbits, ev.proc, now);
      }
    }
  }

  if (const auto it = pending_direct_writes_.find(now); it != pending_direct_writes_.end()) {
    std::vector<PendingDirectWrite> evs = std::move(it->second);
    pending_direct_writes_.erase(it);
    for (const PendingDirectWrite& ev : evs) {
      if (direct_write_gen_[ev.sig.raw] == ev.gen) {
        commit_fn_(ev.sig, ev.value, ProcessId::Invalid());
      }
    }
  }

  if (const auto it = pending_sw_ctrls_.find(now); it != pending_sw_ctrls_.end()) {
    std::vector<PendingSwitchCtrl> evs = std::move(it->second);
    pending_sw_ctrls_.erase(it);
    for (const PendingSwitchCtrl& ev : evs) {
      if (ev.sw_idx < passive_ctrl_gen_.size() && ev.bit < passive_ctrl_gen_[ev.sw_idx].size() &&
          passive_ctrl_gen_[ev.sw_idx][ev.bit] == ev.gen) {
        passive_ctrl_state_[ev.sw_idx][ev.bit] = ev.ctrl_state;
        const ir::SwitchPrimitiveIR& sw = design_.gate_switch.switches[ev.sw_idx];
        if (sw.term_a.net.IsValid()) {
          ResolveNetOrComponent(state, sw.term_a.net, ProcessId::Invalid(), now);
        }
      }
    }
  }

  if (const auto it = pending_net_commits_.find(now); it != pending_net_commits_.end()) {
    std::vector<PendingNetCommit> evs = std::move(it->second);
    pending_net_commits_.erase(it);
    for (const PendingNetCommit& ev : evs) {
      const size_t ni = ev.net.Index();
      if (ni < net_commit_gen_.size() && net_commit_gen_[ni] == ev.gen) {
        net_resolved_[ni] = ev.sbits;
        net_last_committed_[ni] = ev.value;
        commit_fn_(design_.nets[ni].signal, ev.value, ProcessId::Invalid());
      }
    }
  }

  if (const auto it = pending_trireg_decays_.find(now); it != pending_trireg_decays_.end()) {
    std::vector<PendingTriregDecay> evs = std::move(it->second);
    pending_trireg_decays_.erase(it);
    for (const PendingTriregDecay& ev : evs) {
      const size_t ni = ev.net.Index();
      if (ni < trireg_decay_gen_.size() && ev.bit < trireg_decay_gen_[ni].size() &&
          trireg_is_cap_[ni][ev.bit] && trireg_decay_gen_[ni][ev.bit] == ev.gen) {
        trireg_charge_[ni][ev.bit] = Bit4::kX;
        ResolveNetOrComponent(state, ev.net, ProcessId::Invalid(), now);
      }
    }
  }
}

std::optional<ir::StrengthBit> GateSwitchEngine::GetSignalBitStrength(SignalId sig,
                                                                      uint32_t bit) const noexcept {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::nullopt;
  }
  const NetId nid = design_.signals[sig.Index()].backing_net;
  if (!nid.IsValid() || nid.Index() >= net_resolved_.size() ||
      bit >= net_resolved_[nid.Index()].size()) {
    return std::nullopt;
  }
  return net_resolved_[nid.Index()][bit];
}

void GateSwitchEngine::CollectHookedSignals(std::vector<SignalId>& out) const {
  const size_t n_sigs = design_.signals.size();
  const size_t n_nets = design_.nets.size();
  const size_t start = out.size();
  auto add_sig = [&](SignalId s) {
    if (s.IsValid() && s.Index() < n_sigs) {
      out.push_back(s);
    }
  };
  auto add_net = [&](NetId n) {
    if (n.IsValid() && n.Index() < n_nets) {
      add_sig(design_.nets[n.Index()].signal);
    }
  };
  auto add_ref = [&](const ir::SignalBitRef& ref) {
    add_sig(ref.signal);
    add_net(ref.net);
  };

  for (const ir::SwitchPrimitiveIR& sw : design_.gate_switch.switches) {
    add_ref(sw.term_a);
    add_ref(sw.term_b);
    if (sw.ctrl_n.has_value()) {
      add_ref(*sw.ctrl_n);
    }
    if (sw.ctrl_p.has_value()) {
      add_ref(*sw.ctrl_p);
    }
  }
  for (const ir::PullPrimitiveIR& pull : design_.gate_switch.pulls) {
    add_ref(pull.target);
  }
  for (const ir::NetAliasIR& al : design_.gate_switch.aliases) {
    for (const ir::SignalBitRef& mem : al.members) {
      add_ref(mem);
    }
  }
  for (const ir::ArrayElemNetBridgeIR& br : design_.gate_switch.array_bridges) {
    add_sig(br.proxy_signal);
    add_net(br.proxy_net);
  }
  for (const ir::NetStrengthDelayIR& nm : net_meta_) {
    add_sig(nm.signal);
    add_net(nm.net);
  }
  for (const ir::DriverStrengthDelayIR& dm : driver_meta_) {
    add_sig(dm.direct_signal);
    add_net(dm.net);
    if (dm.proc.IsValid() && dm.proc.Index() < design_.processes.size()) {
      const ir::SimProcess& proc = design_.processes[dm.proc.Index()];
      for (SignalId wsig : proc.write_signals) {
        add_sig(wsig);
      }
      for (const ir::Sensitivity& sens : proc.sensitivity) {
        add_sig(sens.signal);
      }
    }
  }
  for (const ir::SimNet& net : design_.nets) {
    if (net.kind == NetKind::kTrireg || net.kind == NetKind::kSupply0 ||
        net.kind == NetKind::kSupply1 || net.kind == NetKind::kTri0 || net.kind == NetKind::kTri1) {
      add_sig(net.signal);
    }
  }

  const auto begin_it = out.begin() + static_cast<std::ptrdiff_t>(start);
  std::sort(begin_it, out.end(), [](SignalId a, SignalId b) noexcept { return a.raw < b.raw; });
  out.erase(std::unique(begin_it, out.end()), out.end());
}

size_t GateSwitchEngine::PrimitiveCount() const noexcept {
  return driver_meta_.size() + design_.gate_switch.switches.size();
}

std::optional<GateSwitchEngine::PrimitiveDelayView> GateSwitchEngine::GetPrimitiveDelay(
    size_t idx) const {
  if (idx < driver_meta_.size()) {
    const ir::DriverStrengthDelayIR& dm = driver_meta_[idx];
    return PrimitiveDelayView{
        .scope = dm.scope,
        .name = dm.prim_name,
        .delays = dm.delays,
        .scale = dm.unit_to_precision_scale,
    };
  }
  const size_t sw_i = idx - driver_meta_.size();
  if (sw_i < design_.gate_switch.switches.size()) {
    const ir::SwitchPrimitiveIR& sw = design_.gate_switch.switches[sw_i];
    return PrimitiveDelayView{
        .scope = sw.scope,
        .name = sw.inst_name,
        .delays = switch_delays_[sw_i],
        .scale = switch_scales_[sw_i],
    };
  }
  return std::nullopt;
}

bool GateSwitchEngine::PutPrimitiveDelay(size_t idx, const ir::DelayTuple& delays, double scale,
                                         bool append) {
  if (idx < driver_meta_.size()) {
    ir::DriverStrengthDelayIR& dm = driver_meta_[idx];
    if (append) {
      dm.delays = AddTuples(dm.delays, dm.unit_to_precision_scale, delays, scale, corner_);
      dm.unit_to_precision_scale = 1.0;
    } else {
      dm.delays = delays;
      dm.unit_to_precision_scale = scale;
    }
    dm.has_delay = !dm.delays.Empty();
    return true;
  }
  const size_t sw_i = idx - driver_meta_.size();
  if (sw_i < switch_delays_.size()) {
    if (append) {
      switch_delays_[sw_i] =
          AddTuples(switch_delays_[sw_i], switch_scales_[sw_i], delays, scale, corner_);
      switch_scales_[sw_i] = 1.0;
    } else {
      switch_delays_[sw_i] = delays;
      switch_scales_[sw_i] = scale;
    }
    return true;
  }
  return false;
}

std::optional<std::pair<ir::DelayTuple, double>> GateSwitchEngine::GetNetDelay(SignalId sig) const {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::nullopt;
  }
  const NetId nid = design_.signals[sig.Index()].backing_net;
  if (!nid.IsValid()) {
    return std::nullopt;
  }
  const auto it = net_meta_by_net_.find(nid.raw);
  if (it == net_meta_by_net_.end() || !net_meta_[it->second].has_net_delay) {
    return std::nullopt;
  }
  return std::make_pair(net_meta_[it->second].net_delay,
                        net_meta_[it->second].unit_to_precision_scale);
}

bool GateSwitchEngine::PutNetDelay(SignalId sig, const ir::DelayTuple& delays, double scale,
                                   bool append) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return false;
  }
  const NetId nid = design_.signals[sig.Index()].backing_net;
  if (!nid.IsValid()) {
    return false;
  }
  auto it = net_meta_by_net_.find(nid.raw);
  if (it == net_meta_by_net_.end()) {
    const size_t idx = net_meta_.size();
    net_meta_.push_back(ir::NetStrengthDelayIR{.net = nid, .signal = sig});
    it = net_meta_by_net_.emplace(nid.raw, idx).first;
  }
  ir::NetStrengthDelayIR& nm = net_meta_[it->second];
  if (append && nm.has_net_delay) {
    nm.net_delay = AddTuples(nm.net_delay, nm.unit_to_precision_scale, delays, scale, corner_);
    nm.unit_to_precision_scale = 1.0;
  } else {
    nm.net_delay = delays;
    nm.unit_to_precision_scale = scale;
  }
  nm.has_net_delay = !nm.net_delay.Empty();
  return true;
}

// =============================================================================
// Kernel & Kernel::Impl Integration Hooks
// =============================================================================

void Kernel::Impl::InitGateSwitch(const ir::SimDesign& design) {
  array_bridge_by_elem_.clear();
  array_bridge_by_proxy_sig_.clear();
  array_bridge_local_drive_.clear();
  if (!design.gate_switch.array_bridges.empty()) {
    array_bridge_by_elem_.reserve(design.gate_switch.array_bridges.size());
    array_bridge_by_proxy_sig_.reserve(design.gate_switch.array_bridges.size());
    array_bridge_local_drive_.reserve(design.gate_switch.array_bridges.size());
    for (size_t i = 0; i < design.gate_switch.array_bridges.size(); ++i) {
      const ir::ArrayElemNetBridgeIR& b = design.gate_switch.array_bridges[i];
      array_bridge_by_elem_.emplace(MakeArrayBridgeKey(b.array, b.linear_index), i);
      if (b.proxy_signal.IsValid()) {
        array_bridge_by_proxy_sig_.emplace(b.proxy_signal.raw, i);
      }
      const uint32_t w = (b.array.IsValid() && b.array.Index() < design.arrays.size())
                             ? design.arrays[b.array.Index()].elem_width
                             : 1u;
      array_bridge_local_drive_.push_back(Logic4::AllZ(w, false));
    }
  }
  bool has_trireg = false;
  for (const ir::SimNet& n : design.nets) {
    if (n.kind == NetKind::kTrireg) {
      has_trireg = true;
      break;
    }
  }
  if (!design.gate_switch.HasActiveFeatures() && !has_trireg) {
    return;
  }
  (void)EnsureGateSwitchEngine(design);
}

void Kernel::Impl::ApplyGateSwitchHookFlags() {
  if (gate_switch == nullptr || signal_hook_flags_.empty()) {
    return;
  }
  std::vector<SignalId> hooked;
  gate_switch->CollectHookedSignals(hooked);
  for (SignalId sid : hooked) {
    SetSignalHookFlag(sid, kHookGlsOrGateSwitch);
  }
}

GateSwitchEngine& Kernel::Impl::EnsureGateSwitchEngine(const ir::SimDesign& design) {
  if (gate_switch == nullptr) {
    ir::MtmCorner corner = owner_kernel_->options_.gls.corner;
    GlsDelayMode dmode = owner_kernel_->options_.gls.delay_mode;
    if (gls_timing != nullptr) {
      corner = gls_timing->EffectiveCorner();
      dmode = gls_timing->EffectiveDelayMode();
    } else {
      for (const std::string& raw : owner_kernel_->options_.plusargs) {
        const std::string_view arg = (!raw.empty() && raw[0] == '+')
                                         ? std::string_view(raw).substr(1u)
                                         : std::string_view(raw);
        if (arg == "mindelays") {
          corner = ir::MtmCorner::kMin;
        } else if (arg == "typdelays") {
          corner = ir::MtmCorner::kTyp;
        } else if (arg == "maxdelays") {
          corner = ir::MtmCorner::kMax;
        } else if (arg == "delay_mode_zero") {
          dmode = GlsDelayMode::kZero;
        } else if (arg == "delay_mode_unit") {
          dmode = GlsDelayMode::kUnit;
        }
      }
    }
    gate_switch = std::make_unique<GateSwitchEngine>(
        design, corner, dmode,
        [this, &design](SignalId sig, const Logic4& val, ProcessId drv) {
          const bool prev = in_gate_switch_commit_;
          in_gate_switch_commit_ = true;
          CommitSignalWrite(design, owner_kernel_->state_, sig, val, drv);
          in_gate_switch_commit_ = prev;
          if (const auto bit = array_bridge_by_proxy_sig_.find(sig.raw);
              bit != array_bridge_by_proxy_sig_.end() &&
              bit->second < design.gate_switch.array_bridges.size()) {
            const ir::ArrayElemNetBridgeIR& b = design.gate_switch.array_bridges[bit->second];
            const bool prev_arr = in_array_bridge_commit_;
            in_array_bridge_commit_ = true;
            CommitArrayWrite(owner_kernel_->state_, b.array, b.linear_index, val, std::nullopt, 0u);
            in_array_bridge_commit_ = prev_arr;
          }
        },
        [this](uint64_t target_time) { (void)time_wheel[target_time]; });
    ApplyGateSwitchHookFlags();
  }
  return *gate_switch;
}

void Kernel::Impl::InitGateSwitchAtZero(StateBuffer& state) {
  if (gate_switch == nullptr) {
    return;
  }
  const ir::SimDesign& design = owner_kernel_->design_;
  for (size_t i = 0; i < design.gate_switch.array_bridges.size(); ++i) {
    const ir::ArrayElemNetBridgeIR& b = design.gate_switch.array_bridges[i];
    if (!b.proxy_net.IsValid() || b.proxy_net.Index() >= design.nets.size()) {
      continue;
    }
    const NetKind nk = design.nets[b.proxy_net.Index()].kind;
    if (nk == NetKind::kTri0 || nk == NetKind::kTri1 || nk == NetKind::kSupply0 ||
        nk == NetKind::kSupply1 || nk == NetKind::kTrireg) {
      continue;
    }
    if (const auto cur = state.ReadArrayElem(b.array, b.linear_index); cur.has_value()) {
      // Defense-in-depth for net-backed unpacked array element alias bridges
      // (`wire`/`tri`/`wand`/`wor`/`triand`/`trior`): never install a permanent
      // strong `b.array_driver` at t=0 when the element is still at its uninitialized
      // net default (including 2-state fields inside packed-struct net arrays coerced
      // to 0 by StateBuffer).
      if ((nk == NetKind::kWire || nk == NetKind::kWand || nk == NetKind::kWor ||
           nk == NetKind::kTriand || nk == NetKind::kTrior) &&
          b.array.IsValid() && b.array.Index() < design.arrays.size()) {
        const ir::SimArray& arr = design.arrays[b.array.Index()];
        const uint32_t w = (arr.elem_width == 0u) ? 1u : arr.elem_width;
        Logic4 expected_init = arr.elem_init.Resize(w, arr.elem_signed);
        if (!arr.elem_four_state) {
          expected_init = expected_init.ToTwoState();
        }
        if (LogicExactEqEval(*cur, expected_init)) {
          continue;
        }
      }
      bool any_non_z = false;
      for (uint32_t bit = 0; bit < cur->Width(); ++bit) {
        if (cur->Bit(bit) != Bit4::kZ) {
          any_non_z = true;
          break;
        }
      }
      if (any_non_z) {
        if (i < array_bridge_local_drive_.size()) {
          array_bridge_local_drive_[i] =
              ResizeForAssign(*cur, array_bridge_local_drive_[i].Width(), false);
          gate_switch->OnNetDriverWrite(state, b.proxy_net, b.array_driver,
                                        array_bridge_local_drive_[i], ProcessId::Invalid(), 0u);
        } else {
          gate_switch->OnNetDriverWrite(state, b.proxy_net, b.array_driver, *cur,
                                        ProcessId::Invalid(), 0u);
        }
      }
    }
  }
  gate_switch->InitializeAtZero(state);
  for (const ir::ArrayElemNetBridgeIR& b : design.gate_switch.array_bridges) {
    const auto resolved = state.ReadEffective(b.proxy_signal);
    const auto cur = state.ReadArrayElem(b.array, b.linear_index);
    if (resolved.has_value() && cur.has_value() && *resolved != *cur) {
      const bool prev_arr = in_array_bridge_commit_;
      in_array_bridge_commit_ = true;
      CommitArrayWrite(state, b.array, b.linear_index, *resolved, std::nullopt, 0u);
      in_array_bridge_commit_ = prev_arr;
    }
  }
}

void Kernel::Impl::OnGateSwitchNetDriverWrite(StateBuffer& state, NetId net_id, DriverId drv_id,
                                              const Logic4& slice_val, ProcessId driver,
                                              uint64_t now) {
  if (gate_switch != nullptr) {
    gate_switch->OnNetDriverWrite(state, net_id, drv_id, slice_val, driver, now);
  }
}

bool Kernel::Impl::InterceptGateSwitchDirectWrite(StateBuffer& state, SignalId sig,
                                                  const Logic4& new_val, ProcessId driver,
                                                  uint64_t now) {
  if (gate_switch == nullptr) {
    return false;
  }
  return gate_switch->InterceptDirectDriverWrite(state, sig, new_val, driver, now);
}

void Kernel::Impl::NotifyGateSwitchSignalChanged(StateBuffer& state, SignalId sig, uint64_t now) {
  if (gate_switch != nullptr) {
    gate_switch->OnSignalChanged(state, sig, now);
  }
}

void Kernel::Impl::FlushGateSwitchEventsAtTime(StateBuffer& state, uint64_t now) {
  if (gate_switch != nullptr) {
    gate_switch->FlushEventsAtTime(state, now);
  }
}

size_t Kernel::GateSwitchPrimitiveCount() const noexcept {
  if (impl_->gate_switch != nullptr) {
    return impl_->gate_switch->PrimitiveCount();
  }
  return design_.gate_switch.driver_meta.size() + design_.gate_switch.switches.size();
}

std::optional<std::pair<ir::DelayTuple, double>> Kernel::GetGateSwitchPrimitiveDelay(
    size_t idx, ScopeId* out_scope, std::string* out_name) const {
  if (impl_->gate_switch != nullptr) {
    auto view = impl_->gate_switch->GetPrimitiveDelay(idx);
    if (!view.has_value()) {
      return std::nullopt;
    }
    if (out_scope != nullptr) {
      *out_scope = view->scope;
    }
    if (out_name != nullptr) {
      *out_name = view->name;
    }
    return std::make_pair(std::move(view->delays), view->scale);
  }
  if (idx < design_.gate_switch.driver_meta.size()) {
    const auto& dm = design_.gate_switch.driver_meta[idx];
    if (out_scope != nullptr) {
      *out_scope = dm.scope;
    }
    if (out_name != nullptr) {
      *out_name = dm.prim_name;
    }
    return std::make_pair(dm.delays, dm.unit_to_precision_scale);
  }
  const size_t sw_i = idx - design_.gate_switch.driver_meta.size();
  if (sw_i < design_.gate_switch.switches.size()) {
    const auto& sw = design_.gate_switch.switches[sw_i];
    if (out_scope != nullptr) {
      *out_scope = sw.scope;
    }
    if (out_name != nullptr) {
      *out_name = sw.inst_name;
    }
    return std::make_pair(sw.delays, sw.unit_to_precision_scale);
  }
  return std::nullopt;
}

bool Kernel::PutGateSwitchPrimitiveDelay(size_t idx, const ir::DelayTuple& delays, double scale,
                                         bool append) {
  GateSwitchEngine& eng = impl_->EnsureGateSwitchEngine(design_);
  const bool ok = eng.PutPrimitiveDelay(idx, delays, scale, append);
  if (ok) {
    impl_->ApplyGateSwitchHookFlags();
  }
  return ok;
}

std::optional<std::pair<ir::DelayTuple, double>> Kernel::GetGateSwitchNetDelay(SignalId sig) const {
  if (impl_->gate_switch != nullptr) {
    return impl_->gate_switch->GetNetDelay(sig);
  }
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::nullopt;
  }
  const NetId nid = design_.signals[sig.Index()].backing_net;
  if (!nid.IsValid()) {
    return std::nullopt;
  }
  const auto it = design_.gate_switch.net_meta_by_net.find(nid.raw);
  if (it == design_.gate_switch.net_meta_by_net.end() ||
      !design_.gate_switch.net_meta[it->second].has_net_delay) {
    return std::nullopt;
  }
  const auto& nm = design_.gate_switch.net_meta[it->second];
  return std::make_pair(nm.net_delay, nm.unit_to_precision_scale);
}

bool Kernel::PutGateSwitchNetDelay(SignalId sig, const ir::DelayTuple& delays, double scale,
                                   bool append) {
  GateSwitchEngine& eng = impl_->EnsureGateSwitchEngine(design_);
  const bool ok = eng.PutNetDelay(sig, delays, scale, append);
  if (ok) {
    impl_->ApplyGateSwitchHookFlags();
  }
  return ok;
}

std::optional<ir::StrengthBit> Kernel::GetSignalBitStrength(SignalId sig,
                                                            uint32_t bit) const noexcept {
  if (impl_->gate_switch != nullptr) {
    return impl_->gate_switch->GetSignalBitStrength(sig, bit);
  }
  return std::nullopt;
}

}  // namespace svpp::sim
