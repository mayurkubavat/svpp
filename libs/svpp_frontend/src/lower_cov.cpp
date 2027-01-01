/**
 * @file lower_cov.cpp
 * @brief Pass 0/2a covergroup pre-registration, option lowering, and bin-range expression lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void Lowerer::CollectCovergroupsFromInstance(const lang::ElaboratedInstance& inst) {
  for (const lang::CovergroupDecl* cg : inst.Covergroups()) {
    RegisterCovergroupEntry(cg, &inst, ClassId::Invalid());
  }
  for (const lang::ElaboratedInstance& ch : inst.children) {
    CollectCovergroupsFromInstance(ch);
  }
}

void Lowerer::RegisterCovergroupEntry(const lang::CovergroupDecl* cg,
                                      const lang::ElaboratedInstance* owner_inst,
                                      ClassId owner_class) {
  if (cg == nullptr) {
    return;
  }
  const auto id = static_cast<uint32_t>(design_.covergroups.size());
  ir::SimCovergroup scg;
  scg.id = id;
  scg.name = cg->name;
  scg.owner_class = owner_class;
  scg.spec.name = cg->name;
  scg.spec.loc = cg->loc;
  design_.covergroups.push_back(std::move(scg));
  design_.covergroup_by_name.emplace(cg->name, id);
  pending_covergroups_.push_back(PendingCovergroup{
      .id = id, .decl = cg, .owner_inst = owner_inst, .owner_class = owner_class});
}

void Lowerer::PreRegisterAllCovergroups() {
  for (const auto& [name, cg] : elab_.unit_covergroups) {
    (void)name;
    RegisterCovergroupEntry(cg, nullptr, ClassId::Invalid());
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    (void)pname;
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* cg = std::get_if<lang::CovergroupDecl>(&item.node); cg != nullptr) {
        RegisterCovergroupEntry(cg, nullptr, ClassId::Invalid());
      }
    }
  }
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    CollectCovergroupsFromInstance(root);
  }
  // Embedded covergroups inside classes create an implicit covergroup-typed field on the class!
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    const lang::ClassDecl* cls_decl = class_ast_by_id_[ci];
    ir::SimClassDef& cdef = design_.classes[ci];
    for (const lang::CovergroupDecl& cg : cls_decl->covergroups) {
      RegisterCovergroupEntry(&cg, nullptr, cdef.id);
      const uint32_t cgid = design_.covergroups.back().id;
      if (!cdef.field_index.contains(cg.name)) {
        const auto fidx = static_cast<uint32_t>(cdef.fields.size());
        cdef.field_index.emplace(cg.name, fidx);
        cdef.fields.push_back(ir::ClassFieldMeta{
            .name = cg.name,
            .field_index = fidx,
            .width = 64,
            .is_signed = false,
            .four_state = false,
            .hvl_kind = ir::HvlKind::kCovergroup,
            .class_id = ClassId::Invalid(),
            .covergroup_id = cgid,
            .owner_class = cdef.id,
            .init_val = Logic4::Zero(64, false),
        });
      }
    }
  }
  // Propagate inherited embedded covergroup fields from base classes to derived classes
  // (nearest base first so closer bases shadow farther ancestors and derived shadows base).
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    ir::SimClassDef& cdef = design_.classes[ci];
    ClassId base = cdef.base_class;
    for (uint32_t hop = 0; hop < 64u && base.IsValid() && base.Index() < design_.classes.size();
         ++hop) {
      if (base == cdef.id) {
        break;
      }
      const ir::SimClassDef& bdef = design_.classes[base.Index()];
      for (const ir::ClassFieldMeta& bfm : bdef.fields) {
        if (bfm.hvl_kind != ir::HvlKind::kCovergroup || cdef.field_index.contains(bfm.name)) {
          continue;
        }
        ir::ClassFieldMeta inherited = bfm;
        inherited.field_index = static_cast<uint32_t>(cdef.fields.size());
        cdef.field_index.emplace(inherited.name, inherited.field_index);
        cdef.fields.push_back(std::move(inherited));
      }
      base = bdef.base_class;
    }
  }
}

void Lowerer::ApplyCovOptions(const std::vector<lang::AstCovOptionAssign>& ast_opts,
                              std::optional<size_t> sidx, ir::CoverageOptionsIR& inst_opts,
                              ir::CoverageOptionsIR& type_opts) {
  for (const lang::AstCovOptionAssign& a : ast_opts) {
    ir::CoverageOptionsIR& dst = a.is_type_option ? type_opts : inst_opts;
    if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&a.value->node); sl != nullptr) {
      if (a.name == "comment") {
        dst.comment = sl->value;
      } else if (a.name == "name") {
        dst.name = sl->value;
      }
      continue;
    }
    const auto cv = EvalStaticLogic(*a.value, sidx.value_or(scopes_.size()));
    if (!cv.has_value()) {
      continue;
    }
    const uint64_t val = cv->ToU64().value_or(0);
    if (a.name == "per_instance") {
      dst.per_instance = (val != 0u);
    } else if (a.name == "merge_instances") {
      dst.merge_instances = (val != 0u);
    } else if (a.name == "weight") {
      dst.weight = static_cast<uint32_t>(val);
    } else if (a.name == "goal") {
      dst.goal = static_cast<uint32_t>(val);
    } else if (a.name == "at_least") {
      dst.at_least = static_cast<uint32_t>(val);
    } else if (a.name == "auto_bin_max") {
      dst.auto_bin_max = static_cast<uint32_t>(val);
    } else if (a.name == "cross_num_print_missing") {
      dst.cross_num_print_missing = static_cast<uint32_t>(val);
    }
  }
}

ir::BinRangeIR Lowerer::LowerBinRange(const lang::AstBinRange& r, std::optional<size_t> sidx) {
  ir::BinRangeIR out;
  out.is_range = r.is_range;
  out.is_open_low = r.is_open_low;
  out.is_open_high = r.is_open_high;
  if (r.low != nullptr) {
    const Logic4 lv =
        EvalStaticLogic(*r.low, sidx.value_or(scopes_.size())).value_or(Logic4::Zero(32, true));
    out.low = static_cast<int64_t>(lv.Resize(64, lv.IsSigned()).ToU64().value_or(0));
    if (lv.Width() > 64u || !lv.IsKnown()) {
      out.low_logic = lv;
    }
  }
  if (r.high != nullptr) {
    const Logic4 hv =
        EvalStaticLogic(*r.high, sidx.value_or(scopes_.size())).value_or(Logic4::Zero(32, true));
    out.high = static_cast<int64_t>(hv.Resize(64, hv.IsSigned()).ToU64().value_or(0));
    if (hv.Width() > 64u || !hv.IsKnown()) {
      out.high_logic = hv;
    }
  } else if (!r.is_range) {
    out.high = out.low;
    out.high_logic = out.low_logic;
  }
  return out;
}

ir::CrossSelectExprPtr Lowerer::LowerCrossSelect(const lang::AstCrossSelectExpr& sel,
                                                 std::optional<size_t> sidx) {
  return std::visit(
      [&](const auto& node) -> ir::CrossSelectExprPtr {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::AstCrossBinsof>) {
          ir::CrossBinsofExpr out;
          out.coverpoint = node.coverpoint;
          out.bin_name = node.bin_name;
          out.has_intersect = node.has_intersect;
          for (const lang::AstBinRange& r : node.intersect_ranges) {
            out.intersect_ranges.push_back(LowerBinRange(r, sidx));
          }
          return std::make_shared<ir::CrossSelectExpr>(ir::CrossSelectExpr{.node = std::move(out)});
        } else if constexpr (std::is_same_v<T, lang::AstCrossNot>) {
          return std::make_shared<ir::CrossSelectExpr>(ir::CrossSelectExpr{
              .node = ir::CrossSelectNot{.operand = LowerCrossSelect(*node.operand, sidx)}});
        } else {
          return std::make_shared<ir::CrossSelectExpr>(ir::CrossSelectExpr{
              .node = ir::CrossSelectBinOp{
                  .op = node.is_or ? ir::CrossSelectBinOp::Op::kOr : ir::CrossSelectBinOp::Op::kAnd,
                  .lhs = LowerCrossSelect(*node.lhs, sidx),
                  .rhs = LowerCrossSelect(*node.rhs, sidx),
              }});
        }
      },
      sel.node);
}

Status Lowerer::LowerAllCovergroupBodies() {
  std::unordered_map<const lang::CovergroupDecl*, std::string> pkg_by_cg;
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl == nullptr) {
      continue;
    }
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* cg = std::get_if<lang::CovergroupDecl>(&item.node); cg != nullptr) {
        pkg_by_cg.emplace(cg, pname);
      }
    }
  }

  for (const PendingCovergroup& pcg : pending_covergroups_) {
    ir::SimCovergroup& scg = design_.covergroups[pcg.id];
    const lang::CovergroupDecl& decl = *pcg.decl;

    std::optional<size_t> sidx;
    if (pcg.owner_inst != nullptr) {
      if (const auto it = scope_by_elab_.find(pcg.owner_inst); it != scope_by_elab_.end()) {
        sidx = it->second;
        scg.owner_scope = scopes_[it->second].scope_id;
      }
    } else if (pcg.owner_class.IsValid() &&
               pcg.owner_class.Index() < class_owner_inst_by_id_.size() &&
               class_owner_inst_by_id_[pcg.owner_class.Index()] != nullptr) {
      if (const auto it = scope_by_elab_.find(class_owner_inst_by_id_[pcg.owner_class.Index()]);
          it != scope_by_elab_.end()) {
        sidx = it->second;
      }
    }

    std::string cg_pkg;
    if (pcg.owner_class.IsValid() && pcg.owner_class.Index() < class_pkg_by_id_.size() &&
        !class_pkg_by_id_[pcg.owner_class.Index()].empty()) {
      cg_pkg = class_pkg_by_id_[pcg.owner_class.Index()];
    } else if (const auto pit = pkg_by_cg.find(pcg.decl); pit != pkg_by_cg.end()) {
      cg_pkg = pit->second;
    }

    const ScopedClassCtx cov_cls_guard(current_class_, pcg.owner_class);
    const ScopedPkgCtx cov_pkg_guard(current_pkg_ctx_, cg_pkg);

    ApplyCovOptions(decl.options, sidx, scg.spec.options, scg.spec.type_options);

    // Lower `@(event)` sensitivity for automatic event-triggered covergroups.
    if (decl.event.has_value() && sidx.has_value()) {
      for (const lang::EventTerm& term : decl.event->terms) {
        std::optional<SignalId> ev_sig;
        if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node); id != nullptr) {
          ev_sig = LookupScopeSignal(*sidx, id->name);
        } else if (const auto* mem = std::get_if<lang::MemberExpr>(&term.expr->node);
                   mem != nullptr) {
          if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node); bid != nullptr) {
            if (const auto cit = scopes_[*sidx].child_scopes.find(bid->name);
                cit != scopes_[*sidx].child_scopes.end()) {
              ev_sig = LookupScopeSignal(cit->second, mem->member);
            }
          }
        }
        if (ev_sig.has_value()) {
          ir::IrEdge edge = ir::IrEdge::kLevel;
          if (term.edge == lang::EdgeKind::kPosedge) {
            edge = ir::IrEdge::kPosedge;
          } else if (term.edge == lang::EdgeKind::kNegedge) {
            edge = ir::IrEdge::kNegedge;
          } else if (term.edge == lang::EdgeKind::kEdge) {
            edge = ir::IrEdge::kEdge;
          }
          std::shared_ptr<ir::IrExpr> term_iff;
          if (term.iff_expr != nullptr) {
            if (auto ie = LowerExpr(*term.iff_expr, sidx, nullptr, nullptr, cg_pkg);
                ie.has_value()) {
              term_iff = std::shared_ptr<ir::IrExpr>(std::move(*ie));
            }
          }
          scg.event_sensitivity.push_back(
              ir::Sensitivity{.signal = *ev_sig, .edge = edge, .iff_expr = std::move(term_iff)});
        }
      }
    }

    // Bind `with function sample(args...)` or constructor formal args into local frame.
    LocalFrameBuilder fb;
    fb.slots = &scg.sample_arg_slots;
    fb.assignment_forbidden = true;
    const auto& formal_list = !decl.sample_args.empty() ? decl.sample_args : decl.args;
    for (const lang::SubprogramArg& arg : formal_list) {
      const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, sidx);
      (void)AddLocalSlot(fb, arg.name, art, DefaultInitForType(art), {}, sidx, &arg.type);
    }

    const size_t eval_sidx = sidx.value_or(scopes_.size());
    for (const lang::AstCoverpointDecl& cp : decl.coverpoints) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cp_expr, LowerExpr(*cp.expr, sidx, &fb, nullptr, cg_pkg));
      ir::IrExprPtr iff_ir;
      if (cp.iff_expr != nullptr) {
        SVPP_ASSIGN_OR_RETURN(iff_ir, LowerExpr(*cp.iff_expr, sidx, &fb, nullptr, cg_pkg));
      }

      // Infer coverpoint bitwidth & signedness from expression target.
      uint32_t cp_w = 32;
      bool cp_signed = false;
      if (const auto* id = std::get_if<lang::IdentExpr>(&cp.expr->node); id != nullptr) {
        if (const auto lit = fb.type_by_name.find(id->name); lit != fb.type_by_name.end()) {
          cp_w = lit->second.width;
          cp_signed = lit->second.is_signed;
        } else if (current_class_.IsValid()) {
          const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
          if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
            cp_w = cdef.fields[fit->second].width;
            cp_signed = cdef.fields[fit->second].is_signed;
          }
        } else if (sidx.has_value()) {
          if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
            cp_w = design_.signals[sid->Index()].width;
            cp_signed = design_.signals[sid->Index()].is_signed;
          }
        }
      } else if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&cp_expr->node);
                 fc != nullptr && fc->subprogram_id < design_.subprograms.size() &&
                 !design_.subprograms[fc->subprogram_id].returns_void) {
        cp_w = std::max<uint32_t>(1u, design_.subprograms[fc->subprogram_id].return_width);
        cp_signed = design_.subprograms[fc->subprogram_id].return_signed;
      } else if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(cp_expr->node);
                 mc != nullptr) {
        const ir::SimClassDef* cdef = nullptr;
        if (mc->receiver != nullptr && std::holds_alternative<ir::ThisIrExpr>(mc->receiver->node) &&
            current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
          cdef = &design_.classes[current_class_.Index()];
        } else if (const auto* ce = std::get_if<lang::CallExpr>(&cp.expr->node);
                   ce != nullptr && ce->callee != nullptr) {
          if (const auto* mem = std::get_if<lang::MemberExpr>(&ce->callee->node);
              mem != nullptr && mem->base != nullptr) {
            cdef = ResolveExprClassDef(*mem->base, sidx, &fb);
          }
        } else if (const auto* mem = std::get_if<lang::MemberExpr>(&cp.expr->node);
                   mem != nullptr && mem->base != nullptr) {
          cdef = ResolveExprClassDef(*mem->base, sidx, &fb);
        }
        if (cdef != nullptr) {
          if (const auto mit = cdef->vtable.find(mc->method);
              mit != cdef->vtable.end() && mit->second < design_.subprograms.size() &&
              !design_.subprograms[mit->second].returns_void) {
            cp_w = std::max<uint32_t>(1u, design_.subprograms[mit->second].return_width);
            cp_signed = design_.subprograms[mit->second].return_signed;
          }
        }
      }

      ir::CoverpointIR cpir;
      cpir.name = cp.name;
      cpir.width = cp_w;
      cpir.is_signed = cp_signed;
      cpir.has_iff = (iff_ir != nullptr);
      cpir.loc = cp.loc;
      ApplyCovOptions(cp.options, sidx, cpir.options, cpir.type_options);

      std::vector<ir::IrExprPtr> bin_iffs;
      bin_iffs.reserve(cp.bins.size());
      for (const lang::AstBinDecl& b : cp.bins) {
        ir::BinSpecIR bspec;
        bspec.name = b.name;
        bspec.kind = static_cast<ir::BinKind>(b.kind);
        bspec.loc = b.loc;
        if (b.fixed_count != nullptr) {
          bspec.fixed_count = static_cast<uint32_t>(EvalStaticLogic(*b.fixed_count, eval_sidx)
                                                        .value_or(Logic4::FromU64(32, 1))
                                                        .ToU64()
                                                        .value_or(1));
        }
        if (b.is_wildcard) {
          ExpandWildcardBin(b, cp_w, cp_signed, sidx, bspec);
        } else {
          for (const lang::AstBinRange& r : b.ranges) {
            bspec.ranges.push_back(LowerBinRange(r, sidx));
          }
        }
        if (b.with_expr != nullptr) {
          FilterBinRangesWithExpr(*b.with_expr, cp_w, cp_signed, sidx, bspec.ranges);
        }
        ir::IrExprPtr bin_iff_ir;
        if (b.iff_expr != nullptr) {
          SVPP_ASSIGN_OR_RETURN(bin_iff_ir, LowerExpr(*b.iff_expr, sidx, &fb, nullptr, cg_pkg));
          bspec.has_iff = true;
        }
        bin_iffs.push_back(std::move(bin_iff_ir));
        for (const auto& seq : b.transitions) {
          std::vector<ir::TransStepIR> ir_seq;
          for (const lang::AstTransStep& st : seq) {
            ir::TransStepIR irst;
            irst.repeat = static_cast<ir::TransRepeatKind>(st.repeat_kind);
            for (const lang::AstBinRange& vr : st.values) {
              irst.values.push_back(LowerBinRange(vr, sidx));
            }
            if (st.min_rep != nullptr) {
              irst.min_rep = static_cast<uint32_t>(EvalStaticLogic(*st.min_rep, eval_sidx)
                                                       .value_or(Logic4::FromU64(32, 1))
                                                       .ToU64()
                                                       .value_or(1));
              irst.max_rep = irst.min_rep;
            }
            if (st.max_rep != nullptr) {
              irst.max_rep = static_cast<uint32_t>(EvalStaticLogic(*st.max_rep, eval_sidx)
                                                       .value_or(Logic4::FromU64(32, irst.min_rep))
                                                       .ToU64()
                                                       .value_or(irst.min_rep));
            }
            ir_seq.push_back(std::move(irst));
          }
          bspec.transitions.push_back(std::move(ir_seq));
        }
        cpir.bins.push_back(std::move(bspec));
      }

      scg.spec.coverpoints.push_back(std::move(cpir));
      scg.runtime_coverpoints.push_back(ir::SimCoverpointRuntime{
          .name = cp.name,
          .width = cp_w,
          .is_signed = cp_signed,
          .expr = std::move(cp_expr),
          .iff_expr = std::move(iff_ir),
          .bin_iff_exprs = std::move(bin_iffs),
      });
    }

    std::unordered_set<std::string> known_cps;
    known_cps.reserve(scg.spec.coverpoints.size());
    for (const ir::CoverpointIR& cp : scg.spec.coverpoints) {
      known_cps.insert(cp.name);
    }
    auto make_cross_var_expr = [](std::string_view name, SourceLoc loc) -> lang::Expr {
      lang::Expr cur;
      size_t pos = 0u;
      bool first = true;
      while (pos <= name.size()) {
        const size_t dot = name.find('.', pos);
        const std::string_view seg =
            (dot == std::string_view::npos) ? name.substr(pos) : name.substr(pos, dot - pos);
        if (first) {
          cur = lang::Expr{.node = lang::IdentExpr{.name = lang::CompactString(seg)}, .loc = loc};
          first = false;
        } else {
          cur = lang::Expr{
              .node = lang::MemberExpr{.base = std::make_unique<lang::Expr>(std::move(cur)),
                                       .member = lang::CompactString(seg)},
              .loc = loc};
        }
        if (dot == std::string_view::npos) {
          break;
        }
        pos = dot + 1u;
      }
      return cur;
    };

    for (const lang::AstCrossDecl& cx : decl.crosses) {
      // IEEE 1800-2023 §19.6: Auto-synthesize implicit coverpoints (with weight = 0) for any
      // `cross` operand that resolves to an in-scope variable/arg rather than a named coverpoint.
      for (const std::string& cp_ref : cx.coverpoints) {
        if (known_cps.contains(cp_ref)) {
          continue;
        }
        lang::Expr var_expr = make_cross_var_expr(cp_ref, cx.loc);
        auto cp_expr_res = LowerExpr(var_expr, sidx, &fb, nullptr, cg_pkg);
        if (!cp_expr_res.has_value()) {
          continue;
        }
        uint32_t cp_w = 32u;
        bool cp_signed = false;
        bool resolved_w = false;
        if (const auto* id = std::get_if<lang::IdentExpr>(&var_expr.node); id != nullptr) {
          if (const auto lit = fb.type_by_name.find(id->name); lit != fb.type_by_name.end()) {
            cp_w = lit->second.width;
            cp_signed = lit->second.is_signed;
            resolved_w = true;
          } else if (current_class_.IsValid()) {
            const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
            if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
              cp_w = cdef.fields[fit->second].width;
              cp_signed = cdef.fields[fit->second].is_signed;
              resolved_w = true;
            }
          }
          if (!resolved_w && sidx.has_value()) {
            if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
              cp_w = design_.signals[sid->Index()].width;
              cp_signed = design_.signals[sid->Index()].is_signed;
              resolved_w = true;
            }
          }
        }
        if (!resolved_w) {
          const IrTypeSummary info = InferIrType(design_, **cp_expr_res, &fb, current_class_);
          cp_w = std::max<uint32_t>(1u, info.w);
          cp_signed = info.sgn;
        }
        ir::CoverpointIR cpir;
        cpir.name = cp_ref;
        cpir.width = cp_w;
        cpir.is_signed = cp_signed;
        cpir.options.weight = 0;
        cpir.type_options.weight = 0;
        cpir.loc = cx.loc;
        scg.spec.coverpoints.push_back(std::move(cpir));
        scg.runtime_coverpoints.push_back(ir::SimCoverpointRuntime{
            .name = cp_ref,
            .width = cp_w,
            .is_signed = cp_signed,
            .expr = std::move(*cp_expr_res),
        });
        known_cps.insert(cp_ref);
      }

      ir::CrossIR cxir;
      cxir.name = cx.name;
      cxir.coverpoints = cx.coverpoints;
      cxir.loc = cx.loc;
      ApplyCovOptions(cx.options, sidx, cxir.options, cxir.type_options);
      ir::SimCrossRuntime cx_rt;
      cx_rt.name = cx.name;
      if (cx.iff_expr != nullptr) {
        SVPP_ASSIGN_OR_RETURN(cx_rt.iff_expr, LowerExpr(*cx.iff_expr, sidx, &fb, nullptr, cg_pkg));
        cxir.has_iff = true;
      }
      cx_rt.bin_iff_exprs.reserve(cx.bins.size());
      for (const lang::AstCrossBinDecl& cb : cx.bins) {
        ir::CrossBinSpecIR cbspec;
        cbspec.name = cb.name;
        cbspec.kind = static_cast<ir::BinKind>(cb.kind);
        cbspec.loc = cb.loc;
        if (cb.select != nullptr) {
          cbspec.select = LowerCrossSelect(*cb.select, sidx);
        }
        ir::IrExprPtr cb_iff_ir;
        if (cb.iff_expr != nullptr) {
          SVPP_ASSIGN_OR_RETURN(cb_iff_ir, LowerExpr(*cb.iff_expr, sidx, &fb, nullptr, cg_pkg));
          cbspec.has_iff = true;
        }
        cx_rt.bin_iff_exprs.push_back(std::move(cb_iff_ir));
        cxir.bins.push_back(std::move(cbspec));
      }
      scg.spec.crosses.push_back(std::move(cxir));
      scg.runtime_crosses.push_back(std::move(cx_rt));
    }
  }
  return OkStatus();
}

std::optional<uint32_t> Lowerer::LookupCovergroupByName(std::string_view name,
                                                        size_t scope_idx) const {
  if (scope_idx < scopes_.size()) {
    const lang::ElaboratedInstance* cur = scopes_[scope_idx].elab;
    for (const PendingCovergroup& pcg : pending_covergroups_) {
      if (pcg.owner_inst == cur && pcg.decl != nullptr && pcg.decl->name == name) {
        return pcg.id;
      }
    }
  }
  if (const auto git = design_.covergroup_by_name.find(std::string(name));
      git != design_.covergroup_by_name.end()) {
    return git->second;
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
