/**
 * @file lower_class_lookup.cpp
 * @brief Collision-aware per-package IEEE 1800-2023 §26.3 class lookup and §8.23 enclosing-class
 * static/type/constant member lookup helpers.
 */
#include <bit>
#include <charconv>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::optional<ClassId> Lowerer::LookupClassByName(std::string_view name, std::optional<size_t> sidx,
                                                  std::string_view explicit_pkg) const {
  if (name.empty()) {
    return std::nullopt;
  }
  std::string_view eff_pkg = explicit_pkg;
  std::string_view rest = name;
  if (eff_pkg.empty()) {
    const size_t hash_pos = name.find("#(");
    const std::string_view head =
        (hash_pos == std::string_view::npos) ? name : name.substr(0u, hash_pos);
    if (const size_t sep = head.find("::"); sep != std::string_view::npos) {
      const std::string_view pfx = head.substr(0u, sep);
      if (pfx == "$unit" || elab_.packages.contains(std::string(pfx))) {
        eff_pkg = pfx;
        rest = name.substr(sep + 2u);
      }
    }
  }

  auto matches_pkg = [&](ClassId cid, std::string_view pkg) -> bool {
    if (!cid.IsValid() || cid.Index() >= class_pkg_by_id_.size()) {
      return false;
    }
    if (cid.Index() < class_owner_inst_by_id_.size() &&
        class_owner_inst_by_id_[cid.Index()] != nullptr) {
      return false;
    }
    const std::string_view owner = class_pkg_by_id_[cid.Index()];
    return (pkg == "$unit") ? owner.empty() : (owner == pkg);
  };

  auto is_allowed_cls = [&](ClassId cid, std::string_view sym) -> bool {
    if (!cid.IsValid()) {
      return false;
    }
    uint32_t depth = 0u;
    for (size_t i = 0u; i < sym.size(); ++i) {
      if (sym[i] == '(') {
        ++depth;
      } else if (sym[i] == ')' && depth > 0u) {
        --depth;
      } else if (depth == 0u && sym[i] == ':' && i + 1u < sym.size() && sym[i + 1u] == ':') {
        return true;
      }
    }
    return !(cid.Index() < enclosing_class_by_id_.size() &&
             enclosing_class_by_id_[cid.Index()].IsValid());
  };

  auto lookup_in_pkg = [&](const std::string& p, const std::string& sym) -> std::optional<ClassId> {
    if (p == "$unit") {
      if (const auto uit = unit_classes_by_name_.find(sym);
          uit != unit_classes_by_name_.end() && is_allowed_cls(uit->second, sym)) {
        return uit->second;
      }
      if (const auto dit = design_.class_by_name.find("$unit::" + sym);
          dit != design_.class_by_name.end()) {
        return dit->second;
      }
      if (const auto dit = design_.class_by_name.find(sym);
          dit != design_.class_by_name.end() && matches_pkg(dit->second, "$unit") &&
          is_allowed_cls(dit->second, sym)) {
        return dit->second;
      }
      return std::nullopt;
    }
    if (const auto pit = pkg_classes_.find(p); pit != pkg_classes_.end()) {
      if (const auto cit = pit->second.find(sym);
          cit != pit->second.end() && is_allowed_cls(cit->second, sym)) {
        return cit->second;
      }
    }
    if (const auto dit = design_.class_by_name.find(p + "::" + sym);
        dit != design_.class_by_name.end()) {
      return dit->second;
    }
    if (const auto dit = design_.class_by_name.find(sym);
        dit != design_.class_by_name.end() && matches_pkg(dit->second, p) &&
        is_allowed_cls(dit->second, sym)) {
      return dit->second;
    }
    return std::nullopt;
  };

  auto search_pkg_graph = [&](const std::string& start_pkg, const std::string& sym,
                              bool allow_unexported) -> std::optional<ClassId> {
    if (start_pkg.empty()) {
      return std::nullopt;
    }
    const size_t hash_pos = sym.find("#(");
    const std::string graph_sym = (hash_pos == std::string::npos) ? sym : sym.substr(0u, hash_pos);
    std::optional<ClassId> found;
    std::unordered_set<std::string> visited;
    (void)VisitPackageGraph(elab_, start_pkg, graph_sym, visited, 0u, allow_unexported,
                            [&](const std::string& p) {
                              found = lookup_in_pkg(p, sym);
                              return found.has_value();
                            });
    return found;
  };

  const std::string key(rest);

  // 1. Explicit `pkg::rest` (or `$unit::rest`): never fall back to an unrelated package.
  if (!eff_pkg.empty()) {
    return search_pkg_graph(std::string(eff_pkg), key, false);
  }

  // 2. Active block-local `import` declarations (explicit before wildcard, innermost-first).
  {
    std::optional<ClassId> found;
    if (ForEachLocalImportPkg(key, [&](const std::string& p) {
          found = search_pkg_graph(p, key, false);
          return found.has_value();
        })) {
      return found;
    }
  }

  // 3. Current/base/enclosing class nested classes and current class imports.
  if (current_class_.IsValid()) {
    ClassId w = current_class_;
    for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
         w = design_.classes[w.Index()].base_class, ++g) {
      const std::string nested_key = design_.classes[w.Index()].name + "::" + key;
      if (const auto nit = design_.class_by_name.find(nested_key);
          nit != design_.class_by_name.end()) {
        return nit->second;
      }
    }
    std::optional<ClassId> enc_nested;
    if (ForEachEnclosingClass(current_class_, [&](ClassId enc) {
          const std::string nested_key = design_.classes[enc.Index()].name + "::" + key;
          if (const auto nit = design_.class_by_name.find(nested_key);
              nit != design_.class_by_name.end()) {
            enc_nested = nit->second;
            return true;
          }
          return false;
        })) {
      return enc_nested;
    }
    if (current_class_.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] != nullptr) {
      std::optional<ClassId> found;
      if (ForEachImportPkg(&class_ast_by_id_[current_class_.Index()]->imports, key,
                           [&](const std::string& p) {
                             found = search_pkg_graph(p, key, false);
                             return found.has_value();
                           })) {
        return found;
      }
    }
  }

  const std::string cur_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});

  // 4. Module / instance-local classes (excluding bare nested-class aliases), only outside pkg ctx.
  if (cur_pkg.empty()) {
    if (sidx.has_value() && *sidx < scopes_.size()) {
      if (const auto lit = scopes_[*sidx].local_classes.find(key);
          lit != scopes_[*sidx].local_classes.end() && is_allowed_cls(lit->second, key)) {
        return lit->second;
      }
    }
    if (current_class_.IsValid() && current_class_.Index() < class_owner_inst_by_id_.size()) {
      if (const lang::ElaboratedInstance* owner = class_owner_inst_by_id_[current_class_.Index()];
          owner != nullptr) {
        if (const auto oit = inst_local_classes_.find(owner); oit != inst_local_classes_.end()) {
          if (const auto lit = oit->second.find(key);
              lit != oit->second.end() && is_allowed_cls(lit->second, key)) {
            return lit->second;
          }
        }
      }
    }
  }

  // 5. Current enclosing package and its imports/exports, plus module/interface `ImportDecl`s.
  if (!cur_pkg.empty()) {
    if (auto found = search_pkg_graph(cur_pkg, key, true); found.has_value()) {
      return found;
    }
  } else if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
             scopes_[*sidx].elab->decl != nullptr) {
    const auto& items = scopes_[*sidx].elab->decl->items;
    for (const bool wild : {false, true}) {
      for (size_t i = items.size(); i-- > 0u;) {
        const auto* imp = std::get_if<lang::ImportDecl>(&items[i].node);
        if (imp == nullptr) {
          continue;
        }
        if (wild ? (imp->symbol_name != "*") : (imp->symbol_name != key)) {
          continue;
        }
        if (auto found = search_pkg_graph(imp->package_name, key, false); found.has_value()) {
          return found;
        }
      }
    }
  }

  // 6. `$unit` classes (excluding bare nested-class aliases) and `elab_.unit_imports`.
  if (const auto uit = unit_classes_by_name_.find(key);
      uit != unit_classes_by_name_.end() && is_allowed_cls(uit->second, key)) {
    return uit->second;
  }
  {
    std::optional<ClassId> found;
    if (ForEachImportPkg(&elab_.unit_imports, key, [&](const std::string& p) {
          found = search_pkg_graph(p, key, false);
          return found.has_value();
        })) {
      return found;
    }
  }

  // 7. Fallback to canonical / unambiguous `design_.class_by_name` (excluding bare nested aliases).
  if (const auto cit = design_.class_by_name.find(key);
      cit != design_.class_by_name.end() && is_allowed_cls(cit->second, key)) {
    return cit->second;
  }
  return std::nullopt;
}

