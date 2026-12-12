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
