// =============================================================================
// svpp_ir/src/ir_pack_writer_hvl.cpp — Subprograms, Enums, Classes & Clockings
// =============================================================================

/// @file ir_pack_writer_hvl.cpp
/// @brief Deterministic FlatBuffers SoA writer for `SimSubprogram` (including
///        flat `DpiStructFieldLayout` arena), `SimDpiExport`, `SimEnumDef`,
///        `SimClassDef`, and `SimClockingBlock`.

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

template <typename MapT>
std::vector<ir_pack::StrU32PairFb> BuildSortedStrU32Pairs(PackWriterCtx& ctx, const MapT& m) {
  std::vector<std::pair<std::string_view, uint32_t>> entries;
  entries.reserve(m.size());
  for (const auto& [k, v] : m) {
    if constexpr (std::is_same_v<std::decay_t<decltype(v)>, uint32_t>) {
      entries.emplace_back(k, v);
    } else {
      entries.emplace_back(k, v.raw);
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<ir_pack::StrU32PairFb> out;
  out.reserve(entries.size());
  for (const auto& [k, v] : entries) {
    out.emplace_back(ctx.strings.Intern(k), v);
  }
  return out;
}

std::vector<ir_pack::ClassMemberAccessFb> BuildSortedAccessPairs(
    PackWriterCtx& ctx, const std::unordered_map<std::string, ir::ClassMemberAccess>& m) {
  std::vector<std::pair<std::string_view, const ir::ClassMemberAccess*>> entries;
  entries.reserve(m.size());
  for (const auto& [k, a] : m) {
    entries.emplace_back(k, &a);
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<ir_pack::ClassMemberAccessFb> out;
  out.reserve(entries.size());
  for (const auto& [k, a] : entries) {
    const uint32_t fl = (a->is_local ? (1u << 0u) : 0u) | (a->is_protected ? (1u << 1u) : 0u) |
                        (a->is_const ? (1u << 2u) : 0u) | (a->has_const_init ? (1u << 3u) : 0u) |
                        (a->is_virtual ? (1u << 4u) : 0u);
    out.emplace_back(ctx.strings.Intern(k), a->owner_class.raw, fl);
  }
  return out;
}

Result<uint32_t> EmitDpiStructField(PackWriterCtx& ctx, const ir::DpiStructFieldLayout& f) {
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "DPI struct field nesting exceeds IR pack depth limit"));
  }
  std::vector<ir_pack::ArrayDimFb> udims;
  udims.reserve(f.unpacked_dims.size());
  for (const auto& dm : f.unpacked_dims) {
    udims.emplace_back(dm.left, dm.right, dm.count);
  }
  std::vector<uint32_t> child_ids;
  child_ids.reserve(f.fields.size());
  for (const auto& sub : f.fields) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t cid, EmitDpiStructField(ctx, sub));
    child_ids.push_back(cid);
  }
  const uint32_t fl = (f.is_signed ? 1u : 0u) | (f.four_state ? 2u : 0u);
  const uint32_t id = static_cast<uint32_t>(ctx.dpi_struct_fields.size());
  ctx.dpi_struct_fields.push_back(ir_pack::CreateDpiStructFieldFb(
      ctx.fbb, ctx.strings.Intern(f.name), static_cast<uint8_t>(f.dpi_type), f.sv_lsb_offset,
      f.width, fl, ctx.fbb.CreateVectorOfStructs(udims), ctx.fbb.CreateVector(child_ids)));
  return id;
}

}  // namespace

