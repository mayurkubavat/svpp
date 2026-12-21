/**
 * @file lower_crv_ext.cpp
 * @brief Extended CRV constraint lowering for `local::`, array reductions, object-array members,
 * and `rand_mode`/`constraint_mode`.
 */
#include <fmt/format.h>

#include <algorithm>
#include <ranges>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

bool IsCrvArrayField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray;
}

std::optional<ir::CArrayReduceOp> ClassifyConstraintReduceOp(std::string_view name) noexcept {
  if (name == "sum") {
    return ir::CArrayReduceOp::kSum;
  }
  if (name == "product") {
    return ir::CArrayReduceOp::kProduct;
  }
  if (name == "and") {
    return ir::CArrayReduceOp::kAnd;
  }
  if (name == "or") {
    return ir::CArrayReduceOp::kOr;
  }
  if (name == "xor") {
    return ir::CArrayReduceOp::kXor;
  }
  return std::nullopt;
}

struct ResolvedFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};

std::optional<ResolvedFieldChain> ResolveClassFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes) {
  if (root_cls == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> segs;
  const lang::Expr* cur = &expr;
  bool rooted = false;
  for (size_t d = 0; d < 32u && cur != nullptr; ++d) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      segs.push_back(mem->member);
      cur = mem->base.get();
    } else if (std::holds_alternative<lang::ThisExpr>(cur->node)) {
      rooted = true;
      break;
    } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
               id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      segs.push_back(id->name);
      rooted = true;
      break;
    } else {
      return std::nullopt;
    }
  }
  if (!rooted || segs.empty()) {
    return std::nullopt;
  }
  std::ranges::reverse(segs);
  const ir::SimClassDef* cls = root_cls;
  std::string dotted;
  for (size_t i = 0; i < segs.size(); ++i) {
    const auto fit = cls->field_index.find(segs[i]);
    if (fit == cls->field_index.end()) {
      return std::nullopt;
    }
    const ir::ClassFieldMeta& fm = cls->fields[fit->second];
    if (!dotted.empty()) {
      dotted.push_back('.');
    }
    dotted.append(fm.name);
    if (i + 1u < segs.size()) {
      if (fm.hvl_kind != ir::HvlKind::kClassObject || !fm.class_id.IsValid() ||
          fm.class_id.Index() >= classes.size()) {
        return std::nullopt;
      }
      cls = &classes[fm.class_id.Index()];
    } else {
      return ResolvedFieldChain{.dotted_name = std::move(dotted), .leaf = &fm};
    }
  }
  return std::nullopt;
}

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

  // Bare `rand_mode(v)` / `constraint_mode(v)` / `srandom(seed)` / `set_randstate(s)`
  // inside a class method -> `this.<method>(...)`.
  if (const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
      cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
      current_class_.IsValid()) {
    if (cid->name == "rand_mode" || cid->name == "constraint_mode") {
      ir::CrvModeIrStmt ms;
      ms.is_constraint_mode = (cid->name == "constraint_mode");
      ms.obj_expr = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc});
      auto val = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
      if (!val.has_value()) {
        return std::unexpected(std::move(val).error());
      }
      ms.value_expr = std::move(*val);
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ms), .loc = loc});
    }
    if (cid->name == "srandom" || cid->name == "set_randstate") {
      ir::HvlMethodCallIrStmt mc;
      mc.receiver = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc});
      mc.method = cid->name;
      if (auto st = LowerHvlCallArgs(call.args, sidx, fb, pkg_ctx, nullptr, false, loc, mc.args,
                                     mc.arg_lvals);
          !st.has_value()) {
        return std::unexpected(std::move(st).error());
      }
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = loc});
    }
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

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerConstraintReduceIterExpr(
    const lang::Expr& expr,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars) const {
  (void)iter_vars;
  if (reduce_ctx_stack_.empty()) {
    return std::nullopt;
  }
  auto make_node = [&](ir::ConstraintExprVariant v) -> ir::ConstraintExprPtr {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = expr.loc});
  };
  // Handle `item.index()` call expression.
  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
        mem != nullptr && mem->member == "index" && call->args.empty()) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&mem->base->node);
          id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
        for (const auto& ctx : std::views::reverse(reduce_ctx_stack_)) {
          if (id->name == ctx.iter_name) {
            return make_node(
                ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
          }
        }
      }
    }
    return std::nullopt;
  }
  // Handle `item` identifier for scalar array reductions.
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    for (const auto& ctx : std::views::reverse(reduce_ctx_stack_)) {
      if (id->name == ctx.iter_name && !ctx.elem_class_id.IsValid()) {
        auto idx_ref =
            make_node(ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
        return make_node(ir::CArrayIndexExpr{.array_name = ctx.array_name,
                                             .index = std::move(idx_ref),
                                             .elem_width = ctx.elem_width,
                                             .elem_signed = ctx.elem_signed,
                                             .field_suffix = {}});
      }
    }
    return std::nullopt;
  }
  // Handle `item.index` or `item.field[.sub...]` for object-array reductions.
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    std::vector<std::string> segs;
    const lang::Expr* cur = &expr;
    const lang::IdentExpr* root_id = nullptr;
    for (size_t d = 0; d < 32u && cur != nullptr; ++d) {
      if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node); m != nullptr) {
        segs.push_back(m->member);
        cur = m->base.get();
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
                 id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
        root_id = id;
        break;
      } else {
        break;
      }
    }
    if (root_id == nullptr || segs.empty()) {
      return std::nullopt;
    }
    std::ranges::reverse(segs);
    for (const auto& ctx : std::views::reverse(reduce_ctx_stack_)) {
      if (root_id->name != ctx.iter_name) {
        continue;
      }
      if (segs.size() == 1u && segs[0] == "index") {
        return make_node(ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
      }
      if (ctx.elem_class_id.IsValid() && ctx.elem_class_id.Index() < design_.classes.size()) {
        const ir::SimClassDef* cls = &design_.classes[ctx.elem_class_id.Index()];
        std::string suffix;
        const ir::ClassFieldMeta* leaf = nullptr;
        bool ok = true;
        for (size_t i = 0; i < segs.size(); ++i) {
          const auto fit = cls->field_index.find(segs[i]);
          if (fit == cls->field_index.end()) {
            ok = false;
            break;
          }
          const ir::ClassFieldMeta& fm = cls->fields[fit->second];
          if (!suffix.empty()) {
            suffix.push_back('.');
          }
          suffix.append(fm.name);
          if (i + 1u < segs.size()) {
            if (fm.hvl_kind != ir::HvlKind::kClassObject || !fm.class_id.IsValid() ||
                fm.class_id.Index() >= design_.classes.size()) {
              ok = false;
              break;
            }
            cls = &design_.classes[fm.class_id.Index()];
          } else {
            leaf = &fm;
          }
        }
        if (ok && leaf != nullptr) {
          auto idx_ref =
              make_node(ir::CVarRefExpr{.name = ctx.index_var, .width = 32u, .is_signed = true});
          return make_node(ir::CArrayIndexExpr{.array_name = ctx.array_name,
                                               .index = std::move(idx_ref),
                                               .elem_width = leaf->width,
                                               .elem_signed = leaf->is_signed,
                                               .field_suffix = std::move(suffix)});
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerConstraintArrayReduce(
    const lang::Expr& base_expr, std::string_view method_name, const lang::CallExpr* call,
    const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  const auto op_opt = ClassifyConstraintReduceOp(method_name);
  if (!op_opt.has_value()) {
    return std::nullopt;
  }
  if (call != nullptr && !call->args.empty()) {
    return std::nullopt;
  }

  std::string arr_name;
  uint32_t elem_w = 32u;
  bool elem_s = false;
  ClassId elem_cid = ClassId::Invalid();
  bool matched = false;

  if (const auto chain = ResolveClassFieldChain(base_expr, target_cls, design_.classes);
      chain.has_value() && IsCrvArrayField(*chain->leaf)) {
    arr_name = chain->dotted_name;
    elem_w = std::max<uint32_t>(1u, chain->leaf->elem_width);
    elem_s = chain->leaf->elem_signed;
    elem_cid = chain->leaf->class_id;
    matched = true;
  } else if (adhoc_fields != nullptr) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&base_expr.node); aid != nullptr) {
      if (const auto ait = adhoc_fields->find(aid->name);
          ait != adhoc_fields->end() && ait->second.is_array) {
        arr_name = ait->second.name;
        elem_w = std::max<uint32_t>(1u, ait->second.elem_width);
        elem_s = ait->second.elem_signed;
        matched = true;
      }
    }
  }
  if (!matched) {
    return std::nullopt;
  }

  ir::CArrayReduceExpr red;
  red.array_name = arr_name;
  red.op = *op_opt;
  red.elem_width = elem_w;
  red.elem_signed = elem_s;
  red.is_obj_array = elem_cid.IsValid();

  if (call != nullptr && call->has_array_with && call->array_with_expr != nullptr) {
    red.item_var = call->array_with_iter.empty() ? "item" : std::string(call->array_with_iter);
    red.index_var = fmt::format("__red_idx_{}", reduce_ctx_stack_.size());
    reduce_ctx_stack_.push_back(ConstraintReduceCtx{
        .iter_name = red.item_var,
        .index_var = red.index_var,
        .array_name = arr_name,
        .elem_width = elem_w,
        .elem_signed = elem_s,
        .elem_class_id = elem_cid,
    });
    auto nested_iters = iter_vars;
    nested_iters.insert_or_assign(red.index_var, std::make_pair(32u, true));
    auto with_res = LowerConstraintExpr(*call->array_with_expr, target_cls, adhoc_fields, sidx, fb,
                                        pkg_ctx, nested_iters, captures);
    reduce_ctx_stack_.pop_back();
    if (!with_res.has_value()) {
      return std::unexpected(std::move(with_res).error());
    }
    red.with_expr = std::move(*with_res);
  }
  return std::make_shared<ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = std::move(red), .loc = loc});
}

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerConstraintObjArrayMember(
    const lang::MemberExpr& mem, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  if (target_cls == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> suffix_segs;
  suffix_segs.push_back(mem.member);
  const lang::Expr* cur = mem.base.get();
  const lang::IndexExpr* arr_ix = nullptr;
  for (size_t d = 0; d < 32u && cur != nullptr; ++d) {
    if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node); m != nullptr) {
      suffix_segs.push_back(m->member);
      cur = m->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      arr_ix = ix;
      break;
    } else {
      return std::nullopt;
    }
  }
  if (arr_ix == nullptr || suffix_segs.empty()) {
    return std::nullopt;
  }
  const auto arr_chain = ResolveClassFieldChain(*arr_ix->base, target_cls, design_.classes);
  if (!arr_chain.has_value() || !IsCrvArrayField(*arr_chain->leaf) ||
      !arr_chain->leaf->class_id.IsValid() ||
      arr_chain->leaf->class_id.Index() >= design_.classes.size()) {
    return std::nullopt;
  }
  std::ranges::reverse(suffix_segs);
  const ir::SimClassDef* cls = &design_.classes[arr_chain->leaf->class_id.Index()];
  std::string dotted_suffix;
  const ir::ClassFieldMeta* leaf = nullptr;
  for (size_t i = 0; i < suffix_segs.size(); ++i) {
    const auto fit = cls->field_index.find(suffix_segs[i]);
    if (fit == cls->field_index.end()) {
      return std::nullopt;
    }
    const ir::ClassFieldMeta& fm = cls->fields[fit->second];
    if (!dotted_suffix.empty()) {
      dotted_suffix.push_back('.');
    }
    dotted_suffix.append(fm.name);
    if (i + 1u < suffix_segs.size()) {
      if (fm.hvl_kind != ir::HvlKind::kClassObject || !fm.class_id.IsValid() ||
          fm.class_id.Index() >= design_.classes.size()) {
        return std::nullopt;
      }
      cls = &design_.classes[fm.class_id.Index()];
    } else {
      leaf = &fm;
    }
  }
  if (leaf == nullptr) {
    return std::nullopt;
  }
  auto idx_res = LowerConstraintExpr(*arr_ix->index, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                     iter_vars, captures);
  if (!idx_res.has_value()) {
    return std::unexpected(std::move(idx_res).error());
  }
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
      .node = ir::CArrayIndexExpr{.array_name = arr_chain->dotted_name,
                                  .index = std::move(*idx_res),
                                  .elem_width = leaf->width,
                                  .elem_signed = leaf->is_signed,
                                  .field_suffix = std::move(dotted_suffix)},
      .loc = loc,
  });
}

}  // namespace svpp::frontend::detail
