// =============================================================================
// svpp_ir/src/ir_pack_reader_gls.cpp — GLS Timing & Gate/Switch Pack Hydrator
// =============================================================================

/// @file ir_pack_reader_gls.cpp
/// @brief Strict bounds-checked FlatBuffers SoA hydrator for `ir::GlsTimingIR`
///        and `ir::GateSwitchIR`.

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

inline constexpr size_t kMaxDelayTupleValues = 64u;
inline constexpr unsigned kUdpMaskBits = 0x7u;

Result<ir::DelayTriplet> UnpackDelayTriplet(const ir_pack::DelayTripletFb* fb) {
  ir::DelayTriplet t;
  if (fb == nullptr) {
    return t;
  }
  const uint8_t m = fb->present_mask();
  if ((m & ~0x7u) != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid DelayTriplet present_mask"));
  }
  if ((m & 1u) != 0u) {
    if (!std::isfinite(fb->min_val())) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "non-finite DelayTriplet min_val"));
    }
    t.min_val = fb->min_val();
  }
  if ((m & 2u) != 0u) {
    if (!std::isfinite(fb->typ_val())) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "non-finite DelayTriplet typ_val"));
    }
    t.typ_val = fb->typ_val();
  }
  if ((m & 4u) != 0u) {
    if (!std::isfinite(fb->max_val())) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "non-finite DelayTriplet max_val"));
    }
    t.max_val = fb->max_val();
  }
  return t;
}

Result<ir::DelayTuple> UnpackDelayTuple(
    PackReaderCtx& ctx, const flatbuffers::Vector<const ir_pack::DelayTripletFb*>* vec) {
  ir::DelayTuple dt;
  if (vec == nullptr) {
    return dt;
  }
  if (vec->size() > kMaxDelayTupleValues) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid DelayTuple count in IR pack"));
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::DelayTriplet>(vec->size()));
  dt.values.reserve(vec->size());
  for (const auto* t : *vec) {
    SVPP_ASSIGN_OR_RETURN(auto dt_val, UnpackDelayTriplet(t));
    dt.values.push_back(dt_val);
  }
  return dt;
}

Result<ir::UdpSymbol> UnpackUdpSymbol(const ir_pack::UdpSymbolFb* fb) {
  if (fb == nullptr) {
    return ir::UdpSymbol{};
  }
  if (((static_cast<unsigned>(fb->level_mask()) & ~kUdpMaskBits) != 0u) ||
      ((static_cast<unsigned>(fb->edge_from_mask()) & ~kUdpMaskBits) != 0u) ||
      ((static_cast<unsigned>(fb->edge_to_mask()) & ~kUdpMaskBits) != 0u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid UdpSymbol bitmask in IR pack"));
  }
  return ir::UdpSymbol{.is_edge = fb->is_edge() != 0u,
                       .is_no_change = fb->is_no_change() != 0u,
                       .level_mask = fb->level_mask(),
                       .edge_from_mask = fb->edge_from_mask(),
                       .edge_to_mask = fb->edge_to_mask()};
}

Result<std::optional<ir::TimingConditionIR>> UnpackTimingCondition(
    PackReaderCtx& ctx, const ir_pack::TimingConditionFb* fb) {
  if (fb == nullptr) {
    return std::optional<ir::TimingConditionIR>{};
  }
  ir::TimingConditionIR cond;
  cond.is_or = fb->is_or();
  if (fb->terms() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::TimingCondTerm>(fb->terms()->size()));
    cond.terms.reserve(fb->terms()->size());
    for (const auto* tfb : *fb->terms()) {
      SVPP_ASSIGN_OR_RETURN(auto cmp, DecodeBit4(tfb->cmp_val()));
      const uint8_t fl = tfb->flags();
      cond.terms.push_back(ir::TimingCondTerm{.sig = SignalId(tfb->sig()),
                                              .negate = (fl & 1u) != 0u,
                                              .has_cmp = (fl & 2u) != 0u,
                                              .is_ne = (fl & 4u) != 0u,
                                              .cmp_val = cmp});
    }
  }
  return std::optional<ir::TimingConditionIR>(std::move(cond));
}

ir::SignalBitRef UnpackSignalBitRef(const ir_pack::SignalBitRefFb* fb) noexcept {
  if (fb == nullptr) {
    return ir::SignalBitRef{};
  }
  return ir::SignalBitRef{.signal = SignalId(fb->signal()),
                          .net = NetId(fb->net()),
                          .lsb = fb->lsb(),
                          .width = fb->width()};
}

}  // namespace