bool Lowerer::IsEnclosedByClass(ClassId inner, ClassId outer) const noexcept {
  if (!inner.IsValid() || !outer.IsValid()) {
    return false;
  }
  const lang::ClassDecl* outer_ast =
      (outer.Index() < class_ast_by_id_.size()) ? class_ast_by_id_[outer.Index()] : nullptr;
  ClassId enc = (inner.Index() < enclosing_class_by_id_.size())
                    ? enclosing_class_by_id_[inner.Index()]
                    : ClassId::Invalid();
  for (uint32_t d = 0u; d < 32u && enc.IsValid(); ++d) {
    if (enc == outer) {
      return true;
    }
    if (outer_ast != nullptr && enc.Index() < class_ast_by_id_.size() &&
        IsUnspecializedTemplate(enc) && class_ast_by_id_[enc.Index()] == outer_ast) {
      return true;
    }
    enc = (enc.Index() < enclosing_class_by_id_.size()) ? enclosing_class_by_id_[enc.Index()]
                                                        : ClassId::Invalid();
  }
  return false;
}

std::optional<lang::ResolvedType> Lowerer::LookupEnclosingClassType(ClassId start,
                                                                    const std::string& name) const {
  std::optional<lang::ResolvedType> found;
  (void)ForEachEnclosingClass(start, [&](ClassId enc) {
    if (enc.Index() < class_param_envs_.size()) {
      const ClassParamEnv& penv = class_param_envs_[enc.Index()];
      if (const auto tpit = penv.type_params.find(name); tpit != penv.type_params.end()) {
        found = tpit->second;
        return true;
      }
      if (const auto tdit = penv.typedefs.find(name); tdit != penv.typedefs.end()) {
        found = tdit->second;
        return true;
      }
    }
    return false;
  });
  return found;
}

