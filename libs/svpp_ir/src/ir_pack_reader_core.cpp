// =============================================================================
// svpp_ir/src/ir_pack_reader_core.cpp — Core FlatBuffers SoA Section Hydrator
// =============================================================================

/// @file ir_pack_reader_core.cpp
/// @brief Hydrates `Files`, `Scopes`, `StructLayouts`, `Signals`,
///        `SignalAliases`, `Arrays`, `Nets`, `ProcessTemplates`, `Processes`,
///        `ClassFieldDim`, and `LocalSlotMeta` from a verified `IrPack`.

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

template <typename Vec>
[[nodiscard]] Status CheckSlice(uint32_t off, uint32_t len, const Vec* vec, const char* msg) {
  const size_t total = vec != nullptr ? vec->size() : 0u;
  if (static_cast<uint64_t>(off) + static_cast<uint64_t>(len) > total || len > kMaxCacheElements) {
    return std::unexpected(Error::Make(ErrorCode::kIo, msg));
  }
  return OkStatus();
}

}  // namespace

Result<ir::ClassFieldDim> UnpackClassFieldDim(const ir_pack::ClassFieldDimFb& fb) {
  ir::ClassFieldDim d;
  SVPP_ASSIGN_OR_RETURN(
      d.kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(fb.kind(), "invalid ClassFieldDim kind")));
  d.fixed_size = fb.fixed_size();
  d.fixed_lo = fb.fixed_lo();
  const uint8_t fl = fb.flags();
  d.fixed_descending = (fl & 1u) != 0u;
  d.queue_capacity = fb.queue_capacity();
  d.key_is_string = (fl & 2u) != 0u;
  d.key_width = fb.key_width();
  d.key_signed = (fl & 4u) != 0u;
  d.key_class_id = ClassId(fb.key_class_id());
  if ((fl & 8u) != 0u) {
    d.key_enum_id = fb.key_enum_id();
  }
  return d;
}

Result<ir::LocalSlotMeta> UnpackLocalSlotMeta(PackReaderCtx& ctx,
                                              const ir_pack::LocalSlotMetaFb* fb) {
  if (fb == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "null LocalSlotMetaFb in IR pack"));
  }
  ir::LocalSlotMeta lm;
  SVPP_ASSIGN_OR_RETURN(lm.name, ctx.GetStr(fb->name_str()));
  lm.width = fb->width();
  const uint32_t fl = fb->flags();
  lm.is_signed = (fl & (1u << 0u)) != 0u;
  lm.four_state = (fl & (1u << 1u)) != 0u;
  lm.is_real = (fl & (1u << 2u)) != 0u;
  lm.hvl_elem_signed = (fl & (1u << 3u)) != 0u;
  lm.hvl_elem_four_state = (fl & (1u << 4u)) != 0u;
  lm.hvl_key_is_string = (fl & (1u << 5u)) != 0u;
  lm.hvl_key_signed = (fl & (1u << 6u)) != 0u;
  lm.hvl_elem_is_string = (fl & (1u << 7u)) != 0u;
  lm.hvl_elem_is_real = (fl & (1u << 8u)) != 0u;
  lm.fixed_array_descending = (fl & (1u << 9u)) != 0u;
  SVPP_ASSIGN_OR_RETURN(lm.hvl_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                         fb->hvl_kind(), "invalid LocalSlotMeta hvl_kind")));
  lm.class_id = ClassId(fb->class_id());
  if (fb->has_covergroup_id()) {
    lm.covergroup_id = fb->covergroup_id();
  }
  if (fb->has_enum_id()) {
    lm.enum_id = fb->enum_id();
  }
  lm.hvl_elem_width = fb->hvl_elem_width();
  lm.hvl_key_width = fb->hvl_key_width();
  lm.hvl_key_class_id = ClassId(fb->hvl_key_class_id());
  if (fb->has_hvl_key_enum_id()) {
    lm.hvl_key_enum_id = fb->hvl_key_enum_id();
  }
  SVPP_ASSIGN_OR_RETURN(lm.hvl_elem_kind,
                        (CheckedEnum<ir::HvlKind, kMaxHvlKind>(fb->hvl_elem_kind(),
                                                               "invalid LocalSlotMeta elem_kind")));
  lm.queue_capacity = fb->queue_capacity();
  lm.elem_queue_capacity = fb->elem_queue_capacity();
  lm.fixed_array_size = fb->fixed_array_size();
  lm.fixed_array_lo = fb->fixed_array_lo();
  SVPP_ASSIGN_OR_RETURN(lm.init_val, ctx.GetLogic4(fb->init_logic4_id()));
  SVPP_ASSIGN_OR_RETURN(lm.init_str, ctx.GetStr(fb->init_str_id()));
  if (fb->embedded_handle_offsets() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(fb->embedded_handle_offsets()->size()));
    lm.embedded_handle_offsets.assign(fb->embedded_handle_offsets()->begin(),
                                      fb->embedded_handle_offsets()->end());
  }
  if (fb->embedded_handle_kinds() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::HvlKind>(fb->embedded_handle_kinds()->size()));
    lm.embedded_handle_kinds.reserve(fb->embedded_handle_kinds()->size());
    for (uint8_t raw : *fb->embedded_handle_kinds()) {
      SVPP_ASSIGN_OR_RETURN(
          auto hk, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(raw, "invalid LocalSlotMeta ehk")));
      lm.embedded_handle_kinds.push_back(hk);
    }
  }
  if (fb->unpacked_dims() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ClassFieldDim>(fb->unpacked_dims()->size()));
    lm.unpacked_dims.reserve(fb->unpacked_dims()->size());
    for (const auto* dfb : *fb->unpacked_dims()) {
      SVPP_ASSIGN_OR_RETURN(auto dim, UnpackClassFieldDim(*dfb));
      lm.unpacked_dims.push_back(dim);
    }
  }
  return lm;
}

