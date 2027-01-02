// =============================================================================
// svpp_ir/src/ir_pack_writer_core.cpp — Core FlatBuffers SoA IR Pack Writer
// =============================================================================

/// @file ir_pack_writer_core.cpp
/// @brief Deterministic FlatBuffers SoA writer for `IrPackHeader`, pools,
///        on-disk path hash tables, `Files`, `Scopes`, `StructLayouts`,
///        `Signals`, `SignalAliases`, `Arrays`, `Nets`, `ProcessTemplates`,
///        and `Processes`.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

template <typename ElemVec>
std::vector<uint32_t> BuildOnDiskPathHashTable(const ElemVec& elems) {
  if (elems.empty()) {
    return {};
  }
  size_t cap = 16u;
  while (cap < elems.size() * 2u) {
    cap <<= 1u;
  }
  std::vector<uint32_t> slots(cap, kNoId);
  const size_t mask = cap - 1u;
  for (uint32_t i = 0u; i < static_cast<uint32_t>(elems.size()); ++i) {
    const std::string_view key(elems[i].full_path);
    size_t idx = static_cast<size_t>(HashIrPath(key)) & mask;
    while (true) {
      const uint32_t cur = slots[idx];
      if (cur == kNoId || elems[cur].full_path == key) {
        slots[idx] = i;
        break;
      }
      idx = (idx + 1u) & mask;
    }
  }
  return slots;
}

uint64_t HashStructFields(std::span<const ir::StructFieldInfo> fields) noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) noexcept { h = (h ^ v) * 1099511628211ULL; };
  mix(fields.size());
  for (const ir::StructFieldInfo& f : fields) {
    mix(HashIrPath(f.name));
    mix((static_cast<uint64_t>(f.lsb_offset) << 32u) | f.width);
    mix((uint64_t{f.is_signed} << 2u) | (uint64_t{f.four_state} << 1u) | uint64_t{f.is_real});
  }
  return h;
}

bool SignalNeedsHvlExt(const ir::SimSignal& s) noexcept {
  return s.class_id.IsValid() || s.covergroup_id.has_value() || s.enum_id.has_value() ||
         s.hvl_key_is_string || s.hvl_key_width != 0u || !s.hvl_key_signed ||
         s.hvl_key_class_id.IsValid() || s.hvl_key_enum_id.has_value() || s.hvl_elem_is_string ||
         s.hvl_elem_is_real || s.hvl_elem_kind != ir::HvlKind::kNone || s.hvl_elem_width != 32u ||
         !s.hvl_elem_signed || s.hvl_elem_four_state || s.queue_capacity != 0u ||
         s.elem_queue_capacity != 0u || s.fixed_array_size != 0u || s.fixed_array_lo != 0 ||
         s.fixed_array_descending || !s.embedded_handle_offsets.empty() ||
         !s.embedded_handle_kinds.empty();
}

flatbuffers::Offset<ir_pack::FilesSection> BuildFilesSection(PackWriterCtx& ctx,
                                                             const SimDesign& d) {
  std::vector<ir_pack::SourceFileFb> rows;
  rows.reserve(d.files.size());
  for (const auto& f : d.files) {
    rows.emplace_back(f.id, ctx.strings.Intern(f.path), f.ip_protected ? 1u : 0u, 0u, 0u);
  }
  return ir_pack::CreateFilesSection(ctx.fbb, ctx.fbb.CreateVectorOfStructs(rows));
}

