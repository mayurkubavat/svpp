/**
 * @file lower_class_check.cpp
 * @brief Class inheritance queries, member visibility checks, class-scope checks, and
 * specialization helpers.
 */
// =============================================================================
// libs/svpp_frontend/src/lower_class_check.cpp — OOP Semantic Checks (§8.18/8.21)
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

bool Lowerer::IsSubclassOrSame(ClassId derived, ClassId base) const noexcept {
  if (!derived.IsValid() || !base.IsValid()) {
    return false;
  }
  std::vector<size_t> stack;
  std::unordered_set<size_t> visited;
  stack.push_back(derived.Index());
  while (!stack.empty() && visited.size() < 256u) {
    const size_t idx = stack.back();
    stack.pop_back();
    if (idx >= design_.classes.size() || !visited.insert(idx).second) {
      continue;
    }
    const ir::SimClassDef& cdef = design_.classes[idx];
    if (cdef.id == base) {
      return true;
    }
    if (cdef.base_class.IsValid()) {
      stack.push_back(cdef.base_class.Index());
    }
    for (const ClassId iid : cdef.implemented_interfaces) {
      if (iid.IsValid()) {
        stack.push_back(iid.Index());
      }
    }
  }
  return false;
}

ClassId Lowerer::ResolveClassBaseRef(const lang::ClassBaseRef& ref, std::optional<size_t> sidx) {
  if (ref.name.empty()) {
    return ClassId::Invalid();
  }
  const bool is_concrete = !IsUnspecializedTemplate(current_class_);
  const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(current_class_, ref.name, sidx);
  if (!ref.param_args.empty()) {
    if (const ClassId spec_id =
            ResolveOrInstantiateClassSpec(resolved.base_name, ref.param_args, sidx, is_concrete);
        spec_id.IsValid()) {
      return spec_id;
    }
  } else if (resolved.param_args != nullptr && !resolved.param_args->empty()) {
    const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, resolved.def_pkg);
    if (const ClassId spec_id = ResolveOrInstantiateClassSpec(
            resolved.base_name, *resolved.param_args, sidx, is_concrete);
        spec_id.IsValid()) {
      return spec_id;
    }
  }
  if (const auto bit = LookupClassByName(resolved.base_name, sidx); bit.has_value()) {
    return *bit;
  }
  if (const size_t hash_pos = resolved.base_name.find("#("); hash_pos != std::string::npos) {
    const std::string tmpl = resolved.base_name.substr(0, hash_pos);
    if (const auto bit = design_.class_by_name.find(tmpl); bit != design_.class_by_name.end()) {
      return bit->second;
    }
  }
  return ClassId::Invalid();
}

