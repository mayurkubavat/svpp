// =============================================================================
// svpp_sim/src/ir_cache_gls_gateswitch_codec.cpp — GLS & Gate/Switch Codec
// =============================================================================

/// @file ir_cache_gls_gateswitch_codec.cpp
/// @brief Deterministic binary encoder, decoder, and post-load bounds validator
///        for `ir::GlsTimingIR` and `ir::GateSwitchIR` in `.ircache` v17.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

namespace {

inline constexpr size_t kMaxDelayTupleValues = 64u;
inline constexpr unsigned kUdpMaskBits = 0x7u;

[[nodiscard]] uint8_t EncodeBit4(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero: return 0u;
    case Bit4::kOne: return 1u;
    case Bit4::kX: return 2u;
    case Bit4::kZ: return 3u;
  }
  return 2u;
}

[[nodiscard]] Bit4 DecodeBit4(BinReader& r) noexcept {
  const uint8_t raw = r.U8();
  if (!r.ok) {
    return Bit4::kX;
  }
  switch (raw) {
    case 0u: return Bit4::kZero;
    case 1u: return Bit4::kOne;
    case 2u: return Bit4::kX;
    case 3u: return Bit4::kZ;
    default:
      r.ok = false;
      return Bit4::kX;
  }
}

void WriteDelayTriplet(BinWriter& w, const ir::DelayTriplet& t) {
  WriteOptF64(w, t.min_val);
  WriteOptF64(w, t.typ_val);
  WriteOptF64(w, t.max_val);
}

ir::DelayTriplet ReadDelayTriplet(BinReader& r) noexcept {
  ir::DelayTriplet t;
  t.min_val = ReadOptF64(r);
  t.typ_val = ReadOptF64(r);
  t.max_val = ReadOptF64(r);
  auto check_opt = [&](const std::optional<double>& v) noexcept {
    if (v.has_value() && !std::isfinite(*v)) {
      r.ok = false;
    }
  };
  check_opt(t.min_val);
  check_opt(t.typ_val);
  check_opt(t.max_val);
  return t;
}

void WriteDelayTuple(BinWriter& w, const ir::DelayTuple& dt) {
  w.U32(static_cast<uint32_t>(dt.values.size()));
  for (const ir::DelayTriplet& t : dt.values) {
    WriteDelayTriplet(w, t);
  }
}

Result<ir::DelayTuple> ReadDelayTuple(BinReader& r) {
  ir::DelayTuple dt;
  SVPP_ASSIGN_OR_RETURN(const uint32_t n,
                        ReadCount(r, kMaxDelayTupleValues, "invalid DelayTuple count", 3u));
  dt.values.reserve(n);
  for (uint32_t i = 0; i < n && r.ok; ++i) {
    dt.values.push_back(ReadDelayTriplet(r));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated or invalid DelayTuple"));
  }
  return dt;
}

void WriteUdpSymbol(BinWriter& w, const ir::UdpSymbol& s) {
  w.Bool(s.is_edge);
  w.Bool(s.is_no_change);
  w.U8(s.level_mask);
  w.U8(s.edge_from_mask);
  w.U8(s.edge_to_mask);
}

ir::UdpSymbol ReadUdpSymbol(BinReader& r) noexcept {
  ir::UdpSymbol s;
  s.is_edge = r.Bool();
  s.is_no_change = r.Bool();
  s.level_mask = r.U8();
  s.edge_from_mask = r.U8();
  s.edge_to_mask = r.U8();
  if (((static_cast<unsigned>(s.level_mask) & ~kUdpMaskBits) != 0u) ||
      ((static_cast<unsigned>(s.edge_from_mask) & ~kUdpMaskBits) != 0u) ||
      ((static_cast<unsigned>(s.edge_to_mask) & ~kUdpMaskBits) != 0u)) {
    r.ok = false;
  }
  return s;
}

