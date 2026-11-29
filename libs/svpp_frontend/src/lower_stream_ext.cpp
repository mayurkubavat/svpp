// =============================================================================
// libs/svpp_frontend/src/lower_stream_ext.cpp — IEEE 1800 §11.4.14 Streaming,
//                                               $bits(type), Casts & Coll Lits
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

Result<ir::IrExprPtr> Lowerer::LowerStreamExpr(const lang::StreamExpr& se,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  ir::StreamIrExpr ir_se;
  ir_se.is_left = se.is_left;
  ir_se.slice_size = 1u;
  if (se.slice_type != nullptr) {
    const lang::ResolvedType srt = ResolveDataTypeFull(*se.slice_type, sidx);
    ir_se.slice_size = std::max<uint32_t>(1u, srt.width);
  } else if (se.slice_expr != nullptr) {
    if (const auto* tid = std::get_if<lang::IdentExpr>(&se.slice_expr->node); tid != nullptr) {
      if (const auto bit = block_typedefs_.find(tid->name); bit != block_typedefs_.end()) {
        ir_se.slice_size = std::max<uint32_t>(1u, bit->second.width);
      } else if (sidx.has_value() && scopes_[*sidx].elab->typedefs.contains(tid->name)) {
        ir_se.slice_size =
            std::max<uint32_t>(1u, scopes_[*sidx].elab->typedefs.at(tid->name).width);
      } else if (auto sv = EvalStaticI64(*se.slice_expr, sidx.value_or(0)); sv.has_value()) {
        ir_se.slice_size = static_cast<uint32_t>(std::max<int64_t>(1, *sv));
      } else {
        SVPP_ASSIGN_OR_RETURN(ir_se.slice_size_expr,
                              LowerExpr(*se.slice_expr, sidx, fb, nullptr, pkg_ctx));
      }
    } else if (auto sv = EvalStaticI64(*se.slice_expr, sidx.value_or(0)); sv.has_value()) {
      ir_se.slice_size = static_cast<uint32_t>(std::max<int64_t>(1, *sv));
    } else {
      SVPP_ASSIGN_OR_RETURN(ir_se.slice_size_expr,
                            LowerExpr(*se.slice_expr, sidx, fb, nullptr, pkg_ctx));
    }
  }

  for (const lang::ExprPtr& el : se.elements) {
    ir::StreamIrItem item;
    if (const auto* id = std::get_if<lang::IdentExpr>(&el->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (sidx.has_value()) {
        if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
          item.fixed_array = *aid;
          item.elem_width = design_.arrays[aid->Index()].elem_width;
          ir_se.items.push_back(std::move(item));
          continue;
        }
      }
      if (fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
          if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray ||
              lm.hvl_kind == ir::HvlKind::kString) {
            item.hvl_kind = lm.hvl_kind;
            item.elem_width = lm.hvl_elem_width;
            item.elem_is_string = lm.hvl_elem_is_string;
          }
        }
      }
      if (item.hvl_kind == ir::HvlKind::kNone && sidx.has_value()) {
        if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
          const ir::SimSignal& s = design_.signals[sig->Index()];
          if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray ||
              s.hvl_kind == ir::HvlKind::kString) {
            item.hvl_kind = s.hvl_kind;
            item.elem_width = s.hvl_elem_width;
            item.elem_is_string = s.hvl_elem_is_string;
          }
        }
      }
    }
    SVPP_ASSIGN_OR_RETURN(item.expr, LowerExpr(*el, sidx, fb, nullptr, pkg_ctx));
    ir_se.items.push_back(std::move(item));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(ir_se), .loc = loc});
}

