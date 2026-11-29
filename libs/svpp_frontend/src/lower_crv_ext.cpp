#include <fmt/format.h>

#include <algorithm>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

/// Clones the spine of a `local::...` expression (`local::x`, `local::this.x`, `local::obj.x`,
/// `local::arr[i]`) with the leading `local::` stripped so it lowers in the caller's scope.
Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (id->package_scope == "local") {
      if (id->name == "this") {
        return lang::Expr{.node = lang::ThisExpr{}, .loc = expr.loc};
      }
      return lang::Expr{.node = lang::IdentExpr{.name = id->name}, .loc = expr.loc};
    }
    return lang::Expr{.node = lang::IdentExpr{.package_scope = id->package_scope, .name = id->name},
                      .loc = expr.loc};
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    SVPP_ASSIGN_OR_RETURN(lang::Expr base_copy, CloneWithoutLocalPrefix(*mem->base));
    return lang::Expr{
        .node = lang::MemberExpr{.base = std::make_unique<lang::Expr>(std::move(base_copy)),
                                 .member = mem->member},
        .loc = expr.loc,
    };
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    SVPP_ASSIGN_OR_RETURN(lang::Expr base_copy, CloneWithoutLocalPrefix(*ix->base));
    // Index expression itself is lowered separately when needed; clone only simple id/lit indices.
    if (const auto* idx_id = std::get_if<lang::IdentExpr>(&ix->index->node); idx_id != nullptr) {
      return lang::Expr{
          .node =
              lang::IndexExpr{
                  .base = std::make_unique<lang::Expr>(std::move(base_copy)),
                  .index = std::make_unique<lang::Expr>(
                      lang::Expr{.node = lang::IdentExpr{.package_scope = idx_id->package_scope,
                                                         .name = idx_id->name},
                                 .loc = ix->index->loc}),
              },
          .loc = expr.loc,
      };
    }
    if (const auto* idx_lit = std::get_if<lang::IntLiteralExpr>(&ix->index->node);
        idx_lit != nullptr) {
      return lang::Expr{
          .node =
              lang::IndexExpr{
                  .base = std::make_unique<lang::Expr>(std::move(base_copy)),
                  .index = std::make_unique<lang::Expr>(lang::Expr{
                      .node = lang::IntLiteralExpr{.raw = idx_lit->raw}, .loc = ix->index->loc}),
              },
          .loc = expr.loc,
      };
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported expression under 'local::'", expr.loc));
}

}  // namespace

bool Lowerer::HasLocalScopeRoot(const lang::Expr& expr) const {
  const lang::Expr* cur = &expr;
  while (cur != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node); id != nullptr) {
      return id->package_scope == "local";
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      cur = mem->base.get();
      continue;
    }
    if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      cur = ix->base.get();
      continue;
    }
    break;
  }
  return false;
}