Result<flatbuffers::Offset<ir_pack::ScopesSection>> BuildScopesSection(PackWriterCtx& ctx,
                                                                       const SimDesign& d) {
  std::vector<ir_pack::ScopeRowFb> rows;
  rows.reserve(d.scopes.size());
  std::vector<uint32_t> children;
  std::vector<uint32_t> signals;
  std::vector<uint32_t> aliases;
  std::vector<uint32_t> arrays;
  std::vector<uint32_t> tmpl_sigs;
  std::vector<uint32_t> tmpl_arrs;
  std::vector<uint32_t> viewports;
  std::vector<ir_pack::StrLogicPairFb> localparams;
  std::vector<ir_pack::StrU32PairFb> subprograms;

  for (const auto& sc : d.scopes) {
    const uint32_t flags =
        (sc.has_timescale ? (1u << 0u) : 0u) | (sc.is_program ? (1u << 1u) : 0u) |
        (sc.is_checker ? (1u << 2u) : 0u) | (sc.ip_protected ? (1u << 3u) : 0u) |
        (sc.ip_rights.allow_waveform ? (1u << 4u) : 0u) |
        (sc.ip_rights.allow_vpi ? (1u << 5u) : 0u) | (sc.ip_rights.allow_debug ? (1u << 6u) : 0u);

    const uint32_t ch_off = static_cast<uint32_t>(children.size());
    for (ScopeId cid : sc.children) {
      children.push_back(cid.raw);
    }
    const uint32_t sig_off = static_cast<uint32_t>(signals.size());
    for (SignalId sid : sc.signals) {
      signals.push_back(sid.raw);
    }
    const uint32_t al_off = static_cast<uint32_t>(aliases.size());
    for (uint32_t aidx : sc.signal_aliases) {
      aliases.push_back(aidx);
    }
    const uint32_t arr_off = static_cast<uint32_t>(arrays.size());
    for (ArrayId aid : sc.arrays) {
      arrays.push_back(aid.raw);
    }
    const uint32_t ts_off = static_cast<uint32_t>(tmpl_sigs.size());
    for (SignalId sid : sc.template_sig_table) {
      tmpl_sigs.push_back(sid.raw);
    }
    const uint32_t ta_off = static_cast<uint32_t>(tmpl_arrs.size());
    for (ArrayId aid : sc.template_arr_table) {
      tmpl_arrs.push_back(aid.raw);
    }
    const uint32_t vp_off = static_cast<uint32_t>(viewports.size());
    for (const auto& vp : sc.ip_rights.viewport_signals) {
      viewports.push_back(ctx.strings.Intern(vp));
    }
    const uint32_t lp_off = static_cast<uint32_t>(localparams.size());
    for (const auto& [lp_name, lp_val] : sc.localparams) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t lid, ctx.logic4s.Intern(lp_val));
      localparams.emplace_back(ctx.strings.Intern(lp_name), lid);
    }
    const uint32_t sp_off = static_cast<uint32_t>(subprograms.size());
    std::vector<std::pair<std::string_view, uint32_t>> sorted_subs;
    sorted_subs.reserve(sc.subprograms.size());
    for (const auto& [k, v] : sc.subprograms) {
      sorted_subs.emplace_back(k, v);
    }
    std::sort(sorted_subs.begin(), sorted_subs.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [k, v] : sorted_subs) {
      subprograms.emplace_back(ctx.strings.Intern(k), v);
    }

    rows.emplace_back(sc.id.raw, sc.parent.raw, ctx.strings.Intern(sc.name),
                      ctx.strings.Intern(sc.full_path), ctx.strings.Intern(sc.module_name),
                      sc.timescale.unit_exp, sc.timescale.precision_exp, flags,
                      static_cast<uint8_t>(sc.ip_rights.error_handling), 0u, 0u, ch_off,
                      static_cast<uint32_t>(sc.children.size()), sig_off,
                      static_cast<uint32_t>(sc.signals.size()), al_off,
                      static_cast<uint32_t>(sc.signal_aliases.size()), arr_off,
                      static_cast<uint32_t>(sc.arrays.size()), ts_off,
                      static_cast<uint32_t>(sc.template_sig_table.size()), ta_off,
                      static_cast<uint32_t>(sc.template_arr_table.size()), vp_off,
                      static_cast<uint32_t>(sc.ip_rights.viewport_signals.size()), lp_off,
                      static_cast<uint32_t>(sc.localparams.size()), sp_off,
                      static_cast<uint32_t>(sorted_subs.size()));
  }

  return ir_pack::CreateScopesSection(
      ctx.fbb, ctx.fbb.CreateVectorOfStructs(rows), ctx.fbb.CreateVector(children),
      ctx.fbb.CreateVector(signals), ctx.fbb.CreateVector(aliases), ctx.fbb.CreateVector(arrays),
      ctx.fbb.CreateVector(tmpl_sigs), ctx.fbb.CreateVector(tmpl_arrs),
      ctx.fbb.CreateVector(viewports), ctx.fbb.CreateVectorOfStructs(localparams),
      ctx.fbb.CreateVectorOfStructs(subprograms));
}

struct StructLayoutResult {
  flatbuffers::Offset<ir_pack::StructLayoutsSection> section;
  std::vector<uint32_t> signal_layout_ids;
};

