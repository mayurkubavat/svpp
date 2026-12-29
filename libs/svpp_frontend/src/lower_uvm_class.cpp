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

Logic4 Lowerer::PackStringLiteralToLogic4(std::string_view text, uint32_t width, bool is_signed) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  Logic4 out = Logic4::Zero(w, is_signed);
  const size_t n = text.size();
  for (size_t idx = 0; idx < n; ++idx) {
    const auto byte_val = static_cast<uint8_t>(text[n - 1u - idx]);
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
    penv.type_params.insert_or_assign(p.name, ResolveAstTypeQuick(p.type, std::nullopt));
    return;
  }
  if (p.default_value == nullptr) {
    return;
  }
  const lang::ResolvedType full_prt = ResolveDataTypeFull(p.type, std::nullopt);
  const auto* eff_udims = EffectiveUnpackedDims(p.type, &p.unpacked_dims, std::nullopt);
  if (eff_udims != nullptr && !eff_udims->empty()) {
    if (eff_udims->size() == 1u) {
      if (auto arr =
              EvalConstArrayLocalParam(full_prt, (*eff_udims)[0], *p.default_value, scopes_.size());
          arr.has_value()) {
        penv.aggregate_params.insert_or_assign(p.name, ClassConstArrayToAggregate(*arr));
        penv.array_params.insert_or_assign(p.name, std::move(*arr));
        penv.val_params.erase(p.name);
        return;
      }
    }
    if (auto agg = EvalStaticAggregateParam(*p.default_value, full_prt, scopes_.size());
        agg != nullptr) {
      penv.aggregate_params.insert_or_assign(p.name, std::move(agg));
      penv.val_params.erase(p.name);
    }
    return;
  }
  if (!full_prt.is_packed && !full_prt.struct_fields.empty()) {
    if (auto agg = EvalStaticAggregateParam(*p.default_value, full_prt, scopes_.size());
        agg != nullptr) {
      penv.aggregate_params.insert_or_assign(p.name, std::move(agg));
      penv.val_params.erase(p.name);
    }
    return;
  }
  if (p.type.kind == lang::BaseTypeKind::kReal || full_prt.kind == lang::BaseTypeKind::kReal) {
    if (auto rv = EvalStaticReal(*p.default_value, scopes_.size()); rv.has_value()) {
      penv.real_params.insert_or_assign(p.name, *rv);
    }
  } else if (p.type.kind == lang::BaseTypeKind::kString ||
             full_prt.kind == lang::BaseTypeKind::kString) {
    if (auto sv = EvalStaticString(*p.default_value, scopes_.size()); sv.has_value()) {
      penv.str_params.insert_or_assign(p.name, std::move(*sv));
    } else if (auto lv = EvalStaticLogic(*p.default_value, scopes_.size()); lv.has_value()) {
      penv.str_params.insert_or_assign(p.name, UnpackLogicToString(*lv));
    }
  } else if (auto sv = EvalStaticString(*p.default_value, scopes_.size()); sv.has_value()) {
    if (IsExplicitIntegralParamType(p.type, std::nullopt)) {
      penv.val_params.insert_or_assign(
          p.name, PackStringLiteralToLogic4(*sv, full_prt.width, full_prt.is_signed));
    } else {
      penv.str_params.insert_or_assign(p.name, std::move(*sv));
    }
  } else if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&p.default_value->node)) {
    if (auto pr = EvalStaticAssignPattern(*pat, &full_prt, scopes_.size());
        pr.has_value() && pr->has_value()) {
      penv.val_params.insert_or_assign(p.name, CoerceClassParamLogic(p.type, **pr));
    }
  } else if (auto cv = EvalStaticLogic(*p.default_value, scopes_.size()); cv.has_value()) {
    penv.val_params.insert_or_assign(p.name, CoerceClassParamLogic(p.type, *cv));
  } else if (auto rv = EvalStaticReal(*p.default_value, scopes_.size()); rv.has_value()) {
    penv.real_params.insert_or_assign(p.name, *rv);
  }
}

