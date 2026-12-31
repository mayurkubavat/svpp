// =============================================================================
// svpp_sim/src/ir_cache_crv_class_codec.cpp — Signal, Local, Enum, Class & Clocking
// =============================================================================

/// @file ir_cache_crv_class_codec.cpp
/// @brief Deterministic binary encoder/decoder for `SimSignal`, `LocalSlotMeta`,
///        `SimEnumDef`, `SimClassDef`, and `SimClockingBlock`.

#include <memory>
#include <unordered_map>
#include <utility>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

namespace {

uint64_t HashStructFields(std::span<const ir::StructFieldInfo> fields) noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) noexcept { h = (h ^ v) * 1099511628211ULL; };
  mix(fields.size());
  for (const ir::StructFieldInfo& f : fields) {
    mix(std::hash<std::string_view>{}(f.name));
    mix((static_cast<uint64_t>(f.lsb_offset) << 32u) | f.width);
    mix((uint64_t{f.is_signed} << 2u) | (uint64_t{f.four_state} << 1u) | uint64_t{f.is_real});
  }
  return h;
}

void WriteClassAccess(BinWriter& w, const ir::ClassMemberAccess& acc) {
  w.Bool(acc.is_local);
  w.Bool(acc.is_protected);
  w.Bool(acc.is_const);
  w.Bool(acc.has_const_init);
  w.Bool(acc.is_virtual);
  w.U32(acc.owner_class.raw);
}

ir::ClassMemberAccess ReadClassAccess(BinReader& r) noexcept {
  ir::ClassMemberAccess acc;
  acc.is_local = r.Bool();
  acc.is_protected = r.Bool();
  acc.is_const = r.Bool();
  acc.has_const_init = r.Bool();
  acc.is_virtual = r.Bool();
  acc.owner_class = ClassId(r.U32());
  return acc;
}

}  // namespace

std::vector<ir::OptionalU32> WriteStructFieldLayouts(BinWriter& w,
                                                     std::span<const ir::SimSignal> signals) {
  std::vector<ir::OptionalU32> sig_layout_idx(signals.size());
  std::vector<std::span<const ir::StructFieldInfo>> unique_layouts;
  std::unordered_map<const ir::StructFieldInfo*, uint32_t> ptr_to_idx;
  std::unordered_map<uint64_t, std::vector<uint32_t>> hash_buckets;

  for (size_t i = 0; i < signals.size(); ++i) {
    const auto fields = signals[i].StructFields();
    if (fields.empty()) {
      continue;
    }
    if (const auto pit = ptr_to_idx.find(fields.data()); pit != ptr_to_idx.end()) {
      sig_layout_idx[i] = ir::OptionalU32(pit->second);
      continue;
    }
    const uint64_t h = HashStructFields(fields);
    std::optional<uint32_t> found;
    if (const auto bit = hash_buckets.find(h); bit != hash_buckets.end()) {
      for (const uint32_t cand : bit->second) {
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
    sig_layout_idx[i] = ir::OptionalU32(idx);
  }

  w.U32(static_cast<uint32_t>(unique_layouts.size()));
  for (const auto fields : unique_layouts) {
    w.U32(static_cast<uint32_t>(fields.size()));
    for (const auto& sf : fields) {
      w.Str(sf.name);
      w.U32(sf.lsb_offset);
      w.U32(sf.width);
      w.Bool(sf.is_signed);
      w.Bool(sf.four_state);
      w.Bool(sf.is_real);
    }
  }
  return sig_layout_idx;
}

Result<std::vector<SharedStructFields>> ReadStructFieldLayouts(BinReader& r) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t nlayouts,
                        ReadCount(r, kMaxCacheElements, "invalid struct field layouts count"));
  std::vector<SharedStructFields> layouts;
  layouts.reserve(nlayouts);
  for (uint32_t i = 0; i < nlayouts && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t nsf,
                          ReadCount(r, kMaxCacheElements, "invalid struct field count"));
    std::vector<ir::StructFieldInfo> fields;
    fields.reserve(nsf);
    for (uint32_t j = 0; j < nsf && r.ok; ++j) {
      ir::StructFieldInfo sf;
      sf.name = r.Str();
      sf.lsb_offset = r.U32();
      sf.width = r.U32();
      sf.is_signed = r.Bool();
      sf.four_state = r.Bool();
      sf.is_real = r.Bool();
      fields.push_back(std::move(sf));
    }
    layouts.push_back(std::make_shared<const std::vector<ir::StructFieldInfo>>(std::move(fields)));
  }
  if (!r.ok) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "truncated struct field layouts in IR cache"));
  }
  return layouts;
}