void WriteTimingCondition(BinWriter& w, const std::optional<ir::TimingConditionIR>& opt) {
  w.Bool(opt.has_value());
  if (!opt.has_value()) {
    return;
  }
  w.Bool(opt->is_or);
  w.U32(static_cast<uint32_t>(opt->terms.size()));
  for (const ir::TimingCondTerm& t : opt->terms) {
    w.U32(t.sig.raw);
    w.Bool(t.negate);
    w.Bool(t.has_cmp);
    w.Bool(t.is_ne);
    w.U8(EncodeBit4(t.cmp_val));
  }
}

Result<std::optional<ir::TimingConditionIR>> ReadTimingCondition(BinReader& r) {
  if (!r.Bool()) {
    return std::optional<ir::TimingConditionIR>{};
  }
  ir::TimingConditionIR cond;
  cond.is_or = r.Bool();
  SVPP_ASSIGN_OR_RETURN(const uint32_t nt,
                        ReadCount(r, kMaxCacheElements, "invalid TimingConditionIR terms", 8u));
  cond.terms.reserve(nt);
  for (uint32_t i = 0; i < nt && r.ok; ++i) {
    ir::TimingCondTerm t;
    t.sig = SignalId(r.U32());
    t.negate = r.Bool();
    t.has_cmp = r.Bool();
    t.is_ne = r.Bool();
    t.cmp_val = DecodeBit4(r);
    cond.terms.push_back(t);
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated TimingConditionIR in IR cache"));
  }
  return std::optional<ir::TimingConditionIR>(std::move(cond));
}

void WriteSignalBitRef(BinWriter& w, const ir::SignalBitRef& ref) {
  w.U32(ref.signal.raw);
  w.U32(ref.net.raw);
  w.U32(ref.lsb);
  w.U32(ref.width);
}

ir::SignalBitRef ReadSignalBitRef(BinReader& r) noexcept {
  ir::SignalBitRef ref;
  ref.signal = SignalId(r.U32());
  ref.net = NetId(r.U32());
  ref.lsb = r.U32();
  ref.width = r.U32();
  return ref;
}

void WriteOptSignalBitRef(BinWriter& w, const std::optional<ir::SignalBitRef>& opt) {
  w.Bool(opt.has_value());
  if (opt.has_value()) {
    WriteSignalBitRef(w, *opt);
  }
}

std::optional<ir::SignalBitRef> ReadOptSignalBitRef(BinReader& r) noexcept {
  if (!r.Bool()) {
    return std::nullopt;
  }
  return ReadSignalBitRef(r);
}

template <typename KeyT>
void WriteSortedIntIndexMap(BinWriter& w, const std::unordered_map<KeyT, size_t>& m) {
  std::vector<std::pair<KeyT, uint32_t>> entries;
  entries.reserve(m.size());
  for (const auto& [k, idx] : m) {
    entries.emplace_back(k, static_cast<uint32_t>(idx));
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  w.U32(static_cast<uint32_t>(entries.size()));
  for (const auto& [k, idx] : entries) {
    if constexpr (sizeof(KeyT) == 8u) {
      w.U64(static_cast<uint64_t>(k));
    } else {
      w.U32(static_cast<uint32_t>(k));
    }
    w.U32(idx);
  }
}

template <typename KeyT>
Status ReadIntIndexMap(BinReader& r, std::unordered_map<KeyT, size_t>& out, const char* msg) {
  constexpr size_t kEntryBytes = sizeof(KeyT) + 4u;
  SVPP_ASSIGN_OR_RETURN(const uint32_t n, ReadCount(r, kMaxCacheElements, msg, kEntryBytes));
  out.reserve(n);
  for (uint32_t i = 0; i < n && r.ok; ++i) {
    KeyT k{};
    if constexpr (sizeof(KeyT) == 8u) {
      k = static_cast<KeyT>(r.U64());
    } else {
      k = static_cast<KeyT>(r.U32());
    }
    const uint32_t idx = r.U32();
    if (!r.ok || !out.emplace(k, static_cast<size_t>(idx)).second) {
      r.ok = false;
      return std::unexpected(Error::Make(ErrorCode::kIo, msg));
    }
  }
  return OkStatus();
}

[[nodiscard]] bool ValidScale(double s) noexcept {
  return std::isfinite(s) && s >= 0.0;
}

}  // namespace

