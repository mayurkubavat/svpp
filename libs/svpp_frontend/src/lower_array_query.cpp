/**
 * @file lower_array_query.cpp
 * @brief IEEE 1800-2023 §20.7 array query system functions (`$dimensions`, `$unpacked_dimensions`,
 * `$left`, `$right`, `$low`, `$high`, `$increment`, `$size`) for static and runtime evaluation.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

using DimEntry = ArrayQueryEvalResult::DimEntry;

template <typename Map>
const typename Map::mapped_type* FindPtr(const Map& m, const std::string& k) {
  const auto it = m.find(k);
  return it != m.end() ? &it->second : nullptr;
}

template <typename Outer>
const typename Outer::mapped_type::mapped_type* FindNestedPtr(const Outer& m, const std::string& k1,
                                                              const std::string& k2) {
  const auto* inner = FindPtr(m, k1);
  return inner != nullptr ? FindPtr(*inner, k2) : nullptr;
}

bool IsDynHvl(ir::HvlKind hk) noexcept {
  return hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kQueue ||
         hk == ir::HvlKind::kAssocArray;
}

bool ExprReferencesLocal(const lang::Expr& expr, const LocalFrameBuilder* fb) {
  if (fb == nullptr)
    return false;
  auto chk = [&](const lang::ExprPtr& p) { return p && ExprReferencesLocal(*p, fb); };
  return std::visit(
      [&](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>)
          return n.package_scope.empty() && n.scope_chain.empty() &&
                 (fb->slot_by_name.contains(n.name) || fb->static_signals.contains(n.name) ||
                  fb->static_arrays.contains(n.name));
        else if constexpr (std::is_same_v<T, lang::UnaryExpr> || std::is_same_v<T, lang::CastExpr>)
          return chk(n.operand);
        else if constexpr (std::is_same_v<T, lang::BinaryExpr>)
          return chk(n.lhs) || chk(n.rhs);
        else if constexpr (std::is_same_v<T, lang::TernaryExpr>)
          return chk(n.cond) || chk(n.then_expr) || chk(n.else_expr);
        else if constexpr (std::is_same_v<T, lang::IndexExpr>)
          return chk(n.base) || chk(n.index);
        else if constexpr (std::is_same_v<T, lang::MemberExpr>)
          return chk(n.base);
        return false;
      },
      expr.node);
}

struct QueryDimState {
  std::vector<DimEntry> dims;
  uint32_t unpacked_count = 0u;

  void PushPacked(int64_t msb, int64_t lsb) { dims.push_back(DimEntry{.left = msb, .right = lsb}); }
  void PushWidth(uint32_t w) {
    if (w > 1u)
      PushPacked(static_cast<int64_t>(w) - 1, 0);
  }
  void PushStringDim() {
    dims.push_back(DimEntry{.left = 0,
                            .right = -1,
                            .is_empty = true,
                            .is_dyn = true,
                            .dyn_kind = ir::HvlKind::kString});
  }
  void PushDyn(ir::HvlKind hk) {
    ++unpacked_count;
    dims.push_back(
        hk == ir::HvlKind::kAssocArray
            ? DimEntry{.is_assoc = true, .is_dyn = true, .dyn_kind = hk}
            : DimEntry{.left = 0, .right = -1, .is_empty = true, .is_dyn = true, .dyn_kind = hk});
  }
  bool PushFixedAndDyn(uint32_t fixed_sz, int64_t fixed_lo, bool fixed_desc, ir::HvlKind hk,
                       ir::HvlKind elem_hk) {
    bool emitted = false;
    if (fixed_sz > 0u) {
      ++unpacked_count;
      emitted = true;
      const int64_t hi = fixed_lo + static_cast<int64_t>(fixed_sz) - 1;
      dims.push_back(
          DimEntry{.left = fixed_desc ? hi : fixed_lo, .right = fixed_desc ? fixed_lo : hi});
    } else if (IsDynHvl(hk)) {
      PushDyn(hk);
      emitted = true;
    }
    if (IsDynHvl(elem_hk)) {
      PushDyn(elem_hk);
      emitted = true;
    }
    return emitted;
  }
  void PushConstValue(const lang::ConstValue& cv) {
    if (const auto* lv = std::get_if<Logic4>(&cv)) {
      PushWidth(lv->Width());
    } else if (const auto* sv = std::get_if<std::string>(&cv)) {
      dims.push_back(DimEntry{.left = 0,
                              .right = sv->empty() ? -1 : static_cast<int64_t>(sv->size()) - 1,
                              .is_empty = sv->empty()});
    }
  }
  void AppendExplicitPackedDims(const std::vector<std::pair<int32_t, int32_t>>& pdims,
                                bool is_packed, uint32_t width, bool has_struct_fields) {
    uint64_t dims_prod = 1u;
    bool prod_ok = true;
    for (const auto& [msb, lsb] : pdims) {
      PushPacked(msb, lsb);
      const int64_t msb64 = static_cast<int64_t>(msb);
      const int64_t lsb64 = static_cast<int64_t>(lsb);
      const uint64_t span =
          static_cast<uint64_t>((msb64 >= lsb64) ? (msb64 - lsb64) : (lsb64 - msb64)) + 1u;
      if (span == 0u || dims_prod > std::numeric_limits<uint64_t>::max() / span)
        prod_ok = false;
      else
        dims_prod *= span;
    }
    if (!is_packed || !prod_ok || dims_prod == 0u)
      return;
    if (width > dims_prod && (width % dims_prod) == 0u)
      PushPacked(static_cast<int64_t>(width / dims_prod) - 1, 0);
    else if (has_struct_fields && width == dims_prod)
      PushPacked(0, 0);
  }
  void AppendUnpackedDims(const std::vector<lang::ResolvedUnpackedDim>& udims) {
    using K = lang::RangeDim::Kind;
    for (const lang::ResolvedUnpackedDim& ud : udims) {
      if (ud.kind == K::kDynamic || ud.kind == K::kQueue || ud.kind == K::kAssociative) {
        PushDyn(ud.kind == K::kQueue ? ir::HvlKind::kQueue
                                     : (ud.kind == K::kAssociative ? ir::HvlKind::kAssocArray
                                                                   : ir::HvlKind::kDynArray));
      } else if (ud.kind == K::kSize) {
        ++unpacked_count;
        const auto sz = static_cast<int64_t>(ud.count);
        dims.push_back(DimEntry{.left = 0, .right = (sz > 0) ? (sz - 1) : -1, .is_empty = sz <= 0});
      } else {
        ++unpacked_count;
        dims.push_back(DimEntry{.left = ud.left, .right = ud.right});
      }
    }
  }
  void AppendResolvedType(const lang::ResolvedType& rt, bool include_unpacked) {
    if (include_unpacked)
      AppendUnpackedDims(rt.unpacked_dims);
    if (!rt.packed_dims.empty())
      return AppendExplicitPackedDims(rt.packed_dims, rt.is_packed, rt.width,
                                      !rt.struct_fields.empty());
    using K = lang::BaseTypeKind;
    if (rt.kind == K::kString)
      return PushStringDim();
    if (!rt.is_packed || rt.kind == K::kReal || rt.kind == K::kEvent || rt.kind == K::kVoid ||
        rt.kind == K::kChandle || rt.kind == K::kVirtualInterface || rt.kind == K::kNamed)
      return;
    if (!rt.struct_fields.empty())
      return PushPacked(static_cast<int64_t>(std::max<uint32_t>(1u, rt.width)) - 1, 0);
    const bool is_atom = (rt.kind == K::kByte || rt.kind == K::kShortint || rt.kind == K::kInt ||
                          rt.kind == K::kLongint || rt.kind == K::kInteger || rt.kind == K::kTime);
    if (is_atom || rt.width > 1u || rt.msb != 0 || rt.lsb != 0)
      PushPacked(rt.msb, rt.lsb);
  }
  void AppendStructField(const lang::ResolvedStructField& f) {
    AppendUnpackedDims(f.unpacked_dims);
    if (!f.packed_dims.empty())
      AppendExplicitPackedDims(f.packed_dims, f.is_packed, f.width, !f.sub_fields.empty());
    else if (f.is_string)
      PushStringDim();
    else if (f.is_packed && !f.is_real && !f.is_void)
      !f.sub_fields.empty()
          ? PushPacked(static_cast<int64_t>(std::max<uint32_t>(1u, f.width)) - 1, 0)
          : PushWidth(f.width);
  }
  void AppendAggregate(const lang::AggregateConstValue& agg, const lang::ResolvedType* pt) {
    const lang::AggregateConstValue* cur = &agg;
    while (cur != nullptr && (cur->IsArray() || cur->IsAssoc())) {
      ++unpacked_count;
      if (const auto* arr = cur->AsArray()) {
        const bool empty =
            arr->elements.empty() &&
            (arr->is_dynamic || arr->is_queue || (arr->left_bound == 0 && arr->right_bound == -1));
        dims.push_back(
            empty ? DimEntry{.left = 0, .right = -1, .is_empty = true}
                  : DimEntry{.left = arr->left_bound, .right = arr->EffectiveRightBound()});
        cur = (empty || arr->elements.empty()) ? nullptr : &arr->elements.front();
      } else if (const auto* assoc = cur->AsAssoc()) {
        dims.push_back(
            DimEntry{.is_assoc = true, .assoc_size = static_cast<int64_t>(assoc->entries.size())});
        cur = assoc->entries.empty() ? nullptr : &assoc->entries.begin()->second;
      }
    }
    if (pt)
      AppendResolvedType(*pt, false);
    else if (cur && cur->AsLogic())
      PushWidth(cur->AsLogic()->Width());
    else if (cur && cur->AsString())
      PushConstValue(lang::ConstValue{*cur->AsString()});
  }
  void AppendClassArrayParam(const ClassConstArrayParam& ca) {
    ++unpacked_count;
    dims.push_back(DimEntry{.left = ca.left, .right = ca.right});
    AppendResolvedType(ca.elem_type, false);
  }
  void AppendArrayParam(const std::vector<lang::ConstValue>& av, const lang::ResolvedType* pt) {
    unpacked_count = 1u;
    dims.push_back(av.empty() ? DimEntry{.left = 0, .right = -1, .is_empty = true}
                              : DimEntry{.left = 0, .right = static_cast<int64_t>(av.size()) - 1});
    if (pt)
      AppendResolvedType(*pt, false);
    else if (!av.empty())
      PushConstValue(av.front());
  }
  void AppendSimArray(const ir::SimArray& arr, const lang::ResolvedType* elem_type) {
    unpacked_count = static_cast<uint32_t>(arr.dims.size());
    for (const auto& d : arr.dims)
      dims.push_back(DimEntry{.left = d.left, .right = d.right});
    if (elem_type)
      AppendResolvedType(*elem_type, false);
    else if (arr.hvl_elem_kind == ir::HvlKind::kString)
      PushStringDim();
    else if (arr.hvl_elem_kind == ir::HvlKind::kNone)
      PushWidth(arr.elem_width);
  }
  void AppendSimSignal(const ir::SimSignal& s, const lang::ResolvedType* sig_type) {
    const bool emitted = PushFixedAndDyn(s.fixed_array_size, s.fixed_array_lo,
                                         s.fixed_array_descending, s.hvl_kind, s.hvl_elem_kind);
    if (sig_type)
      AppendResolvedType(*sig_type, !emitted);
    else if (s.hvl_kind == ir::HvlKind::kString || (emitted && s.hvl_elem_is_string))
      PushStringDim();
    else if (s.hvl_kind == ir::HvlKind::kNone && !s.is_real &&
             (s.width > 1u || s.msb != 0 || s.lsb != 0))
      PushPacked(s.msb, s.lsb);
    else if (emitted && !s.hvl_elem_is_real)
      PushWidth(s.hvl_elem_width);
  }
  template <typename Tbl>
  bool AppendParamMaps(const Tbl& tbl, const std::string& name, const lang::ResolvedType* pt) {
    if (const auto* ag = FindPtr(tbl.aggregate_params, name); ag && *ag)
      return AppendAggregate(**ag, pt), true;
    if (const auto* av = FindPtr(tbl.array_params, name))
      return AppendArrayParam(*av, pt), true;
    if (pt) {
      if (pt->kind == lang::BaseTypeKind::kString && pt->unpacked_dims.empty())
        if (const auto* pv = FindPtr(tbl.params, name))
          return PushConstValue(*pv), true;
      return AppendResolvedType(*pt, true), true;
    }
    if (const auto* pv = FindPtr(tbl.params, name))
      return PushConstValue(*pv), true;
    return false;
  }
};

Logic4 EvalQueryDimLogic(std::string_view fn, const DimEntry& d) noexcept {
  if (d.is_assoc)
    return (fn == "$size") ? Logic4::FromI64(32u, d.assoc_size, true) : Logic4::AllX(32u, true);
  if (d.is_empty)
    return Logic4::FromI64(32u, (fn == "$size" || fn == "$left" || fn == "$low") ? 0 : -1, true);
  const int64_t ans = (fn == "$left")    ? d.left
                      : (fn == "$right") ? d.right
                      : (fn == "$low")   ? std::min(d.left, d.right)
                      : (fn == "$high")  ? std::max(d.left, d.right)
                      : (fn == "$size")
                          ? ((d.left >= d.right) ? (d.left - d.right + 1) : (d.right - d.left + 1))
                      : (fn == "$increment") ? ((d.left >= d.right) ? 1 : -1)
                                             : 0;
  return Logic4::FromI64(32u, ans, true);
}

const lang::ResolvedStructField* WalkStructFields(const lang::ResolvedType& root_rt,
                                                  const std::vector<std::string_view>& rev_fields) {
  const std::vector<lang::ResolvedStructField>* cur = &root_rt.struct_fields;
  const lang::ResolvedStructField* leaf = nullptr;
  for (auto it = rev_fields.rbegin(); it != rev_fields.rend(); ++it) {
    leaf = nullptr;
    for (const lang::ResolvedStructField& sf : *cur)
      if (sf.name == *it) {
        leaf = &sf;
        cur = &sf.sub_fields;
        break;
      }
    if (!leaf)
      return nullptr;
  }
  return leaf;
}

template <typename Fn>
bool SearchImports(const std::vector<lang::ModuleItem>& items, const std::string& name, Fn&& cb) {
  for (const lang::ModuleItem& item : items)
    if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
        imp && (imp->symbol_name == "*" || imp->symbol_name == name) && cb(imp->package_name))
      return true;
  return false;
}

}  // namespace

ArrayQueryEvalResult Lowerer::EvalArrayQuery(const lang::CallExpr& call, std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb,
                                             const std::string& pkg_ctx) const {
  ArrayQueryEvalResult out;
  const auto* cid = call.callee ? std::get_if<lang::IdentExpr>(&call.callee->node) : nullptr;
  if (!cid || !cid->package_scope.empty() || !cid->scope_chain.empty())
    return out;
  const std::string_view fn = cid->name;
  const bool is_dim_count = (fn == "$dimensions" || fn == "$unpacked_dimensions");
  const bool is_bound = (fn == "$size" || fn == "$left" || fn == "$right" || fn == "$low" ||
                         fn == "$high" || fn == "$increment");
  if (!is_dim_count && !is_bound)
    return out;
  out.is_query_fn = true;
  if (is_dim_count ? (call.args.size() != 1u || !call.args[0])
                   : (call.args.empty() || call.args.size() > 2u || !call.args[0] ||
                      (call.args.size() == 2u && !call.args[1]))) {
    out.error_msg = fmt::format("invalid argument count for {} (IEEE 1800-2023 §20.7)", fn);
    return out;
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());

  auto lookup_pkg_var_type = [&](const std::string& pname,
                                 const std::string& name) -> std::optional<lang::ResolvedType> {
    const auto* pd = FindPtr(elab_.packages, pname);
    if (!pd || !*pd)
      return std::nullopt;
    for (const lang::ModuleItem& item : (*pd)->items) {
      const auto* vd = std::get_if<lang::VarDecl>(&item.node);
      if (!vd || vd->name != name)
        continue;
      if (vd->type.kind == lang::BaseTypeKind::kNamed && vd->type.package_name.empty()) {
        if (const auto* td = FindNestedPtr(elab_.package_typedefs, pname, vd->type.type_name)) {
          lang::ResolvedType rt = *td;
          ApplyPackedDims(rt, vd->type, sidx);
          return rt;
        }
      }
      return ResolveDataTypeFull(vd->type, sidx);
    }
    return std::nullopt;
  };

  auto resolve_pkg_ident = [&](const std::string& pname, const std::string& name, QueryDimState& st,
                               bool& is_type_only) -> bool {
    if (pname == "$unit") {
      if (const auto* us = elab_.unit_scope.get()) {
        if (st.AppendParamMaps(*us, name, FindPtr(us->param_types, name)))
          return true;
        if (const auto* td = FindPtr(us->typedefs, name))
          return st.AppendResolvedType(*td, true), is_type_only = true, true;
      }
      if (const auto* sid = FindNestedPtr(pkg_signals_, "$unit", name); sid && sid->IsValid())
        return st.AppendSimSignal(design_.signals[sid->Index()], nullptr), true;
      if (const auto* pv = FindPtr(unit_params_, name))
        return st.PushConstValue(*pv), true;
      if (const auto* ev = FindPtr(elab_.unit_enums, name))
        return st.PushWidth(ev->Width()), true;
      return false;
    }
    const lang::ResolvedType* pt = FindNestedPtr(elab_.package_param_types, pname, name);
    if (const auto* ag = FindNestedPtr(elab_.package_aggregate_params, pname, name); ag && *ag)
      return st.AppendAggregate(**ag, pt), true;
    if (const auto* pv = FindNestedPtr(elab_.package_params, pname, name)) {
      (pt && !(pt->kind == lang::BaseTypeKind::kString && pt->unpacked_dims.empty()))
          ? st.AppendResolvedType(*pt, true)
          : st.PushConstValue(*pv);
      return true;
    }
    if (pt)
      return st.AppendResolvedType(*pt, true), true;
    if (const auto* sid = FindNestedPtr(pkg_signals_, pname, name); sid && sid->IsValid()) {
      const auto vrt = lookup_pkg_var_type(pname, name);
      return st.AppendSimSignal(design_.signals[sid->Index()], vrt ? &(*vrt) : nullptr), true;
    }
    if (const auto* td = FindNestedPtr(elab_.package_typedefs, pname, name))
      return st.AppendResolvedType(*td, true), is_type_only = true, true;
    if (const auto* ev = FindNestedPtr(elab_.package_enums, pname, name))
      return st.PushWidth(ev->Width()), true;
    return false;
  };

  auto resolve_pkg_with_imports = [&](const std::string& pname, const std::string& name,
                                      QueryDimState& st, bool& is_type_only) -> bool {
    if (resolve_pkg_ident(pname, name, st, is_type_only))
      return true;
    const auto* pd = FindPtr(elab_.packages, pname);
    return pd && *pd && SearchImports((*pd)->items, name, [&](const std::string& ipkg) {
             return resolve_pkg_ident(ipkg, name, st, is_type_only);
           });
  };

  auto resolve_scope_ident = [&](size_t ts, const std::string& name, QueryDimState& st,
                                 bool& is_type_only) -> bool {
    const ScopeContext& sc = scopes_[ts];
    if (const auto aid = LookupScopeArray(ts, name))
      return st.AppendSimArray(design_.arrays[aid->Index()], FindPtr(sc.array_elem_types, name)),
             true;
    if (const auto sig = LookupScopeSignal(ts, name))
      return st.AppendSimSignal(design_.signals[sig->Index()], FindPtr(sc.signal_types, name)),
             true;
    if (sidx && ts == *sidx && active_gen_ctx_ &&
        st.AppendParamMaps(*active_gen_ctx_, name, FindPtr(active_gen_ctx_->param_types, name)))
      return true;
    if (const lang::ElaboratedInstance* ei = sc.elab) {
      if (st.AppendParamMaps(ei->Body(), name, FindPtr(ei->Body().param_types, name)))
        return true;
      if (const auto* td = FindPtr(ei->Body().typedefs, name))
        return st.AppendResolvedType(*td, true), is_type_only = true, true;
      if (ei->decl && SearchImports(ei->decl->items, name, [&](const std::string& ipkg) {
            return resolve_pkg_ident(ipkg, name, st, is_type_only);
          }))
        return true;
      if (const auto* us = ei->UnitScope()) {
        if (st.AppendParamMaps(*us, name, FindPtr(us->param_types, name)))
          return true;
        if (const auto* td = FindPtr(us->typedefs, name))
          return st.AppendResolvedType(*td, true), is_type_only = true, true;
      }
      if (const auto* ev = ei->FindEnumConstant(name))
        return st.PushWidth(ev->Width()), true;
    }
    return sc.local_classes.contains(name) ? (is_type_only = true, true) : false;
  };

  auto lookup_root_struct_type =
      [&](const lang::IdentExpr& rid) -> std::optional<lang::ResolvedType> {
    auto in_pkg = [&](const std::string& p) -> std::optional<lang::ResolvedType> {
      if (p == "$unit") {
        const auto* pt =
            elab_.unit_scope ? FindPtr(elab_.unit_scope->param_types, rid.name) : nullptr;
        return pt ? std::optional<lang::ResolvedType>{*pt} : std::nullopt;
      }
      if (const auto* pt = FindNestedPtr(elab_.package_param_types, p, rid.name))
        return *pt;
      if (const auto* sid = FindNestedPtr(pkg_signals_, p, rid.name); sid && sid->IsValid())
        return lookup_pkg_var_type(p, rid.name);
      return std::nullopt;
    };
    if (!rid.package_scope.empty())
      return in_pkg(rid.package_scope);
    std::optional<lang::ResolvedType> found;
    auto search = [&](const std::vector<lang::ModuleItem>& items) {
      SearchImports(items, rid.name,
                    [&](const std::string& ipkg) { return (found = in_pkg(ipkg)).has_value(); });
    };
    if (!pkg_ctx.empty()) {
      if ((found = in_pkg(pkg_ctx)))
        return found;
      if (const auto* pd = FindPtr(elab_.packages, pkg_ctx); pd && *pd)
        search((*pd)->items);
      if (found)
        return found;
    }
    if (active_gen_ctx_)
      if (const auto* pt = FindPtr(active_gen_ctx_->param_types, rid.name))
        return *pt;
    if (sidx && *sidx < scopes_.size() && scopes_[*sidx].elab) {
      if (const auto* pt = scopes_[*sidx].elab->FindParamType(rid.name))
        return *pt;
      if (scopes_[*sidx].elab->decl)
        search(scopes_[*sidx].elab->decl->items);
      if (found)
        return found;
    }
    return in_pkg("$unit");
  };

  QueryDimState st;
  bool is_type_only = false;

  auto resolve_expr_dims = [&](auto&& self, const lang::Expr& expr) -> std::optional<std::string> {
    if (const auto* ta = std::get_if<lang::TypeArgExpr>(&expr.node); ta && ta->type) {
      return st.AppendResolvedType(ResolveDataTypeFull(*ta->type, sidx), true), is_type_only = true,
                                                                                std::nullopt;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node)) {
      if (!id->package_scope.empty() || !id->scope_chain.empty()) {
        if (!id->package_scope.empty() && id->scope_chain.size() <= 1u &&
            resolve_pkg_ident(id->package_scope, id->name, st, is_type_only))
          return std::nullopt;
        if (const auto* ca = LookupClassConstArrayParam(*id, sidx, fb))
          return st.AppendClassArrayParam(*ca), std::nullopt;
        const std::string_view scope_lbl = !id->package_scope.empty()
                                               ? std::string_view(id->package_scope)
                                               : std::string_view(id->scope_chain.back().name);
        return fmt::format("unknown identifier '{}::{}' in {}", scope_lbl, id->name, fn);
      }
      bool resolved = false;
      if (fb) {
        if (const auto* slot = FindPtr(fb->slot_by_name, id->name);
            slot && fb->slots && *slot < fb->slots->size()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[*slot];
          resolved = true;
          const bool emitted =
              st.PushFixedAndDyn(lm.fixed_array_size, lm.fixed_array_lo, lm.fixed_array_descending,
                                 lm.hvl_kind, lm.hvl_elem_kind);
          if (const auto* rt = FindPtr(fb->type_by_name, id->name))
            st.AppendResolvedType(*rt, !emitted);
          else if (lm.hvl_kind == ir::HvlKind::kString)
            st.PushStringDim();
        } else if (const auto* aid = FindPtr(fb->static_arrays, id->name); aid && aid->IsValid()) {
          st.AppendSimArray(design_.arrays[aid->Index()], FindPtr(fb->static_types, id->name));
          resolved = true;
        } else if (const auto* sid = FindPtr(fb->static_signals, id->name); sid && sid->IsValid()) {
          st.AppendSimSignal(design_.signals[sid->Index()], FindPtr(fb->static_types, id->name));
          resolved = true;
        }
      }
      if (!resolved)
        if (const auto* td = FindPtr(block_typedefs_, id->name))
          st.AppendResolvedType(*td, true), is_type_only = true, resolved = true;
      if (!resolved && current_class_.IsValid() &&
          current_class_.Index() < design_.classes.size()) {
        if (const auto* ca = LookupClassConstArrayParam(*id, sidx, fb)) {
          st.AppendClassArrayParam(*ca);
          resolved = true;
        } else if (const auto* fidx =
                       FindPtr(design_.classes[current_class_.Index()].field_index, id->name);
                   fidx && *fidx < design_.classes[current_class_.Index()].fields.size()) {
          const ir::ClassFieldMeta& fm = design_.classes[current_class_.Index()].fields[*fidx];
          resolved = true;
          const bool emitted = st.PushFixedAndDyn(0u, 0, false, fm.hvl_kind, fm.hvl_elem_kind);
          if (current_class_.Index() < class_field_types_.size())
            if (const auto* rt = FindPtr(class_field_types_[current_class_.Index()], id->name))
              st.AppendResolvedType(*rt, !emitted);
        }
      }
      if (!resolved && !pkg_ctx.empty())
        resolved = resolve_pkg_with_imports(pkg_ctx, id->name, st, is_type_only);
      if (!resolved && sidx && *sidx < scopes_.size())
        resolved = resolve_scope_ident(*sidx, id->name, st, is_type_only);
      if (!resolved)
        resolved = resolve_pkg_ident("$unit", id->name, st, is_type_only);
      if (!resolved) {
        for (const lang::ImportDecl& imp : elab_.unit_imports)
          if ((imp.symbol_name == "*" || imp.symbol_name == id->name) &&
              resolve_pkg_ident(imp.package_name, id->name, st, is_type_only)) {
            resolved = true;
            break;
          }
      }
      if (!resolved && design_.class_by_name.contains(id->name))
        is_type_only = true, resolved = true;
      return resolved ? std::nullopt
                      : std::optional<std::string>(
                            fmt::format("unknown identifier '{}' in {}", id->name, fn));
    }
    if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node)) {
      if (!ix->base)
        return fmt::format("malformed index expression in {}", fn);
      if (auto err = self(self, *ix->base))
        return err;
      is_type_only = false;
      if (!st.dims.empty()) {
        st.dims.erase(st.dims.begin());
        if (st.unpacked_count > 0u)
          --st.unpacked_count;
      }
      return std::nullopt;
    }
    if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node)) {
      if (!sl->base)
        return fmt::format("malformed slice expression in {}", fn);
      if (auto err = self(self, *sl->base))
        return err;
      is_type_only = false;
      int64_t span = 1;
      if (sl->kind == lang::SliceKind::kConstRange && sl->lhs && sl->rhs) {
        const auto hi = EvalStaticI64(*sl->lhs, eval_sidx, fb);
        const auto lo = EvalStaticI64(*sl->rhs, eval_sidx, fb);
        if (hi && lo)
          span = (*hi >= *lo) ? (*hi - *lo + 1) : (*lo - *hi + 1);
      } else if (sl->rhs) {
        if (const auto rw = EvalStaticI64(*sl->rhs, eval_sidx, fb); rw && *rw > 0)
          span = *rw;
      }
      if (!st.dims.empty()) {
        if (st.dims.size() == 1u && st.unpacked_count == 0u && span <= 1)
          st.dims.clear();
        else
          st.dims.front() = DimEntry{.left = span - 1, .right = 0};
      } else if (span > 1) {
        st.PushPacked(span - 1, 0);
      }
      return std::nullopt;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node)) {
      if (const auto chain = TryResolveStructMemberChain(expr, sidx, fb);
          chain && chain->leaf_field)
        return st.AppendStructField(*chain->leaf_field), std::nullopt;
      std::vector<std::string_view> fields;
      const lang::Expr* cur_e = &expr;
      while (cur_e != nullptr) {
        const auto* cm = std::get_if<lang::MemberExpr>(&cur_e->node);
        if (!cm)
          break;
        fields.push_back(cm->member);
        cur_e = cm->base.get();
      }
      if (cur_e != nullptr) {
        const lang::Expr* root_e = cur_e;
        while (const auto* rix = std::get_if<lang::IndexExpr>(&root_e->node)) {
          if (!rix->base)
            break;
          root_e = rix->base.get();
        }
        if (const auto* rid = std::get_if<lang::IdentExpr>(&root_e->node)) {
          if (const auto rrt = lookup_root_struct_type(*rid); rrt && !rrt->struct_fields.empty()) {
            if (const auto* leaf = WalkStructFields(*rrt, fields))
              return st.AppendStructField(*leaf), std::nullopt;
          }
          if (root_e == cur_e) {
            const std::shared_ptr<const lang::AggregateConstValue>* ap = nullptr;
            if (!rid->package_scope.empty()) {
              ap = (rid->package_scope == "$unit")
                       ? (elab_.unit_scope ? FindPtr(elab_.unit_scope->aggregate_params, rid->name)
                                           : nullptr)
                       : FindNestedPtr(elab_.package_aggregate_params, rid->package_scope,
                                       rid->name);
            } else if (!pkg_ctx.empty()) {
              ap = FindNestedPtr(elab_.package_aggregate_params, pkg_ctx, rid->name);
            } else if (active_gen_ctx_ && active_gen_ctx_->aggregate_params.contains(rid->name)) {
              ap = FindPtr(active_gen_ctx_->aggregate_params, rid->name);
            } else if (sidx && *sidx < scopes_.size() && scopes_[*sidx].elab) {
              ap = scopes_[*sidx].elab->FindAggregateParam(rid->name);
            }
            const lang::AggregateConstValue* agg = ap ? ap->get() : nullptr;
            for (auto it = fields.rbegin(); it != fields.rend() && agg; ++it)
              agg = lang::LookupAggregateField(*agg, *it);
            if (agg)
              return st.AppendAggregate(*agg, nullptr), std::nullopt;
          }
        }
      }
      if (mem->base) {
        if (const auto ts = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
            ts && *ts < scopes_.size() && resolve_scope_ident(*ts, mem->member, st, is_type_only))
          return std::nullopt;
      }
      return fmt::format("unknown member '{}' in {}", mem->member, fn);
    }
    if (auto cv = EvalStaticLogic(expr, eval_sidx, fb))
      return st.PushWidth(cv->Width()), std::nullopt;
    return st.PushWidth(InferAstExprWidth(expr, eval_sidx, fb)), std::nullopt;
  };

  if (auto err = resolve_expr_dims(resolve_expr_dims, *call.args[0])) {
    out.error_msg = std::move(*err);
    return out;
  }
  out.resolved = true;
  if (is_dim_count) {
    out.const_value = Logic4::FromI64(
        32u, static_cast<int64_t>(fn == "$dimensions" ? st.dims.size() : st.unpacked_count), true);
    return out;
  }

  std::optional<int64_t> dim_arg = 1;
  bool dim_unknown = false;
  bool dim_runtime = false;
  if (call.args.size() == 2u) {
    if (ExprReferencesLocal(*call.args[1], fb)) {
      dim_runtime = true;
      dim_arg = std::nullopt;
    } else if (auto dv = EvalStaticLogic(*call.args[1], eval_sidx, fb)) {
      if (!dv->IsKnown()) {
        dim_unknown = true;
        dim_arg = std::nullopt;
      } else {
        const auto u = dv->Resize(64u, dv->IsSigned()).ToU64();
        dim_arg = u ? std::optional<int64_t>{static_cast<int64_t>(*u)} : std::nullopt;
      }
    } else {
      dim_runtime = true;
      dim_arg = std::nullopt;
    }
  }
  if (dim_runtime) {
    if (is_type_only) {
      for (DimEntry& d : st.dims)
        d.is_dyn = false;
    }
    out.needs_runtime_dim = true;
    out.static_dims = std::move(st.dims);
    return out;
  }
  if (dim_unknown || !dim_arg || *dim_arg < 1 || static_cast<size_t>(*dim_arg) > st.dims.size()) {
    out.const_value = Logic4::AllX(32u, true);
    return out;
  }
  const DimEntry& d = st.dims[static_cast<size_t>(*dim_arg - 1)];
  if (d.is_dyn && !is_type_only) {
    if (d.dyn_kind == ir::HvlKind::kAssocArray) {
      if (fn == "$size" && *dim_arg == 1)
        return out.dyn_dim1 = ir::HvlKind::kAssocArray, out;
      return out.const_value = Logic4::AllX(32u, true), out;
    }
    if (fn == "$left" || fn == "$low")
      return out.const_value = Logic4::FromI64(32u, 0, true), out;
    if (fn == "$increment")
      return out.const_value = Logic4::FromI64(32u, -1, true), out;
    if (*dim_arg == 1)
      return out.dyn_dim1 = d.dyn_kind, out;
  }
  out.const_value = EvalQueryDimLogic(fn, d);
  return out;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerArrayQueryCall(const lang::CallExpr& call,
                                                                     std::optional<size_t> sidx,
                                                                     LocalFrameBuilder* fb,
                                                                     const std::string& pkg_ctx,
                                                                     SourceLoc loc) {
  const ArrayQueryEvalResult aq = EvalArrayQuery(call, sidx, fb, pkg_ctx);
  if (!aq.is_query_fn)
    return std::nullopt;
  if (!aq.error_msg.empty())
    return std::unexpected(Error::Make(ErrorCode::kElaboration, aq.error_msg, loc));

  auto make_const = [&](Logic4 v) -> ir::IrExprPtr {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = std::move(v)}, .loc = loc});
  };
  auto make_i32 = [&](int64_t v) { return make_const(Logic4::FromI64(32u, v, true)); };
  auto make_x32 = [&]() { return make_const(Logic4::AllX(32u, true)); };
  if (aq.const_value)
    return make_const(*aq.const_value);

  const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
  const std::string_view fn = cid ? std::string_view(cid->name) : std::string_view{};
  auto lower_dyn_dim = [&](ir::HvlKind hk) -> Result<ir::IrExprPtr> {
    if (hk == ir::HvlKind::kAssocArray && fn != "$size")
      return make_x32();
    if (fn == "$left" || fn == "$low")
      return make_i32(0);
    if (fn == "$increment")
      return make_i32(-1);
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv, LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx));
    const char* method =
        (hk == ir::HvlKind::kAssocArray) ? "num" : (hk == ir::HvlKind::kString ? "len" : "size");
    auto sz = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::HvlMethodCallIrExpr{.receiver = std::move(recv), .method = method},
                   .loc = loc});
    if (fn == "$size")
      return sz;
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node =
            ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub, .lhs = std::move(sz), .rhs = make_i32(1)},
        .loc = loc});
  };

  if (aq.needs_runtime_dim) {
    ir::IrExprPtr acc = make_x32();
    for (size_t i = aq.static_dims.size(); i-- > 0;) {
      const DimEntry& d = aq.static_dims[i];
      ir::IrExprPtr val_e;
      if (d.is_dyn && i == 0u) {
        SVPP_ASSIGN_OR_RETURN(val_e, lower_dyn_dim(d.dyn_kind));
      } else {
        val_e = make_const(EvalQueryDimLogic(fn, d));
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr dim_e,
                            LowerExpr(*call.args[1], sidx, fb, nullptr, pkg_ctx));
      auto cmp = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kCaseEq,
                                              .lhs = std::move(dim_e),
                                              .rhs = make_i32(static_cast<int64_t>(i + 1u))},
                     .loc = loc});
      acc = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::TernaryIrExpr{.cond = std::move(cmp),
                                               .then_expr = std::move(val_e),
                                               .else_expr = std::move(acc)},
                     .loc = loc});
    }
    return acc;
  }
  if (aq.dyn_dim1)
    return lower_dyn_dim(*aq.dyn_dim1);
  return make_x32();
}

}  // namespace svpp::frontend::detail
