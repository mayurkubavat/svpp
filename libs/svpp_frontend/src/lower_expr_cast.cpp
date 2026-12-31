/**
 * @file lower_expr_cast.cpp
 * @brief SystemVerilog explicit cast expression lowering (`const'`, `void'`, signing, builtin,
 *        typedef, `type(...)`, and parameterized size casts; IEEE 1800-2023 §6.24.1).
 */
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

template <typename NodeT>
ir::IrExprPtr MakeCastIrExpr(NodeT&& node, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::forward<NodeT>(node), .loc = loc});
}

const ir::ConstExpr* AsPlainIntConst(const ir::IrExprPtr& e) noexcept {
  const auto* c = (e != nullptr) ? std::get_if<ir::ConstExpr>(&e->node) : nullptr;
  return (c != nullptr && !c->is_unsized_fill && !c->is_real) ? c : nullptr;
}

std::optional<Logic4> TryFoldCastConst(const ir::CastIrExpr& cast) {
  if (cast.to_real || cast.to_string || cast.to_string_id || cast.from_real_to_int ||
      cast.self_determined_operand || cast.target_width == 0u || !cast.operand)
    return std::nullopt;
  std::optional<Logic4> val;
  if (const auto* c = AsPlainIntConst(cast.operand)) {
    val = c->value;
  } else if (const auto* b = std::get_if<ir::BinaryIrExpr>(&cast.operand->node);
             b && (b->op == ir::IrBinaryOp::kAdd || b->op == ir::IrBinaryOp::kSub ||
                   b->op == ir::IrBinaryOp::kMul)) {
    if (const auto *lc = AsPlainIntConst(b->lhs), *rc = AsPlainIntConst(b->rhs); lc && rc) {
      const uint32_t w = std::max({cast.target_width, lc->value.Width(), rc->value.Width()});
      const bool s = lc->value.IsSigned() && rc->value.IsSigned();
      const Logic4 lv = lc->value.Resize(w, s), rv = rc->value.Resize(w, s);
      val = b->op == ir::IrBinaryOp::kAdd
                ? lv.Add(rv)
                : (b->op == ir::IrBinaryOp::kSub ? lv.Sub(rv) : lv.Mul(rv));
    }
  }
  if (!val)
    return std::nullopt;
  Logic4 folded = val->Resize(cast.target_width, val->IsSigned())
                      .Resize(cast.target_width, cast.target_signed.value_or(val->IsSigned()));
  if (cast.to_two_state) {
    if (!folded.IsKnown())
      return std::nullopt;
    folded = folded.ToTwoState();
  }
  return folded;
}

bool TryApplyBuiltinCast(std::string_view target, ir::CastIrExpr& cast) {
  struct Spec {
    std::string_view name;
    uint32_t w;
    bool sgn, two, from_real;
  };
  static constexpr Spec kSpecs[] = {
      {"int", 32, true, true, true},       {"integer", 32, true, false, false},
      {"shortint", 16, true, true, false}, {"longint", 64, true, true, false},
      {"byte", 8, true, true, false},      {"time", 64, false, false, false},
      {"bit", 1, false, true, false},      {"logic", 1, false, false, false},
      {"reg", 1, false, false, false}};
  for (const Spec& s : kSpecs)
    if (target == s.name) {
      cast.target_width = s.w, cast.target_signed = s.sgn, cast.to_two_state = s.two,
      cast.from_real_to_int = s.from_real;
      return true;
    }
  return false;
}

}  // namespace