Status WriteGlsTiming(BinWriter& w, const ir::GlsTimingIR& gls) {
  w.U32(static_cast<uint32_t>(gls.udp_defs.size()));
  for (const ir::UdpDefIR& def : gls.udp_defs) {
    w.Str(def.name);
    w.Bool(def.is_sequential);
    w.U8(EncodeBit4(def.initial_val));
    w.U32(static_cast<uint32_t>(def.port_names.size()));
    for (const std::string& pn : def.port_names) {
      w.Str(pn);
    }
    w.U32(static_cast<uint32_t>(def.rows.size()));
    for (const ir::UdpTableRowIR& row : def.rows) {
      w.U32(static_cast<uint32_t>(row.inputs.size()));
      for (const ir::UdpSymbol& sym : row.inputs) {
        WriteUdpSymbol(w, sym);
      }
      WriteUdpSymbol(w, row.current_state);
      WriteUdpSymbol(w, row.next_state);
    }
  }
  w.U32(static_cast<uint32_t>(gls.udp_instances.size()));
  for (const ir::UdpInstanceIR& inst : gls.udp_instances) {
    w.U32(inst.udp_def_idx);
    w.U32(inst.parent_scope.raw);
    w.U32(inst.udp_scope.raw);
    w.U32(inst.output_sig.raw);
    w.U32(inst.output_net.raw);
    w.U32(inst.output_driver.raw);
    w.U32(static_cast<uint32_t>(inst.input_sigs.size()));
    for (SignalId sid : inst.input_sigs) {
      w.U32(sid.raw);
    }
    w.Str(inst.inst_path);
    WriteDelayTuple(w, inst.delays);
    w.F64(inst.unit_to_precision_scale);
  }
  w.U32(static_cast<uint32_t>(gls.specify_paths.size()));
  for (const ir::SpecifyPathIR& sp : gls.specify_paths) {
    w.U32(sp.scope.raw);
    w.Str(sp.scope_path);
    w.Str(sp.module_name);
    w.Str(sp.src_port);
    w.Str(sp.dst_port);
    w.U32(sp.src_sig.raw);
    w.U32(sp.dst_sig.raw);
    w.U8(static_cast<uint8_t>(sp.src_edge));
    w.Bool(sp.is_full_connection);
    w.Bool(sp.is_edge_sensitive);
    w.Bool(sp.is_ifnone);
    WriteTimingCondition(w, sp.cond);
    w.Str(sp.cond_text);
    WriteDelayTuple(w, sp.delays);
    w.F64(sp.unit_to_precision_scale);
    w.Bool(sp.has_pathpulse);
    WriteDelayTriplet(w, sp.pulse_reject);
    WriteDelayTriplet(w, sp.pulse_error);
    w.U8(static_cast<uint8_t>(sp.pulse_style));
  }
  w.U32(static_cast<uint32_t>(gls.timing_checks.size()));
  for (const ir::TimingCheckIR& tc : gls.timing_checks) {
    w.U32(tc.scope.raw);
    w.Str(tc.scope_path);
    w.Str(tc.module_name);
    w.U8(static_cast<uint8_t>(tc.kind));
    w.Str(tc.ref_port);
    w.Str(tc.data_port);
    w.U32(tc.ref_sig.raw);
    w.U32(tc.data_sig.raw);
    w.U8(static_cast<uint8_t>(tc.ref_edge));
    w.U8(static_cast<uint8_t>(tc.data_edge));
    WriteTimingCondition(w, tc.ref_cond);
    WriteTimingCondition(w, tc.data_cond);
    WriteTimingCondition(w, tc.timestamp_cond);
    WriteTimingCondition(w, tc.timecheck_cond);
    WriteDelayTriplet(w, tc.limit1);
    WriteDelayTriplet(w, tc.limit2);
    w.F64(tc.unit_to_precision_scale);
    w.U32(tc.notifier_sig.raw);
    w.Str(tc.notifier_name);
    w.U32(tc.delayed_ref_sig.raw);
    w.U32(tc.delayed_data_sig.raw);
    w.Str(tc.delayed_ref_name);
    w.Str(tc.delayed_data_name);
    w.Bool(tc.event_based_flag);
    w.Bool(tc.remain_active_flag);
  }
  WriteSortedMap(w, gls.udp_def_by_name, [&](uint32_t idx) { w.U32(idx); });
  return OkStatus();
}

