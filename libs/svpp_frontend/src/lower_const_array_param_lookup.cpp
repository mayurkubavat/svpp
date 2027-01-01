/**
 * @file lower_const_array_param_lookup.cpp
 * @brief Lookup, collection lowering, and aggregate conversion helpers for constant
 * unpacked-array `parameter`/`localparam` declarations.
 */
#include <algorithm>
#include <bit>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

thread_local std::unordered_set<const lang::ParamDecl*> g_active_const_array_decls;

std::optional<Logic4> PackStructAggregateToLogic(const lang::AggregateConstValue& agg,
                                                 const lang::ResolvedType& rt, uint32_t depth = 0u) {
  if (depth > 16u || rt.struct_fields.empty() || rt.width == 0u) {
    return std::nullopt;
  }
  const auto* sv = agg.AsStruct();
  if (sv == nullptr) {
    return std::nullopt;
  }
  Logic4 out = rt.four_state ? Logic4::AllX(rt.width, rt.is_signed)
                             : Logic4::Zero(rt.width, rt.is_signed);
  auto pack_fields = [&](auto&& self, const auto& cur_sv,
                         const std::vector<lang::ResolvedStructField>& fields,
                         uint32_t base_lsb) -> bool {
    for (const auto& sf : fields) {
      const lang::AggregateConstValue* fv = nullptr;
      for (const auto& [fn, fval] : cur_sv.fields) {
        if (fn == sf.name) {
          fv = &fval;
          break;
        }
      }
      if (fv == nullptr) continue;
      if (const auto* sub_sv = fv->AsStruct(); sub_sv != nullptr && !sf.sub_fields.empty()) {
        if (!self(self, *sub_sv, sf.sub_fields, base_lsb + sf.lsb_offset)) return false;
      } else if (const auto* lv = fv->AsLogic(); lv != nullptr) {
        Logic4 r = lv->Resize(sf.width, lv->IsSigned());
        if (!sf.four_state) r = r.ToTwoState();
        for (uint32_t b = 0u; b < sf.width && (base_lsb + sf.lsb_offset + b) < out.Width(); ++b) {
          out.SetBit(base_lsb + sf.lsb_offset + b, r.Bit(b));
        }
      } else {
        return false;
      }
    }
    return true;
  };
  if (!pack_fields(pack_fields, *sv, rt.struct_fields, 0u)) {
    return std::nullopt;
  }
  return out;
}

std::optional<ClassConstArrayParam> ClassConstArrayFromAggregate(
    const lang::AggregateConstValue& agg, const lang::ResolvedType* ert) {
  const auto* av = agg.AsArray();
  if (av == nullptr) {
    return std::nullopt;
  }
  ClassConstArrayParam out;
  out.left = av->left_bound;
  out.right = av->EffectiveRightBound();
  if (ert != nullptr) {
    out.is_four_state = ert->four_state;
    out.elem_type = *ert;
  }
  std::vector<std::pair<int64_t, int64_t>> dims;
  const lang::ArrayValue* cur = av;
  while (cur != nullptr && dims.size() < 16u) {
    dims.emplace_back(cur->left_bound, cur->EffectiveRightBound());
    cur = (!cur->elements.empty()) ? cur->elements[0].AsArray() : nullptr;
  }
  auto convert_leaf = [&](const lang::AggregateConstValue& el) -> std::optional<lang::ConstValue> {
    if (auto cv = lang::ToConstValue(el); cv.has_value()) {
      return cv;
    }
    if (ert != nullptr && !ert->struct_fields.empty()) {
      if (auto packed = PackStructAggregateToLogic(el, *ert); packed.has_value()) {
        return lang::ConstValue(std::move(*packed));
      }
    }
    return std::nullopt;
  };
  if (dims.size() >= 2u) {
    auto flatten = [&](auto&& self, const lang::ArrayValue& node, size_t d) -> bool {
      const auto [exp_l, exp_r] = dims[d];
      const uint64_t exp_diff = (exp_l <= exp_r)
                                    ? (static_cast<uint64_t>(exp_r) - static_cast<uint64_t>(exp_l))
                                    : (static_cast<uint64_t>(exp_l) - static_cast<uint64_t>(exp_r));
      if (node.left_bound != exp_l || node.EffectiveRightBound() != exp_r ||
          node.elements.size() != exp_diff + 1u) {
        return false;
      }
      if (d + 1u == dims.size()) {
        for (const auto& el : node.elements) {
          if (out.elems.size() >= 4096u) return false;
          auto cv = convert_leaf(el);
          if (!cv.has_value()) return false;
          out.elems.push_back(std::move(*cv));
        }
        return true;
      }
      for (const auto& el : node.elements) {
        const auto* sub = el.AsArray();
        if (sub == nullptr || !self(self, *sub, d + 1u)) return false;
      }
      return true;
    };
    if (!flatten(flatten, *av, 0u)) {
      return std::nullopt;
    }
    out.dims = std::move(dims);
    return out;
  }
  out.elems.reserve(std::min<size_t>(av->elements.size(), 4096u));
  for (const auto& el : av->elements) {
    if (out.elems.size() >= 4096u) return std::nullopt;
    if (auto cv = convert_leaf(el); cv.has_value()) {
      out.elems.push_back(std::move(*cv));
    }
  }
  return out;
}

}  // namespace