Result<flatbuffers::Offset<ir_pack::SubprogramsSection>> BuildSubprogramsSection(
    PackWriterCtx& ctx, const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::SimSubprogramFb>> subs;
  subs.reserve(d.subprograms.size());
  for (const auto& sub : d.subprograms) {
    std::vector<flatbuffers::Offset<ir_pack::SubprogramArgFb>> args;
    args.reserve(sub.args.size());
    for (const auto& arg : sub.args) {
      std::vector<ir_pack::ArrayDimFb> fdims;
      fdims.reserve(arg.dpi_fixed_dims.size());
      for (const auto& dm : arg.dpi_fixed_dims) {
        fdims.emplace_back(dm.left, dm.right, dm.count);
      }
      std::vector<uint32_t> sf_ids;
      sf_ids.reserve(arg.dpi_struct_fields.size());
      for (const auto& sf : arg.dpi_struct_fields) {
        SVPP_ASSIGN_OR_RETURN(const uint32_t sid, EmitDpiStructField(ctx, sf));
        sf_ids.push_back(sid);
      }
      const uint32_t afl = (arg.is_const ? (1u << 0u) : 0u) | (arg.is_signed ? (1u << 1u) : 0u) |
                           (arg.four_state ? (1u << 2u) : 0u) | (arg.is_real ? (1u << 3u) : 0u) |
                           (arg.is_shortreal ? (1u << 4u) : 0u) |
                           (arg.is_open_array ? (1u << 5u) : 0u);
      args.push_back(ir_pack::CreateSubprogramArgFb(
          ctx.fbb, ctx.strings.Intern(arg.name), static_cast<uint8_t>(arg.dir), afl, arg.local_slot,
          arg.width, static_cast<uint8_t>(arg.dpi_type), ctx.fbb.CreateVectorOfStructs(fdims),
          ctx.fbb.CreateVector(sf_ids)));
    }
    std::vector<flatbuffers::Offset<ir_pack::LocalSlotMetaFb>> locals;
    locals.reserve(sub.locals.size());
    for (const auto& lm : sub.locals) {
      SVPP_ASSIGN_OR_RETURN(auto lfb, PackLocalSlotMeta(ctx, lm));
      locals.push_back(lfb);
    }
    std::vector<uint32_t> body_ids;
    body_ids.reserve(sub.body.size());
    for (const auto& st : sub.body) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t sid, EmitStmt(ctx, st.get()));
      body_ids.push_back(sid);
    }
    const uint32_t fl =
        (sub.has_timescale ? (1u << 0u) : 0u) | (sub.is_task ? (1u << 1u) : 0u) |
        (sub.is_automatic ? (1u << 2u) : 0u) | (sub.returns_void ? (1u << 3u) : 0u) |
        (sub.return_signed ? (1u << 4u) : 0u) | (sub.return_four_state ? (1u << 5u) : 0u) |
        (sub.return_is_real ? (1u << 6u) : 0u) | (sub.return_is_shortreal ? (1u << 7u) : 0u) |
        (sub.is_dpi_import ? (1u << 8u) : 0u) | (sub.dpi_is_context ? (1u << 9u) : 0u);
    const auto loc_fb = PackLoc(sub.loc);
    subs.push_back(ir_pack::CreateSimSubprogramFb(
        ctx.fbb, sub.id, ctx.strings.Intern(sub.full_path), sub.timescale.unit_exp,
        sub.timescale.precision_exp, fl, sub.return_slot, sub.return_width,
        ctx.strings.Intern(sub.dpi_c_name), sub.dpi_scope.raw, sub.owner_scope.raw,
        static_cast<uint8_t>(sub.return_dpi_type), ctx.fbb.CreateVector(args),
        ctx.fbb.CreateVector(locals), ctx.fbb.CreateVector(body_ids), &loc_fb));
  }

  std::vector<ir_pack::SimDpiExportFb> exps;
  exps.reserve(d.dpi_exports.size());
  for (const auto& ex : d.dpi_exports) {
    exps.emplace_back(ctx.strings.Intern(ex.c_name), ctx.strings.Intern(ex.sv_name),
                      ex.subprogram_id, ex.scope.raw);
  }
  return ir_pack::CreateSubprogramsSection(ctx.fbb, ctx.fbb.CreateVector(ctx.dpi_struct_fields),
                                           ctx.fbb.CreateVector(subs),
                                           ctx.fbb.CreateVectorOfStructs(exps));
}

