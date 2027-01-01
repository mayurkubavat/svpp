/**
 * @file lower_nd_hvl_helpers.cpp
 * @brief Unpacked dimension descriptor builders for locals/signals, scoped static HVL resolution,
 * and indexed array-method receiver resolution.
 */
#include <fmt/format.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

constexpr size_t kMaxIndexedRowElems = 4096u;

ir::IrExprPtr MakeTempSlotRead(uint32_t slot, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::LocalReadExpr{.slot = slot, .width = 64u, .is_signed = true, .four_state = true},
      .loc = loc});
}

ir::IrExprPtr MakeCastI64(ir::IrExprPtr op, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::CastIrExpr{.target_width = 64u,
                             .target_signed = true,
                             .self_determined_operand = true,
                             .operand = std::move(op)},
      .loc = loc});
}

ir::IrExprPtr MakeAssignToTempSlot(LocalFrameBuilder& fb, std::string_view prefix,
                                   ir::IrExprPtr rhs, SourceLoc loc, uint32_t& out_slot) {
  const auto slot = static_cast<uint32_t>(fb.slots->size());
  fb.slots->push_back(ir::LocalSlotMeta{.name = fmt::format("{}_{}", prefix, slot),
                                        .width = 64u,
                                        .is_signed = true,
                                        .four_state = true,
                                        .init_val = Logic4::AllX(64u, true)});
  auto dst = std::make_unique<ir::IrLvalue>(ir::IrLvalue{
      .target = ir::LocalLval{.slot = slot, .width = 64u, .is_signed = true, .four_state = true},
      .width = 64u,
      .is_signed = true,
      .four_state = true});
  out_slot = slot;
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::AssignmentIrExpr{.lhs = std::move(dst), .rhs = std::move(rhs)}, .loc = loc});
}

}  // namespace