Status HydrateGlsSection(PackReaderCtx& ctx, ir::GlsTimingIR& gls) {
  const auto* sec = ctx.root->gls();
  if (sec == nullptr) {
    return OkStatus();
  }
  if (sec->udp_defs() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::UdpDefIR>(sec->udp_defs()->size()));
    gls.udp_defs.reserve(sec->udp_defs()->size());
    for (const auto* dfb : *sec->udp_defs()) {
      ir::UdpDefIR def;
      SVPP_ASSIGN_OR_RETURN(def.name, ctx.GetStr(dfb->name_str()));
      def.is_sequential = dfb->is_sequential();
      SVPP_ASSIGN_OR_RETURN(def.initial_val, DecodeBit4(dfb->initial_val()));
      if (dfb->port_name_strs() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(dfb->port_name_strs()->size()));
        def.port_names.reserve(dfb->port_name_strs()->size());
        for (uint32_t sid : *dfb->port_name_strs()) {
          SVPP_ASSIGN_OR_RETURN(auto pn, ctx.GetStr(sid));
          def.port_names.push_back(std::move(pn));
        }
      }
      if (dfb->rows() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::UdpTableRowIR>(dfb->rows()->size()));
        def.rows.reserve(dfb->rows()->size());
        for (const auto* rfb : *dfb->rows()) {
          ir::UdpTableRowIR row;
          if (rfb->inputs() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::UdpSymbol>(rfb->inputs()->size()));
            row.inputs.reserve(rfb->inputs()->size());
            for (const auto* sym : *rfb->inputs()) {
              SVPP_ASSIGN_OR_RETURN(auto s, UnpackUdpSymbol(sym));
              row.inputs.push_back(s);
            }
          }
          SVPP_ASSIGN_OR_RETURN(row.current_state, UnpackUdpSymbol(rfb->current_state()));
          SVPP_ASSIGN_OR_RETURN(row.next_state, UnpackUdpSymbol(rfb->next_state()));
          def.rows.push_back(std::move(row));
        }
      }
      gls.udp_defs.push_back(std::move(def));
    }
  }
  if (sec->udp_instances() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::UdpInstanceIR>(sec->udp_instances()->size()));
    gls.udp_instances.reserve(sec->udp_instances()->size());
    for (const auto* ifb : *sec->udp_instances()) {
      ir::UdpInstanceIR inst;
      inst.udp_def_idx = ifb->udp_def_idx();
      inst.parent_scope = ScopeId(ifb->parent_scope());
      inst.udp_scope = ScopeId(ifb->udp_scope());
      inst.output_sig = SignalId(ifb->output_sig());
      inst.output_net = NetId(ifb->output_net());
      inst.output_driver = DriverId(ifb->output_driver());
      if (ifb->input_sigs() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(ifb->input_sigs()->size()));
        inst.input_sigs.reserve(ifb->input_sigs()->size());
        for (uint32_t raw : *ifb->input_sigs()) {
          inst.input_sigs.emplace_back(raw);
        }
      }
      SVPP_ASSIGN_OR_RETURN(inst.inst_path, ctx.GetStr(ifb->inst_path_str()));
      SVPP_ASSIGN_OR_RETURN(inst.delays, UnpackDelayTuple(ctx, ifb->delays()));
      inst.unit_to_precision_scale = ifb->unit_to_precision_scale();
      gls.udp_instances.push_back(std::move(inst));
    }
  }
  if (sec->specify_paths() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SpecifyPathIR>(sec->specify_paths()->size()));
    gls.specify_paths.reserve(sec->specify_paths()->size());
    for (const auto* sfb : *sec->specify_paths()) {
      ir::SpecifyPathIR sp;
      sp.scope = ScopeId(sfb->scope());
      SVPP_ASSIGN_OR_RETURN(sp.scope_path, ctx.GetStr(sfb->scope_path_str()));
      SVPP_ASSIGN_OR_RETURN(sp.module_name, ctx.GetStr(sfb->module_name_str()));
      SVPP_ASSIGN_OR_RETURN(sp.src_port, ctx.GetStr(sfb->src_port_str()));
      SVPP_ASSIGN_OR_RETURN(sp.dst_port, ctx.GetStr(sfb->dst_port_str()));
      sp.src_sig = SignalId(sfb->src_sig());
      sp.dst_sig = SignalId(sfb->dst_sig());
      SVPP_ASSIGN_OR_RETURN(sp.src_edge, (CheckedEnum<ir::GlsEdgeKind, ir::GlsEdgeKind::kEdgex0>(
                                             sfb->src_edge(), "invalid SpecifyPath src_edge")));
      const uint32_t fl = sfb->flags();
      sp.is_full_connection = (fl & (1u << 0u)) != 0u;
      sp.is_edge_sensitive = (fl & (1u << 1u)) != 0u;
      sp.is_ifnone = (fl & (1u << 2u)) != 0u;
      sp.has_pathpulse = (fl & (1u << 3u)) != 0u;
      SVPP_ASSIGN_OR_RETURN(sp.cond, UnpackTimingCondition(ctx, sfb->cond()));
      SVPP_ASSIGN_OR_RETURN(sp.cond_text, ctx.GetStr(sfb->cond_text_str()));
      SVPP_ASSIGN_OR_RETURN(sp.delays, UnpackDelayTuple(ctx, sfb->delays()));
      sp.unit_to_precision_scale = sfb->unit_to_precision_scale();
      SVPP_ASSIGN_OR_RETURN(sp.pulse_reject, UnpackDelayTriplet(sfb->pulse_reject()));
      SVPP_ASSIGN_OR_RETURN(sp.pulse_error, UnpackDelayTriplet(sfb->pulse_error()));
      SVPP_ASSIGN_OR_RETURN(sp.pulse_style, (CheckedEnum<ir::PulseStyle, ir::PulseStyle::kOnDetect>(
                                                sfb->pulse_style(), "invalid PulseStyle")));
      gls.specify_paths.push_back(std::move(sp));
    }
  }
  if (sec->timing_checks() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::TimingCheckIR>(sec->timing_checks()->size()));
    gls.timing_checks.reserve(sec->timing_checks()->size());
    for (const auto* tfb : *sec->timing_checks()) {
      ir::TimingCheckIR tc;
      tc.scope = ScopeId(tfb->scope());
      SVPP_ASSIGN_OR_RETURN(tc.scope_path, ctx.GetStr(tfb->scope_path_str()));
      SVPP_ASSIGN_OR_RETURN(tc.module_name, ctx.GetStr(tfb->module_name_str()));
      SVPP_ASSIGN_OR_RETURN(tc.kind,
                            (CheckedEnum<ir::TimingCheckKind, ir::TimingCheckKind::kFullSkew>(
                                tfb->kind(), "invalid TimingCheckKind")));
      SVPP_ASSIGN_OR_RETURN(tc.ref_port, ctx.GetStr(tfb->ref_port_str()));
      SVPP_ASSIGN_OR_RETURN(tc.data_port, ctx.GetStr(tfb->data_port_str()));
      tc.ref_sig = SignalId(tfb->ref_sig());
      tc.data_sig = SignalId(tfb->data_sig());
      SVPP_ASSIGN_OR_RETURN(tc.ref_edge, (CheckedEnum<ir::GlsEdgeKind, ir::GlsEdgeKind::kEdgex0>(
                                             tfb->ref_edge(), "invalid TimingCheck ref_edge")));
      SVPP_ASSIGN_OR_RETURN(tc.data_edge, (CheckedEnum<ir::GlsEdgeKind, ir::GlsEdgeKind::kEdgex0>(
                                              tfb->data_edge(), "invalid TimingCheck data_edge")));
      SVPP_ASSIGN_OR_RETURN(tc.ref_cond, UnpackTimingCondition(ctx, tfb->ref_cond()));
      SVPP_ASSIGN_OR_RETURN(tc.data_cond, UnpackTimingCondition(ctx, tfb->data_cond()));
      SVPP_ASSIGN_OR_RETURN(tc.timestamp_cond, UnpackTimingCondition(ctx, tfb->timestamp_cond()));
      SVPP_ASSIGN_OR_RETURN(tc.timecheck_cond, UnpackTimingCondition(ctx, tfb->timecheck_cond()));
      SVPP_ASSIGN_OR_RETURN(tc.limit1, UnpackDelayTriplet(tfb->limit1()));
      SVPP_ASSIGN_OR_RETURN(tc.limit2, UnpackDelayTriplet(tfb->limit2()));
      tc.unit_to_precision_scale = tfb->unit_to_precision_scale();
      tc.notifier_sig = SignalId(tfb->notifier_sig());
      SVPP_ASSIGN_OR_RETURN(tc.notifier_name, ctx.GetStr(tfb->notifier_name_str()));
      tc.delayed_ref_sig = SignalId(tfb->delayed_ref_sig());
      tc.delayed_data_sig = SignalId(tfb->delayed_data_sig());
      SVPP_ASSIGN_OR_RETURN(tc.delayed_ref_name, ctx.GetStr(tfb->delayed_ref_name_str()));
      SVPP_ASSIGN_OR_RETURN(tc.delayed_data_name, ctx.GetStr(tfb->delayed_data_name_str()));
      tc.event_based_flag = (tfb->flags() & 1u) != 0u;
      tc.remain_active_flag = (tfb->flags() & 2u) != 0u;
      gls.timing_checks.push_back(std::move(tc));
    }
  }
  if (sec->udp_def_by_name() != nullptr) {
    SVPP_RETURN_IF_ERROR(
        ctx.ChargeBytes(static_cast<uint64_t>(sec->udp_def_by_name()->size()) * 64u));
    gls.udp_def_by_name.reserve(sec->udp_def_by_name()->size());
    for (const auto* p : *sec->udp_def_by_name()) {
      SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
      if (!gls.udp_def_by_name.emplace(std::move(k), p->value()).second) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "duplicate gls.udp_def_by_name entry in IR pack"));
      }
    }
  }
  return OkStatus();
}

