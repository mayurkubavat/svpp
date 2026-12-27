/**
 * @file lower_class_param_agg.cpp
 * @brief Aggregate/struct class parameter resolution, canonical spec-arg evaluation, nested-class
 * template checks, and constant aggregate member lowering (IEEE 1800-2023 §8.25).
 */
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

lang::ResolvedType StructFieldToRt(const lang::ResolvedStructField& sf) {
  lang::ResolvedType rt;
  rt.kind = sf.is_string ? lang::BaseTypeKind::kString
                         : (sf.is_real ? lang::BaseTypeKind::kReal
                                       : (!sf.sub_fields.empty() ? lang::BaseTypeKind::kStructPacked
                                                                 : lang::BaseTypeKind::kLogic));
  rt.width = std::max<uint32_t>(1u, sf.width);
  rt.msb = static_cast<int32_t>(rt.width - 1u);
  rt.lsb = 0;
  rt.is_signed = sf.is_signed;
  rt.is_packed = sf.is_packed;
  rt.four_state = sf.four_state;
  rt.is_shortreal = sf.is_shortreal;
  rt.is_union = sf.is_union;
  rt.packed_elem_width = sf.packed_elem_width;
  rt.packed_elem_signed_mask = sf.packed_elem_signed_mask;
  rt.packed_dims = sf.packed_dims;
  rt.struct_fields = sf.sub_fields;
  rt.unpacked_dims = sf.unpacked_dims;
  return rt;
}

Logic4 CoerceLogicField(const Logic4& v, uint32_t w, bool sg, bool fs) {
  const uint32_t ew = std::max<uint32_t>(1u, w);
  Logic4 out = v.Resize(ew, v.IsSigned());
  if (out.IsSigned() != sg) {
    out = out.Resize(ew, sg);
  }
  return fs ? out : out.ToTwoState();
}

bool ParseTickFillLocal(const lang::Expr& e, Bit4& out) {
  const auto* lit = std::get_if<lang::IntLiteralExpr>(&e.node);
  if (lit == nullptr || lit->raw.size() != 2u || lit->raw[0] != '\'') {
    return false;
  }
  switch (lit->raw[1]) {
    case '0':
      out = Bit4::kZero;
      return true;
    case '1':
      out = Bit4::kOne;
      return true;
    case 'x':
    case 'X':
      out = Bit4::kX;
      return true;
    case 'z':
    case 'Z':
      out = Bit4::kZ;
      return true;
    default:
      return false;
  }
}

Logic4 FillBitsLocal(uint32_t w, bool sg, Bit4 b) {
  Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, w), sg);
  if (b != Bit4::kZero) {
    for (uint32_t i = 0u; i < out.Width(); ++i) {
      out.SetBit(i, b);
    }
  }
  return out;
}

}  // namespace

std::optional<int64_t> SafeRoundDoubleToI64(double d) noexcept {
  if (!std::isfinite(d)) {
    return std::nullopt;
  }
  const double r = std::round(d);
  constexpr double kMinI64 = -9223372036854775808.0;
  constexpr double kMaxI64Exclusive = 9223372036854775808.0;
  if (r < kMinI64 || r >= kMaxI64Exclusive) {
    return std::nullopt;
  }
  return static_cast<int64_t>(std::llround(r));
}

bool Lowerer::IsUnspecializedTemplate(ClassId cid) const noexcept {
  if (!cid.IsValid() || cid.Index() >= class_ast_by_id_.size() ||
      cid.Index() >= design_.classes.size()) {
    return false;
  }
  const lang::ClassDecl* cls = class_ast_by_id_[cid.Index()];
  const std::string& nm = design_.classes[cid.Index()].name;
  return cls != nullptr && !cls->params.empty() &&
         (nm.find("#(") == std::string::npos || nm.back() != ')');
}

std::string_view Lowerer::StripPkgPrefix(std::string_view raw) const {
  if (const size_t sep = raw.find("::"); sep != std::string_view::npos) {
    const std::string_view pfx = raw.substr(0u, sep);
    if (pfx == "$unit" || elab_.packages.contains(std::string(pfx))) {
      return raw.substr(sep + 2u);
    }
  }
  return raw;
}

