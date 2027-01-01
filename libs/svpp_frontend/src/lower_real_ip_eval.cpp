/**
 * @file lower_real_ip_eval.cpp
 * @brief Compile-time static constant evaluation (`EvalStaticLogic`, `EvalStaticI64`,
 * `EvalStaticLogicRealIp`) supporting cross-class localparams, 64-bit arithmetic/shifts,
 * constant part-selects/bit-selects, and casts.
 */
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::optional<Result<Logic4>> TryEvalLocalArrayParamElem(
    const LocalFrameBuilder* fb, const lang::IdentExpr& bid, const lang::Expr& idx_expr,
    const void* ctx, Result<int64_t> (*eval_i64)(const void*, const lang::Expr&));

namespace {

uint32_t Clog2U64(uint64_t v) noexcept {
  return (v <= 1u) ? 0u : static_cast<uint32_t>(std::bit_width(v - 1u));
}

}  // namespace

void Lowerer::LookupParamPackedBounds(const lang::IdentExpr& id, size_t sidx, int32_t& out_lsb,
                                      bool& out_desc) const {
  out_lsb = 0;
  out_desc = true;
  auto apply_rt = [&](const lang::ResolvedType& rt) -> bool {
    if (!rt.packed_dims.empty()) {
      out_lsb = rt.packed_dims[0].second;
      out_desc = (rt.packed_dims[0].first >= rt.packed_dims[0].second);
      return true;
    }
    if (rt.msb != 0 || rt.lsb != 0) {
      out_lsb = rt.lsb;
      out_desc = (rt.msb >= rt.lsb);
      return true;
    }
    return false;
  };
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  auto lookup_in_class_chain = [&](ClassId start) -> bool {
    ClassId walk = start;
    for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
      if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
        const lang::ClassDecl* cls = class_ast_by_id_[walk.Index()];
        const ScopedClassCtx cls_guard(current_class_, walk);
        const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (walk.Index() < class_pkg_by_id_.size())
                                                           ? class_pkg_by_id_[walk.Index()]
                                                           : std::string{});
        for (const lang::ParamDecl& lp : cls->local_params) {
          if (!lp.is_type_param && lp.name == id.name) {
            (void)apply_rt(ResolveAstTypeQuick(lp.type, opt_sidx));
            return true;
          }
        }
        for (const lang::ParamDecl& p : cls->params) {
          if (!p.is_type_param && p.name == id.name) {
            (void)apply_rt(ResolveAstTypeQuick(p.type, opt_sidx));
            return true;
          }
        }
      }
      if (walk.Index() >= design_.classes.size()) {
        break;
      }
      walk = design_.classes[walk.Index()].base_class;
    }
    return false;
  };
  auto check_pkg_pt = [&](const std::string& pname) -> bool {
    if (pname == "$unit") {
      if (elab_.unit_scope != nullptr) {
        if (const auto it = elab_.unit_scope->param_types.find(id.name);
            it != elab_.unit_scope->param_types.end()) {
          return apply_rt(it->second);
        }
      }
      return false;
    }
    if (const auto pit = elab_.package_param_types.find(pname);
        pit != elab_.package_param_types.end()) {
      if (const auto it = pit->second.find(id.name); it != pit->second.end()) {
        return apply_rt(it->second);
      }
    }
    return false;
  };

  std::unordered_set<std::string> visited;
  auto search_pkg = [&](const std::string& pname, bool allow_unexp) {
    if (allow_unexp) {
      visited.clear();
    }
    return VisitPackageGraph(elab_, pname, id.name, visited, 0u, allow_unexp, check_pkg_pt);
  };

  if (!id.package_scope.empty() || !id.scope_chain.empty()) {
    if (const auto cid = ResolveScopedClassTarget(id, opt_sidx); cid.has_value()) {
      if (lookup_in_class_chain(*cid)) {
        return;
      }
    }
    if (!id.package_scope.empty()) {
      (void)search_pkg(id.package_scope, false);
    }
    return;
  }

  if (ForEachLocalImportPkg(id.name, [&](const std::string& p) { return search_pkg(p, false); })) {
    return;
  }
  if (current_class_.IsValid()) {
    if (lookup_in_class_chain(current_class_)) {
      return;
    }
    if (ForEachEnclosingClass(current_class_,
                              [&](ClassId enc) { return lookup_in_class_chain(enc); })) {
      return;
    }
  }
  const std::string eff_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});
  if (!eff_pkg.empty() && search_pkg(eff_pkg, true)) {
    return;
  }
  if (current_class_.IsValid()) {
    ClassId walk = current_class_;
    for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
      if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
        for (const lang::ImportDecl& imp : class_ast_by_id_[walk.Index()]->imports) {
          if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
              search_pkg(imp.package_name, false)) {
            return;
          }
        }
      }
      if (walk.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[walk.Index()].empty() &&
          search_pkg(class_pkg_by_id_[walk.Index()], false)) {
        return;
      }
      if (walk.Index() >= design_.classes.size()) {
        break;
      }
      walk = design_.classes[walk.Index()].base_class;
    }
  }
  if (opt_sidx.has_value() && eff_pkg.empty()) {
    if (active_gen_ctx_ != nullptr) {
      if (const auto it = active_gen_ctx_->param_types.find(id.name);
          it != active_gen_ctx_->param_types.end() && apply_rt(it->second)) {
        return;
      }
    }
    if (scopes_[*opt_sidx].elab != nullptr) {
      const auto& ptypes = scopes_[*opt_sidx].elab->Body().param_types;
      if (const auto it = ptypes.find(id.name); it != ptypes.end() && apply_rt(it->second)) {
        return;
      }
      if (scopes_[*opt_sidx].elab->decl != nullptr) {
        for (const lang::ModuleItem& item : scopes_[*opt_sidx].elab->decl->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name) &&
              search_pkg(imp->package_name, false)) {
            return;
          }
        }
      }
    }
  }
  if (eff_pkg.empty()) {
    if (check_pkg_pt("$unit")) {
      return;
    }
    for (const lang::ImportDecl& imp : elab_.unit_imports) {
      if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
          search_pkg(imp.package_name, false)) {
        return;
      }
    }
  }
}

