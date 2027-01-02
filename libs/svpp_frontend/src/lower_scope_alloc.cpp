/**
 * @file lower_scope_alloc.cpp
 * @brief Embedded HVL handle offset extraction and scope signal/array allocation.
 */
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

constexpr uint64_t kMaxEmbeddedStructBits = 1'048'576u;

/// Returns true for AST base kinds that NEVER store an `HvlHeap` scalar handle:
/// - integral vectors/scalars (`bit`, `logic`, `int`, `longint`, `byte`, `shortint`, `integer`,
///   `time`, `enum`) — including 64-bit unsigned 2-state fields like `bit [63:0]` / `longint unsigned`
/// - floating-point (`real`, `realtime`, `shortreal`) and `void`
/// - `virtual interface` (`ScopeId`, not `HvlHeap` handle) and `chandle` (raw C `void*`)
/// - packed/unpacked struct/union aggregates (recursed via `sf.sub_fields`, never scalar handles)
[[nodiscard]] constexpr bool IsNonHandleBaseTypeKind(lang::BaseTypeKind kind) noexcept {
  switch (kind) {
    case lang::BaseTypeKind::kLogic:
    case lang::BaseTypeKind::kBit:
    case lang::BaseTypeKind::kInt:
    case lang::BaseTypeKind::kInteger:
    case lang::BaseTypeKind::kShortint:
    case lang::BaseTypeKind::kLongint:
    case lang::BaseTypeKind::kByte:
    case lang::BaseTypeKind::kTime:
    case lang::BaseTypeKind::kReal:
    case lang::BaseTypeKind::kEnum:
    case lang::BaseTypeKind::kVoid:
    case lang::BaseTypeKind::kChandle:
    case lang::BaseTypeKind::kVirtualInterface:
    case lang::BaseTypeKind::kStructPacked:
    case lang::BaseTypeKind::kUnionPacked:
    case lang::BaseTypeKind::kUnionTagged:
      return true;
    case lang::BaseTypeKind::kString:
    case lang::BaseTypeKind::kEvent:
    case lang::BaseTypeKind::kNamed:
      return false;
  }
  return false;
}

void AlignEmbeddedHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                              const std::vector<uint32_t>& offsets,
                              std::vector<ir::HvlKind>& kinds) {
  kinds.clear();
  if (offsets.empty() || fields.empty()) {
    return;
  }
  std::vector<uint32_t> raw_offs;
  std::vector<ir::HvlKind> raw_kinds;
  CollectEmbeddedStructHandles(fields, 0u, raw_offs, raw_kinds);
  kinds.assign(offsets.size(), ir::HvlKind::kNone);
  for (size_t i = 0u; i < offsets.size(); ++i) {
    for (size_t j = 0u; j < raw_offs.size() && j < raw_kinds.size(); ++j) {
      if (raw_offs[j] == offsets[i]) {
        kinds[i] = raw_kinds[j];
        break;
      }
    }
  }
}

}  // namespace

