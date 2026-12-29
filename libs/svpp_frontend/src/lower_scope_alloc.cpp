/**
 * @file lower_scope_alloc.cpp
 * @brief Embedded HVL handle offset extraction and scope signal/array allocation.
 */
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

constexpr uint64_t kMaxEmbeddedStructBits = 1'048'576u;

void CollectEmbeddedHandleOffsetsFields(const std::vector<lang::ResolvedStructField>& fields,
                                        uint32_t base_off, std::vector<uint32_t>& out,
                                        uint32_t depth) {
  if (depth > 32u) {
    return;
  }
  constexpr uint64_t kMaxSafeOff = std::numeric_limits<uint32_t>::max() - 64u;
  for (const lang::ResolvedStructField& sf : fields) {
    if (sf.is_void || sf.is_real) {
      continue;
    }
    const uint64_t fbase64 = static_cast<uint64_t>(base_off) + static_cast<uint64_t>(sf.lsb_offset);
    if (fbase64 > kMaxSafeOff) {
      continue;
    }
    const auto is_handle_leaf_w = [&](uint32_t w) noexcept -> bool {
      if (sf.is_string) {
        return true;
      }
      // Match 64-bit unsigned 2-state non-vector leaf fields (`class`, `event`, `semaphore`,
      // `mailbox`, `process`, `covergroup`), including inside `struct packed` where `svlang`
      // leaves `is_packed == true`, while excluding `real`, `void`, `longint`, `time`,
      // `logic [63:0]`, and `bit [63:0]` (`!packed_dims.empty()`).
      return !sf.is_signed && !sf.four_state && sf.packed_dims.empty() && w == 64u;
    };
    if (!sf.unpacked_dims.empty()) {
      bool all_fixed = true;
      uint64_t total_elems = 1u;
      for (const lang::ResolvedUnpackedDim& d : sf.unpacked_dims) {
        if ((d.kind != lang::RangeDim::Kind::kRange && d.kind != lang::RangeDim::Kind::kSize) ||
            d.count == 0u) {
          all_fixed = false;
          break;
        }
        if (total_elems > kMaxEmbeddedStructBits / d.count) {
          all_fixed = false;
          break;
        }
        total_elems *= d.count;
      }
      if (all_fixed) {
        uint32_t elem_w = sf.packed_elem_width;
        if (elem_w == 0u) {
          if (total_elems > 0u && sf.width >= total_elems && (sf.width % total_elems) == 0u) {
            elem_w = sf.width / static_cast<uint32_t>(total_elems);
          } else {
            elem_w = sf.width;
          }
        }
        if (elem_w > 0u) {
          const bool is_handle_leaf = is_handle_leaf_w(elem_w);
          for (uint64_t k = 0u; k < total_elems; ++k) {
            const uint64_t eoff64 = fbase64 + k * static_cast<uint64_t>(elem_w);
            if (eoff64 > kMaxSafeOff) {
              break;
            }
            const auto eoff = static_cast<uint32_t>(eoff64);
            if (!sf.sub_fields.empty()) {
              CollectEmbeddedHandleOffsetsFields(sf.sub_fields, eoff, out, depth + 1u);
            } else if (is_handle_leaf) {
              out.push_back(eoff);
            }
          }
        }
        continue;
      }
      const ir::HvlKind ck = StructFieldContainerHvlKind(sf);
      if (ck == ir::HvlKind::kQueue || ck == ir::HvlKind::kDynArray ||
          ck == ir::HvlKind::kAssocArray || (sf.width == 64u && !sf.is_signed)) {
        out.push_back(static_cast<uint32_t>(fbase64));
      }
      continue;
    }

    const auto fbase = static_cast<uint32_t>(fbase64);
    if (!sf.sub_fields.empty()) {
      CollectEmbeddedHandleOffsetsFields(sf.sub_fields, fbase, out, depth + 1u);
    } else if (is_handle_leaf_w(sf.width)) {
      out.push_back(fbase);
    }
  }
}

}  // namespace

void CollectEmbeddedHandleOffsets(const lang::ResolvedType& rt, uint32_t base_off,
                                  std::vector<uint32_t>& out) {
  if (rt.struct_fields.empty()) {
    return;
  }
  const size_t start_sz = out.size();
  CollectEmbeddedHandleOffsetsFields(rt.struct_fields, base_off, out, 0u);
  if (out.size() - start_sz > 1u) {
    const auto begin_it = out.begin() + static_cast<std::ptrdiff_t>(start_sz);
    std::sort(begin_it, out.end());
    out.erase(std::unique(begin_it, out.end()), out.end());
  }
}