std::vector<ir::ClassFieldDim> Lowerer::BuildUnpackedDimsMeta(
    const lang::DataType* dt, std::span<const lang::RangeDim> var_udims,
    const lang::ResolvedType& rt, std::optional<size_t> owner_sidx, size_t eval_sidx,
    const LocalFrameBuilder* fb) {
  std::vector<ir::ClassFieldDim> out;
  auto push_resolved = [&](const lang::ResolvedUnpackedDim& d, std::optional<size_t> assoc_sidx) {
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
    out.push_back(cfd);
  };
  auto push_ast = [&](const lang::RangeDim& ud, std::optional<size_t> d_owner, size_t d_eval,
                      const LocalFrameBuilder* d_fb, const lang::ResolvedUnpackedDim* pre) {
    ir::ClassFieldDim cfd;
    if (ud.kind == lang::RangeDim::Kind::kDynamic) {
      cfd.kind = ir::HvlKind::kDynArray;
    } else if (ud.kind == lang::RangeDim::Kind::kQueue) {
      cfd.kind = ir::HvlKind::kQueue;
      cfd.queue_capacity = QueueCapacity(std::span<const lang::RangeDim>(&ud, 1u), d_eval);
    } else if (const auto aki = TryResolveAssocKeyDim(ud, d_owner); aki.has_value()) {
      cfd.kind = ir::HvlKind::kAssocArray;
      cfd.key_is_string = aki->is_string;
      cfd.key_width = aki->key_width;
      cfd.key_signed = aki->key_signed;
      cfd.key_class_id = aki->key_class_id;
      cfd.key_enum_id = aki->key_enum_id;
    } else {
      cfd.kind = ir::HvlKind::kDynArray;
      if (pre != nullptr &&
          (pre->kind == lang::RangeDim::Kind::kSize || pre->kind == lang::RangeDim::Kind::kRange) &&
          pre->count > 0u) {
        cfd.fixed_size = pre->count;
        cfd.fixed_lo = std::min(pre->left, pre->right);
        cfd.fixed_descending = (pre->left > pre->right);
      } else if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
        const auto n = EvalStaticI64(*ud.msb, d_eval, d_fb);
        cfd.fixed_size = n.has_value()
                             ? static_cast<uint32_t>(std::clamp<int64_t>(
                                   *n, 0, static_cast<int64_t>(std::numeric_limits<uint32_t>::max())))
                             : 1u;
      } else if (ud.msb != nullptr && ud.lsb != nullptr) {
        const int64_t hi = EvalStaticI64(*ud.msb, d_eval, d_fb).value_or(0);
        const int64_t lo = EvalStaticI64(*ud.lsb, d_eval, d_fb).value_or(0);
        const uint64_t diff = (hi >= lo) ? (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo))
                                         : (static_cast<uint64_t>(lo) - static_cast<uint64_t>(hi));
        constexpr uint64_t kMaxDiff =
            static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) - 1u;
        cfd.fixed_size = static_cast<uint32_t>(std::min<uint64_t>(diff, kMaxDiff) + 1u);
        cfd.fixed_lo = std::min(hi, lo);
        cfd.fixed_descending = (hi > lo);
      }
    }
    out.push_back(cfd);
  };
  for (const lang::RangeDim& ud : var_udims) push_ast(ud, owner_sidx, eval_sidx, fb, nullptr);
  if (dt != nullptr) {
    const auto td = LookupTypedefUnpackedDimsWithPkg(*dt, owner_sidx);
    if (td.dims != nullptr && !td.dims->empty()) {
      auto push_td = [&](std::optional<size_t> d_owner, size_t d_eval,
                         const LocalFrameBuilder* d_fb) {
        for (size_t i = 0u; i < td.dims->size(); ++i) {
          const lang::ResolvedUnpackedDim* pre =
              (i < rt.unpacked_dims.size()) ? &rt.unpacked_dims[i] : nullptr;
          push_ast((*td.dims)[i], d_owner, d_eval, d_fb, pre);
        }
        for (size_t i = td.dims->size(); i < rt.unpacked_dims.size(); ++i) {
          push_resolved(rt.unpacked_dims[i], d_owner);
        }
      };
      if (!td.defining_pkg.empty()) {
        const ScopedActiveLocalFrame fb_guard(nullptr);
        const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(active_local_imports_,
                                                                          nullptr);
        const ScopedClassCtx cls_guard(current_class_, ClassId::Invalid());
        const ScopedPkgCtx pkg_guard(current_pkg_ctx_, td.defining_pkg);
        push_td(std::nullopt, scopes_.size(), nullptr);
      } else {
        push_td(owner_sidx, eval_sidx, fb);
      }
      return out;
    }
  }
  for (const lang::ResolvedUnpackedDim& d : rt.unpacked_dims) push_resolved(d, owner_sidx);
  return out;
}