const ir::SimClassDef* Lowerer::ResolveExprClassDef(const lang::Expr& e, std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const {
  if (std::holds_alternative<lang::ThisExpr>(e.node) && current_class_.IsValid()) {
    return &design_.classes[current_class_.Index()];
  }
  if (std::holds_alternative<lang::SuperExpr>(e.node) && current_class_.IsValid()) {
    const ClassId base = design_.classes[current_class_.Index()].base_class;
    if (base.IsValid() && base.Index() < design_.classes.size()) {
      return &design_.classes[base.Index()];
    }
    return nullptr;
  }
  if (const auto* idx = std::get_if<lang::IndexExpr>(&e.node);
      idx != nullptr && idx->base != nullptr) {
    auto is_container = [](ir::HvlKind hk) {
      return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
             hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kFixedArrayRef;
    };
    auto resolve_elem = [&](ir::HvlKind hk, ClassId cid) -> const ir::SimClassDef* {
      if (is_container(hk) && cid.IsValid() && cid.Index() < design_.classes.size()) {
        return &design_.classes[cid.Index()];
      }
      return nullptr;
    };
    if (const auto* id = std::get_if<lang::IdentExpr>(&idx->base->node); id != nullptr) {
      if (fb != nullptr) {
        if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[it->second];
          if (const auto* c = resolve_elem(lm.hvl_kind, lm.class_id); c != nullptr) {
            return c;
          }
        }
      }
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
        if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
          const ir::ClassFieldMeta& fm = cur.fields[fit->second];
          if (const auto* c = resolve_elem(fm.hvl_kind, fm.class_id); c != nullptr) {
            return c;
          }
        }
        if (const auto sfit = cur.static_fields.find(id->name); sfit != cur.static_fields.end()) {
          const ir::SimSignal& s = design_.signals[sfit->second.Index()];
          if (const auto* c = resolve_elem(s.hvl_kind, s.class_id); c != nullptr) {
            return c;
          }
        }
      }
      if (sidx.has_value()) {
        if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
          const ir::SimSignal& s = design_.signals[sid->Index()];
          if (const auto* c = resolve_elem(s.hvl_kind, s.class_id); c != nullptr) {
            return c;
          }
        }
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&idx->base->node); mem != nullptr) {
      if (const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb);
          base_cls != nullptr) {
        if (const auto fit = base_cls->field_index.find(mem->member);
            fit != base_cls->field_index.end()) {
          const ir::ClassFieldMeta& fm = base_cls->fields[fit->second];
          return resolve_elem(fm.hvl_kind, fm.class_id);
        }
        ClassId walk = base_cls->id;
        for (uint32_t g = 0u; g < 32u && walk.IsValid() && walk.Index() < design_.classes.size();
             ++g) {
          const ir::SimClassDef& wc = design_.classes[walk.Index()];
          if (const auto sfit = wc.static_fields.find(mem->member);
              sfit != wc.static_fields.end() && sfit->second.IsValid() &&
              sfit->second.Index() < design_.signals.size()) {
            const ir::SimSignal& s = design_.signals[sfit->second.Index()];
            return resolve_elem(s.hvl_kind, s.class_id);
          }
          walk = wc.base_class;
        }
      }
    }
    return ResolveExprClassDefComplex(e, sidx, fb);
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node); mem != nullptr) {
    const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb);
    if (base_cls != nullptr) {
      if (const auto fit = base_cls->field_index.find(mem->member);
          fit != base_cls->field_index.end()) {
        const ir::ClassFieldMeta& fm = base_cls->fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid() &&
            fm.class_id.Index() < design_.classes.size()) {
          return &design_.classes[fm.class_id.Index()];
        }
        return nullptr;
      }
      ClassId walk = base_cls->id;
      for (uint32_t g = 0u; g < 32u && walk.IsValid() && walk.Index() < design_.classes.size();
           ++g) {
        const ir::SimClassDef& wc = design_.classes[walk.Index()];
        if (const auto sfit = wc.static_fields.find(mem->member);
            sfit != wc.static_fields.end() && sfit->second.IsValid() &&
            sfit->second.Index() < design_.signals.size()) {
          const ir::SimSignal& s = design_.signals[sfit->second.Index()];
          if (s.hvl_kind == ir::HvlKind::kClassObject && s.class_id.IsValid() &&
              s.class_id.Index() < design_.classes.size()) {
            return &design_.classes[s.class_id.Index()];
          }
          return nullptr;
        }
        walk = wc.base_class;
      }
    }
    return nullptr;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
        ClassId cur = *cid;
        for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
          const ir::SimClassDef& cdef = design_.classes[cur.Index()];
          if (const auto sfit = cdef.static_fields.find(id->name);
              sfit != cdef.static_fields.end()) {
            const ir::SimSignal& s = design_.signals[sfit->second.Index()];
            if (s.hvl_kind == ir::HvlKind::kClassObject && s.class_id.IsValid() &&
                s.class_id.Index() < design_.classes.size()) {
              return &design_.classes[s.class_id.Index()];
            }
            return nullptr;
          }
          cur = cdef.base_class;
        }
      }
    }
    const auto cls_of_sig = [&](SignalId sid) -> const ir::SimClassDef* {
      if (!sid.IsValid() || sid.Index() >= design_.signals.size()) {
        return nullptr;
      }
      const ir::SimSignal& s = design_.signals[sid.Index()];
      if (s.hvl_kind == ir::HvlKind::kClassObject && s.class_id.IsValid() &&
          s.class_id.Index() < design_.classes.size()) {
        return &design_.classes[s.class_id.Index()];
      }
      return nullptr;
    };
    const bool unqualified = id->scope_chain.empty() && id->package_scope.empty();
    if (unqualified && fb != nullptr) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[it->second];
        if (lm.hvl_kind == ir::HvlKind::kClassObject && lm.class_id.IsValid() &&
            lm.class_id.Index() < design_.classes.size()) {
          return &design_.classes[lm.class_id.Index()];
        }
      }
      if (const auto sit = fb->static_signals.find(id->name); sit != fb->static_signals.end()) {
        if (const auto* c = cls_of_sig(sit->second); c != nullptr) {
          return c;
        }
      }
    }
    if (unqualified && current_class_.IsValid()) {
      const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
      if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
        const ir::ClassFieldMeta& fm = cur.fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid() &&
            fm.class_id.Index() < design_.classes.size()) {
          return &design_.classes[fm.class_id.Index()];
        }
      }
      ClassId walk = current_class_;
      for (uint32_t g = 0u; g < 32u && walk.IsValid() && walk.Index() < design_.classes.size();
           ++g) {
        const ir::SimClassDef& wc = design_.classes[walk.Index()];
        if (const auto sfit = wc.static_fields.find(id->name); sfit != wc.static_fields.end()) {
          if (const auto* c = cls_of_sig(sfit->second); c != nullptr) {
            return c;
          }
          break;
        }
        walk = wc.base_class;
      }
    }
    if (unqualified && sidx.has_value()) {
      if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
        if (const auto* c = cls_of_sig(*sid); c != nullptr) {
          return c;
        }
      }
    }
    if (unqualified) {
      const ir::SimClassDef* imp_cls = nullptr;
      if (ForEachLocalImportPkg(
              id->name,
              [&](const std::string& p) {
                if (const auto pit = pkg_signals_.find(p); pit != pkg_signals_.end()) {
                  if (const auto sit = pit->second.find(id->name); sit != pit->second.end()) {
                    imp_cls = cls_of_sig(sit->second);
                    return imp_cls != nullptr;
                  }
                }
                return false;
              },
              fb)) {
        return imp_cls;
      }
    }
    if (const auto plv = TryLowerPackageVarLval(*id, sidx, e.loc); plv.has_value()) {
      if (const auto* sl = std::get_if<ir::SignalLval>(&plv->target); sl != nullptr) {
        if (const auto* c = cls_of_sig(sl->signal); c != nullptr) {
          return c;
        }
      }
    }
  }
  return ResolveExprClassDefComplex(e, sidx, fb);
}

