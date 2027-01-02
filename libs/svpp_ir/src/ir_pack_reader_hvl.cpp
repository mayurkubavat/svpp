// =============================================================================
// svpp_ir/src/ir_pack_reader_hvl.cpp — Subprograms, Enums, Classes & Clockings
// =============================================================================

/// @file ir_pack_reader_hvl.cpp
/// @brief Cycle-checked FlatBuffers SoA hydrator for `SimSubprogram` (including
///        flat `DpiStructFieldLayout` arena), `SimDpiExport`, `SimEnumDef`,
///        `SimClassDef`, and `SimClockingBlock`.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

struct DpiVisitResetGuard {
  uint8_t& slot;
  explicit DpiVisitResetGuard(uint8_t& s) noexcept : slot(s) { slot = 1u; }
  ~DpiVisitResetGuard() { slot = 0u; }
  DpiVisitResetGuard(const DpiVisitResetGuard&) = delete;
  DpiVisitResetGuard& operator=(const DpiVisitResetGuard&) = delete;
};

Result<ir::DpiStructFieldLayout> HydrateDpiStructField(PackReaderCtx& ctx, uint32_t field_id) {
  if (ctx.subprograms == nullptr || ctx.subprograms->dpi_struct_fields() == nullptr ||
      field_id >= ctx.subprograms->dpi_struct_fields()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "DpiStructFieldLayout ID out of bounds"));
  }
  if (ctx.dpi_field_visiting[field_id] != 0u) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "cycle detected in DpiStructFieldLayout arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "DpiStructFieldLayout recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  DpiVisitResetGuard vg(ctx.dpi_field_visiting[field_id]);

  const auto* fb = ctx.subprograms->dpi_struct_fields()->Get(field_id);
  ir::DpiStructFieldLayout f;
  SVPP_ASSIGN_OR_RETURN(f.name, ctx.GetStr(fb->name_str()));
  SVPP_ASSIGN_OR_RETURN(f.dpi_type, (CheckedEnum<ir::DpiTypeKind, kMaxDpiTypeKind>(
                                        fb->dpi_type(), "invalid DpiTypeKind")));
  f.sv_lsb_offset = fb->sv_lsb_offset();
  f.width = fb->width();
  f.is_signed = (fb->flags() & 1u) != 0u;
  f.four_state = (fb->flags() & 2u) != 0u;
  if (fb->unpacked_dims() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ArrayDimInfo>(fb->unpacked_dims()->size()));
    f.unpacked_dims.reserve(fb->unpacked_dims()->size());
    for (const auto* dm : *fb->unpacked_dims()) {
      f.unpacked_dims.push_back(
          ir::ArrayDimInfo{.left = dm->left(), .right = dm->right(), .count = dm->count()});
    }
  }
  if (fb->child_field_ids() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::DpiStructFieldLayout>(fb->child_field_ids()->size()));
    f.fields.reserve(fb->child_field_ids()->size());
    for (uint32_t cid : *fb->child_field_ids()) {
      SVPP_ASSIGN_OR_RETURN(auto sub, HydrateDpiStructField(ctx, cid));
      f.fields.push_back(std::move(sub));
    }
  }
  return f;
}

ir::ClassMemberAccess UnpackAccess(const ir_pack::ClassMemberAccessFb& fb) noexcept {
  const uint32_t fl = fb.flags();
  return ir::ClassMemberAccess{
      .is_local = (fl & (1u << 0u)) != 0u,
      .is_protected = (fl & (1u << 1u)) != 0u,
      .is_const = (fl & (1u << 2u)) != 0u,
      .has_const_init = (fl & (1u << 3u)) != 0u,
      .is_virtual = (fl & (1u << 4u)) != 0u,
      .owner_class = ClassId(fb.owner_class()),
  };
}

}  // namespace