Result<ir::GlsTimingIR> ReadGlsTiming(BinReader& r) {
  ir::GlsTimingIR gls;
  SVPP_ASSIGN_OR_RETURN(const uint32_t nud,
                        ReadCount(r, kMaxCacheElements, "invalid gls.udp_defs count", 14u));
  gls.udp_defs.reserve(nud);
  for (uint32_t i = 0; i < nud && r.ok; ++i) {
    ir::UdpDefIR def;
    def.name = r.Str();
    def.is_sequential = r.Bool();
    def.initial_val = DecodeBit4(r);
    SVPP_ASSIGN_OR_RETURN(const uint32_t np,
                          ReadCount(r, kMaxCacheElements, "invalid UdpDefIR port_names count", 4u));
    def.port_names.reserve(np);
    for (uint32_t j = 0; j < np && r.ok; ++j) {
      def.port_names.push_back(r.Str());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nr,
                          ReadCount(r, kMaxCacheElements, "invalid UdpDefIR rows count", 14u));
    def.rows.reserve(nr);
    for (uint32_t j = 0; j < nr && r.ok; ++j) {
      ir::UdpTableRowIR row;
      SVPP_ASSIGN_OR_RETURN(const uint32_t ni,
                            ReadCount(r, kMaxCacheElements, "invalid UdpTableRowIR inputs", 5u));
      row.inputs.reserve(ni);
      for (uint32_t k = 0; k < ni && r.ok; ++k) {
        row.inputs.push_back(ReadUdpSymbol(r));
      }
      row.current_state = ReadUdpSymbol(r);
      row.next_state = ReadUdpSymbol(r);
      def.rows.push_back(std::move(row));
    }
    gls.udp_defs.push_back(std::move(def));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nui,
                        ReadCount(r, kMaxCacheElements, "invalid gls.udp_instances count", 44u));
  gls.udp_instances.reserve(nui);
  for (uint32_t i = 0; i < nui && r.ok; ++i) {
    ir::UdpInstanceIR inst;
    inst.udp_def_idx = r.U32();
    inst.parent_scope = ScopeId(r.U32());
    inst.udp_scope = ScopeId(r.U32());
    inst.output_sig = SignalId(r.U32());
    inst.output_net = NetId(r.U32());
    inst.output_driver = DriverId(r.U32());
    SVPP_ASSIGN_OR_RETURN(
        const uint32_t nin,
        ReadCount(r, kMaxCacheElements, "invalid UdpInstanceIR input_sigs count", 4u));
    inst.input_sigs.reserve(nin);
    for (uint32_t j = 0; j < nin && r.ok; ++j) {
      inst.input_sigs.emplace_back(r.U32());
    }
    inst.inst_path = r.Str();
    SVPP_ASSIGN_OR_RETURN(inst.delays, ReadDelayTuple(r));
    inst.unit_to_precision_scale = r.F64();
    gls.udp_instances.push_back(std::move(inst));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsp,
                        ReadCount(r, kMaxCacheElements, "invalid gls.specify_paths count", 52u));
  gls.specify_paths.reserve(nsp);
  for (uint32_t i = 0; i < nsp && r.ok; ++i) {
    ir::SpecifyPathIR sp;
    sp.scope = ScopeId(r.U32());
    sp.scope_path = r.Str();
    sp.module_name = r.Str();
    sp.src_port = r.Str();
    sp.dst_port = r.Str();
    sp.src_sig = SignalId(r.U32());
    sp.dst_sig = SignalId(r.U32());
    sp.src_edge = ReadEnum<ir::GlsEdgeKind, ir::GlsEdgeKind::kEdgex0>(r);
    sp.is_full_connection = r.Bool();
    sp.is_edge_sensitive = r.Bool();
    sp.is_ifnone = r.Bool();
    SVPP_ASSIGN_OR_RETURN(sp.cond, ReadTimingCondition(r));
    sp.cond_text = r.Str();
    SVPP_ASSIGN_OR_RETURN(sp.delays, ReadDelayTuple(r));
    sp.unit_to_precision_scale = r.F64();
    sp.has_pathpulse = r.Bool();
    sp.pulse_reject = ReadDelayTriplet(r);
    sp.pulse_error = ReadDelayTriplet(r);
    sp.pulse_style = ReadEnum<ir::PulseStyle, ir::PulseStyle::kOnDetect>(r);
    gls.specify_paths.push_back(std::move(sp));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t ntc,
                        ReadCount(r, kMaxCacheElements, "invalid gls.timing_checks count", 64u));
  gls.timing_checks.reserve(ntc);
  for (uint32_t i = 0; i < ntc && r.ok; ++i) {
    ir::TimingCheckIR tc;
    tc.scope = ScopeId(r.U32());
    tc.scope_path = r.Str();
    tc.module_name = r.Str();
    tc.kind = ReadEnum<ir::TimingCheckKind, ir::TimingCheckKind::kFullSkew>(r);
    tc.ref_port = r.Str();
    tc.data_port = r.Str();
    tc.ref_sig = SignalId(r.U32());
    tc.data_sig = SignalId(r.U32());
    tc.ref_edge = ReadEnum<ir::GlsEdgeKind, ir::GlsEdgeKind::kEdgex0>(r);
    tc.data_edge = ReadEnum<ir::GlsEdgeKind, ir::GlsEdgeKind::kEdgex0>(r);
    SVPP_ASSIGN_OR_RETURN(tc.ref_cond, ReadTimingCondition(r));
    SVPP_ASSIGN_OR_RETURN(tc.data_cond, ReadTimingCondition(r));
    SVPP_ASSIGN_OR_RETURN(tc.timestamp_cond, ReadTimingCondition(r));
    SVPP_ASSIGN_OR_RETURN(tc.timecheck_cond, ReadTimingCondition(r));
    tc.limit1 = ReadDelayTriplet(r);
    tc.limit2 = ReadDelayTriplet(r);
    tc.unit_to_precision_scale = r.F64();
    tc.notifier_sig = SignalId(r.U32());
    tc.notifier_name = r.Str();
    tc.delayed_ref_sig = SignalId(r.U32());
    tc.delayed_data_sig = SignalId(r.U32());
    tc.delayed_ref_name = r.Str();
    tc.delayed_data_name = r.Str();
    tc.event_based_flag = r.Bool();
    tc.remain_active_flag = r.Bool();
    gls.timing_checks.push_back(std::move(tc));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nudm,
                        ReadCount(r, kMaxCacheElements, "invalid gls.udp_def_by_name count", 8u));
  gls.udp_def_by_name.reserve(nudm);
  for (uint32_t i = 0; i < nudm && r.ok; ++i) {
    std::string k = r.Str();
    const uint32_t idx = r.U32();
    if (!r.ok || !gls.udp_def_by_name.emplace(std::move(k), idx).second) {
      r.ok = false;
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "duplicate or corrupt gls.udp_def_by_name entry"));
    }
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated or invalid GlsTimingIR"));
  }
  return gls;
}