Result<ir::IrExprPtr> Lowerer::LowerCastExprExt(const lang::CastExpr& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (node.target_type == "const") {
    return node.operand ? LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx)
                        : MakeCastIrExpr(ir::ConstExpr{.value = Logic4::Zero(1, false)}, loc);
  }
  if (node.target_type == "void" ||
      (node.target_data_type != nullptr &&
       node.target_data_type->kind == lang::BaseTypeKind::kVoid)) {
    return node.operand ? LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx)
                        : MakeCastIrExpr(ir::ConstExpr{.value = Logic4::Zero(1, false)}, loc);
  }

  std::optional<lang::ResolvedType> type_hint;
  ir::CastIrExpr cast;
  auto apply_rt = [&](lang::ResolvedType rt, bool keep_hint, bool from_real = false) {
    if (rt.kind == lang::BaseTypeKind::kString)
      cast.to_string = true;
    else if (rt.kind == lang::BaseTypeKind::kReal)
      cast.target_width = 64, cast.to_real = true;
    else
      cast.target_width = rt.width, cast.target_signed = rt.is_signed,
      cast.to_two_state = !rt.four_state, cast.from_real_to_int = from_real;
    if (keep_hint || !rt.struct_fields.empty() || !rt.enum_members.empty() || rt.is_tagged_union)
      type_hint = std::move(rt);
  };
  auto apply_type_op_expr = [&](const lang::Expr& te) -> Status {
    if (const auto* id = std::get_if<lang::IdentExpr>(&te.node); id && id->scope_chain.empty()) {
      const lang::ResolvedType* rt = nullptr;
      bool shadowed_by_class_member = false;
      if (id->package_scope.empty() && fb) {
        if (const auto it = fb->type_by_name.find(id->name); it != fb->type_by_name.end())
          rt = &it->second;
        else if (const auto sit = fb->static_types.find(id->name); sit != fb->static_types.end())
          rt = &sit->second;
      }
      if (!rt && id->package_scope.empty() && current_class_.IsValid()) {
        for (ClassId w = current_class_; w.IsValid() && w.Index() < design_.classes.size();
             w = design_.classes[w.Index()].base_class) {
          if (w.Index() < class_field_types_.size()) {
            if (const auto cit = class_field_types_[w.Index()].find(id->name);
                cit != class_field_types_[w.Index()].end()) {
              rt = &cit->second;
              break;
            }
          }
          const auto& cls = design_.classes[w.Index()];
          if (cls.field_index.contains(id->name) || cls.static_fields.contains(id->name)) {
            shadowed_by_class_member = true;
            break;
          }
        }
      }
      if (!rt && !shadowed_by_class_member && id->package_scope.empty() && sidx)
        rt = LookupScopeSignalType(*sidx, id->name);
      if (!rt && !shadowed_by_class_member && id->package_scope.empty() && sidx &&
          scopes_[*sidx].elab)
        rt = scopes_[*sidx].elab->FindParamType(id->name);
      if (rt)
        return apply_rt(*rt, false), OkStatus();
      if (!shadowed_by_class_member) {
        lang::DataType ndt{.kind = lang::BaseTypeKind::kNamed,
                           .type_name = lang::CompactString(id->name),
                           .package_name = lang::CompactString(id->package_scope)};
        if (lang::ResolvedType trt = ResolveDataTypeFull(ndt, sidx);
            trt.kind != lang::BaseTypeKind::kNamed || !trt.struct_fields.empty() ||
            !trt.enum_members.empty())
          return apply_rt(std::move(trt), false), OkStatus();
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered, LowerExpr(te, sidx, fb, nullptr, pkg_ctx));
    const IrTypeSummary info = InferIrType(design_, *lowered, fb, current_class_);
    if (info.is_real || IsRealOperand(*lowered, fb))
      cast.target_width = 64, cast.to_real = true;
    else if (info.is_str)
      cast.to_string = true;
    else
      cast.target_width = info.w, cast.target_signed = info.sgn,
      cast.to_two_state = !info.four_state.value_or(IsLoweredExprFourState(*lowered, fb));
    return OkStatus();
  };

  if (node.target_type == "signed" || node.target_type == "unsigned")
    cast.target_signed = (node.target_type == "signed");
  else if (node.target_type == "real" || node.target_type == "shortreal" ||
           node.target_type == "realtime")
    cast.target_width = 64, cast.to_real = true;
  else if (node.target_type == "string")
    cast.to_string = true;
  else if (node.target_data_type != nullptr) {
    if (node.target_data_type->is_type_op && node.target_data_type->type_op_expr != nullptr) {
      SVPP_RETURN_IF_ERROR(apply_type_op_expr(*node.target_data_type->type_op_expr));
    } else {
      const bool from_real = node.target_data_type->kind == lang::BaseTypeKind::kInt &&
                             !node.target_data_type->explicit_unsigned &&
                             node.target_data_type->packed_dims.empty();
      apply_rt(ResolveDataTypeFull(*node.target_data_type, sidx), false, from_real);
    }
  } else if (!node.target_type.empty() && !TryApplyBuiltinCast(node.target_type, cast)) {
    constexpr int64_t kMaxCastWidth = (1LL << 24);
    lang::ResolvedType rt;
    bool resolved_type = false;
    std::optional<int64_t> w_res;
    auto is_resolved_rt = [](const lang::ResolvedType& r) noexcept {
      return r.kind != lang::BaseTypeKind::kNamed || !r.struct_fields.empty() ||
             !r.enum_members.empty();
    };
    auto lookup_in_scoped_class = [&](ClassId cid) {
      ClassId cur = cid;
      for (uint32_t g = 0u; g < 32u && cur.IsValid() && cur.Index() < design_.classes.size();
           ++g, cur = design_.classes[cur.Index()].base_class) {
        if (cur.Index() >= class_param_envs_.size()) {
          continue;
        }
        const auto& pe = class_param_envs_[cur.Index()];
        if (const auto it = pe.typedefs.find(node.target_type); it != pe.typedefs.end()) {
          rt = it->second;
          resolved_type = true;
          return;
        }
        if (const auto tit = pe.type_params.find(node.target_type); tit != pe.type_params.end()) {
          rt = tit->second;
          resolved_type = true;
          return;
        }
        if (const auto vit = pe.val_params.find(node.target_type); vit != pe.val_params.end()) {
          if (auto uv = vit->second.ToU64(); uv.has_value()) {
            const uint32_t pw = vit->second.Width();
            int64_t sv_val = static_cast<int64_t>(*uv);
            if (vit->second.IsSigned() && pw > 0u && pw < 64u &&
                ((*uv >> (pw - 1u)) & 1ULL) != 0ULL) {
              sv_val |= static_cast<int64_t>(~0ULL << pw);
            }
            w_res = sv_val;
          }
          return;
        }
      }
    };
    auto try_eval_pkg_size = [&](std::string_view eff_pkg) {
      lang::Expr w_id{.node = lang::IdentExpr{.package_scope = lang::CompactString(eff_pkg),
                                              .name = node.target_type},
                      .loc = loc};
      if (auto ev = EvalStaticI64(w_id, sidx.value_or(scopes_.size()), fb); ev.has_value()) {
        w_res = *ev;
      }
    };

    // IEEE 1800-2023 §6.24.1: Resolve scoped class/package qualifiers before unscoped lookup
    // so an unrelated outer typedef never shadows `C::W'(expr)` / `C#(N)::W'(expr)`.
    if (!node.scope_chain.empty()) {
      const std::optional<ClassId> scoped_cid =
          ResolveScopedClassChain(node.scope_chain, node.package_scope, sidx, loc);
      if (scoped_cid.has_value()) {
        lookup_in_scoped_class(*scoped_cid);
        if (!resolved_type && !w_res.has_value() && scoped_cid->Index() < design_.classes.size() &&
            design_.class_by_name.contains(design_.classes[scoped_cid->Index()].name + "::" +
                                           std::string(node.target_type))) {
          return LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx);
        }
      } else if (node.scope_chain.size() == 1u) {
        const std::string eff_pkg = !node.package_scope.empty() ? std::string(node.package_scope)
                                                                : node.scope_chain[0].name;
        lang::DataType pkg_dt{.kind = lang::BaseTypeKind::kNamed,
                              .type_name = lang::CompactString(node.target_type),
                              .package_name = lang::CompactString(eff_pkg)};
        rt = ResolveDataTypeFull(pkg_dt, sidx);
        resolved_type = is_resolved_rt(rt);
        if (!resolved_type) {
          if (LookupClassByName(rt.type_name, sidx) ||
              LookupClassByName(node.target_type, sidx, eff_pkg)) {
            return LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx);
          }
          try_eval_pkg_size(eff_pkg);
        }
      }
    } else {
      lang::DataType named_dt{.kind = lang::BaseTypeKind::kNamed,
                              .type_name = lang::CompactString(node.target_type),
                              .package_name = lang::CompactString(node.package_scope)};
      rt = ResolveDataTypeFull(named_dt, sidx);
      resolved_type = is_resolved_rt(rt);
      if (!resolved_type && !node.package_scope.empty()) {
        if (const auto scoped_cid =
                ResolveScopedClassChain(node.scope_chain, node.package_scope, sidx, loc);
            scoped_cid.has_value()) {
          lookup_in_scoped_class(*scoped_cid);
        }
      }
      if (!resolved_type && !w_res.has_value()) {
        if (LookupClassByName(rt.type_name, sidx) ||
            (node.package_scope.empty()
                 ? LookupClassByName(node.target_type, sidx)
                 : LookupClassByName(node.target_type, sidx, node.package_scope))) {
          return LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx);
        }
        try_eval_pkg_size(node.package_scope);
      }
    }

    if (resolved_type) {
      if (!is_resolved_rt(rt) && LookupClassByName(rt.type_name, sidx)) {
        return LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx);
      }
      apply_rt(std::move(rt), true);
    } else if (w_res.has_value()) {
      if (*w_res <= 0 || *w_res > kMaxCastWidth) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "size cast width out of valid range", loc));
      }
      cast.target_width = static_cast<uint32_t>(*w_res);
    } else {
      apply_rt(std::move(rt), true);
    }
  } else if (node.target_type.empty() && node.width_expr != nullptr) {
    if (const auto* top = std::get_if<lang::TypeOpExpr>(&node.width_expr->node); top != nullptr) {
      if (top->data_type != nullptr)
        apply_rt(ResolveDataTypeFull(*top->data_type, sidx), false);
      else if (top->expr != nullptr)
        SVPP_RETURN_IF_ERROR(apply_type_op_expr(*top->expr));
    } else {
      constexpr int64_t kMaxCastWidth = (1LL << 24);
      SVPP_ASSIGN_OR_RETURN(const int64_t w,
                            EvalStaticI64(*node.width_expr, sidx.value_or(scopes_.size()), fb));
      if (w <= 0 || w > kMaxCastWidth) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "size cast width out of valid range", loc));
      }
      cast.target_width = static_cast<uint32_t>(w);
    }
  }
  SVPP_ASSIGN_OR_RETURN(cast.operand, LowerExpr(*node.operand, sidx, fb,
                                                type_hint ? &(*type_hint) : nullptr, pkg_ctx));
  if (!type_hint)
    if (auto folded = TryFoldCastConst(cast))
      return MakeCastIrExpr(ir::ConstExpr{.value = std::move(*folded)}, loc);
  return MakeCastIrExpr(std::move(cast), loc);
}

}  // namespace svpp::frontend::detail