Status Lowerer::CheckMemberVisibility(std::string_view member_name,
                                      const ir::ClassMemberAccess& access, SourceLoc loc) const {
  if (!access.is_local && !access.is_protected) {
    return OkStatus();
  }
  if (!access.owner_class.IsValid() || access.owner_class.Index() >= design_.classes.size()) {
    return OkStatus();
  }
  const std::string& owner_name = design_.classes[access.owner_class.Index()].name;
  const std::string caller_desc =
      current_class_.IsValid()
          ? fmt::format("class '{}'", design_.classes[current_class_.Index()].name)
          : "outside class";

  if (access.is_local) {
    bool allowed =
        current_class_.IsValid() && (current_class_ == access.owner_class ||
                                     IsEnclosedByClass(current_class_, access.owner_class));
    if (!allowed && current_class_.IsValid() && IsUnspecializedTemplate(current_class_) &&
        current_class_.Index() < class_ast_by_id_.size() &&
        access.owner_class.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] == class_ast_by_id_[access.owner_class.Index()])
      allowed = true;
    if (allowed)
      return OkStatus();
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("cannot access local member '{}::{}' from {}",
                                                   owner_name, member_name, caller_desc),
                                       loc));
  }
  if (access.is_protected) {
    if (current_class_.IsValid() && (IsSubclassOrSame(current_class_, access.owner_class) ||
                                     IsEnclosedByClass(current_class_, access.owner_class) ||
                                     ForEachEnclosingClass(current_class_, [&](ClassId enc) {
                                       return IsSubclassOrSame(enc, access.owner_class);
                                     }))) {
      return OkStatus();
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("cannot access protected member '{}::{}' from {}", owner_name,
                                member_name, caller_desc),
                    loc));
  }
  return OkStatus();
}

// §8.25 `ClassParameter` is implemented in `lower_class_lookup.cpp`.

Status Lowerer::CheckFieldAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                                 SourceLoc loc) const {
  if (const auto fit = cdef.field_index.find(std::string(field_name));
      fit != cdef.field_index.end()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    return CheckMemberVisibility(field_name,
                                 ir::ClassMemberAccess{.is_local = fm.is_local,
                                                       .is_protected = fm.is_protected,
                                                       .owner_class = fm.owner_class},
                                 loc);
  }
  if (const auto sit = cdef.static_field_access.find(std::string(field_name));
      sit != cdef.static_field_access.end()) {
    return CheckMemberVisibility(field_name, sit->second, loc);
  }
  return OkStatus();
}

