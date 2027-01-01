/**
 * @file lower_assignment_expr.cpp
 * @brief IEEE 1800-2023 §11.3.6 expression-context assignment (`(a = b)`) lowering and legality
 * checks.
 */
#include <algorithm>
#include <limits>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {
namespace {

// Compound operators read the target as well as writing it. A dynamic index
// would need to be captured once before the read and reused for the write.
bool IsPackedTarget(const ir::SimDesign& design, const ir::IrLvalue& lhs) {
  if (lhs.is_real || lhs.hvl_kind != ir::HvlKind::kNone) {
    return false;
  }
  auto is_static_slice = [](const ir::OptionalBox<ir::BitSliceTarget>& sl) {
    for (const ir::BitSliceTarget* cur = sl ? &*sl : nullptr; cur != nullptr;
         cur = cur->parent.get()) {
      if (cur->lsb_expr != nullptr && !std::holds_alternative<ir::ConstExpr>(cur->lsb_expr->node)) {
        return false;
      }
    }
    return true;
  };
  if (const auto* signal = std::get_if<ir::SignalLval>(&lhs.target)) {
    return design.signals[signal->signal.Index()].net_kind == NetKind::kVar &&
           is_static_slice(signal->slice);
  }
  if (const auto* local = std::get_if<ir::LocalLval>(&lhs.target)) {
    return is_static_slice(local->slice);
  }
  if (const auto* concat = std::get_if<ir::ConcatLval>(&lhs.target)) {
    return std::ranges::all_of(concat->parts,
                               [&](const auto& part) { return IsPackedTarget(design, part); });
  }
  return false;
}

}  // namespace

Result<ir::IrExprPtr> Lowerer::LowerAssignmentExpr(const lang::AssignExpr& node,
                                                   std::optional<size_t> sidx,
                                                   LocalFrameBuilder* fb,
                                                   const std::string& pkg_ctx, SourceLoc loc) {
  if (!fb || fb->assignment_forbidden) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        "assignment expression outside an allowed procedural context (IEEE 1800-2023 §11.3.6)",
        loc));
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*node.lhs, sidx, fb));
  SVPP_RETURN_IF_ERROR(CheckEnumAssignment(lhs, *node.rhs, node.compound_op.has_value(), sidx, fb));
  if (!IsPackedTarget(design_, lhs)) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        "assignment expression requires a packed variable or concatenation with static selects",
        loc));
  }
  const auto* hint = InferLhsStructType(*node.lhs, sidx, fb);
  std::optional<lang::ResolvedType> owned_hint;
  if (hint == nullptr || ((!hint->packed_dims.empty() || !hint->unpacked_dims.empty()) &&
                          !hint->struct_fields.empty() &&
                          std::holds_alternative<lang::IndexExpr>(node.lhs->node))) {
    owned_hint = InferLhsStructTypeOwned(*node.lhs, sidx, fb);
    hint = owned_hint.has_value() ? &(*owned_hint) : nullptr;
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr rhs,
                        LowerAssignRhsExpr(*node.lhs, lhs, *node.rhs, hint, sidx, fb, pkg_ctx));
  if (node.compound_op) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr read, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
    rhs = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::BinaryIrExpr{.op = ConvertBinaryOp(*node.compound_op),
                                            .lhs = std::move(read),
                                            .rhs = std::move(rhs)},
                   .loc = loc});
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::AssignmentIrExpr{.lhs = std::make_unique<ir::IrLvalue>(std::move(lhs)),
                                              .rhs = std::move(rhs)},
                 .loc = loc});
}

