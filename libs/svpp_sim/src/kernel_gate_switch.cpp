// =============================================================================
// kernel_gate_switch.cpp — IEEE 1800-2023 §6.6 / §10.11 / §28 Runtime Engine
// =============================================================================

/// @file kernel_gate_switch.cpp
/// @brief IEEE 1800-2023 §6.6 / §10.11 / §28 gate, switch, strength, trireg, and alias runtime
/// engine.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <optional>
#include <queue>
#include <utility>
#include <vector>

#include "kernel_gate_switch_internal.hpp"
#include "kernel_ops_internal.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] uint64_t RoundToNonNegTicks(double v) noexcept {
  return detail::SafeDoubleToU64(v);
}

[[nodiscard]] bool LogicExactEq(const Logic4& a, const Logic4& b) noexcept {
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

[[nodiscard]] std::pair<Bit4, Bit4> FirstDiffBit(const Logic4& from, const Logic4& to) noexcept {
  const uint32_t w = std::min(from.Width(), to.Width());
  for (uint32_t i = 0; i < w; ++i) {
    if (from.Bit(i) != to.Bit(i)) {
      return {from.Bit(i), to.Bit(i)};
    }
  }
  return {w > 0u ? from.Bit(0) : Bit4::kX, w > 0u ? to.Bit(0) : Bit4::kX};
}

[[nodiscard]] NetKind MergeWiredNetKind(NetKind a, NetKind b) noexcept {
  if (a == NetKind::kSupply0 || b == NetKind::kSupply0) {
    return NetKind::kSupply0;
  }
  if (a == NetKind::kSupply1 || b == NetKind::kSupply1) {
    return NetKind::kSupply1;
  }
  if (a == NetKind::kWand || b == NetKind::kWand) {
    return NetKind::kWand;
  }
  if (a == NetKind::kWor || b == NetKind::kWor) {
    return NetKind::kWor;
  }
  if (a == NetKind::kTriand || b == NetKind::kTriand) {
    return NetKind::kTriand;
  }
  if (a == NetKind::kTrior || b == NetKind::kTrior) {
    return NetKind::kTrior;
  }
  return a;
}

}  // namespace