void WriteSignal(BinWriter& w, const ir::SimSignal& s, ir::OptionalU32 struct_layout_idx) {
  w.U32(s.id.raw);
  w.U32(s.scope.raw);
  w.Str(s.name);
  w.Str(s.full_path);
  w.U32(s.width);
  w.I32(s.msb);
  w.I32(s.lsb);
  w.Bool(s.is_signed);
  w.Bool(s.four_state);
  w.U8(static_cast<uint8_t>(s.net_kind));
  w.U8(static_cast<uint8_t>(s.hvl_kind));
  w.U32(s.class_id.raw);
  WriteOptU32(w, s.covergroup_id);
  WriteOptU32(w, s.enum_id);
  w.Bool(s.hvl_key_is_string);
  w.U32(s.hvl_key_width);
  w.Bool(s.hvl_key_signed);
  w.U32(s.hvl_key_class_id.raw);
  WriteOptU32(w, s.hvl_key_enum_id);
  w.Bool(s.hvl_elem_is_string);
  w.Bool(s.hvl_elem_is_real);
  w.U8(static_cast<uint8_t>(s.hvl_elem_kind));
  w.U32(s.hvl_elem_width);
  w.Bool(s.hvl_elem_signed);
  w.Bool(s.hvl_elem_four_state);
  w.U32(s.queue_capacity);
  w.U32(s.elem_queue_capacity);
  w.U32(s.fixed_array_size);
  w.I64(s.fixed_array_lo);
  w.Bool(s.fixed_array_descending);
  w.Bool(s.is_port);
  w.Bool(s.is_input_port);
  w.Bool(s.is_inout);
  w.Bool(s.has_explicit_init);
  w.Logic(s.init_val);
  w.U32(s.backing_net.raw);
  w.Loc(s.loc);
  w.Bool(s.is_real);
  w.Bool(s.is_shortreal);
  w.Bool(s.is_user_nettype);
  w.Bool(s.is_const);
  w.Bool(s.ip_protected);
  w.U32(static_cast<uint32_t>(s.embedded_handle_offsets.size()));
  for (uint32_t off : s.embedded_handle_offsets) {
    w.U32(off);
  }
  w.U32(static_cast<uint32_t>(s.embedded_handle_kinds.size()));
  for (ir::HvlKind hk : s.embedded_handle_kinds) {
    w.U8(static_cast<uint8_t>(hk));
  }
  WriteOptionalU32(w, struct_layout_idx);
}