std::shared_ptr<const lang::AggregateConstValue> Lowerer::LookupAggregateParam(
    const lang::IdentExpr& id, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
  auto lookup_in_cls =
      [&](ClassId start,
          bool check_shadow) -> std::pair<std::shared_ptr<const lang::AggregateConstValue>, bool> {
    ClassId w = start;
    for (uint32_t d = 0u; d < 32u && w.IsValid() && w.Index() < class_param_envs_.size(); ++d) {
      const auto& pe = class_param_envs_[w.Index()];
      if (const auto it = pe.aggregate_params.find(id.name);
          it != pe.aggregate_params.end() && it->second != nullptr) {
        return {it->second, false};
      }
      if (check_shadow && (pe.val_params.contains(id.name) || pe.real_params.contains(id.name) ||
                           pe.str_params.contains(id.name) || pe.array_params.contains(id.name))) {
        return {nullptr, true};
      }
      if (check_shadow && w.Index() < design_.classes.size() &&
          (design_.classes[w.Index()].field_index.contains(id.name) ||
           design_.classes[w.Index()].static_fields.contains(id.name))) {
        return {nullptr, true};
      }
      w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                               : ClassId::Invalid();
    }
    return {nullptr, false};
  };
  std::shared_ptr<const lang::AggregateConstValue> found;
  auto probe_pkg = [&](const std::string& p) -> bool {
    if (p == "$unit") {
      if (elab_.unit_scope != nullptr) {
        if (const auto it = elab_.unit_scope->aggregate_params.find(id.name);
            it != elab_.unit_scope->aggregate_params.end() && it->second != nullptr) {
          found = it->second;
          return true;
        }
      }
      return false;
    }
    if (const auto pit = elab_.package_aggregate_params.find(p);
        pit != elab_.package_aggregate_params.end()) {
      if (const auto it = pit->second.find(id.name); it != pit->second.end() && it->second) {
        found = it->second;
        return true;
      }
    }
    return false;
  };
  auto search_pkg = [&](const std::string& p, bool allow_unexp) -> bool {
    std::unordered_set<std::string> visited;
    return VisitPackageGraph(elab_, p, id.name, visited, 0u, allow_unexp, probe_pkg);
  };

  if (!id.package_scope.empty() || !id.scope_chain.empty()) {
    if (const auto cid = ResolveScopedClassTarget(id, sidx); cid.has_value()) {
      if (auto [v, _] = lookup_in_cls(*cid, false); v != nullptr) {
        return v;
      }
    }
    const std::string& pkg =
        !id.package_scope.empty()
            ? id.package_scope
            : ((id.scope_chain.size() == 1u) ? id.scope_chain[0].name : std::string{});
    if (!pkg.empty() && search_pkg(pkg, false)) {
      return found;
    }
    return nullptr;
  }

  if (eff_fb != nullptr &&
      (eff_fb->slot_by_name.contains(id.name) || eff_fb->static_signals.contains(id.name) ||
       eff_fb->static_arrays.contains(id.name) || eff_fb->local_val_params.contains(id.name) ||
       eff_fb->local_real_params.contains(id.name) || eff_fb->local_str_params.contains(id.name) ||
       eff_fb->local_array_params.contains(id.name))) {
    return nullptr;
  }
  if (current_class_.IsValid()) {
    auto [v, shadowed] = lookup_in_cls(current_class_, true);
    if (v != nullptr) {
      return v;
    }
    if (shadowed) {
      return nullptr;
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size() &&
      (LookupScopeSignal(*sidx, id.name).has_value() ||
       LookupScopeArray(*sidx, id.name).has_value() ||
       scopes_[*sidx].inout_aliases.contains(id.name))) {
    return nullptr;
  }
  if (ForEachLocalImportPkg(
          id.name, [&](const std::string& p) { return search_pkg(p, false); }, eff_fb)) {
    return found;
  }
  const std::string eff_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});
  if (!eff_pkg.empty() && search_pkg(eff_pkg, true)) {
    return found;
  }
  if (current_class_.IsValid()) {
    ClassId w = current_class_;
    for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
      if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()] != nullptr) {
        for (const lang::ImportDecl& imp : class_ast_by_id_[w.Index()]->imports) {
          if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
              search_pkg(imp.package_name, false)) {
            return found;
          }
        }
      }
      if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty() &&
          search_pkg(class_pkg_by_id_[w.Index()], false)) {
        return found;
      }
      w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                               : ClassId::Invalid();
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size()) {
    if (active_gen_ctx_ != nullptr) {
      if (const auto it = active_gen_ctx_->aggregate_params.find(id.name);
          it != active_gen_ctx_->aggregate_params.end() && it->second != nullptr) {
        return it->second;
      }
    }
    if (scopes_[*sidx].elab != nullptr) {
      if (const auto* ap = scopes_[*sidx].elab->FindAggregateParam(id.name);
          ap != nullptr && *ap != nullptr) {
        return *ap;
      }
      if (scopes_[*sidx].elab->decl != nullptr) {
        for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name) &&
              search_pkg(imp->package_name, false)) {
            return found;
          }
        }
      }
    }
  }
  if (probe_pkg("$unit")) {
    return found;
  }
  for (const lang::ImportDecl& imp : elab_.unit_imports) {
    if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
        search_pkg(imp.package_name, false)) {
      return found;
    }
  }
  return nullptr;
}

