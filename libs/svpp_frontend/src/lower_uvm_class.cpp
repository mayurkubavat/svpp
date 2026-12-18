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
        penv.str_params.insert_or_assign(p.name, sl->value);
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
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  for (const lang::ParamDecl& lp : cls.local_params) {
    if (lp.is_type_param) {
      penv.type_params.insert_or_assign(lp.name, ResolveAstTypeQuick(lp.type, std::nullopt));
    } else if (lp.default_value != nullptr) {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&lp.default_value->node);
          sl != nullptr) {
        penv.str_params.insert_or_assign(lp.name, sl->value);
      } else if (auto cv = EvalStaticLogic(*lp.default_value, 0); cv.has_value()) {
        penv.val_params.insert_or_assign(lp.name, *cv);
      }
    }
  }
  for (const lang::TypedefDecl& td : cls.typedefs) {
    const lang::ResolvedType rt = ResolveAstTypeQuick(td.type, std::nullopt);
    if (td.type.kind == lang::BaseTypeKind::kEnum) {
      int64_t next_v = 0;
      uint32_t ew = 32u;
      bool esigned = true;
      if (td.type.enum_base != nullptr) {
        const lang::ResolvedType brt = ResolveAstTypeQuick(*td.type.enum_base, std::nullopt);
        if (brt.width > 0u) {
          ew = brt.width;
          esigned = brt.is_signed;
        }
      }
      for (const lang::EnumMemberDecl& em : td.type.enum_members) {
        if (em.value != nullptr) {
          if (auto cv = EvalStaticLogic(*em.value, 0); cv.has_value()) {
            if (auto u = cv->Resize(64, cv->IsSigned()).ToU64(); u.has_value()) {
              next_v = static_cast<int64_t>(*u);
            }
          }
        }
        penv.val_params.insert_or_assign(em.name, Logic4::FromI64(ew, next_v, esigned));
        ++next_v;
      }
    }
    penv.typedefs.insert_or_assign(td.name, rt);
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
  if (!f.unpacked_dims.empty()) {
    const lang::RangeDim& ud = f.unpacked_dims[0];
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
      .hvl_key_is_string = key_is_str,
      .hvl_key_class_id = key_cid,
      .hvl_key_enum_id = key_eid,
      .hvl_elem_is_string = elem_is_str,
      .hvl_elem_width = elem_w,
      .hvl_elem_signed = elem_sg,
      .init_val = std::move(init_val),
      .loc = f.loc,
      .is_real = is_real && hk == ir::HvlKind::kNone,
      .is_shortreal = frt.is_shortreal,
      .is_const = f.is_const,
  });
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
  for (const auto& [vd, sid, pname, owner] : global_inits_) {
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
      SVPP_ASSIGN_OR_RETURN(rhs,
                            LowerNewExpr(*ne, lhs, *vd->init, std::nullopt, &fb, pname, vd->loc));
    } else {
      SVPP_ASSIGN_OR_RETURN(rhs, LowerExpr(*vd->init, std::nullopt, &fb, nullptr, pname));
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

std::optional<ClassId> Lowerer::ResolveScopedClassTarget(const lang::IdentExpr& id,
                                                         std::optional<size_t> sidx) const {
  return ResolveScopedClassChain(id.scope_chain, id.package_scope, sidx);
}

std::optional<ClassId> Lowerer::ResolveScopedClassChain(
    const std::vector<lang::ScopeSegment>& scope_chain, std::string_view package_scope,
    std::optional<size_t> sidx) const {
  std::vector<const lang::ScopeSegment*> segs;
  segs.reserve(scope_chain.size() + 1u);
  for (const lang::ScopeSegment& seg : scope_chain) {
    segs.push_back(&seg);
  }
  lang::ScopeSegment synth;
  if (segs.empty() && !package_scope.empty()) {
    synth.name = std::string(package_scope);
    segs.push_back(&synth);
  }
  if (segs.empty()) {
    return std::nullopt;
  }

  size_t idx = 0;
  // Skip optional leading package qualifier (`uvm_pkg::uvm_factory::get`).
  if (segs.size() >= 2u && elab_.packages.contains(segs[0]->name) && segs[0]->param_args.empty()) {
    idx = 1;
  }

  // Resolve first class segment.
  std::string first_name = segs[idx]->name;
  std::string fallback_base;
  if (!segs[idx]->param_args.empty()) {
    fallback_base = segs[idx]->name;
    first_name = ResolveClassSpecMangledName(segs[idx]->name, segs[idx]->param_args, sidx);
  } else if (current_class_.IsValid()) {
    ClassId probe = current_class_;
    for (uint32_t guard = 0; guard < 32u && probe.IsValid(); ++guard) {
      if (probe.Index() < class_param_envs_.size()) {
        const ClassParamEnv& penv = class_param_envs_[probe.Index()];
        if (const auto tdit = penv.typedefs.find(first_name); tdit != penv.typedefs.end()) {
          first_name = tdit->second.type_name;
          if (const size_t hash_pos = first_name.find('#'); hash_pos != std::string::npos) {
            fallback_base = first_name.substr(0, hash_pos);
          }
          break;
        }
        if (const auto tpit = penv.type_params.find(first_name); tpit != penv.type_params.end()) {
          first_name = tpit->second.type_name;
          if (const size_t hash_pos = first_name.find('#'); hash_pos != std::string::npos) {
            fallback_base = first_name.substr(0, hash_pos);
          }
          break;
        }
      }
      probe = design_.classes[probe.Index()].base_class;
    }
  }
  std::optional<ClassId> found_cid = LookupClassByName(first_name, sidx);
  if (!found_cid.has_value() && !fallback_base.empty()) {
    found_cid = LookupClassByName(fallback_base, sidx);
  }
  if (!found_cid.has_value()) {
    // Resolve block-local and scope-local typedef aliases (e.g. `typedef D#(8) alias_t;
    // alias_t::new()`).
    auto try_resolved_type = [&](const lang::ResolvedType& rt) -> bool {
      if (rt.kind != lang::BaseTypeKind::kNamed || rt.type_name.empty()) {
        return false;
      }
      if (const auto cid_opt = LookupClassByName(rt.type_name, sidx); cid_opt.has_value()) {
        found_cid = cid_opt;
        return true;
      }
      return false;
    };
    if (const auto btit = block_typedefs_.find(first_name); btit != block_typedefs_.end()) {
      (void)try_resolved_type(btit->second);
    }
    if (!found_cid.has_value() && sidx.has_value() && *sidx < scopes_.size() &&
        scopes_[*sidx].elab != nullptr) {
      if (const auto stit = scopes_[*sidx].elab->typedefs.find(first_name);
          stit != scopes_[*sidx].elab->typedefs.end()) {
        (void)try_resolved_type(stit->second);
      }
    }
  }
  if (!found_cid.has_value()) {
    // Resolve package-scope or unit-scope typedef aliases (e.g.
    // `typedef uvm_config_db#(uvm_object) m_uvm_config_obj_misc;`).
    auto try_typedef = [&](const lang::TypedefDecl& td) -> bool {
      if (td.name != first_name || td.type.kind != lang::BaseTypeKind::kNamed ||
          td.type.type_name.empty()) {
        return false;
      }
      if (!td.type.class_param_args.empty()) {
        const std::string mangled =
            ResolveClassSpecMangledName(td.type.type_name, td.type.class_param_args, sidx);
        if (const auto mit = LookupClassByName(mangled, sidx); mit.has_value()) {
          found_cid = mit;
          return true;
        }
      }
      if (const auto bit = LookupClassByName(td.type.type_name, sidx); bit.has_value()) {
        found_cid = bit;
        return true;
      }
      return false;
    };
    bool found_td = false;
    if (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size() &&
        !class_pkg_by_id_[current_class_.Index()].empty()) {
      if (const auto pit = elab_.packages.find(class_pkg_by_id_[current_class_.Index()]);
          pit != elab_.packages.end()) {
        for (const lang::ModuleItem& pitem : pit->second->items) {
          if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
              td != nullptr && try_typedef(*td)) {
            found_td = true;
            break;
          }
        }
      }
    }
    if (!found_td) {
      for (const auto& [_, pkg_ptr] : elab_.packages) {
        for (const lang::ModuleItem& pitem : pkg_ptr->items) {
          if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
              td != nullptr && try_typedef(*td)) {
            found_td = true;
            break;
          }
        }
        if (found_td) {
          break;
        }
      }
    }
  }
  if (!found_cid.has_value()) {
    return std::nullopt;
  }
  ClassId cur = *found_cid;
  ++idx;

  // Walk nested typedef segments (`alu_tx::type_id::create`).
  while (idx < segs.size()) {
    const std::string& mem = segs[idx]->name;
    std::optional<ClassId> next;
    ClassId probe = cur;
    for (uint32_t guard = 0; guard < 32u && probe.IsValid(); ++guard) {
      if (probe.Index() < class_param_envs_.size()) {
        const ClassParamEnv& penv = class_param_envs_[probe.Index()];
        if (const auto tdit = penv.typedefs.find(mem); tdit != penv.typedefs.end()) {
          if (const auto nit = design_.class_by_name.find(tdit->second.type_name);
              nit != design_.class_by_name.end()) {
            next = nit->second;
            break;
          }
          if (const size_t hash_pos = tdit->second.type_name.find('#');
              hash_pos != std::string::npos) {
            if (const auto bit =
                    design_.class_by_name.find(tdit->second.type_name.substr(0, hash_pos));
                bit != design_.class_by_name.end()) {
              next = bit->second;
              break;
            }
          }
        }
        if (const auto tpit = penv.type_params.find(mem); tpit != penv.type_params.end()) {
          if (const auto nit = design_.class_by_name.find(tpit->second.type_name);
              nit != design_.class_by_name.end()) {
            next = nit->second;
            break;
          }
        }
      }
      probe = design_.classes[probe.Index()].base_class;
    }
    if (!next.has_value()) {
      return std::nullopt;
    }
    cur = *next;
    ++idx;
  }
  return cur;
}

