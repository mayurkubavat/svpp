// =============================================================================
// kernel_perf_helpers.cpp — GLS Batch-FF Filtering, GateSwitch Active-Net
//                           Classification & Active-Phase Telemetry Formatting
// =============================================================================

/// @file kernel_perf_helpers.cpp
/// @brief Implements per-process GLS timing touch detection and dynamic
///        batch-FF demotion, per-net GateSwitch active-feature classification,
///        and phase-profile JSON/text serialization with active sub-buckets.

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_gate_switch_internal.hpp"
#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] bool IsSignalGlsHookedDirect(const ir::SimDesign& design, SignalId sig,
                                           const std::vector<uint8_t>& gls_hooked) noexcept {
  if (!sig.IsValid() || sig.Index() >= gls_hooked.size()) {
    return false;
  }
  if (gls_hooked[sig.Index()] != 0u) {
    return true;
  }
  if (sig.Index() < design.signals.size()) {
    const NetId bn = design.signals[sig.Index()].backing_net;
    if (bn.IsValid() && bn.Index() < design.nets.size()) {
      const SignalId nsig = design.nets[bn.Index()].signal;
      if (nsig.IsValid() && nsig.Index() < gls_hooked.size() && gls_hooked[nsig.Index()] != 0u) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] bool IsSignalGlsHooked(const ir::SimDesign& design, SignalId sig,
                                     const std::vector<uint8_t>& gls_hooked) noexcept {
  if (IsSignalGlsHookedDirect(design, sig, gls_hooked)) {
    return true;
  }
  if (design.gate_switch.aliases.empty() || !sig.IsValid() ||
      sig.Index() >= design.signals.size()) {
    return false;
  }
  const NetId sig_net = design.signals[sig.Index()].backing_net;
  for (const ir::NetAliasIR& al : design.gate_switch.aliases) {
    bool contains_sig = false;
    for (const ir::SignalBitRef& m : al.members) {
      if (m.signal == sig || (sig_net.IsValid() && m.net == sig_net)) {
        contains_sig = true;
        break;
      }
    }
    if (!contains_sig) {
      continue;
    }
    for (const ir::SignalBitRef& m : al.members) {
      if (IsSignalGlsHookedDirect(design, m.signal, gls_hooked)) {
        return true;
      }
      if (m.net.IsValid() && m.net.Index() < design.nets.size() &&
          IsSignalGlsHookedDirect(design, design.nets[m.net.Index()].signal, gls_hooked)) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] bool LvalTouchesGls(const ir::SimDesign& design, const ir::SimProcess& proc,
                                  const ir::IrLvalue& lv,
                                  const std::vector<uint8_t>& gls_hooked) noexcept {
  bool touched = false;
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          const SignalId rsig = design.ResolveProcessSignal(proc, target.signal);
          if (IsSignalGlsHooked(design, rsig, gls_hooked)) {
            touched = true;
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (target != nullptr && !design.gate_switch.array_bridges.empty()) {
            const ArrayId rarr = design.ResolveProcessArray(proc, target->array);
            for (const ir::ArrayElemNetBridgeIR& br : design.gate_switch.array_bridges) {
              if (br.array == rarr &&
                  (IsSignalGlsHooked(design, br.proxy_signal, gls_hooked) ||
                   (br.proxy_net.IsValid() && br.proxy_net.Index() < design.nets.size() &&
                    IsSignalGlsHooked(design, design.nets[br.proxy_net.Index()].signal,
                                      gls_hooked)))) {
                touched = true;
                return;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& part : target.parts) {
            if (LvalTouchesGls(design, proc, part, gls_hooked)) {
              touched = true;
              return;
            }
          }
        }
      },
      lv.target);
  return touched;
}

[[nodiscard]] bool StmtWritesTouchGls(const ir::SimDesign& design, const ir::SimProcess& proc,
                                      const ir::IrStmt* stmt,
                                      const std::vector<uint8_t>& gls_hooked) noexcept {
  if (stmt == nullptr) {
    return false;
  }
  bool touched = false;
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          touched = LvalTouchesGls(design, proc, node.lhs, gls_hooked);
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (StmtWritesTouchGls(design, proc, s.get(), gls_hooked)) {
              touched = true;
              return;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          touched = StmtWritesTouchGls(design, proc, node.then_branch.get(), gls_hooked) ||
                    StmtWritesTouchGls(design, proc, node.else_branch.get(), gls_hooked);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& item : node.items) {
            if (StmtWritesTouchGls(design, proc, item.body.get(), gls_hooked)) {
              touched = true;
              return;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& s : node.init) {
            if (StmtWritesTouchGls(design, proc, s.get(), gls_hooked)) {
              touched = true;
              return;
            }
          }
          for (const ir::IrStmtPtr& s : node.step) {
            if (StmtWritesTouchGls(design, proc, s.get(), gls_hooked)) {
              touched = true;
              return;
            }
          }
          touched = StmtWritesTouchGls(design, proc, node.body.get(), gls_hooked);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt>) {
          touched = StmtWritesTouchGls(design, proc, node.body.get(), gls_hooked);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          touched = StmtWritesTouchGls(design, proc, node.body.get(), gls_hooked);
        }
      },
      stmt->node);
  return touched;
}

}  // namespace

bool Kernel::Impl::IsProcTouchedByGls(const ir::SimDesign& design, const ir::SimProcess& proc,
                                      const ir::EventWaitIrStmt& ew,
                                      const std::vector<uint8_t>& gls_hooked) const noexcept {
  if (gls_timing == nullptr || gls_hooked.empty()) {
    return false;
  }
  for (const ir::Sensitivity& ev : ew.events) {
    const SignalId esig = design.ResolveProcessSignal(proc, ev.signal);
    if (IsSignalGlsHooked(design, esig, gls_hooked)) {
      return true;
    }
  }
  for (SignalId ws : proc.write_signals) {
    const SignalId rws = design.ResolveProcessSignal(proc, ws);
    if (IsSignalGlsHooked(design, rws, gls_hooked)) {
      return true;
    }
  }
  return StmtWritesTouchGls(design, proc, ew.body.get(), gls_hooked);
}

void Kernel::Impl::DemoteGlsTouchedBatchFfs(const ir::SimDesign& design,
                                            const std::vector<uint8_t>& gls_hooked) {
  if (gls_timing == nullptr || gls_hooked.empty() || is_batch_ff_proc_.empty()) {
    return;
  }
  bool any_demoted = false;
  for (size_t i = 0u; i < is_batch_ff_proc_.size() && i < design.processes.size(); ++i) {
    if (is_batch_ff_proc_[i] == 0u) {
      continue;
    }
    const ir::SimProcess& proc = design.processes[i];
    const ir::IrStmt* pbody = design.ProcessBody(proc);
    const auto* ew = (pbody != nullptr) ? std::get_if<ir::EventWaitIrStmt>(&pbody->node) : nullptr;
    if (ew == nullptr || !IsProcTouchedByGls(design, proc, *ew, gls_hooked)) {
      continue;
    }
    if (!any_demoted) {
      MaterializePendingFfBatches();
      any_demoted = true;
    }
    is_batch_ff_proc_[i] = 0u;
    for (const ir::Sensitivity& ev : ew->events) {
      const SignalId esig = design.ResolveProcessSignal(proc, ev.signal);
      if (!esig.IsValid() || esig.Index() >= static_edge_fanout_.size()) {
        continue;
      }
      StaticEdgeFanoutBuckets& b = static_edge_fanout_[esig.Index()];
      const StaticEdgeWaiter sw{
          .proc = proc.id,
          .edge = ev.edge,
          .iff_expr = ev.iff_expr.get(),
      };
      if (ev.edge == ir::IrEdge::kPosedge) {
        std::erase(b.batch_ff_posedge, proc.id);
        b.posedge.push_back(sw);
      } else if (ev.edge == ir::IrEdge::kNegedge) {
        std::erase(b.batch_ff_negedge, proc.id);
        b.negedge.push_back(sw);
      }
    }
  }
  if (any_demoted) {
    auto is_par_ff = [&](const StaticEdgeWaiter& w) noexcept {
      return w.proc.IsValid() && w.proc.Index() < plan.parallel_ff_eligible.size() &&
             plan.parallel_ff_eligible[w.proc.Index()];
    };
    for (StaticEdgeFanoutBuckets& b : static_edge_fanout_) {
      std::ranges::stable_partition(b.posedge, is_par_ff);
      std::ranges::stable_partition(b.negedge, is_par_ff);
    }
    cached_static_edge_waiter_entries_.reset();
    RecomputeBatchFfPerturbed(design);
  }
}

void GateSwitchEngine::CollectActiveNets(std::vector<uint8_t>& out_mask) const {
  const size_t n_nets = design_.nets.size();
  out_mask.assign(n_nets, 0u);
  auto mark_net = [&](NetId n) noexcept {
    if (n.IsValid() && n.Index() < n_nets) {
      out_mask[n.Index()] = 1u;
    }
  };
  auto mark_ref = [&](const ir::SignalBitRef& ref) noexcept {
    mark_net(ref.net);
    if (ref.signal.IsValid() && ref.signal.Index() < design_.signals.size()) {
      mark_net(design_.signals[ref.signal.Index()].backing_net);
    }
  };

  for (size_t ni = 0u; ni < n_nets; ++ni) {
    const NetKind nk = design_.nets[ni].kind;
    if (nk == NetKind::kTrireg || nk == NetKind::kSupply0 || nk == NetKind::kSupply1 ||
        nk == NetKind::kTri0 || nk == NetKind::kTri1 ||
        (ni < net_to_comp_.size() && net_to_comp_[ni] != UINT32_MAX)) {
      out_mask[ni] = 1u;
    }
  }
  for (const auto& [net_raw, meta_idx] : net_meta_by_net_) {
    (void)meta_idx;
    if (net_raw < n_nets) {
      out_mask[net_raw] = 1u;
    }
  }
  for (const ir::DriverStrengthDelayIR& dm : driver_meta_) {
    mark_net(dm.net);
  }
  for (const ir::PullPrimitiveIR& pull : design_.gate_switch.pulls) {
    mark_ref(pull.target);
  }
  for (const ir::SwitchPrimitiveIR& sw : design_.gate_switch.switches) {
    mark_ref(sw.term_a);
    mark_ref(sw.term_b);
    if (sw.ctrl_n.has_value()) {
      mark_ref(*sw.ctrl_n);
    }
    if (sw.ctrl_p.has_value()) {
      mark_ref(*sw.ctrl_p);
    }
  }
  for (const ir::NetAliasIR& al : design_.gate_switch.aliases) {
    for (const ir::SignalBitRef& mem : al.members) {
      mark_ref(mem);
    }
  }
  for (const ir::ArrayElemNetBridgeIR& br : design_.gate_switch.array_bridges) {
    mark_net(br.proxy_net);
  }
}

ir::StrengthBit GateSwitchEngine::DefaultInitialBitStrength(size_t net_idx) const noexcept {
  const ir::SimNet& net = design_.nets[net_idx];
  if (net.kind == NetKind::kSupply0) return {.val = Bit4::kZero, .s0 = 7u, .s1 = 0u};
  if (net.kind == NetKind::kSupply1) return {.val = Bit4::kOne, .s0 = 0u, .s1 = 7u};
  if (net.kind == NetKind::kTri0) return {.val = Bit4::kZero, .s0 = 5u, .s1 = 0u};
  if (net.kind == NetKind::kTri1) return {.val = Bit4::kOne, .s0 = 0u, .s1 = 5u};
  if (net.kind == NetKind::kTrireg) {
    ir::StrengthLevel cap_str = ir::StrengthLevel::kMedium;
    if (const auto mit = net_meta_by_net_.find(static_cast<uint32_t>(net_idx));
        mit != net_meta_by_net_.end()) {
      cap_str = net_meta_[mit->second].charge_strength;
    }
    const auto cs = static_cast<uint8_t>(cap_str);
    return {.val = Bit4::kX, .s0 = cs, .s1 = cs};
  }
  return ir::StrengthBit::HighZ();
}

GateSwitchEngine::NetRuntimeState& GateSwitchEngine::EnsureNetState(size_t ni) {
  if (net_state_[ni] != nullptr) return *net_state_[ni];
  auto st = std::make_unique<NetRuntimeState>();
  const ir::SimNet& net = design_.nets[ni];
  st->driver_strengths.resize(net.drivers.size());
  for (size_t di = 0u; di < net.drivers.size(); ++di) {
    st->driver_strengths[di].assign(net.drivers[di].width, ir::StrengthBit::HighZ());
  }
  const Logic4 init_v = (net.signal.IsValid() && net.signal.Index() < design_.signals.size())
                            ? design_.signals[net.signal.Index()].init_val
                            : Logic4::AllZ(net.width, false);
  st->last_committed = init_v;
  st->last_scheduled = init_v;
  st->resolved.assign(net.width, DefaultInitialBitStrength(ni));
  if (net.kind == NetKind::kTrireg) {
    st->trireg_charge.assign(net.width, Bit4::kX);
    st->trireg_is_cap.assign(net.width, true);
    st->trireg_decay_gen.assign(net.width, 0u);
  }
  NetRuntimeState& ref = *st;
  net_state_[ni] = std::move(st);
  ++allocated_net_count_;
  return ref;
}

void GateSwitchEngine::SyncBypassedNetDrivers(NetId net_id, const std::vector<Logic4>& drivers) {
  if (!net_id.IsValid() || net_id.Index() >= net_state_.size() ||
      net_id.Index() >= design_.nets.size()) {
    return;
  }
  const size_t ni = net_id.Index();
  const ir::SimNet& net = design_.nets[ni];
  NetRuntimeState& ns = EnsureNetState(ni);
  for (size_t di = 0u; di < drivers.size() && di < ns.driver_strengths.size() &&
                       di < net.drivers.size();
       ++di) {
    const uint32_t w = net.drivers[di].width;
    const Logic4 sized = drivers[di].Resize(w, false);
    ir::DriveStrengthPair str_pair{};
    const uint64_t dkey = ir::GateSwitchIR::MakeDriverKey(net_id, DriverId(static_cast<uint32_t>(di)));
    if (const auto it = driver_meta_by_key_.find(dkey); it != driver_meta_by_key_.end()) {
      str_pair = driver_meta_[it->second].strength;
    }
    auto& dst = ns.driver_strengths[di];
    dst.resize(w);
    for (uint32_t b = 0u; b < w; ++b) {
      dst[b] = ir::StrengthBit::FromBit(sized.Bit(b), str_pair);
    }
  }
  const uint32_t nw = net.width;
  std::vector<ir::StrengthBitAccum> acc(nw);
  for (size_t di = 0u; di < net.drivers.size() && di < ns.driver_strengths.size(); ++di) {
    const ir::NetDriverSlot& ds = net.drivers[di];
    const auto& sbits = ns.driver_strengths[di];
    for (uint32_t b = 0u; b < ds.width && (ds.bit_lsb + b) < nw && b < sbits.size(); ++b) {
      acc[ds.bit_lsb + b].Add(sbits[b]);
    }
  }
  Logic4 resolved_logic = Logic4::Zero(nw, false);
  std::vector<ir::StrengthBit> resolved_sbits(nw);
  for (uint32_t b = 0u; b < nw; ++b) {
    const ir::StrengthBit sb = acc[b].Resolve(net.kind);
    resolved_sbits[b] = sb;
    resolved_logic.SetBit(b, sb.val);
  }
  ns.resolved = std::move(resolved_sbits);
  ns.last_committed = resolved_logic;
  ns.last_scheduled = std::move(resolved_logic);
}

size_t Kernel::GateSwitchAllocatedNetCount() const noexcept {
  return (impl_->gate_switch != nullptr) ? impl_->gate_switch->AllocatedNetCount() : 0u;
}

void Kernel::Impl::ResetNetFastPathSyncOnRestore() noexcept {
  std::fill(net_resolved_clean_.begin(), net_resolved_clean_.end(), uint8_t{0u});
  for (uint8_t& st : net_disjoint_state_) {
    if (st == 2u) st = 1u;
  }
}

void Kernel::Impl::InvalidateNetDirectWrite(const ir::SimDesign& design, SignalId sig) noexcept {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) return;
  const NetId bn = design.signals[sig.Index()].backing_net;
  if (!bn.IsValid()) return;
  const size_t ni = bn.Index();
  if (ni < net_resolved_clean_.size()) net_resolved_clean_[ni] = 0u;
  if (ni < net_disjoint_state_.size() && net_disjoint_state_[ni] == 2u) {
    net_disjoint_state_[ni] = 1u;
  }
}