std::optional<lang::ResolvedType> Lowerer::InferHvlCollectionHint(
    const lang::Expr& lhs_expr, const ir::IrLvalue& lhs, std::optional<size_t> sidx,
    const LocalFrameBuilder* fb) const {
  if (lhs.hvl_kind != ir::HvlKind::kQueue && lhs.hvl_kind != ir::HvlKind::kDynArray) {
    return std::nullopt;
  }
  const lang::ResolvedType* base_rt = nullptr;
  if (const auto* id = std::get_if<lang::IdentExpr>(&lhs_expr.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
        base_rt = &tit->second;
      } else if (const auto stit = fb->static_types.find(id->name);
                 stit != fb->static_types.end()) {
        base_rt = &stit->second;
      }
    }
    if (base_rt == nullptr && current_class_.IsValid() &&
        current_class_.Index() < class_field_types_.size()) {
      if (const auto cfit = class_field_types_[current_class_.Index()].find(id->name);
          cfit != class_field_types_[current_class_.Index()].end()) {
        base_rt = &cfit->second;
      }
    }
    if (base_rt == nullptr && sidx.has_value()) {
      base_rt = LookupScopeSignalType(*sidx, id->name);
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&lhs_expr.node);
             mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    }
    if (cdef != nullptr && cdef->id.Index() < class_field_types_.size()) {
      if (const auto cfit = class_field_types_[cdef->id.Index()].find(mem->member);
          cfit != class_field_types_[cdef->id.Index()].end()) {
        base_rt = &cfit->second;
      }
    }
    if (base_rt == nullptr) {
      if (const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb);
          b.type != nullptr) {
        base_rt = b.type;
      }
    }
  }
  lang::ResolvedType rt;
  if (base_rt != nullptr) {
    rt = *base_rt;
  } else {
    rt.width = lhs.width;
    rt.is_signed = lhs.is_signed;
    rt.four_state = lhs.four_state;
  }
  if (rt.unpacked_dims.empty()) {
    lang::ResolvedUnpackedDim ud;
    ud.kind = (lhs.hvl_kind == ir::HvlKind::kQueue) ? lang::RangeDim::Kind::kQueue
                                                    : lang::RangeDim::Kind::kDynamic;
    rt.unpacked_dims.push_back(ud);
  }
  return rt;
}

Result<ir::IrExprPtr> Lowerer::LowerAssignRhsExpr(const lang::Expr& lhs_expr,
                                                  const ir::IrLvalue& lhs,
                                                  const lang::Expr& rhs_expr,
                                                  const lang::ResolvedType* struct_hint,
                                                  std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                  const std::string& pkg_ctx) {
  if (lhs.hvl_kind == ir::HvlKind::kNone) {
    if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&rhs_expr.node); pat != nullptr) {
      if (auto sf =
              TryLowerStructFieldAssignPattern(lhs_expr, *pat, sidx, fb, pkg_ctx, rhs_expr.loc)) {
        return std::move(*sf);
      }
    }
    lang::ResolvedType elem_hint;
    if (struct_hint != nullptr && !struct_hint->unpacked_dims.empty() &&
        std::holds_alternative<lang::IndexExpr>(lhs_expr.node)) {
      elem_hint = *struct_hint;
      elem_hint.unpacked_dims.clear();
      struct_hint = &elem_hint;
    }
    return LowerExpr(rhs_expr, sidx, fb, struct_hint, pkg_ctx);
  }
  std::optional<lang::ResolvedType> hvl_hint = InferHvlCollectionHint(lhs_expr, lhs, sidx, fb);
  return LowerExpr(rhs_expr, sidx, fb, hvl_hint.has_value() ? &(*hvl_hint) : nullptr, pkg_ctx);
}

