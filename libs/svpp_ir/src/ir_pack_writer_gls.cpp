// =============================================================================
// svpp_ir/src/ir_pack_writer_gls.cpp — GLS Timing & Gate/Switch Pack Writer
// =============================================================================

/// @file ir_pack_writer_gls.cpp
/// @brief Deterministic FlatBuffers SoA writer for `ir::GlsTimingIR` and
///        `ir::GateSwitchIR`.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

ir_pack::DelayTripletFb PackDelayTriplet(const ir::DelayTriplet& t) noexcept {
  const uint8_t mask =
      static_cast<uint8_t>((t.min_val.has_value() ? 1u : 0u) | (t.typ_val.has_value() ? 2u : 0u) |
                           (t.max_val.has_value() ? 4u : 0u));
  return ir_pack::DelayTripletFb(t.min_val.value_or(0.0), t.typ_val.value_or(0.0),
                                 t.max_val.value_or(0.0), mask, 0u, 0u, 0u);
}

flatbuffers::Offset<flatbuffers::Vector<const ir_pack::DelayTripletFb*>> PackDelayTuple(
    PackWriterCtx& ctx, const ir::DelayTuple& dt) {
  std::vector<ir_pack::DelayTripletFb> vals;
  vals.reserve(dt.values.size());
  for (const auto& t : dt.values) {
    vals.push_back(PackDelayTriplet(t));
  }
  return ctx.fbb.CreateVectorOfStructs(vals);
}

ir_pack::UdpSymbolFb PackUdpSymbol(const ir::UdpSymbol& s) noexcept {
  return ir_pack::UdpSymbolFb(s.is_edge ? 1u : 0u, s.is_no_change ? 1u : 0u, s.level_mask,
                              s.edge_from_mask, s.edge_to_mask, 0u, 0u);
}

flatbuffers::Offset<ir_pack::TimingConditionFb> PackTimingCondition(
    PackWriterCtx& ctx, const std::optional<ir::TimingConditionIR>& opt) {
  if (!opt.has_value()) {
    return 0;
  }
  std::vector<ir_pack::TimingCondTermFb> terms;
  terms.reserve(opt->terms.size());
  for (const auto& t : opt->terms) {
    const uint8_t fl =
        static_cast<uint8_t>((t.negate ? 1u : 0u) | (t.has_cmp ? 2u : 0u) | (t.is_ne ? 4u : 0u));
    terms.emplace_back(t.sig.raw, fl, EncodeBit4(t.cmp_val), 0u);
  }
  return ir_pack::CreateTimingConditionFb(ctx.fbb, opt->is_or,
                                          ctx.fbb.CreateVectorOfStructs(terms));
}

ir_pack::SignalBitRefFb PackSignalBitRef(const ir::SignalBitRef& ref) noexcept {
  return ir_pack::SignalBitRefFb(ref.signal.raw, ref.net.raw, ref.lsb, ref.width);
}

}  // namespace