Status HydrateSubprogramsSection(PackReaderCtx& ctx, SimDesign& d) {
  const auto* sec = ctx.subprograms;
  if (sec == nullptr) {
    return OkStatus();
  }
  if (sec->subprograms() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimSubprogram>(sec->subprograms()->size()));
    d.subprograms.reserve(sec->subprograms()->size());
    for (const auto* sfb : *sec->subprograms()) {
      SimSubprogram sub;
      sub.id = sfb->id();
      SVPP_ASSIGN_OR_RETURN(sub.full_path, ctx.GetStr(sfb->full_path_str()));
      sub.timescale.unit_exp = sfb->unit_exp();
      sub.timescale.precision_exp = sfb->prec_exp();
      const uint32_t fl = sfb->flags();
      sub.has_timescale = (fl & (1u << 0u)) != 0u;
      sub.is_task = (fl & (1u << 1u)) != 0u;
      sub.is_automatic = (fl & (1u << 2u)) != 0u;
      sub.returns_void = (fl & (1u << 3u)) != 0u;
      sub.return_signed = (fl & (1u << 4u)) != 0u;
      sub.return_four_state = (fl & (1u << 5u)) != 0u;
      sub.return_is_real = (fl & (1u << 6u)) != 0u;
      sub.return_is_shortreal = (fl & (1u << 7u)) != 0u;
      sub.is_dpi_import = (fl & (1u << 8u)) != 0u;
      sub.dpi_is_context = (fl & (1u << 9u)) != 0u;
      sub.return_slot = sfb->return_slot();
      sub.return_width = sfb->return_width();
      SVPP_ASSIGN_OR_RETURN(sub.dpi_c_name, ctx.GetStr(sfb->dpi_c_name_str()));
      sub.dpi_scope = ScopeId(sfb->dpi_scope());
      sub.owner_scope = ScopeId(sfb->owner_scope());
      SVPP_ASSIGN_OR_RETURN(sub.return_dpi_type,
                            (CheckedEnum<ir::DpiTypeKind, kMaxDpiTypeKind>(
                                sfb->return_dpi_type(), "invalid return DpiTypeKind")));
      if (sfb->args() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SubprogramArgMeta>(sfb->args()->size()));
        sub.args.reserve(sfb->args()->size());
        for (const auto* afb : *sfb->args()) {
          ir::SubprogramArgMeta arg;
          SVPP_ASSIGN_OR_RETURN(arg.name, ctx.GetStr(afb->name_str()));
          SVPP_ASSIGN_OR_RETURN(
              arg.dir, (CheckedEnum<ir::ArgDir, ir::ArgDir::kRef>(afb->dir(), "invalid ArgDir")));
          const uint32_t afl = afb->flags();
          arg.is_const = (afl & (1u << 0u)) != 0u;
          arg.is_signed = (afl & (1u << 1u)) != 0u;
          arg.four_state = (afl & (1u << 2u)) != 0u;
          arg.is_real = (afl & (1u << 3u)) != 0u;
          arg.is_shortreal = (afl & (1u << 4u)) != 0u;
          arg.is_open_array = (afl & (1u << 5u)) != 0u;
          arg.local_slot = afb->local_slot();
          arg.width = afb->width();
          SVPP_ASSIGN_OR_RETURN(arg.dpi_type,
                                (CheckedEnum<ir::DpiTypeKind, kMaxDpiTypeKind>(
                                    afb->dpi_type(), "invalid SubprogramArgMeta DpiTypeKind")));
          if (afb->dpi_fixed_dims() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ArrayDimInfo>(afb->dpi_fixed_dims()->size()));
            arg.dpi_fixed_dims.reserve(afb->dpi_fixed_dims()->size());
            for (const auto* dm : *afb->dpi_fixed_dims()) {
              arg.dpi_fixed_dims.push_back(
                  ir::ArrayDimInfo{.left = dm->left(), .right = dm->right(), .count = dm->count()});
            }
          }
          if (afb->dpi_struct_field_ids() != nullptr) {
            SVPP_RETURN_IF_ERROR(
                ctx.ChargeVec<ir::DpiStructFieldLayout>(afb->dpi_struct_field_ids()->size()));
            arg.dpi_struct_fields.reserve(afb->dpi_struct_field_ids()->size());
            for (uint32_t sfid : *afb->dpi_struct_field_ids()) {
              SVPP_ASSIGN_OR_RETURN(auto sf, HydrateDpiStructField(ctx, sfid));
              arg.dpi_struct_fields.push_back(std::move(sf));
            }
          }
          sub.args.push_back(std::move(arg));
        }
      }
      if (sfb->locals() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::LocalSlotMeta>(sfb->locals()->size()));
        sub.locals.reserve(sfb->locals()->size());
        for (const auto* lm : *sfb->locals()) {
          SVPP_ASSIGN_OR_RETURN(auto l, UnpackLocalSlotMeta(ctx, lm));
          sub.locals.push_back(std::move(l));
        }
      }
      if (sfb->body_stmts() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::IrStmtPtr>(sfb->body_stmts()->size()));
        sub.body.reserve(sfb->body_stmts()->size());
        for (uint32_t sid : *sfb->body_stmts()) {
          SVPP_ASSIGN_OR_RETURN(auto st, HydrateStmt(ctx, sid));
          sub.body.push_back(std::move(st));
        }
      }
      sub.loc = UnpackLoc(sfb->loc());
      d.subprograms.push_back(std::move(sub));
    }
  }
  if (sec->dpi_exports() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimDpiExport>(sec->dpi_exports()->size()));
    d.dpi_exports.reserve(sec->dpi_exports()->size());
    for (const auto* ex : *sec->dpi_exports()) {
      SVPP_ASSIGN_OR_RETURN(auto cn, ctx.GetStr(ex->c_name_str()));
      SVPP_ASSIGN_OR_RETURN(auto sn, ctx.GetStr(ex->sv_name_str()));
      d.dpi_exports.push_back(SimDpiExport{.c_name = std::move(cn),
                                           .sv_name = std::move(sn),
                                           .subprogram_id = ex->subprogram_id(),
                                           .scope = ScopeId(ex->scope())});
    }
  }
  return OkStatus();
}