Status Lowerer::CheckMethodAccess(const ir::SimClassDef& cdef, std::string_view method_name,
                                  SourceLoc loc) const {
  if (const auto mit = cdef.method_access.find(std::string(method_name));
      mit != cdef.method_access.end()) {
    return CheckMemberVisibility(method_name, mit->second, loc);
  }
  if (const auto smit = cdef.static_method_access.find(std::string(method_name));
      smit != cdef.static_method_access.end()) {
    return CheckMemberVisibility(method_name, smit->second, loc);
  }
  return OkStatus();
}

void Lowerer::IndexClassSyntax(std::span<const lang::Token> tokens,
                               std::span<const lang::ModuleItem> unit_items) {
  class_syntax_indexed_ = true;
  for (const auto& item : unit_items) {
    if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node)) {
      unit_type_names_.insert(td->name);
    }
  }
  // The SDK stores empty parameter lists and omitted parameter lists identically.
  // Record bare prefixes in the preprocessed token stream. Resolve the meaning
  // of each prefix later, in its actual lexical context.
  using K = lang::TokenKind;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto& token = tokens[i];
    if (token.Is(K::kKwClass) || token.Is(K::kKwInterface) || token.Is(K::kKwVirtual)) {
      class_decl_order_.push_back(token.loc);
      const bool is_cls_hdr =
          (token.Is(K::kKwClass) && (i == 0u || (!tokens[i - 1u].Is(K::kKwVirtual) &&
                                                 !tokens[i - 1u].Is(K::kKwInterface)))) ||
          ((token.Is(K::kKwVirtual) || token.Is(K::kKwInterface)) && i + 1u < tokens.size() &&
           tokens[i + 1u].Is(K::kKwClass));
      if (is_cls_hdr) {
        size_t j = token.Is(K::kKwClass) ? (i + 1u) : (i + 2u);
        uint32_t paren_depth = 0u;
        for (; j < tokens.size(); ++j) {
          if (tokens[j].Is(K::kLParen)) {
            ++paren_depth;
          } else if (tokens[j].Is(K::kRParen) && paren_depth > 0u) {
            --paren_depth;
          } else if (paren_depth == 0u) {
            if (tokens[j].Is(K::kSemicolon) || tokens[j].Is(K::kKwEndclass)) {
              break;
            }
            if (tokens[j].Is(K::kKwExtends) && (j == 0u || !tokens[j - 1u].Is(K::kColon))) {
              if (j + 2u < tokens.size() && tokens[j + 2u].Is(K::kDoubleColon) &&
                  (tokens[j + 1u].text == "$unit" ||
                   elab_.packages.contains(tokens[j + 1u].text))) {
                class_base_pkg_by_loc_.emplace(
                    std::array<uint32_t, 3>{token.loc.file, token.loc.line, token.loc.column},
                    tokens[j + 1u].text);
              }
              break;
            }
          }
        }
      }
    }
    if (token.Is(K::kIdent) && i + 1u < tokens.size() && tokens[i + 1u].Is(K::kDoubleColon)) {
      if (elab_.packages.contains(token.text) &&
          (i + 3u >= tokens.size() || !tokens[i + 3u].Is(K::kDoubleColon))) {
        continue;
      }
      bare_class_scopes_.insert({token.loc.file, token.loc.line, token.loc.column});
    }
  }
}

Status Lowerer::CheckClassScope(const lang::IdentExpr& id, std::optional<size_t> sidx,
                                SourceLoc loc) const {
  if (!bare_class_scopes_.contains({loc.file, loc.line, loc.column}) || id.scope_chain.empty()) {
    return OkStatus();
  }
  const size_t index = elab_.packages.contains(id.scope_chain[0].name) ? 1u : 0u;
  if (index >= id.scope_chain.size() || !id.scope_chain[index].param_args.empty()) {
    return OkStatus();
  }
  const auto& name = id.scope_chain[index].name;
  const std::string_view explicit_pkg =
      (index == 1u) ? std::string_view(id.scope_chain[0].name) : std::string_view{};
  const auto target = LookupClassByName(name, sidx, explicit_pkg);
  if (!target || class_ast_by_id_[target->Index()]->params.empty()) {
    return OkStatus();
  }
  if (AllClassParamsHaveDefaults(*class_ast_by_id_[target->Index()])) {
    return OkStatus();
  }
  if (current_class_.IsValid() &&
      class_ast_by_id_[current_class_.Index()] == class_ast_by_id_[target->Index()]) {
    return OkStatus();
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("parameterized class '{}' requires explicit specialization before "
                              "'::' outside its scope (IEEE 1800 §8.25.1)",
                              name),
                  loc));
}