flatbuffers::Offset<ir_pack::GlsSection> BuildGlsSection(PackWriterCtx& ctx,
                                                         const ir::GlsTimingIR& gls) {
  std::vector<flatbuffers::Offset<ir_pack::UdpDefFb>> defs;
  defs.reserve(gls.udp_defs.size());
  for (const auto& def : gls.udp_defs) {
    std::vector<uint32_t> pns;
    pns.reserve(def.port_names.size());
    for (const auto& pn : def.port_names) {
      pns.push_back(ctx.strings.Intern(pn));
    }
    std::vector<flatbuffers::Offset<ir_pack::UdpTableRowFb>> rows;
    rows.reserve(def.rows.size());
    for (const auto& row : def.rows) {
      std::vector<ir_pack::UdpSymbolFb> ins;
      ins.reserve(row.inputs.size());
      for (const auto& sym : row.inputs) {
        ins.push_back(PackUdpSymbol(sym));
      }
      const auto cs = PackUdpSymbol(row.current_state);
      const auto ns = PackUdpSymbol(row.next_state);
      rows.push_back(
          ir_pack::CreateUdpTableRowFb(ctx.fbb, ctx.fbb.CreateVectorOfStructs(ins), &cs, &ns));
    }
    defs.push_back(ir_pack::CreateUdpDefFb(ctx.fbb, ctx.strings.Intern(def.name), def.is_sequential,
                                           EncodeBit4(def.initial_val), ctx.fbb.CreateVector(pns),
                                           ctx.fbb.CreateVector(rows)));
  }

  std::vector<flatbuffers::Offset<ir_pack::UdpInstanceFb>> insts;
  insts.reserve(gls.udp_instances.size());
  for (const auto& inst : gls.udp_instances) {
    std::vector<uint32_t> ins;
    ins.reserve(inst.input_sigs.size());
    for (SignalId sid : inst.input_sigs) {
      ins.push_back(sid.raw);
    }
    insts.push_back(ir_pack::CreateUdpInstanceFb(
        ctx.fbb, inst.udp_def_idx, inst.parent_scope.raw, inst.udp_scope.raw, inst.output_sig.raw,
        inst.output_net.raw, inst.output_driver.raw, ctx.fbb.CreateVector(ins),
        ctx.strings.Intern(inst.inst_path), PackDelayTuple(ctx, inst.delays),
        inst.unit_to_precision_scale));
  }

  std::vector<flatbuffers::Offset<ir_pack::SpecifyPathFb>> sps;
  sps.reserve(gls.specify_paths.size());
  for (const auto& sp : gls.specify_paths) {
    const uint32_t fl = (sp.is_full_connection ? (1u << 0u) : 0u) |
                        (sp.is_edge_sensitive ? (1u << 1u) : 0u) |
                        (sp.is_ifnone ? (1u << 2u) : 0u) | (sp.has_pathpulse ? (1u << 3u) : 0u);
    const auto rej = PackDelayTriplet(sp.pulse_reject);
    const auto err = PackDelayTriplet(sp.pulse_error);
    sps.push_back(ir_pack::CreateSpecifyPathFb(
        ctx.fbb, sp.scope.raw, ctx.strings.Intern(sp.scope_path),
        ctx.strings.Intern(sp.module_name), ctx.strings.Intern(sp.src_port),
        ctx.strings.Intern(sp.dst_port), sp.src_sig.raw, sp.dst_sig.raw,
        static_cast<uint8_t>(sp.src_edge), fl, PackTimingCondition(ctx, sp.cond),
        ctx.strings.Intern(sp.cond_text), PackDelayTuple(ctx, sp.delays),
        sp.unit_to_precision_scale, &rej, &err, static_cast<uint8_t>(sp.pulse_style)));
  }

  std::vector<flatbuffers::Offset<ir_pack::TimingCheckFb>> tcs;
  tcs.reserve(gls.timing_checks.size());
  for (const auto& tc : gls.timing_checks) {
    const auto l1 = PackDelayTriplet(tc.limit1);
    const auto l2 = PackDelayTriplet(tc.limit2);
    const uint32_t fl = (tc.event_based_flag ? 1u : 0u) | (tc.remain_active_flag ? 2u : 0u);
    tcs.push_back(ir_pack::CreateTimingCheckFb(
        ctx.fbb, tc.scope.raw, ctx.strings.Intern(tc.scope_path),
        ctx.strings.Intern(tc.module_name), static_cast<uint8_t>(tc.kind),
        ctx.strings.Intern(tc.ref_port), ctx.strings.Intern(tc.data_port), tc.ref_sig.raw,
        tc.data_sig.raw, static_cast<uint8_t>(tc.ref_edge), static_cast<uint8_t>(tc.data_edge),
        PackTimingCondition(ctx, tc.ref_cond), PackTimingCondition(ctx, tc.data_cond),
        PackTimingCondition(ctx, tc.timestamp_cond), PackTimingCondition(ctx, tc.timecheck_cond),
        &l1, &l2, tc.unit_to_precision_scale, tc.notifier_sig.raw,
        ctx.strings.Intern(tc.notifier_name), tc.delayed_ref_sig.raw, tc.delayed_data_sig.raw,
        ctx.strings.Intern(tc.delayed_ref_name), ctx.strings.Intern(tc.delayed_data_name), fl));
  }

  std::vector<std::pair<std::string_view, uint32_t>> ud_map;
  ud_map.reserve(gls.udp_def_by_name.size());
  for (const auto& [k, v] : gls.udp_def_by_name) {
    ud_map.emplace_back(k, v);
  }
  std::sort(ud_map.begin(), ud_map.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<ir_pack::StrU32PairFb> ud_map_fb;
  ud_map_fb.reserve(ud_map.size());
  for (const auto& [k, v] : ud_map) {
    ud_map_fb.emplace_back(ctx.strings.Intern(k), v);
  }

  return ir_pack::CreateGlsSection(ctx.fbb, ctx.fbb.CreateVector(defs), ctx.fbb.CreateVector(insts),
                                   ctx.fbb.CreateVector(sps), ctx.fbb.CreateVector(tcs),
                                   ctx.fbb.CreateVectorOfStructs(ud_map_fb));
}

flatbuffers::Offset<ir_pack::GateSwitchSection> BuildGateSwitchSection(PackWriterCtx& ctx,
                                                                       const ir::GateSwitchIR& gs) {
  std::vector<flatbuffers::Offset<ir_pack::SwitchPrimitiveFb>> sws;
  sws.reserve(gs.switches.size());
  for (const auto& sw : gs.switches) {
    const auto ta = PackSignalBitRef(sw.term_a);
    const auto tb = PackSignalBitRef(sw.term_b);
    const auto cn = sw.ctrl_n.has_value() ? PackSignalBitRef(*sw.ctrl_n)
                                          : ir_pack::SignalBitRefFb(kNoId, kNoId, 0u, 0u);
    const auto cp = sw.ctrl_p.has_value() ? PackSignalBitRef(*sw.ctrl_p)
                                          : ir_pack::SignalBitRefFb(kNoId, kNoId, 0u, 0u);
    const auto loc = PackLoc(sw.loc);
    sws.push_back(ir_pack::CreateSwitchPrimitiveFb(
        ctx.fbb, static_cast<uint8_t>(sw.kind), sw.scope.raw, ctx.strings.Intern(sw.inst_name),
        sw.width, &ta, &tb, sw.ctrl_n.has_value(), sw.ctrl_n.has_value() ? &cn : nullptr,
        sw.ctrl_p.has_value(), sw.ctrl_p.has_value() ? &cp : nullptr, sw.out_driver.raw,
        PackDelayTuple(ctx, sw.delays), sw.unit_to_precision_scale, &loc));
  }

  std::vector<ir_pack::PullPrimitiveFb> pulls;
  pulls.reserve(gs.pulls.size());
  for (const auto& p : gs.pulls) {
    pulls.emplace_back(p.scope.raw, ctx.strings.Intern(p.inst_name), PackSignalBitRef(p.target),
                       p.driver.raw, p.is_pullup ? 1u : 0u, static_cast<uint8_t>(p.strength), 0u,
                       PackLoc(p.loc));
  }

  std::vector<flatbuffers::Offset<ir_pack::NetAliasFb>> aliases;
  aliases.reserve(gs.aliases.size());
  for (const auto& al : gs.aliases) {
    std::vector<ir_pack::SignalBitRefFb> mems;
    mems.reserve(al.members.size());
    for (const auto& m : al.members) {
      mems.push_back(PackSignalBitRef(m));
    }
    const auto loc = PackLoc(al.loc);
    aliases.push_back(ir_pack::CreateNetAliasFb(ctx.fbb, al.scope.raw, al.width,
                                                ctx.fbb.CreateVectorOfStructs(mems), &loc));
  }

  std::vector<ir_pack::ArrayElemNetBridgeFb> bridges;
  bridges.reserve(gs.array_bridges.size());
  for (const auto& b : gs.array_bridges) {
    bridges.emplace_back(b.array.raw, b.linear_index, b.proxy_signal.raw, b.proxy_net.raw,
                         b.array_driver.raw);
  }

  std::vector<flatbuffers::Offset<ir_pack::NetStrengthDelayFb>> nms;
  nms.reserve(gs.net_meta.size());
  for (const auto& nm : gs.net_meta) {
    const uint32_t fl = (nm.has_net_delay ? 1u : 0u) | (nm.has_trireg_decay ? 2u : 0u);
    const auto td = PackDelayTriplet(nm.trireg_decay);
    nms.push_back(ir_pack::CreateNetStrengthDelayFb(
        ctx.fbb, nm.net.raw, nm.signal.raw, static_cast<uint8_t>(nm.charge_strength),
        PackDelayTuple(ctx, nm.net_delay), nm.unit_to_precision_scale, fl, &td));
  }

  std::vector<flatbuffers::Offset<ir_pack::DriverStrengthDelayFb>> dms;
  dms.reserve(gs.driver_meta.size());
  for (const auto& dm : gs.driver_meta) {
    const uint32_t fl = (dm.has_strength ? 1u : 0u) | (dm.has_delay ? 2u : 0u);
    dms.push_back(ir_pack::CreateDriverStrengthDelayFb(
        ctx.fbb, dm.net.raw, dm.driver.raw, dm.direct_signal.raw, dm.proc.raw, dm.scope.raw,
        ctx.strings.Intern(dm.prim_name), static_cast<uint8_t>(dm.strength.s0),
        static_cast<uint8_t>(dm.strength.s1), PackDelayTuple(ctx, dm.delays),
        dm.unit_to_precision_scale, fl));
  }

  auto build_u32_map = [](const std::unordered_map<uint32_t, size_t>& m) {
    std::vector<std::pair<uint32_t, uint32_t>> entries;
    entries.reserve(m.size());
    for (const auto& [k, v] : m) {
      entries.emplace_back(k, static_cast<uint32_t>(v));
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<ir_pack::U32U32PairFb> out;
    out.reserve(entries.size());
    for (const auto& [k, v] : entries) {
      out.emplace_back(k, v);
    }
    return out;
  };

  std::vector<std::pair<uint64_t, uint32_t>> dm_key_entries;
  dm_key_entries.reserve(gs.driver_meta_by_key.size());
  for (const auto& [k, v] : gs.driver_meta_by_key) {
    dm_key_entries.emplace_back(k, static_cast<uint32_t>(v));
  }
  std::sort(dm_key_entries.begin(), dm_key_entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<ir_pack::U64U32PairFb> dm_key_fb;
  dm_key_fb.reserve(dm_key_entries.size());
  for (const auto& [k, v] : dm_key_entries) {
    dm_key_fb.emplace_back(k, v);
  }

  return ir_pack::CreateGateSwitchSection(
      ctx.fbb, ctx.fbb.CreateVector(sws), ctx.fbb.CreateVectorOfStructs(pulls),
      ctx.fbb.CreateVector(aliases), ctx.fbb.CreateVectorOfStructs(bridges),
      ctx.fbb.CreateVector(nms), ctx.fbb.CreateVector(dms),
      ctx.fbb.CreateVectorOfStructs(build_u32_map(gs.net_meta_by_net)),
      ctx.fbb.CreateVectorOfStructs(dm_key_fb),
      ctx.fbb.CreateVectorOfStructs(build_u32_map(gs.driver_meta_by_proc)));
}

}  // namespace svpp::ir::ir_cache_detail