StructLayoutResult BuildStructLayoutsSection(PackWriterCtx& ctx, const SimDesign& d) {
  std::vector<uint32_t> sig_layout_ids(d.signals.size(), kNoId);
  std::vector<std::span<const ir::StructFieldInfo>> unique_layouts;
  std::unordered_map<const ir::StructFieldInfo*, uint32_t> ptr_to_idx;
  std::unordered_map<uint64_t, std::vector<uint32_t>> hash_buckets;

  for (size_t i = 0; i < d.signals.size(); ++i) {
    const auto fields = d.signals[i].StructFields();
    if (fields.empty()) {
      continue;
    }
    if (const auto pit = ptr_to_idx.find(fields.data()); pit != ptr_to_idx.end()) {
      sig_layout_ids[i] = pit->second;
      continue;
    }
    const uint64_t h = HashStructFields(fields);
    std::optional<uint32_t> found;
    if (const auto bit = hash_buckets.find(h); bit != hash_buckets.end()) {
      for (uint32_t cand : bit->second) {
        if (std::ranges::equal(unique_layouts[cand], fields)) {
          found = cand;
          break;
        }
      }
    }
    uint32_t idx = 0u;
    if (found.has_value()) {
      idx = *found;
    } else {
      idx = static_cast<uint32_t>(unique_layouts.size());
      unique_layouts.push_back(fields);
      hash_buckets[h].push_back(idx);
    }
    ptr_to_idx.emplace(fields.data(), idx);
    sig_layout_ids[i] = idx;
  }

  std::vector<ir_pack::StructFieldFb> flat_fields;
  std::vector<uint32_t> offsets;
  offsets.reserve(unique_layouts.size() + 1u);
  offsets.push_back(0u);
  for (const auto fields : unique_layouts) {
    for (const auto& sf : fields) {
      const uint32_t fl =
          (sf.is_signed ? 1u : 0u) | (sf.four_state ? 2u : 0u) | (sf.is_real ? 4u : 0u);
      flat_fields.emplace_back(ctx.strings.Intern(sf.name), sf.lsb_offset, sf.width, fl);
    }
    offsets.push_back(static_cast<uint32_t>(flat_fields.size()));
  }

  return StructLayoutResult{
      .section = ir_pack::CreateStructLayoutsSection(
          ctx.fbb, ctx.fbb.CreateVectorOfStructs(flat_fields), ctx.fbb.CreateVector(offsets)),
      .signal_layout_ids = std::move(sig_layout_ids),
  };
}