std::optional<ir::IrExprPtr> Lowerer::TryLowerScopedStaticExpr(const lang::IdentExpr& id,
                                                               std::optional<size_t> sidx,
                                                               SourceLoc loc) const {
  auto try_dependent_template_member = [&]() -> std::optional<ir::IrExprPtr> {
    if (!current_class_.IsValid() || current_class_.Index() >= class_ast_by_id_.size() ||
        current_class_.Index() >= class_param_envs_.size()) {
      return std::nullopt;
    }
    const lang::ClassDecl* cls = class_ast_by_id_[current_class_.Index()];
    if (cls == nullptr || design_.classes[current_class_.Index()].name != cls->name) {
      return std::nullopt;
    }
    const std::string& head = !id.scope_chain.empty() ? id.scope_chain[0].name : id.package_scope;
    if (head.empty() || !class_param_envs_[current_class_.Index()].type_params.contains(head)) {
      return std::nullopt;
    }
    if (id.name == "type_name") {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = ""}, .loc = loc});
    }
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32u, true)}, .loc = loc});
  };
  const auto cid = ResolveScopedClassTarget(id, sidx);
  if (!cid.has_value()) {
    return try_dependent_template_member();
  }
  ClassId cur = *cid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    const ir::SimClassDef& cdef = design_.classes[cur.Index()];
    if (const auto fit = cdef.static_fields.find(id.name); fit != cdef.static_fields.end()) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SignalReadExpr{.signal = fit->second},
          .loc = loc,
      });
    }
    if (cur.Index() < class_param_envs_.size()) {
      const ClassParamEnv& penv = class_param_envs_[cur.Index()];
      if (const auto sit = penv.str_params.find(id.name); sit != penv.str_params.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::StringConstExpr{.value = sit->second},
            .loc = loc,
        });
      }
      if (const auto vit = penv.val_params.find(id.name); vit != penv.val_params.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = vit->second},
            .loc = loc,
        });
      }
    }
    cur = cdef.base_class;
  }
  return try_dependent_template_member();
}