void Lowerer::BindDefaultClassParams(ClassId cid, const lang::ClassDecl& cls) {
  const ScopedClassCtx cls_guard(current_class_, cid);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  for (const lang::ParamDecl& p : cls.params) {
    BindDefaultClassParam(penv, p);
  }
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
          ? std::string_view(design_.classes[base_cid.Index()].name)
          : base_name;
  if (base_cls != nullptr && base_cls->params.empty()) {
    return std::string(fmt_base);
  }

  const std::string base_pkg = (base_cid.IsValid() && base_cid.Index() < class_pkg_by_id_.size())
                                   ? class_pkg_by_id_[base_cid.Index()]
                                   : std::string{};
  std::vector<lang::ClassSpecArg> resolved;
  resolved.reserve(ast_args.size());
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ClassParamArg& arg = ast_args[ai];
    const lang::ParamDecl* pdecl = nullptr;
    if (base_cls != nullptr) {
      if (!arg.param_name.empty()) {
        for (const lang::ParamDecl& p : base_cls->params) {
          if (p.name == arg.param_name) {
            pdecl = &p;
            break;
          }
        }
      } else if (ai < base_cls->params.size()) {
        pdecl = &base_cls->params[ai];
      }
    }
    lang::ClassSpecArg sa;
    (void)ResolveSingleClassSpecArg(arg, pdecl, sidx, nullptr, sa, nullptr, base_pkg);
    resolved.push_back(std::move(sa));
  }
  std::string raw = lang::FormatClassSpecMangledName(fmt_base, resolved);
  if (base_cls == nullptr) {
    return raw;
  }

  // Canonicalize parameter list in declaration order, filling omitted default parameters
  // (including dependent type parameters like `type RSP = REQ`, IEEE 1800-2023 §8.25).
  std::vector<std::optional<lang::ClassSpecArg>> slots(base_cls->params.size());
  for (size_t ai = 0; ai < resolved.size(); ++ai) {
    size_t target_idx = base_cls->params.size();
    if (!resolved[ai].param_name.empty()) {
      for (size_t pi = 0; pi < base_cls->params.size(); ++pi) {
        if (base_cls->params[pi].name == resolved[ai].param_name) {
          target_idx = pi;
          break;
        }
      }
    } else if (ai < base_cls->params.size()) {
      target_idx = ai;
    }
    if (target_idx < slots.size()) {
      lang::ClassSpecArg norm = resolved[ai];
      norm.param_name.clear();
      if (norm.is_type && !norm.type_val.type_name.empty()) {
        if (const auto cit = design_.class_by_name.find(norm.type_val.type_name);
            cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
          norm.type_val.type_name = design_.classes[cit->second.Index()].name;
        }
      }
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
      if (!p.is_type_param && !sa.is_type && !sa.is_string && !sa.is_aggregate) {
        sa.value_val = CoerceClassParamLogic(p.type, sa.value_val);
      }
    } else if (p.is_type_param) {
      sa.is_type = true;
      if (p.type.kind == lang::BaseTypeKind::kNamed &&
          local_penv.type_params.contains(p.type.type_name)) {
        sa.type_val = local_penv.type_params.at(p.type.type_name);
      } else {
        sa.type_val = ResolveAstTypeQuick(p.type, sidx);
      }
    } else if (p.default_value != nullptr) {
      const lang::ResolvedType full_prt = ResolveDataTypeFull(p.type, sidx);
      const auto* eff_udims = EffectiveUnpackedDims(p.type, &p.unpacked_dims, sidx);
      const bool is_unpacked_struct = !full_prt.is_packed && !full_prt.struct_fields.empty();
      if (eff_udims != nullptr && eff_udims->size() == 1u) {
        if (auto arr = EvalConstArrayLocalParam(full_prt, (*eff_udims)[0], *p.default_value,
                                                eval_sidx, &param_fb);
            arr.has_value()) {
          sa.is_aggregate = true;
          sa.aggregate_val = ClassConstArrayToAggregate(*arr);
        }
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&p.default_value->node);
                 id != nullptr && id->package_scope.empty() && id->scope_chain.empty() &&
                 local_penv.aggregate_params.contains(id->name)) {
        sa.is_aggregate = true;
        sa.aggregate_val = local_penv.aggregate_params.at(id->name);
      } else if (is_unpacked_struct) {
        if (auto agg = EvalStaticAggregateParam(*p.default_value, full_prt, eval_sidx, &param_fb);
            agg != nullptr) {
          sa.is_aggregate = true;
          sa.aggregate_val = std::move(agg);
        }
      } else if (const auto* id1 = std::get_if<lang::IdentExpr>(&p.default_value->node);
                 id1 != nullptr && id1->package_scope.empty() && id1->scope_chain.empty() &&
                 local_penv.val_params.contains(id1->name)) {
        sa.value_val = local_penv.val_params.at(id1->name);
      } else if (const auto* id2 = std::get_if<lang::IdentExpr>(&p.default_value->node);
                 id2 != nullptr && id2->package_scope.empty() && id2->scope_chain.empty() &&
                 local_penv.str_params.contains(id2->name)) {
        sa.is_string = true;
        sa.string_val = local_penv.str_params.at(id2->name);
      } else if (auto sv = EvalStaticString(*p.default_value, eval_sidx, &param_fb);
                 sv.has_value()) {
        if (IsExplicitIntegralParamType(p.type, sidx)) {
          sa.value_val = PackStringLiteralToLogic4(*sv, full_prt.width, full_prt.is_signed);
        } else {
          sa.is_string = true;
          sa.string_val = std::move(*sv);
        }
      } else if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&p.default_value->node);
                 pat != nullptr) {
        if (auto pr = EvalStaticAssignPattern(*pat, &full_prt, eval_sidx, &param_fb);
            pr.has_value() && pr->has_value()) {
          sa.value_val = CoerceClassParamLogic(p.type, **pr);
        }
      } else if (auto cv = EvalStaticLogic(*p.default_value, eval_sidx, &param_fb);
                 cv.has_value()) {
        sa.value_val = CoerceClassParamLogic(p.type, *cv);
      }
    }
    if (sa.is_type && !sa.type_val.type_name.empty()) {
      if (const auto cit = design_.class_by_name.find(sa.type_val.type_name);
          cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
        sa.type_val.type_name = design_.classes[cit->second.Index()].name;
      }
    }
    if (p.is_type_param || sa.is_type) {
      local_penv.type_params.insert_or_assign(p.name, sa.type_val);
      block_typedefs_.insert_or_assign(p.name, sa.type_val);
    } else if (sa.is_aggregate && sa.aggregate_val != nullptr) {
      local_penv.aggregate_params.insert_or_assign(p.name, sa.aggregate_val);
    } else if (sa.is_string) {
      local_penv.str_params.insert_or_assign(p.name, sa.string_val);
      param_fb.local_str_params.insert_or_assign(p.name, sa.string_val);
    } else {
      local_penv.val_params.insert_or_assign(p.name, sa.value_val);
      param_fb.local_val_params.insert_or_assign(p.name, sa.value_val);
    }
    canonical_args.push_back(std::move(sa));
  }
  std::string canonical = lang::FormatClassSpecMangledName(fmt_base, canonical_args);
  if (design_.class_by_name.contains(canonical)) {
    return canonical;
  }
  if (design_.class_by_name.contains(raw)) {
    return raw;
  }
  return canonical;
}

