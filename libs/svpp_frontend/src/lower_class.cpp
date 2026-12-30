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

void Lowerer::CollectNestedClasses(const lang::ClassDecl& cls, std::string_view prefix,
                                   const lang::ElaboratedInstance* owner_inst,
                                   const std::string& pkg_name, uint32_t depth) {
  if (depth >= 32u) {
    return;
  }
  const std::string cur_pfx = prefix.empty() ? cls.name : (std::string(prefix) + "::" + cls.name);
  for (const lang::ClassDecl& nested : cls.nested_classes) {
    const std::string qname = cur_pfx + "::" + nested.name;
    class_decls_.push_back(CollectedClass{.decl = &nested,
                                          .owner_inst = owner_inst,
                                          .pkg_name = pkg_name,
                                          .qualified_name = qname,
                                          .enclosing_decl = &cls});
    if (!pkg_name.empty()) {
      class_decl_pkg_.emplace(&nested, pkg_name);
    }
    CollectNestedClasses(nested, cur_pfx, owner_inst, pkg_name, depth + 1u);
  }
}

void Lowerer::CollectClassesFromInstance(const lang::ElaboratedInstance& inst) {
  for (const lang::ClassDecl* cls : inst.Classes()) {
    class_decls_.push_back(CollectedClass{.decl = cls, .owner_inst = &inst, .pkg_name = {}});
    if (cls != nullptr) {
      CollectNestedClasses(*cls, {}, &inst, {});
    }
  }
  for (const lang::ElaboratedInstance& child : inst.children) {
    CollectClassesFromInstance(child);
  }
}