std::optional<ir::IrLvalue> Lowerer::TryLowerScopedStaticLval(const lang::IdentExpr& id,
                                                              std::optional<size_t> sidx) const {
  const auto cid = ResolveScopedClassTarget(id, sidx);
  if (!cid.has_value()) {
    return std::nullopt;
  }
  ClassId cur = *cid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    const ir::SimClassDef& cdef = design_.classes[cur.Index()];
    if (const auto fit = cdef.static_fields.find(id.name); fit != cdef.static_fields.end()) {
      const ir::SimSignal& s = design_.signals[fit->second.Index()];
      return ir::IrLvalue{
          .target = ir::SignalLval{.signal = fit->second, .slice = std::nullopt},
          .width = s.width,
          .is_signed = s.is_signed,
          .four_state = s.four_state,
          .hvl_kind = s.hvl_kind,
          .class_id = s.class_id,
          .enum_id = s.enum_id,
      };
    }
    cur = cdef.base_class;
  }
  return std::nullopt;
}

std::optional<uint32_t> Lowerer::TryResolveScopedClassMethod(const lang::IdentExpr& id,
                                                             std::optional<size_t> sidx) const {
  const auto cid = ResolveScopedClassTarget(id, sidx);
  if (!cid.has_value()) {
    return std::nullopt;
  }
  ClassId cur = *cid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    const ir::SimClassDef& cdef = design_.classes[cur.Index()];
    if (const auto sit = cdef.static_methods.find(id.name); sit != cdef.static_methods.end()) {
      return sit->second;
    }
    if (const auto vit = cdef.vtable.find(id.name); vit != cdef.vtable.end()) {
      return vit->second;
    }
    cur = cdef.base_class;
  }
  return std::nullopt;
}