void Lowerer::CollectStructHandleOffsets(const lang::DataType* ast_dt, const lang::ResolvedType& rt,
                                         std::optional<size_t> sidx, std::string_view var_name,
                                         std::vector<uint32_t>& out) const {
  if (rt.struct_fields.empty()) {
    return;
  }
  const size_t start_sz = out.size();
  std::string root_pkg = current_pkg_ctx_;
  std::optional<size_t> root_sidx = sidx;
  ClassId root_cls = current_class_;
  const lang::DataType* root_sdt = ast_dt;
  if (root_sdt == nullptr && !var_name.empty() && sidx.has_value() && *sidx < scopes_.size() &&
      scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
    for (const lang::ModuleItem& it : scopes_[*sidx].elab->decl->items) {
      if (const auto* vd = std::get_if<lang::VarDecl>(&it.node);
          vd != nullptr && vd->name == var_name) {
        root_sdt = &vd->type;
        break;
      }
    }
    if (root_sdt == nullptr) {
      for (const lang::PortDecl& pd : scopes_[*sidx].elab->decl->ports) {
        if (pd.name == var_name) {
          root_sdt = &pd.type;
          break;
        }
      }
    }
  }
  lang::DataType root_probe;
  if (root_sdt == nullptr && !rt.type_name.empty()) {
    std::string_view tn = rt.type_name;
    root_probe.kind = lang::BaseTypeKind::kNamed;
    if (const size_t sep = tn.find("::"); sep != std::string_view::npos) {
      root_probe.package_name = std::string(tn.substr(0u, sep));
      root_probe.type_name = std::string(tn.substr(sep + 2u));
    } else {
      root_probe.type_name = std::string(tn);
    }
    root_sdt = &root_probe;
  }
  if (root_sdt != nullptr) {
    root_sdt = ChaseTypedefAstWithBlocks(root_sdt, root_pkg, root_sidx, nullptr, &root_cls);
    if (root_sdt == &root_probe || (root_sdt != nullptr && root_sdt->struct_fields.empty())) {
      root_sdt = nullptr;
    }
  }

  auto is_non_handle_leaf_ast = [&](const lang::DataType* raw_ast, const lang::DataType* chased_ast,
                                    ClassId fcls) -> bool {
    if (raw_ast != nullptr && !raw_ast->packed_dims.empty()) {
      return true;
    }
    if (chased_ast == nullptr) {
      return false;
    }
    if (IsNonHandleBaseTypeKind(chased_ast->kind)) {
      return true;
    }
    if (chased_ast->kind == lang::BaseTypeKind::kNamed) {
      if (!chased_ast->packed_dims.empty()) {
        return true;
      }
      if (chased_ast->package_name.empty() && chased_ast->scope_segments.empty()) {
        if (const auto bit = block_typedefs_.find(chased_ast->type_name);
            bit != block_typedefs_.end()) {
          return IsNonHandleBaseTypeKind(bit->second.kind);
        }
        if (fcls.IsValid() && fcls.Index() < class_param_envs_.size()) {
          const ClassParamEnv& env = class_param_envs_[fcls.Index()];
          if (const auto tit = env.type_params.find(chased_ast->type_name);
              tit != env.type_params.end()) {
            return IsNonHandleBaseTypeKind(tit->second.kind);
          }
          if (const auto tdit = env.typedefs.find(chased_ast->type_name);
              tdit != env.typedefs.end()) {
            return IsNonHandleBaseTypeKind(tdit->second.kind);
          }
        }
      }
    }
    return false;
  };

  auto walk = [&](auto&& self, const std::vector<lang::ResolvedStructField>& fields,
                  const lang::DataType* cur_ast, uint32_t base_off, const std::string& pkg,
                  std::optional<size_t> cur_sidx, ClassId cur_cls, uint32_t depth) -> void {
    if (depth > 32u) {
      return;
    }
    constexpr uint64_t kMaxSafeOff = std::numeric_limits<uint32_t>::max() - 64u;
    for (const lang::ResolvedStructField& sf : fields) {
      if (sf.is_void || sf.is_real) {
        continue;
      }
      std::string fpkg = pkg;
      std::optional<size_t> fsidx = cur_sidx;
      ClassId fcls = cur_cls;
      const lang::DataType* raw_ast = nullptr;
      const lang::DataType* f_ast = nullptr;
      if (cur_ast != nullptr) {
        for (const lang::StructFieldDecl& af : cur_ast->struct_fields) {
          if (af.name == sf.name && af.type != nullptr) {
            raw_ast = af.type.get();
            f_ast = ChaseTypedefAstWithBlocks(raw_ast, fpkg, fsidx, nullptr, &fcls);
            break;
          }
        }
      }
      // Guard against non-handle integral / `virtual interface` / `chandle` leaves (including
      // `bit [63:0]`, `longint unsigned`, `typedef bit [63:0]`, `enum`, etc.): scalar and fixed
      // array leaves of these types do NOT store `HvlHeap` handles and must never be GC-traced,
      // while dynamic/queue/associative containers of them still hold a GC-managed container
      // handle at `fbase64` and MUST remain traced.
      const bool is_non_handle_leaf = is_non_handle_leaf_ast(raw_ast, f_ast, fcls);
      const uint64_t fbase64 =
          static_cast<uint64_t>(base_off) + static_cast<uint64_t>(sf.lsb_offset);
      if (fbase64 > kMaxSafeOff) {
        continue;
      }
      const auto is_handle_leaf_w = [&](uint32_t w) noexcept -> bool {
        if (sf.is_string) {
          return true;
        }
        if (is_non_handle_leaf || (f_ast == nullptr && sf.is_packed)) {
          return false;
        }
        return !sf.is_signed && !sf.four_state && sf.packed_dims.empty() && w == 64u;
      };
      if (!sf.unpacked_dims.empty()) {
        bool all_fixed = true;
        bool has_hvl_dim = false;
        uint64_t total_elems = 1u;
        for (const lang::ResolvedUnpackedDim& d : sf.unpacked_dims) {
          if (d.kind == lang::RangeDim::Kind::kQueue || d.kind == lang::RangeDim::Kind::kDynamic ||
              d.kind == lang::RangeDim::Kind::kAssociative) {
            has_hvl_dim = true;
            all_fixed = false;
            break;
          }
          if ((d.kind != lang::RangeDim::Kind::kRange && d.kind != lang::RangeDim::Kind::kSize) ||
              d.count == 0u || total_elems > kMaxEmbeddedStructBits / d.count) {
            all_fixed = false;
            break;
          }
          total_elems *= d.count;
        }
        if (all_fixed) {
          uint32_t elem_w = sf.packed_elem_width;
          if (elem_w == 0u) {
            elem_w = (total_elems > 0u && sf.width >= total_elems && (sf.width % total_elems) == 0u)
                         ? (sf.width / static_cast<uint32_t>(total_elems))
                         : sf.width;
          }
          if (elem_w > 0u) {
            const bool is_leaf = is_handle_leaf_w(elem_w);
            for (uint64_t k = 0u; k < total_elems; ++k) {
              const uint64_t eoff64 = fbase64 + k * static_cast<uint64_t>(elem_w);
              if (eoff64 > kMaxSafeOff) {
                break;
              }
              const auto eoff = static_cast<uint32_t>(eoff64);
              if (!sf.sub_fields.empty()) {
                self(self, sf.sub_fields, f_ast, eoff, fpkg, fsidx, fcls, depth + 1u);
              } else if (is_leaf) {
                out.push_back(eoff);
              }
            }
          }
          continue;
        }
        const ir::HvlKind ck = StructFieldContainerHvlKind(sf);
        if (ck == ir::HvlKind::kQueue || ck == ir::HvlKind::kDynArray ||
            ck == ir::HvlKind::kAssocArray || (has_hvl_dim && sf.width == 64u && !sf.is_signed)) {
          out.push_back(static_cast<uint32_t>(fbase64));
        }
        continue;
      }
      const auto fbase = static_cast<uint32_t>(fbase64);
      if (!sf.sub_fields.empty()) {
        self(self, sf.sub_fields, f_ast, fbase, fpkg, fsidx, fcls, depth + 1u);
      } else if (is_handle_leaf_w(sf.width)) {
        out.push_back(fbase);
      }
    }
  };

  walk(walk, rt.struct_fields, root_sdt, 0u, root_pkg, root_sidx, root_cls, 0u);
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
  std::vector<lang::ResolvedUnpackedDim> merged_udims;
  const std::vector<lang::ResolvedUnpackedDim>* udims_ptr = &esig.unpacked_dims;
  lang::ResolvedType stripped_type;
  const lang::ResolvedType* eff_type_in = &esig.type;
  bool eff_borrowed = esig_is_borrowed;
  if (!esig.type.unpacked_dims.empty()) {
    merged_udims = esig.unpacked_dims;
    merged_udims.insert(merged_udims.end(), esig.type.unpacked_dims.begin(),
                        esig.type.unpacked_dims.end());
    udims_ptr = &merged_udims;
    stripped_type = esig.type;
    stripped_type.unpacked_dims.clear();
    eff_type_in = &stripped_type;
    eff_borrowed = false;
  }
  const auto& eff_udims = *udims_ptr;
  const lang::ResolvedType* sig_type_ptr = InternScopeType(*eff_type_in, eff_borrowed);
  const lang::ResolvedType& sig_type = *sig_type_ptr;
  ir::HvlKind hvl_kind = ClassifyHvlKind(sig_type, eff_udims, ctx_idx);
  const ir::HvlKind leaf_hvl_kind = ClassifyHvlKind(sig_type, {}, ctx_idx);
  ir::HvlKind inner_hvl_kind = ir::HvlKind::kNone;
  uint32_t fixed_arr_sz = 0u;
  int64_t fixed_arr_lo = 0;
  bool fixed_arr_desc = false;
  if (eff_udims.size() >= 2u) {
    const lang::RangeDim::Kind dk = eff_udims[1].kind;
    if (dk == lang::RangeDim::Kind::kQueue) {
      inner_hvl_kind = ir::HvlKind::kQueue;
    } else if (dk == lang::RangeDim::Kind::kDynamic) {
      inner_hvl_kind = ir::HvlKind::kDynArray;
    } else if (dk == lang::RangeDim::Kind::kAssociative) {
      inner_hvl_kind = ir::HvlKind::kAssocArray;
    } else if (hvl_kind == ir::HvlKind::kAssocArray &&
               (dk == lang::RangeDim::Kind::kRange || dk == lang::RangeDim::Kind::kSize)) {
      inner_hvl_kind = ir::HvlKind::kDynArray;
      fixed_arr_sz = std::max<uint32_t>(1u, eff_udims[1].count);
      fixed_arr_lo = std::min(eff_udims[1].left, eff_udims[1].right);
      fixed_arr_desc = (eff_udims[1].left > eff_udims[1].right);
    }
  }
  const lang::VarDecl* var_decl = (ctx.elab != nullptr && ctx.elab->decl != nullptr)
                                      ? LookupModuleVarDecl(ctx.elab->decl, esig.name)
                                      : nullptr;
  if (eff_udims.empty() && var_decl != nullptr) {
    if (const auto* td_u = LookupTypedefUnpackedDims(var_decl->type, ctx_idx);
        td_u != nullptr && !td_u->empty()) {
      for (const lang::RangeDim& rd : *td_u) {
        merged_udims.push_back(ResolveUnpackedRangeDim(rd, ctx_idx, nullptr));
      }
      udims_ptr = &merged_udims;
    }
  }
  const auto& resolved_udims = *udims_ptr;
  const bool has_any_hvl_dim = std::ranges::any_of(resolved_udims, [](const lang::ResolvedUnpackedDim& d) {
    return d.kind == lang::RangeDim::Kind::kQueue || d.kind == lang::RangeDim::Kind::kDynamic ||
           d.kind == lang::RangeDim::Kind::kAssociative;
  });
  if (inner_hvl_kind == ir::HvlKind::kNone && resolved_udims.size() >= 2u && has_any_hvl_dim) {
    const lang::RangeDim::Kind dk = resolved_udims[1].kind;
    if (dk == lang::RangeDim::Kind::kQueue) inner_hvl_kind = ir::HvlKind::kQueue;
    else if (dk == lang::RangeDim::Kind::kAssociative) inner_hvl_kind = ir::HvlKind::kAssocArray;
    else inner_hvl_kind = ir::HvlKind::kDynArray;
  }
  if (inner_hvl_kind == ir::HvlKind::kNone && var_decl != nullptr) {
    inner_hvl_kind = LookupInnerElemHvlKind(var_decl->type, var_decl->unpacked_dims, ctx_idx);
  }
  const bool outer_is_fixed_unpacked =
      !resolved_udims.empty() && (resolved_udims[0].kind == lang::RangeDim::Kind::kRange ||
                                  resolved_udims[0].kind == lang::RangeDim::Kind::kSize);
  if (outer_is_fixed_unpacked &&
      (inner_hvl_kind != ir::HvlKind::kNone || hvl_kind == ir::HvlKind::kString ||
       (hvl_kind == ir::HvlKind::kClassObject && resolved_udims.size() == 1u))) {
    const lang::ResolvedUnpackedDim& d0 = resolved_udims[0];
    hvl_kind = ir::HvlKind::kDynArray;
    fixed_arr_sz = std::max<uint32_t>(1u, d0.count);
    fixed_arr_lo = std::min(d0.left, d0.right);
    fixed_arr_desc = (d0.left > d0.right);
  }

  std::vector<uint32_t> emb_offs;
  CollectStructHandleOffsets(var_decl != nullptr ? &var_decl->type : nullptr, sig_type, ctx_idx,
                             esig.name, emb_offs);

  // Fixed dimensions retain the element kind, unlike queues and associative arrays.
  // Allocate a `SimArray` slot per element for plain types and all scalar handle types
  // (`class`, `virtual interface`, `event`, `mailbox`, `semaphore`, `covergroup`, `process`)
  // so 1D/N-D bounds, indexing, `foreach`, and GC roots work uniformly.
  const bool all_fixed_udims =
      !resolved_udims.empty() &&
      std::ranges::all_of(resolved_udims, [](const lang::ResolvedUnpackedDim& d) {
        return d.kind == lang::RangeDim::Kind::kRange || d.kind == lang::RangeDim::Kind::kSize;
      });
  const bool scalar_handle_elem = IsScalarHandleHvlKind(hvl_kind);
  if (all_fixed_udims && inner_hvl_kind == ir::HvlKind::kNone &&
      (hvl_kind == ir::HvlKind::kNone || scalar_handle_elem)) {
    const ArrayId aid(static_cast<uint32_t>(design_.arrays.size()));
    std::vector<ir::ArrayDimInfo> dims;
    uint64_t total64 = 1u;
    for (const lang::ResolvedUnpackedDim& d : resolved_udims) {
      dims.push_back(ir::ArrayDimInfo{.left = d.left, .right = d.right, .count = d.count});
      const uint64_t cnt = std::max<uint32_t>(1u, d.count);
      total64 = (total64 > std::numeric_limits<uint32_t>::max() / cnt)
                    ? std::numeric_limits<uint32_t>::max()
                    : (total64 * cnt);
    }
    const auto total = static_cast<uint32_t>(total64);
    const NetKind arr_nk =
        scalar_handle_elem
            ? NetKind::kVar
            : ((sig_type.is_user_nettype && sig_type.net_kind == lang::NetKind::kNone)
                   ? NetKind::kWire
                   : ConvertNetKind(sig_type.net_kind));
    design_.arrays.push_back(ir::SimArray{
        .id = aid,
        .scope = ctx.scope_id,
        .name = esig.name,
        .full_path = std::move(full_path),
        .elem_width = scalar_handle_elem ? 64u : sig_type.width,
        .elem_signed = !scalar_handle_elem && sig_type.is_signed,
        .elem_four_state = !scalar_handle_elem && sig_type.four_state,
        .net_kind = arr_nk,
        .elem_is_real = !scalar_handle_elem && sig_type.kind == lang::BaseTypeKind::kReal,
        .hvl_elem_kind = hvl_kind,
        .dims = std::move(dims),
        .total_elems = total,
        .elem_init = scalar_handle_elem
                         ? Logic4::Zero(64, false)
                         : ComputeStructDefaultInit(nullptr, sig_type, ctx_idx, esig.name),
        .loc = esig.loc,
        .embedded_handle_offsets = std::move(emb_offs),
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
  }
  if (hvl_kind == ir::HvlKind::kCovergroup ||
      ((hvl_kind == ir::HvlKind::kQueue || hvl_kind == ir::HvlKind::kDynArray ||
        hvl_kind == ir::HvlKind::kAssocArray) &&
       leaf_hvl_kind == ir::HvlKind::kCovergroup)) {
    cgid = LookupCovergroupByName(sig_type.type_name, ctx_idx);
  }
  const ir::HvlKind sig_elem_hk = (inner_hvl_kind == ir::HvlKind::kNone && eff_udims.size() == 1u &&
                                   IsScalarHandleHvlKind(leaf_hvl_kind))
                                      ? leaf_hvl_kind
                                      : inner_hvl_kind;
  const bool sh_elem = (eff_udims.size() == 1u && IsScalarHandleHvlKind(leaf_hvl_kind));
  AssocKeyInfo aki_val;
  if (!eff_udims.empty() && eff_udims[0].kind == lang::RangeDim::Kind::kAssociative) {
    lang::RangeDim assoc_ud;
    assoc_ud.kind = lang::RangeDim::Kind::kAssociative;
    assoc_ud.assoc_key_type = eff_udims[0].assoc_key_type;
    if (const auto aki = TryResolveAssocKeyDim(assoc_ud, ctx_idx); aki.has_value()) {
      aki_val = *aki;
    }
  }
  const std::optional<uint32_t> enum_id = RegisterEnumType(sig_type);
  std::vector<ir::HvlKind> emb_kinds;
  AlignEmbeddedHandleKinds(sig_type.struct_fields, emb_offs, emb_kinds);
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
      .hvl_elem_kind = sig_elem_hk,
      .hvl_elem_width = (sh_elem || cid.IsValid()) ? 64u : sig_type.width,
      .hvl_elem_signed = !sh_elem && sig_type.is_signed,
      .hvl_elem_four_state = !sh_elem && sig_type.four_state,
      .fixed_array_size = fixed_arr_sz,
      .fixed_array_lo = fixed_arr_lo,
      .fixed_array_descending = fixed_arr_desc,
      .is_port = is_port,
      .is_input_port = (is_port && esig.port_dir == lang::PortDir::kInput),
      .is_inout = (esig.port_dir == lang::PortDir::kInout),
      .is_ref = (esig.port_dir == lang::PortDir::kRef),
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
  if (hvl_kind == ir::HvlKind::kNone && sig_type.packed_dims.size() >= 2u) {
    design_.signal_packed_dims.emplace(sid.raw, sig_type.packed_dims);
  }
  if (nk != NetKind::kVar) {
    (void)EnsureBackingNet(sid);
  }
  design_.scopes[ctx.scope_id.Index()].signals.push_back(sid);
  design_.InsertSignalPath(sid);
  if (!resolved_udims.empty()) {
    auto sig_udims = BuildSignalUnpackedDimsMeta(resolved_udims, var_decl, ctx_idx);
    sig_unpacked_dim_count_[sid.raw] = static_cast<uint32_t>(
        std::max(resolved_udims.size(), sig_udims.size()));
    if (sig_udims.size() >= 2u) design_.signal_unpacked_dims.emplace(sid.raw, std::move(sig_udims));
    TryEmitMixedArrayInnerFixedInit(ctx_idx, sid, resolved_udims, sig_type, esig.loc);
  }
  ctx.signals.emplace(esig.name, sid);
  ctx.signal_types.emplace(esig.name, sig_type_ptr);
}

Lowerer::ClassFieldUnpackedInfo Lowerer::ResolveClassFieldUnpackedDims(
    const lang::VarDecl& f, const lang::ResolvedType& frt, std::optional<size_t> owner_sidx,
    size_t eval_sidx) {
  ClassFieldUnpackedInfo out;
  out.hk = ClassifyHvlKind(frt, {}, owner_sidx);

  auto push_resolved_dim = [&](const lang::ResolvedUnpackedDim& d,
                               std::optional<size_t> assoc_sidx) {
    ir::ClassFieldDim cfd;
    if (d.kind == lang::RangeDim::Kind::kDynamic) {
      cfd.kind = ir::HvlKind::kDynArray;
    } else if (d.kind == lang::RangeDim::Kind::kQueue) {
      cfd.kind = ir::HvlKind::kQueue;
    } else if (d.kind == lang::RangeDim::Kind::kAssociative) {
      cfd.kind = ir::HvlKind::kAssocArray;
      lang::RangeDim assoc_ud;
      assoc_ud.kind = lang::RangeDim::Kind::kAssociative;
      assoc_ud.assoc_key_type = d.assoc_key_type;
      if (const auto aki = TryResolveAssocKeyDim(assoc_ud, assoc_sidx); aki.has_value()) {
        cfd.key_is_string = aki->is_string;
        cfd.key_width = aki->key_width;
        cfd.key_signed = aki->key_signed;
        cfd.key_class_id = aki->key_class_id;
        cfd.key_enum_id = aki->key_enum_id;
      }
    } else {
      cfd.kind = ir::HvlKind::kDynArray;
      cfd.fixed_size = d.count;
      cfd.fixed_lo = std::min(d.left, d.right);
      cfd.fixed_descending = (d.left > d.right);
    }
    out.fm_udims.push_back(cfd);
    out.resolved_udims.push_back(d);
  };

  auto push_ast_dim = [&](const lang::RangeDim& ud, std::optional<size_t> d_owner_sidx,
                          size_t d_eval_sidx, const lang::ResolvedUnpackedDim* pre_resolved) {
    ir::ClassFieldDim cfd;
    lang::ResolvedUnpackedDim rud{.kind = ud.kind};
    if (ud.kind == lang::RangeDim::Kind::kDynamic) {
      cfd.kind = ir::HvlKind::kDynArray;
    } else if (ud.kind == lang::RangeDim::Kind::kQueue) {
      cfd.kind = ir::HvlKind::kQueue;
      cfd.queue_capacity = QueueCapacity(std::span<const lang::RangeDim>(&ud, 1u), d_eval_sidx);
    } else if (const auto aki = TryResolveAssocKeyDim(ud, d_owner_sidx); aki.has_value()) {
      cfd.kind = ir::HvlKind::kAssocArray;
      cfd.key_is_string = aki->is_string;
      cfd.key_width = aki->key_width;
      cfd.key_signed = aki->key_signed;
      cfd.key_class_id = aki->key_class_id;
      cfd.key_enum_id = aki->key_enum_id;
      rud.assoc_key_type = ud.assoc_key_type;
    } else {
      cfd.kind = ir::HvlKind::kDynArray;
      if (pre_resolved != nullptr &&
          (pre_resolved->kind == lang::RangeDim::Kind::kSize ||
           pre_resolved->kind == lang::RangeDim::Kind::kRange) &&
          pre_resolved->count > 0u) {
        cfd.fixed_size = pre_resolved->count;
        cfd.fixed_lo = std::min(pre_resolved->left, pre_resolved->right);
        cfd.fixed_descending = (pre_resolved->left > pre_resolved->right);
        rud = *pre_resolved;
      } else if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
        const auto n = EvalStaticI64(*ud.msb, d_eval_sidx);
        const auto cnt =
            n.has_value()
                ? static_cast<uint32_t>(std::clamp<int64_t>(
                      *n, 0, static_cast<int64_t>(std::numeric_limits<uint32_t>::max())))
                : 1u;
        cfd.fixed_size = cnt;
        rud.left = 0;
        rud.right = (cnt > 0u) ? static_cast<int32_t>(cnt - 1u) : 0;
        rud.count = cnt;
      } else if (ud.msb != nullptr && ud.lsb != nullptr) {
        const int64_t hi = EvalStaticI64(*ud.msb, d_eval_sidx).value_or(0);
        const int64_t lo = EvalStaticI64(*ud.lsb, d_eval_sidx).value_or(0);
        const uint64_t diff = (hi >= lo) ? (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo))
                                         : (static_cast<uint64_t>(lo) - static_cast<uint64_t>(hi));
        constexpr uint64_t kMaxDiff =
            static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) - 1u;
        const auto cnt = static_cast<uint32_t>(std::min<uint64_t>(diff, kMaxDiff) + 1u);
        cfd.fixed_size = cnt;
        cfd.fixed_lo = std::min(hi, lo);
        cfd.fixed_descending = (hi > lo);
        rud.left = static_cast<int32_t>(hi);
        rud.right = static_cast<int32_t>(lo);
        rud.count = cnt;
      }
    }
    out.fm_udims.push_back(cfd);
    out.resolved_udims.push_back(std::move(rud));
  };

  auto push_dim_range = [&](const auto& dims, std::optional<size_t> d_owner, size_t d_eval) {
    for (size_t i = 0u; i < dims.size(); ++i) {
      const lang::ResolvedUnpackedDim* pre =
          (i < frt.unpacked_dims.size()) ? &frt.unpacked_dims[i] : nullptr;
      push_ast_dim(dims[i], d_owner, d_eval, pre);
    }
    for (size_t i = dims.size(); i < frt.unpacked_dims.size(); ++i)
      push_resolved_dim(frt.unpacked_dims[i], d_owner);
  };
  for (const lang::RangeDim& ud : f.unpacked_dims) push_ast_dim(ud, owner_sidx, eval_sidx, nullptr);
  const auto td = LookupTypedefUnpackedDimsWithPkg(f.type, owner_sidx);
  if (td.dims != nullptr && !td.dims->empty()) {
    if (!td.defining_pkg.empty()) {
      const ScopedActiveLocalFrame fb_guard(nullptr);
      const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(active_local_imports_,
                                                                        nullptr);
      const ScopedClassCtx cls_guard(current_class_, ClassId::Invalid());
      const ScopedPkgCtx pkg_guard(current_pkg_ctx_, td.defining_pkg);
      push_dim_range(*td.dims, std::nullopt, scopes_.size());
    } else {
      push_dim_range(*td.dims, owner_sidx, eval_sidx);
    }
  } else {
    for (const lang::ResolvedUnpackedDim& d : frt.unpacked_dims) push_resolved_dim(d, owner_sidx);
  }

  if (!out.fm_udims.empty()) {
    const ir::ClassFieldDim& d0 = out.fm_udims[0];
    out.hk = d0.kind;
    if (d0.kind == ir::HvlKind::kDynArray) {
      out.is_array = true;
      out.is_dyn_array = (out.resolved_udims[0].kind == lang::RangeDim::Kind::kDynamic);
      out.fixed_arr_sz = d0.fixed_size;
      out.fixed_arr_lo = d0.fixed_lo;
      out.fixed_arr_desc = d0.fixed_descending;
    } else if (d0.kind == ir::HvlKind::kAssocArray) {
      out.key_is_str = d0.key_is_string;
      out.key_cid = d0.key_class_id;
      out.key_eid = d0.key_enum_id;
    }
  }
  return out;
}