std::string Lowerer::FormatCanonicalClassSpecName(std::string_view base_name,
                                                  const lang::ClassDecl& cls,
                                                  const ClassParamEnv& penv) const {
  if (cls.params.empty()) {
    return std::string(base_name);
  }
  std::vector<lang::ClassSpecArg> canonical;
  canonical.reserve(cls.params.size());
  for (const lang::ParamDecl& p : cls.params) {
    lang::ClassSpecArg sa;
    if (p.is_type_param) {
      sa.is_type = true;
      if (const auto tit = penv.type_params.find(p.name); tit != penv.type_params.end()) {
        sa.type_val = tit->second;
        if (!sa.type_val.type_name.empty()) {
          if (const auto cit = design_.class_by_name.find(sa.type_val.type_name);
              cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
            sa.type_val.type_name = design_.classes[cit->second.Index()].name;
          }
        }
      }
    } else if (const auto ait = penv.aggregate_params.find(p.name);
               ait != penv.aggregate_params.end() && ait->second != nullptr) {
      sa.is_aggregate = true;
      sa.aggregate_val = ait->second;
    } else if (const auto sit = penv.str_params.find(p.name); sit != penv.str_params.end()) {
      sa.is_string = true;
      sa.string_val = sit->second;
    } else if (const auto vit = penv.val_params.find(p.name); vit != penv.val_params.end()) {
      sa.value_val = vit->second;
    }
    canonical.push_back(std::move(sa));
  }
  return lang::FormatClassSpecMangledName(base_name, canonical);
}

void Lowerer::InstantiateClassSpecialization(const std::string& mangled,
                                             const lang::ClassSpecialization& spec) {
  if (design_.class_by_name.contains(mangled)) {
    return;
  }
  const std::optional<ClassId> base_cid = LookupClassByName(spec.base_class_name, std::nullopt);
  if (!base_cid.has_value()) {
    return;
  }
  const lang::ClassDecl* cls = class_ast_by_id_[base_cid->Index()];
  const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
  design_.classes.push_back(ir::SimClassDef{
      .id = cid,
      .name = mangled,
      .is_virtual = cls->is_virtual,
      .is_interface_class = cls->is_interface_class,
      .base_class = ClassId::Invalid(),
      .fields = {},
      .field_index = {},
      .vtable = {},
      .constructor_id = std::nullopt,
  });
  class_ast_by_id_.push_back(cls);
  const auto pkg_it = class_decl_pkg_.find(cls);
  const std::string owner_pkg = (pkg_it != class_decl_pkg_.end()) ? pkg_it->second : std::string{};
  class_pkg_by_id_.push_back(owner_pkg);
  const lang::ElaboratedInstance* base_owner = (base_cid->Index() < class_owner_inst_by_id_.size())
                                                   ? class_owner_inst_by_id_[base_cid->Index()]
                                                   : nullptr;
  class_owner_inst_by_id_.push_back(base_owner);
  const ClassId base_enc = (base_cid->Index() < enclosing_class_by_id_.size())
                               ? enclosing_class_by_id_[base_cid->Index()]
                               : ClassId::Invalid();
  enclosing_class_by_id_.push_back(base_enc);
  class_param_envs_.emplace_back();
  BindDefaultClassParams(cid, *cls);
  ApplyClassSpecOverrides(cid, *cls, spec);

  const std::string& canon_base = design_.classes[base_cid->Index()].name;
  const std::string canonical =
      FormatCanonicalClassSpecName(canon_base, *cls, class_param_envs_[cid.Index()]);
  const bool pkg_colliding_base =
      (base_owner == nullptr) && (StripPkgPrefix(canon_base) != canon_base);
  const std::string base_key(StripPkgPrefix(spec.base_class_name));
  const std::string alt_alias =
      (!pkg_colliding_base && base_key != canon_base)
          ? FormatCanonicalClassSpecName(base_key, *cls, class_param_envs_[cid.Index()])
          : std::string{};
  const bool alias_mangled = !pkg_colliding_base || (StripPkgPrefix(mangled) != mangled);
  if (const auto existing = design_.class_by_name.find(canonical);
      existing != design_.class_by_name.end()) {
    design_.classes.pop_back();
    class_ast_by_id_.pop_back();
    class_pkg_by_id_.pop_back();
    class_owner_inst_by_id_.pop_back();
    enclosing_class_by_id_.pop_back();
    class_param_envs_.pop_back();
    if (alias_mangled) {
      design_.class_by_name.emplace(mangled, existing->second);
    }
    if (!alt_alias.empty()) {
      design_.class_by_name.emplace(alt_alias, existing->second);
    }
    return;
  }

  design_.classes[cid.Index()].name = canonical;
  if (alias_mangled) {
    design_.class_by_name.emplace(mangled, cid);
  }
  if (canonical != mangled || !alias_mangled) {
    design_.class_by_name.emplace(canonical, cid);
  }
  if (!alt_alias.empty() && alt_alias != mangled && alt_alias != canonical) {
    design_.class_by_name.emplace(alt_alias, cid);
  }
}