Status HydrateCoreSections(PackReaderCtx& ctx, SimDesign& d) {
  const auto* root = ctx.root;
  const auto* hdr = root->header();
  d.timescale.unit_exp = hdr->timescale_unit_exp();
  d.timescale.precision_exp = hdr->timescale_precision_exp();

  if (const auto* fs = root->files(); fs != nullptr && fs->files() != nullptr) {
    const auto* fv = fs->files();
    if (fv->size() > kMaxCacheElements) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid files count in IR pack"));
    }
    d.files.reserve(fv->size());
    for (const auto* f : *fv) {
      SVPP_ASSIGN_OR_RETURN(auto path, ctx.GetStr(f->path_str()));
      d.files.push_back(SourceFileInfo{
          .id = f->id(), .path = std::move(path), .ip_protected = f->ip_protected() != 0u});
    }
  }

  if (const auto* scs = root->scopes(); scs != nullptr && scs->rows() != nullptr) {
    const auto* rows = scs->rows();
    if (rows->size() > kMaxCacheElements) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid scopes count in IR pack"));
    }
    d.scopes.reserve(rows->size());
    for (const auto* row : *rows) {
      SimScope sc;
      sc.id = ScopeId(row->id());
      sc.parent = ScopeId(row->parent());
      SVPP_ASSIGN_OR_RETURN(sc.name, ctx.GetStr(row->name_str()));
      SVPP_ASSIGN_OR_RETURN(sc.full_path, ctx.GetStr(row->full_path_str()));
      SVPP_ASSIGN_OR_RETURN(sc.module_name, ctx.GetStr(row->module_name_str()));
      sc.timescale.unit_exp = row->unit_exp();
      sc.timescale.precision_exp = row->prec_exp();
      const uint32_t fl = row->flags();
      sc.has_timescale = (fl & (1u << 0u)) != 0u;
      sc.is_program = (fl & (1u << 1u)) != 0u;
      sc.is_checker = (fl & (1u << 2u)) != 0u;
      sc.ip_protected = (fl & (1u << 3u)) != 0u;
      sc.ip_rights.allow_waveform = (fl & (1u << 4u)) != 0u;
      sc.ip_rights.allow_vpi = (fl & (1u << 5u)) != 0u;
      sc.ip_rights.allow_debug = (fl & (1u << 6u)) != 0u;
      SVPP_ASSIGN_OR_RETURN(sc.ip_rights.error_handling,
                            (CheckedEnum<IpErrorHandling, IpErrorHandling::kPlain>(
                                row->ip_error_handling(), "invalid IpErrorHandling")));

      SVPP_RETURN_IF_ERROR(CheckSlice(row->children_off(), row->children_len(), scs->children(),
                                      "invalid scope children slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ScopeId>(row->children_len()));
      sc.children.reserve(row->children_len());
      for (uint32_t i = 0; i < row->children_len(); ++i) {
        sc.children.emplace_back(scs->children()->Get(row->children_off() + i));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->signals_off(), row->signals_len(), scs->signals(),
                                      "invalid scope signals slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(row->signals_len()));
      sc.signals.reserve(row->signals_len());
      for (uint32_t i = 0; i < row->signals_len(); ++i) {
        sc.signals.emplace_back(scs->signals()->Get(row->signals_off() + i));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->aliases_off(), row->aliases_len(), scs->signal_aliases(),
                                      "invalid scope signal_aliases slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(row->aliases_len()));
      sc.signal_aliases.reserve(row->aliases_len());
      for (uint32_t i = 0; i < row->aliases_len(); ++i) {
        sc.signal_aliases.push_back(scs->signal_aliases()->Get(row->aliases_off() + i));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->arrays_off(), row->arrays_len(), scs->arrays(),
                                      "invalid scope arrays slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ArrayId>(row->arrays_len()));
      sc.arrays.reserve(row->arrays_len());
      for (uint32_t i = 0; i < row->arrays_len(); ++i) {
        sc.arrays.emplace_back(scs->arrays()->Get(row->arrays_off() + i));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->tmpl_sig_off(), row->tmpl_sig_len(),
                                      scs->template_sig_table(), "invalid template_sig slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(row->tmpl_sig_len()));
      sc.template_sig_table.reserve(row->tmpl_sig_len());
      for (uint32_t i = 0; i < row->tmpl_sig_len(); ++i) {
        sc.template_sig_table.emplace_back(scs->template_sig_table()->Get(row->tmpl_sig_off() + i));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->tmpl_arr_off(), row->tmpl_arr_len(),
                                      scs->template_arr_table(), "invalid template_arr slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ArrayId>(row->tmpl_arr_len()));
      sc.template_arr_table.reserve(row->tmpl_arr_len());
      for (uint32_t i = 0; i < row->tmpl_arr_len(); ++i) {
        sc.template_arr_table.emplace_back(scs->template_arr_table()->Get(row->tmpl_arr_off() + i));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->viewport_off(), row->viewport_len(),
                                      scs->viewport_signals(), "invalid viewport slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(row->viewport_len()));
      sc.ip_rights.viewport_signals.reserve(row->viewport_len());
      for (uint32_t i = 0; i < row->viewport_len(); ++i) {
        SVPP_ASSIGN_OR_RETURN(auto vp,
                              ctx.GetStr(scs->viewport_signals()->Get(row->viewport_off() + i)));
        sc.ip_rights.viewport_signals.push_back(std::move(vp));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->localparams_off(), row->localparams_len(),
                                      scs->localparams(), "invalid localparams slice"));
      SVPP_RETURN_IF_ERROR((ctx.ChargeVec<std::pair<std::string, Logic4>>(row->localparams_len())));
      sc.localparams.reserve(row->localparams_len());
      for (uint32_t i = 0; i < row->localparams_len(); ++i) {
        const auto* lp = scs->localparams()->Get(row->localparams_off() + i);
        SVPP_ASSIGN_OR_RETURN(auto lpn, ctx.GetStr(lp->name_str()));
        SVPP_ASSIGN_OR_RETURN(auto lpv, ctx.GetLogic4(lp->logic4_id()));
        sc.localparams.emplace_back(std::move(lpn), std::move(lpv));
      }

      SVPP_RETURN_IF_ERROR(CheckSlice(row->subprograms_off(), row->subprograms_len(),
                                      scs->subprograms(), "invalid scope subprograms slice"));
      SVPP_RETURN_IF_ERROR(
          (ctx.ChargeVec<std::pair<std::string, uint32_t>>(row->subprograms_len())));
      sc.subprograms.reserve(row->subprograms_len());
      for (uint32_t i = 0; i < row->subprograms_len(); ++i) {
        const auto* sp = scs->subprograms()->Get(row->subprograms_off() + i);
        SVPP_ASSIGN_OR_RETURN(auto spn, ctx.GetStr(sp->name_str()));
        sc.subprograms.emplace(std::move(spn), sp->value());
      }

      d.scopes.push_back(std::move(sc));
    }
  }

  std::vector<std::shared_ptr<const std::vector<StructFieldInfo>>> struct_layouts;
  if (const auto* sls = root->struct_layouts();
      sls != nullptr && sls->layout_offsets() != nullptr) {
    const auto* offs = sls->layout_offsets();
    const auto* flds = sls->fields();
    const size_t nfields = flds != nullptr ? flds->size() : 0u;
    if (offs->size() == 0u || offs->Get(0u) != 0u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid struct_layouts offsets"));
    }
    const uint32_t nlayouts = offs->size() - 1u;
    if (nlayouts > kMaxCacheElements) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "too many struct layouts"));
    }
    struct_layouts.reserve(nlayouts);
    for (uint32_t i = 0; i < nlayouts; ++i) {
      const uint32_t lo = offs->Get(i);
      const uint32_t hi = offs->Get(i + 1u);
      if (lo > hi || hi > nfields) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "corrupt struct_layouts slice"));
      }
      std::vector<StructFieldInfo> fields;
      fields.reserve(hi - lo);
      for (uint32_t j = lo; j < hi; ++j) {
        const auto* f = flds->Get(j);
        StructFieldInfo sf;
        SVPP_ASSIGN_OR_RETURN(sf.name, ctx.GetStr(f->name_str()));
        sf.lsb_offset = f->lsb_offset();
        sf.width = f->width();
        const uint32_t fl = f->flags();
        sf.is_signed = (fl & 1u) != 0u;
        sf.four_state = (fl & 2u) != 0u;
        sf.is_real = (fl & 4u) != 0u;
        fields.push_back(std::move(sf));
      }
      struct_layouts.push_back(
          std::make_shared<const std::vector<StructFieldInfo>>(std::move(fields)));
    }
  }

  if (const auto* sigs = root->signals(); sigs != nullptr) {
    if (sigs->cores() != nullptr) {
      const auto* cores = sigs->cores();
      if (cores->size() > kMaxCacheElements) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid signals count"));
      }
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimSignal>(cores->size()));
      d.signals.reserve(cores->size());
      for (const auto* c : *cores) {
        SimSignal s;
        s.id = SignalId(c->id());
        s.scope = ScopeId(c->scope());
        SVPP_ASSIGN_OR_RETURN(s.name, ctx.GetStr(c->name_str()));
        SVPP_ASSIGN_OR_RETURN(s.full_path, ctx.GetStr(c->full_path_str()));
        s.width = c->width();
        s.msb = c->msb();
        s.lsb = c->lsb();
        const uint32_t fl = c->flags();
        s.is_signed = (fl & (1u << 0u)) != 0u;
        s.four_state = (fl & (1u << 1u)) != 0u;
        s.is_port = (fl & (1u << 2u)) != 0u;
        s.is_input_port = (fl & (1u << 3u)) != 0u;
        s.is_inout = (fl & (1u << 4u)) != 0u;
        s.is_ref = (fl & (1u << 5u)) != 0u;
        s.has_explicit_init = (fl & (1u << 6u)) != 0u;
        s.is_real = (fl & (1u << 7u)) != 0u;
        s.is_shortreal = (fl & (1u << 8u)) != 0u;
        s.is_user_nettype = (fl & (1u << 9u)) != 0u;
        s.is_const = (fl & (1u << 10u)) != 0u;
        s.ip_protected = (fl & (1u << 11u)) != 0u;
        SVPP_ASSIGN_OR_RETURN(
            s.net_kind, (CheckedEnum<NetKind, NetKind::kTrireg>(c->net_kind(), "invalid NetKind")));
        SVPP_ASSIGN_OR_RETURN(
            s.hvl_kind, (CheckedEnum<HvlKind, kMaxHvlKind>(c->hvl_kind(), "invalid HvlKind")));
        SVPP_ASSIGN_OR_RETURN(s.init_val, ctx.GetLogic4(c->init_logic4_id()));
        s.backing_net = NetId(c->backing_net());
        s.loc = UnpackLoc(c->loc());
        if (c->struct_layout_id() != kNoId) {
          if (c->struct_layout_id() >= struct_layouts.size()) {
            return std::unexpected(
                Error::Make(ErrorCode::kIo, "struct_layout_id out of bounds in IR pack"));
          }
          s.SetStructFields(struct_layouts[c->struct_layout_id()]);
        }
        if (c->hvl_ext_id() != kNoId) {
          if (sigs->hvl_exts() == nullptr || c->hvl_ext_id() >= sigs->hvl_exts()->size()) {
            return std::unexpected(
                Error::Make(ErrorCode::kIo, "signal hvl_ext_id out of bounds in IR pack"));
          }
          const auto* ext = sigs->hvl_exts()->Get(c->hvl_ext_id());
          s.class_id = ClassId(ext->class_id());
          if (ext->has_covergroup_id()) {
            s.covergroup_id = ext->covergroup_id();
          }
          if (ext->has_enum_id()) {
            s.enum_id = ext->enum_id();
          }
          s.hvl_key_is_string = ext->hvl_key_is_string();
          s.hvl_key_width = ext->hvl_key_width();
          s.hvl_key_signed = ext->hvl_key_signed();
          s.hvl_key_class_id = ClassId(ext->hvl_key_class_id());
          if (ext->has_hvl_key_enum_id()) {
            s.hvl_key_enum_id = ext->hvl_key_enum_id();
          }
          s.hvl_elem_is_string = ext->hvl_elem_is_string();
          s.hvl_elem_is_real = ext->hvl_elem_is_real();
          SVPP_ASSIGN_OR_RETURN(
              s.hvl_elem_kind,
              (CheckedEnum<HvlKind, kMaxHvlKind>(ext->hvl_elem_kind(), "invalid hvl_elem_kind")));
          s.hvl_elem_width = ext->hvl_elem_width();
          s.hvl_elem_signed = ext->hvl_elem_signed();
          s.hvl_elem_four_state = ext->hvl_elem_four_state();
          s.queue_capacity = ext->queue_capacity();
          s.elem_queue_capacity = ext->elem_queue_capacity();
          s.fixed_array_size = ext->fixed_array_size();
          s.fixed_array_lo = ext->fixed_array_lo();
          s.fixed_array_descending = ext->fixed_array_descending();
          if (ext->embedded_handle_offsets() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(ext->embedded_handle_offsets()->size()));
            s.embedded_handle_offsets.assign(ext->embedded_handle_offsets()->begin(),
                                             ext->embedded_handle_offsets()->end());
          }
          if (ext->embedded_handle_kinds() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<HvlKind>(ext->embedded_handle_kinds()->size()));
            s.embedded_handle_kinds.reserve(ext->embedded_handle_kinds()->size());
            for (uint8_t raw : *ext->embedded_handle_kinds()) {
              SVPP_ASSIGN_OR_RETURN(auto hk, (CheckedEnum<HvlKind, kMaxHvlKind>(
                                                 raw, "invalid embedded_handle_kind")));
              s.embedded_handle_kinds.push_back(hk);
            }
          }
        }
        d.signals.push_back(std::move(s));
      }
    }

    if (sigs->packed_dims() != nullptr) {
      SVPP_RETURN_IF_ERROR(
          ctx.ChargeBytes(static_cast<uint64_t>(sigs->packed_dims()->size()) * 64u));
      d.signal_packed_dims.reserve(sigs->packed_dims()->size());
      for (const auto* entry : *sigs->packed_dims()) {
        const uint32_t sid = entry->signal_id();
        const auto* dm = entry->dims();
        if (sid >= d.signals.size() || dm == nullptr || dm->size() < 2u || dm->size() > 64u) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "invalid signal_packed_dims entry in IR pack"));
        }
        using DimPair = std::pair<int32_t, int32_t>;
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<DimPair>(dm->size()));
        std::vector<DimPair> dims;
        dims.reserve(dm->size());
        for (const auto* p : *dm) {
          dims.emplace_back(p->first(), p->second());
        }
        if (!d.signal_packed_dims.emplace(sid, std::move(dims)).second) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "duplicate signal_packed_dims entry in IR pack"));
        }
      }
    }

    if (sigs->unpacked_dims() != nullptr) {
      SVPP_RETURN_IF_ERROR(
          ctx.ChargeBytes(static_cast<uint64_t>(sigs->unpacked_dims()->size()) * 64u));
      d.signal_unpacked_dims.reserve(sigs->unpacked_dims()->size());
      for (const auto* entry : *sigs->unpacked_dims()) {
        const uint32_t sid = entry->signal_id();
        const auto* dm = entry->dims();
        if (sid >= d.signals.size() || dm == nullptr || dm->size() > 64u) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "invalid signal_unpacked_dims entry in IR pack"));
        }
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ClassFieldDim>(dm->size()));
        std::vector<ClassFieldDim> dims;
        dims.reserve(dm->size());
        for (const auto* dfb : *dm) {
          SVPP_ASSIGN_OR_RETURN(auto dim, UnpackClassFieldDim(*dfb));
          dims.push_back(dim);
        }
        if (!d.signal_unpacked_dims.emplace(sid, std::move(dims)).second) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "duplicate signal_unpacked_dims entry in IR pack"));
        }
      }
    }
  }

  if (const auto* als = root->signal_aliases(); als != nullptr && als->aliases() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimSignalAlias>(als->aliases()->size()));
    d.signal_aliases.reserve(als->aliases()->size());
    for (const auto* a : *als->aliases()) {
      SimSignalAlias al;
      al.scope = ScopeId(a->scope());
      SVPP_ASSIGN_OR_RETURN(al.name, ctx.GetStr(a->name_str()));
      SVPP_ASSIGN_OR_RETURN(al.full_path, ctx.GetStr(a->full_path_str()));
      al.target = SignalId(a->target());
      SVPP_ASSIGN_OR_RETURN(al.net_kind,
                            (CheckedEnum<NetKind, NetKind::kTrireg>(a->net_kind(), "invalid NK")));
      const uint8_t fl = a->flags();
      al.is_port = (fl & 1u) != 0u;
      al.is_input_port = (fl & 2u) != 0u;
      al.is_inout = (fl & 4u) != 0u;
      al.ip_protected = (fl & 8u) != 0u;
      d.signal_aliases.push_back(std::move(al));
    }
  }

  if (const auto* arrs = root->arrays(); arrs != nullptr && arrs->rows() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimArray>(arrs->rows()->size()));
    d.arrays.reserve(arrs->rows()->size());
    for (const auto* row : *arrs->rows()) {
      SimArray a;
      a.id = ArrayId(row->id());
      a.scope = ScopeId(row->scope());
      SVPP_ASSIGN_OR_RETURN(a.name, ctx.GetStr(row->name_str()));
      SVPP_ASSIGN_OR_RETURN(a.full_path, ctx.GetStr(row->full_path_str()));
      a.elem_width = row->elem_width();
      const uint32_t fl = row->flags();
      a.elem_signed = (fl & 1u) != 0u;
      a.elem_four_state = (fl & 2u) != 0u;
      a.elem_is_real = (fl & 4u) != 0u;
      a.ip_protected = (fl & 8u) != 0u;
      SVPP_ASSIGN_OR_RETURN(a.net_kind, (CheckedEnum<NetKind, NetKind::kTrireg>(
                                            row->net_kind(), "invalid array NK")));
      SVPP_ASSIGN_OR_RETURN(
          a.hvl_elem_kind,
          (CheckedEnum<HvlKind, kMaxHvlKind>(row->hvl_elem_kind(), "invalid array hvl_elem_kind")));
      if (row->dims_len() > 64u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid array dims count in IR pack"));
      }
      SVPP_RETURN_IF_ERROR(
          CheckSlice(row->dims_off(), row->dims_len(), arrs->dims(), "invalid array dims slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ArrayDimInfo>(row->dims_len()));
      a.dims.reserve(row->dims_len());
      for (uint32_t i = 0; i < row->dims_len(); ++i) {
        const auto* dm = arrs->dims()->Get(row->dims_off() + i);
        a.dims.push_back(
            ArrayDimInfo{.left = dm->left(), .right = dm->right(), .count = dm->count()});
      }
      a.total_elems = row->total_elems();
      SVPP_ASSIGN_OR_RETURN(a.elem_init, ctx.GetLogic4(row->elem_init_logic4_id()));
      a.loc = UnpackLoc(row->loc());
      SVPP_RETURN_IF_ERROR(CheckSlice(row->eh_off(), row->eh_len(), arrs->embedded_handle_offsets(),
                                      "invalid array embedded_handle_offsets slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(row->eh_len()));
      a.embedded_handle_offsets.reserve(row->eh_len());
      for (uint32_t i = 0; i < row->eh_len(); ++i) {
        a.embedded_handle_offsets.push_back(
            arrs->embedded_handle_offsets()->Get(row->eh_off() + i));
      }
      d.arrays.push_back(std::move(a));
    }
  }

  if (const auto* ns = root->nets(); ns != nullptr && ns->rows() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimNet>(ns->rows()->size()));
    d.nets.reserve(ns->rows()->size());
    for (const auto* row : *ns->rows()) {
      SimNet net;
      net.id = NetId(row->id());
      net.signal = SignalId(row->signal());
      SVPP_ASSIGN_OR_RETURN(
          net.kind, (CheckedEnum<NetKind, NetKind::kTrireg>(row->kind(), "invalid SimNet kind")));
      net.width = row->width();
      const uint8_t fl = row->flags();
      net.is_real = (fl & 1u) != 0u;
      if ((fl & 2u) != 0u) {
        net.resolution_fn = row->resolution_fn();
      }
      SVPP_RETURN_IF_ERROR(CheckSlice(row->drivers_off(), row->drivers_len(), ns->drivers(),
                                      "invalid net drivers slice"));
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<NetDriverSlot>(row->drivers_len()));
      net.drivers.reserve(row->drivers_len());
      for (uint32_t i = 0; i < row->drivers_len(); ++i) {
        const auto* drv = ns->drivers()->Get(row->drivers_off() + i);
        net.drivers.push_back(NetDriverSlot{.id = DriverId(drv->id()),
                                            .bit_lsb = drv->bit_lsb(),
                                            .width = drv->width(),
                                            .loc = UnpackLoc(drv->loc())});
      }
      d.nets.push_back(std::move(net));
    }
  }

  if (const auto* pts = root->process_templates(); pts != nullptr && pts->templates() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ProcessTemplate>(pts->templates()->size()));
    d.process_templates.reserve(pts->templates()->size());
    for (const auto* tfb : *pts->templates()) {
      ProcessTemplate tmpl;
      tmpl.id = TemplateId(tfb->id());
      SVPP_ASSIGN_OR_RETURN(tmpl.kind, (CheckedEnum<SimProcessKind, SimProcessKind::kGatePrimitive>(
                                           tfb->kind(), "bad tmpl kind")));
      if (tfb->locals() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::LocalSlotMeta>(tfb->locals()->size()));
        tmpl.locals.reserve(tfb->locals()->size());
        for (const auto* lm : *tfb->locals()) {
          SVPP_ASSIGN_OR_RETURN(auto l, UnpackLocalSlotMeta(ctx, lm));
          tmpl.locals.push_back(std::move(l));
        }
      }
      SVPP_ASSIGN_OR_RETURN(tmpl.body, HydrateStmt(ctx, tfb->body_stmt()));
      SVPP_ASSIGN_OR_RETURN(tmpl.cont_rhs, HydrateExpr(ctx, tfb->cont_rhs_expr()));
      if (tfb->sig_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<TemplateSigSlotMeta>(tfb->sig_slots()->size()));
        tmpl.sig_slots.reserve(tfb->sig_slots()->size());
        for (const auto* sm : *tfb->sig_slots()) {
          tmpl.sig_slots.push_back(TemplateSigSlotMeta{
              .slot = sm->slot(),
              .width = sm->width(),
              .is_signed = (sm->flags() & 1u) != 0u,
              .four_state = (sm->flags() & 2u) != 0u,
          });
        }
      }
      if (tfb->arr_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<TemplateArrSlotMeta>(tfb->arr_slots()->size()));
        tmpl.arr_slots.reserve(tfb->arr_slots()->size());
        for (const auto* am : *tfb->arr_slots()) {
          tmpl.arr_slots.push_back(TemplateArrSlotMeta{
              .slot = am->slot(),
              .elem_width = am->elem_width(),
              .elem_signed = (am->flags() & 1u) != 0u,
              .elem_four_state = (am->flags() & 2u) != 0u,
              .dim_count = am->dim_count(),
          });
        }
      }
      if (tfb->read_sig_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(tfb->read_sig_slots()->size()));
        tmpl.read_sig_slots.assign(tfb->read_sig_slots()->begin(), tfb->read_sig_slots()->end());
      }
      if (tfb->read_arr_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(tfb->read_arr_slots()->size()));
        tmpl.read_arr_slots.assign(tfb->read_arr_slots()->begin(), tfb->read_arr_slots()->end());
      }
      if (tfb->write_sig_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(tfb->write_sig_slots()->size()));
        tmpl.write_sig_slots.assign(tfb->write_sig_slots()->begin(), tfb->write_sig_slots()->end());
      }
      if (tfb->write_arr_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(tfb->write_arr_slots()->size()));
        tmpl.write_arr_slots.assign(tfb->write_arr_slots()->begin(), tfb->write_arr_slots()->end());
      }
      tmpl.cont_net_target_slot = tfb->cont_net_target_slot();
      tmpl.cont_net_slice_lsb = tfb->cont_net_slice_lsb();
      tmpl.cont_net_width = tfb->cont_net_width();
      tmpl.loc = UnpackLoc(tfb->loc());
      d.process_templates.push_back(std::move(tmpl));
    }
  }

  if (const auto* ps = root->processes(); ps != nullptr && ps->processes() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimProcess>(ps->processes()->size()));
    d.processes.reserve(ps->processes()->size());
    for (const auto* pfb : *ps->processes()) {
      SimProcess p;
      p.id = ProcessId(pfb->id());
      p.scope = ScopeId(pfb->scope());
      p.template_id = TemplateId(pfb->template_id());
      SVPP_ASSIGN_OR_RETURN(p.kind, (CheckedEnum<SimProcessKind, SimProcessKind::kGatePrimitive>(
                                        pfb->kind(), "bad proc kind")));
      p.is_reactive = (pfb->flags() & 1u) != 0u;
      p.is_var_init = (pfb->flags() & 2u) != 0u;
      if (pfb->sensitivity() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::Sensitivity>(pfb->sensitivity()->size()));
        p.sensitivity.reserve(pfb->sensitivity()->size());
        for (const auto* s : *pfb->sensitivity()) {
          SVPP_ASSIGN_OR_RETURN(auto sens, HydrateSensitivity(ctx, *s));
          p.sensitivity.push_back(std::move(sens));
        }
      }
      if (pfb->locals() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::LocalSlotMeta>(pfb->locals()->size()));
        p.locals.reserve(pfb->locals()->size());
        for (const auto* lm : *pfb->locals()) {
          SVPP_ASSIGN_OR_RETURN(auto l, UnpackLocalSlotMeta(ctx, lm));
          p.locals.push_back(std::move(l));
        }
      }
      SVPP_ASSIGN_OR_RETURN(p.body, HydrateStmt(ctx, pfb->body_stmt()));
      SVPP_ASSIGN_OR_RETURN(p.cont_rhs, HydrateExpr(ctx, pfb->cont_rhs_expr()));
      if (pfb->has_cont_net_target() && pfb->cont_net_target() != nullptr) {
        const auto* nt = pfb->cont_net_target();
        p.cont_net_target = NetDriverTarget{.net = NetId(nt->net()),
                                            .driver = DriverId(nt->driver()),
                                            .slice_lsb = nt->slice_lsb(),
                                            .width = nt->width()};
      }
      if (pfb->gate_spec() != nullptr) {
        SVPP_ASSIGN_OR_RETURN(p.gate_spec, HydrateGateEvalSpec(ctx, pfb->gate_spec()));
      }
      if (pfb->read_signals() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(pfb->read_signals()->size()));
        p.read_signals.reserve(pfb->read_signals()->size());
        for (uint32_t raw : *pfb->read_signals()) {
          p.read_signals.emplace_back(raw);
        }
      }
      if (pfb->read_arrays() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ArrayId>(pfb->read_arrays()->size()));
        p.read_arrays.reserve(pfb->read_arrays()->size());
        for (uint32_t raw : *pfb->read_arrays()) {
          p.read_arrays.emplace_back(raw);
        }
      }
      if (pfb->write_signals() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(pfb->write_signals()->size()));
        p.write_signals.reserve(pfb->write_signals()->size());
        for (uint32_t raw : *pfb->write_signals()) {
          p.write_signals.emplace_back(raw);
        }
      }
      p.loc = UnpackLoc(pfb->loc());
      d.processes.push_back(std::move(p));
    }
  }

  return OkStatus();
}

}  // namespace svpp::ir::ir_cache_detail
