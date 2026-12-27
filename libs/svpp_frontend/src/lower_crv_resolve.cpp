/**
 * @file lower_crv_resolve.cpp
 * @brief Class-type inference for CRV expressions (`InferClassDefOfExpr`), with transitive typedef
 * resolution, `#(...)` base fallback, and package-signal type-name lookup.
 */
#include <algorithm>
#include <unordered_set>

#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

struct ResolvedCrvFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};
std::optional<ResolvedCrvFieldChain> ResolveCrvFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes);
std::pair<const lang::Expr*, std::vector<const lang::Expr*>> UnwindIndexExprChain(
    const lang::Expr& expr);
std::optional<std::pair<const lang::ResolvedStructField*, uint32_t>> LookupPackedStructTail(
    const lang::ResolvedType& rt, const std::vector<std::string>& rev_tail) noexcept;
std::pair<int64_t, int64_t> EffectivePackedBounds(const lang::ResolvedType& vt) noexcept;
lang::ResolvedType ResolvedTypeFromStructField(const lang::ResolvedStructField& sf);
std::optional<std::pair<uint32_t, uint32_t>> MapPackedBitIndex(const lang::ResolvedType& vt,
                                                               int64_t sv_idx) noexcept;
std::optional<std::pair<uint32_t, uint32_t>> MapPackedSliceBounds(const lang::ResolvedType& vt,
                                                                  lang::SliceKind kind, int64_t lv,
                                                                  int64_t rv) noexcept;
std::optional<std::pair<ir::ConstraintExprPtr, uint32_t>> BuildDynamicShift(
    const lang::ResolvedType& vt, ir::ConstraintExprPtr idx_e,
    std::optional<std::pair<lang::SliceKind, uint32_t>> slice_spec, SourceLoc loc);
std::optional<int64_t> CrvPureConstI64(const ir::ConstraintExprPtr& e) noexcept;
ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldSlice(ir::ConstraintExprPtr base, uint32_t msb, uint32_t lsb,
                                       SourceLoc loc);