Result<std::optional<uint32_t>> Lowerer::TryResolveStaticMethodOnHandle(const lang::MemberExpr& mem,
                                                                        std::optional<size_t> sidx,
                                                                        const LocalFrameBuilder* fb,
                                                                        SourceLoc loc) const {
  const ir::SimClassDef* cdef = ResolveExprClassDef(*mem.base, sidx, fb);
  if (cdef == nullptr) {
    return std::optional<uint32_t>{std::nullopt};
  }
  SVPP_RETURN_IF_ERROR(CheckMethodAccess(*cdef, mem.member, loc));
  // IEEE 1800-2023 §8.9: Static methods invoked via a class handle dispatch statically
  // on the handle's declared class type and are valid even when the handle is null.
  if (const auto smit = cdef->static_methods.find(mem.member); smit != cdef->static_methods.end()) {
    const auto vit = cdef->vtable.find(mem.member);
    if (vit == cdef->vtable.end() || vit->second == smit->second) {
      return std::optional<uint32_t>{smit->second};
    }
  }
  return std::optional<uint32_t>{std::nullopt};
}

Result<std::optional<ir::IrStmtPtr>> Lowerer::TryLowerStaticHandleMethodStmt(
    const lang::CallExpr& call, const lang::MemberExpr& mem, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  SVPP_ASSIGN_OR_RETURN(const std::optional<uint32_t> static_id,
                        TryResolveStaticMethodOnHandle(mem, sidx, fb, loc));
  if (!static_id.has_value()) {
    return std::optional<ir::IrStmtPtr>{std::nullopt};
  }
  ir::TaskCallIrStmt tc;
  tc.subprogram_id = *static_id;
  SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*static_id, call.args, call.arg_names, sidx, fb,
                                            pkg_ctx, loc, tc.args, tc.arg_lvals));
  return std::optional<ir::IrStmtPtr>{
      std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = loc})};
}