std::vector<ir::ClassFieldDim> Lowerer::BuildSignalUnpackedDimsMeta(
    const std::vector<lang::ResolvedUnpackedDim>& resolved_udims, const lang::VarDecl* var_decl,
    size_t ctx_idx) {
  std::vector<ir::ClassFieldDim> out;
  out.reserve(resolved_udims.size());
  for (size_t i = 0u; i < resolved_udims.size(); ++i) {
    const lang::ResolvedUnpackedDim& d = resolved_udims[i];
    ir::ClassFieldDim cfd;
    if (d.kind == lang::RangeDim::Kind::kDynamic) {
      cfd.kind = ir::HvlKind::kDynArray;
    } else if (d.kind == lang::RangeDim::Kind::kQueue) {
      cfd.kind = ir::HvlKind::kQueue;
      if (var_decl != nullptr && i < var_decl->unpacked_dims.size()) {
        cfd.queue_capacity = QueueCapacity(
            std::span<const lang::RangeDim>(&var_decl->unpacked_dims[i], 1u), ctx_idx);
      }
    } else if (d.kind == lang::RangeDim::Kind::kAssociative) {
      cfd.kind = ir::HvlKind::kAssocArray;
      lang::RangeDim assoc_ud;
      assoc_ud.kind = lang::RangeDim::Kind::kAssociative;
      assoc_ud.assoc_key_type = d.assoc_key_type;
      if (const auto aki = TryResolveAssocKeyDim(assoc_ud, ctx_idx); aki.has_value()) {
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
    out.push_back(cfd);
  }
  if (var_decl != nullptr && resolved_udims.size() == var_decl->unpacked_dims.size()) {
    const lang::ResolvedType empty_rt;
    const auto td_dims = BuildUnpackedDimsMeta(&var_decl->type, {}, empty_rt, ctx_idx, ctx_idx);
    out.insert(out.end(), td_dims.begin(), td_dims.end());
  }
  return out;
}

std::optional<SignalId> Lowerer::LookupScopedStaticHvlSignal(const lang::IdentExpr& id,
                                                             std::optional<size_t> sidx) const {
  if (id.scope_chain.empty() && id.package_scope.empty()) {
    return std::nullopt;
  }
  const auto scid = ResolveScopedClassTarget(id, sidx);
  if (!scid.has_value()) {
    return std::nullopt;
  }
  ClassId walk = *scid;
  for (uint32_t g = 0u; g < 32u && walk.IsValid() && walk.Index() < design_.classes.size(); ++g) {
    const ir::SimClassDef& cdef = design_.classes[walk.Index()];
    if (const auto sit = cdef.static_fields.find(id.name);
        sit != cdef.static_fields.end() && sit->second.IsValid() &&
        sit->second.Index() < design_.signals.size()) {
      return sit->second;
    }
    if (cdef.field_index.contains(id.name)) {
      return std::nullopt;
    }
    walk = cdef.base_class;
  }
  return std::nullopt;
}

std::optional<Result<Lowerer::IndexedArrayReceiverInfo>>
Lowerer::TryResolveIndexedArrayMethodReceiver(const lang::IndexExpr& bix,
                                              std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                              const std::string& pkg_ctx, SourceLoc loc,
                                              bool require_write_acl) {
  std::vector<const lang::Expr*> idxs;
  idxs.push_back(bix.index.get());
  const lang::Expr* root = bix.base.get();
  while (const auto* nix = root ? std::get_if<lang::IndexExpr>(&root->node) : nullptr) {
    if (nix->base == nullptr || nix->index == nullptr) return std::nullopt;
    idxs.push_back(nix->index.get());
    root = nix->base.get();
  }
  std::ranges::reverse(idxs);
  const size_t depth = idxs.size();
  if (root == nullptr) return std::nullopt;

  auto fill_from_dims_and_leaf =
      [&](std::span<const ir::ClassFieldDim> udims, ir::HvlKind fallback_inner, uint32_t elem_w,
          bool elem_sg, bool elem_4s, bool elem_str, bool elem_real, ClassId elem_cid,
          const lang::ResolvedType* rt) -> std::optional<IndexedArrayReceiverInfo> {
    ir::HvlKind inner_hk = (depth < udims.size()) ? udims[depth].kind
                                                  : ((depth == 1u) ? fallback_inner : ir::HvlKind::kNone);
    if (inner_hk != ir::HvlKind::kQueue && inner_hk != ir::HvlKind::kDynArray &&
        inner_hk != ir::HvlKind::kAssocArray) {
      return std::nullopt;
    }
    IndexedArrayReceiverInfo out;
    out.collection_kind = inner_hk;
    out.is_assoc = (inner_hk == ir::HvlKind::kAssocArray);
    out.index_is_string = (depth < udims.size()) && udims[depth].key_is_string;
    const bool more_nested = (depth + 1u < udims.size());
    if (more_nested) {
      out.elem_width = 64u;
      out.elem_signed = false;
      out.elem_four_state = false;
    } else {
      out.elem_width = elem_str ? 64u : std::max<uint32_t>(1u, elem_w);
      out.elem_signed = !elem_str && !elem_real && elem_sg;
      out.elem_four_state = !elem_str && !elem_real && elem_4s;
      out.elem_is_string = elem_str;
      out.elem_is_real = elem_real;
      out.elem_class_id = elem_cid;
      if (rt != nullptr) out.elem_rt = *rt;
    }
    return out;
  };

  auto fill_from_sig = [&](SignalId sid, const lang::ResolvedType* rt) {
    const ir::SimSignal& s = design_.signals[sid.Index()];
    std::span<const ir::ClassFieldDim> udims;
    if (const auto dit = design_.signal_unpacked_dims.find(sid.raw);
        dit != design_.signal_unpacked_dims.end()) {
      udims = dit->second;
    }
    return fill_from_dims_and_leaf(udims, s.hvl_elem_kind, s.hvl_elem_width, s.hvl_elem_signed,
                                   s.hvl_elem_four_state, s.hvl_elem_is_string, s.hvl_elem_is_real,
                                   s.class_id, rt);
  };

  auto fill_from_cls_field = [&](const ir::SimClassDef& cdef, const ir::ClassFieldMeta& fm) {
    const lang::ResolvedType* rt = nullptr;
    if (cdef.id.Index() < class_field_types_.size()) {
      if (const auto tit = class_field_types_[cdef.id.Index()].find(fm.name);
          tit != class_field_types_[cdef.id.Index()].end()) {
        rt = &tit->second;
      }
    }
    return fill_from_dims_and_leaf(fm.unpacked_dims, fm.hvl_elem_kind, fm.elem_width,
                                   fm.elem_signed, fm.four_state, fm.hvl_elem_is_string,
                                   fm.hvl_elem_is_real, fm.class_id, rt);
  };

  auto materialize_sim_array_row =
      [&](ArrayId aid, const lang::ResolvedType* rt) -> std::optional<Result<IndexedArrayReceiverInfo>> {
    const ir::SimArray& arr = design_.arrays[aid.Index()];
    if (depth + 1u != arr.dims.size()) return std::nullopt;
    const ir::ArrayDimInfo& inner_dim = arr.dims[depth];
    if (inner_dim.count == 0u || inner_dim.count > kMaxIndexedRowElems) return std::nullopt;
    const bool asc = (inner_dim.left <= inner_dim.right);
    const bool zero_based = (inner_dim.left == 0 && asc);
    const bool use_assoc = !zero_based;

    // Hoist dynamic prefix indices once so side-effecting expressions (`i++`) run strictly once.
    const bool can_hoist = (fb != nullptr && fb->slots != nullptr && !fb->assignment_forbidden);
    std::vector<std::optional<uint32_t>> prefix_slots(depth);
    std::vector<ir::IrExprPtr> prefix_assigns(depth);
    for (size_t d = 0u; d < depth; ++d) {
      if (can_hoist && !EvalStaticI64(*idxs[d], sidx.value_or(scopes_.size()), fb).has_value()) {
        auto raw = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
        if (!raw.has_value())
          return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(raw).error()));
        uint32_t slot = 0u;
        prefix_assigns[d] = MakeAssignToTempSlot(*fb, "$arr_m_idx",
                                                 MakeCastI64(std::move(*raw), loc), loc, slot);
        prefix_slots[d] = slot;
      }
    }

    ir::CollectionLitIrExpr clit;
    clit.kind = use_assoc ? ir::HvlKind::kAssocArray : ir::HvlKind::kDynArray;
    clit.elem_width = arr.elem_width;
    clit.elem_signed = arr.elem_signed;
    clit.elem_four_state = arr.elem_four_state;
    clit.elem_is_string = (arr.hvl_elem_kind == ir::HvlKind::kString);
    clit.elem_is_handle = IsGcTracedHvlKind(arr.hvl_elem_kind) && !clit.elem_is_string;
    if (use_assoc) {
      clit.key_width = 32u;
      clit.key_signed = true;
      clit.assoc_keys.reserve(inner_dim.count);
    }
    clit.elems.reserve(inner_dim.count);
    for (uint32_t k = 0u; k < inner_dim.count; ++k) {
      const int64_t sv_k =
          asc ? (inner_dim.left + static_cast<int64_t>(k))
              : (inner_dim.left - static_cast<int64_t>(k));
      std::vector<ir::IrExprPtr> ar_idxs;
      ar_idxs.reserve(arr.dims.size());
      for (size_t d = 0u; d < depth; ++d) {
        if (prefix_slots[d].has_value()) {
          if (k == 0u && prefix_assigns[d] != nullptr) {
            ar_idxs.push_back(std::move(prefix_assigns[d]));
          } else {
            ar_idxs.push_back(MakeTempSlotRead(*prefix_slots[d], loc));
          }
        } else {
          auto pe = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
          if (!pe.has_value())
            return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(pe).error()));
          ar_idxs.push_back(std::move(*pe));
        }
      }
      ar_idxs.push_back(MakeConstI64(sv_k, loc));
      if (use_assoc) clit.assoc_keys.push_back(sv_k);
      clit.elems.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ArrayReadExpr{.array = aid, .indices = std::move(ar_idxs)}, .loc = loc}));
    }

    IndexedArrayReceiverInfo out;
    out.collection_kind = clit.kind;
    out.is_assoc = use_assoc;
    out.elem_width = arr.elem_width;
    out.elem_signed = arr.elem_signed;
    out.elem_four_state = arr.elem_four_state;
    out.elem_is_string = clit.elem_is_string;
    out.elem_is_real = arr.elem_is_real;
    if (rt != nullptr) out.elem_rt = *rt;
    out.prebuilt_collection_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
    return Result<IndexedArrayReceiverInfo>(std::move(out));
  };

  auto check_acl = [&](const ir::SimClassDef& cdef, std::string_view m, bool via_this) {
    return require_write_acl ? CheckFieldWriteAccess(cdef, m, via_this, fb, loc)
                             : CheckFieldAccess(cdef, m, loc);
  };
  auto find_cls_rt = [&](ClassId start, const std::string& nm) -> const lang::ResolvedType* {
    for (ClassId w = start; w.IsValid() && w.Index() < class_field_types_.size();
         w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                  : ClassId::Invalid()) {
      if (const auto tit = class_field_types_[w.Index()].find(nm);
          tit != class_field_types_[w.Index()].end()) {
        return &tit->second;
      }
    }
    return nullptr;
  };
  if (const auto* id = std::get_if<lang::IdentExpr>(&root->node); id != nullptr) {
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    if (unqual && fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        const auto tit = fb->type_by_name.find(id->name);
        if (auto r = fill_from_dims_and_leaf(lm.unpacked_dims, lm.hvl_elem_kind, lm.hvl_elem_width,
                                             lm.hvl_elem_signed, lm.hvl_elem_four_state,
                                             lm.hvl_elem_is_string, lm.hvl_elem_is_real,
                                             lm.class_id,
                                             tit != fb->type_by_name.end() ? &tit->second : nullptr))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
        return std::nullopt;
      }
      if (const auto sait = fb->static_arrays.find(id->name); sait != fb->static_arrays.end()) {
        const auto tit = fb->static_types.find(id->name);
        return materialize_sim_array_row(sait->second,
                                         tit != fb->static_types.end() ? &tit->second : nullptr);
      }
      if (const auto ssit = fb->static_signals.find(id->name); ssit != fb->static_signals.end()) {
        const auto tit = fb->static_types.find(id->name);
        if (auto r = fill_from_sig(ssit->second,
                                   tit != fb->static_types.end() ? &tit->second : nullptr))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
        return std::nullopt;
      }
    }
    if (unqual && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        if (auto acc = check_acl(cdef, id->name, true); !acc.has_value())
          return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
        if (auto r = fill_from_cls_field(cdef, cdef.fields[fit->second]))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
        return std::nullopt;
      }
      if (const auto sfit = cdef.static_fields.find(id->name); sfit != cdef.static_fields.end()) {
        if (auto acc = check_acl(cdef, id->name, true); !acc.has_value())
          return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
        if (auto r = fill_from_sig(sfit->second, find_cls_rt(cdef.id, id->name)))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
        return std::nullopt;
      }
    }
    if (unqual && sidx.has_value()) {
      const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
      if (b.array.has_value()) return materialize_sim_array_row(*b.array, b.type);
      if (b.signal.has_value()) {
        if (auto r = fill_from_sig(*b.signal, b.type))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
        return std::nullopt;
      }
    }
    if (!unqual) {
      if (const auto ssid = LookupScopedStaticHvlSignal(*id, sidx); ssid.has_value()) {
        if (auto cs = CheckClassScope(*id, sidx, root->loc); !cs.has_value())
          return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(cs).error()));
        const lang::ResolvedType* field_rt = nullptr;
        if (const auto scid = ResolveScopedClassTarget(*id, sidx, root->loc);
            scid.has_value() && scid->Index() < design_.classes.size()) {
          if (auto acc = check_acl(design_.classes[scid->Index()], id->name, false);
              !acc.has_value())
            return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
          field_rt = find_cls_rt(*scid, id->name);
        }
        if (auto r = fill_from_sig(*ssid, field_rt))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
      }
    }
    if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto paid = LookupPackageArray(*id, sidx, fb); paid.has_value()) {
        const auto pit = pkg_array_elem_types_.find(paid->raw);
        return materialize_sim_array_row(
            *paid, pit != pkg_array_elem_types_.end() ? pit->second : nullptr);
      }
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, root->loc); psid.has_value()) {
        if (auto r = fill_from_sig(*psid, FindPkgSignalType(*psid)))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
      }
    }
  } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&root->node);
             bmem != nullptr && bmem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*bmem->base, sidx, fb);
    if (cdef == nullptr) cdef = InferClassDefOfExpr(*bmem->base, sidx, fb);
    if (cdef != nullptr) {
      const bool via_this = std::holds_alternative<lang::ThisExpr>(bmem->base->node);
      if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end()) {
        if (auto acc = check_acl(*cdef, bmem->member, via_this); !acc.has_value())
          return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
        if (auto r = fill_from_cls_field(*cdef, cdef->fields[fit->second]))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
      }
      if (const auto sfit = cdef->static_fields.find(bmem->member);
          sfit != cdef->static_fields.end()) {
        if (auto acc = check_acl(*cdef, bmem->member, via_this); !acc.has_value())
          return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
        if (auto r = fill_from_sig(sfit->second, find_cls_rt(cdef->id, bmem->member)))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
      }
    }
  }
  return std::nullopt;
}

