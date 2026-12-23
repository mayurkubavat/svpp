/**
 * @file lower_uvm_class_static.cpp
 * @brief Class-scoped static member/method resolution (`Class#(T)::member`) and associative-array
 * key typing.
 */
#include <fmt/format.h>

#include <algorithm>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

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
      if (const auto* st = scopes_[*sidx].elab->FindTypedef(first_name); st != nullptr) {
        (void)try_resolved_type(*st);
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
    if (const auto smit = cdef.static_methods.find(id.name); smit != cdef.static_methods.end()) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::FuncCallIrExpr{.subprogram_id = smit->second, .args = {}},
          .loc = loc,
      });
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
  if (elab_.unit_scope != nullptr) {
    if (const auto tit = elab_.unit_scope->typedefs.find(kname);
        tit != elab_.unit_scope->typedefs.end()) {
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
  for (const ScopeContext& sc : scopes_) {
    if (sc.elab != nullptr) {
      if (const auto* rt_ptr = sc.elab->FindTypedef(kname); rt_ptr != nullptr) {
        const lang::ResolvedType& rt = *rt_ptr;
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
                        .key_enum_id = s.hvl_key_enum_id,
                        .elem_kind = s.hvl_elem_kind};
  };
  auto from_field = [](const ir::ClassFieldMeta& fm) -> std::optional<AssocKeyInfo> {
    if (fm.hvl_kind != ir::HvlKind::kAssocArray) {
      return std::nullopt;
    }
    return AssocKeyInfo{.is_string = fm.hvl_key_is_string,
                        .key_class_id = fm.hvl_key_class_id,
                        .key_enum_id = fm.hvl_key_enum_id,
                        .elem_kind = fm.hvl_elem_kind};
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
                              .key_enum_id = m.hvl_key_enum_id,
                              .elem_kind = m.hvl_elem_kind};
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

}  // namespace svpp::frontend::detail