Result<flatbuffers::Offset<ir_pack::SignalsSection>> BuildSignalsSection(
    PackWriterCtx& ctx, const SimDesign& d, std::span<const uint32_t> sig_layout_ids) {
  std::vector<ir_pack::SignalCoreFb> cores;
  cores.reserve(d.signals.size());
  std::vector<flatbuffers::Offset<ir_pack::SignalHvlExtFb>> hvl_exts;

  for (size_t i = 0; i < d.signals.size(); ++i) {
    const auto& s = d.signals[i];
    SVPP_ASSIGN_OR_RETURN(const uint32_t init_lid, ctx.logic4s.Intern(s.init_val));
    uint32_t hvl_ext_id = kNoId;
    if (SignalNeedsHvlExt(s)) {
      hvl_ext_id = static_cast<uint32_t>(hvl_exts.size());
      std::vector<uint8_t> ehk;
      ehk.reserve(s.embedded_handle_kinds.size());
      for (ir::HvlKind hk : s.embedded_handle_kinds) {
        ehk.push_back(static_cast<uint8_t>(hk));
      }
      hvl_exts.push_back(ir_pack::CreateSignalHvlExtFb(
          ctx.fbb, s.class_id.raw, s.covergroup_id.has_value(), s.covergroup_id.value_or(0u),
          s.enum_id.has_value(), s.enum_id.value_or(0u), s.hvl_key_is_string, s.hvl_key_width,
          s.hvl_key_signed, s.hvl_key_class_id.raw, s.hvl_key_enum_id.has_value(),
          s.hvl_key_enum_id.value_or(0u), s.hvl_elem_is_string, s.hvl_elem_is_real,
          static_cast<uint8_t>(s.hvl_elem_kind), s.hvl_elem_width, s.hvl_elem_signed,
          s.hvl_elem_four_state, s.queue_capacity, s.elem_queue_capacity, s.fixed_array_size,
          s.fixed_array_lo, s.fixed_array_descending,
          ctx.fbb.CreateVector(s.embedded_handle_offsets), ctx.fbb.CreateVector(ehk)));
    }
    const uint32_t flags = (s.is_signed ? (1u << 0u) : 0u) | (s.four_state ? (1u << 1u) : 0u) |
                           (s.is_port ? (1u << 2u) : 0u) | (s.is_input_port ? (1u << 3u) : 0u) |
                           (s.is_inout ? (1u << 4u) : 0u) | (s.is_ref ? (1u << 5u) : 0u) |
                           (s.has_explicit_init ? (1u << 6u) : 0u) | (s.is_real ? (1u << 7u) : 0u) |
                           (s.is_shortreal ? (1u << 8u) : 0u) |
                           (s.is_user_nettype ? (1u << 9u) : 0u) | (s.is_const ? (1u << 10u) : 0u) |
                           (s.ip_protected ? (1u << 11u) : 0u);
    cores.emplace_back(s.id.raw, s.scope.raw, ctx.strings.Intern(s.name),
                       ctx.strings.Intern(s.full_path), s.width, s.msb, s.lsb, flags,
                       static_cast<uint8_t>(s.net_kind), static_cast<uint8_t>(s.hvl_kind), 0u,
                       init_lid, s.backing_net.raw, sig_layout_ids[i], hvl_ext_id, PackLoc(s.loc));
  }

  std::vector<std::pair<uint32_t, const std::vector<std::pair<int32_t, int32_t>>*>> spd;
  spd.reserve(d.signal_packed_dims.size());
  for (const auto& [sid, dims] : d.signal_packed_dims) {
    spd.emplace_back(sid, &dims);
  }
  std::sort(spd.begin(), spd.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<flatbuffers::Offset<ir_pack::SignalPackedDimEntryFb>> spd_fbs;
  spd_fbs.reserve(spd.size());
  for (const auto& [sid, dims] : spd) {
    std::vector<ir_pack::I32PairFb> dm;
    dm.reserve(dims->size());
    for (const auto& [msb, lsb] : *dims) {
      dm.emplace_back(msb, lsb);
    }
    spd_fbs.push_back(
        ir_pack::CreateSignalPackedDimEntryFb(ctx.fbb, sid, ctx.fbb.CreateVectorOfStructs(dm)));
  }

  std::vector<std::pair<uint32_t, const std::vector<ClassFieldDim>*>> sud;
  sud.reserve(d.signal_unpacked_dims.size());
  for (const auto& [sid, dims] : d.signal_unpacked_dims) {
    sud.emplace_back(sid, &dims);
  }
  std::sort(sud.begin(), sud.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<flatbuffers::Offset<ir_pack::SignalUnpackedDimEntryFb>> sud_fbs;
  sud_fbs.reserve(sud.size());
  for (const auto& [sid, dims] : sud) {
    std::vector<ir_pack::ClassFieldDimFb> dm;
    dm.reserve(dims->size());
    for (const auto& dim : *dims) {
      dm.push_back(PackClassFieldDim(dim));
    }
    sud_fbs.push_back(
        ir_pack::CreateSignalUnpackedDimEntryFb(ctx.fbb, sid, ctx.fbb.CreateVectorOfStructs(dm)));
  }

  return ir_pack::CreateSignalsSection(
      ctx.fbb, ctx.fbb.CreateVectorOfStructs(cores), ctx.fbb.CreateVector(hvl_exts),
      ctx.fbb.CreateVector(spd_fbs), ctx.fbb.CreateVector(sud_fbs));
}

flatbuffers::Offset<ir_pack::SignalAliasesSection> BuildSignalAliasesSection(PackWriterCtx& ctx,
                                                                             const SimDesign& d) {
  std::vector<ir_pack::SignalAliasFb> rows;
  rows.reserve(d.signal_aliases.size());
  for (const auto& al : d.signal_aliases) {
    const uint8_t flags =
        static_cast<uint8_t>((al.is_port ? 1u : 0u) | (al.is_input_port ? 2u : 0u) |
                             (al.is_inout ? 4u : 0u) | (al.ip_protected ? 8u : 0u));
    rows.emplace_back(al.scope.raw, ctx.strings.Intern(al.name), ctx.strings.Intern(al.full_path),
                      al.target.raw, static_cast<uint8_t>(al.net_kind), flags, 0u);
  }
  return ir_pack::CreateSignalAliasesSection(ctx.fbb, ctx.fbb.CreateVectorOfStructs(rows));
}

Result<flatbuffers::Offset<ir_pack::ArraysSection>> BuildArraysSection(PackWriterCtx& ctx,
                                                                       const SimDesign& d) {
  std::vector<ir_pack::ArrayRowFb> rows;
  rows.reserve(d.arrays.size());
  std::vector<ir_pack::ArrayDimFb> dims;
  std::vector<uint32_t> eh_offsets;

  for (const auto& a : d.arrays) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t init_lid, ctx.logic4s.Intern(a.elem_init));
    const uint32_t dims_off = static_cast<uint32_t>(dims.size());
    for (const auto& dm : a.dims) {
      dims.emplace_back(dm.left, dm.right, dm.count);
    }
    const uint32_t eh_off = static_cast<uint32_t>(eh_offsets.size());
    for (uint32_t off : a.embedded_handle_offsets) {
      eh_offsets.push_back(off);
    }
    const uint32_t flags = (a.elem_signed ? 1u : 0u) | (a.elem_four_state ? 2u : 0u) |
                           (a.elem_is_real ? 4u : 0u) | (a.ip_protected ? 8u : 0u);
    rows.emplace_back(a.id.raw, a.scope.raw, ctx.strings.Intern(a.name),
                      ctx.strings.Intern(a.full_path), a.elem_width, a.total_elems, init_lid, flags,
                      static_cast<uint8_t>(a.net_kind), static_cast<uint8_t>(a.hvl_elem_kind), 0u,
                      dims_off, static_cast<uint32_t>(a.dims.size()), eh_off,
                      static_cast<uint32_t>(a.embedded_handle_offsets.size()), PackLoc(a.loc));
  }
  return ir_pack::CreateArraysSection(ctx.fbb, ctx.fbb.CreateVectorOfStructs(rows),
                                      ctx.fbb.CreateVectorOfStructs(dims),
                                      ctx.fbb.CreateVector(eh_offsets));
}