std::optional<Result<Lowerer::IndexedArrayReceiverInfo>>
Lowerer::TryResolveStaticOrMemberArrayReceiver(const lang::Expr& base, std::optional<size_t> sidx,
                                               LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                               bool require_write_acl, SourceLoc loc) {
  auto find_cls_rt = [&](ClassId start, const std::string& nm) -> const lang::ResolvedType* {
    for (ClassId w = start; w.IsValid() && w.Index() < class_field_types_.size();
         w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                  : ClassId::Invalid()) {
      if (const auto tit = class_field_types_[w.Index()].find(nm);
          tit != class_field_types_[w.Index()].end()) {
        return &tit->second;
      }
    }
    return nullptr;
  };
  auto fill_sig = [&](SignalId sid, const lang::ResolvedType* rt)
      -> std::optional<IndexedArrayReceiverInfo> {
    if (!sid.IsValid() || sid.Index() >= design_.signals.size()) return std::nullopt;
    const ir::SimSignal& s = design_.signals[sid.Index()];
    if (s.hvl_kind != ir::HvlKind::kQueue && s.hvl_kind != ir::HvlKind::kDynArray &&
        s.hvl_kind != ir::HvlKind::kAssocArray) {
      return std::nullopt;
    }
    IndexedArrayReceiverInfo out;
    out.collection_kind = s.hvl_kind;
    out.is_assoc = (s.hvl_kind == ir::HvlKind::kAssocArray);
    out.elem_width = s.hvl_elem_is_string ? 64u : std::max<uint32_t>(1u, s.hvl_elem_width);
    out.elem_signed = !s.hvl_elem_is_string && !s.hvl_elem_is_real && s.hvl_elem_signed;
    out.elem_four_state = !s.hvl_elem_is_string && !s.hvl_elem_is_real && s.hvl_elem_four_state;
    out.elem_is_string = s.hvl_elem_is_string;
    out.elem_is_real = s.hvl_elem_is_real;
    out.index_is_string = s.hvl_key_is_string;
    out.elem_class_id = s.class_id;
    if (rt != nullptr) out.elem_rt = *rt;
    return out;
  };
  auto fill_field = [&](const ir::SimClassDef& cdef,
                        const ir::ClassFieldMeta& fm) -> std::optional<IndexedArrayReceiverInfo> {
    const ir::HvlKind hk =
        (fm.hvl_kind != ir::HvlKind::kNone)
            ? fm.hvl_kind
            : (fm.is_array ? ir::HvlKind::kDynArray : ir::HvlKind::kNone);
    if (hk != ir::HvlKind::kQueue && hk != ir::HvlKind::kDynArray &&
        hk != ir::HvlKind::kAssocArray) {
      return std::nullopt;
    }
    IndexedArrayReceiverInfo out;
    out.collection_kind = hk;
    out.is_assoc = (hk == ir::HvlKind::kAssocArray);
    out.elem_width = fm.hvl_elem_is_string ? 64u : std::max<uint32_t>(1u, fm.elem_width);
    out.elem_signed = !fm.hvl_elem_is_string && !fm.hvl_elem_is_real && fm.elem_signed;
    out.elem_four_state = !fm.hvl_elem_is_string && !fm.hvl_elem_is_real && fm.four_state;
    out.elem_is_string = fm.hvl_elem_is_string;
    out.elem_is_real = fm.hvl_elem_is_real;
    out.index_is_string = fm.hvl_key_is_string;
    out.elem_class_id = fm.class_id;
    if (const auto* rt = find_cls_rt(cdef.id, fm.name); rt != nullptr) out.elem_rt = *rt;
    return out;
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&base.node);
      id != nullptr && (!id->package_scope.empty() || !id->scope_chain.empty())) {
    if (const auto ssid = LookupScopedStaticHvlSignal(*id, sidx); ssid.has_value()) {
      if (auto cs = CheckClassScope(*id, sidx, base.loc); !cs.has_value())
        return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(cs).error()));
      const lang::ResolvedType* field_rt = nullptr;
      if (const auto scid = ResolveScopedClassTarget(*id, sidx, base.loc);
          scid.has_value() && scid->Index() < design_.classes.size()) {
        const auto& cdef = design_.classes[scid->Index()];
        Status acc = require_write_acl ? CheckFieldWriteAccess(cdef, id->name, false, fb, loc)
                                       : CheckFieldAccess(cdef, id->name, loc);
        if (!acc.has_value())
          return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
        field_rt = find_cls_rt(*scid, id->name);
      }
      if (auto r = fill_sig(*ssid, field_rt)) return Result<IndexedArrayReceiverInfo>(std::move(*r));
    }
    if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base.loc); psid.has_value()) {
        if (auto r = fill_sig(*psid, FindPkgSignalType(*psid)))
          return Result<IndexedArrayReceiverInfo>(std::move(*r));
      }
    }
    return std::nullopt;
  }
  if (const auto* bmem = std::get_if<lang::MemberExpr>(&base.node);
      bmem != nullptr && bmem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*bmem->base, sidx, fb);
    if (cdef == nullptr) cdef = InferClassDefOfExpr(*bmem->base, sidx, fb);
    if (cdef == nullptr) return std::nullopt;
    const bool via_this = std::holds_alternative<lang::ThisExpr>(bmem->base->node);
    if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end()) {
      Status acc = require_write_acl ? CheckFieldWriteAccess(*cdef, bmem->member, via_this, fb, loc)
                                     : CheckFieldAccess(*cdef, bmem->member, loc);
      if (!acc.has_value())
        return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
      if (auto r = fill_field(*cdef, cdef->fields[fit->second]))
        return Result<IndexedArrayReceiverInfo>(std::move(*r));
    }
    if (const auto sfit = cdef->static_fields.find(bmem->member);
        sfit != cdef->static_fields.end()) {
      Status acc = require_write_acl ? CheckFieldWriteAccess(*cdef, bmem->member, via_this, fb, loc)
                                     : CheckFieldAccess(*cdef, bmem->member, loc);
      if (!acc.has_value())
        return Result<IndexedArrayReceiverInfo>(std::unexpected(std::move(acc).error()));
      if (auto r = fill_sig(sfit->second, find_cls_rt(cdef->id, bmem->member)))
        return Result<IndexedArrayReceiverInfo>(std::move(*r));
    }
    return std::nullopt;
  }
  if (const auto* bix = std::get_if<lang::IndexExpr>(&base.node); bix != nullptr) {
    if (auto r = TryResolveIndexedArrayMethodReceiver(*bix, sidx, fb, pkg_ctx, loc,
                                                      require_write_acl)) {
      if (!r->has_value()) return r;
      if (require_write_acl && (**r).prebuilt_collection_expr != nullptr) return std::nullopt;
      return r;
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