void Kernel::Impl::CommitNetDriverWrite(const ir::SimDesign& design, StateBuffer& state,
                                        NetId net_id, DriverId drv_id, const Logic4& slice_val,
                                        ProcessId driver) {
  const size_t ni = net_id.Index();
  const size_t di = drv_id.Index();
  const ir::SimNet& net = design.nets[ni];
  if (di >= net.drivers.size()) return;
  const ir::NetDriverSlot& slot = net.drivers[di];
  const bool use_gate_switch = (gate_switch != nullptr &&
                                (ni >= net_needs_gate_switch_.size() ||
                                 net_needs_gate_switch_[ni] != 0u));
  const bool sig_has_gls_or_gs_hook =
      (gls_timing != nullptr && !in_gls_commit_ &&
       (gls_timing->IsTimedSignal(net.signal) || net.signal.Index() >= signal_hook_flags_.size() ||
        (signal_hook_flags_[net.signal.Index()] & kHookGlsOrGateSwitch) != 0u)) ||
      (gate_switch != nullptr && !in_gate_switch_commit_ && driver.IsValid() &&
       (net.signal.Index() >= signal_hook_flags_.size() ||
        (signal_hook_flags_[net.signal.Index()] & kHookGlsOrGateSwitch) != 0u));
  const bool can_fast_net =
      !net.resolution_fn.has_value() && !use_gate_switch && xprop_overlay_ == nullptr &&
      !sig_has_gls_or_gs_hook &&
      (proc_assigns.empty() || in_proc_assign_commit_ || !proc_assigns.contains(net.signal.raw));

  Logic4 resized_buf;
  const Logic4* new_ptr = &slice_val;
  if (slice_val.Width() != slot.width) {
    resized_buf = ResizeForAssign(slice_val, slot.width, false);
    new_ptr = &resized_buf;
  }
  if (can_fast_net && ni < net_resolved_clean_.size() && net_resolved_clean_[ni] != 0u &&
      *new_ptr == net_drivers[ni][di]) {
    return;
  }
  net_drivers[ni][di] = (new_ptr == &resized_buf)
                            ? std::move(resized_buf)
                            : (slice_val.IsSigned() ? slice_val.ResizeForAssign(slot.width, false)
                                                    : slice_val);

  const auto nr_t0 = phase_profile_enabled_ ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
  auto finish_net_resolve = [&]() noexcept {
    if (phase_profile_enabled_) [[unlikely]] {
      phase_stats_.active_net_resolve_ns += static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - nr_t0)
              .count());
      ++phase_stats_.active_net_resolve_calls;
    }
  };
  if (net.resolution_fn.has_value()) {
    const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
    const Logic4 resolved = ResolveUserNettype(design, state, net, net_drivers[ni], cur_now);
    finish_net_resolve();
    in_net_commit_ = true;
    CommitSignalWrite(design, state, net.signal, resolved, driver);
    return;
  }
  if (net.is_real) {
    finish_net_resolve();
    in_net_commit_ = true;
    CommitSignalWrite(design, state, net.signal, net_drivers[ni][di], driver);
    if (can_fast_net && net.drivers.size() == 1u && ni < net_resolved_clean_.size()) {
      net_resolved_clean_[ni] = 1u;
    }
    return;
  }
  if (use_gate_switch) {
    const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
    OnGateSwitchNetDriverWrite(state, net_id, drv_id, slice_val, driver, cur_now);
    finish_net_resolve();
    return;
  }
  if (net.drivers.size() == 1u && slot.bit_lsb == 0u && slot.width == net.width &&
      net.kind == NetKind::kWire) {
    finish_net_resolve();
    in_net_commit_ = true;
    CommitSignalWrite(design, state, net.signal, net_drivers[ni][0], driver);
    if (can_fast_net && ni < net_resolved_clean_.size()) net_resolved_clean_[ni] = 1u;
    return;
  }
  if (can_fast_net && ni < net_disjoint_state_.size() && net_disjoint_state_[ni] == 2u) {
    const size_t sidx = net.signal.Index();
    const ir::SimSignal& meta = design.signals[sidx];
    const Logic4& drv_val = net_drivers[ni][di];
    if (!meta.four_state && !drv_val.IsKnown()) {
      WarnTwoStateXLoss(design, meta.full_path, net.signal, std::nullopt, drv_val,
                        owner_kernel_ != nullptr ? owner_kernel_->now_ : 0u);
    }
    Logic4 prev, cur;
    const auto changed =
        state.DepositSliceWithChange(net.signal, slot.bit_lsb, slot.width, drv_val, prev, cur);
    if (ni < net_resolved_clean_.size()) net_resolved_clean_[ni] = 1u;
    finish_net_resolve();
    if (changed.has_value() && *changed) {
      const uint8_t hflags = (sidx < signal_hook_flags_.size()) ? signal_hook_flags_[sidx]
                                                                : static_cast<uint8_t>(0xFFu);
      if (HasNoSignalObservers(net.signal) && (hflags & ~kHookStaticFanout) == 0u) [[likely]] {
        if ((hflags & kHookStaticFanout) != 0u) {
          for (ProcessId pid : static_fanout[sidx]) {
            if (pid != driver) EnqueueActive(pid);
          }
        }
      } else {
        OnSignalChanged(net.signal, prev, cur, driver);
      }
    }
    return;
  }
  std::vector<Logic4> full_drivers;
  full_drivers.reserve(net.drivers.size());
  for (size_t i = 0u; i < net.drivers.size(); ++i) {
    const ir::NetDriverSlot& ds = net.drivers[i];
    if (ds.bit_lsb == 0u && ds.width == net.width) {
      full_drivers.push_back(net_drivers[ni][i]);
    } else {
      Logic4 padded = Logic4::AllZ(net.width, false);
      const Logic4& dv = net_drivers[ni][i];
      for (uint32_t b = 0u; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
        padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
      }
      full_drivers.push_back(std::move(padded));
    }
  }
  const Logic4 resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
  finish_net_resolve();
  in_net_commit_ = true;
  CommitSignalWrite(design, state, net.signal, resolved, driver);
  if (can_fast_net) {
    if (ni < net_resolved_clean_.size()) net_resolved_clean_[ni] = 1u;
    if (ni < net_disjoint_state_.size() && net_disjoint_state_[ni] == 1u) {
      net_disjoint_state_[ni] = 2u;
    }
  }
}

