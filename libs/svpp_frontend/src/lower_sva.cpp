#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

Status Lowerer::LowerSvaStepList(
    const std::vector<lang::SvaSeqStep>& steps, size_t sidx,
    const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
    const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
    std::vector<ir::SimSvaSeqStep>& out, uint32_t depth) {
  if (depth > 8u) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "SVA sequence expansion loop"));
  }
  auto lower_with_subst = [&](const lang::Expr& e) -> Result<ir::IrExprPtr> {
    if (const auto* id = std::get_if<lang::IdentExpr>(&e.node);
        id != nullptr && id->package_scope.empty()) {
      if (const auto sit = arg_subst.find(id->name); sit != arg_subst.end()) {
        return LowerExpr(*sit->second, sidx, nullptr, nullptr, {});
      }
    }
    return LowerExpr(e, sidx, nullptr, nullptr, {});
  };

  for (const lang::SvaSeqStep& st : steps) {
    const lang::SvaNamedDecl* seq_decl = nullptr;
    const std::vector<lang::ExprPtr>* call_args = nullptr;
    if (st.expr != nullptr) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&st.expr->node);
          id != nullptr && id->package_scope.empty()) {
        if (const auto it = named_decls.find(id->name);
            it != named_decls.end() && it->second->is_sequence) {
          seq_decl = it->second;
        }
      } else if (const auto* call = std::get_if<lang::CallExpr>(&st.expr->node); call != nullptr) {
        if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
            cid != nullptr && cid->package_scope.empty()) {
          if (const auto it = named_decls.find(cid->name);
              it != named_decls.end() && it->second->is_sequence) {
            seq_decl = it->second;
            call_args = &call->args;
          }
        }
      }
    }
    if (seq_decl != nullptr) {
      std::unordered_map<std::string, const lang::Expr*> sub_map = arg_subst;
      if (call_args != nullptr) {
        for (size_t k = 0; k < seq_decl->formal_args.size() && k < call_args->size(); ++k) {
          sub_map[seq_decl->formal_args[k]] = (*call_args)[k].get();
        }
      }
      const size_t before = out.size();
      SVPP_RETURN_IF_ERROR(
          LowerSvaStepList(seq_decl->body.consequent, sidx, named_decls, sub_map, out, depth + 1));
      if (out.size() > before) {
        out[before].min_delay += st.min_delay;
        out[before].max_delay += st.max_delay;
      }
      continue;
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie, lower_with_subst(*st.expr));
    out.push_back(ir::SimSvaSeqStep{
        .min_delay = st.min_delay,
        .max_delay = st.max_delay,
        .expr = std::move(ie),
    });
  }
  return OkStatus();
}