GateSwitchEngine::GateSwitchEngine(const ir::SimDesign& design, ir::MtmCorner corner,
                                   GlsDelayMode delay_mode, CommitSignalFn commit_fn,
                                   ScheduleWakeFn wake_fn)
    : design_(design),
      corner_(corner),
      delay_mode_(delay_mode),
      commit_fn_(std::move(commit_fn)),
      wake_fn_(std::move(wake_fn)),
      net_meta_(design.gate_switch.net_meta),
      net_meta_by_net_(design.gate_switch.net_meta_by_net),
      driver_meta_(design.gate_switch.driver_meta),
      driver_meta_by_key_(design.gate_switch.driver_meta_by_key),
      driver_meta_by_proc_(design.gate_switch.driver_meta_by_proc) {
  const size_t n_nets = design_.nets.size();
  const size_t n_sigs = design_.signals.size();

  driver_strengths_.resize(n_nets);
  net_resolved_.resize(n_nets);
  net_last_committed_.reserve(n_nets);
  trireg_charge_.resize(n_nets);
  trireg_is_cap_.resize(n_nets);
  trireg_decay_gen_.resize(n_nets);
  net_commit_gen_.assign(n_nets, 0u);
  resolving_net_.assign(n_nets, 0u);
  net_last_scheduled_.reserve(n_nets);

  for (size_t ni = 0; ni < n_nets; ++ni) {
    const ir::SimNet& net = design_.nets[ni];
    driver_strengths_[ni].resize(net.drivers.size());
    for (size_t di = 0; di < net.drivers.size(); ++di) {
      driver_strengths_[ni][di].assign(net.drivers[di].width, ir::StrengthBit::HighZ());
    }
    const Logic4 init_v = (net.signal.IsValid() && net.signal.Index() < n_sigs)
                              ? design_.signals[net.signal.Index()].init_val
                              : Logic4::AllZ(net.width, false);
    net_last_committed_.push_back(init_v);
    net_last_scheduled_.push_back(init_v);

    net_resolved_[ni].resize(net.width, ir::StrengthBit::HighZ());
    ir::StrengthLevel cap_str = ir::StrengthLevel::kMedium;
    if (const auto mit = net_meta_by_net_.find(static_cast<uint32_t>(ni));
        mit != net_meta_by_net_.end()) {
      cap_str = net_meta_[mit->second].charge_strength;
    }
    for (uint32_t b = 0; b < net.width; ++b) {
      if (net.kind == NetKind::kSupply0) {
        net_resolved_[ni][b] = ir::StrengthBit{.val = Bit4::kZero, .s0 = 7u, .s1 = 0u};
      } else if (net.kind == NetKind::kSupply1) {
        net_resolved_[ni][b] = ir::StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = 7u};
      } else if (net.kind == NetKind::kTri0) {
        net_resolved_[ni][b] = ir::StrengthBit{.val = Bit4::kZero, .s0 = 5u, .s1 = 0u};
      } else if (net.kind == NetKind::kTri1) {
        net_resolved_[ni][b] = ir::StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = 5u};
      } else if (net.kind == NetKind::kTrireg) {
        const auto cs = static_cast<uint8_t>(cap_str);
        net_resolved_[ni][b] = ir::StrengthBit{.val = Bit4::kX, .s0 = cs, .s1 = cs};
      }
    }
    if (net.kind == NetKind::kTrireg) {
      trireg_charge_[ni].assign(net.width, Bit4::kX);
      trireg_is_cap_[ni].assign(net.width, true);
      trireg_decay_gen_[ni].assign(net.width, 0u);
    }
  }

  // Seed permanent `pullup` / `pulldown` driver strengths.
  for (const ir::PullPrimitiveIR& pull : design_.gate_switch.pulls) {
    if (!pull.target.net.IsValid() || !pull.driver.IsValid()) {
      continue;
    }
    const size_t ni = pull.target.net.Index();
    const size_t di = pull.driver.Index();
    if (ni < driver_strengths_.size() && di < driver_strengths_[ni].size()) {
      const auto str_u = static_cast<uint8_t>(pull.strength);
      const ir::StrengthBit sb = pull.is_pullup
                                     ? ir::StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = str_u}
                                     : ir::StrengthBit{.val = Bit4::kZero, .s0 = str_u, .s1 = 0u};
      driver_strengths_[ni][di].assign(driver_strengths_[ni][di].size(), sb);
    }
  }

  // Copy switch delays for live VPI mutation.
  const size_t n_sw = design_.gate_switch.switches.size();
  switch_delays_.resize(n_sw);
  switch_scales_.resize(n_sw, 1.0);
  passive_ctrl_state_.resize(n_sw);
  passive_ctrl_gen_.resize(n_sw);
  for (size_t si = 0; si < n_sw; ++si) {
    const ir::SwitchPrimitiveIR& sw = design_.gate_switch.switches[si];
    switch_delays_[si] = sw.delays;
    switch_scales_[si] = sw.unit_to_precision_scale;
    if (ir::IsPassiveBidiSwitch(sw.kind)) {
      const Bit4 init_c =
          (sw.kind == ir::SwitchPrimKind::kTran || sw.kind == ir::SwitchPrimKind::kRtran)
              ? Bit4::kOne
              : Bit4::kZero;
      passive_ctrl_state_[si].assign(sw.width, init_c);
      passive_ctrl_gen_[si].assign(sw.width, 0u);
    }
  }

  BuildTopology();
}