struct ScopedConstArrayDeclGuard {
  const lang::ParamDecl* decl = nullptr;
  bool acquired = false;

  explicit ScopedConstArrayDeclGuard(const lang::ParamDecl* pd) : decl(pd) {
    if (decl != nullptr) {
      acquired = g_active_const_array_decls.insert(decl).second;
    }
  }
  ~ScopedConstArrayDeclGuard() {
    if (acquired && decl != nullptr) {
      g_active_const_array_decls.erase(decl);
    }
  }
  ScopedConstArrayDeclGuard(const ScopedConstArrayDeclGuard&) = delete;
  ScopedConstArrayDeclGuard& operator=(const ScopedConstArrayDeclGuard&) = delete;
};

std::optional<ClassConstArrayParam> Lowerer::EvalParamDeclConstArray(
    const lang::ParamDecl& pd, std::optional<size_t> sidx, const std::string& pkg_scope) const {
  if (pd.is_type_param || pd.default_value == nullptr) {
    return std::nullopt;
  }
  const ScopedConstArrayDeclGuard cycle_guard(&pd);
  if (!cycle_guard.acquired) {
    return std::nullopt;
  }
  const ScopedActiveLocalFrame clear_fb(nullptr);
  const ScopedPkgCtx pg(current_pkg_ctx_, pkg_scope);
  const auto* udims = EffectiveUnpackedDims(pd.type, &pd.unpacked_dims, sidx);
  if (udims == nullptr || udims->empty()) {
    return std::nullopt;
  }
  const lang::ResolvedType ert = ResolveDataTypeFull(pd.type, sidx);
  if (udims->size() == 1u) {
    return EvalConstArrayLocalParam(ert, (*udims)[0], *pd.default_value,
                                    sidx.value_or(scopes_.size()), nullptr);
  }
  return EvalConstArrayLocalParamNd(ert, *udims, *pd.default_value, sidx.value_or(scopes_.size()),
                                    nullptr);
}

bool Lowerer::IsConstArrayIdentShadowedInLocalOrClass(const std::string& name,
                                                      const LocalFrameBuilder* fb) const {
  if (fb != nullptr) {
    if (fb->slot_by_name.contains(name) || fb->static_signals.contains(name) ||
        fb->static_arrays.contains(name) || fb->local_val_params.contains(name) ||
        fb->local_real_params.contains(name) || fb->local_str_params.contains(name)) {
      return true;
    }
  }
  auto check_class_non_array = [&](ClassId cid) -> bool {
    if (!cid.IsValid()) {
      return false;
    }
    if (cid.Index() < class_param_envs_.size()) {
      const ClassParamEnv& penv = class_param_envs_[cid.Index()];
      if (penv.val_params.contains(name) || penv.real_params.contains(name) ||
          penv.str_params.contains(name)) {
        return true;
      }
    }
    if (cid.Index() < design_.classes.size()) {
      const ir::SimClassDef& cls = design_.classes[cid.Index()];
      if (cls.field_index.contains(name) || cls.static_fields.contains(name)) {
        return true;
      }
    }
    return false;
  };
  if (current_class_.IsValid()) {
    ClassId walk = current_class_;
    for (uint32_t d = 0u; d < 32u && walk.IsValid() && walk.Index() < design_.classes.size(); ++d) {
      if (check_class_non_array(walk)) {
        return true;
      }
      walk = design_.classes[walk.Index()].base_class;
    }
    bool enc_shadow = false;
    (void)ForEachEnclosingClass(current_class_, [&](ClassId enc) {
      if (check_class_non_array(enc)) {
        enc_shadow = true;
        return true;
      }
      return false;
    });
    if (enc_shadow) {
      return true;
    }
  }
  return false;
}