Result<flatbuffers::Offset<ir_pack::EnumsClassesSection>> BuildEnumsClassesSection(
    PackWriterCtx& ctx, const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::SimEnumDefFb>> enums;
  enums.reserve(d.enums.size());
  for (const auto& e : d.enums) {
    std::vector<ir_pack::StrLogicPairFb> mems;
    mems.reserve(e.members.size());
    for (const auto& [mn, mv] : e.members) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t lid, ctx.logic4s.Intern(mv));
      mems.emplace_back(ctx.strings.Intern(mn), lid);
    }
    enums.push_back(ir_pack::CreateSimEnumDefFb(ctx.fbb, e.id, ctx.strings.Intern(e.name), e.width,
                                                e.is_signed, ctx.fbb.CreateVectorOfStructs(mems)));
  }

  std::vector<flatbuffers::Offset<ir_pack::SimClassDefFb>> classes;
  classes.reserve(d.classes.size());
  for (const auto& c : d.classes) {
    std::vector<uint32_t> ifaces;
    ifaces.reserve(c.implemented_interfaces.size());
    for (ClassId iid : c.implemented_interfaces) {
      ifaces.push_back(iid.raw);
    }
    std::vector<flatbuffers::Offset<ir_pack::ClassFieldMetaFb>> fields;
    fields.reserve(c.fields.size());
    for (const auto& f : c.fields) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t init_lid, ctx.logic4s.Intern(f.init_val));
      std::vector<uint8_t> ehk;
      ehk.reserve(f.embedded_handle_kinds.size());
      for (ir::HvlKind hk : f.embedded_handle_kinds) {
        ehk.push_back(static_cast<uint8_t>(hk));
      }
      std::vector<ir_pack::ClassFieldDimFb> udims;
      udims.reserve(f.unpacked_dims.size());
      for (const auto& dm : f.unpacked_dims) {
        udims.push_back(PackClassFieldDim(dm));
      }
      const uint32_t fl =
          (f.is_signed ? (1u << 0u) : 0u) | (f.four_state ? (1u << 1u) : 0u) |
          (f.is_real ? (1u << 2u) : 0u) | (f.is_array ? (1u << 3u) : 0u) |
          (f.is_dynamic_array ? (1u << 4u) : 0u) | (f.fixed_array_descending ? (1u << 5u) : 0u) |
          (f.elem_signed ? (1u << 6u) : 0u) | (f.hvl_key_is_string ? (1u << 7u) : 0u) |
          (f.hvl_key_signed ? (1u << 8u) : 0u) | (f.hvl_elem_is_string ? (1u << 9u) : 0u) |
          (f.is_local ? (1u << 10u) : 0u) | (f.is_protected ? (1u << 11u) : 0u) |
          (f.is_const ? (1u << 12u) : 0u) | (f.has_const_init ? (1u << 13u) : 0u) |
          (f.init_new ? (1u << 14u) : 0u) | (f.hvl_elem_is_real ? (1u << 15u) : 0u) |
          (f.hvl_elem_is_handle ? (1u << 16u) : 0u);
      fields.push_back(ir_pack::CreateClassFieldMetaFb(
          ctx.fbb, ctx.strings.Intern(f.name), f.field_index, f.width, fl,
          static_cast<uint8_t>(f.hvl_kind), f.class_id.raw, f.enum_id.has_value(),
          f.enum_id.value_or(0u), f.covergroup_id.has_value(), f.covergroup_id.value_or(0u),
          static_cast<uint8_t>(f.rand_qual), f.queue_capacity, f.elem_queue_capacity,
          f.fixed_array_size, f.fixed_array_lo, f.elem_width, f.hvl_key_width,
          f.hvl_key_class_id.raw, f.hvl_key_enum_id.has_value(), f.hvl_key_enum_id.value_or(0u),
          static_cast<uint8_t>(f.hvl_elem_kind), f.owner_class.raw, init_lid,
          ctx.strings.Intern(f.init_str), ctx.fbb.CreateVector(f.embedded_handle_offsets),
          ctx.fbb.CreateVector(ehk), ctx.fbb.CreateVectorOfStructs(udims), f.packed_dim_count,
          f.elem_msb, f.elem_lsb));
    }
    std::vector<uint32_t> pvs;
    pvs.reserve(c.unimplemented_pure_virtuals.size());
    for (const auto& pv : c.unimplemented_pure_virtuals) {
      pvs.push_back(ctx.strings.Intern(pv));
    }
    const uint32_t cfl = (c.is_virtual ? 1u : 0u) | (c.is_interface_class ? 2u : 0u);
    classes.push_back(ir_pack::CreateSimClassDefFb(
        ctx.fbb, c.id.raw, ctx.strings.Intern(c.name), cfl, c.base_class.raw,
        ctx.fbb.CreateVector(ifaces), ctx.fbb.CreateVector(fields),
        ctx.fbb.CreateVectorOfStructs(BuildSortedStrU32Pairs(ctx, c.field_index)),
        ctx.fbb.CreateVectorOfStructs(BuildSortedStrU32Pairs(ctx, c.static_fields)),
        ctx.fbb.CreateVectorOfStructs(BuildSortedAccessPairs(ctx, c.static_field_access)),
        ctx.fbb.CreateVectorOfStructs(BuildSortedStrU32Pairs(ctx, c.static_methods)),
        ctx.fbb.CreateVectorOfStructs(BuildSortedAccessPairs(ctx, c.static_method_access)),
        ctx.fbb.CreateVectorOfStructs(BuildSortedStrU32Pairs(ctx, c.vtable)),
        ctx.fbb.CreateVectorOfStructs(BuildSortedAccessPairs(ctx, c.method_access)),
        ctx.fbb.CreateVector(pvs), c.constructor_id.has_value(), c.constructor_id.value_or(0u)));
  }

  return ir_pack::CreateEnumsClassesSection(
      ctx.fbb, ctx.fbb.CreateVector(enums), ctx.fbb.CreateVector(classes),
      ctx.fbb.CreateVectorOfStructs(BuildSortedStrU32Pairs(ctx, d.class_by_name)));
}