Result<ir::SimSignal> ReadSignal(BinReader& r, std::span<const SharedStructFields> struct_layouts) {
  ir::SimSignal s;
  s.id = SignalId(r.U32());
  s.scope = ScopeId(r.U32());
  s.name = r.Str();
  s.full_path = r.Str();
  s.width = r.U32();
  s.msb = r.I32();
  s.lsb = r.I32();
  s.is_signed = r.Bool();
  s.four_state = r.Bool();
  s.net_kind = ReadEnum<NetKind, NetKind::kTrireg>(r);
  s.hvl_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
  s.class_id = ClassId(r.U32());
  s.covergroup_id = ReadOptU32(r);
  s.enum_id = ReadOptU32(r);
  s.hvl_key_is_string = r.Bool();
  s.hvl_key_width = r.U32();
  s.hvl_key_signed = r.Bool();
  s.hvl_key_class_id = ClassId(r.U32());
  s.hvl_key_enum_id = ReadOptU32(r);
  s.hvl_elem_is_string = r.Bool();
  s.hvl_elem_is_real = r.Bool();
  s.hvl_elem_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
  s.hvl_elem_width = r.U32();
  s.hvl_elem_signed = r.Bool();
  s.hvl_elem_four_state = r.Bool();
  s.queue_capacity = r.U32();
  s.elem_queue_capacity = r.U32();
  s.fixed_array_size = r.U32();
  s.fixed_array_lo = r.I64();
  s.fixed_array_descending = r.Bool();
  s.is_port = r.Bool();
  s.is_input_port = r.Bool();
  s.is_inout = r.Bool();
  s.has_explicit_init = r.Bool();
  s.init_val = r.Logic();
  s.backing_net = NetId(r.U32());
  s.loc = r.Loc();
  s.is_real = r.Bool();
  s.is_shortreal = r.Bool();
  s.is_user_nettype = r.Bool();
  s.is_const = r.Bool();
  s.ip_protected = r.Bool();
  SVPP_ASSIGN_OR_RETURN(const uint32_t n_eo,
                        ReadCount(r, 65536u, "invalid signal embedded_handle_offsets count"));
  s.embedded_handle_offsets.reserve(n_eo);
  for (uint32_t i = 0; i < n_eo && r.ok; ++i) {
    s.embedded_handle_offsets.push_back(r.U32());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t n_ek,
                        ReadCount(r, 65536u, "invalid signal embedded_handle_kinds count"));
  s.embedded_handle_kinds.reserve(n_ek);
  for (uint32_t i = 0; i < n_ek && r.ok; ++i) {
    s.embedded_handle_kinds.push_back(ReadEnum<ir::HvlKind, kMaxHvlKind>(r));
  }
  const ir::OptionalU32 layout_idx = ReadOptionalU32(r);
  if (layout_idx.has_value()) {
    if (*layout_idx >= struct_layouts.size()) {
      r.ok = false;
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "struct field layout index out of bounds in IR cache"));
    }
    s.SetStructFields(struct_layouts[*layout_idx]);
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimSignal in IR cache"));
  }
  return s;
}

void WriteLocalMeta(BinWriter& w, const ir::LocalSlotMeta& lm) {
  w.Str(lm.name);
  w.U32(lm.width);
  w.Bool(lm.is_signed);
  w.Bool(lm.four_state);
  w.Bool(lm.is_real);
  w.U8(static_cast<uint8_t>(lm.hvl_kind));
  w.U32(lm.class_id.raw);
  WriteOptU32(w, lm.covergroup_id);
  WriteOptU32(w, lm.enum_id);
  w.U32(lm.hvl_elem_width);
  w.Bool(lm.hvl_elem_signed);
  w.Bool(lm.hvl_elem_four_state);
  w.Bool(lm.hvl_key_is_string);
  w.U32(lm.hvl_key_width);
  w.Bool(lm.hvl_key_signed);
  w.U32(lm.hvl_key_class_id.raw);
  WriteOptU32(w, lm.hvl_key_enum_id);
  w.Bool(lm.hvl_elem_is_string);
  w.Bool(lm.hvl_elem_is_real);
  w.U8(static_cast<uint8_t>(lm.hvl_elem_kind));
  w.U32(lm.queue_capacity);
  w.U32(lm.elem_queue_capacity);
  w.U32(lm.fixed_array_size);
  w.I64(lm.fixed_array_lo);
  w.Bool(lm.fixed_array_descending);
  w.Logic(lm.init_val);
  w.Str(lm.init_str);
  w.U32(static_cast<uint32_t>(lm.embedded_handle_offsets.size()));
  for (uint32_t off : lm.embedded_handle_offsets) {
    w.U32(off);
  }
  w.U32(static_cast<uint32_t>(lm.embedded_handle_kinds.size()));
  for (ir::HvlKind hk : lm.embedded_handle_kinds) {
    w.U8(static_cast<uint8_t>(hk));
  }
}

