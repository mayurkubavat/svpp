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

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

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

/// Clones a `local::`-rooted identifier or member chain with the leading `local::` stripped.
std::optional<lang::Expr> StripLocalMemberChain(const lang::Expr& expr) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (id->package_scope != "local" || !id->scope_chain.empty()) {
      return std::nullopt;
    }
    if (id->name == "this") {
      return lang::Expr{.node = lang::ThisExpr{}, .loc = expr.loc};
    }
    return lang::Expr{.node = lang::IdentExpr{.name = id->name}, .loc = expr.loc};
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    auto base = StripLocalMemberChain(*mem->base);
    if (!base.has_value()) {
      return std::nullopt;
    }
    return lang::Expr{
        .node = lang::MemberExpr{.base = std::make_unique<lang::Expr>(std::move(*base)),
                                 .member = mem->member},
        .loc = expr.loc,
    };
  }
  return std::nullopt;
}

struct NestedFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};

/// Unwinds a member chain `[this.]f1.f2...fk` rooted at `target_cls` through nested
/// class-object fields, returning its canonical dotted name and leaf metadata.
std::optional<NestedFieldChain> ResolveNestedFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes) {
  if (target_cls == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> segments;
  const lang::Expr* cur = &expr;
  bool rooted = false;
  for (size_t depth = 0; depth < 32u && cur != nullptr; ++depth) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      segments.push_back(mem->member);
      cur = mem->base.get();
    } else if (std::holds_alternative<lang::ThisExpr>(cur->node)) {
      rooted = true;
      break;
    } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
               id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      segments.push_back(id->name);
      rooted = true;
      break;
    } else {
      return std::nullopt;
    }
  }
  if (!rooted || segments.empty()) {
    return std::nullopt;
  }
  std::ranges::reverse(segments);
  const ir::SimClassDef* cls = target_cls;
  std::string dotted;
  for (size_t i = 0; i < segments.size(); ++i) {
    const auto fit = cls->field_index.find(segments[i]);
    if (fit == cls->field_index.end()) {
      return std::nullopt;
    }
    const ir::ClassFieldMeta& fm = cls->fields[fit->second];
    if (!dotted.empty()) {
      dotted.push_back('.');
    }
    dotted.append(fm.name);
    if (i + 1u < segments.size()) {
      if (fm.hvl_kind != ir::HvlKind::kClassObject || !fm.class_id.IsValid() ||
          fm.class_id.Index() >= classes.size()) {
        return std::nullopt;
      }
      cls = &classes[fm.class_id.Index()];
    } else {
      return NestedFieldChain{.dotted_name = std::move(dotted), .leaf = &fm};
    }
  }
  return std::nullopt;
}

}  // namespace