SignalId Lowerer::RegisterStaticLocalSignal(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                                            std::string name, std::string full_path,
                                            std::optional<size_t> sidx) {
  const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
  ir::HvlKind hk = ClassifyHvlKind(lrt, {}, sidx);
  bool key_is_str = false, key_sg = true;
  uint32_t key_w = 0u;
  const bool elem_is_str = (lrt.kind == lang::BaseTypeKind::kString);
  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  if (!lv.unpacked_dims.empty()) {
    const lang::RangeDim& ud = lv.unpacked_dims[0];
    if (ud.kind == lang::RangeDim::Kind::kQueue)
      hk = ir::HvlKind::kQueue;
    else if (ud.kind == lang::RangeDim::Kind::kDynamic)
      hk = ir::HvlKind::kDynArray;
    else if (const auto aki = TryResolveAssocKeyDim(ud, sidx); aki.has_value()) {
      hk = ir::HvlKind::kAssocArray;
      key_is_str = aki->is_string, key_w = aki->key_width, key_sg = aki->key_signed;
      key_cid = aki->key_class_id, key_eid = aki->key_enum_id;
    }
  }
  ClassId scid = ClassId::Invalid();
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       lrt.kind == lang::BaseTypeKind::kNamed))
    if (const auto cit = LookupClassByName(lrt.type_name, sidx); cit.has_value())
      scid = *cit;
  Logic4 init_val = (hk != ir::HvlKind::kNone)
                        ? Logic4::Zero(64, false)
                        : ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name);
  if (lv.init != nullptr && hk == ir::HvlKind::kNone) {
    if (lrt.kind == lang::BaseTypeKind::kReal) {
      if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&lv.init->node); rl != nullptr)
        init_val = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
    } else if (auto cv = EvalStaticLogic(*lv.init, sidx.value_or(0)); cv.has_value())
      init_val = cv->Resize(lrt.width, lrt.is_signed);
  }
  std::vector<uint32_t> emb_offs;
  std::vector<ir::HvlKind> emb_kinds;
  if (!lrt.struct_fields.empty())
    CollectEmbeddedStructHandles(lrt.struct_fields, 0u, emb_offs, emb_kinds);
  const ScopeId owner_scope = sidx.has_value() ? scopes_[*sidx].scope_id : ScopeId(0);
  design_.signals.push_back(ir::SimSignal{
      .id = ssid,
      .scope = owner_scope,
      .name = std::move(name),
      .full_path = std::move(full_path),
      .width = (hk != ir::HvlKind::kNone) ? 64u : lrt.width,
      .msb = (hk != ir::HvlKind::kNone) ? 63 : lrt.msb,
      .lsb = (hk != ir::HvlKind::kNone) ? 0 : lrt.lsb,
      .is_signed = (hk != ir::HvlKind::kNone) ? false : lrt.is_signed,
      .four_state = (hk != ir::HvlKind::kNone) ? false : lrt.four_state,
      .net_kind = NetKind::kVar,
      .hvl_kind = hk,
      .class_id = scid,
      .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(lrt) : std::nullopt,
      .hvl_key_is_string = key_is_str,
      .hvl_key_width = key_w,
      .hvl_key_signed = key_sg,
      .hvl_key_class_id = key_cid,
      .hvl_key_enum_id = key_eid,
      .hvl_elem_is_string = elem_is_str,
      .hvl_elem_kind =
          lv.unpacked_dims.size() == 1u && ClassifyHvlKind(lrt, {}, sidx) == ir::HvlKind::kProcess
              ? ir::HvlKind::kProcess
              : LookupInnerElemHvlKind(lv.type, lv.unpacked_dims, sidx),
      .hvl_elem_width = lrt.width,
      .hvl_elem_signed = lrt.is_signed,
      .hvl_elem_four_state = lrt.four_state,
      .queue_capacity = QueueCapacity(lv.unpacked_dims, sidx.value_or(0)),
      .elem_queue_capacity = InnerQueueCapacity(lv.type, lv.unpacked_dims, sidx),
      .is_port = false,
      .is_inout = false,
      .init_val = std::move(init_val),
      .backing_net = NetId::Invalid(),
      .embedded_handle_offsets = std::move(emb_offs),
      .embedded_handle_kinds = std::move(emb_kinds),
      .loc = lv.loc,
      .is_real = (lrt.kind == lang::BaseTypeKind::kReal) && hk == ir::HvlKind::kNone,
  });
  if (lv.unpacked_dims.size() == 1u) {
    BindStaticProcessArray(design_.signals.back(), lv.unpacked_dims[0], sidx.value_or(0));
  }
  return ssid;
}