std::shared_ptr<const lang::AggregateConstValue> Lowerer::EvalStaticAggregateAssignPattern(
    const lang::AssignPatternExpr& pat, const lang::ResolvedType& rt, size_t sidx,
    const LocalFrameBuilder* fb) const {
  if (rt.struct_fields.empty()) {
    return nullptr;
  }
  auto eval_field =
      [&](const lang::Expr& ex,
          const lang::ResolvedStructField& sf) -> std::optional<lang::AggregateConstValue> {
    if (!sf.sub_fields.empty() && !sf.is_packed) {
      const lang::ResolvedType sft = StructFieldToRt(sf);
      if (auto sub = EvalStaticAggregateParam(ex, sft, sidx, fb); sub != nullptr) {
        return *sub;
      }
      return std::nullopt;
    }
    if (sf.is_string) {
      if (auto sv = EvalStaticString(ex, sidx, fb); sv.has_value()) {
        return lang::AggregateConstValue::MakeString(std::move(*sv));
      }
      if (auto lv = EvalStaticLogic(ex, sidx, fb); lv.has_value()) {
        return lang::AggregateConstValue::MakeString(UnpackLogicToString(*lv));
      }
      return std::nullopt;
    }
    if (sf.is_real || sf.is_shortreal) {
      if (auto rv = EvalStaticReal(ex, sidx, fb); rv.has_value()) {
        return lang::AggregateConstValue::MakeDouble(*rv);
      }
      if (auto lv = EvalStaticLogic(ex, sidx, fb); lv.has_value() && lv->IsKnown()) {
        if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
          return lang::AggregateConstValue::MakeDouble(
              lv->IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                             : static_cast<double>(*u));
        }
      }
      return std::nullopt;
    }
    Bit4 fill_b = Bit4::kZero;
    if (ParseTickFillLocal(ex, fill_b)) {
      const Bit4 eff =
          (!sf.four_state && (fill_b == Bit4::kX || fill_b == Bit4::kZ)) ? Bit4::kZero : fill_b;
      return lang::AggregateConstValue::MakeLogic(FillBitsLocal(sf.width, sf.is_signed, eff));
    }
    if (const auto* sp = std::get_if<lang::AssignPatternExpr>(&ex.node); sp != nullptr) {
      const lang::ResolvedType sft = StructFieldToRt(sf);
      if (auto pr = EvalStaticAssignPattern(*sp, &sft, sidx, fb);
          pr.has_value() && pr->has_value()) {
        return lang::AggregateConstValue::MakeLogic(
            CoerceLogicField(**pr, sf.width, sf.is_signed, sf.four_state));
      }
      return std::nullopt;
    }
    if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&ex.node); sl != nullptr) {
      return lang::AggregateConstValue::MakeLogic(
          PackStringLiteralToLogic4(sl->value, sf.width, sf.is_signed));
    }
    if (auto lv = EvalStaticLogic(ex, sidx, fb); lv.has_value()) {
      return lang::AggregateConstValue::MakeLogic(
          CoerceLogicField(*lv, sf.width, sf.is_signed, sf.four_state));
    }
    if (auto rv = EvalStaticReal(ex, sidx, fb); rv.has_value()) {
      if (auto rounded = SafeRoundDoubleToI64(*rv); rounded.has_value()) {
        return lang::AggregateConstValue::MakeLogic(
            Logic4::FromI64(std::max<uint32_t>(1u, sf.width), *rounded, sf.is_signed));
      }
    }
    return std::nullopt;
  };

  auto default_field = [&](auto&& self,
                           const lang::ResolvedStructField& sf) -> lang::AggregateConstValue {
    if (sf.default_init != nullptr) {
      if (auto dv = eval_field(*sf.default_init, sf); dv.has_value()) {
        return std::move(*dv);
      }
    }
    if (!sf.sub_fields.empty() && !sf.is_packed) {
      lang::StructValue sub;
      for (const auto& child : sf.sub_fields) {
        sub.fields.emplace_back(child.name, self(self, child));
      }
      return lang::AggregateConstValue::MakeStruct(std::move(sub));
    }
    if (sf.is_string) {
      return lang::AggregateConstValue::MakeString({});
    }
    if (sf.is_real || sf.is_shortreal) {
      return lang::AggregateConstValue::MakeDouble(0.0);
    }
    return lang::AggregateConstValue::MakeLogic(
        Logic4::Zero(std::max<uint32_t>(1u, sf.width), sf.is_signed));
  };

  lang::StructValue sv;
  sv.type_name = rt.type_name;
  sv.fields.reserve(rt.struct_fields.size());
  for (const auto& sf : rt.struct_fields) {
    sv.fields.emplace_back(sf.name, default_field(default_field, sf));
  }

  const lang::Expr* default_expr = nullptr;
  bool any_named_key = false;
  for (const lang::PatternItem& item : pat.items) {
    if (item.key.has_value()) {
      if (*item.key == "default") {
        default_expr = item.value.get();
      } else {
        any_named_key = true;
      }
    }
  }
  if (default_expr != nullptr) {
    for (size_t i = 0u; i < rt.struct_fields.size(); ++i) {
      if (auto fv = eval_field(*default_expr, rt.struct_fields[i]); fv.has_value()) {
        sv.fields[i].second = std::move(*fv);
      }
    }
  }
  if (any_named_key) {
    for (const lang::PatternItem& item : pat.items) {
      if (!item.key.has_value() || *item.key == "default" || item.value == nullptr) {
        continue;
      }
      for (size_t i = 0u; i < rt.struct_fields.size(); ++i) {
        if (rt.struct_fields[i].name == *item.key) {
          auto fv = eval_field(*item.value, rt.struct_fields[i]);
          if (!fv.has_value()) {
            return nullptr;
          }
          sv.fields[i].second = std::move(*fv);
          break;
        }
      }
    }
  } else {
    size_t pos = 0u;
    for (const lang::PatternItem& item : pat.items) {
      if (item.key.has_value() || item.value == nullptr) {
        continue;
      }
      if (pos >= rt.struct_fields.size()) {
        return nullptr;
      }
      auto fv = eval_field(*item.value, rt.struct_fields[pos]);
      if (!fv.has_value()) {
        return nullptr;
      }
      sv.fields[pos].second = std::move(*fv);
      ++pos;
    }
  }
  return std::make_shared<const lang::AggregateConstValue>(
      lang::AggregateConstValue::MakeStruct(std::move(sv)));
}

