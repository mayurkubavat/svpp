/**
 * @file lower_crv_resolve.cpp
 * @brief Class-type inference for CRV expressions (`InferClassDefOfExpr`), with transitive typedef
 * resolution, `#(...)` base fallback, and package-signal type-name lookup.
 */
#include <unordered_set>

#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

const ir::SimClassDef* Lowerer::InferClassDefOfExpr(const lang::Expr& e, std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const {
  if (const ir::SimClassDef* r = ResolveExprClassDef(e, sidx, fb); r != nullptr) {
    return r;
  }
  auto by_id = [&](ClassId cid) -> const ir::SimClassDef* {
    return (cid.IsValid() && cid.Index() < design_.classes.size()) ? &design_.classes[cid.Index()]
                                                                   : nullptr;
  };
  auto lookup_plain = [&](std::string_view n) -> const ir::SimClassDef* {
    if (n.empty()) {
      return nullptr;
    }
    if (const auto cid = LookupClassByName(n, sidx)) {
      return by_id(*cid);
    }
    const std::string_view stripped = StripPkgPrefix(n);
    if (stripped != n) {
      // `n` carried a known package qualifier (`pkg::X` or `$unit::X`) that missed; never
      // silently fall back to an unrelated package.
      return nullptr;
    }
    if (const size_t sep = stripped.rfind("::"); sep != std::string_view::npos) {
      if (const auto cid = LookupClassByName(stripped.substr(sep + 2u), sidx)) {
        return by_id(*cid);
      }
    }
    if (const size_t hpos = stripped.find("#("); hpos != std::string_view::npos) {
      const std::string_view base = stripped.substr(0u, hpos);
      if (const auto cid = LookupClassByName(base, sidx)) {
        return by_id(*cid);
      }
      if (const size_t sep = base.rfind("::"); sep != std::string_view::npos) {
        if (const auto cid = LookupClassByName(base.substr(sep + 2u), sidx)) {
          return by_id(*cid);
        }
      }
    }
    return nullptr;
  };

  std::unordered_set<std::string> visited_names;
  auto resolve_name = [&](auto&& self, std::string_view tn, const std::string& scope_pkg,
                          uint32_t depth) -> const ir::SimClassDef* {
    if (tn.empty() || depth > 16u) {
      return nullptr;
    }
    if (const auto* r = lookup_plain(tn)) {
      return r;
    }
    const std::string key = scope_pkg + "::" + std::string(tn);
    if (!visited_names.insert(key).second) {
      return nullptr;
    }
    auto lookup_cls_env = [&](ClassId st, const std::string& k) -> const ir::SimClassDef* {
      for (uint32_t g = 0u; g < 32u && st.IsValid() && st.Index() < design_.classes.size();
           ++g, st = design_.classes[st.Index()].base_class) {
        if (st.Index() >= class_param_envs_.size()) {
          continue;
        }
        const auto& pe = class_param_envs_[st.Index()];
        for (const auto* m : {&pe.type_params, &pe.typedefs}) {
          if (const auto it = m->find(k); it != m->end()) {
            if (const auto* r = self(self, it->second.type_name, scope_pkg, depth + 1u)) {
              return r;
            }
          }
        }
      }
      return nullptr;
    };
    auto resolve_td_ast = [&](const lang::TypedefDecl* td,
                              const std::string& td_pkg) -> const ir::SimClassDef* {
      if (td == nullptr || td->type.kind != lang::BaseTypeKind::kNamed) {
        return nullptr;
      }
      if (!td->type.class_param_args.empty()) {
        const ScopedPkgCtx pg(current_pkg_ctx_, !td_pkg.empty() ? td_pkg : current_pkg_ctx_);
        const std::string mangled =
            ResolveClassSpecMangledName(td->type.type_name, td->type.class_param_args, sidx);
        if (const auto* r = lookup_plain(mangled)) {
          return r;
        }
      }
      const std::string next_pkg = !td->type.package_name.empty() ? td->type.package_name : td_pkg;
      return self(self, td->type.type_name, next_pkg, depth + 1u);
    };
    auto lookup_pkg_td = [&](const std::string& p, const std::string& k) -> const ir::SimClassDef* {
      const std::string eff = (p == "$unit") ? std::string{} : p;
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(p);
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto tdit = pit->second.find(k); tdit != pit->second.end()) {
          if (const auto* r = resolve_td_ast(tdit->second, eff)) {
            return r;
          }
        }
      }
      if (p == "$unit" && elab_.unit_scope != nullptr) {
        if (const auto tit = elab_.unit_scope->typedefs.find(k);
            tit != elab_.unit_scope->typedefs.end()) {
          return self(self, tit->second.type_name, {}, depth + 1u);
        }
      }
      const auto pit = elab_.package_typedefs.find(p);
      if (pit == elab_.package_typedefs.end()) {
        return nullptr;
      }
      const auto tit = pit->second.find(k);
      return (tit != pit->second.end()) ? self(self, tit->second.type_name, eff, depth + 1u)
                                        : nullptr;
    };

    const std::string k(tn);
    if (const size_t sep = tn.rfind("::"); sep != std::string_view::npos) {
      if (const auto* r = lookup_pkg_td(std::string(tn.substr(0u, sep)), k.substr(sep + 2u))) {
        return r;
      }
    }
    if (!scope_pkg.empty()) {
      if (const auto* r = lookup_pkg_td(scope_pkg, k)) {
        return r;
      }
    }
    if (const auto* r = lookup_cls_env(current_class_, k)) {
      return r;
    }
    if (const auto bit = block_typedefs_.find(k); bit != block_typedefs_.end()) {
      if (const auto* r = self(self, bit->second.type_name, scope_pkg, depth + 1u)) {
        return r;
      }
    }
    if (!current_pkg_ctx_.empty() && current_pkg_ctx_ != scope_pkg) {
      if (const auto* r = lookup_pkg_td(current_pkg_ctx_, k)) {
        return r;
      }
    }
    const ir::SimClassDef* imp_r = nullptr;
    if (ForEachLocalImportPkg(
            tn, [&](const std::string& p) { return (imp_r = lookup_pkg_td(p, k)) != nullptr; },
            fb)) {
      return imp_r;
    }
    if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
        scopes_[*sidx].elab->decl != nullptr) {
      for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
        if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node); td && td->name == k) {
          if (const auto* r = resolve_td_ast(td, {})) {
            return r;
          }
        }
      }
      for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            imp && (imp->symbol_name == "*" || imp->symbol_name == k)) {
          if (const auto* r = lookup_pkg_td(imp->package_name, k)) {
            return r;
          }
        }
      }
    }
    if (const auto* r = lookup_pkg_td("$unit", k)) {
      return r;
    }
    if (ForEachImportPkg(&elab_.unit_imports, tn, [&](const std::string& p) {
          return (imp_r = lookup_pkg_td(p, k)) != nullptr;
        })) {
      return imp_r;
    }
    if (const auto git = pkg_typedef_ast_by_name_.find(k); git != pkg_typedef_ast_by_name_.end()) {
      if (const auto* r = resolve_td_ast(git->second, {})) {
        return r;
      }
    }
    const auto ait = all_package_typedefs_.find(k);
    return (ait != all_package_typedefs_.end()) ? self(self, ait->second->type_name, {}, depth + 1u)
                                                : nullptr;
  };
  auto by_name = [&](std::string_view tn, const std::string& pkg = {}) -> const ir::SimClassDef* {
    visited_names.clear();
    return resolve_name(resolve_name, tn, pkg, 0u);
  };
  auto lookup_cls_env_top = [&](ClassId st, const std::string& k) -> const ir::SimClassDef* {
    for (uint32_t g = 0u; g < 32u && st.IsValid() && st.Index() < design_.classes.size();
         ++g, st = design_.classes[st.Index()].base_class) {
      if (st.Index() >= class_param_envs_.size()) {
        continue;
      }
      const auto& pe = class_param_envs_[st.Index()];
      for (const auto* m : {&pe.type_params, &pe.typedefs}) {
        if (const auto it = m->find(k); it != m->end()) {
          if (const auto* r = by_name(it->second.type_name)) {
            return r;
          }
        }
      }
    }
    return nullptr;
  };
  auto class_static_member = [&](const ir::SimClassDef* cls,
                                 const std::string& nm) -> const ir::SimClassDef* {
    if (cls == nullptr) {
      return nullptr;
    }
    ClassId w = cls->id;
    for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
         ++g, w = design_.classes[w.Index()].base_class) {
      if (const auto sf = design_.classes[w.Index()].static_fields.find(nm);
          sf != design_.classes[w.Index()].static_fields.end()) {
        return by_id(design_.signals[sf->second.Index()].class_id);
      }
    }
    return nullptr;
  };
  auto class_member = [&](const ir::SimClassDef* cls,
                          const std::string& nm) -> const ir::SimClassDef* {
    if (cls == nullptr) {
      return nullptr;
    }
    if (const auto fit = cls->field_index.find(nm); fit != cls->field_index.end()) {
      if (const auto* r = by_id(cls->fields[fit->second].class_id)) {
        return r;
      }
      if (cls->id.Index() < class_field_types_.size()) {
        if (const auto tit = class_field_types_[cls->id.Index()].find(nm);
            tit != class_field_types_[cls->id.Index()].end()) {
          if (const auto* r = by_name(tit->second.type_name)) {
            return r;
          }
        }
      }
    }
    return class_static_member(cls, nm);
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
        if (const auto* r = class_static_member(by_id(*cid), id->name)) {
          return r;
        }
      }
    }
    if (fb != nullptr && id->scope_chain.empty() && id->package_scope.empty()) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
        if (const auto* r = by_id((*fb->slots)[it->second].class_id)) {
          return r;
        }
      }
      if (const auto sit = fb->static_signals.find(id->name); sit != fb->static_signals.end()) {
        if (const auto* r = by_id(design_.signals[sit->second.Index()].class_id)) {
          return r;
        }
      }
      if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
        if (const auto* r = by_name(tit->second.type_name)) {
          return r;
        }
      }
      if (const auto stit = fb->static_types.find(id->name); stit != fb->static_types.end()) {
        if (const auto* r = by_name(stit->second.type_name)) {
          return r;
        }
      }
    }
    if (current_class_.IsValid() && id->scope_chain.empty() && id->package_scope.empty()) {
      if (const auto* r = class_member(&design_.classes[current_class_.Index()], id->name)) {
        return r;
      }
    }
    if (sidx.has_value() && id->scope_chain.empty() && id->package_scope.empty()) {
      const ScopeContext& sc = scopes_[*sidx];
      if (const auto it = sc.signals.find(id->name); it != sc.signals.end()) {
        if (const auto* r = by_id(design_.signals[it->second.Index()].class_id)) {
          return r;
        }
      }
      if (const auto tit = sc.signal_types.find(id->name); tit != sc.signal_types.end()) {
        if (const auto* r = by_name(tit->second.type_name)) {
          return r;
        }
      }
      if (const auto atit = sc.array_elem_types.find(id->name); atit != sc.array_elem_types.end()) {
        if (const auto* r = by_name(atit->second.type_name)) {
          return r;
        }
      }
    }
    auto lookup_pkg_sig = [&](const std::string& pname) -> const ir::SimClassDef* {
      if (pname.empty()) {
        return nullptr;
      }
      if (const auto pit = pkg_signals_.find(pname); pit != pkg_signals_.end()) {
        if (const auto sit = pit->second.find(id->name); sit != pit->second.end()) {
          if (const auto* r = by_id(design_.signals[sit->second.Index()].class_id)) {
            return r;
          }
          // Fallback to declared VarDecl type_name when signal class_id is Invalid.
          auto find_var_type = [&](std::span<const lang::ModuleItem> items,
                                   const std::string& owner_pkg) -> const ir::SimClassDef* {
            for (const lang::ModuleItem& item : items) {
              if (const auto* vd = std::get_if<lang::VarDecl>(&item.node);
                  vd != nullptr && vd->name == id->name) {
                const ScopedPkgCtx pg(current_pkg_ctx_, owner_pkg);
                if (!vd->type.class_param_args.empty()) {
                  if (const auto* r = lookup_plain(ResolveClassSpecMangledName(
                          vd->type.type_name, vd->type.class_param_args, sidx))) {
                    return r;
                  }
                }
                const lang::ResolvedType rt = ResolveAstTypeQuick(vd->type, sidx);
                if (const auto* r = by_name(rt.type_name, owner_pkg)) {
                  return r;
                }
                return by_name(vd->type.type_name,
                               !vd->type.package_name.empty() ? vd->type.package_name : owner_pkg);
              }
            }
            return nullptr;
          };
          if (pname == "$unit") {
            return find_var_type(unit_items_, {});
          }
          if (const auto pkgit = elab_.packages.find(pname);
              pkgit != elab_.packages.end() && pkgit->second != nullptr) {
            return find_var_type(pkgit->second->items, pname);
          }
        }
      }
      return nullptr;
    };
    if (!id->package_scope.empty()) {
      return lookup_pkg_sig(id->package_scope);
    }
    if (id->scope_chain.empty()) {
      if (const auto* r = lookup_pkg_sig(current_pkg_ctx_)) {
        return r;
      }
      const ir::SimClassDef* imp_r = nullptr;
      if (ForEachLocalImportPkg(
              id->name,
              [&](const std::string& p) { return (imp_r = lookup_pkg_sig(p)) != nullptr; }, fb)) {
        return imp_r;
      }
      if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
          scopes_[*sidx].elab->decl != nullptr) {
        for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              imp && (imp->symbol_name == "*" || imp->symbol_name == id->name)) {
            if (const auto* r = lookup_pkg_sig(imp->package_name)) {
              return r;
            }
          }
        }
      }
      if (const auto* r = lookup_pkg_sig("$unit")) {
        return r;
      }
      if (ForEachImportPkg(&elab_.unit_imports, id->name, [&](const std::string& p) {
            return (imp_r = lookup_pkg_sig(p)) != nullptr;
          })) {
        return imp_r;
      }
    }
    return nullptr;
  }

  if (const auto* cast = std::get_if<lang::CastExpr>(&e.node); cast != nullptr) {
    if (cast->target_data_type != nullptr) {
      const auto& dt = *cast->target_data_type;
      if (!dt.class_param_args.empty()) {
        if (const auto* r = lookup_plain(
                ResolveClassSpecMangledName(dt.type_name, dt.class_param_args, sidx))) {
          return r;
        }
      }
      if (const auto* r = by_name(ResolveAstTypeQuick(dt, sidx).type_name)) {
        return r;
      }
      if (!dt.package_name.empty()) {
        if (const auto* r = by_name(dt.type_name, dt.package_name)) {
          return r;
        }
      }
      if (const auto* r = by_name(dt.type_name)) {
        return r;
      }
    }
    if (!cast->scope_chain.empty()) {
      if (const auto cid = ResolveScopedClassChain(cast->scope_chain, cast->package_scope, sidx)) {
        if (!cast->target_type.empty()) {
          if (const auto* r = lookup_cls_env_top(*cid, cast->target_type)) {
            return r;
          }
        } else {
          return by_id(*cid);
        }
      }
    }
    if (!cast->package_scope.empty() && !cast->target_type.empty()) {
      if (const auto* r = by_name(cast->target_type, cast->package_scope)) {
        return r;
      }
    }
    return !cast->target_type.empty() ? by_name(cast->target_type) : nullptr;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node);
      mem != nullptr && mem->base != nullptr) {
    return class_member(InferClassDefOfExpr(*mem->base, sidx, fb), mem->member);
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node);
      ix != nullptr && ix->base != nullptr) {
    return InferClassDefOfExpr(*ix->base, sidx, fb);
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&e.node);
      call != nullptr && call->callee != nullptr) {
    auto ret_cls_of_sub = [&](uint32_t sub_id) -> const ir::SimClassDef* {
      if (sub_id < design_.subprograms.size()) {
        const ir::SimSubprogram& sub = design_.subprograms[sub_id];
        if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
          if (const auto* r = by_id(sub.locals[sub.return_slot].class_id); r != nullptr) {
            return r;
          }
        }
      }
      for (const PendingSubprogram& ps : pending_subprograms_) {
        if (ps.id == sub_id && ps.decl != nullptr) {
          const auto& rt = ps.decl->return_type;
          if (!rt.class_param_args.empty()) {
            if (const auto* r = lookup_plain(
                    ResolveClassSpecMangledName(rt.type_name, rt.class_param_args, sidx))) {
              return r;
            }
          }
          if (const auto* r = lookup_cls_env_top(ps.owner_class, rt.type_name)) {
            return r;
          }
          if (!rt.package_name.empty()) {
            if (const auto* r = by_name(rt.type_name, rt.package_name)) {
              return r;
            }
          }
          if (!ps.pkg_name.empty()) {
            if (const auto* r = by_name(rt.type_name, ps.pkg_name)) {
              return r;
            }
          }
          return by_name(rt.type_name);
        }
      }
      return nullptr;
    };
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node); cid != nullptr) {
      if (cid->name == "create" && cid->scope_chain.size() >= 2u &&
          cid->scope_chain.back().name == "type_id") {
        if (auto cloned = CloneAstExpr(call->callee.get()); cloned != nullptr) {
          if (auto* clid = std::get_if<lang::IdentExpr>(&cloned->node); clid != nullptr) {
            std::vector<lang::ScopeSegment> prefix;
            prefix.reserve(clid->scope_chain.size() - 1u);
            for (size_t i = 0; i + 1u < clid->scope_chain.size(); ++i) {
              prefix.push_back(std::move(clid->scope_chain[i]));
            }
            if (const auto scid = ResolveScopedClassChain(prefix, clid->package_scope, sidx);
                scid.has_value()) {
              return by_id(*scid);
            }
          }
        }
      }
      if (const auto sub_id = TryResolveScopedClassMethod(*cid, sidx); sub_id.has_value()) {
        return ret_cls_of_sub(*sub_id);
      }
      if (const auto sub_id =
              ResolveSubprogram(cid->package_scope, cid->name, sidx, current_pkg_ctx_);
          sub_id.has_value()) {
        return ret_cls_of_sub(*sub_id);
      }
      if (cid->package_scope.empty() && cid->scope_chain.empty() && current_class_.IsValid()) {
        const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
        if (const auto mit = cur.vtable.find(cid->name); mit != cur.vtable.end()) {
          return ret_cls_of_sub(mit->second);
        }
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
               mem != nullptr && mem->base != nullptr) {
      if (const ir::SimClassDef* bcls = InferClassDefOfExpr(*mem->base, sidx, fb);
          bcls != nullptr) {
        if (const auto mit = bcls->vtable.find(mem->member); mit != bcls->vtable.end()) {
          return ret_cls_of_sub(mit->second);
        }
        if (mem->member == "pop_front" || mem->member == "pop_back") {
          return bcls;
        }
      }
    }
  }
  return nullptr;
}

}  // namespace svpp::frontend::detail