ir::ConstraintExprPtr CrvFoldSafeOobSlice(ir::ConstraintExprPtr be, uint32_t base_w, int64_t emsb,
                                          int64_t elsb, lang::SliceKind kind, int64_t lv,
                                          int64_t rv, SourceLoc loc);
ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn);
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;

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
      if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        if (const auto* r = by_id(design_.signals[sig->Index()].class_id)) {
          return r;
        }
      }
      if (const auto* st = LookupScopeSignalType(*sidx, id->name); st != nullptr) {
        if (const auto* r = by_name(st->type_name)) {
          return r;
        }
      }
      if (const auto* art = LookupScopeArrayElemType(*sidx, id->name); art != nullptr) {
        if (const auto* r = by_name(art->type_name)) {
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

std::optional<lang::ResolvedType> Lowerer::ResolveCrvBasePackedType(
    const lang::Expr& base_ast, const ir::SimClassDef* target_cls, std::optional<size_t> sidx,
    const LocalFrameBuilder* fb) const {
  constexpr uint32_t kMaxCrvPackedWidth = 4096u;
  auto valid_packed = [&](const lang::ResolvedType& rt) -> std::optional<lang::ResolvedType> {
    if (!rt.is_packed || rt.width == 0u || rt.width > kMaxCrvPackedWidth) {
      return std::nullopt;
    }
    return rt;
  };
  auto resolve_field_rt =
      [&](const lang::Expr& e,
          const ResolvedCrvFieldChain& ch) -> std::optional<lang::ResolvedType> {
    const ir::SimClassDef* owner = target_cls;
    if (ch.dotted_name.find('.') != std::string::npos) {
      if (const auto* pm = std::get_if<lang::MemberExpr>(&e.node); pm && pm->base) {
        if (const auto pc = ResolveCrvFieldChain(*pm->base, target_cls, design_.classes);
            pc.has_value() && pc->leaf->class_id.IsValid() &&
            pc->leaf->class_id.Index() < design_.classes.size()) {
          owner = &design_.classes[pc->leaf->class_id.Index()];
        }
      }
    }
    if (owner != nullptr && owner->id.Index() < class_field_types_.size()) {
      if (const auto it = class_field_types_[owner->id.Index()].find(ch.leaf->name);
          it != class_field_types_[owner->id.Index()].end()) {
        return valid_packed(it->second);
      }
    }
    return std::nullopt;
  };

  // 1. Class field / nested sub-object field.
  if (const auto ch = ResolveCrvFieldChain(base_ast, target_cls, design_.classes);
      ch.has_value() && !ch->leaf->class_id.IsValid())
    if (auto rt = resolve_field_rt(base_ast, *ch))
      return rt;
  // 2. IndexExpr: unpacked array element (`arr[i]`) or 2D packed array outer element (`p[i]`).
  if (const auto* ix = std::get_if<lang::IndexExpr>(&base_ast.node); ix && ix->base) {
    auto [arr_base, idxs] = UnwindIndexExprChain(base_ast);
    if (arr_base != nullptr && !idxs.empty())
      if (const auto ch = ResolveCrvFieldChain(*arr_base, target_cls, design_.classes);
          ch.has_value() && !ch->leaf->class_id.IsValid() &&
          (ch->leaf->is_array || ch->leaf->hvl_kind == ir::HvlKind::kQueue ||
           ch->leaf->hvl_kind == ir::HvlKind::kDynArray) &&
          idxs.size() == std::max<size_t>(1u, ch->leaf->unpacked_dims.size()))
        if (auto rt = resolve_field_rt(*arr_base, *ch))
          return rt;
    if (auto outer_rt = ResolveCrvBasePackedType(*ix->base, target_cls, sidx, fb);
        outer_rt && outer_rt->packed_elem_width > 0u && outer_rt->packed_dims.size() == 2u) {
      lang::ResolvedType inner_rt;
      inner_rt.is_packed = true;
      inner_rt.width = outer_rt->packed_elem_width;
      inner_rt.msb = outer_rt->packed_dims[1].first;
      inner_rt.lsb = outer_rt->packed_dims[1].second;
      inner_rt.is_signed = (outer_rt->packed_elem_signed_mask & 1ULL) != 0u;
      inner_rt.packed_elem_signed_mask = outer_rt->packed_elem_signed_mask >> 1u;
      return valid_packed(inner_rt);
    }
  }
  // 3. Packed struct member chain (`pkt.hi` / `arr[i].hi`) and object-array member (`objs[i].f`).
  if (std::holds_alternative<lang::MemberExpr>(base_ast.node)) {
    std::vector<std::string> tail;
    const lang::Expr* cur = &base_ast;
    while (const auto* m = cur ? std::get_if<lang::MemberExpr>(&cur->node) : nullptr) {
      tail.push_back(m->member);
      cur = m->base.get();
      if (!cur)
        continue;
      if (auto root_rt = ResolveCrvBasePackedType(*cur, target_cls, sidx, fb))
        if (const auto sf = LookupPackedStructTail(*root_rt, tail); sf.has_value())
          return valid_packed(ResolvedTypeFromStructField(*sf->first));
      if (std::holds_alternative<lang::IndexExpr>(cur->node)) {
        auto [arr_base, idxs] = UnwindIndexExprChain(*cur);
        if (const auto ch = (arr_base && !idxs.empty())
                                ? ResolveCrvFieldChain(*arr_base, target_cls, design_.classes)
                                : std::nullopt;
            ch && ch->leaf->class_id.IsValid() &&
            ch->leaf->class_id.Index() < design_.classes.size()) {
          const ir::SimClassDef* ec = &design_.classes[ch->leaf->class_id.Index()];
          for (auto it = tail.rbegin(); it != tail.rend() && ec != nullptr; ++it) {
            const auto fit = ec->field_index.find(*it);
            if (fit == ec->field_index.end())
              break;
            const ir::ClassFieldMeta& fm = ec->fields[fit->second];
            if (std::next(it) == tail.rend()) {
              if (!fm.class_id.IsValid() && ec->id.Index() < class_field_types_.size())
                if (const auto tit = class_field_types_[ec->id.Index()].find(fm.name);
                    tit != class_field_types_[ec->id.Index()].end())
                  return valid_packed(tit->second);
            } else {
              ec = (fm.class_id.IsValid() && fm.class_id.Index() < design_.classes.size())
                       ? &design_.classes[fm.class_id.Index()]
                       : nullptr;
            }
          }
        }
      }
    }
  }
  // 4. Procedural local / static variable (`std::randomize(x) with { x[hi:lo] ... }`).
  if (const auto* id = std::get_if<lang::IdentExpr>(&base_ast.node);
      id && id->package_scope.empty() && id->scope_chain.empty()) {
    if (fb != nullptr) {
      if (const auto it = fb->type_by_name.find(id->name); it != fb->type_by_name.end())
        return valid_packed(it->second);
      if (const auto it = fb->static_types.find(id->name); it != fb->static_types.end())
        return valid_packed(it->second);
    }
    if (sidx.has_value()) {
      if (const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
          b.signal.has_value() && b.signal->Index() < design_.signals.size()) {
        const ir::SimSignal& sig = design_.signals[b.signal->Index()];
        if (sig.hvl_kind == ir::HvlKind::kNone) {
          if (b.type != nullptr)
            return valid_packed(*b.type);
          if (sig.width > 0u) {
            lang::ResolvedType rt;
            rt.is_packed = true;
            rt.width = sig.width;
            rt.msb = sig.msb;
            rt.lsb = sig.lsb;
            rt.is_signed = sig.is_signed;
            return valid_packed(rt);
          }
        }
      }
    }
  }
  return std::nullopt;
}

Result<ir::ConstraintExprPtr> Lowerer::LowerCrvPackedBitOrSlice(
    const lang::Expr& base_ast, ir::ConstraintExprPtr base_e,
    std::optional<lang::SliceKind> slice_kind, ir::ConstraintExprPtr idx_or_lhs,
    ir::ConstraintExprPtr rhs_opt, const ir::SimClassDef* target_cls, std::optional<size_t> sidx,
    const LocalFrameBuilder* fb, SourceLoc loc) const {
  constexpr int64_t kMaxSliceW = 4096;
  auto mk = [&](ir::ConstraintExprVariant v) {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = loc});
  };
  const std::optional<lang::ResolvedType> rt_opt =
      ResolveCrvBasePackedType(base_ast, target_cls, sidx, fb);
  const uint32_t base_w = rt_opt.has_value()
                              ? rt_opt->width
                              : std::max<uint32_t>(1u, InferConstraintExprWidth(*base_e));

  // Case 1: Bit-select (`base[idx]`).
  if (!slice_kind.has_value()) {
    const bool elem_signed = rt_opt.has_value() && ((rt_opt->packed_elem_signed_mask & 1ULL) != 0u);
    auto wrap_signed = [&](ir::ConstraintExprPtr e, uint32_t w) {
      return elem_signed ? CrvPureCastFor(std::move(e), w, true) : std::move(e);
    };
    if (const auto ci = CrvPureConstI64(idx_or_lhs); ci.has_value()) {
      if (rt_opt.has_value()) {
        if (const auto mapped = MapPackedBitIndex(*rt_opt, *ci)) {
          const uint32_t sw = mapped->first - mapped->second + 1u;
          return wrap_signed(
              CrvPureFoldSlice(std::move(base_e), mapped->first, mapped->second, loc), sw);
        }
        const uint32_t oob_w = (rt_opt->packed_elem_width > 0u && rt_opt->packed_dims.size() == 2u)
                                   ? rt_opt->packed_elem_width
                                   : 1u;
        return mk(ir::CConstExpr{Logic4::Zero(oob_w, elem_signed)});
      }
      if (*ci < 0 || *ci >= static_cast<int64_t>(base_w)) {
        return mk(ir::CConstExpr{Logic4::Zero(1u, false)});
      }
      const auto bit = static_cast<uint32_t>(*ci);
      return CrvPureFoldSlice(std::move(base_e), bit, bit, loc);
    }
    // Dynamic bit-select (`foreach` iterator or `rand` variable). Pass `idx_or_lhs` by copy so a
    // `std::nullopt` fallback never dereferences a moved-from pointer.
    if (rt_opt.has_value()) {
      if (auto dyn = BuildDynamicShift(*rt_opt, idx_or_lhs, std::nullopt, loc)) {
        return wrap_signed(CrvPureFoldSlice(CrvPureFoldB(ir::CBinaryOp::kShr, std::move(base_e),
                                                         std::move(dyn->first), loc),
                                            dyn->second - 1u, 0u, loc),
                           dyn->second);
      }
    }
    return CrvPureFoldSlice(
        CrvPureFoldB(ir::CBinaryOp::kShr, std::move(base_e), std::move(idx_or_lhs), loc), 0u, 0u,
        loc);
  }

  // Case 2: Part-select / indexed part-select (`base[lhs:rhs]`, `base[lhs +: rhs]`, `base[lhs -:
  // rhs]`).
  const lang::SliceKind kind = *slice_kind;
  const auto lv = CrvPureConstI64(idx_or_lhs);
  const auto rv = CrvPureConstI64(rhs_opt);
  if (lv.has_value() && rv.has_value()) {
    if (rt_opt.has_value()) {
      if (const auto mapped = MapPackedSliceBounds(*rt_opt, kind, *lv, *rv)) {
        return CrvPureFoldSlice(std::move(base_e), mapped->first, mapped->second, loc);
      }
    }
    const auto [emsb, elsb] = rt_opt.has_value()
                                  ? EffectivePackedBounds(*rt_opt)
                                  : std::make_pair(static_cast<int64_t>(base_w) - 1, int64_t{0});
    if (auto res = CrvFoldSafeOobSlice(std::move(base_e), base_w, emsb, elsb, kind, *lv, *rv, loc))
      return res;
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "part-select width out of range in constraint", loc));
  }

  // Dynamic indexed part-select (`base[k +: w]` / `base[k -: w]`). Pass `idx_or_lhs` by copy so a
  // `std::nullopt` fallback (e.g. `w > base_w`) never dereferences a moved-from pointer.
  if ((kind == lang::SliceKind::kIndexedPlus || kind == lang::SliceKind::kIndexedMinus) &&
      rv.has_value() && *rv > 0 && *rv <= kMaxSliceW) {
    const auto w = static_cast<uint32_t>(*rv);
    if (rt_opt.has_value()) {
      if (auto dyn = BuildDynamicShift(*rt_opt, idx_or_lhs, std::make_pair(kind, w), loc)) {
        return CrvPureFoldSlice(
            CrvPureFoldB(ir::CBinaryOp::kShr, std::move(base_e), std::move(dyn->first), loc),
            dyn->second - 1u, 0u, loc);
      }
    }
    ir::ConstraintExprPtr sh =
        (kind == lang::SliceKind::kIndexedPlus)
            ? std::move(idx_or_lhs)
            : CrvPureFoldB(
                  ir::CBinaryOp::kSub, std::move(idx_or_lhs),
                  mk(ir::CConstExpr{Logic4::FromI64(32u, static_cast<int64_t>(w - 1u), true)}),
                  loc);
    return CrvPureFoldSlice(
        CrvPureFoldB(ir::CBinaryOp::kShr, std::move(base_e), std::move(sh), loc), w - 1u, 0u, loc);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "non-constant part-select bounds in constraint", loc));
}

}  // namespace svpp::frontend::detail