void GateSwitchEngine::BuildTopology() {
  const size_t n_nets = design_.nets.size();
  const size_t n_sigs = design_.signals.size();
  net_to_comp_.assign(n_nets, UINT32_MAX);
  mos_by_sig_.assign(n_sigs, {});
  passive_by_ctrl_sig_.assign(n_sigs, {});

  // 1. Index signal sensitivity for MOS switches and passive switch controls.
  auto add_unique = [](std::vector<size_t>& vec, size_t idx) {
    if (std::ranges::find(vec, idx) == vec.end()) {
      vec.push_back(idx);
    }
  };
  for (size_t si = 0; si < design_.gate_switch.switches.size(); ++si) {
    const ir::SwitchPrimitiveIR& sw = design_.gate_switch.switches[si];
    if (!ir::IsPassiveBidiSwitch(sw.kind)) {
      if (sw.term_b.signal.IsValid() && sw.term_b.signal.Index() < n_sigs) {
        add_unique(mos_by_sig_[sw.term_b.signal.Index()], si);
      }
      if (sw.ctrl_n.has_value() && sw.ctrl_n->signal.IsValid() &&
          sw.ctrl_n->signal.Index() < n_sigs) {
        add_unique(mos_by_sig_[sw.ctrl_n->signal.Index()], si);
      }
      if (sw.ctrl_p.has_value() && sw.ctrl_p->signal.IsValid() &&
          sw.ctrl_p->signal.Index() < n_sigs) {
        add_unique(mos_by_sig_[sw.ctrl_p->signal.Index()], si);
      }
    } else if (sw.ctrl_n.has_value() && sw.ctrl_n->signal.IsValid() &&
               sw.ctrl_n->signal.Index() < n_sigs) {
      add_unique(passive_by_ctrl_sig_[sw.ctrl_n->signal.Index()], si);
    }
  }

  // 2. Build net-level undirected adjacency for passive switches & `alias` statements.
  std::vector<std::vector<uint32_t>> net_adj(n_nets);
  std::vector<uint8_t> self_linked(n_nets, 0u);
  auto link_nets = [&](NetId a, NetId b) {
    if (!a.IsValid() || !b.IsValid() || a.Index() >= n_nets || b.Index() >= n_nets) {
      return;
    }
    if (a == b) {
      self_linked[a.Index()] = 1u;
      return;
    }
    net_adj[a.Index()].push_back(static_cast<uint32_t>(b.Index()));
    net_adj[b.Index()].push_back(static_cast<uint32_t>(a.Index()));
  };
  for (const ir::SwitchPrimitiveIR& sw : design_.gate_switch.switches) {
    if (ir::IsPassiveBidiSwitch(sw.kind)) {
      link_nets(sw.term_a.net, sw.term_b.net);
    }
  }
  for (const ir::NetAliasIR& al : design_.gate_switch.aliases) {
    for (size_t i = 1u; i < al.members.size(); ++i) {
      link_nets(al.members[0].net, al.members[i].net);
    }
  }

  // 3. Connected components BFS -> construct bit-level `SwitchComponent` graphs.
  for (uint32_t start = 0; start < n_nets; ++start) {
    if ((net_adj[start].empty() && self_linked[start] == 0u) || net_to_comp_[start] != UINT32_MAX) {
      continue;
    }
    const auto comp_id = static_cast<uint32_t>(components_.size());
    SwitchComponent comp;
    std::queue<uint32_t> q;
    q.push(start);
    net_to_comp_[start] = comp_id;
    while (!q.empty()) {
      const uint32_t u = q.front();
      q.pop();
      comp.nets.push_back(u);
      for (uint32_t v : net_adj[u]) {
        if (net_to_comp_[v] == UINT32_MAX) {
          net_to_comp_[v] = comp_id;
          q.push(v);
        }
      }
    }
    for (uint32_t ni : comp.nets) {
      const uint32_t w = design_.nets[ni].width;
      for (uint32_t b = 0; b < w; ++b) {
        const auto nid = static_cast<uint32_t>(comp.nodes.size());
        comp.nodes.emplace_back(ni, b);
        comp.node_id_by_net_bit.emplace(PackNetBit(ni, b), nid);
      }
    }
    components_.push_back(std::move(comp));
  }

  // 4. Populate bit-level edges in each component & compute alias equivalence net kinds.
  for (size_t si = 0; si < design_.gate_switch.switches.size(); ++si) {
    const ir::SwitchPrimitiveIR& sw = design_.gate_switch.switches[si];
    if (!ir::IsPassiveBidiSwitch(sw.kind) || !sw.term_a.net.IsValid() || !sw.term_b.net.IsValid()) {
      continue;
    }
    const uint32_t cid = net_to_comp_[sw.term_a.net.Index()];
    if (cid == UINT32_MAX) {
      continue;
    }
    SwitchComponent& comp = components_[cid];
    for (uint32_t b = 0; b < sw.width; ++b) {
      const auto ia =
          comp.node_id_by_net_bit.find(PackNetBit(sw.term_a.net.raw, sw.term_a.lsb + b));
      const auto ib =
          comp.node_id_by_net_bit.find(PackNetBit(sw.term_b.net.raw, sw.term_b.lsb + b));
      if (ia != comp.node_id_by_net_bit.end() && ib != comp.node_id_by_net_bit.end()) {
        comp.edges.push_back(BidiEdge{
            .node_a = ia->second,
            .node_b = ib->second,
            .is_alias = false,
            .is_resistive = ir::IsResistiveSwitch(sw.kind),
            .sw_idx = si,
            .sw_bit = b,
        });
      }
    }
  }
  for (const ir::NetAliasIR& al : design_.gate_switch.aliases) {
    if (al.members.size() < 2u || !al.members[0].net.IsValid()) {
      continue;
    }
    const uint32_t cid = net_to_comp_[al.members[0].net.Index()];
    if (cid == UINT32_MAX) {
      continue;
    }
    SwitchComponent& comp = components_[cid];
    for (size_t m = 1u; m < al.members.size(); ++m) {
      if (!al.members[m].net.IsValid()) {
        continue;
      }
      for (uint32_t b = 0; b < al.width; ++b) {
        const auto ia =
            comp.node_id_by_net_bit.find(PackNetBit(al.members[0].net.raw, al.members[0].lsb + b));
        const auto ib =
            comp.node_id_by_net_bit.find(PackNetBit(al.members[m].net.raw, al.members[m].lsb + b));
        if (ia != comp.node_id_by_net_bit.end() && ib != comp.node_id_by_net_bit.end()) {
          comp.edges.push_back(BidiEdge{
              .node_a = ia->second,
              .node_b = ib->second,
              .is_alias = true,
              .is_resistive = false,
          });
        }
      }
    }
  }

  // Propagate wired net kinds (`wand`/`wor`/`triand`/`trior`/`supply*`) across `alias` classes.
  resolving_comp_.assign(components_.size(), 0u);
  for (SwitchComponent& comp : components_) {
    const size_t nn = comp.nodes.size();
    comp.alias_net_kind.resize(nn);
    for (size_t i = 0; i < nn; ++i) {
      comp.alias_net_kind[i] = design_.nets[comp.nodes[i].first].kind;
    }
    bool changed = true;
    while (changed) {
      changed = false;
      for (const BidiEdge& e : comp.edges) {
        if (!e.is_alias) {
          continue;
        }
        const NetKind merged =
            MergeWiredNetKind(comp.alias_net_kind[e.node_a], comp.alias_net_kind[e.node_b]);
        if (comp.alias_net_kind[e.node_a] != merged) {
          comp.alias_net_kind[e.node_a] = merged;
          changed = true;
        }
        if (comp.alias_net_kind[e.node_b] != merged) {
          comp.alias_net_kind[e.node_b] = merged;
          changed = true;
        }
      }
    }
  }
}