std::optional<std::pair<ClassId, SignalId>> Lowerer::LookupEnclosingStaticField(
    ClassId start, const std::string& name) const {
  std::optional<std::pair<ClassId, SignalId>> found;
  (void)ForEachEnclosingClass(start, [&](ClassId enc) {
    const ir::SimClassDef& cdef = design_.classes[enc.Index()];
    if (const auto sfit = cdef.static_fields.find(name); sfit != cdef.static_fields.end()) {
      found = std::make_pair(enc, sfit->second);
      return true;
    }
    return false;
  });
  return found;
}

std::optional<std::pair<ClassId, uint32_t>> Lowerer::LookupEnclosingStaticMethod(
    ClassId start, const std::string& name) const {
  std::optional<std::pair<ClassId, uint32_t>> found;
  (void)ForEachEnclosingClass(start, [&](ClassId enc) {
    const ir::SimClassDef& cdef = design_.classes[enc.Index()];
    if (const auto smit = cdef.static_methods.find(name); smit != cdef.static_methods.end()) {
      found = std::make_pair(enc, smit->second);
      return true;
    }
    return false;
  });
  return found;
}

std::optional<Logic4> Lowerer::LookupEnclosingValParam(ClassId start,
                                                       const std::string& name) const {
  std::optional<Logic4> found;
  (void)ForEachEnclosingClass(start, [&](ClassId enc) {
    if (enc.Index() < class_param_envs_.size()) {
      const ClassParamEnv& penv = class_param_envs_[enc.Index()];
      if (const auto vit = penv.val_params.find(name); vit != penv.val_params.end()) {
        found = vit->second;
        return true;
      }
    }
    return false;
  });
  return found;
}