bool Lowerer::IsConstArrayIdentShadowedInModule(size_t sidx, const std::string& name) const {
  if (sidx >= scopes_.size()) {
    return false;
  }
  if (LookupScopeSignal(sidx, name).has_value() || LookupScopeArray(sidx, name).has_value() ||
      scopes_[sidx].inout_aliases.contains(name)) {
    return true;
  }
  if (active_gen_ctx_ != nullptr && active_gen_ctx_->params.contains(name)) {
    return true;
  }
  if (scopes_[sidx].elab != nullptr) {
    const auto& sb = scopes_[sidx].elab->Body();
    if (sb.params.contains(name) || sb.enum_constants.contains(name)) {
      return true;
    }
  }
  return false;
}

std::optional<ClassConstArrayParam> Lowerer::LookupModuleScopeConstArrayParam(
    size_t sidx, const std::string& name) const {
  if (sidx >= scopes_.size() || IsConstArrayIdentShadowedInModule(sidx, name)) {
    return std::nullopt;
  }
  const ScopeContext& ctx = scopes_[sidx];
  if (ctx.elab != nullptr && ctx.elab->decl != nullptr) {
    for (const lang::ModuleItem& item : ctx.elab->decl->items) {
      const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
      if (pd == nullptr || !pd->is_localparam || pd->name != name || pd->default_value == nullptr) {
        continue;
      }
      if (std::holds_alternative<lang::ConcatExpr>(pd->default_value->node) ||
          std::holds_alternative<lang::ReplicateExpr>(pd->default_value->node)) {
        if (auto ca = EvalParamDeclConstArray(*pd, sidx, {}); ca.has_value()) {
          return ca;
        }
      }
    }
  }
  const lang::ResolvedType* ert = nullptr;
  if (active_gen_ctx_ != nullptr) {
    if (const auto tit = active_gen_ctx_->param_types.find(name);
        tit != active_gen_ctx_->param_types.end()) {
      ert = &tit->second;
    }
  }
  if (ert == nullptr && ctx.elab != nullptr) {
    const auto& pt = ctx.elab->Body().param_types;
    if (const auto tit = pt.find(name); tit != pt.end()) {
      ert = &tit->second;
    }
  }
  if (active_gen_ctx_ != nullptr) {
    if (const auto it = active_gen_ctx_->aggregate_params.find(name);
        it != active_gen_ctx_->aggregate_params.end() && it->second != nullptr) {
      if (auto ca = ClassConstArrayFromAggregate(*it->second, ert); ca.has_value()) {
        return ca;
      }
    }
  }
  if (ctx.elab != nullptr) {
    const auto& agg_map = ctx.elab->Body().aggregate_params;
    if (const auto it = agg_map.find(name); it != agg_map.end() && it->second != nullptr) {
      if (auto ca = ClassConstArrayFromAggregate(*it->second, ert); ca.has_value()) {
        return ca;
      }
    }
  }
  const std::vector<lang::ConstValue>* av = nullptr;
  if (active_gen_ctx_ != nullptr) {
    if (const auto it = active_gen_ctx_->array_params.find(name);
        it != active_gen_ctx_->array_params.end()) {
      av = &it->second;
    }
  }
  if (av == nullptr && ctx.elab != nullptr) {
    const auto& ap = ctx.elab->Body().array_params;
    if (const auto it = ap.find(name); it != ap.end()) {
      av = &it->second;
    }
  }
  if (av != nullptr && !av->empty()) {
    ClassConstArrayParam out;
    out.elems = *av;
    out.left = 0;
    out.right = static_cast<int64_t>(av->size()) - 1;
    if (ert != nullptr) {
      out.is_four_state = ert->four_state;
      out.elem_type = *ert;
    }
    return out;
  }
  if (ctx.elab != nullptr) {
    if (ctx.elab->decl != nullptr) {
      for (const lang::ModuleItem& item : ctx.elab->decl->items) {
        const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
        if (pd == nullptr || pd->name != name) {
          continue;
        }
        if (auto ca = EvalParamDeclConstArray(*pd, sidx, {}); ca.has_value()) {
          return ca;
        }
      }
    }
  }
  return std::nullopt;
}