std::optional<Lowerer::AssocKeyInfo> Lowerer::TryResolveAssocKeyDim(const lang::RangeDim& ud) {
  if (ud.kind == lang::RangeDim::Kind::kAssociative) {
    ClassId kcid = ClassId::Invalid();
    if (const auto cit = design_.class_by_name.find(ud.assoc_key_type);
        cit != design_.class_by_name.end()) {
      kcid = cit->second;
    }
    return AssocKeyInfo{.is_string = (ud.assoc_key_type == "string"), .key_class_id = kcid};
  }
  if (ud.kind != lang::RangeDim::Kind::kSize || ud.msb == nullptr) {
    return std::nullopt;
  }
  const auto* id = std::get_if<lang::IdentExpr>(&ud.msb->node);
  if (id == nullptr) {
    return std::nullopt;
  }
  const std::string& kname = id->name;
  if (kname == "string") {
    return AssocKeyInfo{.is_string = true, .key_class_id = ClassId::Invalid()};
  }
  if (kname == "process") {
    return AssocKeyInfo{.is_string = false, .key_class_id = ClassId::Invalid()};
  }
  if (const auto cit = design_.class_by_name.find(kname); cit != design_.class_by_name.end()) {
    return AssocKeyInfo{.is_string = false, .key_class_id = cit->second};
  }
  if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
    const ClassParamEnv& penv = class_param_envs_[current_class_.Index()];
    const auto resolve_rt = [&](const lang::ResolvedType& rt) -> AssocKeyInfo {
      ClassId kcid = ClassId::Invalid();
      if (const auto cit = design_.class_by_name.find(rt.type_name);
          cit != design_.class_by_name.end()) {
        kcid = cit->second;
      }
      return AssocKeyInfo{.is_string = (rt.kind == lang::BaseTypeKind::kString),
                          .key_class_id = kcid,
                          .key_enum_id = RegisterEnumType(rt)};
    };
    if (const auto tpit = penv.type_params.find(kname); tpit != penv.type_params.end()) {
      return resolve_rt(tpit->second);
    }
    if (const auto tdit = penv.typedefs.find(kname); tdit != penv.typedefs.end()) {
      return resolve_rt(tdit->second);
    }
  }
  for (const auto& [_, pkg_ptr] : elab_.packages) {
    for (const lang::ModuleItem& pitem : pkg_ptr->items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
          td != nullptr && td->name == kname) {
        const lang::ResolvedType rt = ResolveAstTypeQuick(td->type, std::nullopt);
        ClassId kcid = ClassId::Invalid();
        if (const auto cit = design_.class_by_name.find(rt.type_name);
            cit != design_.class_by_name.end()) {
          kcid = cit->second;
        }
        return AssocKeyInfo{.is_string = (rt.kind == lang::BaseTypeKind::kString),
                            .key_class_id = kcid,
                            .key_enum_id = RegisterEnumType(rt)};
      }
    }
  }
  // Check `$unit` / elaborated scope typedefs (e.g. `typedef enum { ... } sev_e;`).
  for (const ScopeContext& sc : scopes_) {
    if (sc.elab != nullptr) {
      if (const auto tit = sc.elab->typedefs.find(kname); tit != sc.elab->typedefs.end()) {
        const lang::ResolvedType& rt = tit->second;
        ClassId kcid = ClassId::Invalid();
        if (const auto cit = design_.class_by_name.find(rt.type_name);
            cit != design_.class_by_name.end()) {
          kcid = cit->second;
        }
        return AssocKeyInfo{.is_string = (rt.kind == lang::BaseTypeKind::kString),
                            .key_class_id = kcid,
                            .key_enum_id = RegisterEnumType(rt)};
      }
    }
  }
  return std::nullopt;
}