flatbuffers::Offset<ir_pack::NetsSection> BuildNetsSection(PackWriterCtx& ctx, const SimDesign& d) {
  std::vector<ir_pack::NetRowFb> rows;
  rows.reserve(d.nets.size());
  std::vector<ir_pack::NetDriverSlotFb> drivers;
  for (const auto& net : d.nets) {
    const uint32_t drv_off = static_cast<uint32_t>(drivers.size());
    for (const auto& ds : net.drivers) {
      drivers.emplace_back(ds.id.raw, ds.bit_lsb, ds.width, PackLoc(ds.loc));
    }
    const uint8_t flags =
        static_cast<uint8_t>((net.is_real ? 1u : 0u) | (net.resolution_fn.has_value() ? 2u : 0u));
    rows.emplace_back(net.id.raw, net.signal.raw, net.width, static_cast<uint8_t>(net.kind), flags,
                      0u, net.resolution_fn.value_or(0u), drv_off,
                      static_cast<uint32_t>(net.drivers.size()));
  }
  return ir_pack::CreateNetsSection(ctx.fbb, ctx.fbb.CreateVectorOfStructs(rows),
                                    ctx.fbb.CreateVectorOfStructs(drivers));
}

Result<flatbuffers::Offset<ir_pack::ProcessTemplatesSection>> BuildProcessTemplatesSection(
    PackWriterCtx& ctx, const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::ProcessTemplateFb>> tmpls;
  tmpls.reserve(d.process_templates.size());
  for (const auto& tmpl : d.process_templates) {
    std::vector<flatbuffers::Offset<ir_pack::LocalSlotMetaFb>> locals;
    locals.reserve(tmpl.locals.size());
    for (const auto& lm : tmpl.locals) {
      SVPP_ASSIGN_OR_RETURN(auto lfb, PackLocalSlotMeta(ctx, lm));
      locals.push_back(lfb);
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t body_id, EmitStmt(ctx, tmpl.body.get()));
    SVPP_ASSIGN_OR_RETURN(const uint32_t rhs_id, EmitExpr(ctx, tmpl.cont_rhs.get()));
    std::vector<ir_pack::TemplateSigSlotFb> sig_slots;
    sig_slots.reserve(tmpl.sig_slots.size());
    for (const auto& sm : tmpl.sig_slots) {
      sig_slots.emplace_back(sm.slot, sm.width,
                             (sm.is_signed ? 1u : 0u) | (sm.four_state ? 2u : 0u));
    }
    std::vector<ir_pack::TemplateArrSlotFb> arr_slots;
    arr_slots.reserve(tmpl.arr_slots.size());
    for (const auto& am : tmpl.arr_slots) {
      arr_slots.emplace_back(am.slot, am.elem_width, am.dim_count,
                             (am.elem_signed ? 1u : 0u) | (am.elem_four_state ? 2u : 0u));
    }
    const auto loc_fb = PackLoc(tmpl.loc);
    tmpls.push_back(ir_pack::CreateProcessTemplateFb(
        ctx.fbb, tmpl.id.raw, static_cast<uint8_t>(tmpl.kind), ctx.fbb.CreateVector(locals),
        body_id, rhs_id, ctx.fbb.CreateVectorOfStructs(sig_slots),
        ctx.fbb.CreateVectorOfStructs(arr_slots), ctx.fbb.CreateVector(tmpl.read_sig_slots),
        ctx.fbb.CreateVector(tmpl.read_arr_slots), ctx.fbb.CreateVector(tmpl.write_sig_slots),
        ctx.fbb.CreateVector(tmpl.write_arr_slots), tmpl.cont_net_target_slot,
        tmpl.cont_net_slice_lsb, tmpl.cont_net_width, &loc_fb));
  }
  return ir_pack::CreateProcessTemplatesSection(ctx.fbb, ctx.fbb.CreateVector(tmpls));
}