void Lowerer::AllocateSignalOrArray(size_t ctx_idx, const lang::ElaboratedSignal& esig,
                                    bool is_port, bool esig_is_borrowed) {
  ScopeContext& ctx = scopes_[ctx_idx];
  std::string full_path = JoinHierPath(design_.scopes[ctx.scope_id.Index()].full_path, esig.name);
  const lang::ResolvedType* sig_type_ptr = InternScopeType(esig.type, esig_is_borrowed);
  const lang::ResolvedType& sig_type = *sig_type_ptr;
  ir::HvlKind hvl_kind = ClassifyHvlKind(sig_type, esig.unpacked_dims, ctx_idx);
  ir::HvlKind inner_hvl_kind = ir::HvlKind::kNone;
  if (esig.unpacked_dims.size() >= 2u) {
    const lang::RangeDim::Kind dk = esig.unpacked_dims[1].kind;
    if (dk == lang::RangeDim::Kind::kQueue) {
      inner_hvl_kind = ir::HvlKind::kQueue;
    } else if (dk == lang::RangeDim::Kind::kDynamic) {
      inner_hvl_kind = ir::HvlKind::kDynArray;
    } else if (dk == lang::RangeDim::Kind::kAssociative) {
      inner_hvl_kind = ir::HvlKind::kAssocArray;
    }
  }
  if (inner_hvl_kind == ir::HvlKind::kNone && ctx.elab != nullptr && ctx.elab->decl != nullptr) {
    if (const lang::VarDecl* decl = LookupModuleVarDecl(ctx.elab->decl, esig.name);
        decl != nullptr) {
      inner_hvl_kind = LookupInnerElemHvlKind(decl->type, decl->unpacked_dims, ctx_idx);
    }
  }
  uint32_t fixed_arr_sz = 0u;
  int64_t fixed_arr_lo = 0;
  bool fixed_arr_desc = false;
  const bool outer_is_fixed_unpacked =
      !esig.unpacked_dims.empty() && (esig.unpacked_dims[0].kind == lang::RangeDim::Kind::kRange ||
                                      esig.unpacked_dims[0].kind == lang::RangeDim::Kind::kSize);
  if (outer_is_fixed_unpacked &&
      (inner_hvl_kind != ir::HvlKind::kNone || hvl_kind == ir::HvlKind::kString ||
       hvl_kind == ir::HvlKind::kClassObject)) {
    const lang::ResolvedUnpackedDim& d0 = esig.unpacked_dims[0];
    hvl_kind = ir::HvlKind::kDynArray;
    fixed_arr_sz = std::max<uint32_t>(1u, d0.count);
    fixed_arr_lo = std::min(d0.left, d0.right);
    fixed_arr_desc = (d0.left > d0.right);
  }

  // Fixed dimensions retain the element kind, unlike queues and associative arrays.
  // Allocate a slot per process handle so bounds, indexing and null initialization are preserved.
  const bool process_elem = hvl_kind == ir::HvlKind::kProcess;
  if (!esig.unpacked_dims.empty() && (hvl_kind == ir::HvlKind::kNone || process_elem)) {
    const ArrayId aid(static_cast<uint32_t>(design_.arrays.size()));
    std::vector<ir::ArrayDimInfo> dims;
    uint32_t total = 1;
    for (const lang::ResolvedUnpackedDim& d : esig.unpacked_dims) {
      dims.push_back(ir::ArrayDimInfo{.left = d.left, .right = d.right, .count = d.count});
      total *= std::max<uint32_t>(1, d.count);
    }
    const NetKind arr_nk =
        process_elem ? NetKind::kVar
                     : ((sig_type.is_user_nettype && sig_type.net_kind == lang::NetKind::kNone)
                            ? NetKind::kWire
                            : ConvertNetKind(sig_type.net_kind));
    std::vector<uint32_t> arr_emb_offs;
    CollectEmbeddedHandleOffsets(sig_type, 0u, arr_emb_offs);
    design_.arrays.push_back(ir::SimArray{
        .id = aid,
        .scope = ctx.scope_id,
        .name = esig.name,
        .full_path = std::move(full_path),
        .elem_width = process_elem ? 64u : sig_type.width,
        .elem_signed = !process_elem && sig_type.is_signed,
        .elem_four_state = !process_elem && sig_type.four_state,
        .net_kind = arr_nk,
        .elem_is_real = !process_elem && sig_type.kind == lang::BaseTypeKind::kReal,
        .hvl_elem_kind = hvl_kind,
        .dims = std::move(dims),
        .total_elems = total,
        .elem_init = process_elem ? Logic4::Zero(64, false)
                                  : ComputeStructDefaultInit(nullptr, sig_type, ctx_idx, esig.name),
        .loc = esig.loc,
        .embedded_handle_offsets = std::move(arr_emb_offs),
    });
    design_.scopes[ctx.scope_id.Index()].arrays.push_back(aid);
    design_.InsertArrayPath(aid);
    ctx.arrays.emplace(esig.name, aid);
    ctx.array_elem_types.emplace(esig.name, sig_type_ptr);
    return;
  }

  const SignalId sid(static_cast<uint32_t>(design_.signals.size()));
  const NetKind nk = (sig_type.is_user_nettype && sig_type.net_kind == lang::NetKind::kNone)
                         ? NetKind::kWire
                         : ConvertNetKind(sig_type.net_kind);
  ClassId cid = ClassId::Invalid();
  std::optional<uint32_t> cgid;
  if (hvl_kind == ir::HvlKind::kClassObject ||
      ((hvl_kind == ir::HvlKind::kQueue || hvl_kind == ir::HvlKind::kDynArray ||
        hvl_kind == ir::HvlKind::kAssocArray) &&
       sig_type.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto cit = LookupClassByName(sig_type.type_name, ctx_idx); cit.has_value()) {
      cid = *cit;
    }
  } else if (hvl_kind == ir::HvlKind::kCovergroup) {
    cgid = LookupCovergroupByName(sig_type.type_name, ctx_idx);
  }
  AssocKeyInfo aki_val;
  if (!esig.unpacked_dims.empty() &&
      esig.unpacked_dims[0].kind == lang::RangeDim::Kind::kAssociative) {
    lang::RangeDim assoc_ud;
    assoc_ud.kind = lang::RangeDim::Kind::kAssociative;
    assoc_ud.assoc_key_type = esig.unpacked_dims[0].assoc_key_type;
    if (const auto aki = TryResolveAssocKeyDim(assoc_ud, ctx_idx); aki.has_value()) {
      aki_val = *aki;
    }
  }
  const std::optional<uint32_t> enum_id = RegisterEnumType(sig_type);
  std::vector<uint32_t> emb_offs;
  std::vector<ir::HvlKind> emb_kinds;
  if (!sig_type.struct_fields.empty()) {
    CollectEmbeddedStructHandles(sig_type.struct_fields, 0u, emb_offs, emb_kinds);
  }
  design_.signals.push_back(ir::SimSignal{
      .id = sid,
      .scope = ctx.scope_id,
      .name = esig.name,
      .full_path = std::move(full_path),
      .width = (hvl_kind != ir::HvlKind::kNone) ? 64u : sig_type.width,
      .msb = sig_type.msb,
      .lsb = sig_type.lsb,
      .is_signed = sig_type.is_signed,
      .four_state = (hvl_kind != ir::HvlKind::kNone) ? false : sig_type.four_state,
      .net_kind = nk,
      .hvl_kind = hvl_kind,
      .class_id = cid,
      .covergroup_id = cgid,
      .enum_id = enum_id,
      .hvl_key_is_string = aki_val.is_string,
      .hvl_key_width = aki_val.key_width,
      .hvl_key_signed = aki_val.key_signed,
      .hvl_key_class_id = aki_val.key_class_id,
      .hvl_key_enum_id = aki_val.key_enum_id,
      .hvl_elem_is_string = (sig_type.kind == lang::BaseTypeKind::kString),
      .hvl_elem_is_real =
          (sig_type.kind == lang::BaseTypeKind::kReal && hvl_kind != ir::HvlKind::kNone),
      .hvl_elem_kind = esig.unpacked_dims.size() == 1u &&
                               ClassifyHvlKind(sig_type, {}, ctx_idx) == ir::HvlKind::kProcess
                           ? ir::HvlKind::kProcess
                           : inner_hvl_kind,
      .hvl_elem_width = cid.IsValid() ? 64u : sig_type.width,
      .hvl_elem_signed = sig_type.is_signed,
      .hvl_elem_four_state = sig_type.four_state,
      .fixed_array_size = fixed_arr_sz,
      .fixed_array_lo = fixed_arr_lo,
      .fixed_array_descending = fixed_arr_desc,
      .is_port = is_port,
      .is_input_port = (is_port && esig.port_dir == lang::PortDir::kInput),
      .is_inout = (esig.port_dir == lang::PortDir::kInout),
      .init_val = (hvl_kind != ir::HvlKind::kNone)
                      ? Logic4::Zero(64, false)
                      : ComputeStructDefaultInit(nullptr, sig_type, ctx_idx, esig.name),
      .backing_net = NetId::Invalid(),
      .struct_fields = InternStructFields(sig_type.struct_fields),
      .embedded_handle_offsets = std::move(emb_offs),
      .embedded_handle_kinds = std::move(emb_kinds),
      .loc = esig.loc,
      .is_real = (sig_type.kind == lang::BaseTypeKind::kReal && hvl_kind == ir::HvlKind::kNone),
      .is_shortreal = sig_type.is_shortreal,
      .is_user_nettype = sig_type.is_user_nettype,
  });
  if (nk != NetKind::kVar) {
    (void)EnsureBackingNet(sid);
  }
  design_.scopes[ctx.scope_id.Index()].signals.push_back(sid);
  design_.InsertSignalPath(sid);
  ctx.signals.emplace(esig.name, sid);
  ctx.signal_types.emplace(esig.name, sig_type_ptr);
}

}  // namespace svpp::frontend::detail
