/**
 * @file lower_uvm_class.cpp
 * @brief Parameterized class mangling, specialization overrides, base resolution, and static field
 * initialization.
 */
#include <fmt/format.h>

#include <algorithm>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::string Lowerer::ResolveClassSpecMangledName(std::string_view base_name,
                                                 const std::vector<lang::ClassParamArg>& ast_args,
                                                 std::optional<size_t> sidx) const {
  // Look up base ClassDecl if available so we know parameter kinds.
  const lang::ClassDecl* base_cls = nullptr;
  if (const auto bit = design_.class_by_name.find(std::string(base_name));
      bit != design_.class_by_name.end() && bit->second.Index() < class_ast_by_id_.size()) {
    base_cls = class_ast_by_id_[bit->second.Index()];
  }

  std::vector<lang::ClassSpecArg> resolved;
  resolved.reserve(ast_args.size());
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ClassParamArg& arg = ast_args[ai];
    lang::ClassSpecArg sa;
    sa.param_name = arg.param_name;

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

    if (arg.is_type && arg.type_val != nullptr) {
      sa.is_type = true;
      sa.type_val = ResolveAstTypeQuick(*arg.type_val, sidx);
    } else if (arg.expr_val != nullptr) {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&arg.expr_val->node);
          sl != nullptr) {
        sa.is_string = true;
        sa.string_val = sl->value;
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node);
                 id != nullptr) {
        bool handled = false;
        if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
          const ClassParamEnv& cpenv = class_param_envs_[current_class_.Index()];
          if (const auto sit = cpenv.str_params.find(id->name); sit != cpenv.str_params.end()) {
            sa.is_string = true;
            sa.string_val = sit->second;
            handled = true;
          } else if (const auto vit = cpenv.val_params.find(id->name);
                     vit != cpenv.val_params.end()) {
            sa.value_val = vit->second;
            handled = true;
          } else if (const auto tit = cpenv.type_params.find(id->name);
                     tit != cpenv.type_params.end()) {
            sa.is_type = true;
            sa.type_val = tit->second;
            handled = true;
          }
        }
        if (!handled) {
          const bool looks_type = (pdecl != nullptr && pdecl->is_type_param) ||
                                  design_.class_by_name.contains(id->name);
          if (!looks_type) {
            if (auto iv = EvalStaticI64(*arg.expr_val, sidx.value_or(0)); iv.has_value()) {
              sa.value_val = Logic4::FromI64(32, *iv, true);
              handled = true;
            }
          }
          if (!handled) {
            lang::DataType ndt;
            ndt.kind = lang::BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            ndt.package_name = id->package_scope;
            sa.is_type = true;
            sa.type_val = ResolveAstTypeQuick(ndt, sidx);
          }
        }
      } else if (auto iv = EvalStaticI64(*arg.expr_val, sidx.value_or(0)); iv.has_value()) {
        sa.value_val = Logic4::FromI64(32, *iv, true);
      }
    }
    resolved.push_back(std::move(sa));
  }
  std::string raw = lang::FormatClassSpecMangledName(base_name, resolved);
  if (base_cls == nullptr || base_cls->params.empty()) {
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
  std::vector<lang::ClassSpecArg> canonical_args;
  canonical_args.reserve(base_cls->params.size());
  for (size_t pi = 0; pi < base_cls->params.size(); ++pi) {
    const lang::ParamDecl& p = base_cls->params[pi];
    lang::ClassSpecArg sa;
    if (slots[pi].has_value()) {
      sa = *slots[pi];
    } else if (p.is_type_param) {
      sa.is_type = true;
      if (p.type.kind == lang::BaseTypeKind::kNamed &&
          local_penv.type_params.contains(p.type.type_name)) {
        sa.type_val = local_penv.type_params.at(p.type.type_name);
      } else {
        sa.type_val = ResolveAstTypeQuick(p.type, sidx);
      }
    } else if (p.default_value != nullptr) {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&p.default_value->node);
          sl != nullptr) {
        sa.is_string = true;
        sa.string_val = sl->value;
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&p.default_value->node);
                 id != nullptr && local_penv.val_params.contains(id->name)) {
        sa.value_val = local_penv.val_params.at(id->name);
      } else if (const auto* id2 = std::get_if<lang::IdentExpr>(&p.default_value->node);
                 id2 != nullptr && local_penv.str_params.contains(id2->name)) {
        sa.is_string = true;
        sa.string_val = local_penv.str_params.at(id2->name);
      } else if (auto cv = EvalStaticLogic(*p.default_value, sidx.value_or(0)); cv.has_value()) {
        sa.value_val = *cv;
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
    } else if (sa.is_string) {
      local_penv.str_params.insert_or_assign(p.name, sa.string_val);
    } else {
      local_penv.val_params.insert_or_assign(p.name, sa.value_val);
    }
    canonical_args.push_back(std::move(sa));
  }
  std::string canonical = lang::FormatClassSpecMangledName(base_name, canonical_args);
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
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  std::vector<bool> overridden(cls.params.size(), false);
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
    if (target_idx >= cls.params.size()) {
      continue;
    }
    overridden[target_idx] = true;
    const lang::ParamDecl& target_param = cls.params[target_idx];
    if (target_param.is_type_param || a.is_type) {
      lang::ResolvedType tv = a.type_val;
      if (!tv.type_name.empty()) {
        if (const auto cit = design_.class_by_name.find(tv.type_name);
            cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
          tv.type_name = design_.classes[cit->second.Index()].name;
        }
      }
      penv.type_params.insert_or_assign(target_param.name, std::move(tv));
    } else if (a.is_string) {
      penv.str_params.insert_or_assign(target_param.name, a.string_val);
    } else {
      penv.val_params.insert_or_assign(target_param.name, a.value_val);
    }
  }
  // Re-resolve any omitted defaulted parameters (e.g. `type RSP = REQ`, `int B = A`).
  const ClassId saved = current_class_;
  current_class_ = cid;
  for (size_t i = 0; i < cls.params.size(); ++i) {
    if (overridden[i]) {
      continue;
    }
    const lang::ParamDecl& p = cls.params[i];
    if (p.is_type_param) {
      penv.type_params.insert_or_assign(p.name, ResolveAstTypeQuick(p.type, std::nullopt));
    } else if (p.default_value != nullptr) {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&p.default_value->node);
          sl != nullptr) {
        const bool is_explicit_integral =
            p.type.kind == lang::BaseTypeKind::kByte || p.type.kind == lang::BaseTypeKind::kBit ||
            p.type.kind == lang::BaseTypeKind::kInt ||
            p.type.kind == lang::BaseTypeKind::kInteger ||
            p.type.kind == lang::BaseTypeKind::kShortint ||
            p.type.kind == lang::BaseTypeKind::kLongint ||
            (p.type.kind == lang::BaseTypeKind::kLogic && !p.type.packed_dims.empty());
        if (is_explicit_integral) {
          const lang::ResolvedType prt = ResolveAstTypeQuick(p.type, std::nullopt);
          penv.val_params.insert_or_assign(
              p.name, PackStringLiteralToLogic4(sl->value, prt.width, prt.is_signed));
        } else {
          penv.str_params.insert_or_assign(p.name, sl->value);
        }
      } else if (auto cv = EvalStaticLogic(*p.default_value, 0); cv.has_value()) {
        penv.val_params.insert_or_assign(p.name, *cv);
      }
    }
  }
  current_class_ = saved;
}

