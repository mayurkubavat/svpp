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
#include "lower_crv_assoc.hpp"
#include "lower_crv_util.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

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
    struct InheritedConstraintEntry {
      const lang::ConstraintDecl* decl = nullptr;
      std::string decl_pkg;
    };
    std::vector<std::string> block_order;
    std::unordered_map<std::string, InheritedConstraintEntry> block_by_name;
    for (size_t ci : chain) {
      const lang::ClassDecl* cls_decl = class_ast_by_id_[ci];
      const std::string ci_pkg =
          (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{};
      for (const lang::ConstraintDecl& cd : cls_decl->constraints) {
        if (cd.is_extern && cd.items.empty()) {
          continue;
        }
        if (!block_by_name.contains(cd.name)) {
          block_order.push_back(cd.name);
        }
        block_by_name[cd.name] = InheritedConstraintEntry{.decl = &cd, .decl_pkg = ci_pkg};
        has_crv = true;
      }
      for (const auto& [oob, oob_pkg] : out_of_block) {
        if (oob->class_scope == cls_decl->name && oob_pkg == ci_pkg) {
          if (!block_by_name.contains(oob->name)) {
            block_order.push_back(oob->name);
          }
          block_by_name[oob->name] = InheritedConstraintEntry{.decl = oob, .decl_pkg = ci_pkg};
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
    for (size_t fi = 0u; fi < def.fields.size(); ++fi) {
      const ir::ClassFieldMeta& fm = def.fields[fi];
      // Skip shadowed base-class fields (derived declaration owns `def.field_index[fm.name]`).
      if (const auto fit = def.field_index.find(fm.name);
          fit != def.field_index.end() && fit->second != fi) {
        continue;
      }
      if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid()) {
        // IEEE 1800-2023 §18.4: randomization never modifies class handles; reachable non-null
        // `rand` sub-objects are flattened dynamically by dynamic runtime class_id at solve time.
        continue;
      }
      const bool is_arr_or_q = IsCrvArrayLikeField(fm);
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
              (fm.hvl_kind != ir::HvlKind::kAssocArray) &&
              (fm.is_dynamic_array || (fm.hvl_kind == ir::HvlKind::kQueue && !is_handle_elem &&
                                       fm.rand_qual != ir::RandQualifier::kNone)),
          .fixed_array_size =
              (fm.hvl_kind == ir::HvlKind::kAssocArray) ? 0u : ComputeFlattenedFixedArraySize(fm),
          .elem_width = ew,
          .elem_signed = fm.elem_signed,
          .loc = SourceLoc::Unknown(),
      });
    }

    const ScopedClassCtx cls_guard(current_class_, def.id);
    std::vector<std::pair<std::string, ir::IrExprPtr>> unused_captures;
    for (const std::string& bname : block_order) {
      const InheritedConstraintEntry& entry = block_by_name[bname];
      const lang::ConstraintDecl* cd = entry.decl;
      const ScopedPkgCtx pkg_guard(current_pkg_ctx_, entry.decl_pkg);
      ir::ConstraintBlockIR blk;
      blk.name = cd->name;
      blk.is_soft = cd->is_soft;
      blk.enabled_by_default = true;
      blk.loc = cd->loc;
      std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
      for (const lang::AstConstraintItem& item : cd->items) {
        if (auto lowered = LowerConstraintItem(item, &def, nullptr, std::nullopt, nullptr,
                                               entry.decl_pkg, iter_vars, unused_captures);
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
    for (size_t fi = 0u; fi < def.fields.size(); ++fi) {
      const ir::ClassFieldMeta& fm = def.fields[fi];
      if (const auto fit = def.field_index.find(fm.name);
          fit != def.field_index.end() && fit->second != fi) {
        continue;
      }
      if (fm.rand_qual == ir::RandQualifier::kNone || fm.class_id.IsValid()) {
        continue;
      }
      const bool is_arr_or_q = IsCrvArrayLikeField(fm);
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
            ir::ConstraintExprPtr lo;
            if (di.high != nullptr && std::holds_alternative<lang::DollarExpr>(di.low->node)) {
              lo = MakeConstraintDollarBound(*dc.target, false, di.low->loc);
            } else {
              SVPP_ASSIGN_OR_RETURN(lo, LowerConstraintExpr(*di.low, target_cls, adhoc_fields, sidx,
                                                            fb, pkg_ctx, iter_vars, captures));
            }
            ir::ConstraintExprPtr hi;
            if (di.high != nullptr) {
              if (std::holds_alternative<lang::DollarExpr>(di.high->node)) {
                hi = MakeConstraintDollarBound(*dc.target, true, di.high->loc);
              } else {
                SVPP_ASSIGN_OR_RETURN(
                    hi, LowerConstraintExpr(*di.high, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                            iter_vars, captures));
              }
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
            const bool exact_adhoc = (adhoc_fields != nullptr && adhoc_fields->contains(arr_name));
            if (!exact_adhoc) {
              if (arr_name.starts_with("this.")) {
                arr_name.erase(0, 5u);
              } else {
                arr_name = StripActiveRandReceiverPrefix(arr_name, target_cls);
              }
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
          if (!resolved_from_expr && node.array_expr != nullptr) {
            auto lower_outer_idx = [&](const lang::Expr& e) {
              return LowerConstraintExpr(e, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                         iter_guard.prev, captures);
            };
            if (auto idx_fe = TryLowerCrvIndexedForeach(*node.array_expr, vars, body, target_cls,
                                                        design_.classes, class_field_types_,
                                                        lower_outer_idx, item.loc);
                idx_fe.has_value()) {
              return std::move(*idx_fe);
            }
          }
          if (vars.empty())
            return ir::ConstraintItem{
                .node = ir::ForeachConstraintItem{.array_name = arr_name, .body = std::move(body)},
                .loc = item.loc};
          const ir::ClassFieldMeta* fe_fm =
              ResolveForeachTargetField(arr_name, target_cls, design_.classes);
          const ir::RandFieldDecl* fe_adhoc = nullptr;
          if (fe_fm == nullptr && adhoc_fields != nullptr) {
            if (const auto ait = adhoc_fields->find(arr_name);
                ait != adhoc_fields->end() && ait->second.is_array) {
              fe_adhoc = &ait->second;
              arr_name = ait->second.name;
            }
          }
          const auto fmt_packed_fe = [&](const lang::ResolvedType& rt,
                                         size_t pdim) -> std::optional<std::string> {
            if (!rt.is_packed || rt.width == 0u || rt.width > 4096u) {
              return std::nullopt;
            }
            int64_t pmsb = 0;
            int64_t plsb = 0;
            if (pdim < rt.packed_dims.size()) {
              pmsb = rt.packed_dims[pdim].first;
              plsb = rt.packed_dims[pdim].second;
            } else if (pdim == 0u) {
              const int64_t hi = std::max<int64_t>(rt.msb, rt.lsb);
              const int64_t lo = std::min<int64_t>(rt.msb, rt.lsb);
              pmsb = (hi - lo + 1 == static_cast<int64_t>(rt.width))
                         ? rt.msb
                         : static_cast<int64_t>(rt.width) - 1;
              plsb = (hi - lo + 1 == static_cast<int64_t>(rt.width)) ? rt.lsb : 0;
            } else {
              return std::nullopt;
            }
            const int64_t lo = std::min(pmsb, plsb);
            const uint64_t sz = static_cast<uint64_t>(std::max(pmsb, plsb) - lo + 1);
            return fmt::format("__fixed:{}:{}:{}", lo, sz, pmsb >= plsb ? 1 : 0);
          };
          std::optional<lang::ResolvedType> fe_packed_rt;
          if (fe_fm != nullptr && fe_fm->owner_class.IsValid() &&
              fe_fm->owner_class.Index() < class_field_types_.size()) {
            if (const auto tit = class_field_types_[fe_fm->owner_class.Index()].find(fe_fm->name);
                tit != class_field_types_[fe_fm->owner_class.Index()].end()) {
              fe_packed_rt = tit->second;
            }
          }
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
            } else if (fe_fm != nullptr && dim_idx >= fe_fm->unpacked_dims.size() &&
                       fe_packed_rt.has_value()) {
              if (auto pstr = fmt_packed_fe(*fe_packed_rt, dim_idx - fe_fm->unpacked_dims.size())) {
                fe.array_name = std::move(*pstr);
              } else {
                fe.array_name = arr_name;
              }
            } else if (fe_adhoc != nullptr && dim_idx == 0u && !fe_adhoc->is_dynamic_array &&
                       fe_adhoc->fixed_array_size > 0u) {
              fe.array_name =
                  fmt::format("__fixed:{}:{}:{}", fe_adhoc->fixed_array_lo,
                              fe_adhoc->fixed_array_size, fe_adhoc->fixed_array_descending ? 1 : 0);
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
        auto is_rand_packable_elem_type = [&](const lang::ResolvedType& rt) -> bool {
          if (!rt.is_packed || rt.is_tagged_union) {
            return false;
          }
          if (rt.kind == lang::BaseTypeKind::kReal || rt.kind == lang::BaseTypeKind::kString ||
              rt.kind == lang::BaseTypeKind::kChandle || rt.kind == lang::BaseTypeKind::kEvent ||
              rt.kind == lang::BaseTypeKind::kVoid ||
              rt.kind == lang::BaseTypeKind::kVirtualInterface ||
              rt.kind == lang::BaseTypeKind::kUnionTagged) {
            return false;
          }
          return ClassifyHvlKind(rt, {}, sidx) == ir::HvlKind::kNone;
        };
        auto set_hvl_array_meta = [&](ir::HvlKind hk, ClassId cid, ir::HvlKind ek, bool estr,
                                      bool ereal, uint32_t fsz, int64_t flo, bool fdesc,
                                      uint32_t ew, bool esgn, bool elem_type_ok) {
          const bool supported_hk =
              (hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kQueue ||
               hk == ir::HvlKind::kAssocArray || (hk == ir::HvlKind::kFixedArrayRef && fsz > 0u));
          if (elem_type_ok && supported_hk && !cid.IsValid() && ek == ir::HvlKind::kNone && !estr &&
              !ereal) {
            const uint32_t elem_w = std::max<uint32_t>(1u, ew);
            decl.is_array = true;
            decl.is_dynamic_array = (hk != ir::HvlKind::kAssocArray && fsz == 0u);
            decl.fixed_array_size = (hk == ir::HvlKind::kAssocArray) ? 0u : fsz;
            decl.fixed_array_lo = flo;
            decl.fixed_array_descending = fdesc;
            decl.elem_width = elem_w;
            decl.elem_signed = esgn;
            decl.width = elem_w;
            decl.is_signed = esgn;
          }
        };
        bool is_array_target = false;
        if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target);
            ll != nullptr && !ll->slice.has_value() && fb != nullptr && fb->slots != nullptr &&
            ll->slot < fb->slots->size()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[ll->slot];
          is_array_target =
              (lm.hvl_kind == ir::HvlKind::kDynArray || lm.hvl_kind == ir::HvlKind::kQueue ||
               lm.hvl_kind == ir::HvlKind::kFixedArrayRef ||
               lm.hvl_kind == ir::HvlKind::kAssocArray);
          bool ok_elem = lm.embedded_handle_offsets.empty();
          if (const auto dit = fb->slot_unpacked_dims.find(ll->slot);
              dit != fb->slot_unpacked_dims.end() && dit->second > 1u) {
            ok_elem = false;
          }
          if (ok_elem) {
            if (const auto tit = fb->type_by_name.find(lm.name); tit != fb->type_by_name.end()) {
              ok_elem = is_rand_packable_elem_type(tit->second);
            }
          }
          set_hvl_array_meta(lm.hvl_kind, lm.class_id, lm.hvl_elem_kind, lm.hvl_elem_is_string,
                             lm.hvl_elem_is_real, lm.fixed_array_size, lm.fixed_array_lo,
                             lm.fixed_array_descending, lm.hvl_elem_width, lm.hvl_elem_signed,
                             ok_elem);
        } else if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target);
                   sl != nullptr && !sl->slice.has_value() && sl->signal.IsValid() &&
                   sl->signal.Index() < design_.signals.size()) {
          const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
          is_array_target =
              (sig.hvl_kind == ir::HvlKind::kDynArray || sig.hvl_kind == ir::HvlKind::kQueue ||
               sig.hvl_kind == ir::HvlKind::kAssocArray);
          bool ok_elem = true;
          if (fb != nullptr) {
            if (const auto dit = fb->static_sig_unpacked_dims.find(sl->signal.raw);
                dit != fb->static_sig_unpacked_dims.end() && dit->second > 1u) {
              ok_elem = false;
            }
            if (ok_elem) {
              if (const auto tit = fb->static_types.find(sig.name); tit != fb->static_types.end()) {
                ok_elem = is_rand_packable_elem_type(tit->second);
              }
            }
          }
          if (ok_elem) {
            if (const auto* rt = FindSignalType(sl->signal); rt != nullptr) {
              ok_elem = is_rand_packable_elem_type(*rt);
            } else if (sidx.has_value() && *sidx < scopes_.size()) {
              if (const auto* lrt = scopes_[*sidx].FindDirectSignalType(sig.name); lrt != nullptr) {
                ok_elem = is_rand_packable_elem_type(*lrt);
              }
            }
          }
          set_hvl_array_meta(sig.hvl_kind, sig.class_id, sig.hvl_elem_kind, sig.hvl_elem_is_string,
                             sig.hvl_elem_is_real, sig.fixed_array_size, sig.fixed_array_lo,
                             sig.fixed_array_descending, sig.hvl_elem_width, sig.hvl_elem_signed,
                             ok_elem);
        } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
                   ofl != nullptr && !ofl->slice.has_value()) {
          const ir::SimClassDef* ocdef = nullptr;
          if (const auto* mem = std::get_if<lang::MemberExpr>(&call.args[i]->node);
              mem != nullptr && mem->base != nullptr) {
            ocdef = InferClassDefOfExpr(*mem->base, sidx, fb);
          } else if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
            ocdef = &design_.classes[current_class_.Index()];
          }
          if (ocdef != nullptr) {
            if (const auto fit = ocdef->field_index.find(ofl->field_name);
                fit != ocdef->field_index.end()) {
              const ir::ClassFieldMeta& fm = ocdef->fields[fit->second];
              const bool is_arr_q = fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
                                    fm.hvl_kind == ir::HvlKind::kQueue;
              const bool is_assoc = (fm.hvl_kind == ir::HvlKind::kAssocArray);
              is_array_target = is_arr_q || is_assoc;
              bool ok_elem = !fm.hvl_elem_is_handle && !fm.hvl_elem_is_real &&
                             fm.embedded_handle_offsets.empty() && fm.unpacked_dims.size() <= 1u;
              if (ok_elem && ocdef->id.Index() < class_field_types_.size()) {
                if (const auto tit = class_field_types_[ocdef->id.Index()].find(fm.name);
                    tit != class_field_types_[ocdef->id.Index()].end()) {
                  ok_elem = is_rand_packable_elem_type(tit->second);
                }
              }
              if (ok_elem && is_array_target && !fm.class_id.IsValid() &&
                  fm.hvl_elem_kind == ir::HvlKind::kNone && !fm.hvl_elem_is_string) {
                const uint32_t elem_w = std::max<uint32_t>(1u, fm.elem_width);
                const uint32_t flat_sz = is_assoc ? 0u : ComputeFlattenedFixedArraySize(fm);
                decl.is_array = true;
                decl.is_dynamic_array =
                    !is_assoc && (fm.is_dynamic_array || fm.hvl_kind == ir::HvlKind::kQueue);
                decl.fixed_array_size = flat_sz;
                decl.fixed_array_lo = fm.fixed_array_lo;
                decl.fixed_array_descending = fm.fixed_array_descending;
                decl.elem_width = elem_w;
                decl.elem_signed = fm.elem_signed;
                decl.width = elem_w;
                decl.is_signed = fm.elem_signed;
              }
            }
          }
        } else if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
                   al != nullptr && al->indices.empty() && !al->slice.has_value() &&
                   al->array.IsValid() && al->array.Index() < design_.arrays.size()) {
          const ir::SimArray& sa = design_.arrays[al->array.Index()];
          is_array_target = true;
          bool ok_elem = true;
          if (ok_elem) {
            if (const auto* rt = FindArrayElemType(al->array); rt != nullptr) {
              ok_elem = is_rand_packable_elem_type(*rt);
            } else if (sidx.has_value() && *sidx < scopes_.size()) {
              if (const auto* lrt = scopes_[*sidx].FindDirectArrayElemType(sa.name);
                  lrt != nullptr) {
                ok_elem = is_rand_packable_elem_type(*lrt);
              }
            }
          }
          if (ok_elem && sa.hvl_elem_kind == ir::HvlKind::kNone && sa.dims.size() == 1u &&
              sa.total_elems > 0u) {
            const uint32_t elem_w = std::max<uint32_t>(1u, sa.elem_width);
            decl.is_array = true;
            decl.is_dynamic_array = false;
            decl.fixed_array_size = sa.total_elems;
            decl.fixed_array_lo = std::min(sa.dims[0].left, sa.dims[0].right);
            decl.fixed_array_descending = (sa.dims[0].left > sa.dims[0].right);
            decl.elem_width = elem_w;
            decl.elem_signed = sa.elem_signed;
            decl.width = elem_w;
            decl.is_signed = sa.elem_signed;
          }
        }
        if (is_array_target && !decl.is_array) {
          return std::unexpected(Error::Make(
              ErrorCode::kUnsupportedConstruct,
              fmt::format("unsupported array target '{}' in std::randomize() (only 1-D packed "
                          "integral/struct arrays are supported)",
                          tname),
              call.args[i]->loc));
        }
        adhoc_map.emplace(tname, decl);
        if (const auto key = FormatStdRandTargetKey(*call.args[i]);
            key.has_value() && *key != tname) {
          adhoc_map.try_emplace(*key, decl);
          if (current_class_.IsValid() && key->starts_with("this.")) {
            const std::string suffix = key->substr(5u);
            const size_t sep = suffix.find_first_of(".[");
            const std::string lead = (sep == std::string::npos) ? suffix : suffix.substr(0u, sep);
            if (fb == nullptr ||
                (!fb->slot_by_name.contains(lead) && !fb->static_signals.contains(lead))) {
              adhoc_map.try_emplace(suffix, decl);
            }
          }
        } else if (current_class_.IsValid()) {
          if (const auto* aid = std::get_if<lang::IdentExpr>(&call.args[i]->node);
              aid != nullptr && aid->package_scope.empty() && aid->scope_chain.empty() &&
              (fb == nullptr || (!fb->slot_by_name.contains(aid->name) &&
                                 !fb->static_signals.contains(aid->name))) &&
              design_.classes[current_class_.Index()].field_index.contains(aid->name)) {
            adhoc_map.try_emplace("this." + aid->name, decl);
          }
        }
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