uint32_t Lowerer::AddTypedLocalSlot(LocalFrameBuilder& fb, std::string name,
                                    const lang::DataType& dt,
                                    const lang::CompactVector<lang::RangeDim>& var_udims,
                                    const lang::ResolvedType& lrt, Logic4 init_val,
                                    uint32_t total_udims, std::optional<size_t> sidx) {
  uint32_t slot = 0u;
  if (!var_udims.empty() || !lrt.unpacked_dims.empty()) {
    slot = AddLocalSlot(fb, std::move(name), lrt, std::move(init_val), var_udims, sidx, &dt);
  } else {
    const auto td = LookupTypedefUnpackedDimsWithPkg(dt, sidx);
    if (td.dims != nullptr && !td.dims->empty() && !td.defining_pkg.empty()) {
      const ScopedActiveLocalFrame fb_guard(nullptr);
      const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(active_local_imports_,
                                                                        nullptr);
      const ScopedClassCtx cls_guard(current_class_, ClassId::Invalid());
      const ScopedPkgCtx pkg_guard(current_pkg_ctx_, td.defining_pkg);
      slot = AddLocalSlot(fb, std::move(name), lrt, std::move(init_val), *td.dims, scopes_.size(),
                          &dt);
    } else if (td.dims != nullptr && !td.dims->empty()) {
      slot = AddLocalSlot(fb, std::move(name), lrt, std::move(init_val), *td.dims,
                          sidx.value_or(scopes_.size()), &dt);
    } else {
      slot = AddLocalSlot(fb, std::move(name), lrt, std::move(init_val), var_udims, sidx, &dt);
    }
  }
  ir::LocalSlotMeta& meta = (*fb.slots)[slot];
  if (var_udims.empty() && !lrt.unpacked_dims.empty()) {
    const lang::ResolvedUnpackedDim& d0 = lrt.unpacked_dims[0];
    if (d0.kind == lang::RangeDim::Kind::kQueue) {
      meta.hvl_kind = ir::HvlKind::kQueue;
    } else if (d0.kind == lang::RangeDim::Kind::kDynamic) {
      meta.hvl_kind = ir::HvlKind::kDynArray;
    } else if (d0.kind == lang::RangeDim::Kind::kAssociative) {
      lang::RangeDim assoc_ud;
      assoc_ud.kind = lang::RangeDim::Kind::kAssociative;
      assoc_ud.assoc_key_type = d0.assoc_key_type;
      if (const auto aki = TryResolveAssocKeyDim(assoc_ud, sidx); aki.has_value()) {
        meta.hvl_kind = ir::HvlKind::kAssocArray;
        meta.hvl_key_is_string = aki->is_string;
        meta.hvl_key_width = aki->key_width;
        meta.hvl_key_signed = aki->key_signed;
        meta.hvl_key_class_id = aki->key_class_id;
        meta.hvl_key_enum_id = aki->key_enum_id;
      }
    } else if (d0.kind == lang::RangeDim::Kind::kSize || d0.kind == lang::RangeDim::Kind::kRange) {
      meta.hvl_kind = ir::HvlKind::kDynArray;
      meta.fixed_array_size = d0.count;
      meta.fixed_array_lo = std::min(d0.left, d0.right);
      meta.fixed_array_descending = (d0.left > d0.right);
    }
    if (meta.hvl_kind != ir::HvlKind::kNone) {
      meta.width = 64u;
      meta.four_state = false;
      meta.init_val = Logic4::Zero(64, false);
      meta.is_real = false;
      meta.hvl_elem_is_real = (lrt.kind == lang::BaseTypeKind::kReal);
      if (!meta.class_id.IsValid() && lrt.kind == lang::BaseTypeKind::kNamed) {
        if (const auto cit = LookupClassByName(lrt.type_name, sidx); cit.has_value()) {
          meta.class_id = *cit;
        }
      }
    }
  }
  fb.SetSlotMeta(slot, total_udims, &dt);
  if (total_udims >= 2u)
    if (auto lu = BuildUnpackedDimsMeta(&dt, std::span(var_udims.data(), var_udims.size()), lrt,
                                        sidx, sidx.value_or(scopes_.size()), &fb);
        lu.size() >= 2u)
      meta.unpacked_dims = std::move(lu);
  meta.embedded_handle_offsets.clear();
  CollectStructHandleOffsets(&dt, lrt, sidx, meta.name, meta.embedded_handle_offsets);
  AlignEmbeddedHandleKinds(lrt.struct_fields, meta.embedded_handle_offsets, meta.embedded_handle_kinds);
  meta.queue_capacity = OuterQueueCapacity(dt, var_udims, sidx);
  const ir::HvlKind prev_elem_kind = meta.hvl_elem_kind;
  meta.hvl_elem_kind = LookupInnerElemHvlKind(dt, var_udims, sidx);
  if (meta.hvl_elem_kind == ir::HvlKind::kNone && prev_elem_kind != ir::HvlKind::kNone)
    meta.hvl_elem_kind = prev_elem_kind;
  if (meta.hvl_elem_kind == ir::HvlKind::kNone && !lrt.unpacked_dims.empty() &&
      var_udims.size() <= 1u) {
    const size_t inner_i = var_udims.empty() ? 1u : 0u;
    if (inner_i < lrt.unpacked_dims.size()) {
      const auto& d1 = lrt.unpacked_dims[inner_i];
      if (d1.kind == lang::RangeDim::Kind::kQueue) meta.hvl_elem_kind = ir::HvlKind::kQueue;
      else if (d1.kind == lang::RangeDim::Kind::kDynamic) meta.hvl_elem_kind = ir::HvlKind::kDynArray;
      else if (d1.kind == lang::RangeDim::Kind::kAssociative) meta.hvl_elem_kind = ir::HvlKind::kAssocArray;
      else if (meta.hvl_kind == ir::HvlKind::kAssocArray &&
               (d1.kind == lang::RangeDim::Kind::kSize || d1.kind == lang::RangeDim::Kind::kRange)) {
        meta.hvl_elem_kind = ir::HvlKind::kDynArray;
        meta.fixed_array_size = d1.count, meta.fixed_array_lo = std::min(d1.left, d1.right);
        meta.fixed_array_descending = (d1.left > d1.right);
      }
    }
  }
  if (meta.hvl_elem_kind == ir::HvlKind::kNone && meta.hvl_kind == ir::HvlKind::kAssocArray &&
      var_udims.size() == 1u) {
    const auto td = LookupTypedefUnpackedDimsWithPkg(dt, sidx);
    if (td.dims != nullptr && !td.dims->empty()) {
      bool ok = false;
      if (!td.defining_pkg.empty()) {
        const ScopedActiveLocalFrame fb_guard(nullptr);
        const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(active_local_imports_,
                                                                          nullptr);
        const ScopedClassCtx cls_guard(current_class_, ClassId::Invalid());
        const ScopedPkgCtx pkg_guard(current_pkg_ctx_, td.defining_pkg);
        ok = TryExtractFixedRangeDim((*td.dims)[0], scopes_.size(), meta.fixed_array_size,
                                     meta.fixed_array_lo, meta.fixed_array_descending);
      } else {
        ok = TryExtractFixedRangeDim((*td.dims)[0], sidx.value_or(scopes_.size()),
                                     meta.fixed_array_size, meta.fixed_array_lo,
                                     meta.fixed_array_descending);
      }
      if (ok) {
        meta.hvl_elem_kind = ir::HvlKind::kDynArray;
      }
    }
  }
  if (meta.hvl_elem_kind == ir::HvlKind::kNone && total_udims == 1u) {
    const ir::HvlKind leaf_hk = ClassifyHvlKind(lrt, {}, sidx);
    if (IsScalarHandleHvlKind(leaf_hk)) {
      meta.hvl_elem_kind = leaf_hk;
      meta.hvl_elem_width = 64u;
      meta.hvl_elem_signed = false;
      meta.hvl_elem_four_state = false;
      if (leaf_hk == ir::HvlKind::kCovergroup && !meta.covergroup_id.has_value()) {
        if (const auto git = design_.covergroup_by_name.find(lrt.type_name);
            git != design_.covergroup_by_name.end()) {
          meta.covergroup_id = git->second;
        }
      }
    }
  }
  meta.elem_queue_capacity = InnerQueueCapacity(dt, var_udims, sidx);
  return slot;
}

}  // namespace svpp::frontend::detail