Status HydrateGateSwitchSection(PackReaderCtx& ctx, ir::GateSwitchIR& gs) {
  const auto* sec = ctx.root->gate_switch();
  if (sec == nullptr) {
    return OkStatus();
  }
  if (sec->switches() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SwitchPrimitiveIR>(sec->switches()->size()));
    gs.switches.reserve(sec->switches()->size());
    for (const auto* sfb : *sec->switches()) {
      ir::SwitchPrimitiveIR sw;
      SVPP_ASSIGN_OR_RETURN(sw.kind,
                            (CheckedEnum<ir::SwitchPrimKind, ir::SwitchPrimKind::kRtranif1>(
                                sfb->kind(), "invalid SwitchPrimKind")));
      sw.scope = ScopeId(sfb->scope());
      SVPP_ASSIGN_OR_RETURN(sw.inst_name, ctx.GetStr(sfb->inst_name_str()));
      sw.width = sfb->width();
      sw.term_a = UnpackSignalBitRef(sfb->term_a());
      sw.term_b = UnpackSignalBitRef(sfb->term_b());
      if (sfb->has_ctrl_n()) {
        sw.ctrl_n = UnpackSignalBitRef(sfb->ctrl_n());
      }
      if (sfb->has_ctrl_p()) {
        sw.ctrl_p = UnpackSignalBitRef(sfb->ctrl_p());
      }
      sw.out_driver = DriverId(sfb->out_driver());
      SVPP_ASSIGN_OR_RETURN(sw.delays, UnpackDelayTuple(ctx, sfb->delays()));
      sw.unit_to_precision_scale = sfb->unit_to_precision_scale();
      sw.loc = UnpackLoc(sfb->loc());
      gs.switches.push_back(std::move(sw));
    }
  }
  if (sec->pulls() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::PullPrimitiveIR>(sec->pulls()->size()));
    gs.pulls.reserve(sec->pulls()->size());
    for (const auto* pfb : *sec->pulls()) {
      ir::PullPrimitiveIR p;
      p.is_pullup = pfb->is_pullup() != 0u;
      p.scope = ScopeId(pfb->scope());
      SVPP_ASSIGN_OR_RETURN(p.inst_name, ctx.GetStr(pfb->inst_name_str()));
      p.target = UnpackSignalBitRef(&pfb->target());
      p.driver = DriverId(pfb->driver());
      SVPP_ASSIGN_OR_RETURN(p.strength,
                            (CheckedEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(
                                pfb->strength(), "invalid PullPrimitive StrengthLevel")));
      p.loc = UnpackLoc(pfb->loc());
      gs.pulls.push_back(std::move(p));
    }
  }
  if (sec->aliases() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::NetAliasIR>(sec->aliases()->size()));
    gs.aliases.reserve(sec->aliases()->size());
    for (const auto* afb : *sec->aliases()) {
      ir::NetAliasIR al;
      al.scope = ScopeId(afb->scope());
      al.width = afb->width();
      if (afb->members() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SignalBitRef>(afb->members()->size()));
        al.members.reserve(afb->members()->size());
        for (const auto* m : *afb->members()) {
          al.members.push_back(UnpackSignalBitRef(m));
        }
      }
      al.loc = UnpackLoc(afb->loc());
      gs.aliases.push_back(std::move(al));
    }
  }
  if (sec->array_bridges() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ArrayElemNetBridgeIR>(sec->array_bridges()->size()));
    gs.array_bridges.reserve(sec->array_bridges()->size());
    for (const auto* b : *sec->array_bridges()) {
      gs.array_bridges.push_back(
          ir::ArrayElemNetBridgeIR{.array = ArrayId(b->array()),
                                   .linear_index = b->linear_index(),
                                   .proxy_signal = SignalId(b->proxy_signal()),
                                   .proxy_net = NetId(b->proxy_net()),
                                   .array_driver = DriverId(b->array_driver())});
    }
  }
  if (sec->net_meta() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::NetStrengthDelayIR>(sec->net_meta()->size()));
    gs.net_meta.reserve(sec->net_meta()->size());
    for (const auto* nfb : *sec->net_meta()) {
      ir::NetStrengthDelayIR nm;
      nm.net = NetId(nfb->net());
      nm.signal = SignalId(nfb->signal());
      SVPP_ASSIGN_OR_RETURN(nm.charge_strength,
                            (CheckedEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(
                                nfb->charge_strength(), "invalid charge_strength")));
      SVPP_ASSIGN_OR_RETURN(nm.net_delay, UnpackDelayTuple(ctx, nfb->net_delay()));
      nm.unit_to_precision_scale = nfb->unit_to_precision_scale();
      nm.has_net_delay = (nfb->flags() & 1u) != 0u;
      nm.has_trireg_decay = (nfb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(nm.trireg_decay, UnpackDelayTriplet(nfb->trireg_decay()));
      gs.net_meta.push_back(std::move(nm));
    }
  }
  if (sec->driver_meta() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::DriverStrengthDelayIR>(sec->driver_meta()->size()));
    gs.driver_meta.reserve(sec->driver_meta()->size());
    for (const auto* dfb : *sec->driver_meta()) {
      ir::DriverStrengthDelayIR dm;
      dm.net = NetId(dfb->net());
      dm.driver = DriverId(dfb->driver());
      dm.direct_signal = SignalId(dfb->direct_signal());
      dm.proc = ProcessId(dfb->proc());
      dm.scope = ScopeId(dfb->scope());
      SVPP_ASSIGN_OR_RETURN(dm.prim_name, ctx.GetStr(dfb->prim_name_str()));
      SVPP_ASSIGN_OR_RETURN(dm.strength.s0,
                            (CheckedEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(
                                dfb->strength_s0(), "invalid driver strength s0")));
      SVPP_ASSIGN_OR_RETURN(dm.strength.s1,
                            (CheckedEnum<ir::StrengthLevel, ir::StrengthLevel::kSupply>(
                                dfb->strength_s1(), "invalid driver strength s1")));
      SVPP_ASSIGN_OR_RETURN(dm.delays, UnpackDelayTuple(ctx, dfb->delays()));
      dm.unit_to_precision_scale = dfb->unit_to_precision_scale();
      dm.has_strength = (dfb->flags() & 1u) != 0u;
      dm.has_delay = (dfb->flags() & 2u) != 0u;
      gs.driver_meta.push_back(std::move(dm));
    }
  }
  if (sec->net_meta_by_net() != nullptr) {
    SVPP_RETURN_IF_ERROR(
        ctx.ChargeBytes(static_cast<uint64_t>(sec->net_meta_by_net()->size()) * 32u));
    gs.net_meta_by_net.reserve(sec->net_meta_by_net()->size());
    for (const auto* p : *sec->net_meta_by_net()) {
      if (!gs.net_meta_by_net.emplace(p->key(), static_cast<size_t>(p->value())).second) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "duplicate net_meta_by_net entry in IR pack"));
      }
    }
  }
  if (sec->driver_meta_by_key() != nullptr) {
    SVPP_RETURN_IF_ERROR(
        ctx.ChargeBytes(static_cast<uint64_t>(sec->driver_meta_by_key()->size()) * 32u));
    gs.driver_meta_by_key.reserve(sec->driver_meta_by_key()->size());
    for (const auto* p : *sec->driver_meta_by_key()) {
      if (!gs.driver_meta_by_key.emplace(p->key(), static_cast<size_t>(p->value())).second) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "duplicate driver_meta_by_key entry in IR pack"));
      }
    }
  }
  if (sec->driver_meta_by_proc() != nullptr) {
    SVPP_RETURN_IF_ERROR(
        ctx.ChargeBytes(static_cast<uint64_t>(sec->driver_meta_by_proc()->size()) * 32u));
    gs.driver_meta_by_proc.reserve(sec->driver_meta_by_proc()->size());
    for (const auto* p : *sec->driver_meta_by_proc()) {
      if (!gs.driver_meta_by_proc.emplace(p->key(), static_cast<size_t>(p->value())).second) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "duplicate driver_meta_by_proc entry in IR pack"));
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::ir::ir_cache_detail