std::optional<Lowerer::AssocKeyInfo> Lowerer::TryResolveAssocArrayExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    const std::string& pkg_ctx) const {
  auto from_sig = [](const ir::SimSignal& s) -> std::optional<AssocKeyInfo> {
    if (s.hvl_kind != ir::HvlKind::kAssocArray) {
      return std::nullopt;
    }
    return AssocKeyInfo{.is_string = s.hvl_key_is_string,
                        .key_class_id = s.hvl_key_class_id,
                        .key_enum_id = s.hvl_key_enum_id};
  };
  auto from_field = [](const ir::ClassFieldMeta& fm) -> std::optional<AssocKeyInfo> {
    if (fm.hvl_kind != ir::HvlKind::kAssocArray) {
      return std::nullopt;
    }
    return AssocKeyInfo{.is_string = fm.hvl_key_is_string,
                        .key_class_id = fm.hvl_key_class_id,
                        .key_enum_id = fm.hvl_key_enum_id};
  };
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      if (const auto lv = TryLowerScopedStaticLval(*id, sidx); lv.has_value()) {
        if (const auto* sl = std::get_if<ir::SignalLval>(&lv->target); sl != nullptr) {
          return from_sig(design_.signals[sl->signal.Index()]);
        }
      }
      return std::nullopt;
    }
    if (fb != nullptr) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& m = (*fb->slots)[it->second];
        if (m.hvl_kind == ir::HvlKind::kAssocArray) {
          return AssocKeyInfo{.is_string = m.hvl_key_is_string,
                              .key_class_id = m.hvl_key_class_id,
                              .key_enum_id = m.hvl_key_enum_id};
        }
        return std::nullopt;
      }
    }
    if (current_class_.IsValid()) {
      ClassId cur = current_class_;
      for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
        const ir::SimClassDef& cdef = design_.classes[cur.Index()];
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
          return from_field(cdef.fields[fit->second]);
        }
        if (const auto sfit = cdef.static_fields.find(id->name); sfit != cdef.static_fields.end()) {
          return from_sig(design_.signals[sfit->second.Index()]);
        }
        cur = cdef.base_class;
      }
    }
    if (sidx.has_value()) {
      if (const auto it = scopes_[*sidx].signals.find(id->name);
          it != scopes_[*sidx].signals.end()) {
        return from_sig(design_.signals[it->second.Index()]);
      }
    }
    if (!pkg_ctx.empty()) {
      if (const auto pit = pkg_signals_.find(pkg_ctx); pit != pkg_signals_.end()) {
        if (const auto sit = pit->second.find(id->name); sit != pit->second.end()) {
          return from_sig(design_.signals[sit->second.Index()]);
        }
      }
    }
    return std::nullopt;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb);
        base_cls != nullptr) {
      ClassId cur = base_cls->id;
      for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
        const ir::SimClassDef& cdef = design_.classes[cur.Index()];
        if (const auto fit = cdef.field_index.find(mem->member); fit != cdef.field_index.end()) {
          return from_field(cdef.fields[fit->second]);
        }
        if (const auto sfit = cdef.static_fields.find(mem->member);
            sfit != cdef.static_fields.end()) {
          return from_sig(design_.signals[sfit->second.Index()]);
        }
        cur = cdef.base_class;
      }
    }
  }
  return std::nullopt;
}