void GateSwitchEngine::InitializeAtZero(StateBuffer& state) {
  initialized_ = true;

  // 1. Seed initial control states for passive switches (`tranif0`/`tranif1`/`rtranif*`).
  for (size_t si = 0; si < design_.gate_switch.switches.size(); ++si) {
    if (ir::IsPassiveBidiSwitch(design_.gate_switch.switches[si].kind)) {
      UpdatePassiveSwitchCtrl(state, si, 0u, /*immediate=*/true);
    }
  }

  // 2. Resolve nets with permanent `pullup`/`pulldown`, `supply0`/`supply1`, or switch components.
  for (const ir::PullPrimitiveIR& pull : design_.gate_switch.pulls) {
    if (pull.target.net.IsValid()) {
      ResolveNetOrComponent(state, pull.target.net, ProcessId::Invalid(), 0u);
    }
  }
  for (size_t ni = 0; ni < design_.nets.size(); ++ni) {
    const NetKind nk = design_.nets[ni].kind;
    if (nk == NetKind::kSupply0 || nk == NetKind::kSupply1 || nk == NetKind::kTri0 ||
        nk == NetKind::kTri1) {
      ResolveNetOrComponent(state, NetId(static_cast<uint32_t>(ni)), ProcessId::Invalid(), 0u);
    }
  }

  // 3. Initial evaluation of all directed MOS switches.
  for (size_t si = 0; si < design_.gate_switch.switches.size(); ++si) {
    if (!ir::IsPassiveBidiSwitch(design_.gate_switch.switches[si].kind)) {
      EvalMosSwitch(state, si, 0u);
    }
  }

  // 4. Resolve all passive switch & alias components.
  for (size_t ci = 0; ci < components_.size(); ++ci) {
    ResolveComponent(state, ci, ProcessId::Invalid(), 0u);
  }
}