Result<Logic4> Lowerer::EvalStaticLogic(const lang::Expr& e, size_t sidx,
                                        const LocalFrameBuilder* fb) const {
  if (const auto* il = std::get_if<lang::IntLiteralExpr>(&e.node); il != nullptr) {
    if (auto parsed = Logic4::ParseSvLiteral(il->raw); parsed.has_value()) {
      return *parsed;
    }
  }
  if (const auto* tl = std::get_if<lang::TimeLiteralExpr>(&e.node); tl != nullptr) {
    return Logic4::FromU64(64u, EvalTimeLiteralTicks(tl->raw, sidx), false);
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
    if (eff_fb != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (const auto lpit = eff_fb->local_val_params.find(id->name);
          lpit != eff_fb->local_val_params.end()) {
        return lpit->second;
      }
      if (eff_fb->local_real_params.contains(id->name) ||
          eff_fb->local_str_params.contains(id->name) ||
          eff_fb->local_array_params.contains(id->name)) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "non-integral localparam", e.loc));
      }
      if (eff_fb->slot_by_name.contains(id->name) || eff_fb->static_signals.contains(id->name) ||
          eff_fb->static_arrays.contains(id->name)) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "non-constant local variable", e.loc));
      }
    }
    bool non_integral_hit = false;
    auto non_integral_err = [&]() {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, "non-integral parameter", e.loc));
    };
    auto find_logic = [&](const auto& m) -> std::optional<Logic4> {
      if (const auto it = m.find(id->name); it != m.end()) {
        if (const auto* lv = std::get_if<Logic4>(&it->second))
          return *lv;
        non_integral_hit = true;
      }
      return std::nullopt;
    };
    auto lookup_unit = [&]() -> std::optional<Logic4> {
      if (auto lv = find_logic(unit_params_); lv.has_value())
        return *lv;
      if (elab_.unit_scope != nullptr) {
        if (auto lv = find_logic(elab_.unit_scope->params); lv.has_value())
          return *lv;
        if (const auto it = elab_.unit_scope->enum_constants.find(id->name);
            it != elab_.unit_scope->enum_constants.end())
          return it->second;
      }
      if (const auto it = elab_.unit_enums.find(id->name); it != elab_.unit_enums.end())
        return it->second;
      return std::nullopt;
    };
    std::unordered_set<std::string> visited_pkgs;
    auto lookup_pkg = [&](const std::string& pname, bool allow_unexp) -> std::optional<Logic4> {
      if (allow_unexp) {
        visited_pkgs.clear();
      }
      std::optional<Logic4> found;
      (void)VisitPackageGraph(
          elab_, pname, id->name, visited_pkgs, 0u, allow_unexp, [&](const std::string& p) {
            if (p == "$unit") {
              found = lookup_unit();
              return found.has_value() || non_integral_hit;
            }
            if (const auto pit = elab_.package_params.find(p); pit != elab_.package_params.end()) {
              if (auto lv = find_logic(pit->second); lv.has_value()) {
                found = *lv;
                return true;
              }
              if (non_integral_hit)
                return true;
            }
            if (const auto apit = elab_.package_aggregate_params.find(p);
                apit != elab_.package_aggregate_params.end() && apit->second.contains(id->name)) {
              non_integral_hit = true;
              return true;
            }
            if (const auto eit = elab_.package_enums.find(p); eit != elab_.package_enums.end()) {
              if (const auto vit = eit->second.find(id->name); vit != eit->second.end()) {
                found = vit->second;
                return true;
              }
            }
            return false;
          });
      return found;
    };
    if (id->package_scope.empty() && id->scope_chain.empty()) {
      std::optional<Logic4> local_pv;
      if (ForEachLocalImportPkg(
              id->name,
              [&](const std::string& p) {
                local_pv = lookup_pkg(p, false);
                return local_pv.has_value() || non_integral_hit;
              },
              eff_fb)) {
        return non_integral_hit ? non_integral_err() : Result<Logic4>(*local_pv);
      }
    }
    if (id->package_scope.empty() && id->scope_chain.empty() && current_class_.IsValid()) {
      ClassId walk = current_class_;
      for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
        if (walk.Index() < class_param_envs_.size()) {
          const auto& penv = class_param_envs_[walk.Index()];
          if (const auto vpit = penv.val_params.find(id->name); vpit != penv.val_params.end()) {
            return vpit->second;
          }
          if (penv.real_params.contains(id->name) || penv.str_params.contains(id->name) ||
              penv.array_params.contains(id->name) || penv.aggregate_params.contains(id->name)) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "non-integral class parameter", e.loc));
          }
        }
        if (walk.Index() >= design_.classes.size()) {
          break;
        }
        const ir::SimClassDef& cls = design_.classes[walk.Index()];
        if (cls.field_index.contains(id->name) || cls.static_fields.contains(id->name)) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-constant class field", e.loc));
        }
        walk = cls.base_class;
      }
      if (auto enc_v = LookupEnclosingValParam(current_class_, id->name); enc_v.has_value()) {
        return *enc_v;
      }
    }
    if (id->package_scope.empty() && id->scope_chain.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_owner_inst_by_id_.size()) {
      if (const lang::ElaboratedInstance* owner = class_owner_inst_by_id_[current_class_.Index()];
          owner != nullptr) {
        const auto& ob = owner->Body();
        if (auto lv = find_logic(ob.params); lv.has_value())
          return *lv;
        if (non_integral_hit || ob.aggregate_params.contains(id->name) ||
            ob.array_params.contains(id->name))
          return non_integral_err();
        if (const auto eit = ob.enum_constants.find(id->name); eit != ob.enum_constants.end())
          return eit->second;
      }
    }
    if (!id->package_scope.empty() || !id->scope_chain.empty()) {
      const std::optional<size_t> opt_sidx =
          (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
      if (const auto cid = ResolveScopedClassTarget(*id, opt_sidx); cid.has_value()) {
        ClassId walk = *cid;
        for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
          if (walk.Index() < class_param_envs_.size()) {
            const auto& penv = class_param_envs_[walk.Index()];
            if (const auto vpit = penv.val_params.find(id->name); vpit != penv.val_params.end()) {
              return vpit->second;
            }
            if (penv.real_params.contains(id->name) || penv.str_params.contains(id->name) ||
                penv.array_params.contains(id->name) || penv.aggregate_params.contains(id->name)) {
              return std::unexpected(
                  Error::Make(ErrorCode::kElaboration, "non-integral class parameter", e.loc));
            }
          }
          if (walk.Index() >= design_.classes.size()) {
            break;
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
      if (!id->package_scope.empty()) {
        if (auto pv = lookup_pkg(id->package_scope, false); pv.has_value())
          return *pv;
      }
    } else {
      const std::string eff_pkg =
          !current_pkg_ctx_.empty()
              ? current_pkg_ctx_
              : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[current_class_.Index()]
                     : std::string{});
      if (auto pv = lookup_pkg(eff_pkg, true); pv.has_value())
        return *pv;
      if (non_integral_hit)
        return non_integral_err();
      if (current_class_.IsValid()) {
        ClassId walk = current_class_;
        for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
          if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
            for (const lang::ImportDecl& imp : class_ast_by_id_[walk.Index()]->imports) {
              if (imp.symbol_name != "*" && imp.symbol_name != id->name)
                continue;
              if (auto pv = lookup_pkg(imp.package_name, false); pv.has_value())
                return *pv;
            }
          }
          if (walk.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[walk.Index()].empty()) {
            if (auto pv = lookup_pkg(class_pkg_by_id_[walk.Index()], false); pv.has_value())
              return *pv;
          }
          if (walk.Index() >= design_.classes.size())
            break;
          walk = design_.classes[walk.Index()].base_class;
        }
      }
      const bool allow_scope =
          sidx < scopes_.size() && eff_pkg.empty() &&
          (!current_class_.IsValid() ||
           (current_class_.Index() < class_owner_inst_by_id_.size() &&
            class_owner_inst_by_id_[current_class_.Index()] == scopes_[sidx].elab));
      if (allow_scope) {
        if (active_gen_ctx_ != nullptr) {
          if (auto lv = find_logic(active_gen_ctx_->params); lv.has_value())
            return *lv;
          if (non_integral_hit || active_gen_ctx_->aggregate_params.contains(id->name) ||
              active_gen_ctx_->array_params.contains(id->name))
            return non_integral_err();
        }
        if (LookupScopeSignal(sidx, id->name).has_value() ||
            LookupScopeArray(sidx, id->name).has_value() ||
            scopes_[sidx].inout_aliases.contains(id->name)) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-constant signal", e.loc));
        }
        if (scopes_[sidx].elab != nullptr) {
          const auto& sb = scopes_[sidx].elab->Body();
          if (auto lv = find_logic(sb.params); lv.has_value())
            return *lv;
          if (non_integral_hit || sb.aggregate_params.contains(id->name) ||
              sb.array_params.contains(id->name))
            return non_integral_err();
          if (const auto eit = sb.enum_constants.find(id->name); eit != sb.enum_constants.end())
            return eit->second;
        }
        if (scopes_[sidx].elab != nullptr && scopes_[sidx].elab->decl != nullptr) {
          for (const lang::ModuleItem& item : scopes_[sidx].elab->decl->items) {
            if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id->name)) {
              if (auto pv = lookup_pkg(imp->package_name, false); pv.has_value())
                return *pv;
            }
          }
        }
      }
      if (auto uv = lookup_unit(); uv.has_value())
        return *uv;
      for (const lang::ImportDecl& imp : elab_.unit_imports) {
        if (imp.symbol_name != "*" && imp.symbol_name != id->name)
          continue;
        if (auto pv = lookup_pkg(imp.package_name, false); pv.has_value())
          return *pv;
      }
    }
  }
  return EvalStaticLogicRealIp(e, sidx, fb);
}

