/**
 * @file lower_array_query.cpp
 * @brief IEEE 1800-2023 §20.7 array query system functions (`$dimensions`, `$unpacked_dimensions`,
 * `$left`, `$right`, `$low`, `$high`, `$increment`, `$size`) for static and runtime evaluation.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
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

  void AddDim(int64_t l, int64_t r, bool empty = false, bool assoc = false, int64_t asz = 0,
              bool dyn = false, ir::HvlKind dk = ir::HvlKind::kNone) {
    DimEntry d;
    d.left = l, d.right = r, d.is_empty = empty, d.is_assoc = assoc, d.assoc_size = asz;
    d.is_dyn = dyn, d.dyn_kind = dk;
    dims.push_back(d);
  }
  void PushPacked(int64_t msb, int64_t lsb) { AddDim(msb, lsb); }
  void PushWidth(uint32_t w) {
    if (w > 1u)
      PushPacked(static_cast<int64_t>(w) - 1, 0);
  }
  void PushStringDim() { AddDim(0, -1, true, false, 0, true, ir::HvlKind::kString); }
  void PushDyn(ir::HvlKind hk) {
    ++unpacked_count;
    hk == ir::HvlKind::kAssocArray ? AddDim(0, 0, false, true, 0, true, hk)
                                   : AddDim(0, -1, true, false, 0, true, hk);
  }
  void PushDynKind(lang::RangeDim::Kind k) {
    using K = lang::RangeDim::Kind;
    PushDyn(k == K::kQueue
                ? ir::HvlKind::kQueue
                : (k == K::kAssociative ? ir::HvlKind::kAssocArray : ir::HvlKind::kDynArray));
  }
  void PushFixed(uint32_t sz, int64_t lo, bool desc) {
    ++unpacked_count;
    const int64_t hi = lo + static_cast<int64_t>(sz) - 1;
    AddDim(desc ? hi : lo, desc ? lo : hi);
  }
  bool PushFixedAndDyn(uint32_t fixed_sz, int64_t fixed_lo, bool fixed_desc, ir::HvlKind hk,
                       ir::HvlKind elem_hk) {
    bool emitted = false;
    if (fixed_sz > 0u)
      PushFixed(fixed_sz, fixed_lo, fixed_desc), emitted = true;
    else if (IsDynHvl(hk))
      PushDyn(hk), emitted = true;
    if (IsDynHvl(elem_hk))
      PushDyn(elem_hk), emitted = true;
    return emitted;
  }
  void AppendClassField(const ir::ClassFieldMeta& fm, const lang::ResolvedType* rt) {
    if (!fm.unpacked_dims.empty())
      for (const ir::ClassFieldDim& d : fm.unpacked_dims)
        d.fixed_size > 0u ? PushFixed(d.fixed_size, d.fixed_lo, d.fixed_descending)
                          : PushDyn(d.kind);
    else
      PushFixedAndDyn(fm.fixed_array_size, fm.fixed_array_lo, fm.fixed_array_descending,
                      fm.hvl_kind, fm.hvl_elem_kind);
    if (rt)
      return AppendResolvedType(*rt, false);
    if (fm.hvl_kind == ir::HvlKind::kString || fm.hvl_elem_is_string)
      PushStringDim();
    else if (!fm.is_real && !fm.hvl_elem_is_real && !fm.hvl_elem_is_handle &&
             (fm.elem_width > 1u || fm.elem_msb != 0 || fm.elem_lsb != 0))
      PushPacked(fm.elem_msb, fm.elem_lsb);
  }
  void PushConstValue(const lang::ConstValue& cv) {
    if (const auto* lv = std::get_if<Logic4>(&cv))
      PushWidth(lv->Width());
    else if (const auto* sv = std::get_if<std::string>(&cv))
      AddDim(0, sv->empty() ? -1 : static_cast<int64_t>(sv->size()) - 1, sv->empty());
  }
  void AppendExplicitPackedDims(const std::vector<std::pair<int32_t, int32_t>>& pdims,
                                bool is_packed, uint32_t width, bool has_struct_fields) {
    uint64_t prod = 1u;
    bool ok = true;
    for (const auto& [msb, lsb] : pdims) {
      PushPacked(msb, lsb);
      const int64_t m = msb;
      const int64_t l = lsb;
      const uint64_t span = static_cast<uint64_t>(m >= l ? (m - l) : (l - m)) + 1u;
      if (span == 0u || prod > std::numeric_limits<uint64_t>::max() / span)
        ok = false;
      else
        prod *= span;
    }
    if (!is_packed || !ok || prod == 0u)
      return;
    if (width > prod && (width % prod) == 0u)
      PushPacked(static_cast<int64_t>(width / prod) - 1, 0);
    else if (has_struct_fields && width == prod)
      PushPacked(0, 0);
  }
  void AppendUnpackedDims(const std::vector<lang::ResolvedUnpackedDim>& udims) {
    using K = lang::RangeDim::Kind;
    for (const lang::ResolvedUnpackedDim& ud : udims)
      if (ud.kind == K::kDynamic || ud.kind == K::kQueue || ud.kind == K::kAssociative)
        PushDynKind(ud.kind);
      else if (ud.kind == K::kSize) {
        const auto sz = static_cast<int64_t>(ud.count);
        ++unpacked_count, AddDim(0, sz > 0 ? sz - 1 : -1, sz <= 0);
      } else
        ++unpacked_count, AddDim(ud.left, ud.right);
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
    while (cur && (cur->IsArray() || cur->IsAssoc())) {
      ++unpacked_count;
      if (const auto* arr = cur->AsArray()) {
        const bool empty =
            arr->elements.empty() &&
            (arr->is_dynamic || arr->is_queue || (arr->left_bound == 0 && arr->right_bound == -1));
        empty ? AddDim(0, -1, true) : AddDim(arr->left_bound, arr->EffectiveRightBound());
        cur = (empty || arr->elements.empty()) ? nullptr : &arr->elements.front();
      } else if (const auto* assoc = cur->AsAssoc()) {
        AddDim(0, 0, false, true, static_cast<int64_t>(assoc->entries.size()));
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
    ++unpacked_count, AddDim(ca.left, ca.right), AppendResolvedType(ca.elem_type, false);
  }
  void AppendArrayParam(const std::vector<lang::ConstValue>& av, const lang::ResolvedType* pt) {
    unpacked_count = 1u;
    av.empty() ? AddDim(0, -1, true) : AddDim(0, static_cast<int64_t>(av.size()) - 1);
    if (pt)
      AppendResolvedType(*pt, false);
    else if (!av.empty())
      PushConstValue(av.front());
  }
  void AppendSimArray(const ir::SimArray& arr, const lang::ResolvedType* elem_type) {
    unpacked_count = static_cast<uint32_t>(arr.dims.size());
    for (const auto& d : arr.dims)
      AddDim(d.left, d.right);
    if (elem_type)
      AppendResolvedType(*elem_type, false);
    else if (arr.hvl_elem_kind == ir::HvlKind::kString)
      PushStringDim();
    else if (arr.hvl_elem_kind == ir::HvlKind::kNone)
      PushWidth(arr.elem_width);
  }
  void AppendSimSignal(const ir::SimSignal& s, const lang::ResolvedType* sig_type) {
    if (sig_type && sig_type->unpacked_dims.size() >= 2u && s.fixed_array_size > 0u)
      return AppendResolvedType(*sig_type, true);
    const bool emitted = PushFixedAndDyn(s.fixed_array_size, s.fixed_array_lo,
                                         s.fixed_array_descending, s.hvl_kind, s.hvl_elem_kind);
    if (sig_type)
      AppendResolvedType(*sig_type, !emitted);
    else if (s.hvl_kind == ir::HvlKind::kString || (emitted && s.hvl_elem_is_string))
      PushStringDim();
    else if (s.hvl_kind == ir::HvlKind::kNone && !s.is_real && (s.width > 1u || s.msb || s.lsb))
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
    if (pt && !(pt->kind == lang::BaseTypeKind::kString && pt->unpacked_dims.empty()))
      return AppendResolvedType(*pt, true), true;
    if (const auto* pv = FindPtr(tbl.params, name))
      return PushConstValue(*pv), true;
    if (pt)
      return AppendResolvedType(*pt, true), true;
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
                      (call.args.size() == 2u && !call.args[1])))
    return out.error_msg = fmt::format("invalid argument count for {} (IEEE 1800-2023 §20.7)", fn),
           out;
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  auto eval_i = [&](const lang::Expr& ex) { return EvalStaticI64(ex, eval_sidx, fb).value_or(0); };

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
    auto probe = [&](const std::string& ipkg) { return (found = in_pkg(ipkg)).has_value(); };
    if (ForEachLocalImportPkg(rid.name, probe, fb))
      return found;
    if (!pkg_ctx.empty()) {
      if ((found = in_pkg(pkg_ctx)))
        return found;
      if (const auto* pd = FindPtr(elab_.packages, pkg_ctx);
          pd && *pd && SearchImports((*pd)->items, rid.name, probe))
        return found;
    }
    if (active_gen_ctx_)
      if (const auto* pt = FindPtr(active_gen_ctx_->param_types, rid.name))
        return *pt;
    if (sidx && *sidx < scopes_.size() && scopes_[*sidx].elab) {
      if (const auto* pt = scopes_[*sidx].elab->FindParamType(rid.name))
        return *pt;
      if (scopes_[*sidx].elab->decl &&
          SearchImports(scopes_[*sidx].elab->decl->items, rid.name, probe))
        return found;
    }
    return in_pkg("$unit");
  };

  auto resolve_class_member = [&](const ir::SimClassDef& cdef, const std::string& mname,
                                  QueryDimState& qst) -> bool {
    const lang::ResolvedType* rt = (cdef.id.Index() < class_field_types_.size())
                                       ? FindPtr(class_field_types_[cdef.id.Index()], mname)
                                       : nullptr;
    if (const auto* fidx = FindPtr(cdef.field_index, mname); fidx && *fidx < cdef.fields.size())
      return qst.AppendClassField(cdef.fields[*fidx], rt), true;
    if (const auto* sid = FindPtr(cdef.static_fields, mname); sid && sid->IsValid()) {
      ClassId w = cdef.id;
      for (uint32_t g = 0u;
           !rt && g < 32u && w.IsValid() && w.Index() < class_field_types_.size() &&
           w.Index() < design_.classes.size();
           w = design_.classes[w.Index()].base_class, ++g)
        rt = FindPtr(class_field_types_[w.Index()], mname);
      return qst.AppendSimSignal(design_.signals[sid->Index()], rt), true;
    }
    ClassId w = cdef.id;
    for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
         w = design_.classes[w.Index()].base_class, ++g)
      if (w.Index() < class_param_envs_.size()) {
        const ClassParamEnv& pe = class_param_envs_[w.Index()];
        if (const auto* ca = FindPtr(pe.array_params, mname))
          return qst.AppendClassArrayParam(*ca), true;
        if (const auto* vp = FindPtr(pe.val_params, mname))
          return qst.PushWidth(vp->Width()), true;
        if (const auto* sp = FindPtr(pe.str_params, mname))
          return qst.PushConstValue(lang::ConstValue{*sp}), true;
      }
    return false;
  };

  QueryDimState st;
  bool is_type_only = false;
  auto resolve_expr_dims = [&](auto&& self, const lang::Expr& expr) -> std::optional<std::string> {
    if (const auto* ta = std::get_if<lang::TypeArgExpr>(&expr.node); ta && ta->type)
      return st.AppendResolvedType(ResolveDataTypeFull(*ta->type, sidx), true), is_type_only = true,
                                                                                std::nullopt;
    if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node)) {
      if (!id->package_scope.empty() || !id->scope_chain.empty()) {
        if (!id->package_scope.empty() && id->scope_chain.size() <= 1u &&
            resolve_pkg_ident(id->package_scope, id->name, st, is_type_only))
          return std::nullopt;
        if (const auto* ca = LookupClassConstArrayParam(*id, sidx, fb))
          return st.AppendClassArrayParam(*ca), std::nullopt;
        if (const auto scid = ResolveScopedClassTarget(*id, sidx);
            scid && scid->Index() < design_.classes.size() &&
            resolve_class_member(design_.classes[scid->Index()], id->name, st))
          return std::nullopt;
        const std::string_view scope_lbl = !id->package_scope.empty()
                                               ? std::string_view(id->package_scope)
                                               : std::string_view(id->scope_chain.back().name);
        return fmt::format("unknown identifier '{}::{}' in {}", scope_lbl, id->name, fn);
      }
      bool resolved = false;
      if (fb) {
        if (const auto* ca = FindPtr(fb->local_array_params, id->name))
          st.AppendClassArrayParam(*ca), resolved = true;
        else if (const auto* lv = FindPtr(fb->local_val_params, id->name))
          st.PushWidth(lv->Width()), resolved = true;
        else if (const auto* sv = FindPtr(fb->local_str_params, id->name))
          st.PushConstValue(lang::ConstValue{*sv}), resolved = true;
        else if (fb->local_real_params.contains(id->name))
          resolved = true;
        else if (const auto* slot = FindPtr(fb->slot_by_name, id->name);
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
        } else if (const auto* aid = FindPtr(fb->static_arrays, id->name); aid && aid->IsValid())
          st.AppendSimArray(design_.arrays[aid->Index()], FindPtr(fb->static_types, id->name)),
              resolved = true;
        else if (const auto* sid = FindPtr(fb->static_signals, id->name); sid && sid->IsValid())
          st.AppendSimSignal(design_.signals[sid->Index()], FindPtr(fb->static_types, id->name)),
              resolved = true;
      }
      if (!resolved)
        if (const auto* td = FindPtr(block_typedefs_, id->name))
          st.AppendResolvedType(*td, true), is_type_only = true, resolved = true;
      auto pkg_cb = [&](const std::string& p) {
        return resolve_pkg_ident(p, id->name, st, is_type_only);
      };
      if (!resolved)
        resolved = ForEachLocalImportPkg(id->name, pkg_cb, fb);
      if (!resolved && current_class_.IsValid() && current_class_.Index() < design_.classes.size())
        resolved = resolve_class_member(design_.classes[current_class_.Index()], id->name, st);
      if (!resolved && !pkg_ctx.empty())
        resolved = resolve_pkg_with_imports(pkg_ctx, id->name, st, is_type_only);
      if (!resolved && sidx && *sidx < scopes_.size())
        resolved = resolve_scope_ident(*sidx, id->name, st, is_type_only);
      if (!resolved)
        resolved = resolve_pkg_ident("$unit", id->name, st, is_type_only);
      if (!resolved)
        resolved = ForEachImportPkg(&elab_.unit_imports, id->name, pkg_cb);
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
      if (!st.dims.empty())
        st.dims.erase(st.dims.begin()), st.unpacked_count -= (st.unpacked_count > 0u ? 1u : 0u);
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
        if (const auto hi = EvalStaticI64(*sl->lhs, eval_sidx, fb),
            lo = EvalStaticI64(*sl->rhs, eval_sidx, fb);
            hi && lo)
          span = (*hi >= *lo) ? (*hi - *lo + 1) : (*lo - *hi + 1);
      } else if (sl->rhs)
        if (const auto rw = EvalStaticI64(*sl->rhs, eval_sidx, fb); rw && *rw > 0)
          span = *rw;
      if (!st.dims.empty())
        (st.dims.size() == 1u && st.unpacked_count == 0u && span <= 1)
            ? st.dims.clear()
            : void(st.dims.front() = DimEntry{.left = span - 1, .right = 0});
      else if (span > 1)
        st.PushPacked(span - 1, 0);
      return std::nullopt;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node)) {
      if (const auto chain = TryResolveStructMemberChain(expr, sidx, fb);
          chain && chain->leaf_field)
        return st.AppendStructField(*chain->leaf_field), std::nullopt;
      std::vector<std::string_view> fields;
      const lang::Expr* cur_e = &expr;
      for (const lang::MemberExpr* cm = nullptr;
           cur_e && (cm = std::get_if<lang::MemberExpr>(&cur_e->node)); cur_e = cm->base.get())
        fields.push_back(cm->member);
      if (cur_e != nullptr) {
        const lang::Expr* root_e = cur_e;
        for (const lang::IndexExpr* rix = nullptr;
             (rix = std::get_if<lang::IndexExpr>(&root_e->node)) && rix->base;)
          root_e = rix->base.get();
        if (const auto* rid = std::get_if<lang::IdentExpr>(&root_e->node)) {
          if (const auto rrt = lookup_root_struct_type(*rid); rrt && !rrt->struct_fields.empty())
            if (const auto* leaf = WalkStructFields(*rrt, fields))
              return st.AppendStructField(*leaf), std::nullopt;
          if (root_e == cur_e) {
            const std::shared_ptr<const lang::AggregateConstValue>* ap = nullptr;
            if (!rid->package_scope.empty())
              ap = (rid->package_scope == "$unit")
                       ? (elab_.unit_scope ? FindPtr(elab_.unit_scope->aggregate_params, rid->name)
                                           : nullptr)
                       : FindNestedPtr(elab_.package_aggregate_params, rid->package_scope,
                                       rid->name);
            else if (!pkg_ctx.empty())
              ap = FindNestedPtr(elab_.package_aggregate_params, pkg_ctx, rid->name);
            else if (active_gen_ctx_ && active_gen_ctx_->aggregate_params.contains(rid->name))
              ap = FindPtr(active_gen_ctx_->aggregate_params, rid->name);
            else if (sidx && *sidx < scopes_.size() && scopes_[*sidx].elab)
              ap = scopes_[*sidx].elab->FindAggregateParam(rid->name);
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
        const ir::SimClassDef* mcdef = ResolveExprClassDef(*mem->base, sidx, fb);
        if (!mcdef)
          mcdef = InferClassDefOfExpr(*mem->base, sidx, fb);
        if (mcdef && resolve_class_member(*mcdef, mem->member, st))
          return std::nullopt;
        const lang::Expr* vbase = mem->base.get();
        for (const lang::IndexExpr* vix = nullptr;
             (vix = std::get_if<lang::IndexExpr>(&vbase->node)) && vix->base;)
          vbase = vix->base.get();
        auto vif_of = [](const lang::ResolvedType* rt) -> std::string {
          return (rt && rt->kind == lang::BaseTypeKind::kVirtualInterface) ? rt->type_name : "";
        };
        auto cls_vif = [&](ClassId c, std::string_view fname) -> std::string {
          for (uint32_t g = 0u; g < 32u && c.IsValid(); ++g) {
            if (c.Index() < class_field_types_.size())
              if (auto vn = vif_of(FindPtr(class_field_types_[c.Index()], std::string(fname)));
                  !vn.empty())
                return vn;
            if (c.Index() < class_ast_by_id_.size() && class_ast_by_id_[c.Index()])
              for (const lang::VarDecl& f : class_ast_by_id_[c.Index()]->fields)
                if (f.name == fname) {
                  if (f.type.kind == lang::BaseTypeKind::kVirtualInterface)
                    return f.type.type_name;
                  if (f.type.kind == lang::BaseTypeKind::kNamed)
                    if (auto frt = ResolveAstTypeQuick(f.type, sidx);
                        frt.kind == lang::BaseTypeKind::kVirtualInterface)
                      return frt.type_name;
                }
            c = (c.Index() < design_.classes.size()) ? design_.classes[c.Index()].base_class
                                                     : ClassId::Invalid();
          }
          return {};
        };
        std::string iface_name;
        if (const auto* bid = std::get_if<lang::IdentExpr>(&vbase->node);
            bid && bid->package_scope.empty() && bid->scope_chain.empty()) {
          if (fb && (iface_name = vif_of(FindPtr(fb->type_by_name, bid->name))).empty())
            iface_name = vif_of(FindPtr(fb->static_types, bid->name));
          if (iface_name.empty() && current_class_.IsValid())
            iface_name = cls_vif(current_class_, bid->name);
          if (iface_name.empty() && sidx && *sidx < scopes_.size())
            iface_name = vif_of(FindPtr(scopes_[*sidx].signal_types, bid->name));
        } else if (const auto* bm = std::get_if<lang::MemberExpr>(&vbase->node); bm && bm->base) {
          if (const ir::SimClassDef* cdef = ResolveExprClassDef(*bm->base, sidx, fb))
            iface_name = cls_vif(cdef->id, bm->member);
          else if (const auto ts = ResolveHierarchicalScopeTarget(*bm->base, sidx, fb);
                   ts && *ts < scopes_.size())
            iface_name = vif_of(FindPtr(scopes_[*ts].signal_types, bm->member));
        }
        if (!iface_name.empty()) {
          std::string base_iface = iface_name;
          if (const size_t p = base_iface.find_first_of("#."); p != std::string::npos)
            base_iface.resize(p);
          for (const std::string& k : {iface_name, base_iface})
            if (const auto* is = FindPtr(iface_scope_by_module_, k);
                is && *is < scopes_.size() &&
                resolve_scope_ident(*is, mem->member, st, is_type_only))
              return std::nullopt;
          if (const auto* mp = FindPtr(elab_.module_decls, base_iface); mp && *mp) {
            auto append_decl = [&](const lang::DataType& dt, const auto& udims) {
              using K = lang::RangeDim::Kind;
              for (const lang::RangeDim& ud : udims) {
                if (ud.kind == K::kDynamic || ud.kind == K::kQueue || ud.kind == K::kAssociative)
                  st.PushDynKind(ud.kind);
                else if (ud.kind == K::kSize && ud.msb) {
                  const int64_t sz = eval_i(*ud.msb);
                  ++st.unpacked_count, st.AddDim(0, sz > 0 ? sz - 1 : -1, sz <= 0);
                } else if (ud.msb && ud.lsb)
                  ++st.unpacked_count, st.AddDim(eval_i(*ud.msb), eval_i(*ud.lsb));
              }
              st.AppendResolvedType(ResolveDataTypeFull(dt, sidx), true);
            };
            for (const lang::PortDecl& p : (*mp)->ports)
              if (p.name == mem->member)
                return append_decl(p.type, p.unpacked_dims), std::nullopt;
            for (const lang::ModuleItem& item : (*mp)->items) {
              if (const auto* vd = std::get_if<lang::VarDecl>(&item.node);
                  vd && vd->name == mem->member)
                return append_decl(vd->type, vd->unpacked_dims), std::nullopt;
              if (const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
                  pd && pd->name == mem->member)
                return append_decl(pd->type, pd->unpacked_dims), std::nullopt;
            }
          }
        }
      }
      return fmt::format("unknown member '{}' in {}", mem->member, fn);
    }
    if (auto cv = EvalStaticLogic(expr, eval_sidx, fb))
      return st.PushWidth(cv->Width()), std::nullopt;
    return st.PushWidth(InferAstExprWidth(expr, eval_sidx, fb)), std::nullopt;
  };

  if (auto err = resolve_expr_dims(resolve_expr_dims, *call.args[0]))
    return out.error_msg = std::move(*err), out;
  out.resolved = true;
  if (is_dim_count)
    return out.const_value = Logic4::FromI64(
               32u, static_cast<int64_t>(fn == "$dimensions" ? st.dims.size() : st.unpacked_count),
               true),
           out;

  std::optional<int64_t> dim_arg = 1;
  bool dim_unknown = false, dim_runtime = false;
  if (call.args.size() == 2u) {
    dim_arg = std::nullopt;
    if (ExprReferencesLocal(*call.args[1], fb))
      dim_runtime = true;
    else if (auto dv = EvalStaticLogic(*call.args[1], eval_sidx, fb)) {
      if (!dv->IsKnown())
        dim_unknown = true;
      else if (auto u = dv->Resize(64u, dv->IsSigned()).ToU64())
        dim_arg = static_cast<int64_t>(*u);
    } else
      dim_runtime = true;
  }
  if (dim_runtime) {
    if (is_type_only)
      for (DimEntry& d : st.dims)
        d.is_dyn = false;
    return out.needs_runtime_dim = true, out.static_dims = std::move(st.dims), out;
  }
  if (dim_unknown || !dim_arg || *dim_arg < 1 || static_cast<size_t>(*dim_arg) > st.dims.size())
    return out.const_value = Logic4::AllX(32u, true), out;
  const DimEntry& d = st.dims[static_cast<size_t>(*dim_arg - 1)];
  if (d.is_dyn && !is_type_only) {
    if (d.dyn_kind == ir::HvlKind::kAssocArray)
      return (fn == "$size" && *dim_arg == 1) ? (out.dyn_dim1 = ir::HvlKind::kAssocArray, out)
                                              : (out.const_value = Logic4::AllX(32u, true), out);
    if (fn == "$left" || fn == "$low" || fn == "$increment")
      return out.const_value = Logic4::FromI64(32u, fn == "$increment" ? -1 : 0, true), out;
    if (*dim_arg == 1)
      return out.dyn_dim1 = d.dyn_kind, out;
  }
  return out.const_value = EvalQueryDimLogic(fn, d), out;
}

}  // namespace svpp::frontend::detail