void Lowerer::ApplyClassSpecOverrides(ClassId cid, const lang::ClassDecl& cls,
                                      const lang::ClassSpecialization& spec) {
  const ScopedClassCtx cls_guard(current_class_, cid);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  std::vector<const lang::ClassSpecArg*> override_by_param(cls.params.size(), nullptr);
  for (size_t ai = 0; ai < spec.args.size(); ++ai) {
    const lang::ClassSpecArg& a = spec.args[ai];
    size_t target_idx = cls.params.size();
    if (!a.param_name.empty()) {
      for (size_t pi = 0; pi < cls.params.size(); ++pi) {
        if (cls.params[pi].name == a.param_name) {
          target_idx = pi;
          break;
        }
      }
    } else if (ai < cls.params.size()) {
      target_idx = ai;
    }
    if (target_idx < cls.params.size()) {
      override_by_param[target_idx] = &a;
    }
  }
  // Apply overrides and defaulted parameters in declaration order so dependent widths
  // (e.g. `class C #(int W = 8, logic [W-1:0] MASK = 0)`) coerce against the final `W`.
  for (size_t i = 0; i < cls.params.size(); ++i) {
    const lang::ParamDecl& p = cls.params[i];
    const lang::ResolvedType full_prt =
        p.is_type_param ? lang::ResolvedType{} : ResolveDataTypeFull(p.type, std::nullopt);
    const bool is_real_t = !p.is_type_param && (p.type.kind == lang::BaseTypeKind::kReal ||
                                                full_prt.kind == lang::BaseTypeKind::kReal);
    const bool is_str_t = !p.is_type_param && (p.type.kind == lang::BaseTypeKind::kString ||
                                               full_prt.kind == lang::BaseTypeKind::kString);
    if (const lang::ClassSpecArg* a = override_by_param[i]; a != nullptr) {
      if (p.is_type_param || a->is_type) {
        lang::ResolvedType tv = a->type_val;
        if (!tv.type_name.empty()) {
          if (const auto cit = design_.class_by_name.find(tv.type_name);
              cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
            tv.type_name = design_.classes[cit->second.Index()].name;
          }
        }
        penv.type_params.insert_or_assign(p.name, std::move(tv));
      } else if (a->is_aggregate && a->aggregate_val != nullptr) {
        penv.aggregate_params.insert_or_assign(p.name, a->aggregate_val);
        penv.val_params.erase(p.name);
        penv.real_params.erase(p.name);
        penv.str_params.erase(p.name);
        if (a->aggregate_val->IsArray()) {
          PopulateClassArrayParamFromAggregate(penv, p.name, full_prt, *a->aggregate_val);
        }
      } else if (a->is_string) {
        penv.aggregate_params.erase(p.name);
        penv.array_params.erase(p.name);
        penv.real_params.erase(p.name);
        if (IsExplicitIntegralParamType(p.type, std::nullopt)) {
          penv.str_params.erase(p.name);
          penv.val_params.insert_or_assign(
              p.name, PackStringLiteralToLogic4(a->string_val, full_prt.width, full_prt.is_signed));
        } else {
          penv.val_params.erase(p.name);
          penv.str_params.insert_or_assign(p.name, a->string_val);
        }
      } else if (is_str_t) {
        penv.aggregate_params.erase(p.name);
        penv.array_params.erase(p.name);
        penv.val_params.erase(p.name);
        penv.real_params.erase(p.name);
        penv.str_params.insert_or_assign(p.name, UnpackLogicToString(a->value_val));
      } else if (is_real_t) {
        penv.aggregate_params.erase(p.name);
        penv.array_params.erase(p.name);
        penv.val_params.erase(p.name);
        penv.str_params.erase(p.name);
        if (const auto u = a->value_val.Resize(64u, a->value_val.IsSigned()).ToU64()) {
          penv.real_params.insert_or_assign(
              p.name, a->value_val.IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                              : static_cast<double>(*u));
        }
      } else {
        penv.aggregate_params.erase(p.name);
        penv.array_params.erase(p.name);
        penv.real_params.erase(p.name);
        penv.str_params.erase(p.name);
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
  auto register_enum_members = [&](const lang::DataType& dt) {
    if (dt.kind != lang::BaseTypeKind::kEnum) {
      return;
    }
    int64_t next_v = 0;
    uint32_t ew = 32u;
    bool esigned = true;
    if (dt.enum_base != nullptr) {
      const lang::ResolvedType brt = ResolveAstTypeQuick(*dt.enum_base, owner_sidx);
      if (brt.width > 0u) {
        ew = brt.width;
        esigned = brt.is_signed;
      }
    }
    for (const lang::EnumMemberDecl& em : dt.enum_members) {
      if (em.value != nullptr) {
        if (auto cv = EvalStaticLogic(*em.value, eval_sidx); cv.has_value()) {
          if (auto u = cv->Resize(64, cv->IsSigned()).ToU64(); u.has_value()) {
            next_v = static_cast<int64_t>(*u);
          }
        }
      }
      class_param_envs_[cid.Index()].val_params.insert_or_assign(
          em.name, Logic4::FromI64(ew, next_v, esigned));
      ++next_v;
    }
  };
  auto eval_array_local_param = [&](const lang::ParamDecl& lp, const lang::RangeDim& dim) {
    const lang::ResolvedType ert = ResolveDataTypeFull(lp.type, owner_sidx);
    if (auto arr = EvalConstArrayLocalParam(ert, dim, *lp.default_value, eval_sidx);
        arr.has_value()) {
      class_param_envs_[cid.Index()].aggregate_params.insert_or_assign(
          lp.name, ClassConstArrayToAggregate(*arr));
      class_param_envs_[cid.Index()].array_params.insert_or_assign(lp.name, std::move(*arr));
    }
  };
  const bool is_concrete = !IsUnspecializedTemplate(cid);
  auto instantiate_expr_specs = [&](auto&& self, const lang::Expr* ex) -> void {
    if (!is_concrete || ex == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            for (const lang::ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                InstantiateNestedClassSpec(seg.name, seg.param_args);
              }
            }
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            self(self, node.lhs.get());
            self(self, node.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            self(self, node.operand.get());
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            self(self, node.cond.get());
            self(self, node.then_expr.get());
            self(self, node.else_expr.get());
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            self(self, node.operand.get());
            self(self, node.width_expr.get());
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            self(self, node.base.get());
            self(self, node.index.get());
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            self(self, node.base.get());
            self(self, node.lhs.get());
            self(self, node.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            self(self, node.callee.get());
            for (const auto& a : node.args) {
              self(self, a.get());
            }
          } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
            for (const auto& item : node.items) {
              self(self, item.key_expr.get());
              self(self, item.value.get());
            }
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                               std::is_same_v<T, lang::ReplicateExpr>) {
            for (const auto& el : node.elements) {
              self(self, el.get());
            }
          }
        },
        ex->node);
  };
  auto eval_local_params = [&]() {
    for (const lang::ParamDecl& lp : cls.local_params) {
      register_enum_members(lp.type);
      if (lp.default_value != nullptr) {
        instantiate_expr_specs(instantiate_expr_specs, lp.default_value.get());
      }
      for (const lang::RangeDim& ud : lp.unpacked_dims) {
        instantiate_expr_specs(instantiate_expr_specs, ud.msb.get());
        instantiate_expr_specs(instantiate_expr_specs, ud.lsb.get());
      }
      const auto* eff_lp_udims = EffectiveUnpackedDims(lp.type, &lp.unpacked_dims, owner_sidx);
      if (lp.is_type_param) {
        if (is_concrete && !lp.type.class_param_args.empty()) {
          const std::string pkg_prefix = lp.type.package_name + "::";
          const std::string bname =
              (lp.type.package_name.empty() || lp.type.type_name.starts_with(pkg_prefix))
                  ? std::string(lp.type.type_name)
                  : (pkg_prefix + lp.type.type_name);
          InstantiateNestedClassSpec(bname, lp.type.class_param_args);
        }
        class_param_envs_[cid.Index()].type_params.insert_or_assign(
            lp.name, ResolveAstTypeQuick(lp.type, owner_sidx));
      } else if (eff_lp_udims != nullptr && !eff_lp_udims->empty()) {
        if (eff_lp_udims->size() == 1u && lp.default_value != nullptr) {
          eval_array_local_param(lp, (*eff_lp_udims)[0]);
        }
      } else if (lp.default_value != nullptr) {
        const lang::ResolvedType full_lrt = ResolveDataTypeFull(lp.type, owner_sidx);
        if (!full_lrt.is_packed && !full_lrt.struct_fields.empty()) {
          if (auto agg = EvalStaticAggregateParam(*lp.default_value, full_lrt, eval_sidx);
              agg != nullptr) {
            class_param_envs_[cid.Index()].aggregate_params.insert_or_assign(lp.name,
                                                                             std::move(agg));
            class_param_envs_[cid.Index()].val_params.erase(lp.name);
            continue;
          }
        }
        const lang::ResolvedType lrt = ResolveAstTypeQuick(lp.type, owner_sidx);
        const bool is_real_t =
            lp.type.kind == lang::BaseTypeKind::kReal || lrt.kind == lang::BaseTypeKind::kReal;
        const bool is_str_t =
            lp.type.kind == lang::BaseTypeKind::kString || lrt.kind == lang::BaseTypeKind::kString;
        if (is_real_t) {
          if (auto rv = EvalStaticReal(*lp.default_value, eval_sidx); rv.has_value()) {
            class_param_envs_[cid.Index()].real_params.insert_or_assign(lp.name, *rv);
          }
        } else if (is_str_t) {
          if (auto sv = EvalStaticString(*lp.default_value, eval_sidx); sv.has_value()) {
            class_param_envs_[cid.Index()].str_params.insert_or_assign(lp.name, std::move(*sv));
          } else if (auto lv = EvalStaticLogic(*lp.default_value, eval_sidx); lv.has_value()) {
            class_param_envs_[cid.Index()].str_params.insert_or_assign(lp.name,
                                                                       UnpackLogicToString(*lv));
          }
        } else if (auto sv = EvalStaticString(*lp.default_value, eval_sidx); sv.has_value()) {
          if (IsExplicitIntegralParamType(lp.type, std::nullopt)) {
            class_param_envs_[cid.Index()].val_params.insert_or_assign(
                lp.name, PackStringLiteralToLogic4(*sv, lrt.width, lrt.is_signed));
          } else {
            class_param_envs_[cid.Index()].str_params.insert_or_assign(lp.name, std::move(*sv));
          }
        } else if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&lp.default_value->node);
                   pat != nullptr) {
          if (auto pr = EvalStaticAssignPattern(*pat, &full_lrt, eval_sidx);
              pr.has_value() && pr->has_value()) {
            class_param_envs_[cid.Index()].val_params.insert_or_assign(
                lp.name, CoerceClassParamLogic(lp.type, **pr));
          }
        } else if (auto cv = EvalStaticLogic(*lp.default_value, eval_sidx); cv.has_value()) {
          class_param_envs_[cid.Index()].val_params.insert_or_assign(
              lp.name, CoerceClassParamLogic(lp.type, *cv));
        } else if (auto rv = EvalStaticReal(*lp.default_value, eval_sidx); rv.has_value()) {
          class_param_envs_[cid.Index()].real_params.insert_or_assign(lp.name, *rv);
        }
      }
    }
  };
  auto eval_typedefs = [&]() {
    for (const lang::TypedefDecl& td : cls.typedefs) {
      if (is_concrete && td.type.kind == lang::BaseTypeKind::kNamed &&
          !td.type.class_param_args.empty()) {
        const std::string bname = td.type.package_name.empty()
                                      ? std::string(td.type.type_name)
                                      : (td.type.package_name + "::" + td.type.type_name);
        InstantiateNestedClassSpec(bname, td.type.class_param_args);
      }
      const lang::ResolvedType rt = ResolveAstTypeQuick(td.type, owner_sidx);
      register_enum_members(td.type);
      class_param_envs_[cid.Index()].typedefs.insert_or_assign(td.name, rt);
    }
  };
  // Evaluate localparams before typedefs so `localparam W = ...; typedef logic [W-1:0] t;`
  // resolves widths accurately, then re-evaluate once so `localparam N = $bits(t);` also resolves.
  eval_local_params();
  eval_typedefs();
  if (!cls.local_params.empty() && !cls.typedefs.empty()) {
    eval_local_params();
    eval_typedefs();
  }
  for (const lang::VarDecl& f : cls.fields) {
    register_enum_members(f.type);
  }
  if (is_concrete) {
    ScanClassMethodAndFieldSpecs(cid, cls, owner_sidx);
  }
  auto instantiate_base_ref = [&](std::string_view raw_base,
                                  const lang::CompactVector<lang::ClassParamArg>& explicit_args) {
    if (!is_concrete || raw_base.empty()) {
      return;
    }
    const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(cid, raw_base, std::nullopt);
    if (!explicit_args.empty()) {
      InstantiateNestedClassSpec(resolved.base_name, explicit_args);
    } else if (resolved.param_args != nullptr && !resolved.param_args->empty()) {
      const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, resolved.def_pkg);
      InstantiateNestedClassSpec(resolved.base_name, *resolved.param_args);
    }
  };
  instantiate_base_ref(cls.base_name, cls.base_param_args);
  for (const lang::ClassBaseRef& extra : cls.extra_bases) {
    instantiate_base_ref(extra.name, extra.param_args);
  }
  for (const lang::ClassBaseRef& iface : cls.implements_list) {
    instantiate_base_ref(iface.name, iface.param_args);
  }
}