void Lowerer::PopulateClassLocalParamsAndTypedefs(ClassId cid, const lang::ClassDecl& cls) {
  const ClassId saved = current_class_;
  current_class_ = cid;
  auto register_enum_members = [&](const lang::DataType& dt) {
    if (dt.kind != lang::BaseTypeKind::kEnum) {
      return;
    }
    int64_t next_v = 0;
    uint32_t ew = 32u;
    bool esigned = true;
    if (dt.enum_base != nullptr) {
      const lang::ResolvedType brt = ResolveAstTypeQuick(*dt.enum_base, std::nullopt);
      if (brt.width > 0u) {
        ew = brt.width;
        esigned = brt.is_signed;
      }
    }
    for (const lang::EnumMemberDecl& em : dt.enum_members) {
      if (em.value != nullptr) {
        if (auto cv = EvalStaticLogic(*em.value, 0); cv.has_value()) {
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
  const bool is_concrete = cls.params.empty() || design_.classes[cid.Index()].name != cls.name;
  auto eval_local_params = [&]() {
    for (const lang::ParamDecl& lp : cls.local_params) {
      if (lp.is_type_param) {
        class_param_envs_[cid.Index()].type_params.insert_or_assign(
            lp.name, ResolveAstTypeQuick(lp.type, std::nullopt));
      } else if (lp.default_value != nullptr) {
        if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&lp.default_value->node);
            sl != nullptr) {
          const bool is_explicit_integral =
              lp.type.kind == lang::BaseTypeKind::kByte ||
              lp.type.kind == lang::BaseTypeKind::kBit ||
              lp.type.kind == lang::BaseTypeKind::kInt ||
              lp.type.kind == lang::BaseTypeKind::kInteger ||
              lp.type.kind == lang::BaseTypeKind::kShortint ||
              lp.type.kind == lang::BaseTypeKind::kLongint ||
              (lp.type.kind == lang::BaseTypeKind::kLogic && !lp.type.packed_dims.empty());
          if (is_explicit_integral) {
            const lang::ResolvedType prt = ResolveAstTypeQuick(lp.type, std::nullopt);
            class_param_envs_[cid.Index()].val_params.insert_or_assign(
                lp.name, PackStringLiteralToLogic4(sl->value, prt.width, prt.is_signed));
          } else {
            class_param_envs_[cid.Index()].str_params.insert_or_assign(lp.name, sl->value);
          }
        } else if (auto cv = EvalStaticLogic(*lp.default_value, 0); cv.has_value()) {
          class_param_envs_[cid.Index()].val_params.insert_or_assign(lp.name, *cv);
        }
      }
    }
  };
  auto eval_typedefs = [&]() {
    for (const lang::TypedefDecl& td : cls.typedefs) {
      if (is_concrete && td.type.kind == lang::BaseTypeKind::kNamed &&
          !td.type.class_param_args.empty()) {
        InstantiateNestedClassSpec(td.type.type_name, td.type.class_param_args);
      }
      const lang::ResolvedType rt = ResolveAstTypeQuick(td.type, std::nullopt);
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
    if (is_concrete && f.type.kind == lang::BaseTypeKind::kNamed &&
        !f.type.class_param_args.empty()) {
      InstantiateNestedClassSpec(f.type.type_name, f.type.class_param_args);
    }
    register_enum_members(f.type);
  }
  if (is_concrete && !cls.base_param_args.empty()) {
    InstantiateNestedClassSpec(cls.base_name, cls.base_param_args);
  }
  current_class_ = saved;
}

ClassId Lowerer::ResolveBaseClassId(ClassId cid, const lang::ClassDecl& cls) const {
  if (cls.base_name.empty()) {
    return ClassId::Invalid();
  }
  // IEEE 1800-2023 §8.25: Base class may be a class type parameter (`extends BASE`)
  // or a class-local typedef (e.g. `uvm_reg_sequence #(type BASE = uvm_sequence #(uvm_reg_item))`).
  std::string resolved_base = cls.base_name;
  if (cid.IsValid() && cid.Index() < class_param_envs_.size()) {
    const ClassParamEnv& penv = class_param_envs_[cid.Index()];
    if (const auto tit = penv.type_params.find(cls.base_name); tit != penv.type_params.end()) {
      if (!tit->second.type_name.empty()) {
        resolved_base = tit->second.type_name;
      }
    } else if (const auto tdit = penv.typedefs.find(cls.base_name); tdit != penv.typedefs.end()) {
      if (!tdit->second.type_name.empty()) {
        resolved_base = tdit->second.type_name;
      }
    }
  }
  if (!cls.base_param_args.empty()) {
    const std::string mangled =
        ResolveClassSpecMangledName(resolved_base, cls.base_param_args, std::nullopt);
    if (const auto bit = design_.class_by_name.find(mangled); bit != design_.class_by_name.end()) {
      return bit->second;
    }
  }
  if (const auto bit = LookupClassByName(resolved_base, std::nullopt); bit.has_value()) {
    return *bit;
  }
  // If `resolved_base` is a parameterized mangled name (`uvm_sequence#(...)`) not instantiated
  // verbatim, fall back to its template class (`uvm_sequence`) so inheritance stays intact.
  if (const size_t hash_pos = resolved_base.find("#("); hash_pos != std::string::npos) {
    const std::string tmpl = resolved_base.substr(0, hash_pos);
    if (const auto bit = design_.class_by_name.find(tmpl); bit != design_.class_by_name.end()) {
      return bit->second;
    }
  }
  return ClassId::Invalid();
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
      key_cid = aki->key_class_id;
      key_eid = aki->key_enum_id;
    }
  }

  ClassId fcid = ClassId::Invalid();
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       frt.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto fit = design_.class_by_name.find(frt.type_name);
        fit != design_.class_by_name.end()) {
      fcid = fit->second;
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

  std::vector<ir::StructFieldInfo> sfields;
  sfields.reserve(frt.struct_fields.size());
  for (const lang::ResolvedStructField& sf : frt.struct_fields) {
    sfields.push_back(ir::StructFieldInfo{
        .name = sf.name,
        .lsb_offset = sf.lsb_offset,
        .width = sf.width,
        .is_signed = sf.is_signed,
        .four_state = sf.four_state,
        .is_real = sf.is_real,
    });
  }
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
      .hvl_key_class_id = key_cid,
      .hvl_key_enum_id = key_eid,
      .hvl_elem_is_string = elem_is_str,
      .hvl_elem_kind = eff_udims.size() == 1u && ClassifyHvlKind(frt, {}) == ir::HvlKind::kProcess
                           ? ir::HvlKind::kProcess
                           : LookupInnerElemHvlKind(f.type, f.unpacked_dims, std::nullopt),
      .hvl_elem_width = elem_w,
      .hvl_elem_signed = elem_sg,
      .queue_capacity = QueueCapacity(eff_udims, scopes_.size()),
      .elem_queue_capacity = InnerQueueCapacity(f.type, f.unpacked_dims, std::nullopt),
      .init_val = std::move(init_val),
      .struct_fields = std::move(sfields),
      .loc = f.loc,
      .is_real = is_real && hk == ir::HvlKind::kNone,
      .is_shortreal = frt.is_shortreal,
      .is_const = f.is_const,
  });
  if (eff_udims.size() == 1u) {
    BindStaticProcessArray(design_.signals.back(), eff_udims[0], scopes_.size());
  }
  const auto* cls = class_ast_by_id_[def.id.Index()];
  if (needs_init && (cls->params.empty() || def.name != cls->name)) {
    global_inits_.push_back({.decl = &f,
                             .signal = ssid,
                             .pkg_name = class_pkg_by_id_[def.id.Index()],
                             .owner_class = def.id});
  }
  def.static_fields.emplace(f.name, ssid);
  def.static_field_access.emplace(f.name, ir::ClassMemberAccess{
                                              .is_local = f.is_local,
                                              .is_protected = f.is_protected,
                                              .is_const = f.is_const,
                                              .has_const_init = f.is_const && (f.init != nullptr),
                                              .owner_class = def.id,
                                          });
}