Result<ir::LocalSlotMeta> ReadLocalMeta(BinReader& r) {
  ir::LocalSlotMeta lm;
  lm.name = r.Str();
  lm.width = r.U32();
  lm.is_signed = r.Bool();
  lm.four_state = r.Bool();
  lm.is_real = r.Bool();
  lm.hvl_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
  lm.class_id = ClassId(r.U32());
  lm.covergroup_id = ReadOptU32(r);
  lm.enum_id = ReadOptU32(r);
  lm.hvl_elem_width = r.U32();
  lm.hvl_elem_signed = r.Bool();
  lm.hvl_elem_four_state = r.Bool();
  lm.hvl_key_is_string = r.Bool();
  lm.hvl_key_width = r.U32();
  lm.hvl_key_signed = r.Bool();
  lm.hvl_key_class_id = ClassId(r.U32());
  lm.hvl_key_enum_id = ReadOptU32(r);
  lm.hvl_elem_is_string = r.Bool();
  lm.hvl_elem_is_real = r.Bool();
  lm.hvl_elem_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
  lm.queue_capacity = r.U32();
  lm.elem_queue_capacity = r.U32();
  lm.fixed_array_size = r.U32();
  lm.fixed_array_lo = r.I64();
  lm.fixed_array_descending = r.Bool();
  lm.init_val = r.Logic();
  lm.init_str = r.Str();
  SVPP_ASSIGN_OR_RETURN(const uint32_t neho,
                        ReadCount(r, kMaxCacheElements, "invalid LocalSlotMeta handle offsets"));
  lm.embedded_handle_offsets.reserve(neho);
  for (uint32_t i = 0; i < neho && r.ok; ++i) {
    lm.embedded_handle_offsets.push_back(r.U32());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nehk,
                        ReadCount(r, kMaxCacheElements, "invalid LocalSlotMeta handle kinds"));
  lm.embedded_handle_kinds.reserve(nehk);
  for (uint32_t i = 0; i < nehk && r.ok; ++i) {
    lm.embedded_handle_kinds.push_back(ReadEnum<ir::HvlKind, kMaxHvlKind>(r));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated LocalSlotMeta in IR cache"));
  }
  return lm;
}

void WriteEnumDef(BinWriter& w, const ir::SimEnumDef& e) {
  w.U32(e.id);
  w.Str(e.name);
  w.U32(e.width);
  w.Bool(e.is_signed);
  w.U32(static_cast<uint32_t>(e.members.size()));
  for (const auto& [mname, mval] : e.members) {
    w.Str(mname);
    w.Logic(mval);
  }
}

Result<ir::SimEnumDef> ReadEnumDef(BinReader& r) {
  ir::SimEnumDef e;
  e.id = r.U32();
  e.name = r.Str();
  e.width = r.U32();
  e.is_signed = r.Bool();
  SVPP_ASSIGN_OR_RETURN(const uint32_t nm,
                        ReadCount(r, kMaxCacheElements, "invalid SimEnumDef members count"));
  e.members.reserve(nm);
  for (uint32_t i = 0; i < nm && r.ok; ++i) {
    std::string mn = r.Str();
    e.members.emplace_back(std::move(mn), r.Logic());
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimEnumDef in IR cache"));
  }
  return e;
}