void Lowerer::RegisterClassStaticField(ir::SimClassDef& def, const lang::VarDecl& f) {
  if (def.static_fields.contains(f.name)) {
    return;
  }
  const lang::ResolvedType frt = ResolveAstTypeQuick(f.type, std::nullopt);
  ir::HvlKind hk = ClassifyHvlKind(frt, {});
  bool key_is_str = false;
  bool elem_is_str = (frt.kind == lang::BaseTypeKind::kString);
  uint32_t elem_w = frt.width;
  bool elem_sg = frt.is_signed;

  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  uint32_t key_w = 0u;
  bool key_sg = true;
  uint32_t fixed_arr_sz = 0u;
  int64_t fixed_arr_lo = 0;
  bool fixed_arr_desc = false;
  const auto& eff_udims = *EffectiveUnpackedDims(f.type, &f.unpacked_dims, std::nullopt);
  if (!eff_udims.empty()) {
    const lang::RangeDim& ud = eff_udims[0];
    if (ud.kind == lang::RangeDim::Kind::kQueue) {
      hk = ir::HvlKind::kQueue;
    } else if (ud.kind == lang::RangeDim::Kind::kDynamic) {
      hk = ir::HvlKind::kDynArray;
    } else if (const auto aki = TryResolveAssocKeyDim(ud); aki.has_value()) {
      hk = ir::HvlKind::kAssocArray;
      key_is_str = aki->is_string;
      key_w = aki->key_width;
      key_sg = aki->key_signed;
      key_cid = aki->key_class_id;
      key_eid = aki->key_enum_id;
    } else if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
      hk = ir::HvlKind::kDynArray;
      const auto n = EvalStaticI64(*ud.msb, scopes_.size()).value_or(0);
      fixed_arr_sz = static_cast<uint32_t>(std::clamp<int64_t>(n, 0, 1'048'576));
    } else if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb != nullptr && ud.lsb != nullptr) {
      hk = ir::HvlKind::kDynArray;
      const int64_t l = EvalStaticI64(*ud.msb, scopes_.size()).value_or(0);
      const int64_t r = EvalStaticI64(*ud.lsb, scopes_.size()).value_or(0);
      const uint64_t diff = (l >= r) ? (static_cast<uint64_t>(l) - static_cast<uint64_t>(r))
                                     : (static_cast<uint64_t>(r) - static_cast<uint64_t>(l));
      fixed_arr_sz = static_cast<uint32_t>(std::min<uint64_t>(diff, 1'048'575u) + 1u);
      fixed_arr_lo = std::min(l, r);
      fixed_arr_desc = (l > r);
    }
  }

  ClassId fcid = ClassId::Invalid();
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       frt.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto fit = LookupClassByName(frt.type_name, std::nullopt); fit.has_value()) {
      fcid = *fit;
    }
  }

  Logic4 init_val = (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : DefaultInitForType(frt);
  const bool is_real = frt.kind == lang::BaseTypeKind::kReal;
  bool needs_init = f.init != nullptr;
  if (needs_init && hk == ir::HvlKind::kNone && !is_real) {
    if (auto cv = EvalStaticLogic(*f.init, scopes_.size()); cv.has_value()) {
      init_val = cv->Resize(frt.width, frt.is_signed);
      needs_init = false;
    }
  }

  std::vector<uint32_t> emb_offs;
  std::vector<ir::HvlKind> emb_kinds;
  if (!frt.struct_fields.empty())
    CollectEmbeddedStructHandles(frt.struct_fields, 0u, emb_offs, emb_kinds);
  const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
  design_.signals.push_back(ir::SimSignal{
      .id = ssid,
      .scope = ScopeId::Invalid(),
      .name = def.name + "::" + f.name,
      .full_path = def.name + "::" + f.name,
      .width = (hk != ir::HvlKind::kNone) ? 64u : frt.width,
      .msb = frt.msb,
      .lsb = frt.lsb,
      .is_signed = (hk != ir::HvlKind::kNone) ? false : frt.is_signed,
      .four_state = (hk != ir::HvlKind::kNone) ? false : frt.four_state,
      .net_kind = NetKind::kVar,
      .hvl_kind = hk,
      .class_id = fcid,
      .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(frt) : std::nullopt,
      .hvl_key_is_string = key_is_str,
      .hvl_key_width = key_w,
      .hvl_key_signed = key_sg,
      .hvl_key_class_id = key_cid,
      .hvl_key_enum_id = key_eid,
      .hvl_elem_is_string = elem_is_str,
      .hvl_elem_is_real = is_real && hk != ir::HvlKind::kNone,
      .hvl_elem_kind = eff_udims.size() == 1u && ClassifyHvlKind(frt, {}) == ir::HvlKind::kProcess
                           ? ir::HvlKind::kProcess
                           : LookupInnerElemHvlKind(f.type, f.unpacked_dims, std::nullopt),
      .hvl_elem_width = elem_w,
      .hvl_elem_signed = elem_sg,
      .hvl_elem_four_state = frt.four_state,
      .queue_capacity = QueueCapacity(eff_udims, scopes_.size()),
      .elem_queue_capacity = InnerQueueCapacity(f.type, f.unpacked_dims, std::nullopt),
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
  if (eff_udims.size() == 1u)
    BindStaticProcessArray(design_.signals.back(), eff_udims[0], scopes_.size());
  if (!eff_udims.empty() || !frt.struct_fields.empty() || !frt.packed_dims.empty() ||
      frt.width > 1u || frt.kind == lang::BaseTypeKind::kString) {
    if (def.id.Index() >= class_field_types_.size())
      class_field_types_.resize(design_.classes.size());
    lang::ResolvedType crt = frt;
    auto resolve_udim = [&](const lang::RangeDim& ud) {
      lang::ResolvedUnpackedDim rud{.kind = ud.kind};
      if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb) {
        if (const auto n = EvalStaticI64(*ud.msb, scopes_.size()); n && *n > 0)
          rud.right = static_cast<int32_t>(*n - 1), rud.count = static_cast<uint32_t>(*n);
      } else if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb && ud.lsb) {
        if (const auto l = EvalStaticI64(*ud.msb, scopes_.size()),
            r = EvalStaticI64(*ud.lsb, scopes_.size());
            l && r) {
          const uint64_t ul = static_cast<uint64_t>(*l), ur = static_cast<uint64_t>(*r);
          rud.left = static_cast<int32_t>(*l), rud.right = static_cast<int32_t>(*r),
          rud.count = static_cast<uint32_t>((*l >= *r ? ul - ur : ur - ul) + 1u);
        }
      }
      return rud;
    };
    if (!f.unpacked_dims.empty()) {
      std::vector<lang::ResolvedUnpackedDim> comb;
      for (const lang::RangeDim& ud : f.unpacked_dims)
        comb.push_back(resolve_udim(ud));
      comb.insert(comb.end(), crt.unpacked_dims.begin(), crt.unpacked_dims.end());
      crt.unpacked_dims = std::move(comb);
    } else if (crt.unpacked_dims.empty()) {
      for (const lang::RangeDim& ud : eff_udims)
        crt.unpacked_dims.push_back(resolve_udim(ud));
    }
    class_field_types_[def.id.Index()].insert_or_assign(f.name, std::move(crt));
  }
  if (needs_init && !IsUnspecializedTemplate(def.id))
    global_inits_.push_back({.decl = &f,
                             .signal = ssid,
                             .pkg_name = class_pkg_by_id_[def.id.Index()],
                             .owner_class = def.id});
  def.static_fields.emplace(f.name, ssid);
  def.static_field_access.emplace(
      f.name, ir::ClassMemberAccess{.is_local = f.is_local,
                                    .is_protected = f.is_protected,
                                    .is_const = f.is_const,
                                    .has_const_init = f.is_const && (f.init != nullptr),
                                    .owner_class = def.id});
}

}  // namespace svpp::frontend::detail