Result<flatbuffers::Offset<ir_pack::ProcessesSection>> BuildProcessesSection(PackWriterCtx& ctx,
                                                                             const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::SimProcessFb>> procs;
  procs.reserve(d.processes.size());
  for (const auto& p : d.processes) {
    std::vector<ir_pack::SensitivityFb> sens;
    sens.reserve(p.sensitivity.size());
    for (const auto& s : p.sensitivity) {
      SVPP_ASSIGN_OR_RETURN(auto sfb, PackSensitivity(ctx, s));
      sens.push_back(sfb);
    }
    std::vector<flatbuffers::Offset<ir_pack::LocalSlotMetaFb>> locals;
    locals.reserve(p.locals.size());
    for (const auto& lm : p.locals) {
      SVPP_ASSIGN_OR_RETURN(auto lfb, PackLocalSlotMeta(ctx, lm));
      locals.push_back(lfb);
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t body_id, EmitStmt(ctx, p.body.get()));
    SVPP_ASSIGN_OR_RETURN(const uint32_t rhs_id, EmitExpr(ctx, p.cont_rhs.get()));
    ir_pack::NetDriverTargetFb cnt(kNoId, kNoId, 0u, 0u);
    if (p.cont_net_target.has_value()) {
      cnt = ir_pack::NetDriverTargetFb(p.cont_net_target->net.raw, p.cont_net_target->driver.raw,
                                       p.cont_net_target->slice_lsb, p.cont_net_target->width);
    }
    flatbuffers::Offset<ir_pack::GateEvalSpecFb> gate_off = 0;
    if (p.gate_spec.has_value()) {
      SVPP_ASSIGN_OR_RETURN(gate_off, PackGateEvalSpec(ctx, *p.gate_spec));
    }
    std::vector<uint32_t> rs;
    rs.reserve(p.read_signals.size());
    for (SignalId sid : p.read_signals) {
      rs.push_back(sid.raw);
    }
    std::vector<uint32_t> ra;
    ra.reserve(p.read_arrays.size());
    for (ArrayId aid : p.read_arrays) {
      ra.push_back(aid.raw);
    }
    std::vector<uint32_t> ws;
    ws.reserve(p.write_signals.size());
    for (SignalId sid : p.write_signals) {
      ws.push_back(sid.raw);
    }
    const uint32_t flags = (p.is_reactive ? 1u : 0u) | (p.is_var_init ? 2u : 0u);
    const auto loc_fb = PackLoc(p.loc);
    procs.push_back(ir_pack::CreateSimProcessFb(
        ctx.fbb, p.id.raw, p.scope.raw, p.template_id.raw, static_cast<uint8_t>(p.kind), flags,
        ctx.fbb.CreateVectorOfStructs(sens), ctx.fbb.CreateVector(locals), body_id, rhs_id,
        p.cont_net_target.has_value(), p.cont_net_target.has_value() ? &cnt : nullptr, gate_off,
        ctx.fbb.CreateVector(rs), ctx.fbb.CreateVector(ra), ctx.fbb.CreateVector(ws), &loc_fb));
  }
  return ir_pack::CreateProcessesSection(ctx.fbb, ctx.fbb.CreateVector(procs));
}

flatbuffers::Offset<ir_pack::IrPackHeader> BuildHeader(PackWriterCtx& ctx, const SimDesign& d,
                                                       std::string_view source_fingerprint) {
  std::vector<ir_pack::SectionVersionFb> sections;
  sections.reserve(22u);
  for (uint16_t sid = 1u; sid <= 22u; ++sid) {
    sections.emplace_back(sid, kCurrentSectionVersion, kCurrentSectionVersion, 0u);
  }
  const auto fp_off = ctx.fbb.CreateString(source_fingerprint.data(), source_fingerprint.size());
  return ir_pack::CreateIrPackHeader(
      ctx.fbb, kIrPackContainerVersion, kIrCacheSchemaVersion, kIrCacheLayoutFingerprint, fp_off,
      d.timescale.unit_exp, d.timescale.precision_exp, ctx.fbb.CreateVectorOfStructs(sections));
}

}  // namespace