Result<Logic4> Lowerer::EvalStaticLogicRealIp(const lang::Expr& e, size_t sidx,
                                              const LocalFrameBuilder* fb) const {
  if (auto sr = EvalStaticStringCmpOrLen(e, sidx, fb); sr.has_value()) {
    return std::move(*sr);
  }
  if (const auto* cast = std::get_if<lang::CastExpr>(&e.node);
      cast != nullptr && cast->operand != nullptr) {
    auto non_int_real = [&]() -> Result<Logic4> {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, "non-integral real cast", e.loc));
    };
    if (cast->target_type == "real" || cast->target_type == "shortreal" ||
        cast->target_type == "realtime" ||
        (cast->target_data_type != nullptr &&
         cast->target_data_type->kind == lang::BaseTypeKind::kReal))
      return non_int_real();
    SVPP_ASSIGN_OR_RETURN(Logic4 inner, EvalStaticLogic(*cast->operand, sidx, fb));
    if (cast->target_type == "signed")
      return inner.Resize(inner.Width(), true);
    if (cast->target_type == "unsigned")
      return inner.Resize(inner.Width(), false);
    if (cast->width_expr != nullptr) {
      SVPP_ASSIGN_OR_RETURN(const int64_t w, EvalStaticI64(*cast->width_expr, sidx, fb));
      return inner.Resize(static_cast<uint32_t>(std::max<int64_t>(1, w)), inner.IsSigned());
    }
    if (!cast->target_type.empty()) {
      if (cast->package_scope.empty() && sidx < scopes_.size() && scopes_[sidx].elab != nullptr) {
        if (const auto* td = scopes_[sidx].elab->FindTypedef(cast->target_type); td != nullptr)
          return td->kind == lang::BaseTypeKind::kReal
                     ? non_int_real()
                     : Result<Logic4>(inner.Resize(td->width, td->is_signed));
      }
      const std::optional<size_t> opt_sidx =
          (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
      lang::DataType named_dt;
      named_dt.kind = lang::BaseTypeKind::kNamed;
      const std::string_view tt(cast->target_type);
      if (const size_t sep = tt.rfind("::"); sep != std::string_view::npos) {
        named_dt.package_name = std::string(tt.substr(0u, sep));
        named_dt.type_name = std::string(tt.substr(sep + 2u));
      } else {
        named_dt.package_name = cast->package_scope;
        named_dt.type_name = cast->target_type;
      }
      const lang::ResolvedType rt = ResolveAstTypeQuick(named_dt, opt_sidx);
      if (rt.kind == lang::BaseTypeKind::kReal)
        return non_int_real();
      if (rt.kind != lang::BaseTypeKind::kNamed || !rt.struct_fields.empty() ||
          !rt.enum_members.empty())
        return inner.Resize(rt.width, rt.is_signed);
      if (const auto tit = all_package_typedefs_.find(named_dt.type_name);
          tit != all_package_typedefs_.end() && tit->second != nullptr)
        return tit->second->kind == lang::BaseTypeKind::kReal
                   ? non_int_real()
                   : Result<Logic4>(inner.Resize(tit->second->width, tit->second->is_signed));
    }
    return inner;
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&e.node);
      call != nullptr && call->callee != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&call->callee->node); id != nullptr) {
      if (id->name == "$clog2" && call->args.size() == 1 && call->args[0] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalStaticI64(*call->args[0], sidx, fb));
        const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
        return Logic4::FromU64(32, res, true);
      }
      const std::optional<size_t> opt_sidx =
          (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
      if (const ArrayQueryEvalResult aq = EvalArrayQuery(*call, opt_sidx, fb, current_pkg_ctx_);
          aq.is_query_fn) {
        if (!aq.error_msg.empty()) {
          return std::unexpected(Error::Make(ErrorCode::kElaboration, aq.error_msg, e.loc));
        }
        if (aq.const_value.has_value()) {
          return *aq.const_value;
        }
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "non-constant array query expression", e.loc));
      }
    }
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node);
      b != nullptr && b->lhs != nullptr && b->rhs != nullptr) {
    SVPP_ASSIGN_OR_RETURN(Logic4 llv, EvalStaticLogic(*b->lhs, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(Logic4 rlv, EvalStaticLogic(*b->rhs, sidx, fb));
    const auto lu_sext = llv.Resize(64, llv.IsSigned()).ToU64();
    const auto ru_sext = rlv.Resize(64, rlv.IsSigned()).ToU64();
    const auto lu_zext = llv.Resize(64, false).ToU64();
    const auto ru_zext = rlv.Resize(64, false).ToU64();
    if (!lu_sext.has_value() || !ru_sext.has_value() || !lu_zext.has_value() ||
        !ru_zext.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, "constant has X/Z", e.loc));
    }
    const uint64_t lu = *lu_sext;
    const uint64_t ru = *ru_sext;
    const auto l = static_cast<int64_t>(lu);
    const auto r = static_cast<int64_t>(ru);
    const uint32_t out_w =
        std::max<uint32_t>(32u, std::min<uint32_t>(64u, std::max(llv.Width(), rlv.Width())));
    const uint32_t lhs_w = std::max<uint32_t>(32u, std::min<uint32_t>(64u, llv.Width()));
    const bool both_signed = llv.IsSigned() && rlv.IsSigned();
    const uint64_t bl = both_signed ? lu : *lu_zext;
    const uint64_t br = both_signed ? ru : *ru_zext;
    auto b1 = [](bool v) { return Logic4::FromU64(1, v ? 1u : 0u); };
    switch (b->op) {
      case lang::BinaryOp::kAdd:
        return Logic4::FromU64(out_w, bl + br, both_signed);
      case lang::BinaryOp::kSub:
        return Logic4::FromU64(out_w, bl - br, both_signed);
      case lang::BinaryOp::kMul:
        return Logic4::FromU64(out_w, bl * br, both_signed);
      case lang::BinaryOp::kDiv:
        if (br == 0u) {
          break;
        }
        if (both_signed) {
          const uint64_t q = (l == std::numeric_limits<int64_t>::min() && r == -1)
                                 ? static_cast<uint64_t>(l)
                                 : static_cast<uint64_t>(l / r);
          return Logic4::FromU64(out_w, q, true);
        }
        return Logic4::FromU64(out_w, bl / br, false);
      case lang::BinaryOp::kMod: {
        if (both_signed) {
          if (r == 0) {
            return Logic4::Zero(out_w, true);
          }
          const int64_t rem = (l == std::numeric_limits<int64_t>::min() && r == -1) ? 0 : (l % r);
          return Logic4::FromI64(out_w, rem, true);
        }
        if (*ru_zext == 0u) {
          return Logic4::Zero(out_w, false);
        }
        return Logic4::FromU64(out_w, *lu_zext % *ru_zext, false);
      }
      case lang::BinaryOp::kPow: {
        const uint32_t pow_w = std::max<uint32_t>(32u, std::min<uint32_t>(64u, llv.Width()));
        const bool pow_signed = llv.IsSigned();
        const uint64_t pow_base = pow_signed ? lu : *lu_zext;
        if (rlv.IsSigned() && r < 0) {
          if (pow_base == 1u) {
            return Logic4::FromU64(pow_w, 1u, pow_signed);
          }
          if (pow_signed && l == -1) {
            return Logic4::FromI64(pow_w, (r & 1) ? -1 : 1, true);
          }
          return Logic4::Zero(pow_w, pow_signed);
        }
        uint64_t acc = 1u;
        uint64_t base = pow_base;
        uint64_t exp = rlv.IsSigned() ? static_cast<uint64_t>(r) : *ru_zext;
        for (uint32_t step = 0u; step < 64u && exp > 0u; ++step) {
          if (exp & 1u) {
            acc *= base;
          }
          exp >>= 1u;
          base *= base;
        }
        return Logic4::FromU64(pow_w, acc, pow_signed);
      }
      case lang::BinaryOp::kBitAnd:
        return Logic4::FromU64(out_w, bl & br, both_signed);
      case lang::BinaryOp::kBitOr:
        return Logic4::FromU64(out_w, bl | br, both_signed);
      case lang::BinaryOp::kBitXor:
        return Logic4::FromU64(out_w, bl ^ br, both_signed);
      case lang::BinaryOp::kBitXnor:
        return Logic4::FromU64(out_w, ~(bl ^ br), both_signed);
      case lang::BinaryOp::kShl:
      case lang::BinaryOp::kAShl:
        if (*ru_zext >= 64u) {
          return Logic4::Zero(lhs_w, llv.IsSigned());
        }
        return Logic4::FromU64(lhs_w, *lu_zext << *ru_zext, llv.IsSigned());
      case lang::BinaryOp::kShr:
        if (*ru_zext >= 64u) {
          return Logic4::Zero(lhs_w, llv.IsSigned());
        }
        return Logic4::FromU64(lhs_w, *lu_zext >> *ru_zext, llv.IsSigned());
      case lang::BinaryOp::kAShr:
        if (!llv.IsSigned()) {
          if (*ru_zext >= 64u) {
            return Logic4::Zero(lhs_w, false);
          }
          return Logic4::FromU64(lhs_w, *lu_zext >> *ru_zext, false);
        }
        if (*ru_zext >= 64u) {
          return (l < 0) ? Logic4::FromU64(lhs_w, ~uint64_t{0}, true) : Logic4::Zero(lhs_w, true);
        }
        return Logic4::FromU64(lhs_w, static_cast<uint64_t>(l >> *ru_zext), true);
      case lang::BinaryOp::kEq:
      case lang::BinaryOp::kCaseEq:
      case lang::BinaryOp::kWildEq:
        return b1(both_signed ? (l == r) : (*lu_zext == *ru_zext));
      case lang::BinaryOp::kNeq:
      case lang::BinaryOp::kCaseNeq:
      case lang::BinaryOp::kWildNeq:
        return b1(both_signed ? (l != r) : (*lu_zext != *ru_zext));
      case lang::BinaryOp::kLt:
        return b1(both_signed ? (l < r) : (*lu_zext < *ru_zext));
      case lang::BinaryOp::kLe:
        return b1(both_signed ? (l <= r) : (*lu_zext <= *ru_zext));
      case lang::BinaryOp::kGt:
        return b1(both_signed ? (l > r) : (*lu_zext > *ru_zext));
      case lang::BinaryOp::kGe:
        return b1(both_signed ? (l >= r) : (*lu_zext >= *ru_zext));
      case lang::BinaryOp::kLogAnd:
        return b1(lu != 0u && ru != 0u);
      case lang::BinaryOp::kLogOr:
        return b1(lu != 0u || ru != 0u);
      default:
        break;
    }
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node);
      u != nullptr && u->operand != nullptr) {
    SVPP_ASSIGN_OR_RETURN(Logic4 lv, EvalStaticLogic(*u->operand, sidx, fb));
    const auto uv = lv.Resize(64, lv.IsSigned()).ToU64();
    if (!uv.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, "constant has X/Z", e.loc));
    }
    const uint32_t out_w = std::max<uint32_t>(32u, std::min<uint32_t>(64u, lv.Width()));
    if (u->op == lang::UnaryOp::kMinus)
      return Logic4::FromU64(out_w, 0ULL - *uv, true);
    if (u->op == lang::UnaryOp::kPlus)
      return Logic4::FromU64(out_w, *uv, lv.IsSigned());
    if (u->op == lang::UnaryOp::kBitNot)
      return Logic4::FromU64(out_w, ~(*uv), lv.IsSigned());
    if (u->op == lang::UnaryOp::kLogNot)
      return Logic4::FromU64(1, *uv == 0u ? 1u : 0u);
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&e.node);
      t != nullptr && t->cond != nullptr && t->then_expr != nullptr && t->else_expr != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t c, EvalStaticI64(*t->cond, sidx, fb));
    return EvalStaticLogic(c != 0 ? *t->then_expr : *t->else_expr, sidx, fb);
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&e.node);
      sl != nullptr && sl->base != nullptr && sl->lhs != nullptr && sl->rhs != nullptr) {
    SVPP_ASSIGN_OR_RETURN(Logic4 base_lv, EvalStaticLogic(*sl->base, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(const int64_t lhs_v, EvalStaticI64(*sl->lhs, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(const int64_t rhs_v, EvalStaticI64(*sl->rhs, sidx, fb));
    int32_t base_lsb = 0;
    bool base_desc = true;
    if (const auto* bid = std::get_if<lang::IdentExpr>(&sl->base->node); bid != nullptr) {
      LookupParamPackedBounds(*bid, sidx, base_lsb, base_desc);
    }
    auto opt_add = [](int64_t a, int64_t b) -> std::optional<int64_t> {
      int64_t out = 0;
      return CheckedAddI64(a, b, out) ? std::optional<int64_t>{out} : std::nullopt;
    };
    auto opt_sub = [](int64_t a, int64_t b) -> std::optional<int64_t> {
      int64_t out = 0;
      return CheckedSubI64(a, b, out) ? std::optional<int64_t>{out} : std::nullopt;
    };
    uint32_t uwidth = 0u;
    std::optional<int64_t> rel_lo;
    if (sl->kind == lang::SliceKind::kConstRange) {
      const int64_t hi_idx = std::max(lhs_v, rhs_v);
      const int64_t lo_idx = std::min(lhs_v, rhs_v);
      const uint64_t dist = static_cast<uint64_t>(hi_idx) - static_cast<uint64_t>(lo_idx);
      if (dist >= 4096u) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "invalid constant part-select width", e.loc));
      }
      uwidth = static_cast<uint32_t>(dist + 1u);
      rel_lo = base_desc ? opt_sub(lo_idx, base_lsb) : opt_sub(base_lsb, hi_idx);
    } else if (sl->kind == lang::SliceKind::kIndexedPlus ||
               sl->kind == lang::SliceKind::kIndexedMinus) {
      if (rhs_v <= 0 || rhs_v > 4096) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "invalid constant part-select width", e.loc));
      }
      uwidth = static_cast<uint32_t>(rhs_v);
      const bool plus = (sl->kind == lang::SliceKind::kIndexedPlus);
      if (base_desc == plus) {
        rel_lo = base_desc ? opt_sub(lhs_v, base_lsb) : opt_sub(base_lsb, lhs_v);
      } else if (base_desc) {
        const auto lo = opt_sub(lhs_v, static_cast<int64_t>(uwidth - 1u));
        rel_lo = lo.has_value() ? opt_sub(*lo, base_lsb) : std::nullopt;
      } else {
        const auto hi = opt_add(lhs_v, static_cast<int64_t>(uwidth - 1u));
        rel_lo = hi.has_value() ? opt_sub(base_lsb, *hi) : std::nullopt;
      }
    } else {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "invalid constant part-select width", e.loc));
    }
    Logic4 res = Logic4::Zero(uwidth, false);
    if (rel_lo.has_value()) {
      for (uint32_t i = 0u; i < uwidth; ++i) {
        const auto pos = opt_add(*rel_lo, static_cast<int64_t>(i));
        if (pos.has_value() && *pos >= 0 && static_cast<uint64_t>(*pos) < base_lv.Width()) {
          res.SetBit(i, base_lv.Bit(static_cast<uint32_t>(*pos)));
        }
      }
    }
    return res;
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node);
      ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    std::vector<const lang::Expr*> cidxs;
    const lang::Expr* croot = &e;
    while (const auto* nix = std::get_if<lang::IndexExpr>(&croot->node)) {
      if (!nix->base || !nix->index) { cidxs.clear(); break; }
      cidxs.push_back(nix->index.get()), croot = nix->base.get();
    }
    std::ranges::reverse(cidxs);
    if (const auto* bid = !cidxs.empty() ? std::get_if<lang::IdentExpr>(&croot->node) : nullptr) {
      if (cidxs.size() == 1u) {
        struct IdxCtx { const Lowerer* self; size_t sidx; const LocalFrameBuilder* fb; };
        const IdxCtx ictx{this, sidx, fb};
        auto cb = +[](const void* p, const lang::Expr& ex) {
          const auto* c = static_cast<const IdxCtx*>(p);
          return c->self->EvalStaticI64(ex, c->sidx, c->fb);
        };
        if (auto lelem = TryEvalLocalArrayParamElem(fb, *bid, *cidxs[0], &ictx, cb)) return std::move(*lelem);
        if (auto elem = TryEvalConstArrayElem(*bid, *cidxs[0], sidx, fb)) return std::move(*elem);
      } else if (auto nd_elem = TryEvalConstArrayElemNd(*croot, cidxs, sidx, fb)) {
        return std::move(*nd_elem);
      }
    }
    if (auto base_lv = EvalStaticLogic(*ix->base, sidx, fb); base_lv.has_value()) {
      if (auto idx_v = EvalStaticI64(*ix->index, sidx, fb); idx_v.has_value()) {
        const std::optional<size_t> opt_sidx =
            (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
        const OuterPackedDim dim = ResolveOuterPackedDim(*ix->base, opt_sidx, fb, current_pkg_ctx_);
        const int64_t pos =
            SafePackedConstBitLsb(*idx_v, dim.dim_lsb, dim.dim_descending, dim.elem_width);
        const uint32_t ew = std::max<uint32_t>(1u, dim.elem_width);
        Logic4 res = Logic4::Zero(ew, dim.elem_signed);
        for (uint32_t b = 0u; b < ew; ++b) {
          const int64_t bit_pos = pos + static_cast<int64_t>(b);
          if (bit_pos >= 0 && static_cast<uint64_t>(bit_pos) < base_lv->Width())
            res.SetBit(b, base_lv->Bit(static_cast<uint32_t>(bit_pos)));
        }
        return res;
      }
    }
  }
  if (auto ext = EvalStaticLogicExt(e, sidx, fb); ext.has_value()) {
    return std::move(*ext);
  }
  return std::unexpected(Error::Make(ErrorCode::kElaboration, "non-constant expression", e.loc));
}

}  // namespace svpp::frontend::detail
