/**
 * @file lower_uvm_class_static.cpp
 * @brief Class-scoped static member/method resolution (`Class#(T)::member`) and associative-array
 * key typing.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::optional<ClassId> Lowerer::ResolveScopedClassTarget(const lang::IdentExpr& id,
                                                         std::optional<size_t> sidx,
                                                         SourceLoc loc) const {
  return ResolveScopedClassChain(id.scope_chain, id.package_scope, sidx, loc);
}

std::optional<ClassId> Lowerer::ResolveScopedClassChain(
    const std::vector<lang::ScopeSegment>& scope_chain, std::string_view package_scope,
    std::optional<size_t> sidx, SourceLoc loc) const {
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
  std::string explicit_pkg;
  // Skip optional leading package qualifier (`uvm_pkg::uvm_factory::get`, `pkg::MyAlias::LCL`).
  if (segs.size() >= 2u && (segs[0]->name == "$unit" || elab_.packages.contains(segs[0]->name)) &&
      segs[0]->param_args.empty()) {
    explicit_pkg = segs[0]->name;
    idx = 1;
  }

  // Resolve first class segment.
  std::string first_name = segs[idx]->name;
  std::string fallback_base;
  if (!segs[idx]->param_args.empty()) {
    fallback_base = segs[idx]->name;
    const std::string spec_base =
        explicit_pkg.empty() ? segs[idx]->name : (explicit_pkg + "::" + segs[idx]->name);
    first_name = ResolveClassSpecMangledName(spec_base, segs[idx]->param_args, sidx);
  } else if (explicit_pkg.empty() && current_class_.IsValid()) {
    bool resolved_in_cls = false;
    ClassId probe = current_class_;
    for (uint32_t guard = 0; guard < 32u && probe.IsValid(); ++guard) {
      if (probe.Index() < class_param_envs_.size()) {
        const ClassParamEnv& penv = class_param_envs_[probe.Index()];
        if (const auto tdit = penv.typedefs.find(first_name); tdit != penv.typedefs.end()) {
          first_name = tdit->second.type_name;
          if (const size_t hash_pos = first_name.find('#'); hash_pos != std::string::npos) {
            fallback_base = first_name.substr(0, hash_pos);
          }
          resolved_in_cls = true;
          break;
        }
        if (const auto tpit = penv.type_params.find(first_name); tpit != penv.type_params.end()) {
          first_name = tpit->second.type_name;
          if (const size_t hash_pos = first_name.find('#'); hash_pos != std::string::npos) {
            fallback_base = first_name.substr(0, hash_pos);
          }
          resolved_in_cls = true;
          break;
        }
      }
      probe = design_.classes[probe.Index()].base_class;
    }
    if (!resolved_in_cls) {
      if (auto enc_rt = LookupEnclosingClassType(current_class_, first_name);
          enc_rt.has_value() && !enc_rt->type_name.empty()) {
        first_name = enc_rt->type_name;
        if (const size_t hash_pos = first_name.find('#'); hash_pos != std::string::npos) {
          fallback_base = first_name.substr(0, hash_pos);
        }
      }
    }
  }
  std::optional<ClassId> found_cid = LookupClassByName(first_name, sidx, explicit_pkg);
  if (!found_cid.has_value() && !fallback_base.empty()) {
    found_cid = LookupClassByName(fallback_base, sidx, explicit_pkg);
  }
  if (!found_cid.has_value() && explicit_pkg.empty()) {
    // Resolve block-local and scope-local typedef aliases (e.g. `typedef D#(8) alias_t;
    // alias_t::new()`).
    auto try_resolved_type = [&](const lang::ResolvedType& rt) -> bool {
      if (rt.kind != lang::BaseTypeKind::kNamed || rt.type_name.empty())
        return false;
      found_cid = LookupClassByName(rt.type_name, sidx);
      if (!found_cid.has_value()) {
        if (const size_t hp = rt.type_name.find('#'); hp != std::string::npos)
          found_cid = LookupClassByName(rt.type_name.substr(0u, hp), sidx);
      }
      return found_cid.has_value();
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
    // Resolve package-scope or unit-scope typedef aliases (including multi-hop chains up to 16
    // hops, e.g. `typedef bus_seq_item#(my_cfg) base_t; typedef base_t my_t; pkg::my_t::LCL_BASE`).
    std::string cur_name = first_name;
    std::string cur_pkg = explicit_pkg;
    std::unordered_set<std::string> visited_td;
    for (uint32_t hop = 0u; hop < 16u && !found_cid.has_value(); ++hop) {
      if (!visited_td.insert(cur_pkg + "::" + cur_name).second) {
        break;
      }
      const lang::TypedefDecl* matched_td = nullptr;
      std::string td_pkg;
      auto find_in_pkg = [&](const std::string& p, bool allow_unexp) -> bool {
        std::unordered_set<std::string> pvis;
        return VisitPackageGraph(elab_, p, cur_name, pvis, 0u, allow_unexp,
                                 [&](const std::string& pkg) {
                                   if (const auto pit = pkg_typedef_asts_by_pkg_.find(pkg);
                                       pit != pkg_typedef_asts_by_pkg_.end()) {
                                     if (const auto tdit = pit->second.find(cur_name);
                                         tdit != pit->second.end() && tdit->second != nullptr) {
                                       matched_td = tdit->second;
                                       td_pkg = (pkg == "$unit") ? std::string{} : pkg;
                                       return true;
                                     }
                                   }
                                   return false;
                                 });
      };
      if (!cur_pkg.empty()) {
        (void)find_in_pkg(cur_pkg, false);
      } else {
        if (!current_pkg_ctx_.empty()) {
          (void)find_in_pkg(current_pkg_ctx_, true);
        }
        if (matched_td == nullptr && current_class_.IsValid() &&
            current_class_.Index() < class_pkg_by_id_.size() &&
            !class_pkg_by_id_[current_class_.Index()].empty()) {
          (void)find_in_pkg(class_pkg_by_id_[current_class_.Index()], true);
        }
        if (matched_td == nullptr) {
          if (const auto git = pkg_typedef_ast_by_name_.find(cur_name);
              git != pkg_typedef_ast_by_name_.end() && git->second != nullptr) {
            matched_td = git->second;
            for (const auto& [pname, td_map] : pkg_typedef_asts_by_pkg_) {
              if (const auto tdit = td_map.find(cur_name);
                  tdit != td_map.end() && tdit->second == matched_td) {
                td_pkg = (pname == "$unit") ? std::string{} : pname;
                break;
              }
            }
          }
        }
      }
      if (matched_td != nullptr && matched_td->type.kind == lang::BaseTypeKind::kNamed &&
          !matched_td->type.type_name.empty()) {
        if (!matched_td->type.class_param_args.empty()) {
          const ScopedPkgCtx pg(current_pkg_ctx_, !td_pkg.empty() ? td_pkg : current_pkg_ctx_);
          const std::string spec_base =
              matched_td->type.package_name.empty()
                  ? std::string(matched_td->type.type_name)
                  : (matched_td->type.package_name + "::" + matched_td->type.type_name);
          const std::string mangled =
              ResolveClassSpecMangledName(spec_base, matched_td->type.class_param_args, sidx);
          if (const auto mit = LookupClassByName(mangled, sidx); mit.has_value()) {
            found_cid = mit;
            break;
          }
        }
        if (!matched_td->type.package_name.empty()) {
          if (const auto bit = LookupClassByName(matched_td->type.type_name, sidx,
                                                 matched_td->type.package_name);
              bit.has_value()) {
            found_cid = bit;
            break;
          }
        } else {
          const ScopedPkgCtx pg(current_pkg_ctx_, !td_pkg.empty() ? td_pkg : current_pkg_ctx_);
          if (const auto bit = LookupClassByName(matched_td->type.type_name, sidx);
              bit.has_value()) {
            found_cid = bit;
            break;
          }
        }
        cur_name = std::string(StripPkgPrefix(matched_td->type.type_name));
        cur_pkg = !matched_td->type.package_name.empty() ? matched_td->type.package_name : td_pkg;
        continue;
      }
      const lang::ResolvedType* found_rt = nullptr;
      if (!cur_pkg.empty()) {
        if (cur_pkg == "$unit" && elab_.unit_scope != nullptr) {
          if (const auto it = elab_.unit_scope->typedefs.find(cur_name);
              it != elab_.unit_scope->typedefs.end()) {
            found_rt = &it->second;
          }
        } else if (const auto pit = elab_.package_typedefs.find(cur_pkg);
                   pit != elab_.package_typedefs.end()) {
          if (const auto it = pit->second.find(cur_name); it != pit->second.end()) {
            found_rt = &it->second;
          }
        }
      } else if (const auto ait = all_package_typedefs_.find(cur_name);
                 ait != all_package_typedefs_.end()) {
        found_rt = ait->second;
      }
      if (found_rt != nullptr && found_rt->kind == lang::BaseTypeKind::kNamed &&
          !found_rt->type_name.empty() && found_rt->type_name != cur_name) {
        if (const auto cid_opt = LookupClassByName(found_rt->type_name, sidx, cur_pkg);
            cid_opt.has_value()) {
          found_cid = cid_opt;
          break;
        }
        cur_name = found_rt->type_name;
        cur_pkg.clear();
        continue;
      }
      break;
    }
  }
  if (!found_cid.has_value()) {
    return std::nullopt;
  }
  if (segs[idx]->param_args.empty() && found_cid->Index() < class_ast_by_id_.size() &&
      found_cid->Index() < class_param_envs_.size()) {
    const lang::ClassDecl* fcls = class_ast_by_id_[found_cid->Index()];
    const bool in_own_cls = current_class_.IsValid() &&
                            current_class_.Index() < class_ast_by_id_.size() &&
                            class_ast_by_id_[current_class_.Index()] == fcls;
    const bool explicit_empty_spec = in_own_cls && loc.line != 0u && class_syntax_indexed_ &&
                                     !bare_class_scopes_.contains({loc.file, loc.line, loc.column});
    const bool bare_self_name =
        (first_name == segs[idx]->name && fcls != nullptr && segs[idx]->name == fcls->name);
    if (fcls && !fcls->params.empty() &&
        (IsUnspecializedTemplate(*found_cid) || (in_own_cls && bare_self_name))) {
      if (in_own_cls && !explicit_empty_spec)
        found_cid = current_class_;
      else if (IsUnspecializedTemplate(*found_cid) && AllClassParamsHaveDefaults(*fcls)) {
        const std::string canon = FormatCanonicalClassSpecName(
            design_.classes[found_cid->Index()].name, *fcls, class_param_envs_[found_cid->Index()]);
        if (const auto sit = design_.class_by_name.find(canon); sit != design_.class_by_name.end())
          found_cid = sit->second;
      }
    }
  }
  ClassId cur = *found_cid;
  ++idx;
  // Walk nested typedef segments (`alu_tx::type_id::create`).
  while (idx < segs.size()) {
    const std::string& mem = segs[idx]->name;
    std::optional<ClassId> next;
    for (ClassId probe = cur; probe.IsValid(); probe = design_.classes[probe.Index()].base_class) {
      if (probe.Index() < class_param_envs_.size()) {
        const ClassParamEnv& penv = class_param_envs_[probe.Index()];
        if (const auto tdit = penv.typedefs.find(mem); tdit != penv.typedefs.end()) {
          if (const auto nit = design_.class_by_name.find(tdit->second.type_name);
              nit != design_.class_by_name.end()) {
            next = nit->second;
            break;
          }
          if (const size_t hash_pos = tdit->second.type_name.find('#');
              hash_pos != std::string::npos)
            if (const auto bit =
                    design_.class_by_name.find(tdit->second.type_name.substr(0, hash_pos));
                bit != design_.class_by_name.end()) {
              next = bit->second;
              break;
            }
        }
        if (const auto tpit = penv.type_params.find(mem); tpit != penv.type_params.end())
          if (const auto nit = design_.class_by_name.find(tpit->second.type_name);
              nit != design_.class_by_name.end()) {
            next = nit->second;
            break;
          }
      }
      if (probe.Index() < design_.classes.size()) {
        const std::string nested_base = design_.classes[probe.Index()].name + "::" + mem;
        const std::string nested_key =
            segs[idx]->param_args.empty()
                ? nested_base
                : ResolveClassSpecMangledName(nested_base, segs[idx]->param_args, sidx);
        if (const auto ncid = LookupClassByName(nested_key, sidx)) {
          next = ncid;
          break;
        }
      }
    }
    if (!next)
      return std::nullopt;
    cur = *next, ++idx;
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
    if (!IsUnspecializedTemplate(current_class_)) {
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
  const auto cid = ResolveScopedClassTarget(id, sidx, loc);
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
      if (const auto rit = penv.real_params.find(id.name); rit != penv.real_params.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(
                                      64u, std::bit_cast<uint64_t>(rit->second), false),
                                  .is_real = true},
            .loc = loc,
        });
      }
      if (const auto ait = penv.array_params.find(id.name); ait != penv.array_params.end()) {
        return LowerClassConstArrayToCollection(ait->second, loc);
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

std::optional<Lowerer::AssocKeyInfo> Lowerer::TryResolveAssocArrayExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    const std::string& pkg_ctx) const {
  auto from_sig = [](const ir::SimSignal& s) -> std::optional<AssocKeyInfo> {
    if (s.hvl_kind != ir::HvlKind::kAssocArray)
      return std::nullopt;
    return AssocKeyInfo{s.hvl_key_is_string, s.hvl_key_width,   s.hvl_key_signed,
                        s.hvl_key_class_id,  s.hvl_key_enum_id, s.hvl_elem_kind};
  };
  auto from_field = [](const ir::ClassFieldMeta& fm) -> std::optional<AssocKeyInfo> {
    if (fm.hvl_kind != ir::HvlKind::kAssocArray)
      return std::nullopt;
    return AssocKeyInfo{fm.hvl_key_is_string, fm.hvl_key_width,   fm.hvl_key_signed,
                        fm.hvl_key_class_id,  fm.hvl_key_enum_id, fm.hvl_elem_kind};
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
          return AssocKeyInfo{m.hvl_key_is_string, m.hvl_key_width,   m.hvl_key_signed,
                              m.hvl_key_class_id,  m.hvl_key_enum_id, m.hvl_elem_kind};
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
      if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
        return from_sig(design_.signals[sid->Index()]);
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

Result<double> Lowerer::EvalStaticReal(const lang::Expr& e, size_t sidx,
                                       const LocalFrameBuilder* fb) const {
  auto logic_to_double = [](const Logic4& lv) -> std::optional<double> {
    if (!lv.IsKnown())
      return std::nullopt;
    const auto u = lv.Resize(64u, lv.IsSigned()).ToU64();
    return !u ? std::nullopt
              : std::optional<double>(lv.IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                                    : static_cast<double>(*u));
  };
  auto cv_to_double = [&](const lang::ConstValue& cv) -> std::optional<double> {
    if (const auto* rv = std::get_if<double>(&cv))
      return *rv;
    return std::holds_alternative<Logic4>(cv) ? logic_to_double(std::get<Logic4>(cv))
                                              : std::nullopt;
  };
  if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&e.node))
    return rl->value;
  if (const auto* tl = std::get_if<lang::TimeLiteralExpr>(&e.node)) {
    const auto opt_sidx = (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
    const ParsedTimeLiteral parsed = EvalTimeLiteral(tl->raw, opt_sidx);
    return parsed.is_real ? parsed.real_units : static_cast<double>(parsed.int_units);
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node)) {
    const bool unqualified = id->package_scope.empty() && id->scope_chain.empty();
    const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
    bool non_real_hit = false;
    auto non_real_err = [&]() {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, "non-real parameter", e.loc));
    };
    if (unqualified && eff_fb != nullptr) {
      if (const auto rit = eff_fb->local_real_params.find(id->name);
          rit != eff_fb->local_real_params.end())
        return rit->second;
      if (const auto vit = eff_fb->local_val_params.find(id->name);
          vit != eff_fb->local_val_params.end()) {
        if (auto dv = logic_to_double(vit->second))
          return *dv;
        return non_real_err();
      }
      if (eff_fb->local_str_params.contains(id->name) ||
          eff_fb->local_array_params.contains(id->name))
        return non_real_err();
      if (eff_fb->slot_by_name.contains(id->name) || eff_fb->static_signals.contains(id->name) ||
          eff_fb->static_arrays.contains(id->name))
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "non-constant local variable", e.loc));
    }
    auto lookup_cls = [&](ClassId start, bool stop_on_field) -> Result<std::optional<double>> {
      for (uint32_t d = 0u; d < 32u && start.IsValid(); ++d) {
        if (start.Index() < class_param_envs_.size()) {
          const ClassParamEnv& penv = class_param_envs_[start.Index()];
          if (const auto rit = penv.real_params.find(id->name); rit != penv.real_params.end())
            return std::optional<double>{rit->second};
          if (const auto vit = penv.val_params.find(id->name); vit != penv.val_params.end()) {
            if (auto dv = logic_to_double(vit->second))
              return dv;
            return non_real_err();
          }
          if (penv.str_params.contains(id->name) || penv.array_params.contains(id->name))
            return non_real_err();
        }
        if (start.Index() >= design_.classes.size())
          break;
        const ir::SimClassDef& cls = design_.classes[start.Index()];
        if (stop_on_field &&
            (cls.field_index.contains(id->name) || cls.static_fields.contains(id->name)))
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-constant class field", e.loc));
        start = cls.base_class;
      }
      return std::optional<double>{std::nullopt};
    };
    auto find_in = [&](const auto& m) -> std::optional<double> {
      const auto it = m.find(id->name);
      if (it == m.end())
        return std::nullopt;
      if (auto dv = cv_to_double(it->second))
        return dv;
      non_real_hit = true;
      return std::nullopt;
    };
    std::unordered_set<std::string> visited_pkgs;
    auto lookup_pkg = [&](const std::string& pname, bool allow_unexp) -> std::optional<double> {
      if (allow_unexp)
        visited_pkgs.clear();
      std::optional<double> found;
      (void)VisitPackageGraph(
          elab_, pname, id->name, visited_pkgs, 0u, allow_unexp, [&](const std::string& p) {
            if (p == "$unit") {
              if ((found = find_in(unit_params_)).has_value() || non_real_hit)
                return true;
              if (elab_.unit_scope != nullptr) {
                if ((found = find_in(elab_.unit_scope->params)).has_value() || non_real_hit)
                  return true;
                if (elab_.unit_scope->aggregate_params.contains(id->name) ||
                    elab_.unit_scope->array_params.contains(id->name)) {
                  non_real_hit = true;
                  return true;
                }
                if (const auto it = elab_.unit_scope->enum_constants.find(id->name);
                    it != elab_.unit_scope->enum_constants.end())
                  return (found = logic_to_double(it->second)).has_value();
              }
              if (const auto it = elab_.unit_enums.find(id->name); it != elab_.unit_enums.end())
                return (found = logic_to_double(it->second)).has_value();
              return false;
            }
            if (const auto pit = elab_.package_params.find(p); pit != elab_.package_params.end()) {
              if ((found = find_in(pit->second)).has_value() || non_real_hit)
                return true;
            }
            if (const auto apit = elab_.package_aggregate_params.find(p);
                apit != elab_.package_aggregate_params.end() && apit->second.contains(id->name)) {
              non_real_hit = true;
              return true;
            }
            if (const auto eit = elab_.package_enums.find(p); eit != elab_.package_enums.end()) {
              if (const auto vit = eit->second.find(id->name); vit != eit->second.end())
                return (found = logic_to_double(vit->second)).has_value();
            }
            return false;
          });
      return found;
    };
    auto lookup_imports = [&](const auto& imps) -> std::optional<double> {
      std::optional<double> found;
      (void)ForEachImportPkg(&imps, id->name, [&](const std::string& p) {
        return (found = lookup_pkg(p, false)).has_value() || non_real_hit;
      });
      return found;
    };
    if (!unqualified) {
      const auto opt_sidx = (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
      if (const auto cid = ResolveScopedClassTarget(*id, opt_sidx)) {
        SVPP_ASSIGN_OR_RETURN(auto cr, lookup_cls(*cid, false));
        if (cr)
          return *cr;
      }
      if (!id->package_scope.empty()) {
        if (auto dv = lookup_pkg(id->package_scope, false))
          return *dv;
        if (non_real_hit)
          return non_real_err();
      }
    } else {
      std::optional<double> local_imp_dv;
      if (ForEachLocalImportPkg(
              id->name,
              [&](const std::string& p) {
                return (local_imp_dv = lookup_pkg(p, false)).has_value() || non_real_hit;
              },
              eff_fb))
        return non_real_hit ? non_real_err() : Result<double>(*local_imp_dv);
      if (current_class_.IsValid()) {
        SVPP_ASSIGN_OR_RETURN(auto cr, lookup_cls(current_class_, true));
        if (cr)
          return *cr;
        if (auto enc_r = LookupEnclosingRealParam(current_class_, id->name); enc_r.has_value())
          return *enc_r;
        if (current_class_.Index() < class_owner_inst_by_id_.size()) {
          if (const auto* owner = class_owner_inst_by_id_[current_class_.Index()]) {
            const auto& ob = owner->Body();
            if (auto dv = find_in(ob.params))
              return *dv;
            if (non_real_hit || ob.aggregate_params.contains(id->name) ||
                ob.array_params.contains(id->name))
              return non_real_err();
            if (const auto eit = ob.enum_constants.find(id->name); eit != ob.enum_constants.end())
              if (auto dv = logic_to_double(eit->second))
                return *dv;
          }
        }
      }
      const std::string eff_pkg =
          !current_pkg_ctx_.empty()
              ? current_pkg_ctx_
              : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[current_class_.Index()]
                     : std::string{});
      if (auto dv = lookup_pkg(eff_pkg, true))
        return *dv;
      if (non_real_hit)
        return non_real_err();
      ClassId walk = current_class_;
      for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
        if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
          if (auto dv = lookup_imports(class_ast_by_id_[walk.Index()]->imports))
            return *dv;
          if (non_real_hit)
            return non_real_err();
        }
        if (walk.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[walk.Index()].empty()) {
          if (auto dv = lookup_pkg(class_pkg_by_id_[walk.Index()], false))
            return *dv;
          if (non_real_hit)
            return non_real_err();
        }
        if (walk.Index() >= design_.classes.size())
          break;
        walk = design_.classes[walk.Index()].base_class;
      }
      const bool allow_scope =
          sidx < scopes_.size() && eff_pkg.empty() &&
          (!current_class_.IsValid() ||
           (current_class_.Index() < class_owner_inst_by_id_.size() &&
            class_owner_inst_by_id_[current_class_.Index()] == scopes_[sidx].elab));
      if (allow_scope) {
        if (active_gen_ctx_ != nullptr) {
          if (auto dv = find_in(active_gen_ctx_->params))
            return *dv;
          if (non_real_hit || active_gen_ctx_->aggregate_params.contains(id->name) ||
              active_gen_ctx_->array_params.contains(id->name))
            return non_real_err();
        }
        if (LookupScopeSignal(sidx, id->name).has_value() ||
            LookupScopeArray(sidx, id->name).has_value() ||
            scopes_[sidx].inout_aliases.contains(id->name))
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-constant signal", e.loc));
        if (const auto* se = scopes_[sidx].elab) {
          const auto& sb = se->Body();
          if (auto dv = find_in(sb.params))
            return *dv;
          if (non_real_hit || sb.aggregate_params.contains(id->name) ||
              sb.array_params.contains(id->name))
            return non_real_err();
          if (const auto eit = sb.enum_constants.find(id->name); eit != sb.enum_constants.end())
            if (auto dv = logic_to_double(eit->second))
              return *dv;
          if (se->decl != nullptr)
            for (const lang::ModuleItem& item : se->decl->items)
              if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                  imp && (imp->symbol_name == "*" || imp->symbol_name == id->name)) {
                if (auto dv = lookup_pkg(imp->package_name, false))
                  return *dv;
                if (non_real_hit)
                  return non_real_err();
              }
        }
      }
      if (eff_pkg.empty()) {
        if (auto uv = lookup_pkg("$unit", true))
          return *uv;
        if (non_real_hit)
          return non_real_err();
        if (auto dv = lookup_imports(elab_.unit_imports))
          return *dv;
        if (non_real_hit)
          return non_real_err();
      }
    }
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node); u && u->operand) {
    SVPP_ASSIGN_OR_RETURN(const double v, EvalStaticReal(*u->operand, sidx, fb));
    if (u->op == lang::UnaryOp::kPlus)
      return v;
    if (u->op == lang::UnaryOp::kMinus)
      return -v;
    if (u->op == lang::UnaryOp::kLogNot)
      return (v == 0.0) ? 1.0 : 0.0;
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node); b && b->lhs && b->rhs) {
    if (b->op == lang::BinaryOp::kDiv &&
        !std::holds_alternative<lang::TimeLiteralExpr>(b->lhs->node) &&
        !std::holds_alternative<lang::TimeLiteralExpr>(b->rhs->node)) {
      if (auto lv = EvalStaticLogic(e, sidx, fb))
        if (auto dv = logic_to_double(*lv))
          return *dv;
    }
    SVPP_ASSIGN_OR_RETURN(const double l, EvalStaticReal(*b->lhs, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(const double r, EvalStaticReal(*b->rhs, sidx, fb));
    using Op = lang::BinaryOp;
    if (b->op == Op::kAdd)
      return l + r;
    if (b->op == Op::kSub)
      return l - r;
    if (b->op == Op::kMul)
      return l * r;
    if (b->op == Op::kDiv)
      return (r == 0.0) ? Result<double>(std::unexpected(Error::Make(
                              ErrorCode::kElaboration, "constant real division by zero", e.loc)))
                        : Result<double>(l / r);
    if (b->op == Op::kPow)
      return std::pow(l, r);
    if (b->op == Op::kEq || b->op == Op::kNeq || b->op == Op::kLt || b->op == Op::kLe ||
        b->op == Op::kGt || b->op == Op::kGe || b->op == Op::kLogAnd || b->op == Op::kLogOr) {
      const bool ok = (b->op == Op::kEq)       ? (l == r)
                      : (b->op == Op::kNeq)    ? (l != r)
                      : (b->op == Op::kLt)     ? (l < r)
                      : (b->op == Op::kLe)     ? (l <= r)
                      : (b->op == Op::kGt)     ? (l > r)
                      : (b->op == Op::kGe)     ? (l >= r)
                      : (b->op == Op::kLogAnd) ? (l != 0.0 && r != 0.0)
                                               : (l != 0.0 || r != 0.0);
      return ok ? 1.0 : 0.0;
    }
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&e.node);
      t && t->cond && t->then_expr && t->else_expr) {
    SVPP_ASSIGN_OR_RETURN(const double c, EvalStaticReal(*t->cond, sidx, fb));
    return EvalStaticReal(c != 0.0 ? *t->then_expr : *t->else_expr, sidx, fb);
  }
  if (const auto* cast = std::get_if<lang::CastExpr>(&e.node); cast && cast->operand) {
    const bool is_dt_real = cast->target_data_type != nullptr &&
                            cast->target_data_type->kind == lang::BaseTypeKind::kReal;
    if (cast->target_type == "shortreal" || (is_dt_real && cast->target_data_type->is_shortreal)) {
      SVPP_ASSIGN_OR_RETURN(const double v, EvalStaticReal(*cast->operand, sidx, fb));
      return static_cast<double>(static_cast<float>(v));
    }
    if (cast->target_type == "real" || cast->target_type == "realtime" || is_dt_real)
      return EvalStaticReal(*cast->operand, sidx, fb);
    if (cast->target_type == "int" || cast->target_type == "integer" ||
        cast->target_type == "longint" || cast->target_type == "shortint" ||
        cast->target_type == "byte") {
      SVPP_ASSIGN_OR_RETURN(const double v, EvalStaticReal(*cast->operand, sidx, fb));
      return std::round(v);
    }
  }
  if (std::holds_alternative<lang::MemberExpr>(e.node)) {
    const auto opt_sidx = (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
    if (const auto agg = TryEvalAggregateMember(e, opt_sidx, fb); agg.has_value()) {
      if (const auto* dv = agg->AsDouble(); dv != nullptr) return *dv;
      if (const auto* lv = agg->AsLogic(); lv != nullptr)
        if (auto d = logic_to_double(*lv)) return *d;
    }
  }
  if (auto lv = EvalStaticLogic(e, sidx, fb))
    if (auto dv = logic_to_double(*lv))
      return *dv;
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "non-constant real expression", e.loc));
}

}  // namespace svpp::frontend::detail