uint64_t GateSwitchEngine::ComputeTransitionTicks(const ir::DelayTuple& tup, double scale,
                                                  Bit4 from, Bit4 to) const noexcept {
  if (tup.Empty() || delay_mode_ == GlsDelayMode::kZero) {
    return 0u;
  }
  uint64_t ticks = RoundToNonNegTicks(tup.SelectTransition(from, to, corner_) * scale);
  if (delay_mode_ == GlsDelayMode::kUnit && ticks > 0u) {
    ticks = 1u;
  }
  return ticks;
}

void GateSwitchEngine::OnNetDriverWrite(StateBuffer& state, NetId net_id, DriverId drv_id,
                                        const Logic4& slice_val, ProcessId driver, uint64_t now) {
  if (!net_id.IsValid() || net_id.Index() >= design_.nets.size()) {
    return;
  }
  const ir::SimNet& net = design_.nets[net_id.Index()];
  if (!drv_id.IsValid() || drv_id.Index() >= net.drivers.size()) {
    return;
  }
  const ir::NetDriverSlot& slot = net.drivers[drv_id.Index()];
  const Logic4 sized = slice_val.Resize(slot.width, slice_val.IsSigned()).Resize(slot.width, false);

  ir::DriveStrengthPair str_pair{};
  const ir::DriverStrengthDelayIR* meta = nullptr;
  const uint64_t dkey = ir::GateSwitchIR::MakeDriverKey(net_id, drv_id);
  if (const auto it = driver_meta_by_key_.find(dkey); it != driver_meta_by_key_.end()) {
    meta = &driver_meta_[it->second];
    str_pair = meta->strength;
  }

  std::vector<ir::StrengthBit> sbits(slot.width);
  for (uint32_t b = 0; b < slot.width; ++b) {
    sbits[b] = ir::StrengthBit::FromBit(sized.Bit(b), str_pair);
  }

  if (meta != nullptr && meta->has_delay && delay_mode_ != GlsDelayMode::kZero) {
    Logic4 prev = Logic4::AllZ(slot.width, false);
    if (const auto lit = drv_last_scheduled_.find(dkey); lit != drv_last_scheduled_.end()) {
      prev = lit->second;
    } else {
      const auto& cur_s = driver_strengths_[net_id.Index()][drv_id.Index()];
      for (uint32_t b = 0; b < slot.width && b < cur_s.size(); ++b) {
        prev.SetBit(b, cur_s[b].val);
      }
    }
    if (LogicExactEq(prev, sized)) {
      return;
    }
    const auto [from_b, to_b] = FirstDiffBit(prev, sized);
    const uint64_t dt =
        ComputeTransitionTicks(meta->delays, meta->unit_to_precision_scale, from_b, to_b);
    drv_last_scheduled_.insert_or_assign(dkey, sized);
    const uint64_t gen = ++drv_write_gen_[dkey];
    if (dt > 0u) {
      const uint64_t deliver_t = now + dt;
      pending_drv_writes_[deliver_t].push_back(PendingDriverWrite{
          .net = net_id,
          .driver = drv_id,
          .proc = driver,
          .gen = gen,
          .sbits = std::move(sbits),
      });
      wake_fn_(deliver_t);
      return;
    }
  }

  ApplyDriverStrength(state, net_id, drv_id, sbits, driver, now);
}