void Kernel::Impl::DrainSemaphoresByHandles(std::span<const uint32_t> handles) {
  for (uint32_t h : handles) {
    if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr && !sem->waiters.empty()) {
      DrainSemaphoreWaiters(*sem);
    }
  }
}

void Kernel::Impl::DrainAllSemaphores() {
  for (SemaphoreSlot& sem : hvl_heap.Semaphores()) {
    if (!sem.waiters.empty()) {
      DrainSemaphoreWaiters(sem);
    }
  }
}

void Kernel::Impl::DisableNamedBlock(const ir::SimDesign& design, ProcessId caller_pid,
                                     std::string_view target_block) {
  (void)design;
  // IEEE 1800-2023 §9.6.2: O(1) lookup of processes currently inside `target_block`.
  const auto bit = active_named_blocks_.find(target_block);
  if (bit == active_named_blocks_.end() || bit->second.empty()) {
    return;
  }
  std::vector<ProcessId> candidates = bit->second;
  std::ranges::sort(candidates, [](ProcessId a, ProcessId b) noexcept { return a.raw < b.raw; });
  candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
  for (ProcessId target_pid : candidates) {
    if (!target_pid.IsValid() || target_pid.Index() >= procs.size()) {
      continue;
    }
    const size_t pi = target_pid.Index();
    if (procs[pi].IsTerminal()) {
      UnregisterActiveNamedBlock(target_block, target_pid);
      continue;
    }
    auto& fstack = procs[pi].frames;
    std::optional<size_t> match_idx;
    for (size_t fi = fstack.size(); fi-- > 0;) {
      if (fstack[fi].kind == ExecFrame::Kind::kBlock && fstack[fi].stmt != nullptr) {
        if (const auto* blk = std::get_if<ir::BlockIrStmt>(&fstack[fi].stmt->node);
            blk != nullptr && blk->label == target_block) {
          match_idx = fi;
          break;
        }
      }
    }
    if (!match_idx.has_value()) {
      UnregisterActiveNamedBlock(target_block, target_pid);
      continue;
    }
    if (pi < is_batch_ff_proc_.size() && is_batch_ff_proc_[pi] != 0u) {
      batch_ff_perturbed_ = true;
    }
    const bool was_waiting_fork = procs[pi].IsBlockedOn(ProcWaitKind::kFork);
    const uint32_t wait_group = procs[pi].waiting_fork_group;
    while (fstack.size() > *match_idx) {
      ExecFrame popped = std::move(fstack.back());
      fstack.pop_back();
      if (popped.kind == ExecFrame::Kind::kBlock && popped.stmt != nullptr) {
        if (const auto* pblk = std::get_if<ir::BlockIrStmt>(&popped.stmt->node);
            pblk != nullptr && !pblk->label.empty()) {
          UnregisterActiveNamedBlock(pblk->label, target_pid);
        }
      }
      if (popped.payload != nullptr && popped.payload->dpi_fiber != nullptr) {
        popped.payload->dpi_fiber->Abort();
        popped.payload->dpi_fiber.reset();
      }
      if (popped.kind == ExecFrame::Kind::kTaskCall && popped.payload != nullptr) {
        procs[pi].locals = std::move(popped.payload->saved_locals);
        procs[pi].shared_local_cells = std::move(popped.payload->saved_shared_local_cells);
        procs[pi].current_this = popped.payload->saved_this;
      }
    }
    procs[pi].RecomputeActiveTaskFrameIdx();
    std::vector<uint32_t> affected_sems;
    CancelAllProcessWaits(target_pid, &affected_sems);
    DrainSemaphoresByHandles(affected_sems);
    if (was_waiting_fork && procs[pi].child_procs != nullptr && !procs[pi].child_procs->empty()) {
      std::vector<ProcessId> to_kill;
      for (ProcessId cid : *procs[pi].child_procs) {
        if (cid.IsValid() && cid.Index() < procs.size() && !procs[cid.Index()].IsTerminal() &&
            (wait_group == 0u || procs[cid.Index()].fork_group_id == wait_group)) {
          to_kill.push_back(cid);
        }
      }
      for (ProcessId cid : to_kill) {
        KillProcess(cid);
      }
    }
    if (target_pid != caller_pid) {
      if (procs[pi].frames.empty()) {
        MarkProcessFinished(target_pid);
        NotifyProcessFinished(target_pid);
      } else if (procs[pi].suspended) {
        procs[pi].resume_pending = true;
      } else {
        EnqueueActive(target_pid);
      }
    }
  }
}