std::vector<uint8_t> WrapIrPackEnvelope(std::span<const uint8_t> payload,
                                        cache::Blake3Digest* out_digest) {
  const cache::Blake3Digest digest = cache::Blake3Stream::HashBytes(payload);
  if (out_digest != nullptr) {
    *out_digest = digest;
  }
  std::vector<uint8_t> out(kIrPackEnvelopeBytes + payload.size());
  std::memcpy(out.data(), kIrPackEnvelopeMagic.data(), kIrPackEnvelopeMagic.size());
  const uint64_t len = static_cast<uint64_t>(payload.size());
  for (uint32_t i = 0; i < 8u; ++i) {
    out[8u + i] = static_cast<uint8_t>((len >> (i * 8u)) & 0xFFu);
  }
  std::memcpy(out.data() + 16u, digest.bytes.data(), digest.bytes.size());
  if (!payload.empty()) {
    std::memcpy(out.data() + kIrPackEnvelopeBytes, payload.data(), payload.size());
  }
  return out;
}

std::optional<std::span<const uint8_t>> UnwrapVerifiedIrPackEnvelope(
    std::span<const uint8_t> raw, cache::Blake3Digest* out_digest) noexcept {
  if (raw.size() < kIrPackEnvelopeBytes) {
    return std::nullopt;
  }
  if (std::memcmp(raw.data(), kIrPackEnvelopeMagic.data(), kIrPackEnvelopeMagic.size()) != 0) {
    return std::nullopt;
  }
  uint64_t payload_len = 0u;
  for (uint32_t i = 0; i < 8u; ++i) {
    payload_len |= static_cast<uint64_t>(raw[8u + i]) << (i * 8u);
  }
  if (payload_len > raw.size() - kIrPackEnvelopeBytes ||
      raw.size() != kIrPackEnvelopeBytes + static_cast<size_t>(payload_len)) {
    return std::nullopt;
  }
  const std::span<const uint8_t> payload = raw.subspan(kIrPackEnvelopeBytes);
  const cache::Blake3Digest computed = cache::Blake3Stream::HashBytes(payload);
  if (std::memcmp(computed.bytes.data(), raw.data() + 16u, computed.bytes.size()) != 0) {
    return std::nullopt;
  }
  if (out_digest != nullptr) {
    *out_digest = computed;
  }
  return payload;
}

ir_pack::ClassFieldDimFb PackClassFieldDim(const ir::ClassFieldDim& d) noexcept {
  const uint8_t flags =
      static_cast<uint8_t>((d.fixed_descending ? 1u : 0u) | (d.key_is_string ? 2u : 0u) |
                           (d.key_signed ? 4u : 0u) | (d.key_enum_id.has_value() ? 8u : 0u));
  return ir_pack::ClassFieldDimFb(d.fixed_lo, d.fixed_size, d.queue_capacity, d.key_width,
                                  d.key_class_id.raw, d.key_enum_id.value_or(0u),
                                  static_cast<uint8_t>(d.kind), flags, 0u);
}

Result<flatbuffers::Offset<ir_pack::LocalSlotMetaFb>> PackLocalSlotMeta(
    PackWriterCtx& ctx, const ir::LocalSlotMeta& lm) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t init_lid, ctx.logic4s.Intern(lm.init_val));
  std::vector<uint8_t> ehk;
  ehk.reserve(lm.embedded_handle_kinds.size());
  for (ir::HvlKind hk : lm.embedded_handle_kinds) {
    ehk.push_back(static_cast<uint8_t>(hk));
  }
  std::vector<ir_pack::ClassFieldDimFb> udims;
  udims.reserve(lm.unpacked_dims.size());
  for (const auto& dm : lm.unpacked_dims) {
    udims.push_back(PackClassFieldDim(dm));
  }
  const uint32_t flags =
      (lm.is_signed ? (1u << 0u) : 0u) | (lm.four_state ? (1u << 1u) : 0u) |
      (lm.is_real ? (1u << 2u) : 0u) | (lm.hvl_elem_signed ? (1u << 3u) : 0u) |
      (lm.hvl_elem_four_state ? (1u << 4u) : 0u) | (lm.hvl_key_is_string ? (1u << 5u) : 0u) |
      (lm.hvl_key_signed ? (1u << 6u) : 0u) | (lm.hvl_elem_is_string ? (1u << 7u) : 0u) |
      (lm.hvl_elem_is_real ? (1u << 8u) : 0u) | (lm.fixed_array_descending ? (1u << 9u) : 0u);
  return ir_pack::CreateLocalSlotMetaFb(
      ctx.fbb, ctx.strings.Intern(lm.name), lm.width, flags, static_cast<uint8_t>(lm.hvl_kind),
      lm.class_id.raw, lm.covergroup_id.has_value(), lm.covergroup_id.value_or(0u),
      lm.enum_id.has_value(), lm.enum_id.value_or(0u), lm.hvl_elem_width, lm.hvl_key_width,
      lm.hvl_key_class_id.raw, lm.hvl_key_enum_id.has_value(), lm.hvl_key_enum_id.value_or(0u),
      static_cast<uint8_t>(lm.hvl_elem_kind), lm.queue_capacity, lm.elem_queue_capacity,
      lm.fixed_array_size, lm.fixed_array_lo, init_lid, ctx.strings.Intern(lm.init_str),
      ctx.fbb.CreateVector(lm.embedded_handle_offsets), ctx.fbb.CreateVector(ehk),
      ctx.fbb.CreateVectorOfStructs(udims));
}