Result<ir::ConstraintExprPtr> Lowerer::LowerConstraintExpr(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
  auto make_node = [&](ir::ConstraintExprVariant v) -> ir::ConstraintExprPtr {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = expr.loc});
  };
  auto capture_outer = [&](const lang::Expr& cap_expr, const std::string& hint_name, uint32_t width,
                           bool is_signed) -> Result<ir::ConstraintExprPtr> {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                          LowerExpr(cap_expr, sidx, fb, nullptr, pkg_ctx));
    const std::string cap_key =
        fmt::format("__cap_{}_{}", captures.size(), hint_name.empty() ? "v" : hint_name);
    captures.emplace_back(cap_key, std::move(lowered_outer));
    return make_node(ir::CVarRefExpr{.name = cap_key, .width = width, .is_signed = is_signed});
  };
  auto is_target_ident_array = [&](const lang::IdentExpr& aid) -> bool {
    if (!aid.package_scope.empty() || !aid.scope_chain.empty()) {
      return false;
    }
    if (target_cls != nullptr) {
      if (const auto fit = target_cls->field_index.find(aid.name);
          fit != target_cls->field_index.end()) {
        return IsArrayLikeField(target_cls->fields[fit->second]);
      }
    }
    if (adhoc_fields != nullptr) {
      if (const auto ait = adhoc_fields->find(aid.name); ait != adhoc_fields->end()) {
        return ait->second.is_array;
      }
    }
    return false;
  };
  auto capture_from_signal = [&](const ir::SimSignal& s,
                                 const std::string& hint) -> std::optional<OuterArrayCapture> {
    if (s.hvl_kind != ir::HvlKind::kQueue && s.hvl_kind != ir::HvlKind::kDynArray) {
      return std::nullopt;
    }
    return OuterArrayCapture{
        .kind = s.hvl_kind,
        .elem_width = std::max<uint32_t>(1u, s.hvl_elem_width),
        .elem_signed = s.hvl_elem_signed,
        .hint = hint,
    };
  };
  auto capture_from_field = [&](const ir::ClassFieldMeta& fm,
                                const std::string& hint) -> std::optional<OuterArrayCapture> {
    if (!IsArrayLikeField(fm)) {
      return std::nullopt;
    }
    return OuterArrayCapture{
        .kind = (fm.hvl_kind == ir::HvlKind::kQueue) ? ir::HvlKind::kQueue : ir::HvlKind::kDynArray,
        .elem_width = std::max<uint32_t>(1u, fm.elem_width),
        .elem_signed = fm.elem_signed,
        .hint = hint,
    };
  };
  auto detect_outer_array = [&](const lang::Expr& orig_e) -> std::optional<OuterArrayCapture> {
    if (!sidx.has_value() && fb == nullptr) {
      return std::nullopt;
    }
    std::optional<lang::Expr> stripped = StripLocalMemberChain(orig_e);
    const lang::Expr& e = stripped.has_value() ? *stripped : orig_e;
    auto attach = [&](std::optional<OuterArrayCapture> cap) -> std::optional<OuterArrayCapture> {
      if (cap.has_value() && stripped.has_value()) {
        cap->stripped_expr = std::move(*stripped);
      }
      return cap;
    };
    if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node); mem != nullptr) {
      const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
      if (cdef == nullptr) {
        cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
      }
      if (cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          return attach(capture_from_field(cdef->fields[fit->second], mem->member));
        }
        if (const auto sfit = cdef->static_fields.find(mem->member);
            sfit != cdef->static_fields.end()) {
          return attach(capture_from_signal(design_.signals[sfit->second.Index()], mem->member));
        }
      }
      return std::nullopt;
    }
    if (const auto* aid = std::get_if<lang::IdentExpr>(&e.node); aid != nullptr) {
      if (!aid->scope_chain.empty() || !aid->package_scope.empty()) {
        if (const auto cid = ResolveScopedClassTarget(*aid, sidx); cid.has_value()) {
          ClassId walk = *cid;
          for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
            const ir::SimClassDef& cdef = design_.classes[walk.Index()];
            if (const auto sfit = cdef.static_fields.find(aid->name);
                sfit != cdef.static_fields.end()) {
              return capture_from_signal(design_.signals[sfit->second.Index()], aid->name);
            }
            walk = cdef.base_class;
          }
        }
        return std::nullopt;
      }
      if (fb != nullptr) {
        if (const auto it = fb->slot_by_name.find(aid->name); it != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[it->second];
          if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray) {
            return attach(OuterArrayCapture{
                .kind = lm.hvl_kind,
                .elem_width = std::max<uint32_t>(1u, lm.hvl_elem_width),
                .elem_signed = lm.hvl_elem_signed,
                .hint = aid->name,
            });
          }
          return std::nullopt;
        }
        if (const auto sit = fb->static_signals.find(aid->name); sit != fb->static_signals.end()) {
          return attach(capture_from_signal(design_.signals[sit->second.Index()], aid->name));
        }
      }
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
        if (const auto fit = cur.field_index.find(aid->name); fit != cur.field_index.end()) {
          return attach(capture_from_field(cur.fields[fit->second], aid->name));
        }
        if (const auto sfit = cur.static_fields.find(aid->name); sfit != cur.static_fields.end()) {
          return attach(capture_from_signal(design_.signals[sfit->second.Index()], aid->name));
        }
      }
      if (sidx.has_value()) {
        if (const auto sit = scopes_[*sidx].signals.find(aid->name);
            sit != scopes_[*sidx].signals.end()) {
          return attach(capture_from_signal(design_.signals[sit->second.Index()], aid->name));
        }
      }
    }
    return std::nullopt;
  };

  if (HasLocalScopeRoot(expr)) {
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
    // 1. `foreach` iterator variable
    if (const auto iit = iter_vars.find(id->name); iit != iter_vars.end()) {
      return make_node(ir::CVarRefExpr{
          .name = id->name, .width = iit->second.first, .is_signed = iit->second.second});
    }
    // 2. Target class field
    if (target_cls != nullptr) {
      if (const auto fit = target_cls->field_index.find(id->name);
          fit != target_cls->field_index.end()) {
        const ir::ClassFieldMeta& fm = target_cls->fields[fit->second];
        return make_node(
            ir::CVarRefExpr{.name = fm.name, .width = fm.width, .is_signed = fm.is_signed});
      }
      // Class value parameter / class-local enum constant (walk inheritance chain)
      if (id->package_scope.empty()) {
        ClassId walk = target_cls->id;
        for (uint32_t g = 0; g < 32u && walk.IsValid() && walk.Index() < class_param_envs_.size();
             ++g) {
          const auto& vmap = class_param_envs_[walk.Index()].val_params;
          if (const auto pit = vmap.find(id->name); pit != vmap.end()) {
            return make_node(ir::CConstExpr{.value = pit->second});
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
    }
    // Scoped class enum constant / parameter (`cls::ENUM_LIT`)
    if (!id->package_scope.empty()) {
      if (const auto cit = design_.class_by_name.find(id->package_scope);
          cit != design_.class_by_name.end() && cit->second.Index() < class_param_envs_.size()) {
        ClassId walk = cit->second;
        for (uint32_t g = 0; g < 32u && walk.IsValid() && walk.Index() < class_param_envs_.size();
             ++g) {
          const auto& vmap = class_param_envs_[walk.Index()].val_params;
          if (const auto pit = vmap.find(id->name); pit != vmap.end()) {
            return make_node(ir::CConstExpr{.value = pit->second});
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
    }
    // 3. Ad-hoc `std::randomize` target
    if (adhoc_fields != nullptr) {
      if (const auto ait = adhoc_fields->find(id->name); ait != adhoc_fields->end()) {
        return make_node(ir::CVarRefExpr{.name = ait->second.name,
                                         .width = ait->second.width,
                                         .is_signed = ait->second.is_signed});
      }
    }
    // 4. Compile-time parameter / enum constant in scope, owning package, imported packages, or
    // $unit
    if (sidx.has_value() && scopes_[*sidx].elab != nullptr) {
      const ScopeContext& sc = scopes_[*sidx];
      if (const auto* pv = sc.elab->FindParam(id->name); pv != nullptr) {
        if (const auto* lv = std::get_if<Logic4>(pv); lv != nullptr) {
          return make_node(ir::CConstExpr{.value = *lv});
        }
      }
      if (const auto* ev = sc.elab->FindEnumConstant(id->name); ev != nullptr) {
        return make_node(ir::CConstExpr{.value = *ev});
      }
    }
    {
      const std::string eff_pkg = !pkg_ctx.empty()
                                      ? pkg_ctx
                                      : ((target_cls != nullptr && target_cls->id.IsValid() &&
                                          target_cls->id.Index() < class_pkg_by_id_.size())
                                             ? class_pkg_by_id_[target_cls->id.Index()]
                                             : std::string{});
      if (auto pkg_e = TryLowerPackageConstIdent(*id, sidx, eff_pkg, expr.loc); pkg_e != nullptr) {
        if (const auto* ce = std::get_if<ir::ConstExpr>(&pkg_e->node); ce != nullptr) {
          return make_node(ir::CConstExpr{.value = ce->value});
        }
      }
    }
    // 5. Capture outer local or module signal (for inline `with { x == limit; }`)
    uint32_t w = 32;
    bool is_s = true;
    if (fb != nullptr) {
      if (const auto lit_t = fb->type_by_name.find(id->name); lit_t != fb->type_by_name.end()) {
        w = lit_t->second.width;
        is_s = lit_t->second.is_signed;
      }
    }
    if (sidx.has_value()) {
      if (const auto sit = scopes_[*sidx].signals.find(id->name);
          sit != scopes_[*sidx].signals.end()) {
        w = design_.signals[sit->second.Index()].width;
        is_s = design_.signals[sit->second.Index()].is_signed;
      }
    }
    if (sidx.has_value() || fb != nullptr) {
      return capture_outer(expr, id->name, w, is_s);
    }
    return make_node(ir::CVarRefExpr{.name = id->name, .width = 32, .is_signed = true});
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    if (mem->member == "size") {
      if (const auto* aid = std::get_if<lang::IdentExpr>(&mem->base->node);
          aid != nullptr && is_target_ident_array(*aid)) {
        return make_node(ir::CArraySizeExpr{.array_name = aid->name});
      }
      if (const auto chain = ResolveNestedFieldChain(*mem->base, target_cls, design_.classes);
          chain.has_value() && IsArrayLikeField(*chain->leaf)) {
        return make_node(ir::CArraySizeExpr{.array_name = chain->dotted_name});
      }
    }
    if (auto red = TryLowerConstraintArrayReduce(*mem->base, mem->member, nullptr, target_cls,
                                                 adhoc_fields, sidx, fb, pkg_ctx, iter_vars,
                                                 captures, expr.loc);
        red.has_value()) {
      return std::move(*red);
    }
    if (auto oam = TryLowerConstraintObjArrayMember(*mem, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures, expr.loc);
        oam.has_value()) {
      return std::move(*oam);
    }
    if (const auto chain = ResolveNestedFieldChain(expr, target_cls, design_.classes);
        chain.has_value() && !chain->leaf->class_id.IsValid()) {
      return make_node(ir::CVarRefExpr{.name = chain->dotted_name,
                                       .width = chain->leaf->width,
                                       .is_signed = chain->leaf->is_signed});
    }
    if (sidx.has_value() || fb != nullptr) {
      return capture_outer(expr, mem->member, 32, true);
    }
    return make_node(ir::CVarRefExpr{.name = mem->member, .width = 32, .is_signed = true});
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&ix->base->node); aid != nullptr) {
      uint32_t ew = 32;
      bool es = false;
      bool is_arr = false;
      if (target_cls != nullptr) {
        if (const auto fit = target_cls->field_index.find(aid->name);
            fit != target_cls->field_index.end()) {
          const ir::ClassFieldMeta& fm = target_cls->fields[fit->second];
          if (fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
              fm.hvl_kind == ir::HvlKind::kDynArray) {
            is_arr = true;
            ew = fm.elem_width;
            es = fm.elem_signed;
          }
        }
      }
      if (is_arr) {
        SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie,
                              LowerConstraintExpr(*ix->index, target_cls, adhoc_fields, sidx, fb,
                                                  pkg_ctx, iter_vars, captures));
        return make_node(ir::CArrayIndexExpr{
            .array_name = aid->name, .index = std::move(ie), .elem_width = ew, .elem_signed = es});
      }
    } else if (const auto chain = ResolveNestedFieldChain(*ix->base, target_cls, design_.classes);
               chain.has_value() &&
               (chain->leaf->is_array || chain->leaf->hvl_kind == ir::HvlKind::kQueue ||
                chain->leaf->hvl_kind == ir::HvlKind::kDynArray)) {
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie,
                            LowerConstraintExpr(*ix->index, target_cls, adhoc_fields, sidx, fb,
                                                pkg_ctx, iter_vars, captures));
      return make_node(ir::CArrayIndexExpr{.array_name = chain->dotted_name,
                                           .index = std::move(ie),
                                           .elem_width = chain->leaf->elem_width,
                                           .elem_signed = chain->leaf->elem_signed});
    }
    // Single-bit select `x[k]`
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e,
                          LowerConstraintExpr(*ix->base, target_cls, adhoc_fields, sidx, fb,
                                              pkg_ctx, iter_vars, captures));
    const uint32_t bit_idx = static_cast<uint32_t>(EvalStaticLogic(*ix->index, sidx.value_or(0))
                                                       .value_or(Logic4::Zero(32))
                                                       .ToU64()
                                                       .value_or(0));
    return make_node(ir::CSliceExpr{.base = std::move(base_e), .msb = bit_idx, .lsb = bit_idx});
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e,
                          LowerConstraintExpr(*sl->base, target_cls, adhoc_fields, sidx, fb,
                                              pkg_ctx, iter_vars, captures));
    const uint32_t lhs_v = static_cast<uint32_t>(
        EvalStaticLogic(*sl->lhs, sidx.value_or(0)).value_or(Logic4::Zero(32)).ToU64().value_or(0));
    const uint32_t rhs_v = static_cast<uint32_t>(
        EvalStaticLogic(*sl->rhs, sidx.value_or(0)).value_or(Logic4::Zero(32)).ToU64().value_or(0));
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
  if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node); u != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op,
                          LowerConstraintExpr(*u->operand, target_cls, adhoc_fields, sidx, fb,
                                              pkg_ctx, iter_vars, captures));
    ir::CUnaryOp cop = ir::CUnaryOp::kPlus;
    switch (u->op) {
      case lang::UnaryOp::kPlus:
        cop = ir::CUnaryOp::kPlus;
        break;
      case lang::UnaryOp::kMinus:
        cop = ir::CUnaryOp::kMinus;
        break;
      case lang::UnaryOp::kBitNot:
        cop = ir::CUnaryOp::kBitNot;
        break;
      case lang::UnaryOp::kLogNot:
        cop = ir::CUnaryOp::kLogNot;
        break;
      case lang::UnaryOp::kRedAnd:
        cop = ir::CUnaryOp::kRedAnd;
        break;
      case lang::UnaryOp::kRedNand:
        cop = ir::CUnaryOp::kRedNand;
        break;
      case lang::UnaryOp::kRedOr:
        cop = ir::CUnaryOp::kRedOr;
        break;
      case lang::UnaryOp::kRedNor:
        cop = ir::CUnaryOp::kRedNor;
        break;
      case lang::UnaryOp::kRedXor:
        cop = ir::CUnaryOp::kRedXor;
        break;
      case lang::UnaryOp::kRedXnor:
        cop = ir::CUnaryOp::kRedXnor;
        break;
      default:
        break;
    }
    return make_node(ir::CUnaryExpr{.op = cop, .operand = std::move(op)});
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&expr.node); b != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr le,
                          LowerConstraintExpr(*b->lhs, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                              iter_vars, captures));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr re,
                          LowerConstraintExpr(*b->rhs, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                              iter_vars, captures));
    ir::CBinaryOp cop = ir::CBinaryOp::kAdd;
    switch (b->op) {
      case lang::BinaryOp::kAdd:
        cop = ir::CBinaryOp::kAdd;
        break;
      case lang::BinaryOp::kSub:
        cop = ir::CBinaryOp::kSub;
        break;
      case lang::BinaryOp::kMul:
        cop = ir::CBinaryOp::kMul;
        break;
      case lang::BinaryOp::kDiv:
        cop = ir::CBinaryOp::kDiv;
        break;
      case lang::BinaryOp::kMod:
        cop = ir::CBinaryOp::kMod;
        break;
      case lang::BinaryOp::kBitAnd:
        cop = ir::CBinaryOp::kBitAnd;
        break;
      case lang::BinaryOp::kBitOr:
        cop = ir::CBinaryOp::kBitOr;
        break;
      case lang::BinaryOp::kBitXor:
        cop = ir::CBinaryOp::kBitXor;
        break;
      case lang::BinaryOp::kBitXnor:
        cop = ir::CBinaryOp::kBitXnor;
        break;
      case lang::BinaryOp::kLogAnd:
        cop = ir::CBinaryOp::kLogAnd;
        break;
      case lang::BinaryOp::kLogOr:
        cop = ir::CBinaryOp::kLogOr;
        break;
      case lang::BinaryOp::kImplies:
        cop = ir::CBinaryOp::kImplies;
        break;
      case lang::BinaryOp::kIff:
        cop = ir::CBinaryOp::kIff;
        break;
      case lang::BinaryOp::kEq:
      case lang::BinaryOp::kCaseEq:
      case lang::BinaryOp::kWildEq:
        cop = ir::CBinaryOp::kEq;
        break;
      case lang::BinaryOp::kNeq:
      case lang::BinaryOp::kCaseNeq:
      case lang::BinaryOp::kWildNeq:
        cop = ir::CBinaryOp::kNeq;
        break;
      case lang::BinaryOp::kLt:
        cop = ir::CBinaryOp::kLt;
        break;
      case lang::BinaryOp::kLe:
        cop = ir::CBinaryOp::kLe;
        break;
      case lang::BinaryOp::kGt:
        cop = ir::CBinaryOp::kGt;
        break;
      case lang::BinaryOp::kGe:
        cop = ir::CBinaryOp::kGe;
        break;
      case lang::BinaryOp::kShl:
        cop = ir::CBinaryOp::kShl;
        break;
      case lang::BinaryOp::kShr:
        cop = ir::CBinaryOp::kShr;
        break;
      case lang::BinaryOp::kAShl:
        cop = ir::CBinaryOp::kAShl;
        break;
      case lang::BinaryOp::kAShr:
        cop = ir::CBinaryOp::kAShr;
        break;
      default:
        cop = ir::CBinaryOp::kAdd;
        break;
    }
    return make_node(ir::CBinaryExpr{.op = cop, .lhs = std::move(le), .rhs = std::move(re)});
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&expr.node); t != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce,
                          LowerConstraintExpr(*t->cond, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                              iter_vars, captures));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr te,
                          LowerConstraintExpr(*t->then_expr, target_cls, adhoc_fields, sidx, fb,
                                              pkg_ctx, iter_vars, captures));
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ee,
                          LowerConstraintExpr(*t->else_expr, target_cls, adhoc_fields, sidx, fb,
                                              pkg_ctx, iter_vars, captures));
    return make_node(ir::CTernaryExpr{
        .cond = std::move(ce), .then_expr = std::move(te), .else_expr = std::move(ee)});
  }
  if (const auto* ie = std::get_if<lang::InsideExpr>(&expr.node); ie != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr val,
                          LowerConstraintExpr(*ie->value, target_cls, adhoc_fields, sidx, fb,
                                              pkg_ctx, iter_vars, captures));
    ir::CInsideExpr out;
    out.value = std::move(val);
    for (const lang::InsideRange& r : ie->ranges) {
      if (r.high == nullptr) {
        ir::ConstraintExprPtr arr_lo;
        bool matched_target_field = false;
        if (const auto* aid = std::get_if<lang::IdentExpr>(&r.low->node);
            aid != nullptr && aid->package_scope.empty() && aid->scope_chain.empty()) {
          if (target_cls != nullptr) {
            if (const auto fit = target_cls->field_index.find(aid->name);
                fit != target_cls->field_index.end()) {
              matched_target_field = true;
              const ir::ClassFieldMeta& fm = target_cls->fields[fit->second];
              if (IsArrayLikeField(fm)) {
                arr_lo = make_node(ir::CVarRefExpr{
                    .name = fm.name,
                    .width = std::max<uint32_t>(1u, fm.elem_width),
                    .is_signed = fm.elem_signed,
                });
              }
            }
          }
          if (!matched_target_field &&
              (iter_vars.contains(aid->name) ||
               (adhoc_fields != nullptr && adhoc_fields->contains(aid->name)))) {
            matched_target_field = true;
          }
        } else if (const auto chain = ResolveNestedFieldChain(*r.low, target_cls, design_.classes);
                   chain.has_value()) {
          matched_target_field = true;
          if (IsArrayLikeField(*chain->leaf)) {
            arr_lo = make_node(ir::CVarRefExpr{
                .name = chain->dotted_name,
                .width = std::max<uint32_t>(1u, chain->leaf->elem_width),
                .is_signed = chain->leaf->elem_signed,
            });
          }
        }
        if (!arr_lo && !matched_target_field) {
          if (const auto cap = detect_outer_array(*r.low); cap.has_value()) {
            const lang::Expr& cap_expr =
                cap->stripped_expr.has_value() ? *cap->stripped_expr : *r.low;
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                                  LowerExpr(cap_expr, sidx, fb, nullptr, pkg_ctx));
            const std::string_view kind_tag = (cap->kind == ir::HvlKind::kQueue) ? "q" : "d";
            const std::string cap_key = fmt::format("__cap_arr_{}_{}_{}", kind_tag, captures.size(),
                                                    cap->hint.empty() ? "v" : cap->hint);
            captures.emplace_back(cap_key, std::move(lowered_outer));
            arr_lo = make_node(ir::CVarRefExpr{
                .name = cap_key,
                .width = cap->elem_width,
                .is_signed = cap->elem_signed,
            });
          }
        }
        if (arr_lo) {
          out.ranges.push_back(ir::CInsideRange{.low = std::move(arr_lo),
                                                .high = nullptr,
                                                .is_tol_plus_minus = r.is_tol_plus_minus,
                                                .is_tol_plus_pct = r.is_tol_plus_pct});
          continue;
        }
      }
      SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lo,
                            LowerConstraintExpr(*r.low, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                                iter_vars, captures));
      ir::ConstraintExprPtr hi;
      if (r.high != nullptr) {
        SVPP_ASSIGN_OR_RETURN(hi, LowerConstraintExpr(*r.high, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
      }
      out.ranges.push_back(ir::CInsideRange{.low = std::move(lo),
                                            .high = std::move(hi),
                                            .is_tol_plus_minus = r.is_tol_plus_minus,
                                            .is_tol_plus_pct = r.is_tol_plus_pct});
    }
    return make_node(std::move(out));
  }
  if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node); cast != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op,
                          LowerConstraintExpr(*cast->operand, target_cls, adhoc_fields, sidx, fb,
                                              pkg_ctx, iter_vars, captures));
    ir::CCastExpr cc;
    cc.operand = std::move(op);
    if (cast->target_type == "signed") {
      cc.target_signed = true;
    } else if (cast->target_type == "unsigned") {
      cc.target_signed = false;
    } else if (cast->target_type == "int") {
      cc.target_width = 32;
      cc.target_signed = true;
    } else if (cast->target_type == "byte") {
      cc.target_width = 8;
      cc.target_signed = true;
    } else if (cast->target_type == "shortint") {
      cc.target_width = 16;
      cc.target_signed = true;
    } else if (cast->target_type == "longint") {
      cc.target_width = 64;
      cc.target_signed = true;
    } else if (cast->target_data_type != nullptr) {
      const lang::ResolvedType rt = ResolveAstTypeQuick(*cast->target_data_type, sidx);
      cc.target_width = std::max<uint32_t>(1u, rt.width);
      cc.target_signed = rt.is_signed;
    } else if (cast->width_expr != nullptr) {
      cc.target_width = static_cast<uint32_t>(EvalStaticLogic(*cast->width_expr, sidx.value_or(0))
                                                  .value_or(Logic4::FromU64(32, 32))
                                                  .ToU64()
                                                  .value_or(32));
    }
    return make_node(std::move(cc));
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem != nullptr) {
      if (mem->member == "size" && call->args.empty()) {
        if (const auto* aid = std::get_if<lang::IdentExpr>(&mem->base->node);
            aid != nullptr && is_target_ident_array(*aid)) {
          return make_node(ir::CArraySizeExpr{.array_name = aid->name});
        }
        if (const auto chain = ResolveNestedFieldChain(*mem->base, target_cls, design_.classes);
            chain.has_value() && IsArrayLikeField(*chain->leaf)) {
          return make_node(ir::CArraySizeExpr{.array_name = chain->dotted_name});
        }
        if (sidx.has_value() || fb != nullptr) {
          if (auto stripped_base = StripLocalMemberChain(*mem->base); stripped_base.has_value()) {
            lang::Expr stripped_call{
                .node =
                    lang::CallExpr{
                        .callee = std::make_unique<lang::Expr>(lang::Expr{
                            .node = lang::MemberExpr{.base = std::make_unique<lang::Expr>(
                                                         std::move(*stripped_base)),
                                                     .member = mem->member},
                            .loc = call->callee->loc})},
                .loc = expr.loc};
            return capture_outer(stripped_call, "size", 32, true);
          }
          return capture_outer(expr, "size", 32, true);
        }
      }
      if (auto red =
              TryLowerConstraintArrayReduce(*mem->base, mem->member, call, target_cls, adhoc_fields,
                                            sidx, fb, pkg_ctx, iter_vars, captures, expr.loc);
          red.has_value()) {
        return std::move(*red);
      }
    }
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && !call->args.empty()) {
      std::optional<ir::CSysFunc> kind;
      if (cid->name == "$onehot") {
        kind = ir::CSysFunc::kOneHot;
      } else if (cid->name == "$onehot0") {
        kind = ir::CSysFunc::kOneHot0;
      } else if (cid->name == "$countones") {
        kind = ir::CSysFunc::kCountOnes;
      } else if (cid->name == "$clog2") {
        kind = ir::CSysFunc::kClog2;
      } else if (cid->name == "$signed") {
        kind = ir::CSysFunc::kSigned;
      } else if (cid->name == "$unsigned") {
        kind = ir::CSysFunc::kUnsigned;
      }
      if (kind.has_value()) {
        SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr arg,
                              LowerConstraintExpr(*call->args[0], target_cls, adhoc_fields, sidx,
                                                  fb, pkg_ctx, iter_vars, captures));
        return make_node(ir::CSysFuncExpr{.kind = *kind, .arg = std::move(arg)});
      }
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported expression inside constraint", expr.loc));
}

}  // namespace svpp::frontend::detail