void WriteClassDef(BinWriter& w, const ir::SimClassDef& c) {
  w.U32(c.id.raw);
  w.Str(c.name);
  w.Bool(c.is_virtual);
  w.Bool(c.is_interface_class);
  w.U32(c.base_class.raw);
  w.U32(static_cast<uint32_t>(c.implemented_interfaces.size()));
  for (ClassId iid : c.implemented_interfaces) {
    w.U32(iid.raw);
  }
  w.U32(static_cast<uint32_t>(c.fields.size()));
  for (const auto& f : c.fields) {
    w.Str(f.name);
    w.U32(f.field_index);
    w.U32(f.width);
    w.Bool(f.is_signed);
    w.Bool(f.four_state);
    w.Bool(f.is_real);
    w.U8(static_cast<uint8_t>(f.hvl_kind));
    w.U32(f.class_id.raw);
    WriteOptU32(w, f.enum_id);
    WriteOptU32(w, f.covergroup_id);
    w.U8(static_cast<uint8_t>(f.rand_qual));
    w.Bool(f.is_array);
    w.Bool(f.is_dynamic_array);
    w.U32(f.queue_capacity);
    w.U32(f.elem_queue_capacity);
    w.U32(f.fixed_array_size);
    w.I64(f.fixed_array_lo);
    w.Bool(f.fixed_array_descending);
    w.U32(f.elem_width);
    w.Bool(f.elem_signed);
    w.Bool(f.hvl_key_is_string);
    w.U32(f.hvl_key_width);
    w.Bool(f.hvl_key_signed);
    w.U32(f.hvl_key_class_id.raw);
    WriteOptU32(w, f.hvl_key_enum_id);
    w.Bool(f.hvl_elem_is_string);
    w.U8(static_cast<uint8_t>(f.hvl_elem_kind));
    w.Bool(f.is_local);
    w.Bool(f.is_protected);
    w.Bool(f.is_const);
    w.Bool(f.has_const_init);
    w.U32(f.owner_class.raw);
    w.Logic(f.init_val);
    w.Str(f.init_str);
    w.Bool(f.init_new);
    w.U32(static_cast<uint32_t>(f.embedded_handle_offsets.size()));
    for (uint32_t off : f.embedded_handle_offsets) {
      w.U32(off);
    }
    w.U32(static_cast<uint32_t>(f.embedded_handle_kinds.size()));
    for (ir::HvlKind hk : f.embedded_handle_kinds) {
      w.U8(static_cast<uint8_t>(hk));
    }
    w.U32(static_cast<uint32_t>(f.unpacked_dims.size()));
    for (const auto& d : f.unpacked_dims) {
      w.U8(static_cast<uint8_t>(d.kind));
      w.U32(d.fixed_size);
      w.I64(d.fixed_lo);
      w.Bool(d.fixed_descending);
      w.U32(d.queue_capacity);
      w.Bool(d.key_is_string);
      w.U32(d.key_width);
      w.Bool(d.key_signed);
      w.U32(d.key_class_id.raw);
      WriteOptU32(w, d.key_enum_id);
    }
    w.U32(f.packed_dim_count);
    w.I32(f.elem_msb);
    w.I32(f.elem_lsb);
    w.Bool(f.hvl_elem_is_real);
    w.Bool(f.hvl_elem_is_handle);
  }
  WriteSortedMap(w, c.field_index, [&](uint32_t idx) { w.U32(idx); });
  WriteSortedMap(w, c.static_fields, [&](SignalId sid) { w.U32(sid.raw); });
  WriteSortedMap(w, c.static_field_access,
                 [&](const ir::ClassMemberAccess& a) { WriteClassAccess(w, a); });
  WriteSortedMap(w, c.static_methods, [&](uint32_t sub) { w.U32(sub); });
  WriteSortedMap(w, c.static_method_access,
                 [&](const ir::ClassMemberAccess& a) { WriteClassAccess(w, a); });
  WriteSortedMap(w, c.vtable, [&](uint32_t sub) { w.U32(sub); });
  WriteSortedMap(w, c.method_access,
                 [&](const ir::ClassMemberAccess& a) { WriteClassAccess(w, a); });
  w.U32(static_cast<uint32_t>(c.unimplemented_pure_virtuals.size()));
  for (const auto& pv : c.unimplemented_pure_virtuals) {
    w.Str(pv);
  }
  WriteOptU32(w, c.constructor_id);
}