bool GateSwitchEngine::InterceptDirectDriverWrite(StateBuffer& state, SignalId sig,
                                                  const Logic4& new_val, ProcessId driver,
                                                  uint64_t now) {
  if (!driver.IsValid() || delay_mode_ == GlsDelayMode::kZero) {
    return false;
  }
  const auto it = driver_meta_by_proc_.find(driver.raw);
  if (it == driver_meta_by_proc_.end()) {
    return false;
  }
  const ir::DriverStrengthDelayIR& meta = driver_meta_[it->second];
  if (!meta.has_delay || meta.net.IsValid()) {
    return false;
  }
  Logic4 prev =
      state.ReadEffective(sig).value_or(Logic4::AllX(new_val.Width(), new_val.IsSigned()));
  if (const auto lit = direct_last_scheduled_.find(sig.raw); lit != direct_last_scheduled_.end()) {
    prev = lit->second;
  }
  if (LogicExactEq(prev, new_val)) {
    return false;
  }
  const auto [from_b, to_b] = FirstDiffBit(prev, new_val);
  const uint64_t dt =
      ComputeTransitionTicks(meta.delays, meta.unit_to_precision_scale, from_b, to_b);
  direct_last_scheduled_.insert_or_assign(sig.raw, new_val);
  const uint64_t gen = ++direct_write_gen_[sig.raw];
  if (dt == 0u) {
    return false;
  }
  const uint64_t deliver_t = now + dt;
  pending_direct_writes_[deliver_t].push_back(PendingDirectWrite{
      .sig = sig,
      .proc = driver,
      .gen = gen,
      .value = new_val,
  });
  wake_fn_(deliver_t);
  return true;
}

void GateSwitchEngine::ApplyDriverStrength(StateBuffer& state, NetId net_id, DriverId drv_id,
                                           const std::vector<ir::StrengthBit>& sbits,
                                           ProcessId driver, uint64_t now) {
  const size_t ni = net_id.Index();
  const size_t di = drv_id.Index();
  if (ni >= driver_strengths_.size() || di >= driver_strengths_[ni].size()) {
    return;
  }
  driver_strengths_[ni][di] = sbits;
  ResolveNetOrComponent(state, net_id, driver, now);
}

void GateSwitchEngine::ResolveNetOrComponent(StateBuffer& state, NetId net_id, ProcessId driver,
                                             uint64_t now) {
  if (!net_id.IsValid() || net_id.Index() >= design_.nets.size()) {
    return;
  }
  const auto ni = static_cast<uint32_t>(net_id.Index());
  const uint32_t cid = net_to_comp_[ni];
  if (cid == UINT32_MAX) {
    if (resolving_net_[ni] != 0u) {
      return;
    }
    resolving_net_[ni] = 1u;
    ResolveSingleNet(state, ni, driver, now);
    resolving_net_[ni] = 0u;
  } else {
    if (resolving_comp_[cid] != 0u) {
      return;
    }
    resolving_comp_[cid] = 1u;
    ResolveComponent(state, cid, driver, now);
    resolving_comp_[cid] = 0u;
  }
}

