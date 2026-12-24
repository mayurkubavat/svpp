/**
 * @file lower_crv_expr.cpp
 * @brief Constrained-random expression lowering (`Lowerer::LowerConstraintExpr`) and nested field
 * resolution.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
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
Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr);
bool ExprReferencesConstraintTarget(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars);
ir::ConstraintExprPtr TryLowerTargetFieldQuery(std::string_view fn, const lang::Expr& arg,
                                               const ir::SimClassDef* target_cls,
                                               const std::vector<ir::SimClassDef>& classes,
                                               int64_t dim, SourceLoc loc);
const lang::Expr*& ActiveRandReceiverSlot() noexcept;
ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept;
ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;
Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc);

namespace {

bool IsArrayLikeField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray;
}

struct OuterArrayCapture {
  ir::HvlKind kind = ir::HvlKind::kNone;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  std::string hint;
  std::optional<lang::Expr> stripped_expr;
};

bool IsArrayQueryFuncName(std::string_view name) noexcept {
  return name == "$size" || name == "$left" || name == "$right" || name == "$high" ||
         name == "$low" || name == "$dimensions" || name == "$unpacked_dimensions" ||
         name == "$increment";
}

}  // namespace

Result<ir::ConstraintExprPtr> Lowerer::LowerConstraintExpr(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  auto make_node = [&](ir::ConstraintExprVariant v) -> ir::ConstraintExprPtr {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = expr.loc});
  };
  auto lower_sub = [&](const lang::Expr& sub) {
    return LowerConstraintExpr(sub, target_cls, adhoc_fields, sidx, fb, pkg_ctx, iter_vars,
                               captures);
  };
  auto refs_target = [&](const lang::Expr& sub) {
    return ExprReferencesConstraintTarget(sub, target_cls, design_.classes, adhoc_fields,
                                          iter_vars);
  };
  auto capture_outer = [&](const lang::Expr& cap_expr,
                           const std::string& hint_name) -> Result<ir::ConstraintExprPtr> {
    return CaptureOuterConstraintExpr(cap_expr, hint_name, sidx, fb, pkg_ctx, captures, expr.loc);
  };
  auto resolve_target_array_name = [&](const lang::Expr& base) -> std::optional<std::string> {
    if (const auto ch = ResolveCrvFieldChain(base, target_cls, design_.classes);
        ch.has_value() && IsArrayLikeField(*ch->leaf)) {
      return ch->dotted_name;
    }
    if (const auto* aid = std::get_if<lang::IdentExpr>(&base.node);
        aid != nullptr && aid->package_scope.empty() && aid->scope_chain.empty() &&
        adhoc_fields != nullptr && adhoc_fields->contains(aid->name) &&
        adhoc_fields->at(aid->name).is_array) {
      return aid->name;
    }
    return std::nullopt;
  };
  auto lookup_class_val_param = [&](ClassId start,
                                    const std::string& name) -> std::optional<Logic4> {
    for (ClassId walk = start; walk.IsValid() && walk.Index() < class_param_envs_.size();
         walk = design_.classes[walk.Index()].base_class) {
      const auto& vmap = class_param_envs_[walk.Index()].val_params;
      if (const auto pit = vmap.find(name); pit != vmap.end())
        return pit->second;
    }
    return std::nullopt;
  };
  auto cap_from_hvl = [](ir::HvlKind k, uint32_t ew, bool es,
                         const std::string& hint) -> std::optional<OuterArrayCapture> {
    if (k != ir::HvlKind::kQueue && k != ir::HvlKind::kDynArray && k != ir::HvlKind::kAssocArray) {
      return std::nullopt;
    }
    return OuterArrayCapture{k, std::max<uint32_t>(1u, ew), es, hint, std::nullopt};
  };
  auto cap_from_sig = [&](const ir::SimSignal& s, const std::string& hint) {
    return cap_from_hvl(s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, hint);
  };
  auto cap_from_fld = [&](const ir::ClassFieldMeta& fm, const std::string& hint) {
    const ir::HvlKind k =
        (fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kAssocArray)
            ? fm.hvl_kind
            : (IsArrayLikeField(fm) ? ir::HvlKind::kDynArray : ir::HvlKind::kNone);
    return cap_from_hvl(k, fm.elem_width, fm.elem_signed, hint);
  };
  auto detect_outer_array = [&](const lang::Expr& orig_e) -> std::optional<OuterArrayCapture> {
    if (!sidx.has_value() && fb == nullptr)
      return std::nullopt;
    std::optional<lang::Expr> stripped;
    if (HasLocalScopeRoot(orig_e)) {
      if (auto cl = CloneWithoutLocalPrefix(orig_e); cl.has_value())
        stripped = std::move(*cl);
    }
    const lang::Expr& e = stripped.has_value() ? *stripped : orig_e;
    auto attach = [&](std::optional<OuterArrayCapture> cap) {
      if (cap.has_value() && stripped.has_value())
        cap->stripped_expr = std::move(*stripped);
      return cap;
    };
    if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node); mem != nullptr) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb)) {
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          return attach(cap_from_fld(cdef->fields[fit->second], mem->member));
        }
        if (const auto sfit = cdef->static_fields.find(mem->member);
            sfit != cdef->static_fields.end()) {
          return attach(cap_from_sig(design_.signals[sfit->second.Index()], mem->member));
        }
      }
      return std::nullopt;
    }
    if (const auto* aid = std::get_if<lang::IdentExpr>(&e.node); aid != nullptr) {
      if (!aid->scope_chain.empty() || !aid->package_scope.empty()) {
        if (const auto cid = ResolveScopedClassTarget(*aid, sidx); cid.has_value()) {
          for (ClassId w = *cid; w.IsValid(); w = design_.classes[w.Index()].base_class) {
            const auto& cdef = design_.classes[w.Index()];
            if (const auto it = cdef.static_fields.find(aid->name);
                it != cdef.static_fields.end()) {
              return cap_from_sig(design_.signals[it->second.Index()], aid->name);
            }
          }
        }
        return std::nullopt;
      }
      if (fb != nullptr) {
        if (const auto it = fb->slot_by_name.find(aid->name); it != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[it->second];
          return attach(
              cap_from_hvl(lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_signed, aid->name));
        }
        if (const auto it = fb->static_signals.find(aid->name); it != fb->static_signals.end()) {
          return attach(cap_from_sig(design_.signals[it->second.Index()], aid->name));
        }
      }
      if (current_class_.IsValid()) {
        const auto& cur = design_.classes[current_class_.Index()];
        if (const auto fit = cur.field_index.find(aid->name); fit != cur.field_index.end()) {
          return attach(cap_from_fld(cur.fields[fit->second], aid->name));
        }
        if (const auto sfit = cur.static_fields.find(aid->name); sfit != cur.static_fields.end()) {
          return attach(cap_from_sig(design_.signals[sfit->second.Index()], aid->name));
        }
      }
      if (sidx.has_value()) {
        if (const auto sit = scopes_[*sidx].signals.find(aid->name);
            sit != scopes_[*sidx].signals.end()) {
          return attach(cap_from_sig(design_.signals[sit->second.Index()], aid->name));
        }
      }
    }
    return std::nullopt;
  };
  auto lookup_const_array = [&](const lang::IdentExpr& aid) -> std::vector<Logic4> {
    std::vector<Logic4> out;
    auto push_cvs = [&](const std::vector<lang::ConstValue>& cvs) {
      for (const auto& cv : cvs) {
        if (const auto* lv = std::get_if<Logic4>(&cv))
          out.push_back(*lv);
      }
    };
    auto push_agg = [&](const lang::AggregateConstValue* agg) {
      if (agg != nullptr) {
        if (const auto* arr = agg->AsArray()) {
          for (const auto& el : arr->elements) {
            if (const Logic4* lv = el.AsLogic())
              out.push_back(*lv);
          }
        }
      }
    };
    if (aid.package_scope.empty() && aid.scope_chain.empty() && fb != nullptr) {
      if (const auto it = fb->local_array_params.find(aid.name);
          it != fb->local_array_params.end()) {
        return push_cvs(it->second.elems), out;
      }
    }
    if (const auto* ca = LookupClassConstArrayParam(aid, sidx, fb)) {
      return push_cvs(ca->elems), out;
    }
    if (aid.package_scope.empty() && aid.scope_chain.empty() && sidx.has_value()) {
      if (const auto* sa = LookupScopeArrayParam(*sidx, aid.name))
        return push_cvs(*sa), out;
    }
    const std::string eff_pkg = !aid.package_scope.empty() ? aid.package_scope : pkg_ctx;
    if (!eff_pkg.empty()) {
      if (const auto pit = elab_.package_aggregate_params.find(eff_pkg);
          pit != elab_.package_aggregate_params.end()) {
        if (const auto ait = pit->second.find(aid.name); ait != pit->second.end()) {
          return push_agg(ait->second.get()), out;
        }
      }
    }
    if (aid.package_scope.empty() && elab_.unit_scope != nullptr) {
      if (const auto ait = elab_.unit_scope->aggregate_params.find(aid.name);
          ait != elab_.unit_scope->aggregate_params.end()) {
        push_agg(ait->second.get());
      }
    }
    return out;
  };

  if (HasLocalScopeRoot(expr) && !refs_target(expr)) {
    return LowerLocalScopeConstraintExpr(expr, sidx, fb, pkg_ctx, captures);
  }
  if (auto riter = TryLowerConstraintReduceIterExpr(expr, iter_vars); riter.has_value()) {
    return std::move(*riter);
  }
  if (const auto* lit = std::get_if<lang::IntLiteralExpr>(&expr.node); lit != nullptr) {
    auto parsed = Logic4::ParseSvLiteral(lit->raw);
    if (!parsed.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, fmt::format("invalid SV integer literal '{}'", lit->raw), expr.loc));
    }
    return make_node(ir::CConstExpr{.value = std::move(*parsed)});
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (const auto iit = iter_vars.find(id->name); iit != iter_vars.end()) {
      return make_node(ir::CVarRefExpr{
          .name = id->name, .width = iit->second.first, .is_signed = iit->second.second});
    }
    if (target_cls != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (const auto fit = target_cls->field_index.find(id->name);
          fit != target_cls->field_index.end()) {
        const auto& fm = target_cls->fields[fit->second];
        return make_node(
            ir::CVarRefExpr{.name = fm.name, .width = fm.width, .is_signed = fm.is_signed});
      }
      if (auto pv = lookup_class_val_param(target_cls->id, id->name)) {
        return make_node(ir::CConstExpr{.value = std::move(*pv)});
      }
    }
    if (!id->package_scope.empty()) {
      if (const auto cit = design_.class_by_name.find(id->package_scope);
          cit != design_.class_by_name.end()) {
        if (auto pv = lookup_class_val_param(cit->second, id->name)) {
          return make_node(ir::CConstExpr{.value = std::move(*pv)});
        }
      }
    }
    if (adhoc_fields != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (const auto ait = adhoc_fields->find(id->name); ait != adhoc_fields->end()) {
        return make_node(ir::CVarRefExpr{.name = ait->second.name,
                                         .width = ait->second.width,
                                         .is_signed = ait->second.is_signed});
      }
    }
    if (id->package_scope.empty() && id->scope_chain.empty()) {
      if (fb != nullptr) {
        if (const auto pit = fb->local_val_params.find(id->name);
            pit != fb->local_val_params.end()) {
          return make_node(ir::CConstExpr{.value = pit->second});
        }
      }
      if (current_class_.IsValid() && (fb == nullptr || (!fb->slot_by_name.contains(id->name) &&
                                                         !fb->static_signals.contains(id->name)))) {
        if (auto pv = lookup_class_val_param(current_class_, id->name)) {
          return make_node(ir::CConstExpr{.value = std::move(*pv)});
        }
      }
    }
    if (sidx.has_value() && scopes_[*sidx].elab != nullptr) {
      const auto* el = scopes_[*sidx].elab;
      if (const auto* pv = el->FindParam(id->name)) {
        if (const auto* lv = std::get_if<Logic4>(pv))
          return make_node(ir::CConstExpr{*lv});
      }
      if (const auto* ev = el->FindEnumConstant(id->name))
        return make_node(ir::CConstExpr{*ev});
    }
    const std::string eff_pkg = !pkg_ctx.empty()
                                    ? pkg_ctx
                                    : ((target_cls != nullptr && target_cls->id.IsValid() &&
                                        target_cls->id.Index() < class_pkg_by_id_.size())
                                           ? class_pkg_by_id_[target_cls->id.Index()]
                                           : std::string{});
    if (auto pkg_e = TryLowerPackageConstIdent(*id, sidx, eff_pkg, expr.loc); pkg_e != nullptr) {
      if (const auto* ce = std::get_if<ir::ConstExpr>(&pkg_e->node)) {
        return make_node(ir::CConstExpr{.value = ce->value});
      }
    }
    if (sidx.has_value() || fb != nullptr)
      return capture_outer(expr, id->name);
    return make_node(ir::CVarRefExpr{.name = id->name, .width = 32, .is_signed = true});
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    if (mem->member == "size") {
      if (auto aname = resolve_target_array_name(*mem->base); aname.has_value()) {
        return make_node(ir::CArraySizeExpr{.array_name = std::move(*aname)});
      }
    }
    if (auto red = TryLowerConstraintArrayReduce(*mem->base, mem->member, nullptr, target_cls,
                                                 adhoc_fields, sidx, fb, pkg_ctx, iter_vars,
                                                 captures, expr.loc)) {
      return std::move(*red);
    }
    if (auto oam = TryLowerConstraintObjArrayMember(*mem, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures, expr.loc)) {
      return std::move(*oam);
    }
    if (const auto chain = ResolveCrvFieldChain(expr, target_cls, design_.classes);
        chain.has_value() && !chain->leaf->class_id.IsValid()) {
      return make_node(ir::CVarRefExpr{.name = chain->dotted_name,
                                       .width = chain->leaf->width,
                                       .is_signed = chain->leaf->is_signed});
    }
    // Packed struct sub-field on a target class field (`hdr.addr`, `sub.hdr.addr`).
    if (target_cls != nullptr) {
      std::vector<std::string> tail;
      const lang::Expr* cur = &expr;
      while (const auto* m = cur ? std::get_if<lang::MemberExpr>(&cur->node) : nullptr) {
        tail.push_back(m->member);
        cur = m->base.get();
        if (const auto base_ch =
                cur ? ResolveCrvFieldChain(*cur, target_cls, design_.classes) : std::nullopt;
            base_ch.has_value() && !base_ch->leaf->class_id.IsValid()) {
          const ir::SimClassDef* owner = target_cls;
          if (base_ch->dotted_name.find('.') != std::string::npos) {
            if (const auto* pm = std::get_if<lang::MemberExpr>(&cur->node); pm && pm->base) {
              if (const auto pc = ResolveCrvFieldChain(*pm->base, target_cls, design_.classes);
                  pc.has_value() && pc->leaf->class_id.IsValid()) {
                owner = &design_.classes[pc->leaf->class_id.Index()];
              }
            }
          }
          if (owner->id.Index() < class_field_types_.size()) {
            const auto tit = class_field_types_[owner->id.Index()].find(base_ch->leaf->name);
            if (tit != class_field_types_[owner->id.Index()].end() &&
                !tit->second.struct_fields.empty()) {
              const auto* sfs = &tit->second.struct_fields;
              const lang::ResolvedStructField* leaf_sf = nullptr;
              uint32_t acc_lsb = 0u;
              for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
                leaf_sf = nullptr;
                for (const auto& sf : *sfs) {
                  if (sf.name == *it) {
                    leaf_sf = &sf;
                    acc_lsb += sf.lsb_offset;
                    sfs = &sf.sub_fields;
                    break;
                  }
                }
                if (leaf_sf == nullptr)
                  break;
              }
              if (leaf_sf != nullptr && leaf_sf->width > 0u) {
                auto base_ref = make_node(ir::CVarRefExpr{
                    base_ch->dotted_name, base_ch->leaf->width, base_ch->leaf->is_signed});
                auto sl = make_node(
                    ir::CSliceExpr{std::move(base_ref), acc_lsb + leaf_sf->width - 1u, acc_lsb});
                return leaf_sf->is_signed ? make_node(ir::CCastExpr{0u, true, std::move(sl)}) : sl;
              }
            }
          }
          break;
        }
      }
    }
    if (adhoc_fields != nullptr) {
      if (const auto sc = TryResolveStructMemberChain(expr, sidx, fb);
          sc.has_value() && sc->root_expr != nullptr && sc->width > 0u) {
        if (const auto* rid = std::get_if<lang::IdentExpr>(&sc->root_expr->node);
            rid != nullptr && adhoc_fields->contains(rid->name)) {
          const auto& af = adhoc_fields->at(rid->name);
          auto sl =
              make_node(ir::CSliceExpr{make_node(ir::CVarRefExpr{af.name, af.width, af.is_signed}),
                                       sc->lsb_offset + sc->width - 1u, sc->lsb_offset});
          return sc->is_signed ? make_node(ir::CCastExpr{0u, true, std::move(sl)}) : sl;
        }
      }
    }
    if (sidx.has_value() || fb != nullptr)
      return capture_outer(expr, mem->member);
    return make_node(ir::CVarRefExpr{.name = mem->member, .width = 32, .is_signed = true});
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    if (const auto chain = ResolveCrvFieldChain(*ix->base, target_cls, design_.classes);
        chain.has_value() && IsArrayLikeField(*chain->leaf)) {
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie, lower_sub(*ix->index));
      return make_node(ir::CArrayIndexExpr{chain->dotted_name,
                                           std::move(ie),
                                           chain->leaf->elem_width,
                                           chain->leaf->elem_signed,
                                           {}});
    }
    if (!refs_target(expr)) {
      if (auto cv = EvalStaticLogic(expr, eval_sidx, fb); cv.has_value() && cv->IsKnown()) {
        return make_node(ir::CConstExpr{.value = std::move(*cv)});
      }
      if (sidx.has_value() || fb != nullptr)
        return capture_outer(expr, "idx");
    }
    if (std::holds_alternative<lang::IdentExpr>(ix->base->node)) {
      if (auto stripped_base = CloneWithoutLocalPrefix(*ix->base); stripped_base.has_value()) {
        if (const auto* clean_id = std::get_if<lang::IdentExpr>(&stripped_base->node);
            clean_id != nullptr) {
          const std::vector<Logic4> celems = lookup_const_array(*clean_id);
          if (!celems.empty() && celems.size() <= 256u) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie, lower_sub(*ix->index));
            ir::ConstraintExprPtr acc =
                make_node(ir::CConstExpr{Logic4::Zero(celems[0].Width(), celems[0].IsSigned())});
            for (size_t k = celems.size(); k-- > 0u;) {
              auto cond = make_node(
                  ir::CBinaryExpr{ir::CBinaryOp::kEq, ie,
                                  make_node(ir::CConstExpr{Logic4::FromU64(32u, k, true)})});
              acc = make_node(ir::CTernaryExpr{
                  std::move(cond), make_node(ir::CConstExpr{celems[k]}), std::move(acc)});
            }
            return acc;
          }
        }
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e, lower_sub(*ix->base));
    const uint32_t bit_idx = static_cast<uint32_t>(
        EvalStaticLogic(*ix->index, eval_sidx, fb).value_or(Logic4::Zero(32)).ToU64().value_or(0));
    return make_node(ir::CSliceExpr{.base = std::move(base_e), .msb = bit_idx, .lsb = bit_idx});
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    const auto lhs_r = EvalStaticLogic(*sl->lhs, eval_sidx, fb);
    const auto rhs_r = EvalStaticLogic(*sl->rhs, eval_sidx, fb);
    if ((!lhs_r.has_value() || !rhs_r.has_value()) && !refs_target(expr) &&
        (sidx.has_value() || fb != nullptr)) {
      return capture_outer(expr, "slice");
    }
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e, lower_sub(*sl->base));
    const uint32_t lhs_v =
        static_cast<uint32_t>(lhs_r.value_or(Logic4::Zero(32)).ToU64().value_or(0));
    const uint32_t rhs_v =
        static_cast<uint32_t>(rhs_r.value_or(Logic4::Zero(32)).ToU64().value_or(0));
    uint32_t msb = lhs_v;
    uint32_t lsb = rhs_v;
    if (sl->kind == lang::SliceKind::kIndexedPlus) {
      lsb = lhs_v;
      msb = lhs_v + (rhs_v > 0 ? rhs_v - 1u : 0u);
    } else if (sl->kind == lang::SliceKind::kIndexedMinus) {
      msb = lhs_v;
      lsb = (lhs_v + 1u >= rhs_v) ? (lhs_v + 1u - rhs_v) : 0u;
    } else if (msb < lsb) {
      std::swap(msb, lsb);
    }
    return make_node(ir::CSliceExpr{.base = std::move(base_e), .msb = msb, .lsb = lsb});
  }
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
    if (!refs_target(expr)) {
      if (auto cv = EvalStaticLogic(expr, eval_sidx, fb); cv.has_value() && cv->IsKnown()) {
        return make_node(ir::CConstExpr{std::move(*cv)});
      }
    }
    std::vector<ir::ConstraintExprPtr> elems;
    elems.reserve(cat->elements.size());
    for (const lang::ExprPtr& el : cat->elements) {
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce, lower_sub(*el));
      elems.push_back(std::move(ce));
    }
    return BuildConstraintConcat(elems, expr.loc);
  }
  if (const auto* rep = std::get_if<lang::ReplicateExpr>(&expr.node); rep != nullptr) {
    if (!refs_target(expr)) {
      if (auto cv = EvalStaticLogic(expr, eval_sidx, fb); cv.has_value() && cv->IsKnown()) {
        return make_node(ir::CConstExpr{std::move(*cv)});
      }
    }
    const auto cnt_r = EvalStaticI64(*rep->count, eval_sidx, fb);
    if (!cnt_r.has_value() || *cnt_r < 0 || *cnt_r > 64) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "replication count in constraint must be in [0, 64]", expr.loc));
    }
    std::vector<ir::ConstraintExprPtr> unit_elems, expanded;
    unit_elems.reserve(rep->elements.size());
    for (const lang::ExprPtr& el : rep->elements) {
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce, lower_sub(*el));
      unit_elems.push_back(std::move(ce));
    }
    expanded.reserve(static_cast<size_t>(*cnt_r) * unit_elems.size());
    for (int64_t c = 0; c < *cnt_r; ++c) {
      expanded.insert(expanded.end(), unit_elems.begin(), unit_elems.end());
    }
    return BuildConstraintConcat(expanded, expr.loc);
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node); u != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op, lower_sub(*u->operand));
    return make_node(ir::CUnaryExpr{.op = MapConstraintUnaryOp(u->op), .operand = std::move(op)});
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&expr.node); b != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr le, lower_sub(*b->lhs));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr re, lower_sub(*b->rhs));
    return make_node(ir::CBinaryExpr{MapConstraintBinaryOp(b->op), std::move(le), std::move(re)});
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&expr.node); t != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce, lower_sub(*t->cond));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr te, lower_sub(*t->then_expr));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ee, lower_sub(*t->else_expr));
    return make_node(ir::CTernaryExpr{std::move(ce), std::move(te), std::move(ee)});
  }
  if (const auto* ie = std::get_if<lang::InsideExpr>(&expr.node); ie != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr val, lower_sub(*ie->value));
    ir::CInsideExpr out{.value = std::move(val), .ranges = {}};
    for (const lang::InsideRange& r : ie->ranges) {
      auto push_r = [&](ir::ConstraintExprPtr lo, ir::ConstraintExprPtr hi) {
        out.ranges.push_back(
            ir::CInsideRange{std::move(lo), std::move(hi), r.is_tol_plus_minus, r.is_tol_plus_pct});
      };
      if (r.high == nullptr) {
        ir::ConstraintExprPtr arr_lo;
        bool matched_target = false;
        if (const auto chain = ResolveCrvFieldChain(*r.low, target_cls, design_.classes);
            chain.has_value()) {
          matched_target = true;
          if (IsArrayLikeField(*chain->leaf)) {
            arr_lo = make_node(ir::CVarRefExpr{chain->dotted_name,
                                               std::max<uint32_t>(1u, chain->leaf->elem_width),
                                               chain->leaf->elem_signed});
          }
        } else if (const auto* aid = std::get_if<lang::IdentExpr>(&r.low->node);
                   aid != nullptr && aid->package_scope.empty() && aid->scope_chain.empty() &&
                   (iter_vars.contains(aid->name) ||
                    (adhoc_fields != nullptr && adhoc_fields->contains(aid->name)))) {
          matched_target = true;
        }
        if (!arr_lo && !matched_target) {
          std::optional<lang::Expr> stripped;
          if (HasLocalScopeRoot(*r.low)) {
            if (auto cl = CloneWithoutLocalPrefix(*r.low); cl.has_value())
              stripped = std::move(*cl);
          }
          const lang::Expr& probe = stripped.has_value() ? *stripped : *r.low;
          if (const auto* aid = std::get_if<lang::IdentExpr>(&probe.node); aid != nullptr) {
            const std::vector<Logic4> celems = lookup_const_array(*aid);
            if (!celems.empty()) {
              for (const Logic4& lv : celems)
                push_r(make_node(ir::CConstExpr{lv}), nullptr);
              continue;
            }
            if (aid->package_scope.empty() && aid->scope_chain.empty() && sidx.has_value()) {
              if (const auto arr_id = LookupFrameArray(*sidx, aid->name, fb); arr_id.has_value()) {
                const ir::SimArray& sa = design_.arrays[arr_id->Index()];
                if (sa.dims.size() == 1u && sa.total_elems > 0u && sa.total_elems <= 256u) {
                  const int32_t step = (sa.dims[0].left <= sa.dims[0].right) ? 1 : -1;
                  for (uint32_t k = 0u; k < sa.total_elems; ++k) {
                    std::vector<ir::IrExprPtr> idxs;
                    idxs.push_back(MakeConstI64(
                        static_cast<int64_t>(sa.dims[0].left) + static_cast<int64_t>(k) * step,
                        expr.loc));
                    const std::string ck =
                        fmt::format("__cap_{}_{}_{}", captures.size(), aid->name, k);
                    captures.emplace_back(
                        ck,
                        std::make_unique<ir::IrExpr>(ir::IrExpr{
                            .node = ir::ArrayReadExpr{*arr_id, std::move(idxs)}, .loc = expr.loc}));
                    push_r(make_node(ir::CVarRefExpr{ck, std::max<uint32_t>(1u, sa.elem_width),
                                                     sa.elem_signed}),
                           nullptr);
                  }
                  continue;
                }
              }
            }
          }
          if (const auto cap = detect_outer_array(*r.low); cap.has_value()) {
            const lang::Expr& cap_expr =
                cap->stripped_expr.has_value() ? *cap->stripped_expr : *r.low;
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                                  LowerExpr(cap_expr, sidx, fb, nullptr, pkg_ctx));
            const std::string_view tag = (cap->kind == ir::HvlKind::kQueue)
                                             ? "q"
                                             : (cap->kind == ir::HvlKind::kAssocArray ? "a" : "d");
            const std::string ck = fmt::format("__cap_arr_{}_{}_{}", tag, captures.size(),
                                               cap->hint.empty() ? "v" : cap->hint);
            captures.emplace_back(ck, std::move(lowered_outer));
            arr_lo = make_node(ir::CVarRefExpr{ck, cap->elem_width, cap->elem_signed});
          }
        }
        if (arr_lo) {
          push_r(std::move(arr_lo), nullptr);
          continue;
        }
      }
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lo, lower_sub(*r.low));
      ir::ConstraintExprPtr hi;
      if (r.high != nullptr) {
        SVPP_ASSIGN_OR_RETURN(hi, lower_sub(*r.high));
      }
      push_r(std::move(lo), std::move(hi));
    }
    return make_node(std::move(out));
  }
  if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node); cast != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op, lower_sub(*cast->operand));
    ir::CCastExpr cc{.operand = std::move(op)};
    static constexpr std::pair<std::string_view, std::pair<uint32_t, bool>> kCasts[] = {
        {"signed", {0u, true}}, {"unsigned", {0u, false}}, {"int", {32u, true}},
        {"byte", {8u, true}},   {"shortint", {16u, true}}, {"longint", {64u, true}},
    };
    bool matched_cast = false;
    for (const auto& [name, ws] : kCasts) {
      if (cast->target_type == name) {
        cc.target_width = ws.first;
        cc.target_signed = ws.second;
        matched_cast = true;
        break;
      }
    }
    if (!matched_cast && cast->target_data_type != nullptr) {
      const lang::ResolvedType rt = ResolveAstTypeQuick(*cast->target_data_type, sidx);
      cc.target_width = std::max<uint32_t>(1u, rt.width);
      cc.target_signed = rt.is_signed;
    } else if (!matched_cast && cast->width_expr != nullptr) {
      cc.target_width = static_cast<uint32_t>(EvalStaticLogic(*cast->width_expr, eval_sidx, fb)
                                                  .value_or(Logic4::FromU64(32, 32))
                                                  .ToU64()
                                                  .value_or(32));
    }
    return make_node(std::move(cc));
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem != nullptr) {
      if (mem->member == "size" && call->args.empty()) {
        if (auto aname = resolve_target_array_name(*mem->base); aname.has_value()) {
          return make_node(ir::CArraySizeExpr{.array_name = std::move(*aname)});
        }
        if (sidx.has_value() || fb != nullptr) {
          return capture_outer(expr, "size");
        }
      }
      if (auto red =
              TryLowerConstraintArrayReduce(*mem->base, mem->member, call, target_cls, adhoc_fields,
                                            sidx, fb, pkg_ctx, iter_vars, captures, expr.loc)) {
        return std::move(*red);
      }
    }
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
        !call->args.empty()) {
      static constexpr std::pair<std::string_view, ir::CSysFunc> kSysFns[] = {
          {"$onehot", ir::CSysFunc::kOneHot},       {"$onehot0", ir::CSysFunc::kOneHot0},
          {"$countones", ir::CSysFunc::kCountOnes}, {"$clog2", ir::CSysFunc::kClog2},
          {"$signed", ir::CSysFunc::kSigned},       {"$unsigned", ir::CSysFunc::kUnsigned},
      };
      for (const auto& [fn, kind] : kSysFns) {
        if (cid->name == fn) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr arg, lower_sub(*call->args[0]));
          return make_node(ir::CSysFuncExpr{.kind = kind, .arg = std::move(arg)});
        }
      }
      if (cid->name == "$bits" && call->args.size() == 1u && call->args[0] != nullptr) {
        const lang::Expr& arg = *call->args[0];
        if (auto tq =
                TryLowerTargetFieldQuery("$bits", arg, target_cls, design_.classes, 1, expr.loc)) {
          return tq;
        }
        if (const auto* aid = std::get_if<lang::IdentExpr>(&arg.node);
            aid != nullptr && aid->package_scope.empty() && aid->scope_chain.empty()) {
          if (const auto iit = iter_vars.find(aid->name); iit != iter_vars.end()) {
            return make_node(ir::CConstExpr{Logic4::FromU64(32u, iit->second.first, true)});
          }
          if (adhoc_fields != nullptr && adhoc_fields->contains(aid->name)) {
            const auto& af = adhoc_fields->at(aid->name);
            const uint64_t bw = (af.is_array && !af.is_dynamic_array && af.fixed_array_size > 0u)
                                    ? static_cast<uint64_t>(af.fixed_array_size) *
                                          std::max<uint32_t>(1u, af.elem_width)
                                    : std::max<uint32_t>(1u, af.width);
            return make_node(ir::CConstExpr{Logic4::FromU64(32u, bw, true)});
          }
        }
        if (auto bits_e = TryLowerBitsCall(*call, sidx, fb, pkg_ctx, expr.loc);
            bits_e.has_value() && bits_e->has_value()) {
          if (const auto* ce = std::get_if<ir::ConstExpr>(&(**bits_e)->node)) {
            return make_node(ir::CConstExpr{ce->value});
          }
        }
        if (auto ev = EvalStaticLogic(expr, eval_sidx, fb); ev.has_value() && ev->IsKnown()) {
          return make_node(ir::CConstExpr{std::move(*ev)});
        }
        if (refs_target(arg)) {
          std::vector<std::pair<std::string, ir::IrExprPtr>> tmp_caps;
          if (auto a_ir = LowerConstraintExpr(arg, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                              iter_vars, tmp_caps);
              a_ir.has_value()) {
            return make_node(
                ir::CConstExpr{Logic4::FromU64(32u, InferConstraintExprWidth(**a_ir), true)});
          }
        }
        const uint32_t w = std::max<uint32_t>(1u, InferAstExprWidth(arg, eval_sidx, fb));
        return make_node(ir::CConstExpr{Logic4::FromU64(32u, w, true)});
      }
      if (IsArrayQueryFuncName(cid->name) && call->args[0] != nullptr) {
        const int64_t dim = (call->args.size() >= 2u && call->args[1] != nullptr)
                                ? EvalStaticI64(*call->args[1], eval_sidx, fb).value_or(1)
                                : 1;
        if (auto tq = TryLowerTargetFieldQuery(cid->name, *call->args[0], target_cls,
                                               design_.classes, dim, expr.loc)) {
          return tq;
        }
        SVPP_ASSIGN_OR_RETURN(lang::Expr stripped_call, CloneWithoutLocalPrefix(expr));
        const auto* scall = std::get_if<lang::CallExpr>(&stripped_call.node);
        const ArrayQueryEvalResult aq =
            EvalArrayQuery(scall != nullptr ? *scall : *call, sidx, fb, pkg_ctx);
        if (aq.const_value.has_value())
          return make_node(ir::CConstExpr{*aq.const_value});
        if ((aq.dyn_dim1.has_value() || aq.needs_runtime_dim) &&
            (sidx.has_value() || fb != nullptr)) {
          return capture_outer(stripped_call, "arrq");
        }
      }
    }
    if (!refs_target(expr)) {
      if (!sidx.has_value() && fb == nullptr) {
        if (auto ev = EvalStaticLogic(expr, eval_sidx, nullptr); ev.has_value() && ev->IsKnown()) {
          return make_node(ir::CConstExpr{std::move(*ev)});
        }
      } else {
        SVPP_ASSIGN_OR_RETURN(lang::Expr cap_expr, CloneWithoutLocalPrefix(expr));
        const lang::Expr* recv_ast = ActiveRandReceiverSlot();
        if (auto* cap_call = std::get_if<lang::CallExpr>(&cap_expr.node);
            cap_call != nullptr && cap_call->callee != nullptr && recv_ast != nullptr &&
            target_cls != nullptr &&
            (!current_class_.IsValid() || current_class_ != target_cls->id)) {
          const auto* orig_cid = std::get_if<lang::IdentExpr>(&call->callee->node);
          if (!(orig_cid != nullptr && orig_cid->package_scope == "local")) {
            if (const auto* ccid = std::get_if<lang::IdentExpr>(&cap_call->callee->node);
                ccid != nullptr && ccid->package_scope.empty() && ccid->scope_chain.empty() &&
                target_cls->vtable.contains(ccid->name)) {
              cap_call->callee = std::make_unique<lang::Expr>(lang::Expr{
                  lang::MemberExpr{CloneAstExpr(recv_ast), ccid->name}, cap_call->callee->loc});
            } else if (auto* cmem = std::get_if<lang::MemberExpr>(&cap_call->callee->node);
                       cmem != nullptr && cmem->base != nullptr &&
                       std::holds_alternative<lang::ThisExpr>(cmem->base->node) &&
                       target_cls->vtable.contains(cmem->member) &&
                       (!current_class_.IsValid() ||
                        !design_.classes[current_class_.Index()].vtable.contains(cmem->member))) {
              cmem->base = CloneAstExpr(recv_ast);
            }
          }
        }
        return capture_outer(cap_expr, "call");
      }
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported expression inside constraint", expr.loc));
}

}  // namespace svpp::frontend::detail