Result<ir::SimClassDef> ReadClassDef(BinReader& r) {
  ir::SimClassDef c;
  c.id = ClassId(r.U32());
  c.name = r.Str();
  c.is_virtual = r.Bool();
  c.is_interface_class = r.Bool();
  c.base_class = ClassId(r.U32());
  SVPP_ASSIGN_OR_RETURN(const uint32_t nii,
                        ReadCount(r, kMaxCacheElements, "invalid class interfaces count"));
  c.implemented_interfaces.reserve(nii);
  for (uint32_t i = 0; i < nii && r.ok; ++i) {
    c.implemented_interfaces.emplace_back(r.U32());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nf,
                        ReadCount(r, kMaxCacheElements, "invalid class fields count"));
  c.fields.reserve(nf);
  for (uint32_t i = 0; i < nf && r.ok; ++i) {
    ir::ClassFieldMeta f;
    f.name = r.Str();
    f.field_index = r.U32();
    f.width = r.U32();
    f.is_signed = r.Bool();
    f.four_state = r.Bool();
    f.is_real = r.Bool();
    f.hvl_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
    f.class_id = ClassId(r.U32());
    f.enum_id = ReadOptU32(r);
    f.covergroup_id = ReadOptU32(r);
    f.rand_qual = ReadEnum<ir::RandQualifier, ir::RandQualifier::kRandc>(r);
    f.is_array = r.Bool();
    f.is_dynamic_array = r.Bool();
    f.queue_capacity = r.U32();
    f.elem_queue_capacity = r.U32();
    f.fixed_array_size = r.U32();
    f.fixed_array_lo = r.I64();
    f.fixed_array_descending = r.Bool();
    f.elem_width = r.U32();
    f.elem_signed = r.Bool();
    f.hvl_key_is_string = r.Bool();
    f.hvl_key_width = r.U32();
    f.hvl_key_signed = r.Bool();
    f.hvl_key_class_id = ClassId(r.U32());
    f.hvl_key_enum_id = ReadOptU32(r);
    f.hvl_elem_is_string = r.Bool();
    f.hvl_elem_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
    f.is_local = r.Bool();
    f.is_protected = r.Bool();
    f.is_const = r.Bool();
    f.has_const_init = r.Bool();
    f.owner_class = ClassId(r.U32());
    f.init_val = r.Logic();
    f.init_str = r.Str();
    f.init_new = r.Bool();
    SVPP_ASSIGN_OR_RETURN(const uint32_t neho,
                          ReadCount(r, kMaxCacheElements, "invalid ClassField handle offsets"));
    f.embedded_handle_offsets.reserve(neho);
    for (uint32_t j = 0; j < neho && r.ok; ++j) {
      f.embedded_handle_offsets.push_back(r.U32());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nehk,
                          ReadCount(r, kMaxCacheElements, "invalid ClassField handle kinds"));
    f.embedded_handle_kinds.reserve(nehk);
    for (uint32_t j = 0; j < nehk && r.ok; ++j) {
      f.embedded_handle_kinds.push_back(ReadEnum<ir::HvlKind, kMaxHvlKind>(r));
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nud,
                          ReadCount(r, kMaxCacheElements, "invalid ClassField unpacked_dims"));
    f.unpacked_dims.reserve(nud);
    for (uint32_t j = 0; j < nud && r.ok; ++j) {
      ir::ClassFieldDim d;
      d.kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      d.fixed_size = r.U32();
      d.fixed_lo = r.I64();
      d.fixed_descending = r.Bool();
      d.queue_capacity = r.U32();
      d.key_is_string = r.Bool();
      d.key_width = r.U32();
      d.key_signed = r.Bool();
      d.key_class_id = ClassId(r.U32());
      d.key_enum_id = ReadOptU32(r);
      f.unpacked_dims.push_back(d);
    }
    f.packed_dim_count = r.U32();
    f.elem_msb = r.I32();
    f.elem_lsb = r.I32();
    f.hvl_elem_is_real = r.Bool();
    f.hvl_elem_is_handle = r.Bool();
    c.fields.push_back(std::move(f));
  }
  auto read_u32_map = [&](std::unordered_map<std::string, uint32_t>& m) -> Status {
    SVPP_ASSIGN_OR_RETURN(const uint32_t n, ReadCount(r, kMaxCacheElements, "invalid class map"));
    m.reserve(n);
    for (uint32_t i = 0; i < n && r.ok; ++i) {
      std::string k = r.Str();
      m.emplace(std::move(k), r.U32());
    }
    return OkStatus();
  };
  auto read_acl_map = [&](std::unordered_map<std::string, ir::ClassMemberAccess>& m) -> Status {
    SVPP_ASSIGN_OR_RETURN(const uint32_t n, ReadCount(r, kMaxCacheElements, "invalid class ACL"));
    m.reserve(n);
    for (uint32_t i = 0; i < n && r.ok; ++i) {
      std::string k = r.Str();
      m.emplace(std::move(k), ReadClassAccess(r));
    }
    return OkStatus();
  };
  SVPP_RETURN_IF_ERROR(read_u32_map(c.field_index));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsf,
                        ReadCount(r, kMaxCacheElements, "invalid class static_fields"));
  c.static_fields.reserve(nsf);
  for (uint32_t i = 0; i < nsf && r.ok; ++i) {
    std::string k = r.Str();
    c.static_fields.emplace(std::move(k), SignalId(r.U32()));
  }
  SVPP_RETURN_IF_ERROR(read_acl_map(c.static_field_access));
  SVPP_RETURN_IF_ERROR(read_u32_map(c.static_methods));
  SVPP_RETURN_IF_ERROR(read_acl_map(c.static_method_access));
  SVPP_RETURN_IF_ERROR(read_u32_map(c.vtable));
  SVPP_RETURN_IF_ERROR(read_acl_map(c.method_access));
  SVPP_ASSIGN_OR_RETURN(const uint32_t npv,
                        ReadCount(r, kMaxCacheElements, "invalid class pure virtuals"));
  c.unimplemented_pure_virtuals.reserve(npv);
  for (uint32_t i = 0; i < npv && r.ok; ++i) {
    c.unimplemented_pure_virtuals.push_back(r.Str());
  }
  c.constructor_id = ReadOptU32(r);
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimClassDef in IR cache"));
  }
  return c;
}