Result<ir::IrLvalue> Lowerer::LowerStreamLvalue(const lang::StreamExpr& se,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                SourceLoc loc) {
  ir::StreamLval slv;
  slv.is_left = se.is_left;
  slv.slice_size = 1u;
  if (se.slice_type != nullptr) {
    slv.slice_size = std::max<uint32_t>(1u, ResolveDataTypeFull(*se.slice_type, sidx).width);
  } else if (se.slice_expr != nullptr) {
    if (auto sv = EvalStaticI64(*se.slice_expr, sidx.value_or(0)); sv.has_value()) {
      slv.slice_size = static_cast<uint32_t>(std::max<int64_t>(1, *sv));
    } else {
      SVPP_ASSIGN_OR_RETURN(slv.slice_size_expr, LowerExpr(*se.slice_expr, sidx, fb, nullptr, ""));
    }
  }

  uint32_t total_w = 0;
  for (const lang::ExprPtr& el : se.elements) {
    SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*el, fb, loc));
    ir::StreamLvalItem item;
    if (const auto* id = std::get_if<lang::IdentExpr>(&el->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (sidx.has_value()) {
        if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
          const ir::SimArray& arr = design_.arrays[aid->Index()];
          item.fixed_array = *aid;
          item.elem_width = arr.elem_width;
          item.elem_signed = arr.elem_signed;
          total_w += arr.total_elems * arr.elem_width;
          slv.items.push_back(std::move(item));
          continue;
        }
      }
      if (fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
          if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray) {
            item.hvl_kind = lm.hvl_kind;
            item.elem_width = lm.hvl_elem_width;
            item.elem_signed = lm.hvl_elem_signed;
            item.elem_is_string = lm.hvl_elem_is_string;
          }
        }
      }
      if (item.hvl_kind == ir::HvlKind::kNone && sidx.has_value()) {
        if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
          const ir::SimSignal& s = design_.signals[sig->Index()];
          if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray) {
            item.hvl_kind = s.hvl_kind;
            item.elem_width = s.hvl_elem_width;
            item.elem_signed = s.hvl_elem_signed;
            item.elem_is_string = s.hvl_elem_is_string;
          }
        }
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue part_lv, LowerLvalue(*el, sidx, fb));
    if (item.hvl_kind == ir::HvlKind::kNone) {
      total_w += part_lv.width;
    }
    item.lval = std::make_unique<ir::IrLvalue>(std::move(part_lv));
    slv.items.push_back(std::move(item));
  }
  return ir::IrLvalue{.target = std::move(slv),
                      .width = std::max<uint32_t>(1u, total_w),
                      .is_signed = false,
                      .four_state = true};
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerBitsCall(const lang::CallExpr& call,
                                                               std::optional<size_t> sidx,
                                                               LocalFrameBuilder* fb,
                                                               const std::string& pkg_ctx,
                                                               SourceLoc loc) {
  (void)pkg_ctx;
  if (call.args.size() != 1u || call.args[0] == nullptr) {
    return std::nullopt;
  }
  const lang::Expr& arg = *call.args[0];
  if (const auto* ta = std::get_if<lang::TypeArgExpr>(&arg.node);
      ta != nullptr && ta->type != nullptr) {
    const lang::ResolvedType rt = ResolveDataTypeFull(*ta->type, sidx);
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(32u, rt.width, true)},
        .loc = loc,
    });
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&arg.node); id != nullptr) {
    if (const auto bit = block_typedefs_.find(id->name); bit != block_typedefs_.end()) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(32u, bit->second.width, true)},
          .loc = loc,
      });
    }
    if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
      const auto& penv = class_param_envs_[current_class_.Index()];
      if (const auto tpit = penv.type_params.find(id->name); tpit != penv.type_params.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tpit->second.width, true)},
            .loc = loc,
        });
      }
      if (const auto tdit = penv.typedefs.find(id->name); tdit != penv.typedefs.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tdit->second.width, true)},
            .loc = loc,
        });
      }
    }
    std::string target_pkg = id->package_scope;
    if (target_pkg.empty()) {
      target_pkg = pkg_ctx;
    }
    if (target_pkg.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_pkg_by_id_.size()) {
      target_pkg = class_pkg_by_id_[current_class_.Index()];
    }
    if (!target_pkg.empty()) {
      if (const auto pit = elab_.packages.find(target_pkg); pit != elab_.packages.end()) {
        for (const lang::ModuleItem& pitem : pit->second->items) {
          if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
              td != nullptr && td->name == id->name) {
            const lang::ResolvedType rt = ResolveDataTypeFull(td->type, sidx);
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ConstExpr{.value = Logic4::FromU64(32u, rt.width, true)},
                .loc = loc,
            });
          }
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto tit = scopes_[*sidx].elab->typedefs.find(id->name);
          tit != scopes_[*sidx].elab->typedefs.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tit->second.width, true)},
            .loc = loc,
        });
      }
      if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(
                                      32u, static_cast<uint64_t>(arr.total_elems) * arr.elem_width,
                                      true)},
            .loc = loc,
        });
      }
    }
    (void)fb;
  }
  return std::nullopt;
}

