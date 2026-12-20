#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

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

void Lowerer::CollectOutOfBlockConstraints(const lang::ElaboratedInstance& inst,
                                           std::vector<const lang::ConstraintDecl*>& out) const {
  for (const lang::ConstraintDecl* c : inst.out_of_block_constraints) {
    out.push_back(c);
  }
  for (const lang::ElaboratedInstance& ch : inst.children) {
    CollectOutOfBlockConstraints(ch, out);
  }
}

void Lowerer::BuildAllConstraintClassIrs() {
  std::vector<const lang::ConstraintDecl*> out_of_block;
  out_of_block.reserve(elab_.unit_constraints.size());
  for (const lang::ConstraintDecl* c : elab_.unit_constraints) {
    out_of_block.push_back(c);
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    (void)pname;
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* c = std::get_if<lang::ConstraintDecl>(&item.node); c != nullptr) {
        out_of_block.push_back(c);
      }
    }
  }
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    CollectOutOfBlockConstraints(root, out_of_block);
  }

  for (size_t i = 0; i < design_.classes.size(); ++i) {
    const ir::SimClassDef& def = design_.classes[i];
    std::vector<size_t> chain;
    size_t cur = i;
    for (size_t guard = 0; guard < 32; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid()) {
        break;
      }
      cur = design_.classes[cur].base_class.Index();
    }
    std::ranges::reverse(chain);

    bool has_crv = false;
    for (const ir::ClassFieldMeta& fm : def.fields) {
      if (fm.rand_qual != ir::RandQualifier::kNone) {
        has_crv = true;
        break;
      }
    }

    // Collect constraints in inheritance order (derived name overrides base name).
    std::vector<std::string> block_order;
    std::unordered_map<std::string, const lang::ConstraintDecl*> block_by_name;
    for (size_t ci : chain) {
      const lang::ClassDecl* cls_decl = class_ast_by_id_[ci];
      for (const lang::ConstraintDecl& cd : cls_decl->constraints) {
        if (cd.is_extern && cd.items.empty()) {
          continue;
        }
        if (!block_by_name.contains(cd.name)) {
          block_order.push_back(cd.name);
        }
        block_by_name[cd.name] = &cd;
        has_crv = true;
      }
      for (const lang::ConstraintDecl* oob : out_of_block) {
        if (oob->class_scope == cls_decl->name) {
          if (!block_by_name.contains(oob->name)) {
            block_order.push_back(oob->name);
          }
          block_by_name[oob->name] = oob;
          has_crv = true;
        }
      }
    }

    if (!has_crv) {
      continue;
    }

    ir::ConstraintClassIR ccir;
    ccir.class_id = def.id;
    ccir.name = def.name;
    for (const ir::ClassFieldMeta& fm : def.fields) {
      if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid()) {
        // IEEE 1800-2023 §18.4: randomization never modifies class handles; reachable non-null
        // `rand` sub-objects are flattened dynamically by dynamic runtime class_id at solve time.
        continue;
      }
      const bool is_arr_or_q = fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
                               fm.hvl_kind == ir::HvlKind::kDynArray;
      const uint32_t ew = is_arr_or_q ? std::max<uint32_t>(1u, fm.elem_width) : fm.width;
      const bool is_handle_elem = fm.class_id.IsValid();
      ccir.fields.push_back(ir::RandFieldDecl{
          .name = fm.name,
          .field_index = fm.field_index,
          .width = ew,
          .is_signed = is_arr_or_q ? fm.elem_signed : fm.is_signed,
          .qual = is_handle_elem ? ir::RandQualifier::kNone : fm.rand_qual,
          .is_array = is_arr_or_q,
          .is_dynamic_array =
              fm.is_dynamic_array || (fm.hvl_kind == ir::HvlKind::kQueue && !is_handle_elem &&
                                      fm.rand_qual != ir::RandQualifier::kNone),
          .fixed_array_size = fm.fixed_array_size,
          .elem_width = ew,
          .elem_signed = fm.elem_signed,
          .loc = SourceLoc::Unknown(),
      });
    }

    current_class_ = def.id;
    const std::string cls_pkg =
        (i < class_pkg_by_id_.size()) ? class_pkg_by_id_[i] : std::string{};
    std::vector<std::pair<std::string, ir::IrExprPtr>> unused_captures;
    for (const std::string& bname : block_order) {
      const lang::ConstraintDecl* cd = block_by_name[bname];
      ir::ConstraintBlockIR blk;
      blk.name = cd->name;
      blk.is_soft = cd->is_soft;
      blk.enabled_by_default = true;
      blk.loc = cd->loc;
      std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
      for (const lang::AstConstraintItem& item : cd->items) {
        if (auto lowered = LowerConstraintItem(item, &def, nullptr, std::nullopt, nullptr, cls_pkg,
                                               iter_vars, unused_captures);
            lowered.has_value()) {
          blk.items.push_back(std::move(*lowered));
        }
      }
      ccir.constraints.push_back(std::move(blk));
    }
    // IEEE 1800-2023 §6.19 / §18.5: Implicitly restrict active `rand`/`randc` enum fields
    // (and enum arrays) to their declared enum member values.
    ir::ConstraintBlockIR enum_blk;
    enum_blk.name = "__svpp_enum_domains";
    enum_blk.is_soft = false;
    enum_blk.enabled_by_default = true;
    for (const ir::ClassFieldMeta& fm : def.fields) {
      if (fm.rand_qual == ir::RandQualifier::kNone || fm.class_id.IsValid()) {
        continue;
      }
      const bool is_arr_or_q = fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
                               fm.hvl_kind == ir::HvlKind::kDynArray;
      const std::optional<uint32_t> eid = fm.enum_id;
      if (!eid.has_value() || *eid >= design_.enums.size() ||
          design_.enums[*eid].members.empty()) {
        continue;
      }
      const ir::SimEnumDef& edef = design_.enums[*eid];
      std::vector<ir::CInsideRange> ranges;
      ranges.reserve(edef.members.size());
      for (const auto& [mname, mval] : edef.members) {
        (void)mname;
        auto cv = std::make_shared<ir::ConstraintExpr>(
            ir::ConstraintExpr{.node = ir::CConstExpr{.value = mval}, .loc = SourceLoc::Unknown()});
        ranges.push_back(ir::CInsideRange{.low = cv, .high = nullptr});
      }
      if (!is_arr_or_q) {
        auto target = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CVarRefExpr{.name = fm.name, .width = fm.width, .is_signed = fm.is_signed},
            .loc = SourceLoc::Unknown()});
        auto ins = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CInsideExpr{.value = std::move(target), .ranges = std::move(ranges)},
            .loc = SourceLoc::Unknown()});
        enum_blk.items.push_back(ir::ConstraintItem{
            .node = ir::ConstraintExprItem{.expr = std::move(ins), .is_soft = false},
            .loc = SourceLoc::Unknown()});
      } else {
        const std::string ivar = "__enum_i";
        auto idx_e = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CVarRefExpr{.name = ivar, .width = 32u, .is_signed = true},
            .loc = SourceLoc::Unknown()});
        auto elem = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CArrayIndexExpr{.array_name = fm.name,
                                        .index = std::move(idx_e),
                                        .elem_width = std::max<uint32_t>(1u, fm.elem_width),
                                        .elem_signed = fm.elem_signed},
            .loc = SourceLoc::Unknown()});
        auto ins = std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
            .node = ir::CInsideExpr{.value = std::move(elem), .ranges = std::move(ranges)},
            .loc = SourceLoc::Unknown()});
        ir::ForeachConstraintItem fe;
        fe.array_name = fm.name;
        fe.iter_var = ivar;
        fe.body.push_back(ir::ConstraintItem{
            .node = ir::ConstraintExprItem{.expr = std::move(ins), .is_soft = false},
            .loc = SourceLoc::Unknown()});
        enum_blk.items.push_back(
            ir::ConstraintItem{.node = std::move(fe), .loc = SourceLoc::Unknown()});
      }
    }
    if (!enum_blk.items.empty()) {
      ccir.constraints.push_back(std::move(enum_blk));
    }
    current_class_ = ClassId::Invalid();
    design_.constraint_classes.push_back(std::move(ccir));
  }
}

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
    // 4. Compile-time parameter / enum constant in scope, owning package, imported packages, or $unit
    if (sidx.has_value() && scopes_[*sidx].elab != nullptr) {
      const ScopeContext& sc = scopes_[*sidx];
      if (const auto pit = sc.elab->params.find(id->name); pit != sc.elab->params.end()) {
        if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
          return make_node(ir::CConstExpr{.value = *lv});
        }
      }
      if (const auto eit = sc.elab->enum_constants.find(id->name);
          eit != sc.elab->enum_constants.end()) {
        return make_node(ir::CConstExpr{.value = eit->second});
      }
    }
    {
      const std::string eff_pkg =
          !pkg_ctx.empty()
              ? pkg_ctx
              : ((target_cls != nullptr && target_cls->id.IsValid() &&
                  target_cls->id.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[target_cls->id.Index()]
                     : std::string{});
      if (auto pkg_e = TryLowerPackageConstIdent(*id, sidx, eff_pkg, expr.loc);
          pkg_e != nullptr) {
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
      if (const auto* aid = std::get_if<lang::IdentExpr>(&mem->base->node); aid != nullptr) {
        return make_node(ir::CArraySizeExpr{.array_name = aid->name});
      }
      if (const auto chain = ResolveNestedFieldChain(*mem->base, target_cls, design_.classes);
          chain.has_value() &&
          (chain->leaf->is_array || chain->leaf->hvl_kind == ir::HvlKind::kQueue ||
           chain->leaf->hvl_kind == ir::HvlKind::kDynArray)) {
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
      if (mem->member == "size") {
        if (const auto* aid = std::get_if<lang::IdentExpr>(&mem->base->node); aid != nullptr) {
          return make_node(ir::CArraySizeExpr{.array_name = aid->name});
        }
        if (const auto chain = ResolveNestedFieldChain(*mem->base, target_cls, design_.classes);
            chain.has_value() &&
            (chain->leaf->is_array || chain->leaf->hvl_kind == ir::HvlKind::kQueue ||
             chain->leaf->hvl_kind == ir::HvlKind::kDynArray)) {
          return make_node(ir::CArraySizeExpr{.array_name = chain->dotted_name});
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

Result<ir::ConstraintItem> Lowerer::LowerConstraintItem(
    const lang::AstConstraintItem& item, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
  return std::visit(
      [&](const auto& node) -> Result<ir::ConstraintItem> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::AstConstraintExpr>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr e,
                                LowerConstraintExpr(*node.expr, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures));
          return ir::ConstraintItem{
              .node = ir::ConstraintExprItem{.expr = std::move(e),
                                             .is_soft = node.is_soft,
                                             .is_disable_soft = node.is_disable_soft},
              .loc = item.loc,
          };
        } else if constexpr (std::is_same_v<T, lang::AstDistConstraint>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr tgt,
                                LowerConstraintExpr(*node.target, target_cls, adhoc_fields, sidx,
                                                    fb, pkg_ctx, iter_vars, captures));
          ir::DistConstraintItem dc;
          dc.target = std::move(tgt);
          dc.is_soft = node.is_soft;
          for (const lang::AstDistItem& di : node.items) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lo,
                                  LowerConstraintExpr(*di.low, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            ir::ConstraintExprPtr hi;
            if (di.high != nullptr) {
              SVPP_ASSIGN_OR_RETURN(
                  hi, LowerConstraintExpr(*di.high, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                          iter_vars, captures));
            }
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr w,
                                  LowerConstraintExpr(*di.weight, target_cls, adhoc_fields, sidx,
                                                      fb, pkg_ctx, iter_vars, captures));
            dc.items.push_back(ir::DistItemIR{
                .low = std::move(lo),
                .high = std::move(hi),
                .weight = std::move(w),
                .kind =
                    di.is_per_range ? ir::DistWeightKind::kPerRange : ir::DistWeightKind::kPerValue,
            });
          }
          return ir::ConstraintItem{.node = std::move(dc), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstSolveOrder>) {
          return ir::ConstraintItem{
              .node = ir::SolveOrderItem{.before = node.before, .after = node.after},
              .loc = item.loc,
          };
        } else if constexpr (std::is_same_v<T, lang::AstImplicationConstraint>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr c,
                                LowerConstraintExpr(*node.cond, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures));
          ir::ImplicationConstraintItem imp;
          imp.cond = std::move(c);
          for (const lang::AstConstraintItem& sub : node.body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            imp.body.push_back(std::move(sub_ir));
          }
          return ir::ConstraintItem{.node = std::move(imp), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstIfElseConstraint>) {
          SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr c,
                                LowerConstraintExpr(*node.cond, target_cls, adhoc_fields, sidx, fb,
                                                    pkg_ctx, iter_vars, captures));
          ir::IfElseConstraintItem ie;
          ie.cond = std::move(c);
          for (const lang::AstConstraintItem& sub : node.then_body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            ie.then_body.push_back(std::move(sub_ir));
          }
          for (const lang::AstConstraintItem& sub : node.else_body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            ie.else_body.push_back(std::move(sub_ir));
          }
          return ir::ConstraintItem{.node = std::move(ie), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstUniqueConstraint>) {
          ir::UniqueConstraintItem uq;
          for (const lang::ExprPtr& t : node.targets) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr te,
                                  LowerConstraintExpr(*t, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            uq.targets.push_back(std::move(te));
          }
          return ir::ConstraintItem{.node = std::move(uq), .loc = item.loc};
        } else if constexpr (std::is_same_v<T, lang::AstForeachConstraint>) {
          ir::ForeachConstraintItem fe;
          fe.array_name = node.array_name;
          if (fe.array_name.starts_with("this.")) {
            fe.array_name.erase(0, 5u);
          }
          fe.iter_var = node.iter_var;
          const auto prev = iter_vars;
          iter_vars.insert_or_assign(node.iter_var, std::make_pair(32u, true));
          for (const lang::AstConstraintItem& sub : node.body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            fe.body.push_back(std::move(sub_ir));
          }
          iter_vars = prev;
          return ir::ConstraintItem{.node = std::move(fe), .loc = item.loc};
        }
      },
      item.node);
}

const ir::SimClassDef* Lowerer::InferClassDefOfExpr(const lang::Expr& e, std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const {
  if (std::holds_alternative<lang::ThisExpr>(e.node) && current_class_.IsValid()) {
    return &design_.classes[current_class_.Index()];
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
        const ClassId cid = (*fb->slots)[it->second].class_id;
        if (cid.IsValid()) {
          return &design_.classes[cid.Index()];
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto it = scopes_[*sidx].signals.find(id->name);
          it != scopes_[*sidx].signals.end()) {
        const ClassId cid = design_.signals[it->second.Index()].class_id;
        if (cid.IsValid()) {
          return &design_.classes[cid.Index()];
        }
      }
    }
    if (current_class_.IsValid()) {
      const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
      if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
        const ClassId cid = cur.fields[fit->second].class_id;
        if (cid.IsValid()) {
          return &design_.classes[cid.Index()];
        }
      }
    }
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node); mem != nullptr) {
    if (const ir::SimClassDef* base_cls = InferClassDefOfExpr(*mem->base, sidx, fb);
        base_cls != nullptr) {
      if (const auto fit = base_cls->field_index.find(mem->member);
          fit != base_cls->field_index.end()) {
        const ClassId cid = base_cls->fields[fit->second].class_id;
        if (cid.IsValid()) {
          return &design_.classes[cid.Index()];
        }
      }
    }
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node);
      ix != nullptr && ix->base != nullptr) {
    return InferClassDefOfExpr(*ix->base, sidx, fb);
  }
  return nullptr;
}