Status WriteGateSwitch(BinWriter& w, const ir::GateSwitchIR& gs) {
  w.U32(static_cast<uint32_t>(gs.switches.size()));
  for (const ir::SwitchPrimitiveIR& sw : gs.switches) {
    w.U8(static_cast<uint8_t>(sw.kind));
    w.U32(sw.scope.raw);
    w.Str(sw.inst_name);
    w.U32(sw.width);
    WriteSignalBitRef(w, sw.term_a);
    WriteSignalBitRef(w, sw.term_b);
    WriteOptSignalBitRef(w, sw.ctrl_n);
    WriteOptSignalBitRef(w, sw.ctrl_p);
    w.U32(sw.out_driver.raw);
    WriteDelayTuple(w, sw.delays);
    w.F64(sw.unit_to_precision_scale);
    w.Loc(sw.loc);
  }
  w.U32(static_cast<uint32_t>(gs.pulls.size()));
  for (const ir::PullPrimitiveIR& p : gs.pulls) {
    w.Bool(p.is_pullup);
    w.U32(p.scope.raw);
    w.Str(p.inst_name);
    WriteSignalBitRef(w, p.target);
    w.U32(p.driver.raw);
    w.U8(static_cast<uint8_t>(p.strength));
    w.Loc(p.loc);
  }
  w.U32(static_cast<uint32_t>(gs.aliases.size()));
  for (const ir::NetAliasIR& al : gs.aliases) {
    w.U32(al.scope.raw);
    w.U32(al.width);
    w.U32(static_cast<uint32_t>(al.members.size()));
    for (const ir::SignalBitRef& m : al.members) {
      WriteSignalBitRef(w, m);
    }
    w.Loc(al.loc);
  }
  w.U32(static_cast<uint32_t>(gs.array_bridges.size()));
  for (const ir::ArrayElemNetBridgeIR& b : gs.array_bridges) {
    w.U32(b.array.raw);
    w.U32(b.linear_index);
    w.U32(b.proxy_signal.raw);
    w.U32(b.proxy_net.raw);
    w.U32(b.array_driver.raw);
  }
  w.U32(static_cast<uint32_t>(gs.net_meta.size()));
  for (const ir::NetStrengthDelayIR& nm : gs.net_meta) {
    w.U32(nm.net.raw);
    w.U32(nm.signal.raw);
    w.U8(static_cast<uint8_t>(nm.charge_strength));
    WriteDelayTuple(w, nm.net_delay);
    w.F64(nm.unit_to_precision_scale);
    w.Bool(nm.has_net_delay);
    w.Bool(nm.has_trireg_decay);
    WriteDelayTriplet(w, nm.trireg_decay);
  }
  w.U32(static_cast<uint32_t>(gs.driver_meta.size()));
  for (const ir::DriverStrengthDelayIR& dm : gs.driver_meta) {
    w.U32(dm.net.raw);
    w.U32(dm.driver.raw);
    w.U32(dm.direct_signal.raw);
    w.U32(dm.proc.raw);
    w.U32(dm.scope.raw);
    w.Str(dm.prim_name);
    w.U8(static_cast<uint8_t>(dm.strength.s0));
    w.U8(static_cast<uint8_t>(dm.strength.s1));
    WriteDelayTuple(w, dm.delays);
    w.F64(dm.unit_to_precision_scale);
    w.Bool(dm.has_strength);
    w.Bool(dm.has_delay);
  }
  WriteSortedIntIndexMap(w, gs.net_meta_by_net);
  WriteSortedIntIndexMap(w, gs.driver_meta_by_key);
  WriteSortedIntIndexMap(w, gs.driver_meta_by_proc);
  return OkStatus();
}