void Lowerer::ComposeSliceOntoLval(ir::IrLvalue& lv, uint32_t add_lsb, uint32_t new_width,
                                   ir::IrExprPtr dyn_lsb) const {
  if (auto* cat = std::get_if<ir::ConcatLval>(&lv.target); cat != nullptr) {
    // IEEE 1800-2023 §11.4.12: `ConcatLval::parts` are ordered MSB-to-LSB.
    uint64_t total_w = 0u;
    for (const ir::IrLvalue& part : cat->parts) {
      total_w += part.width;
    }
    __int128 req_lo = static_cast<__int128>(add_lsb);
    if (dyn_lsb != nullptr) {
      const auto* ce = std::get_if<ir::ConstExpr>(&dyn_lsb->node);
      if (ce == nullptr) {
        // Truly dynamic bit-select on a `ConcatLval` cannot be represented as a static slice;
        // preserve `sum(part.width) == lv.width` so runtime cursor math never underflows.
        lv.width = static_cast<uint32_t>(total_w);
        lv.is_signed = false;
        return;
      }
      if (!ce->value.IsKnown()) {
        cat->parts.clear();
        lv.width = new_width;
        lv.is_signed = false;
        return;
      }
      const int64_t dyn_val = static_cast<int64_t>(
          ce->value.Resize(64u, ce->value.IsSigned()).ToU64().value_or(0u));
      req_lo += static_cast<__int128>(dyn_val);
    }
    const __int128 req_hi = req_lo + static_cast<__int128>(new_width);
    const __int128 total_i = static_cast<__int128>(total_w);
    if (new_width == 0u || req_hi <= 0 || req_lo >= total_i) {
      cat->parts.clear();
      lv.width = new_width;
      lv.is_signed = false;
      return;
    }
    const uint64_t clip_lo = (req_lo > 0) ? static_cast<uint64_t>(req_lo) : 0u;
    const uint64_t clip_hi = (req_hi < total_i) ? static_cast<uint64_t>(req_hi) : total_w;
    std::vector<ir::IrLvalue> projected;
    uint64_t cursor = total_w;
    uint64_t proj_w = 0u;
    for (ir::IrLvalue& part : cat->parts) {
      const uint64_t part_hi = cursor;
      const uint64_t part_lo = cursor - part.width;
      cursor = part_lo;
      const uint64_t ov_lo = std::max(clip_lo, part_lo);
      const uint64_t ov_hi = std::min(clip_hi, part_hi);
      if (ov_lo >= ov_hi) {
        continue;
      }
      const auto sub_off = static_cast<uint32_t>(ov_lo - part_lo);
      const auto sub_w = static_cast<uint32_t>(ov_hi - ov_lo);
      if (sub_off != 0u || sub_w != part.width) {
        ComposeSliceOntoLval(part, sub_off, sub_w, nullptr);
      }
      proj_w += part.width;
      projected.push_back(std::move(part));
    }
    if (projected.size() == 1u) {
      ir::IrLvalue single = std::move(projected[0]);
      single.width = static_cast<uint32_t>(proj_w);
      single.is_signed = false;
      lv = std::move(single);
      return;
    }
    cat->parts = std::move(projected);
    lv.width = cat->parts.empty() ? new_width : static_cast<uint32_t>(proj_w);
    lv.is_signed = false;
    return;
  }
  auto apply = [&](ir::OptionalBox<ir::BitSliceTarget>& sl) {
    if (!sl.has_value()) {
      sl = ir::BitSliceTarget{nullptr, add_lsb, new_width, std::move(dyn_lsb)};
      return;
    }
    const uint64_t child_end = static_cast<uint64_t>(add_lsb) + static_cast<uint64_t>(new_width);
    const uint64_t folded_lsb = static_cast<uint64_t>(sl->lsb) + static_cast<uint64_t>(add_lsb);
    if (sl->parent == nullptr && sl->lsb_expr == nullptr && dyn_lsb == nullptr &&
        child_end <= static_cast<uint64_t>(sl->width) &&
        folded_lsb <= std::numeric_limits<uint32_t>::max()) {
      sl = ir::BitSliceTarget{nullptr, static_cast<uint32_t>(folded_lsb), new_width, nullptr};
      return;
    }
    sl = ir::BitSliceTarget{std::make_unique<ir::BitSliceTarget>(std::move(*sl)), add_lsb,
                            new_width, std::move(dyn_lsb)};
  };
  if (auto* s = std::get_if<ir::SignalLval>(&lv.target))
    apply(s->slice);
  else if (auto* a = ir::GetBoxedIf<ir::ArrayLval>(lv.target))
    apply(a->slice);
  else if (auto* l = std::get_if<ir::LocalLval>(&lv.target))
    apply(l->slice);
  else if (auto* o = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target))
    apply(o->slice);
  else if (auto* h = ir::GetBoxedIf<ir::HvlIndexLval>(lv.target))
    apply(h->slice);
  lv.width = new_width;
  lv.is_signed = false;
}

}  // namespace svpp::frontend::detail