void Kernel::Impl::UpdateGcThresholdsAfterCollect(const HvlGcStats& stats) noexcept {
  const RunOptions& opts = owner_kernel_->options_;
  const uint64_t live_bytes = hvl_heap.EstimatedBytes();
  const uint64_t cap = hvl_heap.MemoryCapBytes();
  if (opts.hvl_gc_threshold == kDefaultHvlGcThreshold) {
    const uint64_t live_slots = stats.live_objects + stats.live_containers;
    const bool near_cap = (cap > 0u && live_bytes * 2u >= cap);
    gc_next_threshold_ = near_cap ? static_cast<uint64_t>(opts.hvl_gc_threshold)
                                  : std::max<uint64_t>(opts.hvl_gc_threshold, live_slots * 2u);
  } else {
    gc_next_threshold_ = opts.hvl_gc_threshold;
  }
  const uint64_t base_b =
      (cap > 0u) ? std::min<uint64_t>(kDefaultHvlGcByteThreshold, std::max<uint64_t>(cap / 2u, 4096u))
                 : kDefaultHvlGcByteThreshold;
  uint64_t next_b = std::max<uint64_t>(
      base_b, live_bytes > (UINT64_MAX / 2u) ? UINT64_MAX : (live_bytes * 2u));
  if (cap > 0u) {
    const uint64_t rem = (cap > live_bytes) ? (cap - live_bytes) : 0u;
    next_b = std::min<uint64_t>(next_b, live_bytes + std::max<uint64_t>(rem / 2u, 4096u));
  }
  gc_next_byte_threshold_ = next_b;
}

