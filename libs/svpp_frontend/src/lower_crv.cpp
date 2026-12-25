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
std::string StripActiveRandReceiverPrefix(std::string_view arr_name,
                                          const ir::SimClassDef* root_cls);

uint32_t ComputeFlattenedFixedArraySize(const ir::ClassFieldMeta& fm) noexcept;
const ir::ClassFieldMeta* ResolveForeachTargetField(
    std::string_view dotted_name, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes) noexcept;

const lang::Expr*& ActiveRandReceiverSlot() noexcept {
  thread_local const lang::Expr* receiver = nullptr;
  return receiver;
}

void Lowerer::CollectOutOfBlockConstraints(const lang::ElaboratedInstance& inst,
                                           std::vector<const lang::ConstraintDecl*>& out) const {
  for (const lang::ConstraintDecl* c : inst.OutOfBlockConstraints()) {
    out.push_back(c);
  }
  for (const lang::ElaboratedInstance& ch : inst.children) {
    CollectOutOfBlockConstraints(ch, out);
  }
}

void Lowerer::BuildAllConstraintClassIrs() {
  std::vector<std::pair<const lang::ConstraintDecl*, std::string>> out_of_block;
  out_of_block.reserve(elab_.unit_constraints.size());
  for (const lang::ConstraintDecl* c : elab_.unit_constraints) {
    out_of_block.emplace_back(c, std::string{});
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* c = std::get_if<lang::ConstraintDecl>(&item.node); c != nullptr) {
        out_of_block.emplace_back(c, pname);
      }
    }
  }
  std::vector<const lang::ConstraintDecl*> inst_oob;
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    CollectOutOfBlockConstraints(root, inst_oob);
  }
  for (const lang::ConstraintDecl* c : inst_oob) {
    out_of_block.emplace_back(c, std::string{});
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
      const std::string ci_pkg =
          (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{};
      for (const auto& [oob, oob_pkg] : out_of_block) {
        if (oob->class_scope == cls_decl->name && oob_pkg == ci_pkg) {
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
          .fixed_array_size = ComputeFlattenedFixedArraySize(fm),
          .elem_width = ew,
          .elem_signed = fm.elem_signed,
          .loc = SourceLoc::Unknown(),
      });
    }

    const ScopedClassCtx cls_guard(current_class_, def.id);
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
          ir::SolveOrderItem so;
          so.before = node.before;
          so.after = node.after;
          so.before_exprs.reserve(node.before_exprs.size());
          for (const lang::ExprPtr& be : node.before_exprs) {
            if (be == nullptr) {
              continue;
            }
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lowered_be,
                                  LowerConstraintExpr(*be, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            so.before_exprs.push_back(std::move(lowered_be));
          }
          so.after_exprs.reserve(node.after_exprs.size());
          for (const lang::ExprPtr& ae : node.after_exprs) {
            if (ae == nullptr) {
              continue;
            }
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lowered_ae,
                                  LowerConstraintExpr(*ae, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            so.after_exprs.push_back(std::move(lowered_ae));
          }
          return ir::ConstraintItem{.node = std::move(so), .loc = item.loc};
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
          std::string arr_name = node.array_name;
          bool resolved_from_expr = false;
          if (node.array_expr != nullptr) {
            if (const auto ch = ResolveCrvFieldChain(*node.array_expr, target_cls, design_.classes);
                ch.has_value()) {
              arr_name = ch->dotted_name;
              resolved_from_expr = true;
            }
          }
          if (!resolved_from_expr) {
            if (arr_name.starts_with("this.")) {
              arr_name.erase(0, 5u);
            } else {
              arr_name = StripActiveRandReceiverPrefix(arr_name, target_cls);
            }
          }
          std::vector<std::pair<size_t, std::string>> vars;
          for (size_t d = 0u; d < node.iter_vars.size(); ++d) {
            if (!node.iter_vars[d].empty())
              vars.emplace_back(d, node.iter_vars[d]);
          }
          if (vars.empty() && !node.iter_var.empty())
            vars.emplace_back(0u, node.iter_var);
          struct RestoreIters {
            std::unordered_map<std::string, std::pair<uint32_t, bool>>& dst;
            std::unordered_map<std::string, std::pair<uint32_t, bool>> prev;
            ~RestoreIters() { dst = std::move(prev); }
          } iter_guard{iter_vars, iter_vars};
          for (const auto& [d, v] : vars) {
            (void)d;
            iter_vars.insert_or_assign(v, std::make_pair(32u, true));
          }
          std::vector<ir::ConstraintItem> body;
          body.reserve(node.body.size());
          for (const lang::AstConstraintItem& sub : node.body) {
            SVPP_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                  LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                      pkg_ctx, iter_vars, captures));
            body.push_back(std::move(sub_ir));
          }
          if (vars.empty())
            return ir::ConstraintItem{
                .node = ir::ForeachConstraintItem{.array_name = arr_name, .body = std::move(body)},
                .loc = item.loc};
          const ir::ClassFieldMeta* fe_fm =
              ResolveForeachTargetField(arr_name, target_cls, design_.classes);
          ir::ConstraintItem cur;
          for (size_t k = vars.size(); k-- > 0u;) {
            const auto& [dim_idx, var_name] = vars[k];
            ir::ForeachConstraintItem fe;
            if (fe_fm != nullptr && dim_idx < fe_fm->unpacked_dims.size() &&
                fe_fm->unpacked_dims[dim_idx].kind == ir::HvlKind::kDynArray &&
                fe_fm->unpacked_dims[dim_idx].fixed_size > 0u) {
              const auto& ud = fe_fm->unpacked_dims[dim_idx];
              fe.array_name = fmt::format("__fixed:{}:{}:{}", ud.fixed_lo, ud.fixed_size,
                                          ud.fixed_descending ? 1 : 0);
            } else {
              fe.array_name = arr_name;
            }
            fe.iter_var = var_name;
            if (k + 1u == vars.size())
              fe.body = std::move(body);
            else
              fe.body.push_back(std::move(cur));
            cur = ir::ConstraintItem{.node = std::move(fe), .loc = item.loc};
          }
          return cur;
        }
      },
      item.node);
}

Result<ir::RandomizeIrExpr> Lowerer::LowerRandomizeCall(const lang::CallExpr& call,
                                                        std::optional<size_t> sidx,
                                                        LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx) {
  ir::RandomizeIrExpr re;
  const ir::SimClassDef* target_cls = nullptr;
  const lang::Expr* receiver_ast = nullptr;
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
    receiver_ast = mem->base.get();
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
    const ScopedValue recv_guard(ActiveRandReceiverSlot(), receiver_ast);
    const bool is_unspecialized_template =
        !re.is_std_randomize && IsUnspecializedTemplate(current_class_);

    ir::ConstraintBlockIR blk;
    blk.name = "__inline_with";
    blk.enabled_by_default = true;
    std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
    for (const lang::AstConstraintItem& item : call.with_constraints) {
      auto ci_res =
          LowerConstraintItem(item, target_cls, re.is_std_randomize ? &adhoc_map : nullptr, sidx,
                              fb, pkg_ctx, iter_vars, re.captured_state);
      if (!ci_res.has_value()) {
        if (is_unspecialized_template) {
          continue;
        }
        return std::unexpected(std::move(ci_res).error());
      }
      blk.items.push_back(std::move(*ci_res));
    }
    re.inline_constraint = std::move(blk);
  }
  return re;
}

}  // namespace svpp::frontend::detail