Status HydrateEnumsClassesSection(PackReaderCtx& ctx, SimDesign& d) {
  const auto* sec = ctx.root->enums_classes();
  if (sec == nullptr) {
    return OkStatus();
  }
  if (sec->enums() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimEnumDef>(sec->enums()->size()));
    d.enums.reserve(sec->enums()->size());
    for (const auto* efb : *sec->enums()) {
      SimEnumDef e;
      e.id = efb->id();
      SVPP_ASSIGN_OR_RETURN(e.name, ctx.GetStr(efb->name_str()));
      e.width = efb->width();
      e.is_signed = efb->is_signed();
      if (efb->members() != nullptr) {
        using EnumMember = std::pair<std::string, Logic4>;
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<EnumMember>(efb->members()->size()));
        e.members.reserve(efb->members()->size());
        for (const auto* m : *efb->members()) {
          SVPP_ASSIGN_OR_RETURN(auto mn, ctx.GetStr(m->name_str()));
          SVPP_ASSIGN_OR_RETURN(auto mv, ctx.GetLogic4(m->logic4_id()));
          e.members.emplace_back(std::move(mn), std::move(mv));
        }
      }
      d.enums.push_back(std::move(e));
    }
  }
  if (sec->classes() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimClassDef>(sec->classes()->size()));
    d.classes.reserve(sec->classes()->size());
    for (const auto* cfb : *sec->classes()) {
      SimClassDef c;
      c.id = ClassId(cfb->id());
      SVPP_ASSIGN_OR_RETURN(c.name, ctx.GetStr(cfb->name_str()));
      c.is_virtual = (cfb->flags() & 1u) != 0u;
      c.is_interface_class = (cfb->flags() & 2u) != 0u;
      c.base_class = ClassId(cfb->base_class());
      if (cfb->implemented_interfaces() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ClassId>(cfb->implemented_interfaces()->size()));
        c.implemented_interfaces.reserve(cfb->implemented_interfaces()->size());
        for (uint32_t raw : *cfb->implemented_interfaces()) {
          c.implemented_interfaces.emplace_back(raw);
        }
      }
      if (cfb->fields() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ClassFieldMeta>(cfb->fields()->size()));
        c.fields.reserve(cfb->fields()->size());
        for (const auto* ffb : *cfb->fields()) {
          ir::ClassFieldMeta f;
          SVPP_ASSIGN_OR_RETURN(f.name, ctx.GetStr(ffb->name_str()));
          f.field_index = ffb->field_index();
          f.width = ffb->width();
          const uint32_t fl = ffb->flags();
          f.is_signed = (fl & (1u << 0u)) != 0u;
          f.four_state = (fl & (1u << 1u)) != 0u;
          f.is_real = (fl & (1u << 2u)) != 0u;
          f.is_array = (fl & (1u << 3u)) != 0u;
          f.is_dynamic_array = (fl & (1u << 4u)) != 0u;
          f.fixed_array_descending = (fl & (1u << 5u)) != 0u;
          f.elem_signed = (fl & (1u << 6u)) != 0u;
          f.hvl_key_is_string = (fl & (1u << 7u)) != 0u;
          f.hvl_key_signed = (fl & (1u << 8u)) != 0u;
          f.hvl_elem_is_string = (fl & (1u << 9u)) != 0u;
          f.is_local = (fl & (1u << 10u)) != 0u;
          f.is_protected = (fl & (1u << 11u)) != 0u;
          f.is_const = (fl & (1u << 12u)) != 0u;
          f.has_const_init = (fl & (1u << 13u)) != 0u;
          f.init_new = (fl & (1u << 14u)) != 0u;
          f.hvl_elem_is_real = (fl & (1u << 15u)) != 0u;
          f.hvl_elem_is_handle = (fl & (1u << 16u)) != 0u;
          SVPP_ASSIGN_OR_RETURN(f.hvl_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                                ffb->hvl_kind(), "invalid ClassField hvl_kind")));
          f.class_id = ClassId(ffb->class_id());
          if (ffb->has_enum_id()) {
            f.enum_id = ffb->enum_id();
          }
          if (ffb->has_covergroup_id()) {
            f.covergroup_id = ffb->covergroup_id();
          }
          SVPP_ASSIGN_OR_RETURN(f.rand_qual,
                                (CheckedEnum<ir::RandQualifier, ir::RandQualifier::kRandc>(
                                    ffb->rand_qual(), "invalid ClassField rand_qual")));
          f.queue_capacity = ffb->queue_capacity();
          f.elem_queue_capacity = ffb->elem_queue_capacity();
          f.fixed_array_size = ffb->fixed_array_size();
          f.fixed_array_lo = ffb->fixed_array_lo();
          f.elem_width = ffb->elem_width();
          f.hvl_key_width = ffb->hvl_key_width();
          f.hvl_key_class_id = ClassId(ffb->hvl_key_class_id());
          if (ffb->has_hvl_key_enum_id()) {
            f.hvl_key_enum_id = ffb->hvl_key_enum_id();
          }
          SVPP_ASSIGN_OR_RETURN(f.hvl_elem_kind,
                                (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                    ffb->hvl_elem_kind(), "invalid ClassField hvl_elem_kind")));
          f.owner_class = ClassId(ffb->owner_class());
          SVPP_ASSIGN_OR_RETURN(f.init_val, ctx.GetLogic4(ffb->init_logic4_id()));
          SVPP_ASSIGN_OR_RETURN(f.init_str, ctx.GetStr(ffb->init_str_id()));
          if (ffb->embedded_handle_offsets() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(ffb->embedded_handle_offsets()->size()));
            f.embedded_handle_offsets.assign(ffb->embedded_handle_offsets()->begin(),
                                             ffb->embedded_handle_offsets()->end());
          }
          if (ffb->embedded_handle_kinds() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::HvlKind>(ffb->embedded_handle_kinds()->size()));
            f.embedded_handle_kinds.reserve(ffb->embedded_handle_kinds()->size());
            for (uint8_t raw : *ffb->embedded_handle_kinds()) {
              SVPP_ASSIGN_OR_RETURN(
                  auto hk, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(raw, "invalid ClassField ehk")));
              f.embedded_handle_kinds.push_back(hk);
            }
          }
          if (ffb->unpacked_dims() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::ClassFieldDim>(ffb->unpacked_dims()->size()));
            f.unpacked_dims.reserve(ffb->unpacked_dims()->size());
            for (const auto* dfb : *ffb->unpacked_dims()) {
              SVPP_ASSIGN_OR_RETURN(auto dim, UnpackClassFieldDim(*dfb));
              f.unpacked_dims.push_back(dim);
            }
          }
          f.packed_dim_count = ffb->packed_dim_count();
          f.elem_msb = ffb->elem_msb();
          f.elem_lsb = ffb->elem_lsb();
          c.fields.push_back(std::move(f));
        }
      }

      auto read_u32_map = [&](const flatbuffers::Vector<const ir_pack::StrU32PairFb*>* vec,
                              std::unordered_map<std::string, uint32_t>& out) -> Status {
        if (vec == nullptr) {
          return OkStatus();
        }
        SVPP_RETURN_IF_ERROR(ctx.ChargeBytes(static_cast<uint64_t>(vec->size()) * 64u));
        out.reserve(vec->size());
        for (const auto* p : *vec) {
          SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
          out.emplace(std::move(k), p->value());
        }
        return OkStatus();
      };
      auto read_acl_map =
          [&](const flatbuffers::Vector<const ir_pack::ClassMemberAccessFb*>* vec,
              std::unordered_map<std::string, ir::ClassMemberAccess>& out) -> Status {
        if (vec == nullptr) {
          return OkStatus();
        }
        SVPP_RETURN_IF_ERROR(ctx.ChargeBytes(static_cast<uint64_t>(vec->size()) * 64u));
        out.reserve(vec->size());
        for (const auto* p : *vec) {
          SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
          out.emplace(std::move(k), UnpackAccess(*p));
        }
        return OkStatus();
      };

      SVPP_RETURN_IF_ERROR(read_u32_map(cfb->field_index(), c.field_index));
      if (cfb->static_fields() != nullptr) {
        SVPP_RETURN_IF_ERROR(
            ctx.ChargeBytes(static_cast<uint64_t>(cfb->static_fields()->size()) * 64u));
        c.static_fields.reserve(cfb->static_fields()->size());
        for (const auto* p : *cfb->static_fields()) {
          SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
          c.static_fields.emplace(std::move(k), SignalId(p->value()));
        }
      }
      SVPP_RETURN_IF_ERROR(read_acl_map(cfb->static_field_access(), c.static_field_access));
      SVPP_RETURN_IF_ERROR(read_u32_map(cfb->static_methods(), c.static_methods));
      SVPP_RETURN_IF_ERROR(read_acl_map(cfb->static_method_access(), c.static_method_access));
      SVPP_RETURN_IF_ERROR(read_u32_map(cfb->vtable(), c.vtable));
      SVPP_RETURN_IF_ERROR(read_acl_map(cfb->method_access(), c.method_access));
      if (cfb->unimplemented_pure_virtuals() != nullptr) {
        SVPP_RETURN_IF_ERROR(
            ctx.ChargeVec<std::string>(cfb->unimplemented_pure_virtuals()->size()));
        c.unimplemented_pure_virtuals.reserve(cfb->unimplemented_pure_virtuals()->size());
        for (uint32_t sid : *cfb->unimplemented_pure_virtuals()) {
          SVPP_ASSIGN_OR_RETURN(auto pv, ctx.GetStr(sid));
          c.unimplemented_pure_virtuals.push_back(std::move(pv));
        }
      }
      if (cfb->has_constructor_id()) {
        c.constructor_id = cfb->constructor_id();
      }
      d.classes.push_back(std::move(c));
    }
  }
  if (sec->class_by_name() != nullptr) {
    SVPP_RETURN_IF_ERROR(
        ctx.ChargeBytes(static_cast<uint64_t>(sec->class_by_name()->size()) * 64u));
    d.class_by_name.reserve(sec->class_by_name()->size());
    for (const auto* p : *sec->class_by_name()) {
      SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
      d.class_by_name.emplace(std::move(k), ClassId(p->value()));
    }
  }
  return OkStatus();
}