Result<ir::IrExprPtr> Lowerer::LowerCollectionLiteral(const lang::AssignPatternExpr& pat,
                                                      const ir::IrLvalue& lhs,
                                                      std::optional<size_t> sidx,
                                                      LocalFrameBuilder* fb,
                                                      const std::string& pkg_ctx, SourceLoc loc) {
  ir::CollectionLitIrExpr clit;
  clit.kind = lhs.hvl_kind;
  clit.elem_width = 32;
  clit.elem_signed = true;
  if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    clit.elem_width = s.hvl_elem_width;
    clit.elem_signed = s.hvl_elem_signed;
    clit.elem_is_string = s.hvl_elem_is_string;
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[ll->slot];
    clit.elem_width = lm.hvl_elem_width;
    clit.elem_signed = lm.hvl_elem_signed;
    clit.elem_is_string = lm.hvl_elem_is_string;
  }
  for (const lang::PatternItem& it : pat.items) {
    if (it.value != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, LowerExpr(*it.value, sidx, fb, nullptr, pkg_ctx));
      clit.elems.push_back(std::move(ev));
    }
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(clit), .loc = loc});
}

Result<ir::IrExprPtr> Lowerer::LowerCastExprExt(const lang::CastExpr& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  std::optional<lang::ResolvedType> type_hint;
  ir::CastIrExpr cast;
  if (node.target_type == "signed") {
    cast.target_signed = true;
  } else if (node.target_type == "unsigned") {
    cast.target_signed = false;
  } else if (node.target_type == "real" || node.target_type == "shortreal" ||
             node.target_type == "realtime") {
    cast.target_width = 64;
    cast.to_real = true;
  } else if (node.target_type == "int") {
    cast.target_width = 32;
    cast.target_signed = true;
    cast.from_real_to_int = true;
    cast.to_two_state = true;
  } else if (node.target_type == "integer") {
    cast.target_width = 32;
    cast.target_signed = true;
  } else if (node.target_type == "shortint") {
    cast.target_width = 16;
    cast.target_signed = true;
    cast.to_two_state = true;
  } else if (node.target_type == "longint") {
    cast.target_width = 64;
    cast.target_signed = true;
    cast.to_two_state = true;
  } else if (node.target_type == "byte") {
    cast.target_width = 8;
    cast.target_signed = true;
    cast.to_two_state = true;
  } else if (node.target_type == "time") {
    cast.target_width = 64;
    cast.target_signed = false;
  } else if (node.target_type == "bit") {
    cast.target_width = 1;
    cast.target_signed = false;
    cast.to_two_state = true;
  } else if (node.target_type == "logic" || node.target_type == "reg") {
    cast.target_width = 1;
    cast.target_signed = false;
  } else if (!node.target_type.empty()) {
    lang::DataType named_dt;
    named_dt.kind = lang::BaseTypeKind::kNamed;
    named_dt.type_name = node.target_type;
    lang::ResolvedType rt = ResolveDataTypeFull(named_dt, sidx);
    cast.target_width = rt.width;
    cast.target_signed = rt.is_signed;
    cast.to_two_state = !rt.four_state;
    type_hint = std::move(rt);
  } else if (node.width_expr != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t w, EvalStaticI64(*node.width_expr, sidx.value_or(0)));
    cast.target_width = static_cast<uint32_t>(std::max<int64_t>(1, w));
  }
  SVPP_ASSIGN_OR_RETURN(
      cast.operand,
      LowerExpr(*node.operand, sidx, fb, type_hint.has_value() ? &(*type_hint) : nullptr, pkg_ctx));
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cast), .loc = loc});
}

}  // namespace svpp::frontend::detail