void Lowerer::RegisterAllClassDefinitions() {
  for (const auto& [cname, cls] : elab_.unit_classes) {
    (void)cname;
    class_decls_.push_back(CollectedClass{.decl = cls, .owner_inst = nullptr, .pkg_name = {}});
    if (cls != nullptr) {
      CollectNestedClasses(*cls, {}, nullptr, {});
    }
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node); cls != nullptr) {
        class_decls_.push_back(
            CollectedClass{.decl = cls, .owner_inst = nullptr, .pkg_name = pname});
        class_decl_pkg_.emplace(cls, pname);
        CollectNestedClasses(*cls, {}, nullptr, pname);
      }
    }
  }
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    CollectClassesFromInstance(root);
  }

  // 1. Allocate dense ClassId for every base class and parameterized specialization.
  //    Pre-count non-instance local names so classes colliding across packages get qualified
  //    canonical names (`pkg::Name` / `$unit::Name`) without overwriting each other, while
  //    unique classes retain bare canonical names for 100% backward compatibility.
  std::unordered_map<std::string, uint32_t> non_inst_name_counts;
  for (const CollectedClass& cc : class_decls_) {
    if (cc.owner_inst == nullptr && cc.decl != nullptr) {
      const std::string& local_name = cc.qualified_name.empty() ? cc.decl->name : cc.qualified_name;
      ++non_inst_name_counts[local_name];
    }
  }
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
    if (design_.class_by_name.contains(canonical)) {
      continue;
    }
    const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
    design_.classes.push_back(ir::SimClassDef{
        .id = cid,
        .name = canonical,
        .is_virtual = cls->is_virtual,
        .is_interface_class = cls->is_interface_class,
        .base_class = ClassId::Invalid(),
        .fields = {},
        .field_index = {},
        .vtable = {},
        .constructor_id = std::nullopt,
    });
    design_.class_by_name.emplace(canonical, cid);
    if (cc.owner_inst != nullptr) {
      inst_local_classes_[cc.owner_inst].emplace(local_name, cid);
      if (!non_inst_name_counts.contains(local_name)) {
        design_.class_by_name.try_emplace(local_name, cid);
      }
    } else if (!cc.pkg_name.empty()) {
      pkg_classes_[cc.pkg_name].emplace(local_name, cid);
      design_.class_by_name.emplace(cc.pkg_name + "::" + local_name, cid);
    } else {
      unit_classes_by_name_.emplace(local_name, cid);
      design_.class_by_name.emplace("$unit::" + local_name, cid);
    }
    if (!cc.qualified_name.empty()) {
      nested_aliases.emplace_back(&cc, cid);
    }
    class_ast_by_id_.push_back(cls);
    class_pkg_by_id_.push_back(cc.pkg_name);
    class_owner_inst_by_id_.push_back(cc.owner_inst);
    enclosing_class_by_id_.push_back(ClassId::Invalid());
    class_param_envs_.emplace_back();
    registered_cc.emplace_back(cid, &cc);
    BindDefaultClassParams(cid, *cls);
  }
  for (const auto& [cid, cc] : registered_cc) {
    if (cc->enclosing_decl == nullptr) {
      continue;
    }
    for (const auto& [cand_id, cand_cc] : registered_cc) {
      if (cand_cc->decl == cc->enclosing_decl && cand_cc->owner_inst == cc->owner_inst &&
          cand_cc->pkg_name == cc->pkg_name) {
        enclosing_class_by_id_[cid.Index()] = cand_id;
        break;
      }
    }
  }
  std::unordered_map<std::string, uint32_t> nested_bare_counts;
  for (const auto& [cc, cid] : nested_aliases) {
    (void)cid;
    if (cc->owner_inst == nullptr) {
      ++nested_bare_counts[cc->decl->name];
    }
  }
  for (const auto& [cc, cid] : nested_aliases) {
    if (cc->owner_inst != nullptr) {
      inst_local_classes_[cc->owner_inst].try_emplace(cc->decl->name, cid);
    } else if (!cc->pkg_name.empty()) {
      pkg_classes_[cc->pkg_name].try_emplace(cc->decl->name, cid);
    } else {
      unit_classes_by_name_.try_emplace(cc->decl->name, cid);
    }
    const bool bare_ambiguous =
        non_inst_name_counts.contains(cc->decl->name) || nested_bare_counts[cc->decl->name] > 1u;
    if (!bare_ambiguous) {
      design_.class_by_name.try_emplace(cc->decl->name, cid);
    }
  }

  // 1b. Instantiate all parameterized class specializations (`Box #(int, 8)`), sorted by
  //     specialization nesting depth so inner types (`uvm_tlm_if#(T,P)`) canonicalize before
  //     outer wrappers (`uvm_port_base#(uvm_tlm_if#(T,P))`).
  std::vector<const std::pair<const std::string, lang::ClassSpecialization>*> sorted_specs;
  sorted_specs.reserve(elab_.class_specializations.size());
  for (const auto& kv : elab_.class_specializations) {
    sorted_specs.push_back(&kv);
  }
  auto spec_depth = [](std::string_view s) {
    size_t d = 0;
    for (size_t pos = 0; (pos = s.find("#(", pos)) != std::string_view::npos; pos += 2u) {
      ++d;
    }
    return d;
  };
  std::ranges::sort(sorted_specs, [&](const auto* a, const auto* b) {
    const size_t da = spec_depth(a->first);
    const size_t db = spec_depth(b->first);
    return (da != db) ? (da < db) : (a->first < b->first);
  });
  for (const auto* kv : sorted_specs) {
    InstantiateClassSpecialization(kv->first, kv->second);
  }
  DiscoverInstanceClassSpecs();

  // 1c. Populate class-local parameters and class-body typedefs (e.g. `type_id`) to a fixpoint
  //     (up to 4 passes) so multi-hop cross-class localparam/typedef dependencies resolve in any
  //     declaration order.
  auto class_env_fingerprint = [&]() -> std::pair<size_t, size_t> {
    size_t total_entries = design_.classes.size();
    size_t hash = design_.classes.size();
    const std::hash<std::string> str_hash;
    for (const ClassParamEnv& env : class_param_envs_) {
      total_entries += env.val_params.size() + env.real_params.size() + env.str_params.size() +
                       env.array_params.size() + env.aggregate_params.size() + env.typedefs.size() +
                       env.type_params.size();
      hash = hash * 1315423911u + env.val_params.size() + env.real_params.size() +
             env.str_params.size() + env.array_params.size() + env.aggregate_params.size() +
             env.typedefs.size() + env.type_params.size();
      for (const auto& [k, v] : env.val_params) {
        (void)k;
        const size_t vh =
            (v.Width() > 64u)
                ? str_hash(v.FormatCompactSv())
                : static_cast<size_t>(v.Resize(64, v.IsSigned()).ToU64().value_or(0u));
        hash ^= (static_cast<size_t>(v.Width()) * 2654435761u) ^ vh;
      }
      for (const auto& [k, av] : env.aggregate_params) {
        if (av != nullptr) {
          hash ^= (str_hash(k) * 2654435761u) ^ str_hash(lang::FormatAggregateMangled(*av));
        }
      }
      for (const auto& [k, rv] : env.real_params) {
        (void)k;
        hash ^= std::bit_cast<uint64_t>(rv) * 11400714819323198485ULL;
      }
      for (const auto& [k, sv] : env.str_params) {
        (void)k;
        hash ^= str_hash(sv) * 2654435761u;
      }
      for (const auto& [k, rt] : env.typedefs) {
        (void)k;
        hash ^= (static_cast<size_t>(rt.width) * 2246822519u) ^ static_cast<size_t>(rt.kind) ^
                (str_hash(rt.type_name) * 11400714819323198485ULL);
      }
      for (const auto& [k, rt] : env.type_params) {
        (void)k;
        hash ^= (static_cast<size_t>(rt.width) * 2246822519u) ^ static_cast<size_t>(rt.kind) ^
                (str_hash(rt.type_name) * 11400714819323198485ULL);
      }
    }
    return {total_entries, hash};
  };
  for (int pass = 0; pass < 16; ++pass) {
    const auto before = class_env_fingerprint();
    for (size_t i = 0; i < design_.classes.size(); ++i) {
      PopulateClassLocalParamsAndTypedefs(design_.classes[i].id, *class_ast_by_id_[i]);
    }
    if (class_env_fingerprint() == before) {
      break;
    }
  }

  // 2. Link base classes (including parameterized base classes) & flatten inherited fields.
  auto link_base_classes = [&](size_t start_idx) {
    for (size_t i = start_idx; i < design_.classes.size(); ++i) {
      const lang::ClassDecl* cls = class_ast_by_id_[i];
      const ScopedClassCtx cls_guard(current_class_, design_.classes[i].id);
      const ScopedPkgCtx pkg_guard(
          current_pkg_ctx_, (i < class_pkg_by_id_.size()) ? class_pkg_by_id_[i] : std::string{});
      const ClassId base_id = ResolveBaseClassId(design_.classes[i].id, *cls);
      design_.classes[i].base_class = base_id;
      for (const lang::ClassBaseRef& extra : cls->extra_bases) {
        if (const ClassId eid = ResolveClassBaseRef(extra, std::nullopt); eid.IsValid()) {
          design_.classes[i].implemented_interfaces.push_back(eid);
        }
      }
      for (const lang::ClassBaseRef& iface : cls->implements_list) {
        if (const ClassId iid = ResolveClassBaseRef(iface, std::nullopt); iid.IsValid()) {
          design_.classes[i].implemented_interfaces.push_back(iid);
        }
      }
    }
  };
  link_base_classes(0u);
  // 2b. Re-run class localparam/typedef fixpoint now that `base_class` links are established so
  //     inherited localparams (`Derived::BASE_PARAM` or `localparam Y = BASE_PARAM + 1`) resolve
  //     before static fields and instance field flattening.
  for (int pass = 0; pass < 16; ++pass) {
    const auto before = class_env_fingerprint();
    const size_t prev_classes = design_.classes.size();
    for (size_t i = 0; i < design_.classes.size(); ++i) {
      PopulateClassLocalParamsAndTypedefs(design_.classes[i].id, *class_ast_by_id_[i]);
    }
    if (design_.classes.size() > prev_classes) {
      link_base_classes(prev_classes);
    }
    if (class_env_fingerprint() == before) {
      break;
    }
  }
  // 2a. Pre-register every class's own static fields first so base-class SignalIds are
  // order-independent regardless of class registration order (IEEE 1800-2023 §8.9 / §8.14).
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    const lang::ClassDecl* cls = class_ast_by_id_[i];
    const ScopedClassCtx cls_guard(current_class_, design_.classes[i].id);
    const ScopedPkgCtx pkg_guard(
        current_pkg_ctx_, (i < class_pkg_by_id_.size()) ? class_pkg_by_id_[i] : std::string{});
    for (const lang::VarDecl& f : cls->fields) {
      if (f.is_static) {
        RegisterClassStaticField(design_.classes[i], f);
      }
    }
  }
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    // Collect inheritance chain root -> derived.
    std::vector<size_t> chain;
    size_t cur = i;
    for (size_t guard = 0; guard < 32; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid()) {
        break;
      }
      cur = design_.classes[cur].base_class.Index();
    }
    // Inherit static fields nearest-base-first (derived -> parent -> grandparent) so intermediate
    // shadowing wins over distant ancestors, while derived's own static fields stay untouched.
    ir::SimClassDef& def = design_.classes[i];
    for (size_t ci : chain) {
      if (ci == i) {
        continue;
      }
      for (const auto& [sname, ssid] : design_.classes[ci].static_fields) {
        if (!def.static_fields.contains(sname)) {
          def.static_fields.emplace(sname, ssid);
          if (const auto sfait = design_.classes[ci].static_field_access.find(sname);
              sfait != design_.classes[ci].static_field_access.end()) {
            def.static_field_access.emplace(sname, sfait->second);
          }
          if (ci < class_field_types_.size()) {
            if (const auto cft_it = class_field_types_[ci].find(sname);
                cft_it != class_field_types_[ci].end()) {
              if (def.id.Index() >= class_field_types_.size()) {
                class_field_types_.resize(design_.classes.size());
              }
              class_field_types_[def.id.Index()].try_emplace(sname, cft_it->second);
            }
          }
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
      if (inst_guard.sidx.has_value()) {
        owner_sidx = *inst_guard.sidx;
      } else {
        owner_sidx.reset();
      }
      const size_t eval_sidx = owner_sidx.value_or(scopes_.size());
      for (const lang::VarDecl& f : cls_decl->fields) {
        if (f.is_static) {
          continue;
        }
        lang::ResolvedType frt = ResolveAstTypeQuick(f.type, owner_sidx);
        if (frt.struct_fields.empty() && f.type.kind == lang::BaseTypeKind::kNamed &&
            owner_inst != nullptr) {
          if (const auto* td = owner_inst->FindTypedef(f.type.type_name); td != nullptr) {
            frt = *td;
            ApplyPackedDims(frt, f.type, owner_sidx);
          }
        }
        if ((frt.struct_fields.empty() || !frt.is_tagged_union) &&
            (f.type.kind == lang::BaseTypeKind::kNamed ||
             f.type.kind == lang::BaseTypeKind::kUnionTagged ||
             f.type.kind == lang::BaseTypeKind::kStructPacked)) {
          const lang::ResolvedType full_rt = ResolveDataTypeFull(f.type, owner_sidx);
          if (full_rt.is_tagged_union ||
              (frt.struct_fields.empty() && !full_rt.struct_fields.empty())) {
            frt = full_rt;
          }
        }
        NormalizeUnpackedStructLayout(frt);
        ir::HvlKind hk = ClassifyHvlKind(frt, {}, owner_sidx);
        bool is_array = false;
        bool is_dyn_array = false;
        bool key_is_str = false;
        uint32_t key_w = 0u;
        bool key_sg = true;
        ClassId key_cid = ClassId::Invalid();
        std::optional<uint32_t> key_eid;
        const bool elem_is_str = (frt.kind == lang::BaseTypeKind::kString);
        uint32_t fixed_arr_sz = 0;
        int64_t fixed_arr_lo = 0;
        bool fixed_arr_desc = false;
        std::vector<const lang::RangeDim*> all_udims;
        for (const lang::RangeDim& ud : f.unpacked_dims) {
          all_udims.push_back(&ud);
        }
        if (const auto* td_udims = LookupTypedefUnpackedDims(f.type, owner_sidx);
            td_udims != nullptr) {
          for (const lang::RangeDim& ud : *td_udims) {
            all_udims.push_back(&ud);
          }
        }
        std::vector<ir::ClassFieldDim> fm_udims;
        fm_udims.reserve(all_udims.size());
        for (size_t d = 0u; d < all_udims.size(); ++d) {
          const lang::RangeDim& ud = *all_udims[d];
          ir::ClassFieldDim cfd;
          if (ud.kind == lang::RangeDim::Kind::kDynamic) {
            cfd.kind = ir::HvlKind::kDynArray;
            if (d == 0u) {
              hk = ir::HvlKind::kDynArray;
              is_array = true;
              is_dyn_array = true;
            }
          } else if (ud.kind == lang::RangeDim::Kind::kQueue) {
            cfd.kind = ir::HvlKind::kQueue;
            cfd.queue_capacity = QueueCapacity(std::span<const lang::RangeDim>(&ud, 1u), eval_sidx);
            if (d == 0u) {
              hk = ir::HvlKind::kQueue;
            }
          } else if (const auto aki = TryResolveAssocKeyDim(ud, owner_sidx); aki.has_value()) {
            cfd.kind = ir::HvlKind::kAssocArray;
            cfd.key_is_string = aki->is_string;
            cfd.key_width = aki->key_width;
            cfd.key_signed = aki->key_signed;
            cfd.key_class_id = aki->key_class_id;
            cfd.key_enum_id = aki->key_enum_id;
            if (d == 0u) {
              hk = ir::HvlKind::kAssocArray;
              key_is_str = aki->is_string;
              key_w = aki->key_width;
              key_sg = aki->key_signed;
              key_cid = aki->key_class_id;
              key_eid = aki->key_enum_id;
            }
          } else {
            cfd.kind = ir::HvlKind::kDynArray;
            if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
              cfd.fixed_size = static_cast<uint32_t>(EvalStaticLogic(*ud.msb, eval_sidx)
                                                         .value_or(Logic4::FromU64(32, 1))
                                                         .ToU64()
                                                         .value_or(1));
            } else if (ud.msb != nullptr && ud.lsb != nullptr) {
              const auto hi = static_cast<int64_t>(EvalStaticLogic(*ud.msb, eval_sidx)
                                                       .value_or(Logic4::Zero(32, true))
                                                       .Resize(64, true)
                                                       .ToU64()
                                                       .value_or(0));
              const auto lo = static_cast<int64_t>(EvalStaticLogic(*ud.lsb, eval_sidx)
                                                       .value_or(Logic4::Zero(32, true))
                                                       .Resize(64, true)
                                                       .ToU64()
                                                       .value_or(0));
              cfd.fixed_size = static_cast<uint32_t>(std::abs(hi - lo) + 1);
              cfd.fixed_lo = std::min(hi, lo);
              cfd.fixed_descending = (hi > lo);
            }
            if (d == 0u) {
              hk = ir::HvlKind::kDynArray;
              is_array = true;
              is_dyn_array = false;
              fixed_arr_sz = cfd.fixed_size;
              fixed_arr_lo = cfd.fixed_lo;
              fixed_arr_desc = cfd.fixed_descending;
            }
          }
          fm_udims.push_back(std::move(cfd));
        }
        ClassId fcid = ClassId::Invalid();
        if (hk == ir::HvlKind::kClassObject ||
            ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
              hk == ir::HvlKind::kAssocArray) &&
             frt.kind == lang::BaseTypeKind::kNamed)) {
          if (const auto fit = LookupClassByName(frt.type_name, owner_sidx); fit.has_value()) {
            fcid = *fit;
          }
        }
        ir::RandQualifier rqual = ir::RandQualifier::kNone;
        if (f.rand_qual == lang::AstRandQual::kRand) {
          rqual = ir::RandQualifier::kRand;
        } else if (f.rand_qual == lang::AstRandQual::kRandc) {
          rqual = ir::RandQualifier::kRandc;
        }
        Logic4 f_init = (is_array || hk != ir::HvlKind::kNone)
                            ? Logic4::Zero(64, false)
                            : ComputeStructDefaultInit(&f.type, frt, owner_sidx, f.name);
        std::string f_init_str;
        bool f_init_new = false;
        if (f.init != nullptr) {
          if (const auto* ne = std::get_if<lang::NewExpr>(&f.init->node); ne != nullptr) {
            f_init_new = true;
            if ((hk == ir::HvlKind::kSemaphore || hk == ir::HvlKind::kMailbox) &&
                !ne->args.empty() && ne->args[0] != nullptr) {
              if (auto cv = EvalStaticLogic(*ne->args[0], eval_sidx); cv.has_value()) {
                f_init = cv->Resize(64, true);
              }
            }
          } else if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&f.init->node);
                     sl != nullptr) {
            f_init_str = sl->value;
          } else if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&f.init->node);
                     rl != nullptr && frt.kind == lang::BaseTypeKind::kReal) {
            f_init = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
          } else if (hk == ir::HvlKind::kNone) {
            if (auto cv = EvalStaticLogic(*f.init, eval_sidx); cv.has_value()) {
              f_init = cv->Resize(frt.width, frt.is_signed);
            }
          }
        }
        const auto fidx = static_cast<uint32_t>(def.fields.size());
        def.field_index.insert_or_assign(f.name, fidx);
        if (!frt.struct_fields.empty() || !frt.packed_dims.empty() || frt.width > 1u ||
            frt.kind == lang::BaseTypeKind::kString || frt.msb != 0 || frt.lsb != 0) {
          if (def.id.Index() >= class_field_types_.size()) {
            class_field_types_.resize(design_.classes.size());
          }
          class_field_types_[def.id.Index()].insert_or_assign(f.name, frt);
        } else if (def.id.Index() < class_field_types_.size()) {
          class_field_types_[def.id.Index()].erase(f.name);
        }
        const std::optional<uint32_t> feid =
            (!is_array && hk == ir::HvlKind::kNone) ? RegisterEnumType(frt) : std::nullopt;
        std::vector<uint32_t> embedded_offs;
        std::vector<ir::HvlKind> embedded_kinds;
        CollectEmbeddedStructHandles(frt.struct_fields, 0u, embedded_offs, embedded_kinds);
        const ir::HvlKind leaf_hk = ClassifyHvlKind(frt, {});
        auto elem_kind = LookupInnerElemHvlKind(f.type, f.unpacked_dims, std::nullopt);
        if (elem_kind == ir::HvlKind::kNone && fm_udims.size() >= 2u) {
          elem_kind = fm_udims[1].kind;
        }
        // Other object arrays keep their concrete class_id for typed element assignments.
        if (elem_kind == ir::HvlKind::kNone && fm_udims.size() == 1u &&
            leaf_hk == ir::HvlKind::kProcess) {
          elem_kind = ir::HvlKind::kProcess;
        }
        uint32_t packed_dim_count = 0u;
        if (!frt.packed_dims.empty()) {
          packed_dim_count = static_cast<uint32_t>(frt.packed_dims.size());
        } else if (frt.kind != lang::BaseTypeKind::kByte &&
                   frt.kind != lang::BaseTypeKind::kShortint &&
                   frt.kind != lang::BaseTypeKind::kInt &&
                   frt.kind != lang::BaseTypeKind::kLongint &&
                   frt.kind != lang::BaseTypeKind::kInteger &&
                   frt.kind != lang::BaseTypeKind::kTime && frt.kind != lang::BaseTypeKind::kReal &&
                   frt.kind != lang::BaseTypeKind::kString &&
                   frt.kind != lang::BaseTypeKind::kChandle &&
                   frt.kind != lang::BaseTypeKind::kEvent &&
                   frt.kind != lang::BaseTypeKind::kVoid &&
                   (frt.width > 1u || frt.msb != 0 || frt.lsb != 0)) {
          packed_dim_count = 1u;
        }
        const uint32_t q_cap = !fm_udims.empty() ? fm_udims[0].queue_capacity : 0u;
        const uint32_t inner_q_cap =
            (fm_udims.size() >= 2u) ? fm_udims[1].queue_capacity
                                    : InnerQueueCapacity(f.type, f.unpacked_dims, std::nullopt);
        const bool elem_is_real = (frt.kind == lang::BaseTypeKind::kReal) && !fm_udims.empty();
        const bool elem_is_handle =
            !fm_udims.empty() && leaf_hk != ir::HvlKind::kNone && leaf_hk != ir::HvlKind::kString;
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
            .rand_qual = rqual,
            .is_array = is_array,
            .is_dynamic_array = is_dyn_array,
            .queue_capacity = q_cap,
            .elem_queue_capacity = inner_q_cap,
            .fixed_array_size = fixed_arr_sz,
            .fixed_array_lo = fixed_arr_lo,
            .fixed_array_descending = fixed_arr_desc,
            .elem_width = frt.width,
            .elem_signed = frt.is_signed,
            .hvl_key_is_string = key_is_str,
            .hvl_key_width = key_w,
            .hvl_key_signed = key_sg,
            .hvl_key_class_id = key_cid,
            .hvl_key_enum_id = key_eid,
            .hvl_elem_is_string = elem_is_str,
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
            .hvl_elem_is_real = elem_is_real,
            .hvl_elem_is_handle = elem_is_handle,
        });
      }
    }
  }
}