ir::IrExprPtr Lowerer::LowerClassConstArrayToCollection(const ClassConstArrayParam& arr,
                                                        SourceLoc loc) const {
  ir::CollectionLitIrExpr clit;
  clit.kind = ir::HvlKind::kDynArray;
  const bool is_str = (arr.elem_type.kind == lang::BaseTypeKind::kString) ||
                      (arr.elem_type.width == 0u && !arr.elems.empty() &&
                       std::holds_alternative<std::string>(arr.elems[0]));
  if (is_str) {
    clit.elem_width = 64u;
    clit.elem_is_string = true;
  } else if (arr.elem_type.kind == lang::BaseTypeKind::kReal) {
    clit.elem_width = 64u;
  } else if (arr.elem_type.width > 0u) {
    clit.elem_width = arr.elem_type.width;
    clit.elem_signed = arr.elem_type.is_signed;
  } else if (!arr.elems.empty()) {
    if (const auto* lv = std::get_if<Logic4>(&arr.elems[0])) {
      clit.elem_width = lv->Width();
      clit.elem_signed = lv->IsSigned();
    } else if (std::holds_alternative<double>(arr.elems[0])) {
      clit.elem_width = 64u;
    }
  }
  clit.elems.reserve(arr.elems.size());
  for (const lang::ConstValue& el : arr.elems) {
    if (const auto* lv = std::get_if<Logic4>(&el)) {
      clit.elems.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc}));
    } else if (const auto* sv = std::get_if<std::string>(&el)) {
      clit.elems.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc}));
    } else if (const auto* rv = std::get_if<double>(&el)) {
      clit.elems.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc}));
    }
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
}

Result<ir::BlockIrStmt> Lowerer::LowerFixedArrayFromConstParam(ArrayId aid,
                                                               const ClassConstArrayParam& ca,
                                                               bool non_blocking,
                                                               SourceLoc loc) const {
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  const auto* hint = scopes_[arr.scope.Index()].FindDirectArrayElemType(arr.name);
  const bool elem_is_real = hint != nullptr && hint->kind == lang::BaseTypeKind::kReal;
  if (arr.dims.size() != 1u) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    "constant array parameter assignment requires 1-D fixed unpacked array", loc));
  }
  const ir::ArrayDimInfo& dim = arr.dims[0];
  const bool asc = dim.left <= dim.right;
  const size_t n = std::min<size_t>(dim.count, ca.elems.size());
  ir::BlockIrStmt blk;
  blk.stmts.reserve(n);
  for (size_t i = 0u; i < n; ++i) {
    const int64_t sv_idx =
        asc ? (dim.left + static_cast<int64_t>(i)) : (dim.left - static_cast<int64_t>(i));
    ir::ArrayLval alv;
    alv.array = aid;
    alv.indices.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromI64(32u, sv_idx, true)}, .loc = loc}));
    ir::IrExprPtr val;
    if (const auto* lv = std::get_if<Logic4>(&ca.elems[i])) {
      val =
          std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
    } else if (const auto* rv = std::get_if<double>(&ca.elems[i])) {
      val = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc});
    } else if (const auto* sv = std::get_if<std::string>(&ca.elems[i])) {
      val = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
    } else {
      continue;
    }
    blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.non_blocking = non_blocking,
                                 .lhs = ir::IrLvalue{.target = std::make_unique<ir::ArrayLval>(
                                                         std::move(alv)),
                                                     .width = arr.elem_width,
                                                     .is_signed = arr.elem_signed,
                                                     .four_state = arr.elem_four_state,
                                                     .is_real = elem_is_real},
                                 .rhs = std::move(val)},
        .loc = loc}));
  }
  return blk;
}

std::shared_ptr<const lang::AggregateConstValue> ClassConstArrayToAggregate(
    const ClassConstArrayParam& ca) {
  lang::ArrayValue av;
  av.left_bound = static_cast<int32_t>(ca.left);
  av.right_bound = static_cast<int32_t>(ca.right);
  av.elements.reserve(ca.elems.size());
  for (const lang::ConstValue& el : ca.elems) {
    av.elements.push_back(lang::FromConstValue(el));
  }
  return std::make_shared<const lang::AggregateConstValue>(
      lang::AggregateConstValue::MakeArray(std::move(av)));
}