std::shared_ptr<const lang::AggregateConstValue> Lowerer::EvalStaticAggregateParam(
    const lang::Expr& expr, const lang::ResolvedType& rt, size_t sidx,
    const LocalFrameBuilder* fb) const {
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    return LookupAggregateParam(*id, opt_sidx, fb);
  }
  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&expr.node); pat != nullptr) {
    return EvalStaticAggregateAssignPattern(*pat, rt, sidx, fb);
  }
  return nullptr;
}

std::optional<lang::AggregateConstValue> Lowerer::TryEvalAggregateMember(
    const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  std::vector<std::string_view> rev_fields;
  const lang::Expr* root = &expr;
  while (const auto* mem = std::get_if<lang::MemberExpr>(&root->node)) {
    if (mem->base == nullptr) {
      break;
    }
    rev_fields.push_back(mem->member);
    root = mem->base.get();
  }
  if (rev_fields.empty() || root == nullptr) {
    return std::nullopt;
  }
  const auto* rid = std::get_if<lang::IdentExpr>(&root->node);
  if (rid == nullptr) {
    return std::nullopt;
  }
  const auto agg = LookupAggregateParam(*rid, sidx, fb);
  if (agg == nullptr) {
    return std::nullopt;
  }
  const lang::AggregateConstValue* cur = agg.get();
  for (auto it = rev_fields.rbegin(); it != rev_fields.rend(); ++it) {
    const lang::AggregateConstValue* next = nullptr;
    if (const auto* sv = cur->AsStruct(); sv != nullptr) {
      for (const auto& [fname, fval] : sv->fields) {
        if (fname == *it) {
          next = &fval;
          break;
        }
      }
    } else if (const auto* uv = cur->AsUnion(); uv != nullptr) {
      if (uv->active_field == *it) {
        next = &uv->value;
      }
    }
    if (next == nullptr) {
      return std::nullopt;
    }
    cur = next;
  }
  return *cur;
}