// `RegisterEnumType` and `ClassifyHvlKind` are implemented in `lower_class_lookup.cpp`.

uint32_t Lowerer::AddLocalSlot(LocalFrameBuilder& fb, std::string name,
                               const lang::ResolvedType& rt, Logic4 init,
                               const std::vector<lang::RangeDim>& unpacked_dims,
                               std::optional<size_t> sidx) {
  ir::HvlKind hk = ClassifyHvlKind(rt, {}, sidx);
  bool key_is_str = false;
  uint32_t key_w = 0u;
  bool key_sg = true;
  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  const bool elem_is_str = (rt.kind == lang::BaseTypeKind::kString);
  uint32_t fixed_arr_sz = 0;
  int64_t fixed_arr_lo = 0;
  bool fixed_arr_desc = false;
  if (!unpacked_dims.empty()) {
    const lang::RangeDim& ud = unpacked_dims[0];
    if (ud.kind == lang::RangeDim::Kind::kQueue) {
      hk = ir::HvlKind::kQueue;
    } else if (ud.kind == lang::RangeDim::Kind::kDynamic) {
      hk = ir::HvlKind::kDynArray;
    } else if (const auto aki = TryResolveAssocKeyDim(ud, sidx); aki.has_value()) {
      hk = ir::HvlKind::kAssocArray;
      key_is_str = aki->is_string;
      key_w = aki->key_width;
      key_sg = aki->key_signed;
      key_cid = aki->key_class_id;
      key_eid = aki->key_enum_id;
    } else {
      hk = ir::HvlKind::kDynArray;
      const size_t eval_sc = sidx.value_or(0);
      if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
        const auto sz = EvalStaticI64(*ud.msb, eval_sc).value_or(1);
        fixed_arr_sz = static_cast<uint32_t>(std::max<int64_t>(0, sz));
      } else if (ud.msb != nullptr && ud.lsb != nullptr) {
        const int64_t hi = EvalStaticI64(*ud.msb, eval_sc).value_or(0);
        const int64_t lo = EvalStaticI64(*ud.lsb, eval_sc).value_or(0);
        fixed_arr_sz = static_cast<uint32_t>(std::abs(hi - lo) + 1);
        fixed_arr_lo = std::min(hi, lo);
        fixed_arr_desc = (hi > lo);
      }
    }
  }
  ClassId cid = ClassId::Invalid();
  std::optional<uint32_t> cgid;
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       rt.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto cit = LookupClassByName(rt.type_name, sidx); cit.has_value()) {
      cid = *cit;
    }
  } else if (hk == ir::HvlKind::kCovergroup) {
    if (const auto git = design_.covergroup_by_name.find(rt.type_name);
        git != design_.covergroup_by_name.end()) {
      cgid = git->second;
    }
  }
  const std::optional<uint32_t> eid = RegisterEnumType(rt);
  const uint32_t slot = fb.AddSlot(std::move(name), rt, std::move(init), hk, cid, eid, cgid);
  ir::LocalSlotMeta& meta = (*fb.slots)[slot];
  meta.hvl_elem_width = rt.width;
  meta.hvl_elem_signed = rt.is_signed;
  meta.hvl_elem_four_state = rt.four_state;
  meta.hvl_key_is_string = key_is_str;
  meta.hvl_key_width = key_w;
  meta.hvl_key_signed = key_sg;
  meta.hvl_key_class_id = key_cid;
  meta.hvl_key_enum_id = key_eid;
  meta.hvl_elem_is_string = elem_is_str;
  meta.hvl_elem_is_real = (rt.kind == lang::BaseTypeKind::kReal) && !unpacked_dims.empty();
  meta.is_real = (rt.kind == lang::BaseTypeKind::kReal) && unpacked_dims.empty();
  meta.queue_capacity = QueueCapacity(unpacked_dims, sidx.value_or(0));
  meta.fixed_array_size = fixed_arr_sz;
  meta.fixed_array_lo = fixed_arr_lo;
  meta.fixed_array_descending = fixed_arr_desc;
  CollectEmbeddedStructHandles(rt.struct_fields, 0u, meta.embedded_handle_offsets,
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
    entry_fb.slots = &init_locals;
    entry_fb.static_signals = gi.local_static_signals;
    entry_fb.static_types = gi.local_static_types;
    entry_fb.local_val_params = gi.local_val_params;
    const ScopedActiveLocalFrame fb_guard(&entry_fb);
    const ir::SimSignal& s = design_.signals[gi.signal.Index()];
    ir::IrLvalue lhs{
        .target = ir::SignalLval{.signal = gi.signal, .slice = std::nullopt},
        .width = s.width,
        .is_signed = s.is_signed,
        .four_state = s.four_state,
        .is_real = s.is_real,
        .hvl_kind = s.hvl_kind,
        .class_id = s.class_id,
        .enum_id = s.enum_id,
    };
    Result<ir::IrExprPtr> rhs_res;
    if (const auto* ne = std::get_if<lang::NewExpr>(&gi.decl->init->node); ne != nullptr) {
      rhs_res = LowerNewExpr(*ne, lhs, *gi.decl->init, gi.scope_idx, &entry_fb, gi.pkg_name,
                             gi.decl->loc);
    } else if (IsCollectionLiteral(*gi.decl->init, lhs.hvl_kind)) {
      rhs_res = LowerCollectionLiteral(*gi.decl->init, lhs, gi.scope_idx, &entry_fb, gi.pkg_name,
                                       gi.decl->loc);
    } else {
      rhs_res = LowerExpr(*gi.decl->init, gi.scope_idx, &entry_fb, nullptr, gi.pkg_name);
      if (rhs_res.has_value() && lhs.hvl_kind == ir::HvlKind::kQueue && *rhs_res != nullptr) {
        if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>((*rhs_res)->node);
            clit != nullptr) {
          clit->kind = ir::HvlKind::kQueue;
        }
      }
    }
    if (!rhs_res.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(rhs_res).error());
      }
      RecordLowerError(rhs_res.error());
      continue;
    }
    init_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::AssignIrStmt{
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