Status Lowerer::LowerScopeAssertions(size_t sidx) {
  const ScopeContext& ctx = scopes_[sidx];
  std::unordered_map<std::string, const lang::SvaNamedDecl*> named_decls;
  for (const lang::SvaNamedDecl* nd : ctx.elab->sva_decls) {
    named_decls.insert_or_assign(nd->name, nd);
  }

  for (const lang::ConcurrentAssertDecl* ca : ctx.elab->concurrent_asserts) {
    const lang::SvaPropertyExpr* prop = &ca->prop;
    std::unordered_map<std::string, const lang::Expr*> arg_subst;

    if (prop->implication == lang::SvaImplicationKind::kNone && prop->consequent.size() == 1u &&
        prop->consequent[0].expr != nullptr) {
      const lang::Expr& e0 = *prop->consequent[0].expr;
      const lang::SvaNamedDecl* pdecl = nullptr;
      const std::vector<lang::ExprPtr>* call_args = nullptr;
      if (const auto* id = std::get_if<lang::IdentExpr>(&e0.node);
          id != nullptr && id->package_scope.empty()) {
        if (const auto it = named_decls.find(id->name); it != named_decls.end()) {
          pdecl = it->second;
        }
      } else if (const auto* call = std::get_if<lang::CallExpr>(&e0.node); call != nullptr) {
        if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
            cid != nullptr && cid->package_scope.empty()) {
          if (const auto it = named_decls.find(cid->name); it != named_decls.end()) {
            pdecl = it->second;
            call_args = &call->args;
          }
        }
      }
      if (pdecl != nullptr) {
        if (call_args != nullptr) {
          for (size_t k = 0; k < pdecl->formal_args.size() && k < call_args->size(); ++k) {
            arg_subst[pdecl->formal_args[k]] = (*call_args)[k].get();
          }
        }
        prop = &pdecl->body;
      }
    }

    ir::SimConcurrentAssert ir_a;
    ir_a.id = static_cast<uint32_t>(design_.assertions.size());
    ir_a.scope = ctx.scope_id;
    ir_a.label = ca->label.empty() ? fmt::format("{}.sva_{}", ctx.elab->full_path, ir_a.id)
                                   : (ctx.elab->full_path + "." + ca->label);
    if (ca->kind == lang::ConcurrentAssertDecl::Kind::kAssume) {
      ir_a.kind = ir::AssertKind::kAssume;
    } else if (ca->kind == lang::ConcurrentAssertDecl::Kind::kCover) {
      ir_a.kind = ir::AssertKind::kCover;
    } else {
      ir_a.kind = ir::AssertKind::kAssert;
    }
    ir_a.loc = ca->loc;

    const std::optional<lang::EventControl>& clk_ev =
        ca->prop.clock_event.has_value() ? ca->prop.clock_event : prop->clock_event;
    if (clk_ev.has_value() && !clk_ev->terms.empty()) {
      const lang::EventTerm& term = clk_ev->terms[0];
      if (term.edge == lang::EdgeKind::kNegedge) {
        ir_a.clock_edge = ir::IrEdge::kNegedge;
      } else if (term.edge == lang::EdgeKind::kEdge) {
        ir_a.clock_edge = ir::IrEdge::kEdge;
      } else {
        ir_a.clock_edge = ir::IrEdge::kPosedge;
      }
      if (term.expr != nullptr) {
        const lang::Expr* clk_expr = term.expr.get();
        if (const auto* id = std::get_if<lang::IdentExpr>(&clk_expr->node);
            id != nullptr && id->package_scope.empty()) {
          if (const auto sit = arg_subst.find(id->name); sit != arg_subst.end()) {
            clk_expr = sit->second;
          }
        }
        if (const auto* cid = std::get_if<lang::IdentExpr>(&clk_expr->node); cid != nullptr) {
          if (const auto csig = ctx.signals.find(cid->name); csig != ctx.signals.end()) {
            ir_a.clock_sig = csig->second;
          }
        }
      }
    }

    const lang::Expr* dis_expr =
        (ca->prop.disable_iff != nullptr) ? ca->prop.disable_iff.get() : prop->disable_iff.get();
    if (dis_expr != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir_a.disable_iff, LowerExpr(*dis_expr, sidx, nullptr, nullptr, {}));
    }

    if (prop->implication == lang::SvaImplicationKind::kOverlap) {
      ir_a.implication = ir::SvaImplication::kOverlap;
    } else if (prop->implication == lang::SvaImplicationKind::kNonOverlap) {
      ir_a.implication = ir::SvaImplication::kNonOverlap;
    }

    SVPP_RETURN_IF_ERROR(
        LowerSvaStepList(prop->antecedent, sidx, named_decls, arg_subst, ir_a.antecedent));
    SVPP_RETURN_IF_ERROR(
        LowerSvaStepList(prop->consequent, sidx, named_decls, arg_subst, ir_a.consequent));

    if (ca->pass_stmt != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir_a.pass_stmt, LowerStmt(*ca->pass_stmt, sidx, nullptr, {}));
    }
    if (ca->fail_stmt != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir_a.fail_stmt, LowerStmt(*ca->fail_stmt, sidx, nullptr, {}));
    }
    design_.assertions.push_back(std::move(ir_a));
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
