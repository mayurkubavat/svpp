// =============================================================================
// svpp_ir/src/ir_pack_validate_gls.cpp — Post-Load GLS & Gate/Switch Validator
// =============================================================================

/// @file ir_pack_validate_gls.cpp
/// @brief Exhaustive post-deserialization bounds and scale validator for
///        `ir::GlsTimingIR` and `ir::GateSwitchIR`.

#include <algorithm>
#include <cmath>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

Status ValidateDeserializedGlsAndGateSwitch(const ir::SimDesign& d) {
  auto valid_scope = [&](ScopeId sc) noexcept {
    return !sc.IsValid() || sc.Index() < d.scopes.size();
  };
  auto valid_sig = [&](SignalId s) noexcept {
    return !s.IsValid() || (!ir::IsTemplateSignalSlot(s) && s.Index() < d.signals.size());
  };
  auto valid_net = [&](NetId n) noexcept { return !n.IsValid() || n.Index() < d.nets.size(); };
  auto valid_proc = [&](ProcessId p) noexcept {
    return !p.IsValid() || p.Index() < d.processes.size();
  };
  auto valid_drv = [&](NetId n, DriverId drv) noexcept {
    if (!drv.IsValid()) {
      return true;
    }
    return n.IsValid() && n.Index() < d.nets.size() &&
           drv.Index() < d.nets[n.Index()].drivers.size();
  };
  auto valid_bit_ref = [&](const ir::SignalBitRef& ref) noexcept {
    if (!valid_sig(ref.signal) || !valid_net(ref.net)) {
      return false;
    }
    if (ref.signal.IsValid()) {
      const uint32_t sw = d.signals[ref.signal.Index()].width;
      if (ref.width == 0u || static_cast<uint64_t>(ref.lsb) + ref.width > sw) {
        return false;
      }
    }
    return true;
  };
  auto valid_cond = [&](const std::optional<ir::TimingConditionIR>& c) noexcept {
    if (!c.has_value()) {
      return true;
    }
    for (const ir::TimingCondTerm& t : c->terms) {
      if (!valid_sig(t.sig)) {
        return false;
      }
    }
    return true;
  };

  for (const auto& [name, idx] : d.gls.udp_def_by_name) {
    (void)name;
    if (idx >= d.gls.udp_defs.size()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "OOB index in gls.udp_def_by_name"));
    }
  }
  for (const ir::UdpInstanceIR& inst : d.gls.udp_instances) {
    const bool bad_in =
        std::ranges::any_of(inst.input_sigs, [&](SignalId s) { return !valid_sig(s); });
    if (inst.udp_def_idx >= d.gls.udp_defs.size() || !valid_scope(inst.parent_scope) ||
        !valid_scope(inst.udp_scope) || !valid_sig(inst.output_sig) ||
        !valid_net(inst.output_net) || !valid_drv(inst.output_net, inst.output_driver) ||
        !ValidPositiveScale(inst.unit_to_precision_scale) || bad_in) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gls.udp_instances"));
    }
  }
  for (const ir::SpecifyPathIR& sp : d.gls.specify_paths) {
    if (!valid_scope(sp.scope) || !valid_sig(sp.src_sig) || !valid_sig(sp.dst_sig) ||
        !valid_cond(sp.cond) || !ValidPositiveScale(sp.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gls.specify_paths"));
    }
  }
  for (const ir::TimingCheckIR& tc : d.gls.timing_checks) {
    if (!valid_scope(tc.scope) || !valid_sig(tc.ref_sig) || !valid_sig(tc.data_sig) ||
        !valid_sig(tc.notifier_sig) || !valid_sig(tc.delayed_ref_sig) ||
        !valid_sig(tc.delayed_data_sig) || !valid_cond(tc.ref_cond) || !valid_cond(tc.data_cond) ||
        !valid_cond(tc.timestamp_cond) || !valid_cond(tc.timecheck_cond) ||
        !ValidPositiveScale(tc.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gls.timing_checks"));
    }
  }

  for (const ir::SwitchPrimitiveIR& sw : d.gate_switch.switches) {
    if (!valid_scope(sw.scope) || !valid_bit_ref(sw.term_a) || !valid_bit_ref(sw.term_b) ||
        (sw.ctrl_n.has_value() && !valid_bit_ref(*sw.ctrl_n)) ||
        (sw.ctrl_p.has_value() && !valid_bit_ref(*sw.ctrl_p)) ||
        !valid_drv(sw.term_a.net, sw.out_driver) ||
        !ValidPositiveScale(sw.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.switches"));
    }
  }
  for (const ir::PullPrimitiveIR& p : d.gate_switch.pulls) {
    if (!valid_scope(p.scope) || !valid_bit_ref(p.target) || !valid_drv(p.target.net, p.driver)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.pulls"));
    }
  }
  for (const ir::NetAliasIR& al : d.gate_switch.aliases) {
    if (!valid_scope(al.scope) || std::ranges::any_of(al.members, [&](const ir::SignalBitRef& m) {
          return !valid_bit_ref(m);
        })) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.aliases"));
    }
  }
  for (const ir::ArrayElemNetBridgeIR& b : d.gate_switch.array_bridges) {
    if (!b.array.IsValid() || b.array.Index() >= d.arrays.size() ||
        b.linear_index >= d.arrays[b.array.Index()].total_elems || !b.proxy_signal.IsValid() ||
        b.proxy_signal.Index() >= d.signals.size() || !b.proxy_net.IsValid() ||
        b.proxy_net.Index() >= d.nets.size() || !b.array_driver.IsValid() ||
        b.array_driver.Index() >= d.nets[b.proxy_net.Index()].drivers.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "out-of-bounds ID in array_bridges table"));
    }
  }
  for (const ir::NetStrengthDelayIR& nm : d.gate_switch.net_meta) {
    if (!valid_net(nm.net) || !valid_sig(nm.signal) ||
        !ValidPositiveScale(nm.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.net_meta"));
    }
  }
  for (const ir::DriverStrengthDelayIR& dm : d.gate_switch.driver_meta) {
    if (!valid_net(dm.net) || !valid_drv(dm.net, dm.driver) || !valid_sig(dm.direct_signal) ||
        !valid_proc(dm.proc) || !valid_scope(dm.scope) ||
        !ValidPositiveScale(dm.unit_to_precision_scale)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.driver_meta"));
    }
  }
  for (const auto& [net_raw, idx] : d.gate_switch.net_meta_by_net) {
    if (net_raw >= d.nets.size() || idx >= d.gate_switch.net_meta.size()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "OOB entry in net_meta_by_net"));
    }
  }
  for (const auto& [key, idx] : d.gate_switch.driver_meta_by_key) {
    (void)key;
    if (idx >= d.gate_switch.driver_meta.size()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "OOB entry in driver_meta_by_key"));
    }
  }
  for (const auto& [proc_raw, idx] : d.gate_switch.driver_meta_by_proc) {
    if (proc_raw >= d.processes.size() || idx >= d.gate_switch.driver_meta.size()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "OOB entry in driver_meta_by_proc"));
    }
  }
  return OkStatus();
}

}  // namespace svpp::ir::ir_cache_detail