Status WriteClockingBlock(BinWriter& w, const ir::SimClockingBlock& cb) {
  w.Str(cb.name);
  w.U32(cb.owner_scope.raw);
  w.U32(cb.clock_sig.raw);
  w.U8(static_cast<uint8_t>(cb.clock_edge));
  SVPP_RETURN_IF_ERROR(WriteExpr(w, cb.iff_expr.get()));
  w.Bool(cb.is_default);
  w.U64(cb.input_skew);
  w.Bool(cb.default_input_is_zero);
  w.U64(cb.output_skew);
  WriteSortedMap(w, cb.signals, [&](SignalId sid) { w.U32(sid.raw); });
  WriteSortedMap(w, cb.input_skews, [&](uint64_t v) { w.U64(v); });
  WriteSortedMap(w, cb.input_is_zero_skew, [&](bool v) { w.Bool(v); });
  WriteSortedMap(w, cb.output_skews, [&](uint64_t v) { w.U64(v); });
  WriteSortedMap(w, cb.output_net_drivers, [&](const std::pair<NetId, DriverId>& nd) {
    w.U32(nd.first.raw);
    w.U32(nd.second.raw);
  });
  return OkStatus();
}

Result<ir::SimClockingBlock> ReadClockingBlock(BinReader& r) {
  ir::SimClockingBlock cb;
  cb.name = r.Str();
  cb.owner_scope = ScopeId(r.U32());
  cb.clock_sig = SignalId(r.U32());
  cb.clock_edge = ReadEnum<ir::IrEdge, ir::IrEdge::kEdge>(r);
  SVPP_ASSIGN_OR_RETURN(auto iff, ReadExpr(r));
  if (iff != nullptr) {
    cb.iff_expr = std::shared_ptr<ir::IrExpr>(std::move(iff));
  }
  cb.is_default = r.Bool();
  cb.input_skew = r.U64();
  cb.default_input_is_zero = r.Bool();
  cb.output_skew = r.U64();
  SVPP_ASSIGN_OR_RETURN(const uint32_t ns,
                        ReadCount(r, kMaxCacheElements, "invalid ClockingBlock signals"));
  cb.signals.reserve(ns);
  for (uint32_t i = 0; i < ns && r.ok; ++i) {
    std::string k = r.Str();
    cb.signals.emplace(std::move(k), SignalId(r.U32()));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nis,
                        ReadCount(r, kMaxCacheElements, "invalid ClockingBlock input_skews"));
  cb.input_skews.reserve(nis);
  for (uint32_t i = 0; i < nis && r.ok; ++i) {
    std::string k = r.Str();
    cb.input_skews.emplace(std::move(k), r.U64());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t niz,
                        ReadCount(r, kMaxCacheElements, "invalid ClockingBlock zero_skews"));
  cb.input_is_zero_skew.reserve(niz);
  for (uint32_t i = 0; i < niz && r.ok; ++i) {
    std::string k = r.Str();
    cb.input_is_zero_skew.emplace(std::move(k), r.Bool());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nos,
                        ReadCount(r, kMaxCacheElements, "invalid ClockingBlock output_skews"));
  cb.output_skews.reserve(nos);
  for (uint32_t i = 0; i < nos && r.ok; ++i) {
    std::string k = r.Str();
    cb.output_skews.emplace(std::move(k), r.U64());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nond, ReadCount(r, kMaxCacheElements,
                                                       "invalid ClockingBlock output_net_drivers"));
  cb.output_net_drivers.reserve(nond);
  for (uint32_t i = 0; i < nond && r.ok; ++i) {
    std::string k = r.Str();
    const NetId nid(r.U32());
    const DriverId ndrv(r.U32());
    cb.output_net_drivers.emplace(std::move(k), std::make_pair(nid, ndrv));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimClockingBlock in IR cache"));
  }
  return cb;
}