std::optional<double> Lowerer::LookupEnclosingRealParam(ClassId start,
                                                        const std::string& name) const {
  std::optional<double> found;
  (void)ForEachEnclosingClass(start, [&](ClassId enc) {
    if (enc.Index() < class_param_envs_.size()) {
      const ClassParamEnv& penv = class_param_envs_[enc.Index()];
      if (const auto rit = penv.real_params.find(name); rit != penv.real_params.end()) {
        found = rit->second;
        return true;
      }
      if (const auto vit = penv.val_params.find(name);
          vit != penv.val_params.end() && vit->second.IsKnown()) {
        if (const auto u = vit->second.Resize(64u, vit->second.IsSigned()).ToU64(); u.has_value()) {
          found = vit->second.IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                         : static_cast<double>(*u);
          return true;
        }
      }
    }
    return false;
  });
  return found;
}

ir::IrExprPtr Lowerer::LookupEnclosingClassParamExpr(ClassId start, const std::string& name,
                                                     SourceLoc loc) const {
  ir::IrExprPtr found;
  (void)ForEachEnclosingClass(start, [&](ClassId enc) {
    if (enc.Index() < class_param_envs_.size()) {
      const ClassParamEnv& env = class_param_envs_[enc.Index()];
      if (const auto vit = env.val_params.find(name); vit != env.val_params.end()) {
        found = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = vit->second}, .loc = loc});
        return true;
      }
      if (const auto sit = env.str_params.find(name); sit != env.str_params.end()) {
        found = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::StringConstExpr{.value = sit->second}, .loc = loc});
        return true;
      }
      if (const auto rit = env.real_params.find(name); rit != env.real_params.end()) {
        found = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromU64(
                                                 64u, std::bit_cast<uint64_t>(rit->second), false),
                                             .is_real = true},
                       .loc = loc});
        return true;
      }
      if (const auto ait = env.array_params.find(name); ait != env.array_params.end()) {
        found = LowerClassConstArrayToCollection(ait->second, loc);
        return true;
      }
    }
    return false;
  });
  return found;
}

ir::IrExprPtr Lowerer::ClassParameter(ClassId cid, const std::string& name, SourceLoc loc,
                                      bool search_enclosing) const {
  const ClassId orig_cid = cid;
  bool shadowed_by_field = false;
  for (size_t depth = 0; cid.IsValid() && depth < class_param_envs_.size(); ++depth) {
    const auto& env = class_param_envs_[cid.Index()];
    if (const auto it = env.val_params.find(name); it != env.val_params.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = it->second}, .loc = loc});
    }
    if (const auto it = env.str_params.find(name); it != env.str_params.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = it->second}, .loc = loc});
    }
    const auto& cls = design_.classes[cid.Index()];
    if (cls.field_index.contains(name) || cls.static_fields.contains(name)) {
      shadowed_by_field = true;
      break;
    }
    cid = cls.base_class;
  }
  if (search_enclosing && !shadowed_by_field) {
    ir::IrExprPtr found;
    (void)ForEachEnclosingClass(orig_cid, [&](ClassId enc) {
      if (enc.Index() < class_param_envs_.size()) {
        const auto& env = class_param_envs_[enc.Index()];
        if (const auto it = env.val_params.find(name); it != env.val_params.end()) {
          found = std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = it->second}, .loc = loc});
          return true;
        }
        if (const auto it = env.str_params.find(name); it != env.str_params.end()) {
          found = std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::StringConstExpr{.value = it->second}, .loc = loc});
          return true;
        }
      }
      return false;
    });
    return found;
  }
  return nullptr;
}

std::optional<Logic4> Lowerer::LookupClassOrEnclosingValParam(ClassId start,
                                                              const std::string& name) const {
  ClassId walk = start;
  for (uint32_t g = 0u; g < 32u && walk.IsValid() && walk.Index() < class_param_envs_.size();
       ++g, walk = design_.classes[walk.Index()].base_class) {
    const auto& vmap = class_param_envs_[walk.Index()].val_params;
    if (const auto pit = vmap.find(name); pit != vmap.end()) {
      return pit->second;
    }
  }
  return LookupEnclosingValParam(start, name);
}