void GateSwitchEngine::ResolveSingleNet(StateBuffer& state, uint32_t net_idx, ProcessId driver,
                                        uint64_t now) {
  const ir::SimNet& net = design_.nets[net_idx];
  const uint32_t w = net.width;
  std::vector<ir::StrengthBitAccum> acc(w);

  for (size_t di = 0; di < net.drivers.size(); ++di) {
    const ir::NetDriverSlot& ds = net.drivers[di];
    const auto& sbits = driver_strengths_[net_idx][di];
    for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < w && b < sbits.size(); ++b) {
      acc[ds.bit_lsb + b].Add(sbits[b]);
    }
  }

  const ir::NetStrengthDelayIR* nmeta = nullptr;
  if (const auto mit = net_meta_by_net_.find(net_idx); mit != net_meta_by_net_.end()) {
    nmeta = &net_meta_[mit->second];
  }
  const uint8_t cap_str =
      (nmeta != nullptr) ? static_cast<uint8_t>(nmeta->charge_strength) : uint8_t{2};

  Logic4 resolved_logic = Logic4::Zero(w, false);
  std::vector<ir::StrengthBit> resolved_sbits(w);

  for (uint32_t b = 0; b < w; ++b) {
    ir::StrengthBit sb = acc[b].Resolve(net.kind);
    if (net.kind == NetKind::kTrireg) {
      const bool active_driven = (acc[b].any_0 > 0u || acc[b].any_1 > 0u);
      if (active_driven) {
        trireg_charge_[net_idx][b] = sb.val;
        trireg_is_cap_[net_idx][b] = false;
        ++trireg_decay_gen_[net_idx][b];
      } else {
        if (!trireg_is_cap_[net_idx][b]) {
          trireg_is_cap_[net_idx][b] = true;
          const uint64_t gen = ++trireg_decay_gen_[net_idx][b];
          if (nmeta != nullptr && nmeta->has_trireg_decay && delay_mode_ != GlsDelayMode::kZero) {
            const uint64_t decay_t = RoundToNonNegTicks(nmeta->trireg_decay.Select(corner_) *
                                                        nmeta->unit_to_precision_scale);
            if (decay_t > 0u) {
              pending_trireg_decays_[now + decay_t].push_back(PendingTriregDecay{
                  .net = NetId(net_idx),
                  .bit = b,
                  .gen = gen,
              });
              wake_fn_(now + decay_t);
            }
          }
        }
        const Bit4 ch = trireg_charge_[net_idx][b];
        const auto clev = static_cast<ir::StrengthLevel>(cap_str);
        sb = ir::StrengthBit::FromBit(ch, ir::DriveStrengthPair{.s0 = clev, .s1 = clev});
      }
    }
    resolved_sbits[b] = sb;
    resolved_logic.SetBit(b, sb.val);
  }

  CommitResolvedNet(state, net_idx, resolved_logic, resolved_sbits, driver, now);
}