std::optional<Lowerer::AssocKeyInfo> Lowerer::TryResolveAssocKeyDim(const lang::RangeDim& ud,
                                                                    std::optional<size_t> sidx) {
  auto classify = [&](const lang::ResolvedType& rt) -> AssocKeyInfo {
    const auto cid = !rt.type_name.empty() ? LookupClassByName(rt.type_name, sidx) : std::nullopt;
    const bool is_str = (rt.kind == lang::BaseTypeKind::kString);
    return {.is_string = is_str,
            .key_width = cid.has_value() ? 64u : (is_str ? 0u : rt.width),
            .key_signed = cid.has_value() ? false : rt.is_signed,
            .key_class_id = cid.value_or(ClassId::Invalid()),
            .key_enum_id = RegisterEnumType(rt)};
  };
  auto walk_cls_td = [&](ClassId st, const std::string& kn) -> std::optional<AssocKeyInfo> {
    for (uint32_t g = 0u; g < 32u && st.IsValid() && st.Index() < design_.classes.size();
         ++g, st = design_.classes[st.Index()].base_class) {
      if (st.Index() >= class_param_envs_.size())
        continue;
      const auto& pe = class_param_envs_[st.Index()];
      for (const auto* m : {&pe.type_params, &pe.typedefs})
        if (const auto it = m->find(kn); it != m->end())
          return classify(it->second);
    }
    return std::nullopt;
  };
  auto lookup_pkg_td = [&](const std::string& p,
                           const std::string& kn) -> std::optional<AssocKeyInfo> {
    if (const auto pit = elab_.package_typedefs.find(p); pit != elab_.package_typedefs.end())
      if (const auto tit = pit->second.find(kn); tit != pit->second.end())
        return classify(tit->second);
    if (const auto pit = pkg_typedef_asts_by_pkg_.find(p); pit != pkg_typedef_asts_by_pkg_.end())
      if (const auto tit = pit->second.find(kn); tit != pit->second.end() && tit->second)
        return classify(ResolveDataTypeFull(tit->second->type, sidx));
    return std::nullopt;
  };
  if (ud.kind == lang::RangeDim::Kind::kAssociative) {
    const std::string& raw = ud.assoc_key_type;
    if (raw == "string")
      return AssocKeyInfo{.is_string = true};
    uint32_t kw = 0u;
    bool ks = true;
    if (ParseBuiltinAssocKeyType(raw, sidx, kw, ks))
      return AssocKeyInfo{.is_string = false, .key_width = kw, .key_signed = ks};
    if (IsBuiltinAssocKeyPrefix(raw, ks))
      return AssocKeyInfo{.is_string = false, .key_width = 0u, .key_signed = ks};
    if (const auto cid = LookupClassByName(raw, sidx))
      return AssocKeyInfo{.key_width = 64u, .key_signed = false, .key_class_id = *cid};
    lang::DataType dt{.kind = lang::BaseTypeKind::kNamed};
    if (const size_t sep = raw.rfind("::"); sep != std::string::npos) {
      dt.package_name = lang::CompactString(raw.substr(0u, sep));
      dt.type_name = lang::CompactString(raw.substr(sep + 2u));
      if (const auto cid = LookupClassByName(dt.type_name, sidx))
        return AssocKeyInfo{.key_width = 64u, .key_signed = false, .key_class_id = *cid};
    } else
      dt.type_name = lang::CompactString(raw);
    return classify(ResolveDataTypeFull(dt, sidx));
  }
  const auto* id = (ud.kind == lang::RangeDim::Kind::kSize && ud.msb)
                       ? std::get_if<lang::IdentExpr>(&ud.msb->node)
                       : nullptr;
  if (!id)
    return std::nullopt;
  const std::string& kn = id->name;
  if (!id->package_scope.empty() || !id->scope_chain.empty()) {
    if (!id->package_scope.empty())
      if (auto r = lookup_pkg_td(id->package_scope, kn))
        return r;
    const auto scid = ResolveScopedClassTarget(*id, sidx);
    return scid ? walk_cls_td(*scid, kn) : std::nullopt;
  }
  if (kn == "string" || kn == "process")
    return AssocKeyInfo{.is_string = (kn == "string"),
                        .key_width = (kn == "process") ? 64u : 0u,
                        .key_signed = false};
  if (const auto cid = LookupClassByName(kn, sidx))
    return AssocKeyInfo{.key_width = 64u, .key_signed = false, .key_class_id = *cid};
  if (const auto bit = block_typedefs_.find(kn); bit != block_typedefs_.end())
    return classify(bit->second);
  if (auto r = walk_cls_td(current_class_, kn))
    return r;
  if (sidx && *sidx < scopes_.size() && scopes_[*sidx].elab)
    if (const auto* st = scopes_[*sidx].elab->FindTypedef(kn))
      return classify(*st);
  std::optional<AssocKeyInfo> imp;
  if (ForEachLocalImportPkg(
          kn, [&](const std::string& p) { return (imp = lookup_pkg_td(p, kn)).has_value(); }))
    return imp;
  if (const auto it = all_package_typedefs_.find(kn); it != all_package_typedefs_.end())
    return classify(*it->second);
  if (const auto it = pkg_typedef_ast_by_name_.find(kn);
      it != pkg_typedef_ast_by_name_.end() && it->second)
    return classify(ResolveDataTypeFull(it->second->type, sidx));
  if (elab_.unit_scope)
    if (const auto it = elab_.unit_scope->typedefs.find(kn); it != elab_.unit_scope->typedefs.end())
      return classify(it->second);
  const auto ft = fallback_scope_typedefs_.find(kn);
  return (ft != fallback_scope_typedefs_.end()) ? std::optional<AssocKeyInfo>(classify(*ft->second))
                                                : std::nullopt;
}

}  // namespace svpp::frontend::detail