std::optional<SignalId> Lowerer::LookupClassOrEnclosingStaticField(
    const ir::SimClassDef* target_cls, const std::string& name) const {
  if (target_cls == nullptr) {
    return std::nullopt;
  }
  ClassId w = target_cls->id;
  for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
       ++g, w = design_.classes[w.Index()].base_class) {
    const auto& sf = design_.classes[w.Index()].static_fields;
    if (const auto it = sf.find(name); it != sf.end()) {
      return it->second;
    }
  }
  if (const auto enc = LookupEnclosingStaticField(target_cls->id, name); enc.has_value()) {
    return enc->second;
  }
  return std::nullopt;
}

std::optional<uint32_t> Lowerer::RegisterEnumType(const lang::ResolvedType& rt) {
  if (rt.kind != lang::BaseTypeKind::kEnum || rt.enum_members.empty() ||
      rt.packed_elem_width != 0u) {
    return std::nullopt;
  }
  uint64_t h = 14695981039346656037ULL;
  auto mix_u64 = [&](uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ULL;
  };
  auto mix_str = [&](std::string_view sv) noexcept {
    mix_u64(static_cast<uint64_t>(sv.size()));
    for (char ch : sv) {
      h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
      h *= 1099511628211ULL;
    }
  };
  mix_str(rt.type_name);
  mix_u64(static_cast<uint64_t>(rt.width));
  mix_u64(rt.is_signed ? 1ULL : 0ULL);
  mix_u64(static_cast<uint64_t>(rt.enum_members.size()));
  for (const auto& [mname, mval] : rt.enum_members) {
    mix_str(mname);
    mix_u64(static_cast<uint64_t>(mval.Width()));
    mix_u64(mval.IsSigned() ? 1ULL : 0ULL);
    for (uint32_t w : mval.ValWords()) {
      mix_u64(static_cast<uint64_t>(w));
    }
    for (uint32_t w : mval.XzWords()) {
      mix_u64(static_cast<uint64_t>(w));
    }
  }
  if (const auto bit = enum_buckets_by_hash_.find(h); bit != enum_buckets_by_hash_.end()) {
    for (uint32_t cand_id : bit->second) {
      const ir::SimEnumDef& cand = design_.enums[cand_id];
      if (cand.name != rt.type_name || cand.width != rt.width || cand.is_signed != rt.is_signed ||
          cand.members.size() != rt.enum_members.size()) {
        continue;
      }
      bool exact = true;
      for (size_t i = 0; i < cand.members.size(); ++i) {
        if (cand.members[i].first != rt.enum_members[i].first ||
            cand.members[i].second.IsSigned() != rt.enum_members[i].second.IsSigned() ||
            cand.members[i].second != rt.enum_members[i].second) {
          exact = false;
          break;
        }
      }
      if (exact) {
        return cand_id;
      }
    }
  }
  const auto eid = static_cast<uint32_t>(design_.enums.size());
  design_.enums.push_back(ir::SimEnumDef{
      .id = eid,
      .name = rt.type_name,
      .width = rt.width,
      .is_signed = rt.is_signed,
      .members = rt.enum_members,
  });
  enum_buckets_by_hash_[h].push_back(eid);
  return eid;
}

ir::HvlKind Lowerer::ClassifyHvlKind(const lang::ResolvedType& rt,
                                     const std::vector<lang::ResolvedUnpackedDim>& udims,
                                     std::optional<size_t> sidx) const {
  if (!udims.empty()) {
    if (udims[0].kind == lang::RangeDim::Kind::kQueue)
      return ir::HvlKind::kQueue;
    if (udims[0].kind == lang::RangeDim::Kind::kDynamic)
      return ir::HvlKind::kDynArray;
    if (udims[0].kind == lang::RangeDim::Kind::kAssociative)
      return ir::HvlKind::kAssocArray;
  }
  if (rt.kind == lang::BaseTypeKind::kEvent)
    return ir::HvlKind::kEvent;
  if (rt.kind == lang::BaseTypeKind::kString)
    return ir::HvlKind::kString;
  if (rt.kind == lang::BaseTypeKind::kVirtualInterface)
    return ir::HvlKind::kVirtualInterface;
  if (rt.kind == lang::BaseTypeKind::kNamed) {
    if (rt.type_name == "semaphore" || rt.type_name == "std::semaphore")
      return ir::HvlKind::kSemaphore;
    if (rt.type_name == "mailbox" || rt.type_name == "std::mailbox" ||
        rt.type_name.starts_with("mailbox#(") || rt.type_name.starts_with("std::mailbox#("))
      return ir::HvlKind::kMailbox;
    if (rt.type_name == "process" || rt.type_name == "std::process")
      return ir::HvlKind::kProcess;
    if (LookupClassByName(rt.type_name, sidx).has_value())
      return ir::HvlKind::kClassObject;
    if (design_.covergroup_by_name.contains(rt.type_name))
      return ir::HvlKind::kCovergroup;
  }
  return ir::HvlKind::kNone;
}