namespace detail {

void AppendPhaseStatsToJson(yyjson_mut_doc* doc, yyjson_mut_val* root,
                            const PhaseProfileStats& ps) {
  if (!ps.enabled) {
    return;
  }
  yyjson_mut_val* obj = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, obj, "enabled", ps.enabled);
  yyjson_mut_obj_add_uint(doc, obj, "preponed_sync_ns", ps.preponed_sync_ns);
  yyjson_mut_obj_add_uint(doc, obj, "preponed_sync_calls", ps.preponed_sync_calls);
  yyjson_mut_obj_add_uint(doc, obj, "active_eval_ns", ps.active_eval_ns);
  yyjson_mut_obj_add_uint(doc, obj, "active_eval_calls", ps.active_eval_calls);
  yyjson_mut_obj_add_uint(doc, obj, "active_comb_eval_ns", ps.active_comb_eval_ns);
  yyjson_mut_obj_add_uint(doc, obj, "active_comb_eval_calls", ps.active_comb_eval_calls);
  yyjson_mut_obj_add_uint(doc, obj, "active_ff_eval_ns", ps.active_ff_eval_ns);
  yyjson_mut_obj_add_uint(doc, obj, "active_ff_eval_calls", ps.active_ff_eval_calls);
  yyjson_mut_obj_add_uint(doc, obj, "active_hvl_exec_ns", ps.active_hvl_exec_ns);
  yyjson_mut_obj_add_uint(doc, obj, "active_hvl_exec_calls", ps.active_hvl_exec_calls);
  yyjson_mut_obj_add_uint(doc, obj, "active_net_resolve_ns", ps.active_net_resolve_ns);
  yyjson_mut_obj_add_uint(doc, obj, "active_net_resolve_calls", ps.active_net_resolve_calls);
  yyjson_mut_obj_add_uint(doc, obj, "active_clocking_wakeup_ns", ps.active_clocking_wakeup_ns);
  yyjson_mut_obj_add_uint(doc, obj, "active_clocking_wakeup_calls", ps.active_clocking_wakeup_calls);
  yyjson_mut_obj_add_uint(doc, obj, "nba_commit_ns", ps.nba_commit_ns);
  yyjson_mut_obj_add_uint(doc, obj, "nba_commit_calls", ps.nba_commit_calls);
  yyjson_mut_obj_add_uint(doc, obj, "signal_fanout_ns", ps.signal_fanout_ns);
  yyjson_mut_obj_add_uint(doc, obj, "signal_fanout_calls", ps.signal_fanout_calls);
  yyjson_mut_obj_add_uint(doc, obj, "sva_eval_ns", ps.sva_eval_ns);
  yyjson_mut_obj_add_uint(doc, obj, "sva_eval_calls", ps.sva_eval_calls);
  yyjson_mut_obj_add_uint(doc, obj, "hvl_gc_ns", ps.hvl_gc_ns);
  yyjson_mut_obj_add_uint(doc, obj, "hvl_gc_calls", ps.hvl_gc_calls);
  yyjson_mut_obj_add_uint(doc, obj, "event_cov_ns", ps.event_cov_ns);
  yyjson_mut_obj_add_uint(doc, obj, "event_cov_calls", ps.event_cov_calls);
  yyjson_mut_obj_add_uint(doc, obj, "wave_dump_ns", ps.wave_dump_ns);
  yyjson_mut_obj_add_uint(doc, obj, "wave_dump_calls", ps.wave_dump_calls);
  yyjson_mut_obj_add_uint(doc, obj, "total_timesteps", ps.total_timesteps);
  yyjson_mut_obj_add_uint(doc, obj, "total_dirty_signals_synced", ps.total_dirty_signals_synced);
  yyjson_mut_obj_add_uint(doc, obj, "total_gc_runs", ps.total_gc_runs);
  yyjson_mut_obj_add_val(doc, root, "phase_stats", obj);
}