namespace {

Status WriteDpiStructField(BinWriter& w, const ir::DpiStructFieldLayout& f) {
  WriteDepthGuard dg{w};
  if (w.depth > kMaxCacheDepth) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "DPI struct field nesting exceeds IR cache depth limit"));
  }
  w.Str(f.name);
  w.U8(static_cast<uint8_t>(f.dpi_type));
  w.U32(f.sv_lsb_offset);
  w.U32(f.width);
  w.Bool(f.is_signed);
  w.Bool(f.four_state);
  w.U32(static_cast<uint32_t>(f.unpacked_dims.size()));
  for (const ir::ArrayDimInfo& d : f.unpacked_dims) {
    w.I32(d.left);
    w.I32(d.right);
    w.U32(d.count);
  }
  w.U32(static_cast<uint32_t>(f.fields.size()));
  for (const ir::DpiStructFieldLayout& sub : f.fields) {
    SVPP_RETURN_IF_ERROR(WriteDpiStructField(w, sub));
  }
  return OkStatus();
}

Result<ir::DpiStructFieldLayout> ReadDpiStructField(BinReader& r) {
  ReadDepthGuard dg{r};
  if (r.depth > kMaxCacheDepth) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "DPI struct field nesting exceeds IR cache depth limit"));
  }
  ir::DpiStructFieldLayout f;
  f.name = r.Str();
  f.dpi_type = ReadEnum<ir::DpiTypeKind, kMaxDpiTypeKind>(r);
  f.sv_lsb_offset = r.U32();
  f.width = r.U32();
  f.is_signed = r.Bool();
  f.four_state = r.Bool();
  SVPP_ASSIGN_OR_RETURN(const uint32_t nd,
                        ReadCount(r, kMaxCacheElements, "invalid DPI struct field dims"));
  f.unpacked_dims.reserve(nd);
  for (uint32_t i = 0; i < nd && r.ok; ++i) {
    ir::ArrayDimInfo d;
    d.left = r.I32();
    d.right = r.I32();
    d.count = r.U32();
    f.unpacked_dims.push_back(d);
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nf,
                        ReadCount(r, kMaxCacheElements, "invalid DPI struct sub-fields"));
  f.fields.reserve(nf);
  for (uint32_t i = 0; i < nf && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto sub, ReadDpiStructField(r));
    f.fields.push_back(std::move(sub));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated DpiStructFieldLayout"));
  }
  return f;
}

}  // namespace

Status WriteDpiArgExtra(BinWriter& w, const ir::SubprogramArgMeta& arg) {
  w.U32(static_cast<uint32_t>(arg.dpi_fixed_dims.size()));
  for (const ir::ArrayDimInfo& d : arg.dpi_fixed_dims) {
    w.I32(d.left);
    w.I32(d.right);
    w.U32(d.count);
  }
  w.U32(static_cast<uint32_t>(arg.dpi_struct_fields.size()));
  for (const ir::DpiStructFieldLayout& f : arg.dpi_struct_fields) {
    SVPP_RETURN_IF_ERROR(WriteDpiStructField(w, f));
  }
  return OkStatus();
}

Status ReadDpiArgExtra(BinReader& r, ir::SubprogramArgMeta& arg) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t nd,
                        ReadCount(r, kMaxCacheElements, "invalid DPI arg fixed dims"));
  arg.dpi_fixed_dims.reserve(nd);
  for (uint32_t i = 0; i < nd && r.ok; ++i) {
    ir::ArrayDimInfo d;
    d.left = r.I32();
    d.right = r.I32();
    d.count = r.U32();
    arg.dpi_fixed_dims.push_back(d);
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nf,
                        ReadCount(r, kMaxCacheElements, "invalid DPI arg struct fields"));
  arg.dpi_struct_fields.reserve(nf);
  for (uint32_t i = 0; i < nf && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto f, ReadDpiStructField(r));
    arg.dpi_struct_fields.push_back(std::move(f));
  }
  return OkStatus();
}

}  // namespace svpp::sim::ir_cache_detail