Result<ir::ConstraintExprPtr> Lowerer::LowerLocalScopeConstraintExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
  SVPP_ASSIGN_OR_RETURN(lang::Expr stripped, CloneWithoutLocalPrefix(expr));

  uint32_t w = 32;
  bool is_s = true;
  std::string hint = "local";

  // Infer exact width/signedness from caller scope declarations when possible.
  if (const auto* id = std::get_if<lang::IdentExpr>(&stripped.node); id != nullptr) {
    hint = id->name;
    bool resolved = false;
    if (fb != nullptr) {
      if (const auto lit = fb->type_by_name.find(id->name); lit != fb->type_by_name.end()) {
        w = lit->second.width;
        is_s = lit->second.is_signed;
        resolved = true;
      }
    }
    if (!resolved && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        w = cdef.fields[fit->second].width;
        is_s = cdef.fields[fit->second].is_signed;
        resolved = true;
      }
    }
    if (!resolved && sidx.has_value()) {
      if (const auto sit = scopes_[*sidx].signals.find(id->name);
          sit != scopes_[*sidx].signals.end()) {
        w = design_.signals[sit->second.Index()].width;
        is_s = design_.signals[sit->second.Index()].is_signed;
        resolved = true;
      }
      if (!resolved && scopes_[*sidx].elab != nullptr) {
        if (const auto pit = scopes_[*sidx].elab->params.find(id->name);
            pit != scopes_[*sidx].elab->params.end()) {
          if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
            return std::make_shared<ir::ConstraintExpr>(
                ir::ConstraintExpr{.node = ir::CConstExpr{.value = *lv}, .loc = expr.loc});
          }
        }
        if (const auto eit = scopes_[*sidx].elab->enum_constants.find(id->name);
            eit != scopes_[*sidx].elab->enum_constants.end()) {
          return std::make_shared<ir::ConstraintExpr>(
              ir::ConstraintExpr{.node = ir::CConstExpr{.value = eit->second}, .loc = expr.loc});
        }
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&stripped.node); mem != nullptr) {
    hint = mem->member;
    if (const ir::SimClassDef* owner_cls = InferClassDefOfExpr(*mem->base, sidx, fb);
        owner_cls != nullptr) {
      if (const auto fit = owner_cls->field_index.find(mem->member);
          fit != owner_cls->field_index.end()) {
        w = owner_cls->fields[fit->second].width;
        is_s = owner_cls->fields[fit->second].is_signed;
      }
    }
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                        LowerExpr(stripped, sidx, fb, nullptr, pkg_ctx));
  const std::string cap_key = fmt::format("__local_{}_{}", captures.size(), hint);
  captures.emplace_back(cap_key, std::move(lowered_outer));
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
      .node = ir::CVarRefExpr{.name = cap_key, .width = w, .is_signed = is_s},
      .loc = expr.loc,
  });
}

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerCrvModeStmt(const lang::CallExpr& call,
                                                                  std::optional<size_t> sidx,
                                                                  LocalFrameBuilder* fb,
                                                                  const std::string& pkg_ctx,
                                                                  SourceLoc loc) {
  if (call.args.empty()) {
    return std::nullopt;
  }

  // Bare `rand_mode(v)` / `constraint_mode(v)` inside a class method -> `this.<mode>(v)`.
  if (const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
      cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
      current_class_.IsValid() && (cid->name == "rand_mode" || cid->name == "constraint_mode")) {
    ir::CrvModeIrStmt ms;
    ms.is_constraint_mode = (cid->name == "constraint_mode");
    ms.obj_expr =
        std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc});
    auto val = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
    if (!val.has_value()) {
      return std::unexpected(std::move(val).error());
    }
    ms.value_expr = std::move(*val);
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ms), .loc = loc});
  }

  const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
  if (mem == nullptr || (mem->member != "rand_mode" && mem->member != "constraint_mode")) {
    return std::nullopt;
  }
  const bool is_cm = (mem->member == "constraint_mode");
  ir::CrvModeIrStmt ms;
  ms.is_constraint_mode = is_cm;

  if (const auto* inner = std::get_if<lang::MemberExpr>(&mem->base->node); inner != nullptr) {
    auto obj = LowerExpr(*inner->base, sidx, fb, nullptr, pkg_ctx);
    if (!obj.has_value()) {
      return std::unexpected(std::move(obj).error());
    }
    ms.obj_expr = std::move(*obj);
    ms.target_name = inner->member;
  } else if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
             bid != nullptr && current_class_.IsValid()) {
    // Disambiguate `x.rand_mode(0)` / `c_blk.constraint_mode(0)` on `this` vs
    // `other_obj.rand_mode(0)`.
    const bool is_other_obj = (InferClassDefOfExpr(*mem->base, sidx, fb) != nullptr);
    const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
    const bool is_this_field = cdef.field_index.contains(bid->name);
    if (!is_other_obj && (is_cm || is_this_field)) {
      ms.obj_expr =
          std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = mem->base->loc});
      ms.target_name = bid->name;
    } else {
      auto obj = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
      if (!obj.has_value()) {
        return std::unexpected(std::move(obj).error());
      }
      ms.obj_expr = std::move(*obj);
    }
  } else {
    auto obj = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
    if (!obj.has_value()) {
      return std::unexpected(std::move(obj).error());
    }
    ms.obj_expr = std::move(*obj);
  }

  auto val = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
  if (!val.has_value()) {
    return std::unexpected(std::move(val).error());
  }
  ms.value_expr = std::move(*val);
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ms), .loc = loc});
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerCrvModeExpr(const lang::CallExpr& call,
                                                                  std::optional<size_t> sidx,
                                                                  LocalFrameBuilder* fb,
                                                                  const std::string& pkg_ctx,
                                                                  SourceLoc loc) {
  if (!call.args.empty()) {
    return std::nullopt;
  }
  const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
  if (mem == nullptr || (mem->member != "rand_mode" && mem->member != "constraint_mode")) {
    return std::nullopt;
  }
  const bool is_cm = (mem->member == "constraint_mode");
  ir::CrvModeIrExpr mq;
  mq.is_constraint_mode = is_cm;

  if (const auto* inner = std::get_if<lang::MemberExpr>(&mem->base->node); inner != nullptr) {
    auto obj = LowerExpr(*inner->base, sidx, fb, nullptr, pkg_ctx);
    if (!obj.has_value()) {
      return std::unexpected(std::move(obj).error());
    }
    mq.obj_expr = std::move(*obj);
    mq.target_name = inner->member;
  } else if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
             bid != nullptr && current_class_.IsValid()) {
    const bool is_other_obj = (InferClassDefOfExpr(*mem->base, sidx, fb) != nullptr);
    const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
    const bool is_this_field = cdef.field_index.contains(bid->name);
    if (!is_other_obj && (is_cm || is_this_field)) {
      mq.obj_expr =
          std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = mem->base->loc});
      mq.target_name = bid->name;
    } else {
      auto obj = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
      if (!obj.has_value()) {
        return std::unexpected(std::move(obj).error());
      }
      mq.obj_expr = std::move(*obj);
    }
  } else {
    auto obj = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
    if (!obj.has_value()) {
      return std::unexpected(std::move(obj).error());
    }
    mq.obj_expr = std::move(*obj);
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mq), .loc = loc});
}

}  // namespace svpp::frontend::detail