Result<ir::RandomizeIrExpr> Lowerer::LowerRandomizeCall(const lang::CallExpr& call,
                                                        std::optional<size_t> sidx,
                                                        LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx) {
  ir::RandomizeIrExpr re;
  const ir::SimClassDef* target_cls = nullptr;
  std::unordered_map<std::string, ir::RandFieldDecl> adhoc_map;

  if (const auto* id = std::get_if<lang::IdentExpr>(&call.callee->node);
      id != nullptr && id->name == "randomize") {
    if (id->package_scope == "std" || (!current_class_.IsValid() && !call.args.empty())) {
      re.is_std_randomize = true;
      for (size_t i = 0; i < call.args.size(); ++i) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*call.args[i], sidx, fb));
        std::string tname = fmt::format("__arg_{}", i);
        if (const auto* aid = std::get_if<lang::IdentExpr>(&call.args[i]->node); aid != nullptr) {
          tname = aid->name;
        }
        ir::RandFieldDecl decl{
            .name = tname,
            .field_index = static_cast<uint32_t>(i),
            .width = lv.width,
            .is_signed = lv.is_signed,
            .qual = ir::RandQualifier::kRand,
            .loc = call.args[i]->loc,
        };
        adhoc_map.emplace(tname, decl);
        re.std_targets.push_back(std::move(lv));
        re.std_target_names.push_back(tname);
        re.std_target_decls.push_back(std::move(decl));
      }
    } else {
      // Bare `randomize(...)` inside a class method -> `this.randomize(...)`.
      re.is_std_randomize = false;
      re.receiver = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc});
      if (current_class_.IsValid()) {
        target_cls = &design_.classes[current_class_.Index()];
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
             mem != nullptr && mem->member == "randomize") {
    re.is_std_randomize = false;
    target_cls = InferClassDefOfExpr(*mem->base, sidx, fb);
    SVPP_ASSIGN_OR_RETURN(re.receiver, LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
  }

  // IEEE 1800-2023 §18.11: `randomize(null)` checks constraints without randomizing;
  // `randomize(f1, f2)` (bare or via handle) randomizes only the named fields.
  if (!re.is_std_randomize) {
    if (call.args.size() == 1u && std::holds_alternative<lang::NullExpr>(call.args[0]->node)) {
      re.check_only = true;
    } else {
      for (const lang::ExprPtr& arg : call.args) {
        if (const auto* aid = std::get_if<lang::IdentExpr>(&arg->node); aid != nullptr) {
          re.only_fields.push_back(aid->name);
        }
      }
    }
  }

  if (call.has_with_clause) {
    ir::ConstraintBlockIR blk;
    blk.name = "__inline_with";
    blk.enabled_by_default = true;
    std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
    for (const lang::AstConstraintItem& item : call.with_constraints) {
      SVPP_ASSIGN_OR_RETURN(
          ir::ConstraintItem ci,
          LowerConstraintItem(item, target_cls, re.is_std_randomize ? &adhoc_map : nullptr, sidx,
                              fb, pkg_ctx, iter_vars, re.captured_state));
      blk.items.push_back(std::move(ci));
    }
    re.inline_constraint = std::move(blk);
  }
  return re;
}

}  // namespace svpp::frontend::detail