ir::IrExprPtr Lowerer::TryLowerAggregateParamMember(const lang::Expr& expr,
                                                    std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb,
                                                    SourceLoc loc) const {
  if (const auto leaf = TryEvalAggregateMember(expr, sidx, fb); leaf.has_value()) {
    if (const auto* lv = leaf->AsLogic(); lv != nullptr) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
    }
    if (const auto* dv = leaf->AsDouble(); dv != nullptr) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*dv), false),
                                .is_real = true},
          .loc = loc});
    }
    if (const auto* sv = leaf->AsString(); sv != nullptr) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
    }
  }
  if (auto lv = EvalStaticLogicExt(expr, sidx.value_or(scopes_.size()), fb);
      lv.has_value() && lv->has_value()) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = **lv}, .loc = loc});
  }
  return nullptr;
}

bool Lowerer::ResolveSingleClassSpecArg(const lang::ClassParamArg& arg,
                                        const lang::ParamDecl* pdecl, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb, lang::ClassSpecArg& sa,
                                        const lang::CompactVector<lang::RangeDim>** out_udims,
                                        const std::string& param_owner_pkg) const {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  sa.param_name = arg.param_name;

  if (arg.is_type && arg.type_val != nullptr) {
    sa.is_type = true;
    sa.type_val = ResolveAstTypeQuick(*arg.type_val, sidx);
    if (out_udims != nullptr && pdecl != nullptr) {
      if (const auto* u = LookupTypedefUnpackedDims(*arg.type_val, sidx);
          u != nullptr && !u->empty()) {
        *out_udims = u;
      }
    }
    return true;
  }
  if (arg.expr_val == nullptr) {
    return true;
  }

  const bool pdecl_is_type = (pdecl != nullptr && pdecl->is_type_param);
  const bool pdecl_is_val = (pdecl != nullptr && !pdecl->is_type_param);
  lang::ResolvedType prt;
  const lang::CompactVector<lang::RangeDim>* pudims = nullptr;
  bool is_unpacked_agg = false;
  if (pdecl_is_val) {
    const ScopedPkgCtx p_pkg_guard(current_pkg_ctx_,
                                   !param_owner_pkg.empty() ? param_owner_pkg : current_pkg_ctx_);
    prt = ResolveDataTypeFull(pdecl->type, sidx);
    pudims = EffectiveUnpackedDims(pdecl->type, &pdecl->unpacked_dims, sidx);
    is_unpacked_agg =
        (pudims != nullptr && !pudims->empty()) || (!prt.is_packed && !prt.struct_fields.empty());
  }
  if (pdecl_is_val && pudims != nullptr && pudims->size() == 1u) {
    if (auto arr = EvalConstArrayLocalParam(prt, (*pudims)[0], *arg.expr_val, eval_sidx, fb);
        arr.has_value()) {
      sa.is_aggregate = true;
      sa.aggregate_val = ClassConstArrayToAggregate(*arr);
      return true;
    }
  }

  auto resolve_ident_as_type = [&](const lang::IdentExpr& id) {
    sa.is_type = true;
    if (!id.scope_chain.empty()) {
      if (const auto scid = ResolveScopedClassChain(id.scope_chain, id.package_scope, sidx);
          scid.has_value()) {
        const std::string nested_key = design_.classes[scid->Index()].name + "::" + id.name;
        if (const auto ncid = LookupClassByName(nested_key, sidx); ncid.has_value()) {
          sa.type_val.kind = lang::BaseTypeKind::kNamed;
          sa.type_val.width = 64u;
          sa.type_val.is_packed = false;
          sa.type_val.four_state = false;
          sa.type_val.type_name = design_.classes[ncid->Index()].name;
          return;
        }
        ClassId walk = *scid;
        for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
          if (walk.Index() < class_param_envs_.size()) {
            const auto& pe = class_param_envs_[walk.Index()];
            if (const auto tdit = pe.typedefs.find(id.name); tdit != pe.typedefs.end()) {
              sa.type_val = tdit->second;
              return;
            }
            if (const auto tpit = pe.type_params.find(id.name); tpit != pe.type_params.end()) {
              sa.type_val = tpit->second;
              return;
            }
          }
          walk = (walk.Index() < design_.classes.size()) ? design_.classes[walk.Index()].base_class
                                                         : ClassId::Invalid();
        }
      }
      // Reconstruct full qualified name (stripping optional leading package qualifier).
      std::string qual;
      size_t start = 0u;
      if (id.scope_chain[0].param_args.empty() &&
          (id.scope_chain[0].name == "$unit" || elab_.packages.contains(id.scope_chain[0].name))) {
        start = 1u;
      }
      for (size_t i = start; i < id.scope_chain.size(); ++i) {
        if (!qual.empty()) {
          qual += "::";
        }
        qual += id.scope_chain[i].name;
      }
      if (!qual.empty()) {
        qual += "::" + id.name;
        if (const auto qcid = LookupClassByName(qual, sidx); qcid.has_value()) {
          sa.type_val.kind = lang::BaseTypeKind::kNamed;
          sa.type_val.width = 64u;
          sa.type_val.is_packed = false;
          sa.type_val.four_state = false;
          sa.type_val.type_name = design_.classes[qcid->Index()].name;
          return;
        }
      }
    }
    lang::DataType ndt;
    ndt.kind = lang::BaseTypeKind::kNamed;
    ndt.type_name = id.name;
    ndt.package_name =
        !id.package_scope.empty()
            ? id.package_scope
            : ((id.scope_chain.size() == 1u) ? id.scope_chain[0].name : std::string{});
    sa.type_val = ResolveAstTypeQuick(ndt, sidx);
    if (out_udims != nullptr && pdecl != nullptr) {
      if (const auto* u = LookupTypedefUnpackedDims(ndt, sidx); u != nullptr && !u->empty()) {
        *out_udims = u;
      }
    }
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node); id != nullptr) {
    if (id->package_scope.empty() && id->scope_chain.empty()) {
      ClassId walk = current_class_;
      for (uint32_t d = 0u; d < 32u && walk.IsValid() && walk.Index() < class_param_envs_.size();
           ++d) {
        const ClassParamEnv& cpenv = class_param_envs_[walk.Index()];
        if (!pdecl_is_type) {
          if (const auto ait = cpenv.aggregate_params.find(id->name);
              ait != cpenv.aggregate_params.end() && ait->second != nullptr) {
            sa.is_aggregate = true;
            sa.aggregate_val = ait->second;
            return true;
          }
          if (const auto sit = cpenv.str_params.find(id->name); sit != cpenv.str_params.end()) {
            sa.is_string = true;
            sa.string_val = sit->second;
            return true;
          }
          if (const auto vit = cpenv.val_params.find(id->name); vit != cpenv.val_params.end()) {
            sa.value_val = vit->second;
            return true;
          }
        }
        if (!pdecl_is_val) {
          if (const auto tit = cpenv.type_params.find(id->name); tit != cpenv.type_params.end()) {
            sa.is_type = true;
            sa.type_val = tit->second;
            if (out_udims != nullptr && pdecl != nullptr) {
              if (const auto uit = cpenv.type_param_unpacked_dims.find(id->name);
                  uit != cpenv.type_param_unpacked_dims.end()) {
                *out_udims = uit->second;
              }
            }
            return true;
          }
          if (const auto tdit = cpenv.typedefs.find(id->name); tdit != cpenv.typedefs.end()) {
            sa.is_type = true;
            sa.type_val = tdit->second;
            if (out_udims != nullptr && pdecl != nullptr) {
              lang::DataType ndt;
              ndt.kind = lang::BaseTypeKind::kNamed;
              ndt.type_name = id->name;
              if (const auto* u = LookupTypedefUnpackedDims(ndt, sidx);
                  u != nullptr && !u->empty()) {
                *out_udims = u;
              }
            }
            return true;
          }
        }
        walk = (walk.Index() < design_.classes.size()) ? design_.classes[walk.Index()].base_class
                                                       : ClassId::Invalid();
      }
    }
    if (!pdecl_is_type) {
      if (auto agg = LookupAggregateParam(*id, sidx, fb); agg != nullptr) {
        if (is_unpacked_agg || !pdecl_is_val || !agg->IsScalar()) {
          sa.is_aggregate = true;
          sa.aggregate_val = std::move(agg);
          return true;
        }
      }
    }
    const bool looks_type =
        pdecl_is_type || (!pdecl_is_val && design_.class_by_name.contains(id->name));
    if (!looks_type) {
      if (auto sv = EvalStaticString(*arg.expr_val, eval_sidx, fb); sv.has_value()) {
        if (pdecl_is_val && IsExplicitIntegralParamType(pdecl->type, sidx)) {
          sa.value_val = PackStringLiteralToLogic4(*sv, prt.width, prt.is_signed);
        } else {
          sa.is_string = true;
          sa.string_val = std::move(*sv);
        }
        return true;
      }
      if (auto lv = EvalStaticLogic(*arg.expr_val, eval_sidx, fb); lv.has_value()) {
        sa.value_val = *lv;
        return true;
      }
      if (pdecl_is_val) {
        if (auto rv = EvalStaticReal(*arg.expr_val, eval_sidx, fb); rv.has_value()) {
          if (auto rounded = SafeRoundDoubleToI64(*rv); rounded.has_value()) {
            sa.value_val = Logic4::FromI64(64u, *rounded, true);
            return true;
          }
        }
        return false;
      }
    }
    if (pdecl_is_val) {
      return false;
    }
    resolve_ident_as_type(*id);
    return true;
  }

  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&arg.expr_val->node); pat != nullptr) {
    if (is_unpacked_agg) {
      if (auto agg = EvalStaticAggregateAssignPattern(*pat, prt, eval_sidx, fb); agg != nullptr) {
        sa.is_aggregate = true;
        sa.aggregate_val = std::move(agg);
        return true;
      }
      return false;
    }
    if (auto pr = EvalStaticAssignPattern(*pat, pdecl_is_val ? &prt : nullptr, eval_sidx, fb);
        pr.has_value() && pr->has_value()) {
      sa.value_val = **pr;
      return true;
    }
    return false;
  }

  if (auto sv = EvalStaticString(*arg.expr_val, eval_sidx, fb); sv.has_value()) {
    if (pdecl_is_val && IsExplicitIntegralParamType(pdecl->type, sidx)) {
      sa.value_val = PackStringLiteralToLogic4(*sv, prt.width, prt.is_signed);
    } else {
      sa.is_string = true;
      sa.string_val = std::move(*sv);
    }
    return true;
  }
  if (auto lv = EvalStaticLogic(*arg.expr_val, eval_sidx, fb); lv.has_value()) {
    sa.value_val = *lv;
    return true;
  }
  if (pdecl_is_val) {
    if (auto rv = EvalStaticReal(*arg.expr_val, eval_sidx, fb); rv.has_value()) {
      if (auto rounded = SafeRoundDoubleToI64(*rv); rounded.has_value()) {
        sa.value_val = Logic4::FromI64(64u, *rounded, true);
        return true;
      }
    }
    return false;
  }
  return false;
}

}  // namespace svpp::frontend::detail
