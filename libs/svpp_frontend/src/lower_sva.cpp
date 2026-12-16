#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

// §9.4.2.4. The SDK checks bare names in process sensitivity lists as nets
// before lowering. Express a declared sequence reference as its equivalent
// zero-argument call, leaving unknown names for the normal net diagnostics.
void NormalizeSequenceEvents(lang::CompilationUnit& unit) {
  for (auto& module : unit.modules) {
    std::unordered_set<std::string_view> sequences;
    for (const auto& item : module.items) {
      const auto* seq = std::get_if<lang::SvaNamedDecl>(&item.node);
      if (seq != nullptr && seq->is_sequence) {
        sequences.insert(seq->name);
      }
    }
    if (sequences.empty()) {
      continue;
    }
    for (auto& item : module.items) {
      auto* proc = std::get_if<lang::ProcessDecl>(&item.node);
      if (proc == nullptr || proc->body == nullptr) {
        continue;
      }
      auto* ctrl = std::get_if<lang::EventCtrlStmt>(&proc->body->node);
      if (ctrl == nullptr || ctrl->control.terms.size() != 1u) {
        continue;
      }
      auto& term = ctrl->control.terms[0];
      if (term.edge != lang::EdgeKind::kLevel || term.expr == nullptr) {
        continue;
      }
      const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node);
      if (id != nullptr && id->package_scope.empty() && sequences.contains(id->name)) {
        const auto loc = term.expr->loc;
        lang::CallExpr call;
        call.callee = std::move(term.expr);
        term.expr = std::make_unique<lang::Expr>(lang::Expr{.node = std::move(call), .loc = loc});
      }
    }
  }
}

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
    const decltype(lang::CallExpr::args)* call_args = nullptr;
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
  return LowerScopeAssertionsFull(sidx);
}

}  // namespace svpp::frontend::detail