void AppendPhaseStatsText(std::string& out, const PhaseProfileStats& ps) {
  if (!ps.enabled) {
    return;
  }
  out += fmt::format(
      "Phase Profile (timesteps={}, dirty_signals_synced={}, gc_runs={}):\n"
      "  preponed_sync: calls={} total_ns={}\n"
      "  active_eval:   calls={} total_ns={}\n"
      "    comb_rtl:    calls={} total_ns={}\n"
      "    ff_wave:     calls={} total_ns={}\n"
      "    hvl_exec:    calls={} total_ns={}\n"
      "    net_resolve: calls={} total_ns={}\n"
      "    clk_wakeup:  calls={} total_ns={}\n"
      "  nba_commit:    calls={} total_ns={}\n"
      "  signal_fanout: calls={} total_ns={}\n"
      "  sva_eval:      calls={} total_ns={}\n"
      "  hvl_gc:        calls={} total_ns={}\n"
      "  event_cov:     calls={} total_ns={}\n"
      "  wave_dump:     calls={} total_ns={}\n",
      ps.total_timesteps, ps.total_dirty_signals_synced, ps.total_gc_runs, ps.preponed_sync_calls,
      ps.preponed_sync_ns, ps.active_eval_calls, ps.active_eval_ns, ps.active_comb_eval_calls,
      ps.active_comb_eval_ns, ps.active_ff_eval_calls, ps.active_ff_eval_ns,
      ps.active_hvl_exec_calls, ps.active_hvl_exec_ns, ps.active_net_resolve_calls,
      ps.active_net_resolve_ns, ps.active_clocking_wakeup_calls, ps.active_clocking_wakeup_ns,
      ps.nba_commit_calls, ps.nba_commit_ns, ps.signal_fanout_calls, ps.signal_fanout_ns,
      ps.sva_eval_calls, ps.sva_eval_ns, ps.hvl_gc_calls, ps.hvl_gc_ns, ps.event_cov_calls,
      ps.event_cov_ns, ps.wave_dump_calls, ps.wave_dump_ns);
}

}  // namespace detail

}  // namespace svpp::sim