void Lowerer::PopulateClassArrayParamFromAggregate(ClassParamEnv& penv, const std::string& name,
                                                   const lang::ResolvedType& elem_rt,
                                                   const lang::AggregateConstValue& agg) const {
  const auto* av = agg.AsArray();
  if (av == nullptr) {
    return;
  }
  ClassConstArrayParam ca;
  ca.left = av->left_bound;
  ca.right = av->EffectiveRightBound();
  ca.is_four_state = elem_rt.four_state;
  ca.elem_type = elem_rt;
  ca.elems.reserve(av->elements.size());
  for (const auto& el : av->elements) {
    if (auto cv = lang::ToConstValue(el); cv.has_value()) {
      ca.elems.push_back(std::move(*cv));
    }
  }
  if (!ca.elems.empty() || av->elements.empty()) {
    penv.array_params.insert_or_assign(name, std::move(ca));
  }
}

std::optional<ClassConstArrayParam> Lowerer::LookupConstArrayParamForExpr(
    const lang::Expr& rhs, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    const std::string& pkg_ctx) const {
  if (const auto* mem = std::get_if<lang::MemberExpr>(&rhs.node);
      mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      ClassId walk = cdef->id;
      for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
        if (walk.Index() < class_param_envs_.size()) {
          const auto& aparams = class_param_envs_[walk.Index()].array_params;
          if (const auto it = aparams.find(mem->member); it != aparams.end()) {
            return it->second;
          }
        }
        if (walk.Index() >= design_.classes.size()) {
          break;
        }
        const ir::SimClassDef& cls = design_.classes[walk.Index()];
        if (cls.field_index.contains(mem->member) || cls.static_fields.contains(mem->member)) {
          return std::nullopt;
        }
        walk = cls.base_class;
      }
    }
    return std::nullopt;
  }
  const auto* rid = std::get_if<lang::IdentExpr>(&rhs.node);
  if (rid == nullptr) {
    return std::nullopt;
  }
  const bool is_unqual = rid->package_scope.empty() && rid->scope_chain.empty();
  if (!is_unqual) {
    if (const auto* ca = LookupClassConstArrayParam(*rid, sidx, fb); ca != nullptr) {
      return *ca;
    }
  }
  std::optional<ClassConstArrayParam> found;
  auto probe_pkg = [&](const std::string& p) -> bool {
    if (p == "$unit") {
      if ((elab_.unit_scope != nullptr && elab_.unit_scope->params.contains(rid->name)) ||
          elab_.unit_enums.contains(rid->name)) {
        return false;
      }
      if (elab_.unit_scope != nullptr) {
        if (const auto it = elab_.unit_scope->aggregate_params.find(rid->name);
            it != elab_.unit_scope->aggregate_params.end() && it->second != nullptr) {
          const auto tit = elab_.unit_scope->param_types.find(rid->name);
          const lang::ResolvedType* ert =
              (tit != elab_.unit_scope->param_types.end()) ? &tit->second : nullptr;
          found = ClassConstArrayFromAggregate(*it->second, ert);
          return found.has_value();
        }
        if (const auto it = elab_.unit_scope->array_params.find(rid->name);
            it != elab_.unit_scope->array_params.end() && !it->second.empty()) {
          found = ClassConstArrayParam{
              .elems = it->second, .left = 0, .right = static_cast<int64_t>(it->second.size()) - 1};
          return true;
        }
      }
      for (const lang::ModuleItem& item : unit_items_) {
        const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
        if (pd != nullptr && pd->name == rid->name) {
          if (found = EvalParamDeclConstArray(*pd, sidx, {}); found.has_value()) {
            return true;
          }
        }
      }
      return false;
    }
    if (const auto pit = elab_.package_aggregate_params.find(p);
        pit != elab_.package_aggregate_params.end()) {
      if (const auto it = pit->second.find(rid->name);
          it != pit->second.end() && it->second != nullptr) {
        const lang::ResolvedType* ert = nullptr;
        lang::ResolvedType decl_ert;
        if (const auto ptit = elab_.package_param_types.find(p);
            ptit != elab_.package_param_types.end()) {
          if (const auto tit = ptit->second.find(rid->name); tit != ptit->second.end()) {
            ert = &tit->second;
          }
        }
        if (ert == nullptr || ert->struct_fields.empty()) {
          if (const auto pdit = elab_.packages.find(p);
              pdit != elab_.packages.end() && pdit->second != nullptr) {
            for (const lang::ModuleItem& item : pdit->second->items) {
              const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
              if (pd != nullptr && pd->name == rid->name) {
                const ScopedPkgCtx pg(current_pkg_ctx_, p);
                decl_ert = ResolveDataTypeFull(pd->type, sidx);
                if (!decl_ert.struct_fields.empty() || ert == nullptr) {
                  ert = &decl_ert;
                }
                break;
              }
            }
          }
        }
        found = ClassConstArrayFromAggregate(*it->second, ert);
        if (found.has_value() && !found->elems.empty()) {
          return true;
        }
        found.reset();
      }
    }
    if (const auto pdit = elab_.packages.find(p);
        pdit != elab_.packages.end() && pdit->second != nullptr) {
      for (const lang::ModuleItem& item : pdit->second->items) {
        const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
        if (pd != nullptr && pd->name == rid->name) {
          if (found = EvalParamDeclConstArray(*pd, sidx, p); found.has_value()) {
            return true;
          }
        }
      }
    }
    return false;
  };
  std::unordered_set<std::string> visited;
  auto search_pkg = [&](const std::string& p, bool unexp) {
    if (unexp) {
      visited.clear();
    }
    return VisitPackageGraph(elab_, p, rid->name, visited, 0u, unexp, probe_pkg);
  };
  if (!rid->package_scope.empty() && rid->scope_chain.size() <= 1u) {
    (void)search_pkg(rid->package_scope, false);
    return found;
  }
  if (!rid->package_scope.empty() || !rid->scope_chain.empty()) {
    return std::nullopt;
  }
  if (fb != nullptr &&
      (fb->slot_by_name.contains(rid->name) || fb->static_signals.contains(rid->name) ||
       fb->static_arrays.contains(rid->name) || fb->local_val_params.contains(rid->name) ||
       fb->local_real_params.contains(rid->name) || fb->local_str_params.contains(rid->name))) {
    return std::nullopt;
  }
  if (fb != nullptr) {
    if (const auto lit = fb->local_array_params.find(rid->name);
        lit != fb->local_array_params.end()) {
      return lit->second;
    }
  }
  if (ForEachLocalImportPkg(
          rid->name, [&](const std::string& p) { return search_pkg(p, false); }, fb)) {
    return found;
  }
  if (const auto* ca = LookupClassConstArrayParam(*rid, sidx, fb); ca != nullptr) {
    return *ca;
  }
  if (IsConstArrayIdentShadowedInLocalOrClass(rid->name, fb)) {
    return std::nullopt;
  }
  const std::string eff_pkg =
      !pkg_ctx.empty()
          ? pkg_ctx
          : (!current_pkg_ctx_.empty()
                 ? current_pkg_ctx_
                 : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                        ? class_pkg_by_id_[current_class_.Index()]
                        : std::string{}));
  if (!eff_pkg.empty() && search_pkg(eff_pkg, true)) {
    return found;
  }
  if (sidx.has_value() && *sidx < scopes_.size() && eff_pkg.empty()) {
    if (IsConstArrayIdentShadowedInModule(*sidx, rid->name)) {
      return std::nullopt;
    }
    if (auto mod_ca = LookupModuleScopeConstArrayParam(*sidx, rid->name); mod_ca.has_value()) {
      return mod_ca;
    }
    if (scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
      for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == rid->name) &&
            search_pkg(imp->package_name, false)) {
          return found;
        }
      }
    }
  }
  if ((elab_.unit_scope != nullptr && elab_.unit_scope->params.contains(rid->name)) ||
      elab_.unit_enums.contains(rid->name)) {
    return std::nullopt;
  }
  if (probe_pkg("$unit")) {
    return found;
  }
  for (const lang::ImportDecl& imp : elab_.unit_imports) {
    if ((imp.symbol_name == "*" || imp.symbol_name == rid->name) &&
        search_pkg(imp.package_name, false)) {
      return found;
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