Result<ir::GateSwitchIR> ReadGateSwitch(BinReader& r) {
  ir::GateSwitchIR gs;
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsw,
                        ReadCount(r, kMaxCacheElements, "invalid gate_switch.switches count", 64u));
  gs.switches.reserve(nsw);
  for (uint32_t i = 0; i < nsw && r.ok; ++i) {
    ir::SwitchPrimitiveIR sw;
    sw.kind = ReadEnum<ir::SwitchPrimKind, ir::SwitchPrimKind::kRtranif1>(r);
    sw.scope = ScopeId(r.U32());
    sw.inst_name = r.Str();
    sw.width = r.U32();
    sw.term_a = ReadSignalBitRef(r);
    sw.term_b = ReadSignalBitRef(r);
    sw.ctrl_n = ReadOptSignalBitRef(r);
    sw.ctrl_p = ReadOptSignalBitRef(r);
    sw.out_driver = DriverId(r.U32());
    SVPP_ASSIGN_OR_RETURN(sw.delays, ReadDelayTuple(r));
    sw.unit_to_precision_scale = r.F64();
    sw.loc = r.Loc();
    gs.switches.push_back(std::move(sw));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t npu,
                        ReadCount(r, kMaxCacheElements, "invalid gate_switch.pulls count", 40u));
  gs.pulls.reserve(npu);
  for (uint32_t i = 0; i < npu && r.ok; ++i) {
    ir::PullPrimitiveIR p;
    p.is_pullup = r.Bool();
    p.scope = ScopeId(r.U32());
    p.inst_name = r.Str();
    p.target = ReadSignalBitRef(r);
    p.driver = DriverId(r.U32());
    p.strength = ReadEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(r);
    p.loc = r.Loc();
    gs.pulls.push_back(std::move(p));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nal,
                        ReadCount(r, kMaxCacheElements, "invalid gate_switch.aliases count", 24u));
  gs.aliases.reserve(nal);
  for (uint32_t i = 0; i < nal && r.ok; ++i) {
    ir::NetAliasIR al;
    al.scope = ScopeId(r.U32());
    al.width = r.U32();
    SVPP_ASSIGN_OR_RETURN(const uint32_t nm,
                          ReadCount(r, kMaxCacheElements, "invalid NetAliasIR members count", 16u));
    al.members.reserve(nm);
    for (uint32_t j = 0; j < nm && r.ok; ++j) {
      al.members.push_back(ReadSignalBitRef(r));
    }
    al.loc = r.Loc();
    gs.aliases.push_back(std::move(al));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nab,
                        ReadCount(r, kMaxCacheElements, "invalid array_bridges count", 20u));
  gs.array_bridges.reserve(nab);
  for (uint32_t i = 0; i < nab && r.ok; ++i) {
    ir::ArrayElemNetBridgeIR b;
    b.array = ArrayId(r.U32());
    b.linear_index = r.U32();
    b.proxy_signal = SignalId(r.U32());
    b.proxy_net = NetId(r.U32());
    b.array_driver = DriverId(r.U32());
    gs.array_bridges.push_back(b);
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nnm,
                        ReadCount(r, kMaxCacheElements, "invalid gate_switch.net_meta count", 26u));
  gs.net_meta.reserve(nnm);
  for (uint32_t i = 0; i < nnm && r.ok; ++i) {
    ir::NetStrengthDelayIR nm;
    nm.net = NetId(r.U32());
    nm.signal = SignalId(r.U32());
    nm.charge_strength = ReadEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(r);
    SVPP_ASSIGN_OR_RETURN(nm.net_delay, ReadDelayTuple(r));
    nm.unit_to_precision_scale = r.F64();
    nm.has_net_delay = r.Bool();
    nm.has_trireg_decay = r.Bool();
    nm.trireg_decay = ReadDelayTriplet(r);
    gs.net_meta.push_back(std::move(nm));
  }
  SVPP_ASSIGN_OR_RETURN(
      const uint32_t ndm,
      ReadCount(r, kMaxCacheElements, "invalid gate_switch.driver_meta count", 40u));
  gs.driver_meta.reserve(ndm);
  for (uint32_t i = 0; i < ndm && r.ok; ++i) {
    ir::DriverStrengthDelayIR dm;
    dm.net = NetId(r.U32());
    dm.driver = DriverId(r.U32());
    dm.direct_signal = SignalId(r.U32());
    dm.proc = ProcessId(r.U32());
    dm.scope = ScopeId(r.U32());
    dm.prim_name = r.Str();
    dm.strength.s0 = ReadEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(r);
    dm.strength.s1 = ReadEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(r);
    SVPP_ASSIGN_OR_RETURN(dm.delays, ReadDelayTuple(r));
    dm.unit_to_precision_scale = r.F64();
    dm.has_strength = r.Bool();
    dm.has_delay = r.Bool();
    gs.driver_meta.push_back(std::move(dm));
  }
  SVPP_RETURN_IF_ERROR(ReadIntIndexMap(r, gs.net_meta_by_net, "invalid net_meta_by_net map"));
  SVPP_RETURN_IF_ERROR(ReadIntIndexMap(r, gs.driver_meta_by_key, "invalid driver_meta_by_key map"));
  SVPP_RETURN_IF_ERROR(
      ReadIntIndexMap(r, gs.driver_meta_by_proc, "invalid driver_meta_by_proc map"));
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated or invalid GateSwitchIR"));
  }
  return gs;
}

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
    return n.IsValid() && n.Index() < d.nets.size() && drv.Index() < d.nets[n.Index()].drivers.size();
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
    const bool bad_in = std::ranges::any_of(inst.input_sigs, [&](SignalId s) { return !valid_sig(s); });
    if (inst.udp_def_idx >= d.gls.udp_defs.size() || !valid_scope(inst.parent_scope) ||
        !valid_scope(inst.udp_scope) || !valid_sig(inst.output_sig) ||
        !valid_net(inst.output_net) || !valid_drv(inst.output_net, inst.output_driver) ||
        !ValidScale(inst.unit_to_precision_scale) || bad_in) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gls.udp_instances"));
    }
  }
  for (const ir::SpecifyPathIR& sp : d.gls.specify_paths) {
    if (!valid_scope(sp.scope) || !valid_sig(sp.src_sig) || !valid_sig(sp.dst_sig) ||
        !valid_cond(sp.cond) || !ValidScale(sp.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gls.specify_paths"));
    }
  }
  for (const ir::TimingCheckIR& tc : d.gls.timing_checks) {
    if (!valid_scope(tc.scope) || !valid_sig(tc.ref_sig) || !valid_sig(tc.data_sig) ||
        !valid_sig(tc.notifier_sig) || !valid_sig(tc.delayed_ref_sig) ||
        !valid_sig(tc.delayed_data_sig) || !valid_cond(tc.ref_cond) || !valid_cond(tc.data_cond) ||
        !valid_cond(tc.timestamp_cond) || !valid_cond(tc.timecheck_cond) ||
        !ValidScale(tc.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gls.timing_checks"));
    }
  }

  for (const ir::SwitchPrimitiveIR& sw : d.gate_switch.switches) {
    if (!valid_scope(sw.scope) || !valid_bit_ref(sw.term_a) || !valid_bit_ref(sw.term_b) ||
        (sw.ctrl_n.has_value() && !valid_bit_ref(*sw.ctrl_n)) ||
        (sw.ctrl_p.has_value() && !valid_bit_ref(*sw.ctrl_p)) ||
        !valid_drv(sw.term_a.net, sw.out_driver) || !ValidScale(sw.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.switches"));
    }
  }
  for (const ir::PullPrimitiveIR& p : d.gate_switch.pulls) {
    if (!valid_scope(p.scope) || !valid_bit_ref(p.target) || !valid_drv(p.target.net, p.driver)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.pulls"));
    }
  }
  for (const ir::NetAliasIR& al : d.gate_switch.aliases) {
    if (!valid_scope(al.scope) ||
        std::ranges::any_of(al.members, [&](const ir::SignalBitRef& m) { return !valid_bit_ref(m); })) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.aliases"));
    }
  }
  for (const ir::ArrayElemNetBridgeIR& b : d.gate_switch.array_bridges) {
    if (!b.array.IsValid() || b.array.Index() >= d.arrays.size() ||
        b.linear_index >= d.arrays[b.array.Index()].total_elems || !b.proxy_signal.IsValid() ||
        b.proxy_signal.Index() >= d.signals.size() || !b.proxy_net.IsValid() ||
        b.proxy_net.Index() >= d.nets.size() || !b.array_driver.IsValid() ||
        b.array_driver.Index() >= d.nets[b.proxy_net.Index()].drivers.size()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "out-of-bounds ID in array_bridges table"));
    }
  }
  for (const ir::NetStrengthDelayIR& nm : d.gate_switch.net_meta) {
    if (!valid_net(nm.net) || !valid_sig(nm.signal) || !ValidScale(nm.unit_to_precision_scale)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid entry in gate_switch.net_meta"));
    }
  }
  for (const ir::DriverStrengthDelayIR& dm : d.gate_switch.driver_meta) {
    if (!valid_net(dm.net) || !valid_drv(dm.net, dm.driver) || !valid_sig(dm.direct_signal) ||
        !valid_proc(dm.proc) || !valid_scope(dm.scope) || !ValidScale(dm.unit_to_precision_scale)) {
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

}  // namespace svpp::sim::ir_cache_detail