const ClassConstArrayParam* Lowerer::LookupClassConstArrayParam(const lang::IdentExpr& id,
                                                                std::optional<size_t> sidx,
                                                                const LocalFrameBuilder* fb) const {
  auto walk_chain = [&](ClassId start) -> const ClassConstArrayParam* {
    ClassId walk = start;
    for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
      if (walk.Index() < class_param_envs_.size()) {
        const auto& aparams = class_param_envs_[walk.Index()].array_params;
        if (const auto it = aparams.find(id.name); it != aparams.end()) {
          return &it->second;
        }
      }
      if (walk.Index() >= design_.classes.size()) {
        break;
      }
      const ir::SimClassDef& cls = design_.classes[walk.Index()];
      if (cls.field_index.contains(id.name) || cls.static_fields.contains(id.name)) {
        return nullptr;
      }
      walk = cls.base_class;
    }
    return nullptr;
  };
  if (!id.package_scope.empty() || !id.scope_chain.empty()) {
    if (const auto scoped_cid = ResolveScopedClassTarget(id, sidx); scoped_cid.has_value()) {
      return walk_chain(*scoped_cid);
    }
    return nullptr;
  }
  if (fb != nullptr) {
    if (const auto lit = fb->local_array_params.find(id.name);
        lit != fb->local_array_params.end()) {
      return &lit->second;
    }
    if (fb->slot_by_name.contains(id.name) || fb->static_signals.contains(id.name) ||
        fb->static_arrays.contains(id.name) || fb->local_val_params.contains(id.name) ||
        fb->local_real_params.contains(id.name) || fb->local_str_params.contains(id.name)) {
      return nullptr;
    }
  }
  if (current_class_.IsValid()) {
    if (const auto* ca = walk_chain(current_class_); ca != nullptr) {
      return ca;
    }
    bool shadowed = false;
    ClassId w = current_class_;
    for (uint32_t d = 0u; d < 32u && w.IsValid() && w.Index() < design_.classes.size(); ++d) {
      const ir::SimClassDef& cls = design_.classes[w.Index()];
      if (cls.field_index.contains(id.name) || cls.static_fields.contains(id.name)) {
        shadowed = true;
        break;
      }
      w = cls.base_class;
    }
    if (!shadowed) {
      const ClassConstArrayParam* enc_ca = nullptr;
      (void)ForEachEnclosingClass(current_class_, [&](ClassId enc) {
        if (enc.Index() < class_param_envs_.size()) {
          const auto& aparams = class_param_envs_[enc.Index()].array_params;
          if (const auto it = aparams.find(id.name); it != aparams.end()) {
            enc_ca = &it->second;
            return true;
          }
        }
        return false;
      });
      return enc_ca;
    }
  }
  return nullptr;
}