Result<std::vector<uint8_t>> BuildIrPackFlatBuffer(const SimDesign& design,
                                                   std::string_view source_fingerprint) {
  PackWriterCtx ctx;
  const auto files_off = BuildFilesSection(ctx, design);
  SVPP_ASSIGN_OR_RETURN(const auto scopes_off, BuildScopesSection(ctx, design));
  const auto struct_res = BuildStructLayoutsSection(ctx, design);
  SVPP_ASSIGN_OR_RETURN(const auto signals_off,
                        BuildSignalsSection(ctx, design, struct_res.signal_layout_ids));
  const auto aliases_off = BuildSignalAliasesSection(ctx, design);
  SVPP_ASSIGN_OR_RETURN(const auto arrays_off, BuildArraysSection(ctx, design));
  const auto nets_off = BuildNetsSection(ctx, design);
  SVPP_ASSIGN_OR_RETURN(const auto tmpls_off, BuildProcessTemplatesSection(ctx, design));
  SVPP_ASSIGN_OR_RETURN(const auto procs_off, BuildProcessesSection(ctx, design));
  SVPP_ASSIGN_OR_RETURN(const auto subprogs_off, BuildSubprogramsSection(ctx, design));
  SVPP_ASSIGN_OR_RETURN(const auto enums_classes_off, BuildEnumsClassesSection(ctx, design));
  SVPP_ASSIGN_OR_RETURN(const auto covergroups_off, BuildCovergroupsSection(ctx, design));
  SVPP_ASSIGN_OR_RETURN(const auto sva_off, BuildSvaSection(ctx, design));
  SVPP_ASSIGN_OR_RETURN(const auto clockings_off, BuildClockingsSection(ctx, design));
  const auto gls_off = BuildGlsSection(ctx, design.gls);
  const auto gate_switch_off = BuildGateSwitchSection(ctx, design.gate_switch);

  // Build constraints AFTER expr/stmt/procs/subprogs so RandomizeIrExpr inline constraints are
  // included in the ConstraintsSection arenas.
  SVPP_ASSIGN_OR_RETURN(const auto constraints_off, BuildConstraintsSection(ctx, design));

  const auto expr_arena_off = FinishExprArenaSection(ctx);
  const auto stmt_arena_off = FinishStmtArenaSection(ctx);

  const auto path_hash_off = ir_pack::CreatePathHashTableSection(
      ctx.fbb, ctx.fbb.CreateVector(BuildOnDiskPathHashTable(design.signals)),
      ctx.fbb.CreateVector(BuildOnDiskPathHashTable(design.signal_aliases)),
      ctx.fbb.CreateVector(BuildOnDiskPathHashTable(design.arrays)),
      ctx.fbb.CreateVector(BuildOnDiskPathHashTable(design.scopes)));

  const auto string_pool_off = ctx.strings.Finish(ctx.fbb);
  const auto logic4_pool_off = ctx.logic4s.Finish(ctx.fbb);
  const auto header_off = BuildHeader(ctx, design, source_fingerprint);

  const auto root_off = ir_pack::CreateIrPack(
      ctx.fbb, header_off, string_pool_off, path_hash_off, logic4_pool_off, files_off, scopes_off,
      struct_res.section, signals_off, aliases_off, arrays_off, nets_off, expr_arena_off,
      stmt_arena_off, tmpls_off, procs_off, subprogs_off, enums_classes_off, constraints_off,
      covergroups_off, sva_off, clockings_off, gls_off, gate_switch_off);
  ir_pack::FinishIrPackBuffer(ctx.fbb, root_off);

  const uint8_t* ptr = ctx.fbb.GetBufferPointer();
  const size_t sz = static_cast<size_t>(ctx.fbb.GetSize());
  return std::vector<uint8_t>(ptr, ptr + sz);
}

}  // namespace svpp::ir::ir_cache_detail