Status Lowerer::EmitClassStaticInitProcess() {
  ir::BlockIrStmt init_blk;
  LocalFrameBuilder fb;
  std::vector<ir::LocalSlotMeta> init_locals;
  fb.slots = &init_locals;

  // IEEE 1800-2023 §6.21. Only pending initializers need execution. Re-evaluating
  // constants here would incorrectly consult parameters from the first module.
  // Package classes precede package globals. Initialize compilation-unit variables
  // before class properties that may read them.
  if (!pkg_signals_.at("$unit").empty()) {
    std::ranges::stable_partition(global_inits_, [&](const auto& init) {
      return !init.owner_class.IsValid() || !class_pkg_by_id_[init.owner_class.Index()].empty();
    });
  }
  const std::string prev_pkg = current_pkg_ctx_;
  for (const auto& [vd, sid, pname, owner, sidx] : global_inits_) {
    current_class_ = owner;
    current_pkg_ctx_ = pname;
    const ir::SimSignal& s = design_.signals[sid.Index()];
    ir::IrLvalue lhs{
        .target = ir::SignalLval{.signal = sid, .slice = std::nullopt},
        .width = s.width,
        .is_signed = s.is_signed,
        .four_state = s.four_state,
        .is_real = s.is_real,
        .hvl_kind = s.hvl_kind,
        .class_id = s.class_id,
        .enum_id = s.enum_id,
    };
    ir::IrExprPtr rhs;
    if (const auto* ne = std::get_if<lang::NewExpr>(&vd->init->node); ne != nullptr) {
      SVPP_ASSIGN_OR_RETURN(rhs, LowerNewExpr(*ne, lhs, *vd->init, sidx, &fb, pname, vd->loc));
    } else if (IsCollectionLiteral(*vd->init, lhs.hvl_kind)) {
      SVPP_ASSIGN_OR_RETURN(rhs, LowerCollectionLiteral(*vd->init, lhs, sidx, &fb, pname, vd->loc));
    } else {
      SVPP_ASSIGN_OR_RETURN(rhs, LowerExpr(*vd->init, sidx, &fb, nullptr, pname));
    }
    init_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.non_blocking = false,
                                 .lhs = std::move(lhs),
                                 .rhs = std::move(rhs),
                                 .intra_delay = nullptr},
        .loc = vd->loc,
    }));
  }
  current_class_ = ClassId::Invalid();
  current_pkg_ctx_ = prev_pkg;

  if (!init_blk.stmts.empty()) {
    const ProcessId pid(static_cast<uint32_t>(design_.processes.size()));
    design_.processes.push_back(ir::SimProcess{
        .id = pid,
        .scope = design_.scopes.empty() ? ScopeId::Invalid() : design_.scopes[0].id,
        .kind = ir::SimProcessKind::kInitial,
        .locals = std::move(init_locals),
        .body = std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = std::move(init_blk), .loc = SourceLoc::Unknown()}),
        .loc = SourceLoc::Unknown(),
    });
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
