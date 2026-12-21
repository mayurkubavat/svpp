/**
 * @file lower_crv.cpp
 * @brief CRV constraint-class IR construction, constraint item lowering, and `randomize()`
 * lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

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
    const std::string cls_pkg = (i < class_pkg_by_id_.size()) ? class_pkg_by_id_[i] : std::string{};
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
      if (!eid.has_value() || *eid >= design_.enums.size() || design_.enums[*eid].members.empty()) {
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