Result<flatbuffers::Offset<ir_pack::ClockingsSection>> BuildClockingsSection(PackWriterCtx& ctx,
                                                                             const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::SimClockingBlockFb>> cbs;
  cbs.reserve(d.clockings.size());
  for (const auto& cb : d.clockings) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t iff_id, EmitExpr(ctx, cb.iff_expr.get()));
    const uint32_t fl = (cb.is_default ? 1u : 0u) | (cb.default_input_is_zero ? 2u : 0u);

    auto sort_u64 = [&](const std::unordered_map<std::string, uint64_t>& m) {
      std::vector<std::pair<std::string_view, uint64_t>> e;
      e.reserve(m.size());
      for (const auto& [k, v] : m) {
        e.emplace_back(k, v);
      }
      std::sort(e.begin(), e.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
      std::vector<ir_pack::StrU64PairFb> out;
      out.reserve(e.size());
      for (const auto& [k, v] : e) {
        out.emplace_back(ctx.strings.Intern(k), v);
      }
      return out;
    };

    std::vector<std::pair<std::string_view, bool>> iz;
    iz.reserve(cb.input_is_zero_skew.size());
    for (const auto& [k, v] : cb.input_is_zero_skew) {
      iz.emplace_back(k, v);
    }
    std::sort(iz.begin(), iz.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<ir_pack::StrBoolPairFb> iz_fb;
    iz_fb.reserve(iz.size());
    for (const auto& [k, v] : iz) {
      iz_fb.emplace_back(ctx.strings.Intern(k), v ? 1u : 0u, 0u, 0u);
    }

    std::vector<std::pair<std::string_view, std::pair<NetId, DriverId>>> ond;
    ond.reserve(cb.output_net_drivers.size());
    for (const auto& [k, v] : cb.output_net_drivers) {
      ond.emplace_back(k, v);
    }
    std::sort(ond.begin(), ond.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<ir_pack::StrNetDriverPairFb> ond_fb;
    ond_fb.reserve(ond.size());
    for (const auto& [k, v] : ond) {
      ond_fb.emplace_back(ctx.strings.Intern(k), v.first.raw, v.second.raw);
    }

    cbs.push_back(ir_pack::CreateSimClockingBlockFb(
        ctx.fbb, ctx.strings.Intern(cb.name), cb.owner_scope.raw, cb.clock_sig.raw,
        static_cast<uint8_t>(cb.clock_edge), iff_id, fl, cb.input_skew, cb.output_skew,
        ctx.fbb.CreateVectorOfStructs(BuildSortedStrU32Pairs(ctx, cb.signals)),
        ctx.fbb.CreateVectorOfStructs(BuildSortedStrU32Pairs(ctx, cb.arrays)),
        ctx.fbb.CreateVectorOfStructs(sort_u64(cb.input_skews)),
        ctx.fbb.CreateVectorOfStructs(iz_fb),
        ctx.fbb.CreateVectorOfStructs(sort_u64(cb.output_skews)),
        ctx.fbb.CreateVectorOfStructs(ond_fb)));
  }
  return ir_pack::CreateClockingsSection(ctx.fbb, ctx.fbb.CreateVector(cbs));
}

}  // namespace svpp::ir::ir_cache_detail
