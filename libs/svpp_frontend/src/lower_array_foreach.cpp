/**
 * @file lower_array_foreach.cpp
 * @brief `foreach` loop lowering across fixed arrays, constant unpacked-array localparams,
 * HVL containers, associative arrays, class/struct chains, call/slice receivers, and packed
 * vectors (IEEE 1800-2023 §12.7.3).
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void AppendExplicitPackedBounds(const lang::ResolvedType* rt,
                                std::vector<std::pair<int64_t, int64_t>>& out);
void AppendStructFieldPackedBounds(const lang::ResolvedStructField& sf, size_t pskip,
                                   std::vector<std::pair<int64_t, int64_t>>& out);
SignalId PeelSliceSignal(const ir::IrExpr* cur_ir, size_t depth) noexcept;
bool CollectEnclosingLocalVars(const lang::Stmt* stmt, const lang::ForeachStmt* target,
                               std::vector<const lang::VarDecl*>& out);
bool IsQueueReturningArrayMethod(std::string_view name) noexcept;
ir::IrStmtPtr BuildFixedForeachFor(uint32_t slot, int64_t left, int64_t right,
                                   ir::IrStmtPtr inner_body, SourceLoc loc);
ir::IrStmtPtr BuildIndexForeachFor(uint32_t slot, ir::IrExprPtr coll_e, ir::IrStmtPtr inner_body,
                                   SourceLoc loc);
ir::IrExprPtr BuildAssocForeachIterCall(ir::IrExprPtr coll, std::string method, uint32_t slot,
                                        uint32_t w, bool sgn, ir::HvlKind hk, ClassId cid,
                                        SourceLoc loc);
void PatchNestedHvlReadKinds(ir::IrExpr* expr, const std::vector<ir::HvlKind>& peeled_kinds,
                             ir::HvlKind target_elem_kind) noexcept;
ir::IrStmtPtr WrapAssocForeachStmt(ir::IrExprPtr first_call, ir::IrExprPtr next_call,
                                   ir::IrStmtPtr body, SourceLoc loc);
ir::IrStmtPtr BuildForeachCacheBlock(uint32_t cache_slot, ir::HvlKind cache_hk,
                                     ir::IrExprPtr arr_e, ir::IrStmtPtr loop_body, SourceLoc loc);

namespace {

struct ForeachDimSpec {
  ir::HvlKind kind = ir::HvlKind::kNone;
  bool has_fixed_bounds = false;
  int64_t left = 0, right = 0;
  bool key_is_string = false;
  uint32_t key_width = 0u;
  bool key_signed = true;
  ClassId key_class_id = ClassId::Invalid();
  std::optional<uint32_t> key_enum_id;
};

struct ForeachReceiver {
  bool resolved = false, leaf_is_string = false, needs_temp_cache = false;
  std::vector<ForeachDimSpec> udims;
  std::vector<ir::HvlKind> peeled_kinds;
  const lang::ResolvedType* leaf_rt = nullptr;
  const lang::ResolvedStructField* leaf_sf = nullptr;
  const ir::SimClassDef* leaf_cls = nullptr;
  uint32_t leaf_width = 0u, leaf_packed_count = 0u;
  int32_t leaf_msb = 0, leaf_lsb = 0;
  size_t packed_skip = 0u;
};

void PushFallbackHvlUdims(std::vector<ForeachDimSpec>& dst, ir::HvlKind hk, uint32_t sz, int64_t lo,
                          bool desc, bool kstr, uint32_t kw, bool ksgn, ClassId kcid,
                          std::optional<uint32_t> keid, ir::HvlKind elem_hk) {
  if (hk == ir::HvlKind::kNone || hk == ir::HvlKind::kString || IsScalarHandleHvlKind(hk))
    return;
  ForeachDimSpec ds{hk, false, 0, 0, kstr, kw, ksgn, kcid, keid};
  if (hk == ir::HvlKind::kDynArray && sz > 0u) {
    const int64_t hi = lo + static_cast<int64_t>(sz) - 1;
    ds.has_fixed_bounds = true, ds.left = desc ? hi : lo, ds.right = desc ? lo : hi;
  }
  dst.push_back(std::move(ds));
  if (IsContainerHvlKind(elem_hk) && elem_hk != ir::HvlKind::kString)
    dst.push_back({.kind = elem_hk});
}

template <typename MetaT>
void PushMetaHvlUdims(std::vector<ForeachDimSpec>& dst, const MetaT& m) {
  PushFallbackHvlUdims(dst, m.hvl_kind, m.fixed_array_size, m.fixed_array_lo,
                       m.fixed_array_descending, m.hvl_key_is_string, m.hvl_key_width,
                       m.hvl_key_signed, m.hvl_key_class_id, m.hvl_key_enum_id, m.hvl_elem_kind);
}

void FinalizeForeachDimSpecs(const ForeachReceiver& r, std::vector<ForeachDimSpec>& out) {
  auto push_packed = [&](const lang::ResolvedType* rt, size_t skip) {
    std::vector<std::pair<int64_t, int64_t>> pb;
    AppendExplicitPackedBounds(rt, pb);
    for (size_t p = skip; p < pb.size(); ++p)
      out.push_back({.kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = pb[p].first, .right = pb[p].second});
  };
  out.insert(out.end(), r.udims.begin(), r.udims.end());
  if (r.leaf_is_string && r.packed_skip == 0u) {
    out.push_back({.kind = ir::HvlKind::kString});
  } else if (r.leaf_sf) {
    std::vector<std::pair<int64_t, int64_t>> sb;
    AppendStructFieldPackedBounds(*r.leaf_sf, r.packed_skip, sb);
    for (const auto& [l, ri] : sb)
      out.push_back({.kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = l, .right = ri});
  } else if (r.leaf_packed_count > 0u) {
    if (r.leaf_rt && !r.leaf_rt->packed_dims.empty())
      push_packed(r.leaf_rt, r.packed_skip);
    else if (r.packed_skip == 0u)
      out.push_back({.kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = r.leaf_msb, .right = r.leaf_lsb});
  } else if (r.leaf_rt) {
    push_packed(r.leaf_rt, r.packed_skip);
  } else if (r.udims.empty() && r.packed_skip == 0u &&
             (r.leaf_width > 1u || r.leaf_msb != 0 || r.leaf_lsb != 0)) {
    out.push_back({.kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = r.leaf_msb, .right = r.leaf_lsb});
  }
}

}  // namespace

Result<ir::IrStmtPtr> Lowerer::LowerForeachStmt(const lang::ForeachStmt& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (node.array_expr == nullptr || node.loop_vars.empty() || fb == nullptr)
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
  SVPP_RETURN_IF_ERROR(ValidateForeachTargetDims(node, sidx, fb, pkg_ctx, loc));
  size_t effective_ndims = node.loop_vars.size();
  while (effective_ndims > 0u && node.loop_vars[effective_ndims - 1u].empty())
    --effective_ndims;

  struct FrameScopeGuard {
    LocalFrameBuilder* fb;
    decltype(fb->slot_by_name) slots;
    decltype(fb->type_by_name) types;
    bool active = true;
    void Restore() { if (active) fb->slot_by_name = std::move(slots), fb->type_by_name = std::move(types), active = false; }
    ~FrameScopeGuard() { Restore(); }
  } frame_guard{fb, fb->slot_by_name, fb->type_by_name};

  lang::ResolvedType int_rt;
  int_rt.kind = lang::BaseTypeKind::kInt, int_rt.width = 32, int_rt.is_signed = true;

  auto cls_by_id = [&](ClassId cid) -> const ir::SimClassDef* {
    return (cid.IsValid() && cid.Index() < design_.classes.size()) ? &design_.classes[cid.Index()]
                                                                   : nullptr;
  };
  auto push_assoc_aki = [](std::vector<ForeachDimSpec>& dst,
                           const std::optional<AssocKeyInfo>& aki) {
    dst.push_back({ir::HvlKind::kAssocArray, false, 0, 0, aki && aki->is_string,
                   aki ? aki->key_width : 0u, !aki || aki->key_signed,
                   aki ? aki->key_class_id : ClassId::Invalid(),
                   aki ? aki->key_enum_id : std::nullopt});
  };
  auto push_resolved_udim = [&](std::vector<ForeachDimSpec>& dst,
                                const lang::ResolvedUnpackedDim& rd) {
    if (rd.kind == lang::RangeDim::Kind::kQueue) dst.push_back({.kind = ir::HvlKind::kQueue});
    else if (rd.kind == lang::RangeDim::Kind::kDynamic) dst.push_back({.kind = ir::HvlKind::kDynArray});
    else if (rd.kind == lang::RangeDim::Kind::kAssociative) {
      lang::RangeDim tmp;
      tmp.kind = lang::RangeDim::Kind::kAssociative, tmp.assoc_key_type = rd.assoc_key_type;
      push_assoc_aki(dst, TryResolveAssocKeyDim(tmp, sidx));
    } else
      dst.push_back({.kind = ir::HvlKind::kDynArray, .has_fixed_bounds = rd.count > 0u, .left = rd.left, .right = rd.right});
  };
  auto push_ast_udim = [&](std::vector<ForeachDimSpec>& dst, const lang::RangeDim& ud,
                           std::optional<size_t> dim_sidx) {
    if (ud.kind == lang::RangeDim::Kind::kQueue) dst.push_back({.kind = ir::HvlKind::kQueue});
    else if (ud.kind == lang::RangeDim::Kind::kDynamic) dst.push_back({.kind = ir::HvlKind::kDynArray});
    else if (const auto aki = TryResolveAssocKeyDim(ud, dim_sidx)) push_assoc_aki(dst, aki);
    else {
      ForeachDimSpec ds{.kind = ir::HvlKind::kDynArray};
      const size_t sc = dim_sidx.value_or(scopes_.size());
      if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb) {
        if (const auto sz = EvalStaticI64(*ud.msb, sc, fb); sz && *sz > 0)
          ds.has_fixed_bounds = true, ds.left = 0, ds.right = *sz - 1;
      } else if (ud.msb && ud.lsb) {
        const auto hi = EvalStaticI64(*ud.msb, sc, fb), lo = EvalStaticI64(*ud.lsb, sc, fb);
        if (hi && lo) ds.has_fixed_bounds = true, ds.left = *hi, ds.right = *lo;
      }
      dst.push_back(std::move(ds));
    }
  };
  auto push_ast_and_td_udims = [&](std::vector<ForeachDimSpec>& dst,
                                   const lang::CompactVector<lang::RangeDim>* vdims,
                                   const lang::DataType* vdt, const lang::ResolvedType* rt,
                                   std::optional<size_t> dim_sidx) -> bool {
    const auto* td_ast = vdt ? LookupTypedefUnpackedDims(*vdt, dim_sidx) : nullptr;
    const size_t nv = vdims ? vdims->size() : 0u, nta = td_ast ? td_ast->size() : 0u;
    const bool use_rt = (rt && rt->unpacked_dims.size() > nta);
    const size_t nt = use_rt ? rt->unpacked_dims.size() : nta;
    if (nv + nt == 0u) return false;
    for (size_t d = 0u; d < nv; ++d) push_ast_udim(dst, (*vdims)[d], dim_sidx);
    for (size_t d = 0u; d < nt; ++d)
      use_rt ? push_resolved_udim(dst, rt->unpacked_dims[d])
             : push_ast_udim(dst, (*td_ast)[d], dim_sidx);
    return true;
  };
  auto find_local_decl = [&](std::string_view vname,
                             const lang::CompactVector<lang::RangeDim>*& out_dims,
                             const lang::DataType*& out_dt) {
    std::vector<const lang::VarDecl*> found;
    auto scan_found = [&]() {
      for (auto it = found.rbegin(); it != found.rend(); ++it)
        if ((*it)->name == vname) { out_dims = &(*it)->unpacked_dims, out_dt = &(*it)->type; return true; }
      return false;
    };
    if (fb->subprogram != nullptr) {
      for (const auto& st : fb->subprogram->body)
        if (CollectEnclosingLocalVars(st.get(), &node, found)) break;
      if (scan_found()) return;
      for (const auto& lv : fb->subprogram->local_vars)
        if (lv.name == vname) { out_dims = &lv.unpacked_dims, out_dt = &lv.type; return; }
      for (const auto& arg : fb->subprogram->args)
        if (arg.name == vname) { out_dims = &arg.unpacked_dims, out_dt = &arg.type; return; }
    } else if (sidx && scopes_[*sidx].elab) {
      for (const auto* proc : scopes_[*sidx].elab->Processes())
        if (proc && CollectEnclosingLocalVars(proc->body.get(), &node, found)) break;
      scan_found();
    }
  };
  auto recv_from_sim_array = [&](ArrayId aid, const lang::ResolvedType* elem_rt) -> ForeachReceiver {
    const ir::SimArray& sa = design_.arrays[aid.Index()];
    if (elem_rt == nullptr)
      elem_rt = FindArrayElemType(aid);
    ForeachReceiver r{.resolved = true, .leaf_rt = elem_rt};
    for (const auto& d : sa.dims)
      r.udims.push_back(
          {.kind = ir::HvlKind::kDynArray, .has_fixed_bounds = true, .left = d.left, .right = d.right});
    r.leaf_is_string = (sa.hvl_elem_kind == ir::HvlKind::kString) ||
                       (elem_rt && elem_rt->kind == lang::BaseTypeKind::kString);
    if (sa.hvl_elem_kind == ir::HvlKind::kClassObject)
      if (const auto ecid = ResolveArrayElemClassId(aid, elem_rt, sidx))
        r.leaf_cls = cls_by_id(*ecid);
    return r;
  };
  auto recv_from_field = [&](const ir::SimClassDef& owner,
                             const ir::ClassFieldMeta& fm) -> ForeachReceiver {
    ForeachReceiver r{.resolved = true};
    for (ClassId w = owner.id; w.IsValid() && w.Index() < class_field_types_.size();
         w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                  : ClassId::Invalid()) {
      if (const auto tit = class_field_types_[w.Index()].find(fm.name);
          tit != class_field_types_[w.Index()].end()) {
        r.leaf_rt = &tit->second;
        break;
      }
    }
    r.leaf_cls = cls_by_id(fm.class_id);
    r.leaf_is_string = fm.hvl_elem_is_string || (fm.hvl_kind == ir::HvlKind::kString);
    r.leaf_packed_count = fm.packed_dim_count, r.leaf_msb = fm.elem_msb, r.leaf_lsb = fm.elem_lsb;
    if (!fm.unpacked_dims.empty()) {
      for (const auto& fd : fm.unpacked_dims)
        PushFallbackHvlUdims(r.udims, fd.kind, fd.fixed_size, fd.fixed_lo, fd.fixed_descending,
                             fd.key_is_string, fd.key_width, fd.key_signed, fd.key_class_id,
                             fd.key_enum_id, ir::HvlKind::kNone);
    } else if (fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
               fm.hvl_kind == ir::HvlKind::kDynArray || fm.hvl_kind == ir::HvlKind::kAssocArray) {
      PushFallbackHvlUdims(r.udims, fm.is_array ? ir::HvlKind::kDynArray : fm.hvl_kind,
                           fm.fixed_array_size, fm.fixed_array_lo, fm.fixed_array_descending,
                           fm.hvl_key_is_string, fm.hvl_key_width, fm.hvl_key_signed,
                           fm.hvl_key_class_id, fm.hvl_key_enum_id, fm.hvl_elem_kind);
    }
    return r;
  };
  auto recv_from_sf = [&](const lang::ResolvedStructField& lf) -> ForeachReceiver {
    ForeachReceiver r{.resolved = true, .leaf_is_string = lf.is_string, .leaf_sf = &lf};
    for (const auto& rd : lf.unpacked_dims)
      push_resolved_udim(r.udims, rd);
    return r;
  };
  auto recv_from_sig = [&](SignalId sid, const lang::ResolvedType* srt,
                           const lang::CompactVector<lang::RangeDim>* ast_dims = nullptr,
                           const lang::DataType* ast_dt = nullptr,
                           std::optional<size_t> dim_sidx = std::nullopt) -> ForeachReceiver {
    const ir::SimSignal& s = design_.signals[sid.Index()];
    ForeachReceiver r{.resolved = true,
                      .leaf_is_string = s.hvl_elem_is_string || (s.hvl_kind == ir::HvlKind::kString) ||
                                        (srt && srt->kind == lang::BaseTypeKind::kString),
                      .leaf_rt = srt,
                      .leaf_cls = cls_by_id(s.class_id),
                      .leaf_width = s.width,
                      .leaf_msb = s.msb,
                      .leaf_lsb = s.lsb};
    if (!push_ast_and_td_udims(r.udims, ast_dims, ast_dt, srt, dim_sidx) &&
        s.hvl_kind != ir::HvlKind::kNone)
      PushMetaHvlUdims(r.udims, s);
    return r;
  };
  auto recv_from_cls_static = [&](ClassId start, const std::string& nm) -> ForeachReceiver {
    for (ClassId w = start; w.IsValid() && w.Index() < design_.classes.size();
         w = design_.classes[w.Index()].base_class) {
      const auto& wc = design_.classes[w.Index()];
      if (const auto sfit = wc.static_fields.find(nm); sfit != wc.static_fields.end()) {
        const lang::CompactVector<lang::RangeDim>* fdims = nullptr;
        const lang::DataType* fdt = nullptr;
        if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()])
          for (const auto& f : class_ast_by_id_[w.Index()]->fields)
            if (f.name == nm) { fdims = &f.unpacked_dims, fdt = &f.type; break; }
        const lang::ResolvedType* frt = FindSignalType(sfit->second);
        if (!frt && w.Index() < class_field_types_.size())
          if (const auto tit = class_field_types_[w.Index()].find(nm);
              tit != class_field_types_[w.Index()].end())
            frt = &tit->second;
        return recv_from_sig(sfit->second, frt, fdims, fdt, sidx);
      }
    }
    return {};
  };
  auto recv_from_sub_return = [&](uint32_t sub_id) -> ForeachReceiver {
    if (sub_id >= design_.subprograms.size())
      return {};
    const auto& sub = design_.subprograms[sub_id];
    if (sub.returns_void || sub.return_slot >= sub.locals.size())
      return {};
    const auto& rm = sub.locals[sub.return_slot];
    ForeachReceiver r{.resolved = true,
                      .leaf_is_string = rm.hvl_elem_is_string || (rm.hvl_kind == ir::HvlKind::kString),
                      .needs_temp_cache = true,
                      .leaf_cls = cls_by_id(rm.class_id),
                      .leaf_width = rm.width,
                      .leaf_msb = static_cast<int32_t>(rm.width) - 1};
    bool pushed = false;
    for (const auto& ps : pending_subprograms_) {
      if (ps.id == sub_id && ps.decl != nullptr) {
        const ScopedPkgCtx pg(current_pkg_ctx_, !ps.pkg_name.empty() ? ps.pkg_name : current_pkg_ctx_);
        const ScopedClassCtx cg(current_class_, ps.owner_class.IsValid() ? ps.owner_class : current_class_);
        r.leaf_rt = &owned_types_.emplace_back(ResolveDataTypeFull(ps.decl->return_type, ps.scope_idx));
        pushed = push_ast_and_td_udims(r.udims, nullptr, &ps.decl->return_type, r.leaf_rt, ps.scope_idx);
        r.leaf_is_string = r.leaf_is_string || (r.leaf_rt->kind == lang::BaseTypeKind::kString);
        break;
      }
    }
    if (!pushed && rm.hvl_kind != ir::HvlKind::kNone)
      PushMetaHvlUdims(r.udims, rm);
    return r;
  };
  auto lookup_cls_member = [&](const ir::SimClassDef& cdef, const std::string& nm) -> ForeachReceiver {
    if (const auto fit = cdef.field_index.find(nm); fit != cdef.field_index.end())
      return recv_from_field(cdef, cdef.fields[fit->second]);
    return recv_from_cls_static(cdef.id, nm);
  };

  auto lookup_cls_method = [&](const ir::SimClassDef& cdef, const std::string& nm) -> ForeachReceiver {
    if (const auto vit = cdef.vtable.find(nm); vit != cdef.vtable.end())
      return recv_from_sub_return(vit->second);
    if (const auto smit = cdef.static_methods.find(nm); smit != cdef.static_methods.end())
      return recv_from_sub_return(smit->second);
    return {};
  };

  auto peel = [&](auto&& self, const lang::Expr* e, uint32_t depth) -> ForeachReceiver {
    if (!e || depth > 48u) return {};
    if (std::holds_alternative<lang::ThisExpr>(e->node))
      return {.resolved = current_class_.IsValid(), .leaf_cls = cls_by_id(current_class_)};
    if (std::holds_alternative<lang::SuperExpr>(e->node))
      return {.resolved = current_class_.IsValid(),
              .leaf_cls = current_class_.IsValid()
                              ? cls_by_id(design_.classes[current_class_.Index()].base_class)
                              : nullptr};
    if (const auto* ix = std::get_if<lang::IndexExpr>(&e->node)) {
      ForeachReceiver r = self(self, ix->base.get(), depth + 1u);
      if (!r.resolved) {
        const auto* c = ResolveExprClassDef(*e, sidx, fb);
        if (!c) c = InferClassDefOfExpr(*e, sidx, fb);
        return c ? ForeachReceiver{.resolved = true, .leaf_cls = c} : ForeachReceiver{};
      }
      if (!r.udims.empty()) {
        r.peeled_kinds.push_back(r.udims[0].kind);
        r.udims.erase(r.udims.begin());
      } else if (r.leaf_is_string) {
        r.leaf_is_string = false, r.leaf_rt = nullptr, r.leaf_sf = nullptr, r.leaf_cls = nullptr;
        r.leaf_width = 8u, r.leaf_packed_count = 0u;
      } else {
        ++r.packed_skip, r.leaf_cls = nullptr;
      }
      return r;
    }
    if (const auto* sl = std::get_if<lang::SliceExpr>(&e->node)) {
      ForeachReceiver r = self(self, sl->base.get(), depth + 1u);
      if (r.resolved && !r.udims.empty() &&
          (r.udims[0].kind == ir::HvlKind::kQueue || r.udims[0].kind == ir::HvlKind::kDynArray)) {
        r.udims[0].has_fixed_bounds = false, r.needs_temp_cache = true;
        return r;
      }
      return {};
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&e->node); mem && mem->base) {
      ForeachReceiver b = self(self, mem->base.get(), depth + 1u);
      if (b.resolved && b.udims.empty()) {
        if (b.leaf_cls) {
          if (ForeachReceiver m = lookup_cls_member(*b.leaf_cls, mem->member); m.resolved) {
            m.needs_temp_cache = m.needs_temp_cache || b.needs_temp_cache;
            return m;
          }
        }
        const auto* flds = (b.leaf_sf && !b.leaf_sf->sub_fields.empty())
                               ? &b.leaf_sf->sub_fields
                               : ((b.leaf_rt && !b.leaf_rt->struct_fields.empty())
                                      ? &b.leaf_rt->struct_fields
                                      : nullptr);
        if (flds)
          for (const auto& sf : *flds)
            if (sf.name == mem->member) {
              ForeachReceiver m = recv_from_sf(sf);
              m.needs_temp_cache = b.needs_temp_cache;
              return m;
            }
      }
      const auto* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
      if (!cdef) cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
      if (cdef)
        if (ForeachReceiver m = lookup_cls_member(*cdef, mem->member); m.resolved) return m;
      if (const auto ch = TryResolveStructMemberChain(*e, sidx, fb); ch && ch->leaf_field)
        return recv_from_sf(*ch->leaf_field);
      if (const ScopeBinding hb = ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb);
          hb.array)
        return recv_from_sim_array(*hb.array, hb.type);
      else if (hb.signal)
        return recv_from_sig(*hb.signal, hb.type ? hb.type : FindSignalType(*hb.signal));
      if (auto info = TryResolveUninstantiatedIfaceMember(*mem->base, mem->member, sidx, fb)) {
        const auto* lrt = &owned_types_.emplace_back(std::move(info->leaf_rt));
        ForeachReceiver r{.resolved = true, .leaf_is_string = info->is_string, .leaf_rt = lrt,
                          .leaf_width = lrt->width, .leaf_msb = lrt->msb, .leaf_lsb = lrt->lsb};
        for (const auto& rd : info->udims) push_resolved_udim(r.udims, rd);
        return r;
      }
      return {};
    }
    if (const auto* call = std::get_if<lang::CallExpr>(&e->node); call && call->callee) {
      if (const auto* cm = std::get_if<lang::MemberExpr>(&call->callee->node); cm && cm->base) {
        if (IsQueueReturningArrayMethod(cm->member)) {
          ForeachReceiver r;
          if (!cm->member.ends_with("_index")) {
            r = self(self, cm->base.get(), depth + 1u);
            if (!r.udims.empty()) r.udims.erase(r.udims.begin());
            r.peeled_kinds.clear();
          }
          r.resolved = r.needs_temp_cache = true, r.udims.insert(r.udims.begin(), {.kind = ir::HvlKind::kQueue});
          return r;
        }
        ForeachReceiver b = self(self, cm->base.get(), depth + 1u);
        const auto* bc = (b.resolved && b.udims.empty()) ? b.leaf_cls : nullptr;
        if (!bc) bc = ResolveExprClassDef(*cm->base, sidx, fb);
        if (bc) return lookup_cls_method(*bc, cm->member);
      } else if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node)) {
        if (!cid->scope_chain.empty() || !cid->package_scope.empty()) {
          if (const auto sm = TryResolveScopedClassMethod(*cid, sidx, call->callee->loc))
            return recv_from_sub_return(*sm);
          if (!cid->package_scope.empty() && pkg_subprograms_.contains(cid->package_scope) &&
              pkg_subprograms_.at(cid->package_scope).contains(cid->name))
            return recv_from_sub_return(pkg_subprograms_.at(cid->package_scope).at(cid->name));
        } else {
          if (const auto lsub = TryResolveLocalImportSubprogram(cid->name, fb))
            return recv_from_sub_return(*lsub);
          if (current_class_.IsValid())
            if (ForeachReceiver m = lookup_cls_method(design_.classes[current_class_.Index()], cid->name);
                m.resolved)
              return m;
          if (sidx && scopes_[*sidx].scope_id.IsValid())
            if (const auto& subs = design_.scopes[scopes_[*sidx].scope_id.Index()].subprograms;
                subs.contains(cid->name))
              return recv_from_sub_return(subs.at(cid->name));
          if (!pkg_ctx.empty() && pkg_subprograms_.contains(pkg_ctx) &&
              pkg_subprograms_.at(pkg_ctx).contains(cid->name))
            return recv_from_sub_return(pkg_subprograms_.at(pkg_ctx).at(cid->name));
          if (const auto uit = unit_subprograms_.find(cid->name); uit != unit_subprograms_.end())
            return recv_from_sub_return(uit->second);
        }
      }
      return {};
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&e->node)) {
      const bool unqual = id->scope_chain.empty() && id->package_scope.empty();
      if (!unqual)
        if (const auto cid = ResolveScopedClassTarget(*id, sidx))
          if (ForeachReceiver r = recv_from_cls_static(*cid, id->name); r.resolved)
            return r;
      if (unqual) {
        if (const auto lit = fb->slot_by_name.find(id->name);
            lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
          const auto& lm = (*fb->slots)[lit->second];
          const auto tit = fb->type_by_name.find(id->name);
          const auto* lrt = (tit != fb->type_by_name.end()) ? &tit->second : nullptr;
          const lang::CompactVector<lang::RangeDim>* vdims = nullptr;
          const lang::DataType* vdt = nullptr;
          find_local_decl(id->name, vdims, vdt);
          ForeachReceiver r{.resolved = true,
                            .leaf_is_string = lm.hvl_elem_is_string ||
                                              (lm.hvl_kind == ir::HvlKind::kString) ||
                                              (lrt && lrt->kind == lang::BaseTypeKind::kString),
                            .leaf_rt = lrt,
                            .leaf_cls = cls_by_id(lm.class_id),
                            .leaf_width = lm.width,
                            .leaf_msb = static_cast<int32_t>(lm.width) - 1};
          if (!push_ast_and_td_udims(r.udims, vdims, vdt, lrt, sidx) &&
              lm.hvl_kind != ir::HvlKind::kNone)
            PushMetaHvlUdims(r.udims, lm);
          return r;
        }
        if (const auto sait = fb->static_arrays.find(id->name); sait != fb->static_arrays.end()) {
          const auto tit = fb->static_types.find(id->name);
          return recv_from_sim_array(sait->second,
                                     tit != fb->static_types.end() ? &tit->second : nullptr);
        }
        if (const auto stit = fb->static_signals.find(id->name);
            stit != fb->static_signals.end() && stit->second.Index() < design_.signals.size()) {
          const auto tit = fb->static_types.find(id->name);
          const lang::CompactVector<lang::RangeDim>* vdims = nullptr;
          const lang::DataType* vdt = nullptr;
          find_local_decl(id->name, vdims, vdt);
          return recv_from_sig(stit->second, tit != fb->static_types.end() ? &tit->second : nullptr,
                               vdims, vdt, sidx);
        }
        if (current_class_.IsValid() && current_class_.Index() < design_.classes.size())
          if (ForeachReceiver m = lookup_cls_member(design_.classes[current_class_.Index()], id->name);
              m.resolved)
            return m;
        if (sidx) {
          if (const auto aid = LookupFrameArray(*sidx, id->name, fb))
            return recv_from_sim_array(*aid, LookupScopeArrayElemType(*sidx, id->name));
          if (const auto sig = LookupScopeSignal(*sidx, id->name)) {
            const auto& s = design_.signals[sig->Index()];
            const lang::ElaboratedSignal* es_ptr = nullptr;
            if (scopes_[*sidx].elab)
              for (const auto& es : scopes_[*sidx].elab->Signals())
                if (es.name == s.name) {
                  es_ptr = &es;
                  break;
                }
            const auto* srt = es_ptr ? &es_ptr->type : LookupScopeSignalType(*sidx, id->name);
            if (es_ptr && (!es_ptr->unpacked_dims.empty() || !es_ptr->type.unpacked_dims.empty())) {
              ForeachReceiver r{.resolved = true,
                                .leaf_is_string = s.hvl_elem_is_string ||
                                                  (srt && srt->kind == lang::BaseTypeKind::kString),
                                .leaf_rt = srt,
                                .leaf_cls = cls_by_id(s.class_id),
                                .leaf_width = s.width,
                                .leaf_msb = s.msb,
                                .leaf_lsb = s.lsb};
              for (const auto& rd : es_ptr->unpacked_dims) push_resolved_udim(r.udims, rd);
              for (const auto& rd : es_ptr->type.unpacked_dims) push_resolved_udim(r.udims, rd);
              return r;
            }
            return recv_from_sig(*sig, srt);
          }
        }
      }
      if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
        if (const auto paid = LookupPackageArray(*id, sidx, fb)) {
          const auto pit = pkg_array_elem_types_.find(paid->raw);
          return recv_from_sim_array(*paid, pit != pkg_array_elem_types_.end() ? pit->second : nullptr);
        }
        if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, e->loc)) {
          const lang::CompactVector<lang::RangeDim>* pdims = nullptr;
          const lang::DataType* pdt = nullptr;
          if (const auto pvit = pkg_var_ast_types_.find(psid->raw); pvit != pkg_var_ast_types_.end()) {
            pdt = pvit->second.first;
            if (const auto pdit = elab_.packages.find(pvit->second.second);
                pdit != elab_.packages.end() && pdit->second)
              for (const auto& it : pdit->second->items)
                if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd && vd->name == id->name) {
                  pdims = &vd->unpacked_dims;
                  break;
                }
          }
          return recv_from_sig(*psid, FindPkgSignalType(*psid), pdims, pdt, std::nullopt);
        }
      }
      std::vector<std::pair<int64_t, int64_t>> bounds;
      if (TryResolveConstArrayForeachDims(*id, sidx, fb, pkg_ctx, bounds)) {
        ForeachReceiver r{.resolved = true};
        for (const auto& [l, ri] : bounds)
          r.udims.push_back(
              {.kind = ir::HvlKind::kDynArray, .has_fixed_bounds = true, .left = l, .right = ri});
        return r;
      }
    }
    return {};
  };

  ForeachReceiver recv = peel(peel, node.array_expr.get(), 0u);
  std::vector<ForeachDimSpec> dim_specs;
  if (recv.resolved)
    FinalizeForeachDimSpecs(recv, dim_specs);

  auto all_fixed_iter = [&]() {
    if (dim_specs.size() < node.loop_vars.size()) return false;
    for (size_t d = 0u; d < effective_ndims; ++d)
      if (!dim_specs[d].has_fixed_bounds) return false;
    return true;
  };
  ir::IrExprPtr arr_e;
  if (!(recv.resolved && all_fixed_iter())) {
    SVPP_ASSIGN_OR_RETURN(arr_e, LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
  }
  if (!recv.resolved && arr_e) {
    if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&arr_e->node);
        ar && ar->array.IsValid() && ar->array.Index() < design_.arrays.size()) {
      ForeachReceiver fr = recv_from_sim_array(ar->array, nullptr);
      for (size_t k = 0u; k < ar->indices.size() && !fr.udims.empty(); ++k)
        fr.udims.erase(fr.udims.begin());
      FinalizeForeachDimSpecs(fr, dim_specs);
    } else if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&arr_e->node)) {
      ForeachReceiver fr = recv_from_sub_return(fc->subprogram_id);
      recv.needs_temp_cache = fr.needs_temp_cache;
      if (fr.resolved)
        FinalizeForeachDimSpecs(fr, dim_specs);
    } else if (const auto* am = std::get_if<ir::ArrayMethodIrExpr>(&arr_e->node);
               am && am->kind != ir::ArrayMethodKind::kSum && am->kind != ir::ArrayMethodKind::kProduct &&
               am->kind != ir::ArrayMethodKind::kAnd && am->kind != ir::ArrayMethodKind::kOr &&
               am->kind != ir::ArrayMethodKind::kXor) {
      recv.needs_temp_cache = true, dim_specs.push_back({.kind = ir::HvlKind::kQueue});
    } else if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(arr_e->node);
               mc && mc->method == "__slice") {
      ir::HvlKind sk = ir::HvlKind::kQueue;
      if (const auto* r = mc->receiver.get()) {
        const auto* sr = std::get_if<ir::SignalReadExpr>(&r->node);
        const auto* lr = std::get_if<ir::LocalReadExpr>(&r->node);
        const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&r->node);
        if ((sr && sr->signal.IsValid() && sr->signal.Index() < design_.signals.size() &&
             design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kDynArray) ||
            (lr && lr->slot < fb->slots->size() && (*fb->slots)[lr->slot].hvl_kind == ir::HvlKind::kDynArray) ||
            (hi && hi->elem_kind == ir::HvlKind::kDynArray))
          sk = ir::HvlKind::kDynArray;
      }
      recv.needs_temp_cache = true, dim_specs.push_back({.kind = sk});
    } else if (const auto assoc = TryResolveAssocArrayExpr(*node.array_expr, sidx, fb, pkg_ctx)) {
      PushFallbackHvlUdims(dim_specs, ir::HvlKind::kAssocArray, 0u, 0, false, assoc->is_string,
                           assoc->key_width, assoc->key_signed, assoc->key_class_id,
                           assoc->key_enum_id, assoc->elem_kind);
    } else if (const auto* sr = std::get_if<ir::SignalReadExpr>(&arr_e->node);
               sr && sr->signal.IsValid() && sr->signal.Index() < design_.signals.size()) {
      FinalizeForeachDimSpecs(recv_from_sig(sr->signal, FindSignalType(sr->signal)), dim_specs);
    } else if (const auto* sl_ir = std::get_if<ir::SliceIrExpr>(&arr_e->node)) {
      if (sl_ir->is_string) {
        dim_specs.push_back({.kind = ir::HvlKind::kString});
      } else {
        size_t pdepth = 0u;
        for (const lang::Expr* cur = node.array_expr.get();
             cur && std::holds_alternative<lang::IndexExpr>(cur->node); ++pdepth)
          cur = std::get<lang::IndexExpr>(cur->node).base.get();
        const SignalId bsig =
            (pdepth > 0u) ? PeelSliceSignal(arr_e.get(), pdepth) : SignalId::Invalid();
        const auto* bsrt = bsig.IsValid() ? FindSignalType(bsig) : nullptr;
        if (bsrt && bsrt->packed_dims.size() > pdepth)
          FinalizeForeachDimSpecs({.resolved = true, .leaf_rt = bsrt, .packed_skip = pdepth},
                                  dim_specs);
        else if (!sl_ir->is_real && sl_ir->width > 1u)
          dim_specs.push_back({.kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = static_cast<int64_t>(sl_ir->width) - 1, .right = 0});
      }
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&arr_e->node);
               lr && lr->slot < fb->slots->size()) {
      const auto& lm = (*fb->slots)[lr->slot];
      const auto tit = fb->type_by_name.find(lm.name);
      ForeachReceiver fr{.resolved = true,
                         .leaf_is_string = lm.hvl_elem_is_string || lm.hvl_kind == ir::HvlKind::kString,
                         .leaf_rt = tit != fb->type_by_name.end() ? &tit->second : nullptr,
                         .leaf_width = lm.width,
                         .leaf_msb = static_cast<int32_t>(lm.width) - 1};
      PushMetaHvlUdims(fr.udims, lm);
      FinalizeForeachDimSpecs(fr, dim_specs);
    }
  }
  if (dim_specs.size() < node.loop_vars.size()) {
    const std::string msg =
        dim_specs.empty()
            ? "foreach target is not an array or iterable type (IEEE 1800-2023 §12.7.3)"
            : fmt::format("foreach specifies {} loop variables, exceeding array's {} dimension(s) "
                          "(IEEE 1800-2023 §12.7.3)",
                          node.loop_vars.size(), dim_specs.size());
    return std::unexpected(Error::Make(ErrorCode::kElaboration, msg, loc));
  }
  if (effective_ndims == 0u)
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});

  constexpr std::string_view kOmitDynErr =
      "cannot omit outer foreach loop variable before dynamically-sized inner dimension "
      "(IEEE 1800-2023 §12.7.3)";
  bool saw_omitted = false;
  for (size_t d = 0u; d < effective_ndims; ++d) {
    if (node.loop_vars[d].empty())
      saw_omitted = true;
    else if (saw_omitted && !dim_specs[d].has_fixed_bounds)
      return std::unexpected(Error::Make(ErrorCode::kElaboration, std::string(kOmitDynErr), loc));
  }

  std::optional<uint32_t> cache_slot;
  ir::HvlKind cache_hk = ir::HvlKind::kNone;
  if (recv.needs_temp_cache && arr_e && !all_fixed_iter() && !dim_specs.empty() &&
      IsContainerHvlKind(dim_specs[0].kind)) {
    cache_hk = dim_specs[0].kind;
    lang::ResolvedType crt;
    crt.kind = (cache_hk == ir::HvlKind::kString) ? lang::BaseTypeKind::kString
                                                  : lang::BaseTypeKind::kLongint;
    crt.width = 64u, crt.is_signed = false;
    cache_slot = fb->AddSlot(fmt::format("__foreach_recv_{}", fb->slots->size()), crt,
                             Logic4::Zero(64u, false), cache_hk);
  }

  struct LoopSlot {
    std::optional<uint32_t> slot;
    uint32_t w = 32u;
    bool sgn = true;
    ir::HvlKind hk = ir::HvlKind::kNone;
    ClassId cid = ClassId::Invalid();
  };
  std::vector<LoopSlot> lslots(effective_ndims);
  for (size_t d = 0u; d < effective_ndims; ++d) {
    if (node.loop_vars[d].empty())
      continue;
    const ForeachDimSpec& ds = dim_specs[d];
    auto& ls = lslots[d];
    if (ds.kind == ir::HvlKind::kAssocArray) {
      lang::ResolvedType krt;
      if (ds.key_is_string) {
        krt.kind = lang::BaseTypeKind::kString, krt.width = 64u, krt.is_signed = false;
        ls.w = 64u, ls.sgn = false, ls.hk = ir::HvlKind::kString;
      } else if (ds.key_class_id.IsValid() && ds.key_class_id.Index() < design_.classes.size()) {
        krt.kind = lang::BaseTypeKind::kNamed, krt.type_name = design_.classes[ds.key_class_id.Index()].name;
        krt.width = 64u, krt.is_signed = false;
        ls.w = 64u, ls.sgn = false, ls.hk = ir::HvlKind::kClassObject, ls.cid = ds.key_class_id;
      } else {
        ls.w = ds.key_width ? ds.key_width : 64u, ls.sgn = !ds.key_width || ds.key_signed;
        krt.kind = (ls.w == 64u) ? lang::BaseTypeKind::kLongint : lang::BaseTypeKind::kInt;
        krt.width = ls.w, krt.is_signed = ls.sgn;
      }
      ls.slot = fb->AddSlot(node.loop_vars[d], krt, Logic4::Zero(ls.w, ls.sgn), ls.hk, ls.cid,
                            ds.key_enum_id);
    } else {
      ls.slot = fb->AddSlot(node.loop_vars[d], int_rt, Logic4::Zero(32u, true));
    }
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr cur_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
  frame_guard.Restore();

  auto build_coll_at = [&](size_t depth) -> Result<ir::IrExprPtr> {
    ir::IrExprPtr coll;
    if (cache_slot) {
      coll = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::LocalReadExpr{.slot = *cache_slot, .width = 64u, .is_signed = false},
          .loc = loc});
    } else {
      SVPP_ASSIGN_OR_RETURN(coll, LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
      if (!dim_specs.empty() && IsContainerHvlKind(dim_specs[0].kind))
        PatchNestedHvlReadKinds(coll.get(), recv.peeled_kinds, dim_specs[0].kind);
    }
    for (size_t k = 0u; k < depth; ++k) {
      if (!lslots[k].slot)
        return std::unexpected(Error::Make(ErrorCode::kElaboration, std::string(kOmitDynErr), loc));
      auto key_rd = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::LocalReadExpr{*lslots[k].slot, lslots[k].w, lslots[k].sgn, false},
          .loc = loc});
      if (auto* ar = std::get_if<ir::ArrayReadExpr>(&coll->node);
          ar && ar->array.IsValid() && ar->array.Index() < design_.arrays.size() &&
          ar->indices.size() < design_.arrays[ar->array.Index()].dims.size()) {
        ar->indices.push_back(std::move(key_rd));
        continue;
      }
      const ir::HvlKind kk =
          (dim_specs[k].kind != ir::HvlKind::kNone) ? dim_specs[k].kind : ir::HvlKind::kDynArray;
      const ir::HvlKind raw_nk =
          (k + 1u < dim_specs.size()) ? dim_specs[k + 1u].kind : ir::HvlKind::kNone;
      const ir::HvlKind nk = (raw_nk == ir::HvlKind::kString) ? ir::HvlKind::kNone : raw_nk;
      coll = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(coll),
                                         .kind = kk,
                                         .elem_kind = nk,
                                         .key_expr = std::move(key_rd)},
          .loc = loc});
    }
    return coll;
  };

  for (size_t rd = effective_ndims; rd > 0u; --rd) {
    const size_t d = rd - 1u;
    const auto& ls = lslots[d];
    if (!ls.slot) continue;
    const ForeachDimSpec& ds = dim_specs[d];
    if (ds.kind == ir::HvlKind::kAssocArray) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr c1, build_coll_at(d));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr c2, build_coll_at(d));
      cur_body = WrapAssocForeachStmt(
          BuildAssocForeachIterCall(std::move(c1), "first", *ls.slot, ls.w, ls.sgn, ls.hk, ls.cid, loc),
          BuildAssocForeachIterCall(std::move(c2), "next", *ls.slot, ls.w, ls.sgn, ls.hk, ls.cid, loc),
          std::move(cur_body), loc);
    } else if (ds.has_fixed_bounds) {
      cur_body = BuildFixedForeachFor(*ls.slot, ds.left, ds.right, std::move(cur_body), loc);
    } else {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr coll, build_coll_at(d));
      cur_body = BuildIndexForeachFor(*ls.slot, std::move(coll), std::move(cur_body), loc);
    }
  }
  return cache_slot ? BuildForeachCacheBlock(*cache_slot, cache_hk, std::move(arr_e),
                                             std::move(cur_body), loc)
                    : std::move(cur_body);
}

}  // namespace svpp::frontend::detail
