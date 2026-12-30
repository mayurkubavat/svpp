/**
 * @file lower_uvm_class.cpp
 * @brief Parameterized class mangling, specialization overrides, base resolution, and static field
 * initialization.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds);
std::string_view StripTrailingSpecParams(std::string_view name) noexcept;

namespace {

template <typename FmtVif, typename LookupCls, typename IsTmpl, typename FmtSpec>
void CanonicalizeClassSpecTypeArg(lang::ResolvedType& tv, const ir::SimDesign& design,
                                  const std::vector<const lang::ClassDecl*>& class_ast_by_id,
                                  const std::vector<ClassParamEnv>& class_param_envs,
                                  const lang::ClassDecl* self_cls, FmtVif&& fmt_vif,
                                  LookupCls&& lookup_cls, IsTmpl&& is_tmpl, FmtSpec&& fmt_spec) {
  if (tv.kind == lang::BaseTypeKind::kVirtualInterface) {
    lang::DataType vdt;
    vdt.kind = lang::BaseTypeKind::kVirtualInterface, vdt.is_type_op = true;
    vdt.type_name = lang::CompactString(tv.type_name);
    tv.type_name = fmt_vif(vdt);
    return;
  }
  if (tv.type_name.empty())
    return;
  const auto cit = design.class_by_name.find(tv.type_name);
  const std::optional<ClassId> found =
      (cit != design.class_by_name.end()) ? std::optional<ClassId>(cit->second)
                                          : lookup_cls(tv.type_name);
  if (!found.has_value() || found->Index() >= design.classes.size())
    return;
  const ClassId tcid = *found;
  const lang::ClassDecl* tcls =
      (tcid.Index() < class_ast_by_id.size()) ? class_ast_by_id[tcid.Index()] : nullptr;
  if (tcls != nullptr && tcls == self_cls) {
    const std::string tbase(StripTrailingSpecParams(design.classes[tcid.Index()].name));
    const auto dit = design.class_by_name.find(tbase);
    tv.type_name = (!is_tmpl(tcid) && dit != design.class_by_name.end() && dit->second == tcid)
                       ? tbase
                       : design.classes[tcid.Index()].name;
  } else if (is_tmpl(tcid) && tcls != nullptr && AllClassParamsHaveDefaults(*tcls) &&
             tcid.Index() < class_param_envs.size())
    tv.type_name = fmt_spec(design.classes[tcid.Index()].name, *tcls,
                            class_param_envs[tcid.Index()]);
  else
    tv.type_name = design.classes[tcid.Index()].name;
}

size_t FindClassParamIndex(std::span<const lang::ParamDecl> params, std::string_view name,
                           size_t pos_idx) noexcept {
  if (!name.empty()) {
    for (size_t pi = 0; pi < params.size(); ++pi)
      if (params[pi].name == name)
        return pi;
    return params.size();
  }
  return (pos_idx < params.size()) ? pos_idx : params.size();
}

ir::HvlKind UnpackedDimHvlKind(lang::RangeDim::Kind k, ir::HvlKind fallback) noexcept {
  return (k == lang::RangeDim::Kind::kQueue)         ? ir::HvlKind::kQueue
         : (k == lang::RangeDim::Kind::kDynamic)     ? ir::HvlKind::kDynArray
         : (k == lang::RangeDim::Kind::kAssociative) ? ir::HvlKind::kAssocArray
                                                     : fallback;
}

std::string QualifyPkgType(std::string_view pkg, std::string_view name) {
  if (pkg.empty())
    return std::string(name);
  const std::string pfx = std::string(pkg) + "::";
  return name.starts_with(pfx) ? std::string(name) : (pfx + std::string(name));
}

}  // namespace

Logic4 Lowerer::PackStringLiteralToLogic4(std::string_view text, uint32_t width, bool is_signed) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  Logic4 out = Logic4::Zero(w, is_signed);
  for (size_t idx = 0; idx < text.size(); ++idx) {
    const auto byte_val = static_cast<uint8_t>(text[text.size() - 1u - idx]);
    const auto bit_base = static_cast<uint32_t>(idx * 8u);
    if (bit_base >= w)
      break;
    for (uint32_t b = 0; b < 8u && (bit_base + b) < w; ++b)
      if (((static_cast<uint32_t>(byte_val) >> b) & 1u) != 0u)
        out.SetBit(bit_base + b, Bit4::kOne);
  }
  return out;
}

Logic4 Lowerer::CoerceClassParamLogic(const lang::DataType& dt, const Logic4& val) const {
  if (dt.kind == lang::BaseTypeKind::kLogic && dt.packed_dims.empty() && !dt.is_signed &&
      dt.type_name.empty())
    return val;
  const lang::ResolvedType prt = ResolveAstTypeQuick(dt, std::nullopt);
  if (prt.width == 0u || prt.kind == lang::BaseTypeKind::kString ||
      prt.kind == lang::BaseTypeKind::kReal || prt.kind == lang::BaseTypeKind::kNamed ||
      prt.kind == lang::BaseTypeKind::kEvent || prt.kind == lang::BaseTypeKind::kChandle ||
      prt.kind == lang::BaseTypeKind::kVoid || prt.kind == lang::BaseTypeKind::kVirtualInterface)
    return val;
  Logic4 coerced = val.Resize(prt.width, val.IsSigned());
  if (coerced.IsSigned() != prt.is_signed)
    coerced = coerced.Resize(prt.width, prt.is_signed);
  return prt.four_state ? coerced : coerced.ToTwoState();
}

void Lowerer::BindDefaultClassParam(ClassParamEnv& penv, const lang::ParamDecl& p) const {
  if (p.is_type_param) {
    lang::ResolvedType rt = ResolveAstTypeQuick(p.type, std::nullopt);
    if (rt.kind == lang::BaseTypeKind::kVirtualInterface) {
      lang::DataType vdt;
      vdt.kind = lang::BaseTypeKind::kVirtualInterface, vdt.is_type_op = true;
      vdt.type_name = lang::CompactString(rt.type_name);
      rt.type_name = FormatVirtualInterfaceTypeQuick(vdt, std::nullopt);
    }
    penv.type_params.insert_or_assign(p.name, std::move(rt));
    return;
  }
  if (p.default_value == nullptr)
    return;
  const lang::ResolvedType full_prt = ResolveDataTypeFull(p.type, std::nullopt);
  const auto* eff_udims = EffectiveUnpackedDims(p.type, &p.unpacked_dims, std::nullopt);
  if (eff_udims != nullptr && !eff_udims->empty()) {
    if (eff_udims->size() == 1u)
      if (auto arr = EvalConstArrayLocalParam(full_prt, (*eff_udims)[0], *p.default_value,
                                              scopes_.size())) {
        penv.aggregate_params.insert_or_assign(p.name, ClassConstArrayToAggregate(*arr));
        penv.array_params.insert_or_assign(p.name, std::move(*arr)), penv.val_params.erase(p.name);
        return;
      }
    if (auto agg = EvalStaticAggregateParam(*p.default_value, full_prt, scopes_.size()))
      penv.aggregate_params.insert_or_assign(p.name, std::move(agg)), penv.val_params.erase(p.name);
    return;
  }
  if (!full_prt.is_packed && !full_prt.struct_fields.empty()) {
    if (auto agg = EvalStaticAggregateParam(*p.default_value, full_prt, scopes_.size()))
      penv.aggregate_params.insert_or_assign(p.name, std::move(agg)), penv.val_params.erase(p.name);
    return;
  }
  if (p.type.kind == lang::BaseTypeKind::kReal || full_prt.kind == lang::BaseTypeKind::kReal) {
    if (auto rv = EvalStaticReal(*p.default_value, scopes_.size()))
      penv.real_params.insert_or_assign(p.name, *rv);
  } else if (p.type.kind == lang::BaseTypeKind::kString ||
             full_prt.kind == lang::BaseTypeKind::kString) {
    if (auto sv = EvalStaticString(*p.default_value, scopes_.size()))
      penv.str_params.insert_or_assign(p.name, std::move(*sv));
    else if (auto lv = EvalStaticLogic(*p.default_value, scopes_.size()))
      penv.str_params.insert_or_assign(p.name, UnpackLogicToString(*lv));
  } else if (auto sv = EvalStaticString(*p.default_value, scopes_.size())) {
    if (IsExplicitIntegralParamType(p.type, std::nullopt))
      penv.val_params.insert_or_assign(
          p.name, PackStringLiteralToLogic4(*sv, full_prt.width, full_prt.is_signed));
    else
      penv.str_params.insert_or_assign(p.name, std::move(*sv));
  } else if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&p.default_value->node)) {
    if (auto pr = EvalStaticAssignPattern(*pat, &full_prt, scopes_.size()); pr && *pr)
      penv.val_params.insert_or_assign(p.name, CoerceClassParamLogic(p.type, **pr));
  } else if (auto cv = EvalStaticLogic(*p.default_value, scopes_.size()))
    penv.val_params.insert_or_assign(p.name, CoerceClassParamLogic(p.type, *cv));
  else if (auto rv = EvalStaticReal(*p.default_value, scopes_.size()))
    penv.real_params.insert_or_assign(p.name, *rv);
}

void Lowerer::BindDefaultClassParams(ClassId cid, const lang::ClassDecl& cls) {
  const ScopedClassCtx cls_guard(current_class_, cid);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  for (const lang::ParamDecl& p : cls.params)
    BindDefaultClassParam(penv, p);
}

std::string Lowerer::ResolveClassSpecMangledName(std::string_view base_name,
                                                 const std::vector<lang::ClassParamArg>& ast_args,
                                                 std::optional<size_t> sidx) const {
  const lang::ClassDecl* base_cls = nullptr;
  ClassId base_cid = ClassId::Invalid();
  if (const auto bit = LookupClassByName(base_name, sidx);
      bit.has_value() && bit->Index() < class_ast_by_id_.size()) {
    base_cid = *bit;
    base_cls = class_ast_by_id_[bit->Index()];
  }
  const std::string_view fmt_base =
      (base_cid.IsValid() && base_cid.Index() < design_.classes.size())
          ? StripTrailingSpecParams(design_.classes[base_cid.Index()].name)
          : StripTrailingSpecParams(base_name);
  if (base_cls != nullptr && base_cls->params.empty())
    return std::string(fmt_base);
  auto canon_type_val = [&](lang::ResolvedType& tv) {
    CanonicalizeClassSpecTypeArg(
        tv, design_, class_ast_by_id_, class_param_envs_, base_cls,
        [&](const auto& dt) { return FormatVirtualInterfaceTypeQuick(dt, sidx); },
        [&](std::string_view n) { return LookupClassByName(n, sidx); },
        [&](ClassId id) { return IsUnspecializedTemplate(id); },
        [&](std::string_view b, const auto& c, const auto& pe) {
          return FormatCanonicalClassSpecName(b, c, pe);
        });
  };

  const std::string base_pkg = (base_cid.IsValid() && base_cid.Index() < class_pkg_by_id_.size())
                                   ? class_pkg_by_id_[base_cid.Index()]
                                   : std::string{};
  std::vector<lang::ClassSpecArg> resolved;
  resolved.reserve(ast_args.size());
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ClassParamArg& arg = ast_args[ai];
    const lang::ParamDecl* pdecl = nullptr;
    if (base_cls != nullptr)
      if (const size_t pi = FindClassParamIndex(base_cls->params, arg.param_name, ai);
          pi < base_cls->params.size())
        pdecl = &base_cls->params[pi];
    lang::ClassSpecArg sa;
    (void)ResolveSingleClassSpecArg(arg, pdecl, sidx, nullptr, sa, nullptr, base_pkg);
    resolved.push_back(std::move(sa));
  }
  std::string raw = lang::FormatClassSpecMangledName(fmt_base, resolved);
  if (base_cls == nullptr)
    return raw;

  // Canonicalize parameter list in declaration order, filling omitted default parameters.
  std::vector<std::optional<lang::ClassSpecArg>> slots(base_cls->params.size());
  for (size_t ai = 0; ai < resolved.size(); ++ai) {
    const size_t target_idx = FindClassParamIndex(base_cls->params, resolved[ai].param_name, ai);
    if (target_idx < slots.size()) {
      lang::ClassSpecArg norm = resolved[ai];
      norm.param_name.clear();
      if (norm.is_type)
        canon_type_val(norm.type_val);
      slots[target_idx] = std::move(norm);
    }
  }

  ClassParamEnv local_penv;
  LocalFrameBuilder param_fb;
  const ScopedValue param_td_guard(block_typedefs_);
  const ScopedActiveLocalFrame param_fb_guard(&param_fb);
  const ScopedPkgCtx base_pkg_guard(current_pkg_ctx_,
                                    !base_pkg.empty() ? base_pkg : current_pkg_ctx_);
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  std::vector<lang::ClassSpecArg> canonical_args;
  canonical_args.reserve(base_cls->params.size());
  for (size_t pi = 0; pi < base_cls->params.size(); ++pi) {
    const lang::ParamDecl& p = base_cls->params[pi];
    lang::ClassSpecArg sa;
    if (slots[pi].has_value()) {
      sa = *slots[pi];
      if (!p.is_type_param && !sa.is_type && !sa.is_string && !sa.is_aggregate)
        sa.value_val = CoerceClassParamLogic(p.type, sa.value_val);
    } else if (p.is_type_param) {
      sa.is_type = true;
      sa.type_val = (p.type.kind == lang::BaseTypeKind::kNamed &&
                     local_penv.type_params.contains(p.type.type_name))
                        ? local_penv.type_params.at(p.type.type_name)
                        : ResolveAstTypeQuick(p.type, sidx);
    } else if (p.default_value != nullptr) {
      const lang::ResolvedType full_prt = ResolveDataTypeFull(p.type, sidx);
      const auto* eff_udims = EffectiveUnpackedDims(p.type, &p.unpacked_dims, sidx);
      const auto* id = std::get_if<lang::IdentExpr>(&p.default_value->node);
      const bool bare_id = id != nullptr && id->package_scope.empty() && id->scope_chain.empty();
      if (eff_udims != nullptr && eff_udims->size() == 1u) {
        if (auto arr = EvalConstArrayLocalParam(full_prt, (*eff_udims)[0], *p.default_value,
                                                eval_sidx, &param_fb))
          sa.is_aggregate = true, sa.aggregate_val = ClassConstArrayToAggregate(*arr);
      } else if (bare_id && local_penv.aggregate_params.contains(id->name))
        sa.is_aggregate = true, sa.aggregate_val = local_penv.aggregate_params.at(id->name);
      else if (!full_prt.is_packed && !full_prt.struct_fields.empty()) {
        if (auto agg = EvalStaticAggregateParam(*p.default_value, full_prt, eval_sidx, &param_fb))
          sa.is_aggregate = true, sa.aggregate_val = std::move(agg);
      } else if (bare_id && local_penv.val_params.contains(id->name))
        sa.value_val = local_penv.val_params.at(id->name);
      else if (bare_id && local_penv.str_params.contains(id->name))
        sa.is_string = true, sa.string_val = local_penv.str_params.at(id->name);
      else if (auto sv = EvalStaticString(*p.default_value, eval_sidx, &param_fb)) {
        if (IsExplicitIntegralParamType(p.type, sidx))
          sa.value_val = PackStringLiteralToLogic4(*sv, full_prt.width, full_prt.is_signed);
        else
          sa.is_string = true, sa.string_val = std::move(*sv);
      } else if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&p.default_value->node)) {
        if (auto pr = EvalStaticAssignPattern(*pat, &full_prt, eval_sidx, &param_fb); pr && *pr)
          sa.value_val = CoerceClassParamLogic(p.type, **pr);
      } else if (auto cv = EvalStaticLogic(*p.default_value, eval_sidx, &param_fb))
        sa.value_val = CoerceClassParamLogic(p.type, *cv);
    }
    if (sa.is_type)
      canon_type_val(sa.type_val);
    if (p.is_type_param || sa.is_type)
      local_penv.type_params.insert_or_assign(p.name, sa.type_val),
          block_typedefs_.insert_or_assign(p.name, sa.type_val);
    else if (sa.is_aggregate && sa.aggregate_val != nullptr)
      local_penv.aggregate_params.insert_or_assign(p.name, sa.aggregate_val);
    else if (sa.is_string)
      local_penv.str_params.insert_or_assign(p.name, sa.string_val),
          param_fb.local_str_params.insert_or_assign(p.name, sa.string_val);
    else
      local_penv.val_params.insert_or_assign(p.name, sa.value_val),
          param_fb.local_val_params.insert_or_assign(p.name, sa.value_val);
    canonical_args.push_back(std::move(sa));
  }
  std::string canonical = lang::FormatClassSpecMangledName(fmt_base, canonical_args);
  return design_.class_by_name.contains(canonical) ? canonical
         : (design_.class_by_name.contains(raw) ? raw : canonical);
}

void Lowerer::ApplyClassSpecOverrides(ClassId cid, const lang::ClassDecl& cls,
                                      const lang::ClassSpecialization& spec) {
  const ScopedClassCtx cls_guard(current_class_, cid);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  std::vector<const lang::ClassSpecArg*> override_by_param(cls.params.size(), nullptr);
  for (size_t ai = 0; ai < spec.args.size(); ++ai)
    if (const size_t ti = FindClassParamIndex(cls.params, spec.args[ai].param_name, ai);
        ti < cls.params.size())
      override_by_param[ti] = &spec.args[ai];
  // Apply overrides and defaulted parameters in declaration order so dependent widths
  // (e.g. `class C #(int W = 8, logic [W-1:0] MASK = 0)`) coerce against the final `W`.
  for (size_t i = 0; i < cls.params.size(); ++i) {
    const lang::ParamDecl& p = cls.params[i];
    const lang::ResolvedType full_prt =
        p.is_type_param ? lang::ResolvedType{} : ResolveDataTypeFull(p.type, std::nullopt);
    auto clear_non_type = [&](const std::string& nm) {
      penv.aggregate_params.erase(nm), penv.array_params.erase(nm), penv.val_params.erase(nm),
          penv.real_params.erase(nm), penv.str_params.erase(nm);
    };
    if (const lang::ClassSpecArg* a = override_by_param[i]; a != nullptr) {
      if (p.is_type_param || a->is_type) {
        lang::ResolvedType tv = a->type_val;
        CanonicalizeClassSpecTypeArg(
            tv, design_, class_ast_by_id_, class_param_envs_, &cls,
            [&](const auto& dt) { return FormatVirtualInterfaceTypeQuick(dt, std::nullopt); },
            [&](std::string_view n) { return LookupClassByName(n, std::nullopt); },
            [&](ClassId id) { return IsUnspecializedTemplate(id); },
            [&](std::string_view b, const auto& c, const auto& pe) {
              return FormatCanonicalClassSpecName(b, c, pe);
            });
        penv.type_params.insert_or_assign(p.name, std::move(tv));
      } else if (a->is_aggregate && a->aggregate_val != nullptr) {
        clear_non_type(p.name);
        penv.aggregate_params.insert_or_assign(p.name, a->aggregate_val);
        if (a->aggregate_val->IsArray())
          PopulateClassArrayParamFromAggregate(penv, p.name, full_prt, *a->aggregate_val);
      } else if (a->is_string) {
        clear_non_type(p.name);
        if (IsExplicitIntegralParamType(p.type, std::nullopt))
          penv.val_params.insert_or_assign(
              p.name, PackStringLiteralToLogic4(a->string_val, full_prt.width, full_prt.is_signed));
        else
          penv.str_params.insert_or_assign(p.name, a->string_val);
      } else if (!p.is_type_param && (p.type.kind == lang::BaseTypeKind::kString ||
                                      full_prt.kind == lang::BaseTypeKind::kString)) {
        clear_non_type(p.name);
        penv.str_params.insert_or_assign(p.name, UnpackLogicToString(a->value_val));
      } else if (!p.is_type_param && (p.type.kind == lang::BaseTypeKind::kReal ||
                                      full_prt.kind == lang::BaseTypeKind::kReal)) {
        clear_non_type(p.name);
        if (const auto u = a->value_val.Resize(64u, a->value_val.IsSigned()).ToU64())
          penv.real_params.insert_or_assign(
              p.name, a->value_val.IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                              : static_cast<double>(*u));
      } else {
        clear_non_type(p.name);
        penv.val_params.insert_or_assign(p.name, CoerceClassParamLogic(p.type, a->value_val));
      }
      continue;
    }
    BindDefaultClassParam(penv, p);
  }
}

void Lowerer::PopulateClassLocalParamsAndTypedefs(ClassId cid, const lang::ClassDecl& cls) {
  const ScopedClassCtx cls_guard(current_class_, cid);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});
  const lang::ElaboratedInstance* owner_inst = (cid.Index() < class_owner_inst_by_id_.size())
                                                   ? class_owner_inst_by_id_[cid.Index()]
                                                   : nullptr;
  const ScopedTempInstScope inst_guard(scopes_, scope_by_elab_, inst_local_classes_, owner_inst);
  const std::optional<size_t> owner_sidx = inst_guard.sidx;
  const size_t eval_sidx = owner_sidx.value_or(scopes_.size());
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  auto register_enum_members = [&](const lang::DataType& dt) {
    if (dt.kind != lang::BaseTypeKind::kEnum)
      return;
    int64_t next_v = 0;
    uint32_t ew = 32u;
    bool esigned = true;
    if (dt.enum_base != nullptr) {
      const lang::ResolvedType brt = ResolveAstTypeQuick(*dt.enum_base, owner_sidx);
      if (brt.width > 0u)
        ew = brt.width, esigned = brt.is_signed;
    }
    for (const lang::EnumMemberDecl& em : dt.enum_members) {
      if (em.value != nullptr)
        if (auto cv = EvalStaticLogic(*em.value, eval_sidx))
          if (auto u = cv->Resize(64, cv->IsSigned()).ToU64())
            next_v = static_cast<int64_t>(*u);
      penv.val_params.insert_or_assign(em.name, Logic4::FromI64(ew, next_v, esigned));
      ++next_v;
    }
  };
  auto eval_array_local_param = [&](const lang::ParamDecl& lp, const lang::RangeDim& dim) {
    if (auto arr = EvalConstArrayLocalParam(ResolveDataTypeFull(lp.type, owner_sidx), dim,
                                            *lp.default_value, eval_sidx)) {
      penv.aggregate_params.insert_or_assign(lp.name, ClassConstArrayToAggregate(*arr));
      penv.array_params.insert_or_assign(lp.name, std::move(*arr));
    }
  };
  const bool is_concrete = !IsUnspecializedTemplate(cid);
  auto instantiate_expr_specs = [&](auto&& self, const lang::Expr* ex) -> void {
    if (!is_concrete || ex == nullptr)
      return;
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            for (const lang::ScopeSegment& seg : node.scope_chain)
              if (!seg.param_args.empty())
                InstantiateNestedClassSpec(seg.name, seg.param_args);
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>)
            self(self, node.lhs.get()), self(self, node.rhs.get());
          else if constexpr (std::is_same_v<T, lang::UnaryExpr>)
            self(self, node.operand.get());
          else if constexpr (std::is_same_v<T, lang::TernaryExpr>)
            self(self, node.cond.get()), self(self, node.then_expr.get()),
                self(self, node.else_expr.get());
          else if constexpr (std::is_same_v<T, lang::CastExpr>)
            self(self, node.operand.get()), self(self, node.width_expr.get());
          else if constexpr (std::is_same_v<T, lang::IndexExpr>)
            self(self, node.base.get()), self(self, node.index.get());
          else if constexpr (std::is_same_v<T, lang::SliceExpr>)
            self(self, node.base.get()), self(self, node.lhs.get()), self(self, node.rhs.get());
          else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            self(self, node.callee.get());
            for (const auto& a : node.args)
              self(self, a.get());
          } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
            for (const auto& item : node.items)
              self(self, item.key_expr.get()), self(self, item.value.get());
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                               std::is_same_v<T, lang::ReplicateExpr>) {
            for (const auto& el : node.elements)
              self(self, el.get());
          }
        },
        ex->node);
  };
  auto eval_local_params = [&]() {
    for (const lang::ParamDecl& lp : cls.local_params) {
      register_enum_members(lp.type);
      if (lp.default_value != nullptr)
        instantiate_expr_specs(instantiate_expr_specs, lp.default_value.get());
      for (const lang::RangeDim& ud : lp.unpacked_dims)
        instantiate_expr_specs(instantiate_expr_specs, ud.msb.get()),
            instantiate_expr_specs(instantiate_expr_specs, ud.lsb.get());
      const auto* eff_lp_udims = EffectiveUnpackedDims(lp.type, &lp.unpacked_dims, owner_sidx);
      if (lp.is_type_param) {
        if (is_concrete && !lp.type.class_param_args.empty())
          InstantiateNestedClassSpec(QualifyPkgType(lp.type.package_name, lp.type.type_name),
                                     lp.type.class_param_args);
        penv.type_params.insert_or_assign(lp.name, ResolveAstTypeQuick(lp.type, owner_sidx));
      } else if (eff_lp_udims != nullptr && !eff_lp_udims->empty()) {
        if (eff_lp_udims->size() == 1u && lp.default_value != nullptr)
          eval_array_local_param(lp, (*eff_lp_udims)[0]);
      } else if (lp.default_value != nullptr) {
        const lang::ResolvedType full_lrt = ResolveDataTypeFull(lp.type, owner_sidx);
        if (!full_lrt.is_packed && !full_lrt.struct_fields.empty())
          if (auto agg = EvalStaticAggregateParam(*lp.default_value, full_lrt, eval_sidx)) {
            penv.aggregate_params.insert_or_assign(lp.name, std::move(agg));
            penv.val_params.erase(lp.name);
            continue;
          }
        const lang::ResolvedType lrt = ResolveAstTypeQuick(lp.type, owner_sidx);
        const bool is_real_t =
            lp.type.kind == lang::BaseTypeKind::kReal || lrt.kind == lang::BaseTypeKind::kReal;
        const bool is_str_t =
            lp.type.kind == lang::BaseTypeKind::kString || lrt.kind == lang::BaseTypeKind::kString;
        if (is_real_t) {
          if (auto rv = EvalStaticReal(*lp.default_value, eval_sidx))
            penv.real_params.insert_or_assign(lp.name, *rv);
        } else if (is_str_t) {
          if (auto sv = EvalStaticString(*lp.default_value, eval_sidx))
            penv.str_params.insert_or_assign(lp.name, std::move(*sv));
          else if (auto lv = EvalStaticLogic(*lp.default_value, eval_sidx))
            penv.str_params.insert_or_assign(lp.name, UnpackLogicToString(*lv));
        } else if (auto sv = EvalStaticString(*lp.default_value, eval_sidx)) {
          if (IsExplicitIntegralParamType(lp.type, std::nullopt))
            penv.val_params.insert_or_assign(
                lp.name, PackStringLiteralToLogic4(*sv, lrt.width, lrt.is_signed));
          else
            penv.str_params.insert_or_assign(lp.name, std::move(*sv));
        } else if (const auto* pat =
                       std::get_if<lang::AssignPatternExpr>(&lp.default_value->node)) {
          if (auto pr = EvalStaticAssignPattern(*pat, &full_lrt, eval_sidx); pr && *pr)
            penv.val_params.insert_or_assign(lp.name, CoerceClassParamLogic(lp.type, **pr));
        } else if (auto cv = EvalStaticLogic(*lp.default_value, eval_sidx))
          penv.val_params.insert_or_assign(lp.name, CoerceClassParamLogic(lp.type, *cv));
        else if (auto rv = EvalStaticReal(*lp.default_value, eval_sidx))
          penv.real_params.insert_or_assign(lp.name, *rv);
      }
    }
  };
  auto mat_bare_default = [&](std::string_view tname, std::string_view pkg_q = {}) {
    if (!is_concrete || tname.empty())
      return;
    const bool is_pkg_q =
        pkg_q.empty() || pkg_q == "$unit" || elab_.packages.contains(std::string(pkg_q));
    const std::string qual =
        is_pkg_q ? std::string{} : (std::string(pkg_q) + "::" + std::string(tname));
    const auto bit = is_pkg_q ? LookupClassByName(tname, owner_sidx, pkg_q)
                              : LookupClassByName(qual, owner_sidx);
    if (!bit.has_value() || !IsUnspecializedTemplate(*bit) ||
        bit->Index() >= class_ast_by_id_.size() || bit->Index() >= class_param_envs_.size())
      return;
    const lang::ClassDecl* bcls = class_ast_by_id_[bit->Index()];
    if (bcls == nullptr || !AllClassParamsHaveDefaults(*bcls))
      return;
    const std::string bname = design_.classes[bit->Index()].name;
    lang::ClassSpecialization bspec{.base_class_name = bname};
    InstantiateClassSpecialization(
        FormatCanonicalClassSpecName(bname, *bcls, class_param_envs_[bit->Index()]), bspec);
  };
  auto eval_typedefs = [&]() {
    for (const lang::TypedefDecl& td : cls.typedefs) {
      if (is_concrete && td.type.kind == lang::BaseTypeKind::kNamed) {
        if (!td.type.package_name.empty() && td.type.package_name != "$unit" &&
            !elab_.packages.contains(td.type.package_name))
          mat_bare_default(td.type.package_name);
        if (!td.type.class_param_args.empty())
          InstantiateNestedClassSpec(QualifyPkgType(td.type.package_name, td.type.type_name),
                                     td.type.class_param_args);
        else if (!(td.type.type_name == td.name && td.type.package_name.empty()))
          mat_bare_default(td.type.type_name, td.type.package_name);
      }
      register_enum_members(td.type);
      penv.typedefs.insert_or_assign(td.name, ResolveAstTypeQuick(td.type, owner_sidx));
    }
  };
  eval_local_params(), eval_typedefs();
  if (!cls.local_params.empty() && !cls.typedefs.empty())
    eval_local_params(), eval_typedefs();
  for (const lang::VarDecl& f : cls.fields) {
    register_enum_members(f.type);
    if (f.type.kind == lang::BaseTypeKind::kNamed) {
      if (!f.type.package_name.empty() && f.type.package_name != "$unit" &&
          !elab_.packages.contains(f.type.package_name))
        mat_bare_default(f.type.package_name);
      if (f.type.class_param_args.empty())
        mat_bare_default(f.type.type_name, f.type.package_name);
    }
  }
  if (is_concrete) {
    for (const lang::ParamDecl& p : cls.params)
      if (p.is_type_param && !p.type.class_param_args.empty())
        if (const auto tit = penv.type_params.find(p.name);
            tit != penv.type_params.end() &&
            !design_.class_by_name.contains(tit->second.type_name) &&
            tit->second.type_name == ResolveAstTypeQuick(p.type, owner_sidx).type_name)
          InstantiateNestedClassSpec(QualifyPkgType(p.type.package_name, p.type.type_name),
                                     p.type.class_param_args);
    ScanClassMethodAndFieldSpecs(cid, cls, owner_sidx);
  }
  auto instantiate_base_ref = [&](std::string_view raw_base,
                                  const lang::CompactVector<lang::ClassParamArg>& explicit_args) {
    if (!is_concrete || raw_base.empty())
      return;
    const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(cid, raw_base, owner_sidx);
    if (!explicit_args.empty())
      InstantiateNestedClassSpec(resolved.base_name, explicit_args);
    else if (resolved.param_args != nullptr && !resolved.param_args->empty()) {
      const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, resolved.def_pkg);
      InstantiateNestedClassSpec(resolved.base_name, *resolved.param_args);
    } else
      mat_bare_default(resolved.base_name);
  };
  instantiate_base_ref(cls.base_name, cls.base_param_args);
  for (const lang::ClassBaseRef& extra : cls.extra_bases)
    instantiate_base_ref(extra.name, extra.param_args);
  for (const lang::ClassBaseRef& iface : cls.implements_list)
    instantiate_base_ref(iface.name, iface.param_args);
}

void Lowerer::RegisterClassStaticField(ir::SimClassDef& def, const lang::VarDecl& f) {
  if (def.static_fields.contains(f.name))
    return;
  const lang::ResolvedType frt = ResolveAstTypeQuick(f.type, std::nullopt);
  auto uinfo = ResolveClassFieldUnpackedDims(f, frt, std::nullopt, scopes_.size());
  const ir::HvlKind hk = uinfo.hk;
  uint32_t key_w = !uinfo.fm_udims.empty() ? uinfo.fm_udims[0].key_width : 0u;
  bool key_sg = !uinfo.fm_udims.empty() ? uinfo.fm_udims[0].key_signed : true;
  const auto* td_ud = LookupTypedefUnpackedDims(f.type, std::nullopt);
  if (hk == ir::HvlKind::kAssocArray && !uinfo.key_is_str && key_w == 0u) {
    lang::RangeDim tmp_dim;
    const lang::RangeDim* adim =
        !f.unpacked_dims.empty() ? &f.unpacked_dims[0]
                                 : ((td_ud != nullptr && !td_ud->empty()) ? &(*td_ud)[0] : nullptr);
    if (adim == nullptr && !uinfo.resolved_udims.empty() &&
        uinfo.resolved_udims[0].kind == lang::RangeDim::Kind::kAssociative)
      tmp_dim.kind = lang::RangeDim::Kind::kAssociative,
      tmp_dim.assoc_key_type = uinfo.resolved_udims[0].assoc_key_type, adim = &tmp_dim;
    if (adim != nullptr)
      if (const auto aki = TryResolveAssocKeyDim(*adim, std::nullopt))
        key_w = aki->key_width, key_sg = aki->key_signed;
  }
  uint32_t fixed_arr_sz = uinfo.fixed_arr_sz;
  int64_t fixed_arr_lo = uinfo.fixed_arr_lo;
  bool fixed_arr_desc = uinfo.fixed_arr_desc;
  if (hk == ir::HvlKind::kAssocArray && uinfo.fm_udims.size() >= 2u &&
      uinfo.fm_udims[1].kind == ir::HvlKind::kDynArray && uinfo.fm_udims[1].fixed_size > 0u) {
    fixed_arr_sz = uinfo.fm_udims[1].fixed_size;
    fixed_arr_lo = uinfo.fm_udims[1].fixed_lo;
    fixed_arr_desc = uinfo.fm_udims[1].fixed_descending;
  }
  const bool has_udims = !uinfo.fm_udims.empty();
  const ir::HvlKind leaf_hk = ClassifyHvlKind(frt, {});
  ir::HvlKind elem_hk = LookupInnerElemHvlKind(f.type, f.unpacked_dims, std::nullopt);
  if (elem_hk == ir::HvlKind::kNone && uinfo.fm_udims.size() >= 2u)
    elem_hk = uinfo.fm_udims[1].kind;
  uint32_t elem_w = frt.width;
  bool elem_sg = frt.is_signed;
  const bool sh_elem =
      elem_hk == ir::HvlKind::kNone && uinfo.fm_udims.size() == 1u && IsScalarHandleHvlKind(leaf_hk);
  if (sh_elem)
    elem_hk = leaf_hk, elem_w = 64u, elem_sg = false;
  ClassId fcid = ClassId::Invalid();
  std::optional<uint32_t> fcgid;
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       frt.kind == lang::BaseTypeKind::kNamed))
    if (const auto fit = LookupClassByName(frt.type_name, std::nullopt); fit.has_value())
      fcid = *fit;
  if (leaf_hk == ir::HvlKind::kCovergroup)
    if (const auto git = design_.covergroup_by_name.find(frt.type_name);
        git != design_.covergroup_by_name.end())
      fcgid = git->second;
  Logic4 init_val = (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : DefaultInitForType(frt);
  const bool is_real = frt.kind == lang::BaseTypeKind::kReal;
  bool needs_init = f.init != nullptr;
  if (needs_init && hk == ir::HvlKind::kNone && !is_real)
    if (auto cv = EvalStaticLogic(*f.init, scopes_.size()); cv.has_value())
      init_val = cv->Resize(frt.width, frt.is_signed), needs_init = false;
  std::vector<uint32_t> emb_offs;
  std::vector<ir::HvlKind> emb_kinds;
  CollectStructHandleOffsets(&f.type, frt, std::nullopt, f.name, emb_offs);
  AlignStructHandleKinds(frt.struct_fields, emb_offs, emb_kinds);
  const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
  design_.signals.push_back(ir::SimSignal{
      .id = ssid,
      .scope = ScopeId::Invalid(),
      .name = def.name + "::" + f.name,
      .full_path = def.name + "::" + f.name,
      .width = (hk != ir::HvlKind::kNone) ? 64u : frt.width,
      .msb = frt.msb, .lsb = frt.lsb,
      .is_signed = (hk != ir::HvlKind::kNone) ? false : frt.is_signed,
      .four_state = (hk != ir::HvlKind::kNone) ? false : frt.four_state,
      .net_kind = NetKind::kVar, .hvl_kind = hk, .class_id = fcid, .covergroup_id = fcgid,
      .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(frt) : std::nullopt,
      .hvl_key_is_string = uinfo.key_is_str,
      .hvl_key_width = key_w,
      .hvl_key_signed = key_sg,
      .hvl_key_class_id = uinfo.key_cid,
      .hvl_key_enum_id = uinfo.key_eid,
      .hvl_elem_is_string = (frt.kind == lang::BaseTypeKind::kString),
      .hvl_elem_is_real = is_real && hk != ir::HvlKind::kNone,
      .hvl_elem_kind = elem_hk,
      .hvl_elem_width = elem_w,
      .hvl_elem_signed = elem_sg,
      .hvl_elem_four_state = !sh_elem && frt.four_state,
      .queue_capacity = has_udims ? uinfo.fm_udims[0].queue_capacity
                                  : OuterQueueCapacity(f.type, f.unpacked_dims, std::nullopt),
      .elem_queue_capacity = (uinfo.fm_udims.size() >= 2u)
                                 ? uinfo.fm_udims[1].queue_capacity
                                 : InnerQueueCapacity(f.type, f.unpacked_dims, std::nullopt),
      .fixed_array_size = fixed_arr_sz,
      .fixed_array_lo = fixed_arr_lo,
      .fixed_array_descending = fixed_arr_desc,
      .init_val = std::move(init_val),
      .struct_fields = InternStructFields(frt.struct_fields),
      .embedded_handle_offsets = std::move(emb_offs),
      .embedded_handle_kinds = std::move(emb_kinds),
      .loc = f.loc,
      .is_real = is_real && hk == ir::HvlKind::kNone,
      .is_shortreal = frt.is_shortreal,
      .is_const = f.is_const,
  });
  if (hk == ir::HvlKind::kNone && !has_udims && frt.packed_dims.size() >= 2u)
    design_.signal_packed_dims.emplace(ssid.raw, frt.packed_dims);
  if (!uinfo.fm_udims.empty())
    sig_unpacked_dim_count_[ssid.raw] = static_cast<uint32_t>(uinfo.fm_udims.size());
  if (has_udims || !frt.struct_fields.empty() || !frt.packed_dims.empty() || frt.width > 1u ||
      frt.kind == lang::BaseTypeKind::kString) {
    if (def.id.Index() >= class_field_types_.size())
      class_field_types_.resize(design_.classes.size());
    lang::ResolvedType crt = frt;
    if (!uinfo.resolved_udims.empty())
      crt.unpacked_dims = std::move(uinfo.resolved_udims);
    class_field_types_[def.id.Index()].insert_or_assign(f.name, std::move(crt));
  }
  if (needs_init && !IsUnspecializedTemplate(def.id))
    global_inits_.push_back({.decl = &f, .signal = ssid,
                             .pkg_name = class_pkg_by_id_[def.id.Index()], .owner_class = def.id});
  def.static_fields.emplace(f.name, ssid);
  def.static_field_access.emplace(
      f.name, ir::ClassMemberAccess{.is_local = f.is_local, .is_protected = f.is_protected,
                                    .is_const = f.is_const,
                                    .has_const_init = f.is_const && (f.init != nullptr),
                                    .owner_class = def.id});
}

Result<ir::IrExprPtr> Lowerer::LowerStructContainerIndexRead(
    StructFieldChain chain, const std::vector<const lang::Expr*>& idxs, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  const lang::ResolvedStructField& lf = *chain.leaf_field;
  auto dim_hk = [&](size_t d) -> ir::HvlKind {
    if (d >= lf.unpacked_dims.size())
      return lf.is_string ? ir::HvlKind::kString : ir::HvlKind::kNone;
    return UnpackedDimHvlKind(lf.unpacked_dims[d].kind, ir::HvlKind::kDynArray);
  };
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur,
                        LowerStructMemberChainRead(std::move(chain), sidx, fb, pkg_ctx, loc));
  const size_t n = std::min(idxs.size(), lf.unpacked_dims.size());
  for (size_t d = 0u; d < n; ++d) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
    cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                       .kind = dim_hk(d),
                                       .elem_kind = dim_hk(d + 1u),
                                       .elem_is_real = (d + 1u == lf.unpacked_dims.size()) &&
                                                       lf.is_real,
                                       .key_expr = std::move(ke)},
        .loc = loc});
  }
  return cur;
}

bool Lowerer::PopulateStructFieldCollectionLit(const lang::Expr& lhs_ast,
                                               std::optional<size_t> sidx,
                                               const LocalFrameBuilder* fb,
                                               ir::CollectionLitIrExpr& clit,
                                               lang::ResolvedType& elem_rt_out) {
  const auto schain = TryResolveStructMemberChain(lhs_ast, sidx, fb);
  if (!schain.has_value() || schain->leaf_field == nullptr ||
      schain->leaf_field->unpacked_dims.empty())
    return false;
  const lang::ResolvedStructField& lf = *schain->leaf_field;
  clit.elem_width = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : lf.width;
  clit.elem_signed = lf.is_signed, clit.elem_four_state = lf.four_state,
  clit.elem_is_string = lf.is_string;
  if (lf.unpacked_dims[0].kind == lang::RangeDim::Kind::kAssociative) {
    lang::RangeDim tmp{.kind = lang::RangeDim::Kind::kAssociative,
                       .assoc_key_type = lf.unpacked_dims[0].assoc_key_type};
    if (const auto aki = TryResolveAssocKeyDim(tmp, sidx); aki.has_value())
      clit.key_is_string = aki->is_string, clit.key_width = aki->key_width,
      clit.key_signed = aki->key_signed;
  }
  if (lf.unpacked_dims.size() >= 2u)
    clit.elem_kind = UnpackedDimHvlKind(lf.unpacked_dims[1].kind, ir::HvlKind::kNone),
    clit.elem_is_handle = (clit.elem_kind != ir::HvlKind::kNone);
  else if (!lf.sub_fields.empty())
    elem_rt_out.struct_fields = lf.sub_fields,
    CollectEmbeddedStructHandles(lf.sub_fields, 0u, clit.elem_handle_offsets,
                                 clit.elem_handle_kinds);
  return true;
}

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds) {
  if (fields.empty())
    return;
  std::vector<uint32_t> raw_offs;
  std::vector<ir::HvlKind> raw_kinds;
  CollectEmbeddedStructHandles(fields, 0u, raw_offs, raw_kinds);
  const size_t base_n = offs.size(), raw_n = std::min(raw_offs.size(), raw_kinds.size());
  for (size_t i = 0u; i < raw_n; ++i)
    if ((raw_kinds[i] == ir::HvlKind::kQueue || raw_kinds[i] == ir::HvlKind::kDynArray ||
         raw_kinds[i] == ir::HvlKind::kAssocArray) &&
        !std::binary_search(offs.begin(), offs.begin() + static_cast<std::ptrdiff_t>(base_n),
                            raw_offs[i]))
      offs.push_back(raw_offs[i]);
  if (offs.size() > base_n)
    std::sort(offs.begin(), offs.end()),
        offs.erase(std::unique(offs.begin(), offs.end()), offs.end());
  kinds.assign(offs.size(), ir::HvlKind::kNone);
  for (size_t i = 0u; i < raw_n; ++i)
    if (raw_kinds[i] != ir::HvlKind::kNone)
      if (const auto it = std::lower_bound(offs.begin(), offs.end(), raw_offs[i]);
          it != offs.end() && *it == raw_offs[i])
        kinds[static_cast<size_t>(it - offs.begin())] = raw_kinds[i];
}

}  // namespace svpp::frontend::detail