void GateSwitchEngine::ResolveComponent(StateBuffer& state, size_t comp_idx, ProcessId driver,
                                        uint64_t now) {
  const SwitchComponent& comp = components_[comp_idx];
  const size_t nn = comp.nodes.size();
  std::vector<ir::StrengthBitAccum> acc(nn);
  std::vector<uint8_t> has_active(nn, 0u);

  // 1. Seed each `(net, bit)` node with its local non-switch drivers (and trireg charge seeds).
  for (size_t vi = 0; vi < nn; ++vi) {
    const auto [ni, b] = comp.nodes[vi];
    const ir::SimNet& net = design_.nets[ni];
    for (size_t di = 0; di < net.drivers.size(); ++di) {
      const ir::NetDriverSlot& ds = net.drivers[di];
      if (b >= ds.bit_lsb && b < ds.bit_lsb + ds.width) {
        const uint32_t off = b - ds.bit_lsb;
        if (off < driver_strengths_[ni][di].size()) {
          acc[vi].Add(driver_strengths_[ni][di][off]);
        }
      }
    }
    if (net.kind == NetKind::kSupply0) {
      acc[vi].Add(ir::StrengthBit{.val = Bit4::kZero, .s0 = 7u, .s1 = 0u});
    } else if (net.kind == NetKind::kSupply1) {
      acc[vi].Add(ir::StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = 7u});
    }
    if (acc[vi].any_0 > 0u || acc[vi].any_1 > 0u) {
      has_active[vi] = 1u;
    } else if (net.kind == NetKind::kTrireg) {
      ir::StrengthLevel clev = ir::StrengthLevel::kMedium;
      if (const auto mit = net_meta_by_net_.find(ni); mit != net_meta_by_net_.end()) {
        clev = net_meta_[mit->second].charge_strength;
      }
      acc[vi].Add(ir::StrengthBit::FromBit(trireg_charge_[ni][b],
                                           ir::DriveStrengthPair{.s0 = clev, .s1 = clev}));
    }
  }

  // 2. Monotone fixed-point propagation over `alias` and active passive switch edges.
  auto propagate = [&](uint32_t src, uint32_t dst, bool resistive, bool uncertain) -> bool {
    bool ch = false;
    auto att = [&](uint8_t s) noexcept -> uint8_t {
      return resistive ? ir::AttenuateResistiveStrength(s) : s;
    };
    const uint8_t a0 = att(acc[src].any_0);
    const uint8_t a1 = att(acc[src].any_1);
    if (a0 > acc[dst].any_0) {
      acc[dst].any_0 = a0;
      ch = true;
    }
    if (a1 > acc[dst].any_1) {
      acc[dst].any_1 = a1;
      ch = true;
    }
    if (!uncertain) {
      const uint8_t k0 = att(acc[src].known_0);
      const uint8_t k1 = att(acc[src].known_1);
      if (k0 > acc[dst].known_0) {
        acc[dst].known_0 = k0;
        ch = true;
      }
      if (k1 > acc[dst].known_1) {
        acc[dst].known_1 = k1;
        ch = true;
      }
    }
    if (has_active[src] != 0u && has_active[dst] == 0u) {
      has_active[dst] = 1u;
      ch = true;
    }
    return ch;
  };

  const size_t max_iters = nn + 4u;
  for (size_t iter = 0; iter < max_iters; ++iter) {
    bool any_change = false;
    for (const BidiEdge& e : comp.edges) {
      if (e.is_alias) {
        any_change |= propagate(e.node_a, e.node_b, false, false);
        any_change |= propagate(e.node_b, e.node_a, false, false);
        continue;
      }
      const Bit4 c =
          (e.sw_idx < passive_ctrl_state_.size() && e.sw_bit < passive_ctrl_state_[e.sw_idx].size())
              ? passive_ctrl_state_[e.sw_idx][e.sw_bit]
              : Bit4::kZero;
      if (c == Bit4::kZero) {
        continue;
      }
      const bool uncertain = (c != Bit4::kOne);
      any_change |= propagate(e.node_a, e.node_b, e.is_resistive, uncertain);
      any_change |= propagate(e.node_b, e.node_a, e.is_resistive, uncertain);
    }
    if (!any_change) {
      break;
    }
  }

  // 3. Resolve and commit every net in the component.
  for (uint32_t ni : comp.nets) {
    const ir::SimNet& net = design_.nets[ni];
    const uint32_t w = net.width;
    Logic4 resolved_logic = Logic4::Zero(w, false);
    std::vector<ir::StrengthBit> resolved_sbits(w);
    const ir::NetStrengthDelayIR* nmeta = nullptr;
    if (const auto mit = net_meta_by_net_.find(ni); mit != net_meta_by_net_.end()) {
      nmeta = &net_meta_[mit->second];
    }

    for (uint32_t b = 0; b < w; ++b) {
      const uint32_t vi = comp.node_id_by_net_bit.at(PackNetBit(ni, b));
      const NetKind eff_kind = comp.alias_net_kind[vi];
      ir::StrengthBit sb = acc[vi].Resolve(eff_kind);
      if (net.kind == NetKind::kTrireg) {
        if (has_active[vi] != 0u) {
          trireg_charge_[ni][b] = sb.val;
          trireg_is_cap_[ni][b] = false;
          ++trireg_decay_gen_[ni][b];
        } else {
          // Capacitive / charge-sharing state: capture shared charge value.
          trireg_charge_[ni][b] = sb.val;
          if (!trireg_is_cap_[ni][b]) {
            trireg_is_cap_[ni][b] = true;
            const uint64_t gen = ++trireg_decay_gen_[ni][b];
            if (nmeta != nullptr && nmeta->has_trireg_decay && delay_mode_ != GlsDelayMode::kZero) {
              const uint64_t decay_t = RoundToNonNegTicks(nmeta->trireg_decay.Select(corner_) *
                                                          nmeta->unit_to_precision_scale);
              if (decay_t > 0u) {
                pending_trireg_decays_[now + decay_t].push_back(PendingTriregDecay{
                    .net = NetId(ni),
                    .bit = b,
                    .gen = gen,
                });
                wake_fn_(now + decay_t);
              }
            }
          }
        }
      }
      resolved_sbits[b] = sb;
      resolved_logic.SetBit(b, sb.val);
    }

    CommitResolvedNet(state, ni, resolved_logic, resolved_sbits, driver, now);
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

}  // namespace svpp::sim
