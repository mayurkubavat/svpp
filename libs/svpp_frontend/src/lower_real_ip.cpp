/**
 * @file lower_real_ip.cpp
 * @brief 2D packed/array-parameter indexing, package/`$unit` globals, HVL argument lowering, and
 * real-IP compatibility helpers.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

bool IsShadowedInFrame(const LocalFrameBuilder* fb, const lang::IdentExpr& id) noexcept {
  return fb != nullptr && id.scope_chain.empty() && id.package_scope.empty() &&
         (fb->slot_by_name.contains(id.name) || fb->static_signals.contains(id.name) ||
          fb->static_arrays.contains(id.name));
}

bool IsShadowedInClass(ClassId cur_cls, const std::vector<ir::SimClassDef>& classes,
                       const std::string& name) noexcept {
  ClassId walk = cur_cls;
  for (uint32_t d = 0u; d < 32u && walk.IsValid() && walk.Index() < classes.size(); ++d) {
    const ir::SimClassDef& cls = classes[walk.Index()];
    if (cls.field_index.contains(name) || cls.static_fields.contains(name)) {
      return true;
    }
    walk = cls.base_class;
  }
  return false;
}

template <typename Fn>
bool VisitPackageGraph(const lang::ElaboratedDesign& elab, const std::string& start_pkg,
                       const std::string& sym, std::unordered_set<std::string>& visited,
                       uint32_t depth, bool allow_unexported_imports, Fn&& fn) {
  if (start_pkg.empty() || depth > 8u || !visited.insert(start_pkg).second) {
    return false;
  }
  if (fn(start_pkg)) {
    return true;
  }
  const auto pit = elab.packages.find(start_pkg);
  if (pit == elab.packages.end() || pit->second == nullptr) {
    return false;
  }
  const auto& items = pit->second->items;
  bool follow_imports = allow_unexported_imports;
  for (const lang::ModuleItem& item : items) {
    if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
        exp != nullptr && exp->package_name == "*" &&
        (exp->symbol_name == "*" || exp->symbol_name == sym)) {
      follow_imports = true;
    }
  }
  for (const lang::ModuleItem& item : items) {
    if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
        follow_imports && imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == sym)) {
      if (VisitPackageGraph(elab, imp->package_name, sym, visited, depth + 1u, false, fn)) {
        return true;
      }
    } else if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
               exp != nullptr && exp->package_name != "*" &&
               (exp->symbol_name == "*" || exp->symbol_name == sym)) {
      if (VisitPackageGraph(elab, exp->package_name, sym, visited, depth + 1u, false, fn)) {
        return true;
      }
    }
  }
  return false;
}

struct PkgSearchCtx {
  const lang::ElaboratedDesign& elab;
  const std::vector<ScopeContext>& scopes;
  ClassId cur_cls;
  const std::vector<const lang::ClassDecl*>& class_asts;
  const std::vector<std::string>& class_pkgs;
  const std::vector<ir::SimClassDef>& classes;

  [[nodiscard]] std::string EffPkg(const std::string& pkg_ctx, const std::string& cur_pkg) const {
    if (!pkg_ctx.empty()) {
      return pkg_ctx;
    }
    if (!cur_pkg.empty()) {
      return cur_pkg;
    }
    if (cur_cls.IsValid() && cur_cls.Index() < class_pkgs.size()) {
      return class_pkgs[cur_cls.Index()];
    }
    return {};
  }

  template <typename Fn>
  bool Search(const lang::IdentExpr& id, std::optional<size_t> sidx, const std::string& eff_pkg,
              bool check_unit, bool check_unit_imports, Fn&& probe) const {
    std::unordered_set<std::string> visited;
    auto visit = [&](const std::string& p, bool allow_unexported) {
      return VisitPackageGraph(elab, p, id.name, visited, 0u, allow_unexported, probe);
    };
    if (!id.package_scope.empty()) {
      return visit(id.package_scope, false);
    }
    if (!eff_pkg.empty() && visit(eff_pkg, true)) {
      return true;
    }
    ClassId walk = cur_cls;
    for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
      if (walk.Index() < class_asts.size() && class_asts[walk.Index()] != nullptr) {
        for (const lang::ImportDecl& imp : class_asts[walk.Index()]->imports) {
          if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
              visit(imp.package_name, false)) {
            return true;
          }
        }
      }
      if (walk.Index() < class_pkgs.size() && !class_pkgs[walk.Index()].empty() &&
          visit(class_pkgs[walk.Index()], false)) {
        return true;
      }
      if (walk.Index() >= classes.size()) {
        break;
      }
      walk = classes[walk.Index()].base_class;
    }
    if (eff_pkg.empty() && sidx.has_value() && *sidx < scopes.size() &&
        scopes[*sidx].elab != nullptr && scopes[*sidx].elab->decl != nullptr) {
      for (const lang::ModuleItem& item : scopes[*sidx].elab->decl->items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name) &&
            visit(imp->package_name, false)) {
          return true;
        }
      }
    }
    if (eff_pkg.empty() && check_unit && probe("$unit")) {
      return true;
    }
    if (eff_pkg.empty() && check_unit_imports) {
      for (const lang::ImportDecl& imp : elab.unit_imports) {
        if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
            visit(imp.package_name, false)) {
          return true;
        }
      }
    }
    return false;
  }
};

struct ConstArrayRef {
  const std::vector<lang::ConstValue>* flat = nullptr;
  const lang::ArrayValue* agg = nullptr;
  const ClassConstArrayParam* cls_arr = nullptr;
  bool is_four_state = false;

  [[nodiscard]] bool Empty() const noexcept {
    if (cls_arr != nullptr) {
      return cls_arr->elems.empty();
    }
    return (flat != nullptr) ? flat->empty() : (agg == nullptr || agg->elements.empty());
  }
  [[nodiscard]] size_t Size() const noexcept {
    if (cls_arr != nullptr) {
      return cls_arr->elems.size();
    }
    return (flat != nullptr) ? flat->size() : (agg != nullptr ? agg->elements.size() : 0u);
  }
  [[nodiscard]] int64_t LeftBound() const noexcept {
    if (cls_arr != nullptr) {
      return cls_arr->left;
    }
    if (agg != nullptr) {
      return agg->left_bound;
    }
    return 0;
  }
  [[nodiscard]] int64_t RightBound() const noexcept {
    if (cls_arr != nullptr) {
      return cls_arr->right;
    }
    if (agg != nullptr) {
      return agg->EffectiveRightBound();
    }
    return (flat != nullptr && !flat->empty()) ? static_cast<int64_t>(flat->size()) - 1 : -1;
  }
  [[nodiscard]] std::optional<size_t> SlotOf(int64_t idx) const noexcept {
    if (cls_arr != nullptr) {
      const bool asc = cls_arr->left <= cls_arr->right;
      if (asc ? (idx < cls_arr->left || idx > cls_arr->right)
              : (idx > cls_arr->left || idx < cls_arr->right)) {
        return std::nullopt;
      }
      const auto slot = static_cast<size_t>(asc ? (idx - cls_arr->left) : (cls_arr->left - idx));
      return (slot < cls_arr->elems.size()) ? std::optional<size_t>{slot} : std::nullopt;
    }
    if (flat != nullptr) {
      return (idx >= 0 && static_cast<size_t>(idx) < flat->size())
                 ? std::optional<size_t>{static_cast<size_t>(idx)}
                 : std::nullopt;
    }
    return agg != nullptr ? agg->ResolveIndex(idx) : std::nullopt;
  }
  [[nodiscard]] const Logic4* LogicAt(size_t i) const noexcept {
    if (cls_arr != nullptr) {
      return (i < cls_arr->elems.size()) ? std::get_if<Logic4>(&cls_arr->elems[i]) : nullptr;
    }
    if (flat != nullptr) {
      return (i < flat->size()) ? std::get_if<Logic4>(&(*flat)[i]) : nullptr;
    }
    return (agg != nullptr && i < agg->elements.size()) ? agg->elements[i].AsLogic() : nullptr;
  }
  [[nodiscard]] const std::string* StrAt(size_t i) const noexcept {
    if (cls_arr != nullptr) {
      return (i < cls_arr->elems.size()) ? std::get_if<std::string>(&cls_arr->elems[i]) : nullptr;
    }
    if (flat != nullptr) {
      return (i < flat->size()) ? std::get_if<std::string>(&(*flat)[i]) : nullptr;
    }
    return (agg != nullptr && i < agg->elements.size()) ? agg->elements[i].AsString() : nullptr;
  }
  [[nodiscard]] int64_t SvIndexForSlot(size_t i) const noexcept {
    if (cls_arr != nullptr) {
      const int64_t step = (cls_arr->left <= cls_arr->right) ? 1 : -1;
      return cls_arr->left + static_cast<int64_t>(i) * step;
    }
    if (agg != nullptr) {
      const int64_t step = (agg->left_bound <= agg->EffectiveRightBound()) ? 1 : -1;
      return static_cast<int64_t>(agg->left_bound) + static_cast<int64_t>(i) * step;
    }
    return static_cast<int64_t>(i);
  }
};

ConstArrayRef FindConstArrayParam(const PkgSearchCtx& ctx,
                                  const std::vector<ClassParamEnv>& class_param_envs,
                                  std::optional<ClassId> scoped_cid, const lang::IdentExpr& bid,
                                  std::optional<size_t> sidx, const std::string& eff_pkg,
                                  const lang::GenerateContext* gen_ctx, const LocalFrameBuilder* fb,
                                  bool scope_shadowed) {
  auto lookup_in_class_chain = [&](ClassId start, bool stop_on_field) -> ConstArrayRef {
    ClassId walk = start;
    for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
      if (walk.Index() < class_param_envs.size()) {
        const auto& aparams = class_param_envs[walk.Index()].array_params;
        if (const auto it = aparams.find(bid.name); it != aparams.end()) {
          return {.cls_arr = &it->second, .is_four_state = it->second.is_four_state};
        }
      }
      if (walk.Index() >= ctx.classes.size()) {
        break;
      }
      const ir::SimClassDef& cls = ctx.classes[walk.Index()];
      if (stop_on_field &&
          (cls.field_index.contains(bid.name) || cls.static_fields.contains(bid.name))) {
        return {};
      }
      walk = cls.base_class;
    }
    return {};
  };

  if (!bid.package_scope.empty() || !bid.scope_chain.empty()) {
    if (scoped_cid.has_value()) {
      if (ConstArrayRef r = lookup_in_class_chain(*scoped_cid, true); !r.Empty()) {
        return r;
      }
    }
    if (!bid.scope_chain.empty() && bid.package_scope.empty()) {
      return {};
    }
  }
  const bool unqualified = bid.package_scope.empty() && bid.scope_chain.empty();
  if (unqualified) {
    if (IsShadowedInFrame(fb, bid)) {
      return {};
    }
    if (ctx.cur_cls.IsValid()) {
      if (ConstArrayRef r = lookup_in_class_chain(ctx.cur_cls, true); !r.Empty()) {
        return r;
      }
      if (IsShadowedInClass(ctx.cur_cls, ctx.classes, bid.name)) {
        return {};
      }
    }
  }
  auto is_4s = [&](const std::unordered_map<std::string, lang::ResolvedType>& ptypes) {
    const auto it = ptypes.find(bid.name);
    return it != ptypes.end() && it->second.four_state;
  };
  auto from_tbl = [&](const auto& tbl) -> ConstArrayRef {
    const bool fs = is_4s(tbl.param_types);
    if (const auto it = tbl.aggregate_params.find(bid.name);
        it != tbl.aggregate_params.end() && it->second != nullptr && it->second->AsArray()) {
      return {.agg = it->second->AsArray(), .is_four_state = fs};
    }
    if (const auto it = tbl.array_params.find(bid.name); it != tbl.array_params.end()) {
      return {.flat = &it->second, .is_four_state = fs};
    }
    return {};
  };
  if (unqualified && eff_pkg.empty() && sidx.has_value() && *sidx < ctx.scopes.size()) {
    if (gen_ctx != nullptr) {
      if (ConstArrayRef r = from_tbl(*gen_ctx); !r.Empty())
        return r;
    }
    if (scope_shadowed) {
      return {};
    }
    if (ctx.scopes[*sidx].elab != nullptr) {
      if (ConstArrayRef r = from_tbl(ctx.scopes[*sidx].elab->Body()); !r.Empty())
        return r;
    }
  }
  ConstArrayRef found;
  ctx.Search(bid, sidx, eff_pkg, true, true, [&](const std::string& pname) -> bool {
    if (pname == "$unit" && ctx.elab.unit_scope != nullptr) {
      found = from_tbl(*ctx.elab.unit_scope);
      return !found.Empty();
    }
    if (const auto pit = ctx.elab.package_aggregate_params.find(pname);
        pit != ctx.elab.package_aggregate_params.end()) {
      if (const auto it = pit->second.find(bid.name);
          it != pit->second.end() && it->second != nullptr && it->second->AsArray() != nullptr) {
        const auto ptit = ctx.elab.package_param_types.find(pname);
        const bool fs = (ptit != ctx.elab.package_param_types.end()) && is_4s(ptit->second);
        found = {.agg = it->second->AsArray(), .is_four_state = fs};
        return !found.Empty();
      }
    }
    return false;
  });
  return found;
}

}  // namespace

const std::vector<lang::ConstValue>* Lowerer::LookupScopeArrayParam(size_t sidx,
                                                                    const std::string& name) const {
  if (active_gen_ctx_ != nullptr) {
    if (const auto it = active_gen_ctx_->array_params.find(name);
        it != active_gen_ctx_->array_params.end()) {
      return &it->second;
    }
  }
  if (sidx < scopes_.size() && scopes_[sidx].elab != nullptr) {
    return scopes_[sidx].elab->FindArrayParam(name);
  }
  return nullptr;
}

ir::IrExprPtr Lowerer::TryLowerPackageConstIdent(const lang::IdentExpr& node,
                                                 std::optional<size_t> sidx,
                                                 const std::string& pkg_ctx, SourceLoc loc) const {
  auto lower_cv = [&](const lang::ConstValue& cv) -> ir::IrExprPtr {
    if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
    }
    if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
    }
    if (const auto* rv = std::get_if<double>(&cv); rv != nullptr) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc});
    }
    return nullptr;
  };
  auto lower_agg = [&](auto& self, const lang::AggregateConstValue& agg) -> ir::IrExprPtr {
    if (const auto cv = lang::ToConstValue(agg); cv.has_value()) {
      return lower_cv(*cv);
    }
    if (const auto* arr = agg.AsArray(); arr != nullptr) {
      ir::CollectionLitIrExpr clit;
      clit.kind = arr->is_queue ? ir::HvlKind::kQueue : ir::HvlKind::kDynArray;
      if (!arr->elements.empty()) {
        if (const auto* lv = arr->elements[0].AsLogic()) {
          clit.elem_width = lv->Width();
          clit.elem_signed = lv->IsSigned();
        } else if (arr->elements[0].IsString()) {
          clit.elem_width = 64u;
          clit.elem_is_string = true;
        }
      }
      for (const lang::AggregateConstValue& el : arr->elements) {
        if (auto ee = self(self, el); ee != nullptr) {
          clit.elems.push_back(std::move(ee));
        }
      }
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(clit), .loc = loc});
    }
    return nullptr;
  };
  const PkgSearchCtx ctx{
      elab_, scopes_, current_class_, class_ast_by_id_, class_pkg_by_id_, design_.classes};
  const std::string eff_pkg = ctx.EffPkg(pkg_ctx, current_pkg_ctx_);
  ir::IrExprPtr found;
  ctx.Search(node, sidx, eff_pkg, eff_pkg.empty(), true, [&](const std::string& pname) -> bool {
    if (pname == "$unit") {
      if (const auto upit = unit_params_.find(node.name); upit != unit_params_.end()) {
        if ((found = lower_cv(upit->second)) != nullptr)
          return true;
      }
      if (const auto ueit = elab_.unit_enums.find(node.name); ueit != elab_.unit_enums.end()) {
        found = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = ueit->second}, .loc = loc});
        return true;
      }
      if (elab_.unit_scope != nullptr) {
        if (const auto it = elab_.unit_scope->params.find(node.name);
            it != elab_.unit_scope->params.end()) {
          if ((found = lower_cv(it->second)) != nullptr)
            return true;
        }
        if (const auto it = elab_.unit_scope->aggregate_params.find(node.name);
            it != elab_.unit_scope->aggregate_params.end() && it->second != nullptr) {
          if ((found = lower_agg(lower_agg, *it->second)) != nullptr)
            return true;
        }
        if (const auto it = elab_.unit_scope->array_params.find(node.name);
            it != elab_.unit_scope->array_params.end() && !it->second.empty()) {
          ir::CollectionLitIrExpr clit;
          clit.kind = ir::HvlKind::kDynArray;
          if (const auto* lv = std::get_if<Logic4>(&it->second[0])) {
            clit.elem_width = lv->Width();
            clit.elem_signed = lv->IsSigned();
          } else if (std::holds_alternative<std::string>(it->second[0])) {
            clit.elem_width = 64u;
            clit.elem_is_string = true;
          }
          for (const lang::ConstValue& el : it->second) {
            if (auto ee = lower_cv(el); ee != nullptr)
              clit.elems.push_back(std::move(ee));
          }
          found = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(clit), .loc = loc});
          return true;
        }
      }
      if (node.package_scope.empty()) {
        if (const auto sid = LookupUnitVariable(node, loc); sid.has_value()) {
          found = std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::SignalReadExpr{.signal = *sid}, .loc = loc});
          return true;
        }
        return false;
      }
    }
    if (const auto pit = elab_.package_params.find(pname); pit != elab_.package_params.end()) {
      if (const auto it = pit->second.find(node.name); it != pit->second.end()) {
        if ((found = lower_cv(it->second)) != nullptr)
          return true;
      }
    }
    if (const auto eit = elab_.package_enums.find(pname); eit != elab_.package_enums.end()) {
      if (const auto it = eit->second.find(node.name); it != eit->second.end()) {
        found = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = it->second}, .loc = loc});
        return true;
      }
    }
    if (const auto sit = pkg_signals_.find(pname); sit != pkg_signals_.end()) {
      if (const auto it = sit->second.find(node.name); it != sit->second.end()) {
        found = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::SignalReadExpr{.signal = it->second}, .loc = loc});
        return true;
      }
    }
    if (const auto agit = elab_.package_aggregate_params.find(pname);
        agit != elab_.package_aggregate_params.end()) {
      if (const auto it = agit->second.find(node.name);
          it != agit->second.end() && it->second != nullptr) {
        if ((found = lower_agg(lower_agg, *it->second)) != nullptr)
          return true;
      }
    }
    return false;
  });
  return found;
}

std::optional<ir::IrLvalue> Lowerer::TryLowerPackageVarLval(const lang::IdentExpr& id,
                                                            std::optional<size_t> sidx,
                                                            SourceLoc loc) const {
  auto make_lval = [&](SignalId sid) -> ir::IrLvalue {
    const ir::SimSignal& s = design_.signals[sid.Index()];
    return ir::IrLvalue{
        .target = ir::SignalLval{.signal = sid, .slice = std::nullopt},
        .width = s.width,
        .is_signed = s.is_signed,
        .four_state = s.four_state,
        .is_real = s.is_real,
        .hvl_kind = s.hvl_kind,
        .class_id = s.class_id,
        .enum_id = s.enum_id,
    };
  };
  const PkgSearchCtx ctx{
      elab_, scopes_, current_class_, class_ast_by_id_, class_pkg_by_id_, design_.classes};
  SignalId found_sid = SignalId::Invalid();
  const bool hit = ctx.Search(
      id, sidx, ctx.EffPkg("", current_pkg_ctx_), false, false, [&](const std::string& pname) {
        if (const auto pit = pkg_signals_.find(pname); pit != pkg_signals_.end()) {
          if (const auto it = pit->second.find(id.name); it != pit->second.end()) {
            found_sid = it->second;
            return true;
          }
        }
        return false;
      });
  if (hit) {
    return make_lval(found_sid);
  }
  if (const auto sid = LookupUnitVariable(id, loc); sid.has_value()) {
    return make_lval(*sid);
  }
  return std::nullopt;
}

std::optional<Result<Logic4>> Lowerer::TryEvalConstArrayElem(const lang::IdentExpr& bid,
                                                             const lang::Expr& idx_expr,
                                                             size_t sidx,
                                                             const LocalFrameBuilder* fb) const {
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  const bool scope_shadowed =
      opt_sidx.has_value() && (LookupScopeSignal(*opt_sidx, bid.name).has_value() ||
                               LookupScopeArray(*opt_sidx, bid.name).has_value() ||
                               scopes_[*opt_sidx].inout_aliases.contains(bid.name));
  const PkgSearchCtx ctx{
      elab_, scopes_, current_class_, class_ast_by_id_, class_pkg_by_id_, design_.classes};
  const std::optional<ClassId> scoped_cid = (!bid.package_scope.empty() || !bid.scope_chain.empty())
                                                ? ResolveScopedClassTarget(bid, opt_sidx)
                                                : std::nullopt;
  const ConstArrayRef arr =
      FindConstArrayParam(ctx, class_param_envs_, scoped_cid, bid, opt_sidx,
                          ctx.EffPkg("", current_pkg_ctx_), active_gen_ctx_, fb, scope_shadowed);
  if (arr.Empty()) {
    return std::nullopt;
  }
  auto idx_res = EvalStaticI64(idx_expr, sidx, fb);
  if (!idx_res.has_value()) {
    return Result<Logic4>(std::unexpected(std::move(idx_res).error()));
  }
  if (const auto sl = arr.SlotOf(*idx_res); sl.has_value()) {
    if (const Logic4* lv = arr.LogicAt(*sl); lv != nullptr) {
      return Result<Logic4>(*lv);
    }
    return std::nullopt;
  }
  if (const Logic4* lv0 = arr.LogicAt(0u); lv0 != nullptr) {
    return Result<Logic4>(arr.is_four_state ? Logic4::AllX(lv0->Width(), lv0->IsSigned())
                                            : Logic4::Zero(lv0->Width(), lv0->IsSigned()));
  }
  return std::nullopt;
}

const ClassConstArrayParam* Lowerer::LookupClassConstArrayParam(const lang::IdentExpr& id,
                                                                std::optional<size_t> sidx,
                                                                const LocalFrameBuilder* fb) const {
  auto walk_chain = [&](ClassId start) -> const ClassConstArrayParam* {
    ClassId walk = start;
    for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
      if (walk.Index() < class_param_envs_.size()) {
        const auto& aparams = class_param_envs_[walk.Index()].array_params;
        if (const auto it = aparams.find(id.name); it != aparams.end()) {
          return &it->second;
        }
      }
      if (walk.Index() >= design_.classes.size()) {
        break;
      }
      const ir::SimClassDef& cls = design_.classes[walk.Index()];
      if (cls.field_index.contains(id.name) || cls.static_fields.contains(id.name)) {
        return nullptr;
      }
      walk = cls.base_class;
    }
    return nullptr;
  };
  if (!id.package_scope.empty() || !id.scope_chain.empty()) {
    if (const auto scoped_cid = ResolveScopedClassTarget(id, sidx); scoped_cid.has_value()) {
      return walk_chain(*scoped_cid);
    }
    return nullptr;
  }
  if (IsShadowedInFrame(fb, id)) {
    return nullptr;
  }
  if (current_class_.IsValid()) {
    return walk_chain(current_class_);
  }
  return nullptr;
}

bool Lowerer::TryResolveConstArrayForeachBounds(const lang::IdentExpr& id,
                                                std::optional<size_t> sidx,
                                                const LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, int64_t& left,
                                                int64_t& right) const {
  const bool scope_shadowed = sidx.has_value() && *sidx < scopes_.size() &&
                              (LookupScopeSignal(*sidx, id.name).has_value() ||
                               LookupScopeArray(*sidx, id.name).has_value() ||
                               scopes_[*sidx].inout_aliases.contains(id.name));
  const PkgSearchCtx ctx{
      elab_, scopes_, current_class_, class_ast_by_id_, class_pkg_by_id_, design_.classes};
  const std::optional<ClassId> scoped_cid = (!id.package_scope.empty() || !id.scope_chain.empty())
                                                ? ResolveScopedClassTarget(id, sidx)
                                                : std::nullopt;
  const ConstArrayRef arr = FindConstArrayParam(ctx, class_param_envs_, scoped_cid, id, sidx,
                                                ctx.EffPkg(pkg_ctx, current_pkg_ctx_),
                                                active_gen_ctx_, fb, scope_shadowed);
  if (arr.Empty()) {
    return false;
  }
  left = arr.LeftBound();
  right = arr.RightBound();
  return true;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLower2dPackedOrArrayParamRval(
    const lang::IndexExpr& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, SourceLoc loc) {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  // 1. Unpacked array `parameter`/`localparam` read (`SHUFFLE_MASK_L[i]`, `pkg::ctrl_codes[i]`).
  if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node); bid != nullptr) {
    const bool scope_shadowed = sidx.has_value() && *sidx < scopes_.size() &&
                                (LookupScopeSignal(*sidx, bid->name).has_value() ||
                                 LookupScopeArray(*sidx, bid->name).has_value() ||
                                 scopes_[*sidx].inout_aliases.contains(bid->name));
    const PkgSearchCtx ctx{
        elab_, scopes_, current_class_, class_ast_by_id_, class_pkg_by_id_, design_.classes};
    const std::optional<ClassId> scoped_cid =
        (!bid->package_scope.empty() || !bid->scope_chain.empty())
            ? ResolveScopedClassTarget(*bid, sidx)
            : std::nullopt;
    const ConstArrayRef arr = FindConstArrayParam(ctx, class_param_envs_, scoped_cid, *bid, sidx,
                                                  ctx.EffPkg(pkg_ctx, current_pkg_ctx_),
                                                  active_gen_ctx_, fb, scope_shadowed);
    if (!arr.Empty()) {
      auto elem_ir = [&](size_t slot) -> ir::IrExprPtr {
        if (const Logic4* lv = arr.LogicAt(slot); lv != nullptr) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
        }
        if (const std::string* sv = arr.StrAt(slot); sv != nullptr) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
        }
        return nullptr;
      };
      const bool is_str_arr = (arr.LogicAt(0u) == nullptr && arr.StrAt(0u) != nullptr);
      const Logic4* first_lv = arr.LogicAt(0u);
      const uint32_t elem_w = first_lv != nullptr ? first_lv->Width() : 32u;
      const bool elem_signed = first_lv != nullptr && first_lv->IsSigned();
      auto default_elem = [&]() -> ir::IrExprPtr {
        if (is_str_arr) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::StringConstExpr{}, .loc = loc});
        }
        const Logic4 def_val = arr.is_four_state ? Logic4::AllX(elem_w, elem_signed)
                                                 : Logic4::Zero(elem_w, elem_signed);
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = def_val}, .loc = loc});
      };
      if (auto cidx = EvalStaticI64(*node.index, eval_sidx, fb); cidx.has_value()) {
        if (const auto slot = arr.SlotOf(*cidx); slot.has_value()) {
          if (auto e = elem_ir(*slot); e != nullptr) {
            return Result<ir::IrExprPtr>(std::move(e));
          }
        }
        return Result<ir::IrExprPtr>(default_elem());
      }
      // Dynamic index into small constant parameter table -> ternary mux chain.
      ir::IrExprPtr acc = default_elem();
      for (size_t i = arr.Size(); i-- > 0;) {
        ir::IrExprPtr val = elem_ir(i);
        if (val == nullptr) {
          continue;
        }
        auto idx_copy = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
        if (!idx_copy.has_value()) {
          return Result<ir::IrExprPtr>(std::unexpected(std::move(idx_copy).error()));
        }
        const int64_t sv_i = arr.SvIndexForSlot(i);
        ir::IrExprPtr rhs_i = MakeConstI64(sv_i, loc);
        ir::IrExprPtr cmp = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kEq,
                                                .lhs = std::move(*idx_copy),
                                                .rhs = std::move(rhs_i)},
                       .loc = loc});
        acc = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::TernaryIrExpr{.cond = std::move(cmp),
                                                 .then_expr = std::move(val),
                                                 .else_expr = std::move(acc)},
                       .loc = loc});
      }
      return Result<ir::IrExprPtr>(std::move(acc));
    }
  }

  // 2. Multi-dim packed array signal/port/local read (`index_nodes[Idx0]`, `asc_bus[k]`,
  // `a3d[i][j]`).
  const OuterPackedDim dim = ResolveOuterPackedDim(*node.base, sidx, fb, pkg_ctx);
  if (dim.elem_width <= 1u) {
    return std::nullopt;
  }
  auto base_res = LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx);
  if (!base_res.has_value()) {
    return Result<ir::IrExprPtr>(std::unexpected(std::move(base_res).error()));
  }
  ir::IrExprPtr lsb_e;
  if (auto cidx = EvalStaticI64(*node.index, eval_sidx, fb); cidx.has_value()) {
    lsb_e = MakeConstI64(
        SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, dim.elem_width), loc);
  }
  if (lsb_e == nullptr) {
    auto idx_res = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
    if (!idx_res.has_value()) {
      return Result<ir::IrExprPtr>(std::unexpected(std::move(idx_res).error()));
    }
    lsb_e = BuildPackedBitLsbExpr(std::move(*idx_res), dim, 0, loc);
  }
  return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(*base_res),
                              .lsb_expr = std::move(lsb_e),
                              .width = dim.elem_width,
                              .result_signed = false,
                              .base_lsb = dim.dim_lsb,
                              .base_descending = dim.dim_descending,
                              .raw_zero_based = true},
      .loc = loc,
  }));
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLower2dPackedIndexLval(const lang::IndexExpr& ix,
                                                                       std::optional<size_t> sidx,
                                                                       LocalFrameBuilder* fb,
                                                                       SourceLoc loc) {
  const OuterPackedDim dim = ResolveOuterPackedDim(*ix.base, sidx, fb, current_pkg_ctx_);
  if (dim.elem_width <= 1u) {
    return std::nullopt;
  }
  auto root_res = LowerLvalue(*ix.base, sidx, fb);
  if (!root_res.has_value()) {
    return Result<ir::IrLvalue>(std::unexpected(std::move(root_res).error()));
  }
  ir::IrLvalue root_lv = std::move(*root_res);
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  if (auto cidx = EvalStaticI64(*ix.index, eval_sidx, fb); cidx.has_value()) {
    const int64_t phys_bit =
        SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, dim.elem_width);
    if (phys_bit < 0 || phys_bit >= static_cast<int64_t>(root_lv.width)) {
      ComposeSliceOntoLval(root_lv, 0, dim.elem_width, MakeConstI64(phys_bit, loc));
    } else {
      ComposeSliceOntoLval(root_lv, static_cast<uint32_t>(phys_bit), dim.elem_width, nullptr);
    }
    return Result<ir::IrLvalue>(std::move(root_lv));
  }
  auto idx_res = LowerExpr(*ix.index, sidx, fb, nullptr, current_pkg_ctx_);
  if (!idx_res.has_value()) {
    return Result<ir::IrLvalue>(std::unexpected(std::move(idx_res).error()));
  }
  ir::IrExprPtr scaled = BuildPackedBitLsbExpr(std::move(*idx_res), dim, 0, loc);
  ComposeSliceOntoLval(root_lv, 0, dim.elem_width, std::move(scaled));
  return Result<ir::IrLvalue>(std::move(root_lv));
}

}  // namespace svpp::frontend::detail