Result<ir::IrStmtPtr> Lowerer::LowerForeachStmt(const lang::ForeachStmt& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (node.array_expr == nullptr || node.loop_vars.empty() || fb == nullptr) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
  }
  SVPP_RETURN_IF_ERROR(ValidateForeachTargetDims(node, sidx, fb, pkg_ctx, loc));
  const std::string& iter_name = node.loop_vars[0];
  auto saved_slots = fb->slot_by_name;
  auto saved_types = fb->type_by_name;

  // IEEE 1800-2023 §12.7.3: Associative array iteration via `first(k)` / `next(k)`.
  if (const auto assoc_info = TryResolveAssocArrayExpr(*node.array_expr, sidx, fb, pkg_ctx);
      assoc_info.has_value()) {
    lang::ResolvedType key_rt;
    ir::HvlKind key_hk = ir::HvlKind::kNone;
    ClassId key_cid = ClassId::Invalid();
    uint32_t key_w = 64u;
    bool key_signed = true;
    if (assoc_info->is_string) {
      key_rt.kind = lang::BaseTypeKind::kString;
      key_rt.width = 64u;
      key_rt.is_signed = false;
      key_rt.four_state = false;
      key_hk = ir::HvlKind::kString;
      key_signed = false;
    } else if (assoc_info->key_class_id.IsValid() &&
               assoc_info->key_class_id.Index() < design_.classes.size()) {
      key_rt.kind = lang::BaseTypeKind::kNamed;
      key_rt.type_name = design_.classes[assoc_info->key_class_id.Index()].name;
      key_rt.width = 64u;
      key_rt.is_signed = false;
      key_rt.four_state = false;
      key_hk = ir::HvlKind::kClassObject;
      key_cid = assoc_info->key_class_id;
      key_signed = false;
    } else {
      key_rt.kind = lang::BaseTypeKind::kInt;
      key_rt.width = 64u;
      key_rt.is_signed = true;
      key_rt.four_state = false;
    }
    const uint32_t key_slot = fb->AddSlot(iter_name, key_rt, Logic4::Zero(key_w, key_signed),
                                          key_hk, key_cid, assoc_info->key_enum_id);

    auto make_iter_call = [&](std::string method) -> Result<ir::IrExprPtr> {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr arr_e,
                            LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
      ir::HvlMethodCallIrExpr mc;
      mc.receiver = std::move(arr_e);
      mc.method = std::move(method);
      mc.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node =
              ir::LocalReadExpr{
                  .slot = key_slot, .width = key_w, .is_signed = key_signed, .four_state = false},
          .loc = loc,
      }));
      mc.arg_lvals.emplace_back(ir::IrLvalue{
          .target = ir::LocalLval{.slot = key_slot,
                                  .width = key_w,
                                  .is_signed = key_signed,
                                  .four_state = false,
                                  .slice = std::nullopt},
          .width = key_w,
          .is_signed = key_signed,
          .four_state = false,
          .hvl_kind = key_hk,
          .class_id = key_cid,
      });
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
    };

    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr first_call, make_iter_call("first"));
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr next_call, make_iter_call("next"));
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body_ir, LowerStmt(*node.body, sidx, fb, pkg_ctx));
    fb->slot_by_name = std::move(saved_slots);
    fb->type_by_name = std::move(saved_types);

    auto loop = std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::WhileIrStmt{
                .is_do_while = true, .cond = std::move(next_call), .body = std::move(body_ir)},
        .loc = loc,
    });
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::IfIrStmt{.cond = std::move(first_call),
                             .then_branch = std::move(loop),
                             .else_branch = nullptr},
        .loc = loc,
    });
  }

  lang::ResolvedType int_rt;
  int_rt.kind = lang::BaseTypeKind::kInt;
  int_rt.width = 32;
  int_rt.is_signed = true;
  int_rt.four_state = false;
  const uint32_t idx_slot = fb->AddSlot(iter_name, int_rt, Logic4::Zero(32, true));

  ir::ForIrStmt fs;
  // init: i = 0
  fs.init.push_back(
      std::make_unique<ir::IrStmt>(
          ir::IrStmt{
              .node =
                  ir::AssignIrStmt{
                      .non_blocking = false,
                      .lhs =
                          ir::IrLvalue{
                              .target = ir::LocalLval{.slot = idx_slot,
                                                      .width = 32,
                                                      .is_signed = true,
                                                      .four_state = false,
                                                      .slice = std::nullopt},
                              .width = 32,
                              .is_signed = true,
                              .four_state = false,
                          },
                      .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                          .node = ir::ConstExpr{.value = Logic4::Zero(32, true)},
                          .loc = loc,
                      }),
                      .intra_delay = nullptr,
                  },
              .loc = loc,
          }));

  // cond: i < arr.__foreach_size() (works for queues, dynamic arrays, and strings!)
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr arr_e,
                        LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
  auto size_call = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::HvlMethodCallIrExpr{.receiver = std::move(arr_e), .method = "__foreach_size"},
      .loc = loc,
  });
  auto idx_read = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node =
          ir::LocalReadExpr{.slot = idx_slot, .width = 32, .is_signed = true, .four_state = false},
      .loc = loc,
  });
  fs.cond = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node =
          ir::BinaryIrExpr{
              .op = ir::IrBinaryOp::kLt, .lhs = std::move(idx_read), .rhs = std::move(size_call)},
      .loc = loc,
  });

  // step: i = i + 1
  auto idx_read2 = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node =
          ir::LocalReadExpr{.slot = idx_slot, .width = 32, .is_signed = true, .four_state = false},
      .loc = loc,
  });
  auto one = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromI64(32, 1, true)},
      .loc = loc,
  });
  fs.step.push_back(
      std::make_unique<ir::IrStmt>(
          ir::IrStmt{
              .node =
                  ir::AssignIrStmt{
                      .non_blocking = false,
                      .lhs =
                          ir::IrLvalue{
                              .target = ir::LocalLval{.slot = idx_slot,
                                                      .width = 32,
                                                      .is_signed = true,
                                                      .four_state = false,
                                                      .slice = std::nullopt},
                              .width = 32,
                              .is_signed = true,
                              .four_state = false,
                          },
                      .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                                   .lhs = std::move(idx_read2),
                                                   .rhs = std::move(one)},
                          .loc = loc,
                      }),
                      .intra_delay = nullptr,
                  },
              .loc = loc,
          }));

  SVPP_ASSIGN_OR_RETURN(fs.body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
  fb->slot_by_name = std::move(saved_slots);
  fb->type_by_name = std::move(saved_types);
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
}

}  // namespace svpp::frontend::detail