bool Lowerer::ParseBuiltinAssocKeyType(std::string_view raw, std::optional<size_t> sidx,
                                       uint32_t& out_width, bool& out_signed) const {
  auto trim = [](std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
      s.remove_prefix(1u);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
      s.remove_suffix(1u);
    return s;
  };
  raw = trim(raw);
  if (raw.empty() || raw == "*") {
    out_width = 0u;
    out_signed = false;
    return true;
  }
  if (raw == "process") {
    out_width = 64u;
    out_signed = false;
    return true;
  }
  auto next_word = [&](std::string_view& s) -> std::string_view {
    s = trim(s);
    size_t i = 0u;
    while (i < s.size() && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
                            (s[i] >= '0' && s[i] <= '9') || s[i] == '_')) {
      ++i;
    }
    const std::string_view w = s.substr(0u, i);
    s.remove_prefix(i);
    return w;
  };
  std::string_view rest = raw;
  const std::string_view base = next_word(rest);
  uint64_t total_w = 0u;
  bool is_signed = false;
  if (base == "byte") {
    total_w = 8u;
    is_signed = true;
  } else if (base == "shortint") {
    total_w = 16u;
    is_signed = true;
  } else if (base == "int" || base == "integer") {
    total_w = 32u;
    is_signed = true;
  } else if (base == "longint") {
    total_w = 64u;
    is_signed = true;
  } else if (base == "time") {
    total_w = 64u;
    is_signed = false;
  } else if (base == "bit" || base == "logic" || base == "reg") {
    total_w = 1u;
    is_signed = false;
  } else {
    return false;
  }
  rest = trim(rest);
  if (!rest.empty() && rest.front() != '[') {
    const std::string_view qual = next_word(rest);
    if (qual == "signed") {
      is_signed = true;
    } else if (qual == "unsigned") {
      is_signed = false;
    } else {
      return false;
    }
  }
  auto eval_bound = [&](std::string_view tok) -> std::optional<int64_t> {
    tok = trim(tok);
    int64_t v = 0;
    const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), v);
    if (ec == std::errc{} && ptr == tok.data() + tok.size()) {
      return v;
    }
    const size_t op = tok.find_first_of("+-", 1u);
    const std::string_view id_part = trim(op == std::string_view::npos ? tok : tok.substr(0u, op));
    int64_t delta = 0;
    if (op != std::string_view::npos) {
      const std::string_view rhs_part = trim(tok.substr(op + 1u));
      const auto [rp, rec] =
          std::from_chars(rhs_part.data(), rhs_part.data() + rhs_part.size(), delta);
      if (rec != std::errc{} || rp != rhs_part.data() + rhs_part.size()) {
        return std::nullopt;
      }
      if (tok[op] == '-') {
        delta = -delta;
      }
    }
    lang::IdentExpr id_node;
    if (const size_t sep = id_part.rfind("::"); sep != std::string_view::npos) {
      id_node.package_scope = std::string(trim(id_part.substr(0u, sep)));
      id_node.name = std::string(trim(id_part.substr(sep + 2u)));
    } else {
      id_node.name = std::string(id_part);
    }
    lang::Expr id_e{.node = std::move(id_node)};
    if (const auto ev = EvalStaticI64(id_e, sidx.value_or(scopes_.size())); ev.has_value()) {
      return *ev + delta;
    }
    return std::nullopt;
  };
  rest = trim(rest);
  while (!rest.empty() && rest.front() == '[') {
    const size_t rb = rest.find(']');
    if (rb == std::string_view::npos) {
      return false;
    }
    const std::string_view inner = rest.substr(1u, rb - 1u);
    size_t colon = std::string_view::npos;
    for (size_t i = 0u; i < inner.size(); ++i) {
      if (inner[i] == ':') {
        if (i + 1u < inner.size() && inner[i + 1u] == ':') {
          ++i;
          continue;
        }
        colon = i;
        break;
      }
    }
    if (colon == std::string_view::npos) {
      return false;
    }
    const auto hi = eval_bound(inner.substr(0u, colon));
    const auto lo = eval_bound(inner.substr(colon + 1u));
    if (!hi.has_value() || !lo.has_value()) {
      return false;
    }
    const uint64_t diff = (*hi >= *lo) ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                       : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
    if (diff >= 1'048'576u) {
      return false;
    }
    const uint64_t span = diff + 1u;
    if (total_w > 1'048'576u / span) {
      return false;
    }
    total_w *= span;
    rest = trim(rest.substr(rb + 1u));
  }
  if (!rest.empty()) {
    return false;
  }
  out_width = static_cast<uint32_t>(total_w);
  out_signed = is_signed;
  return true;
}

}  // namespace svpp::frontend::detail
