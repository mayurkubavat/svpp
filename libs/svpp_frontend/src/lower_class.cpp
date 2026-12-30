/**
 * @file lower_class.cpp
 * @brief Pass 0 OOP class registration, default parameter binding, enum registration, and HVL
 * classification.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds);

using BareTypeCallback = void (*)(void* ctx, std::string_view type_name, std::string_view pkg_qual,
                                  const lang::ElaboratedInstance* inst, const std::string& pkg_name,
                                  SourceLoc primary_base_cls_loc);
void CollectBareClassTypeRefs(const lang::ElaboratedDesign& elab,
                              std::span<const lang::ModuleItem> unit_items, void* ctx,
                              BareTypeCallback on_type);

void Lowerer::CollectNestedClasses(const lang::ClassDecl& cls, std::string_view prefix,
                                   const lang::ElaboratedInstance* owner_inst,
                                   const std::string& pkg_name, uint32_t depth) {
  if (depth >= 32u)
    return;
  const std::string cur_pfx = prefix.empty() ? cls.name : (std::string(prefix) + "::" + cls.name);
  for (const lang::ClassDecl& nested : cls.nested_classes) {
    class_decls_.push_back(CollectedClass{.decl = &nested,
                                          .owner_inst = owner_inst,
                                          .pkg_name = pkg_name,
                                          .qualified_name = cur_pfx + "::" + nested.name,
                                          .enclosing_decl = &cls});
    if (!pkg_name.empty())
      class_decl_pkg_.emplace(&nested, pkg_name);
    CollectNestedClasses(nested, cur_pfx, owner_inst, pkg_name, depth + 1u);
  }
}

void Lowerer::CollectClassesFromInstance(const lang::ElaboratedInstance& inst) {
  for (const lang::ClassDecl* cls : inst.Classes()) {
    class_decls_.push_back(CollectedClass{.decl = cls, .owner_inst = &inst, .pkg_name = {}});
    if (cls != nullptr)
      CollectNestedClasses(*cls, {}, &inst, {});
  }
  for (const lang::ElaboratedInstance& child : inst.children)
    CollectClassesFromInstance(child);
}

void Lowerer::RegisterAllClassDefinitions() {
  std::unordered_set<const lang::ClassDecl*> unit_nested_decls;
  auto mark_nested = [&](auto&& self, const lang::ClassDecl& c, uint32_t d) -> void {
    if (d >= 32u)
      return;
    for (const lang::ClassDecl& nc : c.nested_classes) {
      unit_nested_decls.insert(&nc);
      self(self, nc, d + 1u);
    }
  };
  for (const auto& [cname, cls] : elab_.unit_classes) {
    (void)cname;
    if (cls != nullptr)
      mark_nested(mark_nested, *cls, 0u);
  }
  for (const auto& [cname, cls] : elab_.unit_classes) {
    if (cls == nullptr || cname.find("::") != std::string::npos || unit_nested_decls.contains(cls))
      continue;
    class_decls_.push_back(CollectedClass{.decl = cls, .owner_inst = nullptr, .pkg_name = {}});
    CollectNestedClasses(*cls, {}, nullptr, {});
  }
  for (const auto& [pname, pdecl] : elab_.packages)
    for (const lang::ModuleItem& item : pdecl->items)
      if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node); cls != nullptr) {
        class_decls_.push_back(
            CollectedClass{.decl = cls, .owner_inst = nullptr, .pkg_name = pname});
        class_decl_pkg_.emplace(cls, pname);
        CollectNestedClasses(*cls, {}, nullptr, pname);
      }
  for (const lang::ElaboratedInstance& root : elab_.roots)
    CollectClassesFromInstance(root);

  // 1. Allocate dense ClassId for every base class and parameterized specialization.
  //    Pre-count non-instance local names so colliding package classes get qualified names.
  std::unordered_map<std::string, uint32_t> non_inst_name_counts;
  for (const CollectedClass& cc : class_decls_)
    if (cc.owner_inst == nullptr && cc.decl != nullptr)
      ++non_inst_name_counts[cc.qualified_name.empty() ? cc.decl->name : cc.qualified_name];
  std::vector<std::pair<const CollectedClass*, ClassId>> nested_aliases;
  std::vector<std::pair<ClassId, const CollectedClass*>> registered_cc;
  for (const CollectedClass& cc : class_decls_) {
    const lang::ClassDecl* cls = cc.decl;
    const std::string& local_name = cc.qualified_name.empty() ? cls->name : cc.qualified_name;
    const bool collides = (cc.owner_inst == nullptr) && (non_inst_name_counts[local_name] > 1u);
    const std::string canonical =
        (cc.owner_inst != nullptr)
            ? (cc.owner_inst->full_path + "::" + local_name)
            : (collides ? (!cc.pkg_name.empty() ? (cc.pkg_name + "::" + local_name)
                                                : ("$unit::" + local_name))
                        : local_name);
    if (design_.class_by_name.contains(canonical))
      continue;
    const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
    design_.classes.push_back(ir::SimClassDef{.id = cid,
                                              .name = canonical,
                                              .is_virtual = cls->is_virtual,
                                              .is_interface_class = cls->is_interface_class,
                                              .base_class = ClassId::Invalid()});
    design_.class_by_name.emplace(canonical, cid);
    if (cc.owner_inst != nullptr) {
      inst_local_classes_[cc.owner_inst].emplace(local_name, cid);
      if (!non_inst_name_counts.contains(local_name))
        design_.class_by_name.try_emplace(local_name, cid);
    } else if (!cc.pkg_name.empty()) {
      pkg_classes_[cc.pkg_name].emplace(local_name, cid);
      design_.class_by_name.emplace(cc.pkg_name + "::" + local_name, cid);
    } else {
      unit_classes_by_name_.emplace(local_name, cid);
      design_.class_by_name.emplace("$unit::" + local_name, cid);
    }
    if (!cc.qualified_name.empty())
      nested_aliases.emplace_back(&cc, cid);
    class_ast_by_id_.push_back(cls);
    class_pkg_by_id_.push_back(cc.pkg_name);
    class_owner_inst_by_id_.push_back(cc.owner_inst);
    enclosing_class_by_id_.push_back(ClassId::Invalid());
    class_param_envs_.emplace_back();
    registered_cc.emplace_back(cid, &cc);
  }
  for (const auto& [cid, cc] : registered_cc) {
    if (cc->enclosing_decl == nullptr)
      continue;
    for (const auto& [cand_id, cand_cc] : registered_cc)
      if (cand_cc->decl == cc->enclosing_decl && cand_cc->owner_inst == cc->owner_inst &&
          cand_cc->pkg_name == cc->pkg_name) {
        enclosing_class_by_id_[cid.Index()] = cand_id;
        break;
      }
  }
  std::unordered_map<std::string, uint32_t> nested_bare_counts;
  for (const auto& [cc, cid] : nested_aliases) {
    (void)cid;
    if (cc->owner_inst == nullptr)
      ++nested_bare_counts[cc->decl->name];
  }
  for (const auto& [cc, cid] : nested_aliases) {
    if (cc->owner_inst != nullptr)
      inst_local_classes_[cc->owner_inst].try_emplace(cc->decl->name, cid);
    else if (!cc->pkg_name.empty())
      pkg_classes_[cc->pkg_name].try_emplace(cc->decl->name, cid);
    else
      unit_classes_by_name_.try_emplace(cc->decl->name, cid);
    if (!non_inst_name_counts.contains(cc->decl->name) && nested_bare_counts[cc->decl->name] <= 1u)
      design_.class_by_name.try_emplace(cc->decl->name, cid);
  }
  std::unordered_set<std::string_view> default_param_cls_names;
  for (const auto& [cid, cc] : registered_cc) {
    BindDefaultClassParams(cid, *cc->decl);
    if (!cc->decl->params.empty() && AllClassParamsHaveDefaults(*cc->decl)) {
      default_param_cls_names.insert(cc->decl->name);
      if (!cc->qualified_name.empty())
        default_param_cls_names.insert(cc->qualified_name);
    }
  }

  // 1b. Instantiate all parameterized class specializations (`Box #(int, 8)`), sorted by
  //     specialization nesting depth so inner types (`uvm_tlm_if#(T,P)`) canonicalize before
  //     outer wrappers (`uvm_port_base#(uvm_tlm_if#(T,P))`).
  std::vector<const std::pair<const std::string, lang::ClassSpecialization>*> sorted_specs;
  sorted_specs.reserve(elab_.class_specializations.size());
  for (const auto& kv : elab_.class_specializations)
    sorted_specs.push_back(&kv);
  auto spec_depth = [](std::string_view s) {
    size_t d = 0;
    for (size_t pos = 0; (pos = s.find("#(", pos)) != std::string_view::npos; pos += 2u)
      ++d;
    return d;
  };
  std::ranges::sort(sorted_specs, [&](const auto* a, const auto* b) {
    const size_t da = spec_depth(a->first), db = spec_depth(b->first);
    return (da != db) ? (da < db) : (a->first < b->first);
  });
  // Filter spurious elaborator specs caused by svlang dropping `pkg::` on `extends pkg::Base`.
  std::unordered_set<std::string> poisoned_specs;
  if (!class_base_pkg_by_loc_.empty()) {
    for (const CollectedClass& cc : class_decls_) {
      if (cc.decl == nullptr || cc.decl->base_name.empty())
        continue;
      const auto bpit = class_base_pkg_by_loc_.find(
          {cc.decl->loc.file, cc.decl->loc.line, cc.decl->loc.column});
      const std::string_view self_pkg =
          cc.pkg_name.empty() ? "$unit" : std::string_view(cc.pkg_name);
      if (bpit == class_base_pkg_by_loc_.end() || bpit->second == self_pkg)
        continue;
      const ScopedPkgCtx pg(current_pkg_ctx_, cc.pkg_name);
      const ScopedTempInstScope ig(scopes_, scope_by_elab_, inst_local_classes_, cc.owner_inst);
      const auto scid = LookupClassByName(cc.decl->base_name, ig.sidx);
      if (!scid.has_value() || !IsUnspecializedTemplate(*scid))
        continue;
      const lang::ClassDecl* scls = class_ast_by_id_[scid->Index()];
      const std::string& sname = design_.classes[scid->Index()].name;
      if (cc.decl->base_param_args.empty() && scls != nullptr && AllClassParamsHaveDefaults(*scls))
        poisoned_specs.insert(
            FormatCanonicalClassSpecName(sname, *scls, class_param_envs_[scid->Index()]));
      else if (!cc.decl->base_param_args.empty())
        poisoned_specs.insert(
            ResolveClassSpecMangledName(sname, cc.decl->base_param_args, ig.sidx));
    }
  }
  for (const auto* kv : sorted_specs)
    if (!poisoned_specs.contains(kv->first))
      InstantiateClassSpecialization(kv->first, kv->second);
  DiscoverInstanceClassSpecs();
  if (!default_param_cls_names.empty()) {
    struct BareCtx {
      Lowerer* self;
      const std::unordered_set<std::string_view>* names;
    } bctx{.self = this, .names = &default_param_cls_names};
    auto on_bare = [](void* raw_ctx, std::string_view tname, std::string_view pkg_q,
                      const lang::ElaboratedInstance* inst, const std::string& pkg_ctx,
                      SourceLoc base_loc) {
      auto* c = static_cast<BareCtx*>(raw_ctx);
      if (!c->names->contains(tname) && !c->names->contains(c->self->StripPkgPrefix(tname)))
        return;
      if (pkg_q.empty() && base_loc.line != 0u)
        if (const auto bpit = c->self->class_base_pkg_by_loc_.find(
                {base_loc.file, base_loc.line, base_loc.column});
            bpit != c->self->class_base_pkg_by_loc_.end())
          pkg_q = bpit->second;
      const ScopedPkgCtx pg(c->self->current_pkg_ctx_, pkg_ctx);
      const ScopedTempInstScope ig(c->self->scopes_, c->self->scope_by_elab_,
                                   c->self->inst_local_classes_, inst);
      const bool is_pkg_q = pkg_q.empty() || pkg_q == "$unit" ||
                            c->self->elab_.packages.contains(std::string(pkg_q));
      const std::string qn =
          is_pkg_q ? std::string{} : (std::string(pkg_q) + "::" + std::string(tname));
      const auto cid = is_pkg_q ? c->self->LookupClassByName(tname, ig.sidx, pkg_q)
                                : c->self->LookupClassByName(qn, ig.sidx);
      if (!cid.has_value() || !c->self->IsUnspecializedTemplate(*cid))
        return;
      const lang::ClassDecl* cls = c->self->class_ast_by_id_[cid->Index()];
      if (cls == nullptr || !AllClassParamsHaveDefaults(*cls))
        return;
      const std::string bname = c->self->design_.classes[cid->Index()].name;
      lang::ClassSpecialization spec;
      spec.base_class_name = bname;
      c->self->InstantiateClassSpecialization(
          c->self->FormatCanonicalClassSpecName(bname, *cls,
                                                c->self->class_param_envs_[cid->Index()]),
          spec);
    };
    CollectBareClassTypeRefs(elab_, unit_items_, &bctx, on_bare);
  }

  // 1c. Populate class-local parameters and class-body typedefs to a fixpoint.
  auto class_env_fingerprint = [&]() -> std::pair<size_t, size_t> {
    size_t n = design_.classes.size();
    size_t h = n;
    const std::hash<std::string> sh;
    for (const ClassParamEnv& env : class_param_envs_) {
      const size_t cnt = env.val_params.size() + env.real_params.size() + env.str_params.size() +
                         env.array_params.size() + env.aggregate_params.size() +
                         env.typedefs.size() + env.type_params.size();
      n += cnt, h = h * 1315423911u + cnt;
      for (const auto& [_, v] : env.val_params) {
        const size_t vh = (v.Width() > 64u)
                              ? sh(v.FormatCompactSv())
                              : static_cast<size_t>(v.Resize(64, v.IsSigned()).ToU64().value_or(0));
        h ^= (static_cast<size_t>(v.Width()) * 2654435761u) ^ vh;
      }
      for (const auto& [k, av] : env.aggregate_params)
        if (av != nullptr)
          h ^= (sh(k) * 2654435761u) ^ sh(lang::FormatAggregateMangled(*av));
      for (const auto& [_, rv] : env.real_params)
        h ^= std::bit_cast<uint64_t>(rv) * 11400714819323198485ULL;
      for (const auto& [_, sv] : env.str_params)
        h ^= sh(sv) * 2654435761u;
      for (const auto* tm : {&env.typedefs, &env.type_params})
        for (const auto& [_, rt] : *tm)
          h ^= (static_cast<size_t>(rt.width) * 2246822519u) ^ static_cast<size_t>(rt.kind) ^
               (sh(rt.type_name) * 11400714819323198485ULL);
    }
    return {n, h};
  };
  for (int pass = 0; pass < 16; ++pass) {
    const auto before = class_env_fingerprint();
    for (size_t i = 0; i < design_.classes.size(); ++i)
      PopulateClassLocalParamsAndTypedefs(design_.classes[i].id, *class_ast_by_id_[i]);
    if (class_env_fingerprint() == before)
      break;
  }

  // 2. Link base classes (parameterized bases & mixins) and flatten inherited fields.
  auto link_base_classes = [&](size_t first_new_idx) -> bool {
    bool changed = false;
    for (size_t i = 0u; i < design_.classes.size(); ++i) {
      const lang::ClassDecl* cls = class_ast_by_id_[i];
      if (i < first_new_idx) {
        const bool concrete = !IsUnspecializedTemplate(design_.classes[i].id);
        const bool retry_base =
            !cls->base_name.empty() &&
            (!design_.classes[i].base_class.IsValid() ||
             (concrete && IsUnspecializedTemplate(design_.classes[i].base_class)));
        const auto& ifaces = design_.classes[i].implemented_interfaces;
        const bool retry_ifaces =
            ifaces.size() < cls->extra_bases.size() + cls->implements_list.size() ||
            (concrete && std::ranges::any_of(
                             ifaces, [&](ClassId iid) { return IsUnspecializedTemplate(iid); }));
        if (!retry_base && !retry_ifaces)
          continue;
      }
      const ScopedClassCtx cls_guard(current_class_, design_.classes[i].id);
      const ScopedPkgCtx pkg_guard(
          current_pkg_ctx_, (i < class_pkg_by_id_.size()) ? class_pkg_by_id_[i] : std::string{});
      const lang::ElaboratedInstance* owner_inst =
          (i < class_owner_inst_by_id_.size()) ? class_owner_inst_by_id_[i] : nullptr;
      const ScopedTempInstScope inst_guard(scopes_, scope_by_elab_, inst_local_classes_,
                                           owner_inst);
      ClassId base_id = ClassId::Invalid();
      if (!cls->base_name.empty()) {
        if (cls->base_param_args.empty()) {
          base_id = ResolveClassBaseRef(
              lang::ClassBaseRef{.name = cls->base_name, .param_args = {}, .loc = cls->loc},
              inst_guard.sidx);
        } else {
          const bool concrete = !IsUnspecializedTemplate(design_.classes[i].id);
          const ResolvedBaseTypedef r =
              ResolveTypedefChainForBase(design_.classes[i].id, cls->base_name, inst_guard.sidx);
          base_id = ResolveOrInstantiateClassSpec(r.base_name, cls->base_param_args,
                                                  inst_guard.sidx, concrete);
          if (!base_id.IsValid() && !concrete)
            base_id = LookupClassByName(r.base_name, inst_guard.sidx).value_or(ClassId::Invalid());
        }
      }
      if (base_id != design_.classes[i].base_class)
        design_.classes[i].base_class = base_id, changed = true;
      const auto prev_ifaces = design_.classes[i].implemented_interfaces;
      design_.classes[i].implemented_interfaces.clear();
      for (const auto* bl : {&cls->extra_bases, &cls->implements_list})
        for (const lang::ClassBaseRef& br : *bl)
          if (const ClassId bid = ResolveClassBaseRef(br, inst_guard.sidx); bid.IsValid())
            design_.classes[i].implemented_interfaces.push_back(bid);
      if (design_.classes[i].implemented_interfaces != prev_ifaces)
        changed = true;
    }
    return changed;
  };
  bool prev_relinked = link_base_classes(0u);
  for (int pass = 0; pass < 16; ++pass) {
    const auto before = class_env_fingerprint();
    const size_t prev_classes = design_.classes.size();
    for (size_t i = 0; i < design_.classes.size(); ++i)
      PopulateClassLocalParamsAndTypedefs(design_.classes[i].id, *class_ast_by_id_[i]);
    const bool env_changed =
        (design_.classes.size() != prev_classes) || (class_env_fingerprint() != before);
    const bool relinked = link_base_classes((env_changed || prev_relinked) ? 0u : prev_classes);
    prev_relinked = relinked;
    if (!relinked && !env_changed)
      break;
  }
  auto canon_base_cid = [&](ClassId cid, ClassId self_id) -> ClassId {
    if (cid.IsValid() && IsUnspecializedTemplate(cid)) {
      if (const auto it = design_.class_by_name.find(design_.classes[cid.Index()].name);
          it != design_.class_by_name.end() && it->second != cid && it->second != self_id)
        return it->second;
    }
    return cid;
  };
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    const ClassId self_id = design_.classes[i].id;
    if (!IsUnspecializedTemplate(self_id)) {
      design_.classes[i].base_class = canon_base_cid(design_.classes[i].base_class, self_id);
      for (ClassId& iid : design_.classes[i].implemented_interfaces)
        iid = canon_base_cid(iid, self_id);
    }
  }
  // 2a. Pre-register every class's own static fields first so base-class SignalIds are
  // order-independent regardless of class registration order (IEEE 1800-2023 §8.9 / §8.14).
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    const lang::ClassDecl* cls = class_ast_by_id_[i];
    const ScopedClassCtx cls_guard(current_class_, design_.classes[i].id);
    const ScopedPkgCtx pkg_guard(
        current_pkg_ctx_, (i < class_pkg_by_id_.size()) ? class_pkg_by_id_[i] : std::string{});
    for (const lang::VarDecl& f : cls->fields)
      if (f.is_static)
        RegisterClassStaticField(design_.classes[i], f);
  }
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    // Collect inheritance chain root -> derived.
    std::vector<size_t> chain;
    size_t cur = i;
    for (size_t guard = 0; guard < 32; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid())
        break;
      cur = design_.classes[cur].base_class.Index();
    }
    // Inherit static fields nearest-base-first (derived -> parent -> grandparent) so intermediate
    // shadowing wins over distant ancestors, while derived's own static fields stay untouched.
    ir::SimClassDef& def = design_.classes[i];
    for (size_t ci : chain) {
      if (ci == i)
        continue;
      for (const auto& [sname, ssid] : design_.classes[ci].static_fields) {
        if (def.static_fields.contains(sname))
          continue;
        def.static_fields.emplace(sname, ssid);
        if (const auto sfait = design_.classes[ci].static_field_access.find(sname);
            sfait != design_.classes[ci].static_field_access.end())
          def.static_field_access.emplace(sname, sfait->second);
        if (ci < class_field_types_.size())
          if (const auto cft_it = class_field_types_[ci].find(sname);
              cft_it != class_field_types_[ci].end()) {
            if (def.id.Index() >= class_field_types_.size())
              class_field_types_.resize(design_.classes.size());
            class_field_types_[def.id.Index()].try_emplace(sname, cft_it->second);
          }
      }
    }
    std::ranges::reverse(chain);
    for (size_t ci : chain) {
      const lang::ClassDecl* cls_decl = class_ast_by_id_[ci];
      // Resolve fields in the defining class's parameter/package/instance environment.
      const ScopedClassCtx cls_guard(current_class_, design_.classes[ci].id);
      const ScopedPkgCtx pkg_guard(
          current_pkg_ctx_, (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{});
      const lang::ElaboratedInstance* owner_inst =
          (ci < class_owner_inst_by_id_.size()) ? class_owner_inst_by_id_[ci] : nullptr;
      const ScopedTempInstScope inst_guard(scopes_, scope_by_elab_, inst_local_classes_,
                                           owner_inst);
      std::optional<size_t> owner_sidx{0u};
      if (inst_guard.sidx.has_value())
        owner_sidx = *inst_guard.sidx;
      else
        owner_sidx.reset();
      const size_t eval_sidx = owner_sidx.value_or(scopes_.size());
      for (const lang::VarDecl& f : cls_decl->fields) {
        if (f.is_static)
          continue;
        lang::ResolvedType frt = ResolveAstTypeQuick(f.type, owner_sidx);
        if (frt.struct_fields.empty() && f.type.kind == lang::BaseTypeKind::kNamed &&
            owner_inst != nullptr)
          if (const auto* td = owner_inst->FindTypedef(f.type.type_name); td != nullptr) {
            frt = *td;
            ApplyPackedDims(frt, f.type, owner_sidx);
          }
        if ((frt.struct_fields.empty() || !frt.is_tagged_union) &&
            (f.type.kind == lang::BaseTypeKind::kNamed ||
             f.type.kind == lang::BaseTypeKind::kUnionTagged ||
             f.type.kind == lang::BaseTypeKind::kStructPacked)) {
          const lang::ResolvedType full_rt = ResolveDataTypeFull(f.type, owner_sidx);
          if (full_rt.is_tagged_union ||
              (frt.struct_fields.empty() && !full_rt.struct_fields.empty()))
            frt = full_rt;
        }
        NormalizeUnpackedStructLayout(frt);
        auto uinfo = ResolveClassFieldUnpackedDims(f, frt, owner_sidx, eval_sidx);
        const auto* td_ud = LookupTypedefUnpackedDims(f.type, owner_sidx);
        for (size_t d = 0u; d < uinfo.fm_udims.size(); ++d) {
          auto& cfd = uinfo.fm_udims[d];
          if (cfd.kind != ir::HvlKind::kAssocArray || cfd.key_is_string || cfd.key_width != 0u)
            continue;
          lang::RangeDim tmp_dim;
          const lang::RangeDim* adim = nullptr;
          if (d < f.unpacked_dims.size())
            adim = &f.unpacked_dims[d];
          else if (td_ud != nullptr && d - f.unpacked_dims.size() < td_ud->size())
            adim = &(*td_ud)[d - f.unpacked_dims.size()];
          else if (d < uinfo.resolved_udims.size()) {
            tmp_dim.kind = lang::RangeDim::Kind::kAssociative;
            tmp_dim.assoc_key_type = uinfo.resolved_udims[d].assoc_key_type;
            adim = &tmp_dim;
          }
          if (adim != nullptr)
            if (const auto aki = TryResolveAssocKeyDim(*adim, owner_sidx))
              cfd.key_width = aki->key_width, cfd.key_signed = aki->key_signed;
        }
        const ir::HvlKind hk = uinfo.hk;
        const bool is_array = uinfo.is_array;
        const uint32_t key_w = !uinfo.fm_udims.empty() ? uinfo.fm_udims[0].key_width : 0u;
        const bool key_sg = !uinfo.fm_udims.empty() ? uinfo.fm_udims[0].key_signed : true;
        std::vector<ir::ClassFieldDim> fm_udims = std::move(uinfo.fm_udims);
        ClassId fcid = ClassId::Invalid();
        if (hk == ir::HvlKind::kClassObject ||
            ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
              hk == ir::HvlKind::kAssocArray) &&
             frt.kind == lang::BaseTypeKind::kNamed))
          if (const auto fit = LookupClassByName(frt.type_name, owner_sidx))
            fcid = *fit;
        const ir::RandQualifier rqual = (f.rand_qual == lang::AstRandQual::kRand)
                                            ? ir::RandQualifier::kRand
                                            : ((f.rand_qual == lang::AstRandQual::kRandc)
                                                   ? ir::RandQualifier::kRandc
                                                   : ir::RandQualifier::kNone);
        Logic4 f_init = (is_array || hk != ir::HvlKind::kNone)
                            ? Logic4::Zero(64, false)
                            : ComputeStructDefaultInit(&f.type, frt, owner_sidx, f.name);
        std::string f_init_str;
        bool f_init_new = false;
        if (f.init != nullptr) {
          if (const auto* ne = std::get_if<lang::NewExpr>(&f.init->node)) {
            f_init_new = true;
            if ((hk == ir::HvlKind::kSemaphore || hk == ir::HvlKind::kMailbox) &&
                !ne->args.empty() && ne->args[0] != nullptr)
              if (auto cv = EvalStaticLogic(*ne->args[0], eval_sidx))
                f_init = cv->Resize(64, true);
          } else if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&f.init->node))
            f_init_str = sl->value;
          else if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&f.init->node);
                   rl != nullptr && frt.kind == lang::BaseTypeKind::kReal)
            f_init = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
          else if (hk == ir::HvlKind::kNone)
            if (auto cv = EvalStaticLogic(*f.init, eval_sidx))
              f_init = cv->Resize(frt.width, frt.is_signed);
        }
        const auto fidx = static_cast<uint32_t>(def.fields.size());
        def.field_index.insert_or_assign(f.name, fidx);
        if (!frt.struct_fields.empty() || !frt.packed_dims.empty() || frt.width > 1u ||
            frt.kind == lang::BaseTypeKind::kString || frt.msb != 0 || frt.lsb != 0) {
          if (def.id.Index() >= class_field_types_.size())
            class_field_types_.resize(design_.classes.size());
          class_field_types_[def.id.Index()].insert_or_assign(f.name, frt);
        } else if (def.id.Index() < class_field_types_.size())
          class_field_types_[def.id.Index()].erase(f.name);
        const std::optional<uint32_t> feid =
            (!is_array && hk == ir::HvlKind::kNone) ? RegisterEnumType(frt) : std::nullopt;
        std::vector<uint32_t> embedded_offs;
        std::vector<ir::HvlKind> embedded_kinds;
        CollectStructHandleOffsets(&f.type, frt, owner_sidx, f.name, embedded_offs);
        AlignStructHandleKinds(frt.struct_fields, embedded_offs, embedded_kinds);
        const ir::HvlKind leaf_hk = ClassifyHvlKind(frt, {}, owner_sidx);
        std::optional<uint32_t> fcgid;
        if (leaf_hk == ir::HvlKind::kCovergroup)
          if (const auto git = design_.covergroup_by_name.find(frt.type_name);
              git != design_.covergroup_by_name.end())
            fcgid = git->second;
        auto elem_kind = LookupInnerElemHvlKind(f.type, f.unpacked_dims, owner_sidx);
        if (elem_kind == ir::HvlKind::kNone && fm_udims.size() >= 2u)
          elem_kind = fm_udims[1].kind;
        const bool sh_elem = (fm_udims.size() == 1u && IsScalarHandleHvlKind(leaf_hk));
        if (elem_kind == ir::HvlKind::kNone && sh_elem)
          elem_kind = leaf_hk;
        auto is_atom = [](const lang::ResolvedType& r) noexcept {
          using K = lang::BaseTypeKind;
          return r.kind == K::kByte || r.kind == K::kShortint || r.kind == K::kInt ||
                 r.kind == K::kLongint || r.kind == K::kInteger || r.kind == K::kTime ||
                 r.kind == K::kReal || r.kind == K::kString || r.kind == K::kChandle ||
                 r.kind == K::kEvent || r.kind == K::kVirtualInterface || r.kind == K::kVoid ||
                 (r.kind == K::kNamed && !r.is_packed && r.struct_fields.empty());
        };
        const uint32_t packed_dim_count =
            !frt.packed_dims.empty()
                ? static_cast<uint32_t>(frt.packed_dims.size())
                : ((!is_atom(frt) && (frt.width > 1u || frt.msb != 0 || frt.lsb != 0)) ? 1u : 0u);
        const bool has_udims = !fm_udims.empty();
        def.fields.push_back(ir::ClassFieldMeta{
            .name = f.name,
            .field_index = fidx,
            .width = (is_array || hk != ir::HvlKind::kNone) ? 64u : frt.width,
            .is_signed = (is_array || hk != ir::HvlKind::kNone) ? false : frt.is_signed,
            .four_state = frt.four_state,
            .is_real =
                (frt.kind == lang::BaseTypeKind::kReal) && !is_array && hk == ir::HvlKind::kNone,
            .hvl_kind = hk,
            .class_id = fcid,
            .enum_id = feid,
            .covergroup_id = fcgid,
            .rand_qual = rqual,
            .is_array = is_array,
            .is_dynamic_array = uinfo.is_dyn_array,
            .queue_capacity = has_udims ? fm_udims[0].queue_capacity : 0u,
            .elem_queue_capacity = (fm_udims.size() >= 2u)
                                       ? fm_udims[1].queue_capacity
                                       : InnerQueueCapacity(f.type, f.unpacked_dims, owner_sidx),
            .fixed_array_size = uinfo.fixed_arr_sz,
            .fixed_array_lo = uinfo.fixed_arr_lo,
            .fixed_array_descending = uinfo.fixed_arr_desc,
            .elem_width = sh_elem ? 64u : frt.width,
            .elem_signed = !sh_elem && frt.is_signed,
            .hvl_key_is_string = uinfo.key_is_str,
            .hvl_key_width = key_w,
            .hvl_key_signed = key_sg,
            .hvl_key_class_id = uinfo.key_cid,
            .hvl_key_enum_id = uinfo.key_eid,
            .hvl_elem_is_string = (frt.kind == lang::BaseTypeKind::kString),
            .hvl_elem_kind = elem_kind,
            .is_local = f.is_local,
            .is_protected = f.is_protected,
            .is_const = f.is_const,
            .has_const_init = f.is_const && (f.init != nullptr),
            .owner_class = design_.classes[ci].id,
            .init_val = std::move(f_init),
            .init_str = std::move(f_init_str),
            .init_new = f_init_new,
            .embedded_handle_offsets = std::move(embedded_offs),
            .embedded_handle_kinds = std::move(embedded_kinds),
            .unpacked_dims = std::move(fm_udims),
            .packed_dim_count = packed_dim_count,
            .elem_msb = frt.msb,
            .elem_lsb = frt.lsb,
            .hvl_elem_is_real = (frt.kind == lang::BaseTypeKind::kReal) && has_udims,
            .hvl_elem_is_handle =
                has_udims && IsGcTracedHvlKind(leaf_hk) && leaf_hk != ir::HvlKind::kString,
        });
      }
    }
  }
}

void Lowerer::PropagateInterfaceVirtualFlags(size_t ci, std::vector<size_t>& chain) {
  ir::SimClassDef& cdef = design_.classes[ci];
  std::vector<size_t> iface_stack;
  for (size_t anc : chain)
    for (const ClassId iid : design_.classes[anc].implemented_interfaces)
      if (iid.IsValid() && iid.Index() < design_.classes.size())
        iface_stack.push_back(iid.Index());
  std::unordered_set<size_t> visited;
  while (!iface_stack.empty()) {
    const size_t ii = iface_stack.back();
    iface_stack.pop_back();
    if (!visited.insert(ii).second || ii >= class_ast_by_id_.size())
      continue;
    if (const lang::ClassDecl* idecl = class_ast_by_id_[ii]; idecl != nullptr)
      for (const lang::SubprogramDecl& m : idecl->methods)
        if (m.name != "new")
          if (const auto ait = cdef.method_access.find(m.name); ait != cdef.method_access.end())
            ait->second.is_virtual = true;
    if (design_.classes[ii].base_class.IsValid())
      iface_stack.push_back(design_.classes[ii].base_class.Index());
    for (const ClassId sub_iid : design_.classes[ii].implemented_interfaces)
      if (sub_iid.IsValid() && sub_iid.Index() < design_.classes.size())
        iface_stack.push_back(sub_iid.Index());
  }
}

Status Lowerer::CheckFieldAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                                 SourceLoc loc) const {
  if (const auto fit = cdef.field_index.find(std::string(field_name));
      fit != cdef.field_index.end()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    return CheckMemberVisibility(
        field_name,
        {.is_local = fm.is_local, .is_protected = fm.is_protected, .owner_class = fm.owner_class},
        loc);
  }
  if (const auto sit = cdef.static_field_access.find(std::string(field_name));
      sit != cdef.static_field_access.end())
    return CheckMemberVisibility(field_name, sit->second, loc);
  return OkStatus();
}

Status Lowerer::CheckMethodAccess(const ir::SimClassDef& cdef, std::string_view method_name,
                                  SourceLoc loc) const {
  if (const auto mit = cdef.method_access.find(std::string(method_name));
      mit != cdef.method_access.end())
    return CheckMemberVisibility(method_name, mit->second, loc);
  if (const auto smit = cdef.static_method_access.find(std::string(method_name));
      smit != cdef.static_method_access.end())
    return CheckMemberVisibility(method_name, smit->second, loc);
  return OkStatus();
}

// `RegisterEnumType` and `ClassifyHvlKind` are implemented in `lower_class_lookup.cpp`.

uint32_t Lowerer::AddLocalSlot(LocalFrameBuilder& fb, std::string name,
                               const lang::ResolvedType& rt, Logic4 init,
                               const std::vector<lang::RangeDim>& unpacked_dims,
                               std::optional<size_t> sidx) {
  const ir::HvlKind leaf_hk = ClassifyHvlKind(rt, {}, sidx);
  ir::HvlKind hk = leaf_hk;
  bool key_is_str = false, key_sg = true, fixed_arr_desc = false;
  uint32_t key_w = 0u, fixed_arr_sz = 0u;
  int64_t fixed_arr_lo = 0;
  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  const bool elem_is_str = (rt.kind == lang::BaseTypeKind::kString);
  if (!unpacked_dims.empty()) {
    const lang::RangeDim& ud = unpacked_dims[0];
    if (ud.kind == lang::RangeDim::Kind::kQueue)
      hk = ir::HvlKind::kQueue;
    else if (ud.kind == lang::RangeDim::Kind::kDynamic)
      hk = ir::HvlKind::kDynArray;
    else if (const auto aki = TryResolveAssocKeyDim(ud, sidx); aki.has_value()) {
      hk = ir::HvlKind::kAssocArray;
      key_is_str = aki->is_string;
      key_w = aki->key_width, key_sg = aki->key_signed;
      key_cid = aki->key_class_id, key_eid = aki->key_enum_id;
      if (unpacked_dims.size() >= 2u) {
        (void)TryExtractFixedRangeDim(unpacked_dims[1], sidx.value_or(0), fixed_arr_sz,
                                      fixed_arr_lo, fixed_arr_desc);
      }
    } else {
      hk = ir::HvlKind::kDynArray;
      const size_t eval_sc = sidx.value_or(0);
      if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr)
        fixed_arr_sz = static_cast<uint32_t>(
            std::max<int64_t>(0, EvalStaticI64(*ud.msb, eval_sc).value_or(1)));
      else if (ud.msb != nullptr && ud.lsb != nullptr) {
        const int64_t hi = EvalStaticI64(*ud.msb, eval_sc).value_or(0);
        const int64_t lo = EvalStaticI64(*ud.lsb, eval_sc).value_or(0);
        fixed_arr_sz = static_cast<uint32_t>(std::abs(hi - lo) + 1);
        fixed_arr_lo = std::min(hi, lo), fixed_arr_desc = (hi > lo);
      }
    }
  }
  ClassId cid = ClassId::Invalid();
  std::optional<uint32_t> cgid;
  const bool is_cont = (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
                        hk == ir::HvlKind::kAssocArray);
  if (hk == ir::HvlKind::kClassObject || (is_cont && rt.kind == lang::BaseTypeKind::kNamed))
    if (const auto cit = LookupClassByName(rt.type_name, sidx))
      cid = *cit;
  if (hk == ir::HvlKind::kCovergroup || (is_cont && leaf_hk == ir::HvlKind::kCovergroup))
    if (const auto git = design_.covergroup_by_name.find(rt.type_name);
        git != design_.covergroup_by_name.end())
      cgid = git->second;
  const uint32_t slot =
      fb.AddSlot(std::move(name), rt, std::move(init), hk, cid, RegisterEnumType(rt), cgid);
  ir::LocalSlotMeta& meta = (*fb.slots)[slot];
  const bool sh_elem = (unpacked_dims.size() == 1u && IsScalarHandleHvlKind(leaf_hk));
  if (sh_elem)
    meta.hvl_elem_kind = leaf_hk;
  else if (hk == ir::HvlKind::kAssocArray && fixed_arr_sz > 0u)
    meta.hvl_elem_kind = ir::HvlKind::kDynArray;
  meta.hvl_elem_width = sh_elem ? 64u : rt.width, meta.hvl_elem_signed = !sh_elem && rt.is_signed;
  meta.hvl_elem_four_state = !sh_elem && rt.four_state, meta.hvl_key_is_string = key_is_str;
  meta.hvl_key_width = key_w, meta.hvl_key_signed = key_sg;
  meta.hvl_key_class_id = key_cid, meta.hvl_key_enum_id = key_eid;
  meta.hvl_elem_is_string = elem_is_str, meta.fixed_array_descending = fixed_arr_desc;
  meta.hvl_elem_is_real = (rt.kind == lang::BaseTypeKind::kReal) && !unpacked_dims.empty();
  meta.is_real = (rt.kind == lang::BaseTypeKind::kReal) && unpacked_dims.empty();
  meta.queue_capacity = QueueCapacity(unpacked_dims, sidx.value_or(0));
  meta.fixed_array_size = fixed_arr_sz, meta.fixed_array_lo = fixed_arr_lo;
  CollectStructHandleOffsets(nullptr, rt, sidx, meta.name, meta.embedded_handle_offsets);
  AlignStructHandleKinds(rt.struct_fields, meta.embedded_handle_offsets,
                         meta.embedded_handle_kinds);
  return slot;
}

Status Lowerer::EmitClassStaticInitProcess() {
  ir::BlockIrStmt init_blk;
  std::vector<ir::LocalSlotMeta> init_locals;

  // IEEE 1800-2023 §6.21. Only pending initializers need execution. Re-evaluating
  // constants here would incorrectly consult parameters from the first module.
  // Package classes precede package globals. Initialize compilation-unit variables
  // before class properties that may read them.
  if (!pkg_signals_.at("$unit").empty()) {
    std::ranges::stable_partition(global_inits_, [&](const auto& init) {
      return !init.owner_class.IsValid() || !class_pkg_by_id_[init.owner_class.Index()].empty();
    });
  }
  for (const PendingGlobalInit& gi : global_inits_) {
    const ScopedClassCtx cls_guard(current_class_, gi.owner_class);
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, gi.pkg_name);
    const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, gi.gen_ctx.get(),
                                 gi.scope_idx);
    LocalFrameBuilder entry_fb;
    entry_fb.slots = &init_locals, entry_fb.static_signals = gi.local_static_signals;
    entry_fb.static_types = gi.local_static_types, entry_fb.local_val_params = gi.local_val_params;
    const ScopedActiveLocalFrame fb_guard(&entry_fb);
    const ir::SimSignal& s = design_.signals[gi.signal.Index()];
    ir::IrLvalue lhs{.target = ir::SignalLval{.signal = gi.signal, .slice = std::nullopt},
                     .width = s.width,
                     .is_signed = s.is_signed,
                     .four_state = s.four_state,
                     .is_real = s.is_real,
                     .hvl_kind = s.hvl_kind,
                     .class_id = s.class_id,
                     .enum_id = s.enum_id};
    Result<ir::IrExprPtr> rhs_res;
    if (const auto* ne = std::get_if<lang::NewExpr>(&gi.decl->init->node))
      rhs_res = LowerNewExpr(*ne, lhs, *gi.decl->init, gi.scope_idx, &entry_fb, gi.pkg_name,
                             gi.decl->loc);
    else if (IsCollectionLiteral(*gi.decl->init, lhs.hvl_kind))
      rhs_res = LowerCollectionLiteral(*gi.decl->init, lhs, gi.scope_idx, &entry_fb, gi.pkg_name,
                                       gi.decl->loc);
    else {
      const lang::ResolvedType* struct_hint = nullptr;
      lang::ResolvedType resolved_hint;
      if (lhs.hvl_kind == ir::HvlKind::kNone) {
        struct_hint = FindPkgSignalType(gi.signal);
        if (struct_hint == nullptr ||
            (struct_hint->struct_fields.empty() && struct_hint->packed_dims.empty())) {
          resolved_hint = ResolveDataTypeFull(gi.decl->type, gi.scope_idx);
          NormalizeUnpackedStructLayout(resolved_hint);
          if (!resolved_hint.struct_fields.empty() || !resolved_hint.packed_dims.empty()) {
            struct_hint = &resolved_hint;
          }
        }
      }
      rhs_res = LowerExpr(*gi.decl->init, gi.scope_idx, &entry_fb, struct_hint, gi.pkg_name);
      if (rhs_res.has_value() && lhs.hvl_kind == ir::HvlKind::kQueue && *rhs_res != nullptr)
        if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>((*rhs_res)->node))
          clit->kind = ir::HvlKind::kQueue;
    }
    if (!rhs_res.has_value()) {
      if (!Recovering())
        return std::unexpected(std::move(rhs_res).error());
      RecordLowerError(rhs_res.error());
      continue;
    }
    init_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{
            .non_blocking = false, .lhs = std::move(lhs), .rhs = std::move(*rhs_res)},
        .loc = gi.decl->loc,
    }));
  }

  if (!init_blk.stmts.empty()) {
    const ProcessId pid(static_cast<uint32_t>(design_.processes.size()));
    var_init_proc_ids_.insert(static_cast<uint32_t>(pid.Index()));
    design_.processes.push_back(ir::SimProcess{
        .id = pid,
        .scope = design_.scopes.empty() ? ScopeId::Invalid() : design_.scopes[0].id,
        .kind = ir::SimProcessKind::kInitial,
        .is_var_init = true,
        .locals = std::move(init_locals),
        .body = std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = std::move(init_blk), .loc = SourceLoc::Unknown()}),
        .loc = SourceLoc::Unknown(),
    });
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