Status HydrateClockingsSection(PackReaderCtx& ctx, SimDesign& d) {
  const auto* sec = ctx.root->clockings();
  if (sec == nullptr || sec->clockings() == nullptr) {
    return OkStatus();
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimClockingBlock>(sec->clockings()->size()));
  d.clockings.reserve(sec->clockings()->size());
  for (const auto* cfb : *sec->clockings()) {
    SimClockingBlock cb;
    SVPP_ASSIGN_OR_RETURN(cb.name, ctx.GetStr(cfb->name_str()));
    cb.owner_scope = ScopeId(cfb->owner_scope());
    cb.clock_sig = SignalId(cfb->clock_sig());
    SVPP_ASSIGN_OR_RETURN(cb.clock_edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(
                                             cfb->clock_edge(), "invalid clocking edge")));
    SVPP_ASSIGN_OR_RETURN(cb.iff_expr, ctx.ReadSharedIffExpr(cfb->iff_expr_id()));
    cb.is_default = (cfb->flags() & 1u) != 0u;
    cb.default_input_is_zero = (cfb->flags() & 2u) != 0u;
    cb.input_skew = cfb->input_skew();
    cb.output_skew = cfb->output_skew();
    if (cfb->signals() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeBytes(static_cast<uint64_t>(cfb->signals()->size()) * 64u));
      cb.signals.reserve(cfb->signals()->size());
      for (const auto* p : *cfb->signals()) {
        SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
        cb.signals.emplace(std::move(k), SignalId(p->value()));
      }
    }
    if (cfb->arrays() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeBytes(static_cast<uint64_t>(cfb->arrays()->size()) * 64u));
      cb.arrays.reserve(cfb->arrays()->size());
      for (const auto* p : *cfb->arrays()) {
        SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
        cb.arrays.emplace(std::move(k), ArrayId(p->value()));
      }
    }
    if (cfb->input_skews() != nullptr) {
      SVPP_RETURN_IF_ERROR(
          ctx.ChargeBytes(static_cast<uint64_t>(cfb->input_skews()->size()) * 64u));
      cb.input_skews.reserve(cfb->input_skews()->size());
      for (const auto* p : *cfb->input_skews()) {
        SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
        cb.input_skews.emplace(std::move(k), p->value());
      }
    }
    if (cfb->input_is_zero_skew() != nullptr) {
      SVPP_RETURN_IF_ERROR(
          ctx.ChargeBytes(static_cast<uint64_t>(cfb->input_is_zero_skew()->size()) * 64u));
      cb.input_is_zero_skew.reserve(cfb->input_is_zero_skew()->size());
      for (const auto* p : *cfb->input_is_zero_skew()) {
        SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
        cb.input_is_zero_skew.emplace(std::move(k), p->value() != 0u);
      }
    }
    if (cfb->output_skews() != nullptr) {
      SVPP_RETURN_IF_ERROR(
          ctx.ChargeBytes(static_cast<uint64_t>(cfb->output_skews()->size()) * 64u));
      cb.output_skews.reserve(cfb->output_skews()->size());
      for (const auto* p : *cfb->output_skews()) {
        SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
        cb.output_skews.emplace(std::move(k), p->value());
      }
    }
    if (cfb->output_net_drivers() != nullptr) {
      SVPP_RETURN_IF_ERROR(
          ctx.ChargeBytes(static_cast<uint64_t>(cfb->output_net_drivers()->size()) * 64u));
      cb.output_net_drivers.reserve(cfb->output_net_drivers()->size());
      for (const auto* p : *cfb->output_net_drivers()) {
        SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
        cb.output_net_drivers.emplace(std::move(k),
                                      std::make_pair(NetId(p->net_id()), DriverId(p->driver_id())));
      }
    }
    d.clockings.push_back(std::move(cb));
  }
  return OkStatus();
}

}  // namespace svpp::ir::ir_cache_detail
