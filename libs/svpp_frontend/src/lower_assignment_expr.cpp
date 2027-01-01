/**
 * @file lower_assignment_expr.cpp
 * @brief IEEE 1800-2023 §11.3.6 expression-context assignment (`(a = b)`) lowering and legality
 * checks.
 */
#include <algorithm>
#include <limits>
#include <span>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds);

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
  if (hint == nullptr || std::holds_alternative<lang::IndexExpr>(node.lhs->node)) {
    owned_hint = InferLhsStructTypeOwned(*node.lhs, sidx, fb);
    if (owned_hint.has_value()) {
      hint = &(*owned_hint);
    }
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
    if (auto sf_copy =
            TryLowerStructFieldFromArrayAssign(lhs_expr, rhs_expr, sidx, fb, pkg_ctx, rhs_expr.loc)) {
      return std::move(*sf_copy);
    }
    if (const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(lhs.target);
        alv != nullptr && !alv->slice.has_value() && alv->array.IsValid() &&
        alv->array.Index() < design_.arrays.size() &&
        alv->indices.size() < design_.arrays[alv->array.Index()].dims.size()) {
      if (auto arr_sf = TryLowerHvlFromStructFieldAssign(lhs_expr, lhs, rhs_expr, sidx, fb, pkg_ctx,
                                                         rhs_expr.loc)) {
        return std::move(*arr_sf);
      }
    }
    lang::ResolvedType elem_hint;
    if (struct_hint != nullptr && !struct_hint->unpacked_dims.empty() &&
        std::holds_alternative<lang::IndexExpr>(lhs_expr.node)) {
      size_t depth = 0u;
      const lang::Expr* base = &lhs_expr;
      while (const auto* ix = std::get_if<lang::IndexExpr>(&base->node)) {
        ++depth;
        base = ix->base.get();
      }
      if (depth >= ComputeExprUnpackedRank(*base, sidx, fb)) {
        elem_hint = *struct_hint;
        elem_hint.unpacked_dims.clear();
        struct_hint = &elem_hint;
      }
    }
    return LowerExpr(rhs_expr, sidx, fb, struct_hint, pkg_ctx);
  }
  if (auto hvl_sf = TryLowerHvlFromStructFieldAssign(lhs_expr, lhs, rhs_expr, sidx, fb, pkg_ctx,
                                                     rhs_expr.loc)) {
    return std::move(*hvl_sf);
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

OuterPackedDim OuterPackedDimFromDims(uint32_t width, uint32_t packed_elem_width, int32_t msb,
                                      int32_t lsb,
                                      const std::vector<std::pair<int32_t, int32_t>>& packed_dims,
                                      uint64_t packed_elem_signed_mask, size_t packed_peeled,
                                      bool four_state) {
  const bool elem_signed =
      (packed_peeled < 64u) && (((packed_elem_signed_mask >> packed_peeled) & 1ULL) != 0u);
  if (!packed_dims.empty()) {
    if (packed_peeled >= packed_dims.size()) {
      return OuterPackedDim{.four_state = four_state};
    }
    uint64_t rem_w = std::max<uint32_t>(1u, width);
    for (size_t i = 0u; i <= packed_peeled; ++i) {
      const auto [hi, lo] = packed_dims[i];
      const uint64_t diff =
          (hi >= lo) ? static_cast<uint64_t>(static_cast<int64_t>(hi) - static_cast<int64_t>(lo))
                     : static_cast<uint64_t>(static_cast<int64_t>(lo) - static_cast<int64_t>(hi));
      const uint64_t span = diff + 1u;
      if (i == packed_peeled) {
        const uint32_t ew = static_cast<uint32_t>(std::max<uint64_t>(1u, rem_w / span));
        return OuterPackedDim{.elem_width = ew,
                              .dim_lsb = lo,
                              .dim_descending = (hi >= lo),
                              .elem_signed = elem_signed,
                              .four_state = four_state};
      }
      rem_w = std::max<uint64_t>(1u, rem_w / span);
    }
  }
  if (packed_peeled == 0u) {
    if (packed_elem_width > 0u) {
      return OuterPackedDim{.elem_width = packed_elem_width,
                            .dim_lsb = 0,
                            .dim_descending = true,
                            .elem_signed = elem_signed,
                            .four_state = four_state};
    }
    return OuterPackedDim{.elem_width = 1u,
                          .dim_lsb = lsb,
                          .dim_descending = (msb >= lsb),
                          .elem_signed = elem_signed,
                          .four_state = four_state};
  }
  return OuterPackedDim{.four_state = four_state};
}

OuterPackedDim OuterPackedDimFromType(const lang::ResolvedType& rt, size_t packed_peeled) {
  return OuterPackedDimFromDims(rt.width, rt.packed_elem_width, rt.msb, rt.lsb, rt.packed_dims,
                                rt.packed_elem_signed_mask, packed_peeled, rt.four_state);
}

Status Lowerer::ComposePackedIndexSelectsOntoLval(
    ir::IrLvalue& lv, const lang::ResolvedType* elem_rt,
    std::span<const lang::Expr* const> packed_idxs, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  if (packed_idxs.empty()) {
    return OkStatus();
  }
  if (lv.is_real) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", loc));
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  for (size_t k = 0u; k < packed_idxs.size(); ++k) {
    const OuterPackedDim pdim = (elem_rt != nullptr)
                                    ? OuterPackedDimFromType(*elem_rt, k)
                                    : OuterPackedDim{.four_state = lv.four_state};
    if (auto cidx = EvalStaticI64(*packed_idxs[k], eval_sidx, fb); cidx.has_value()) {
      const int64_t phys_bit =
          SafePackedConstBitLsb(*cidx, pdim.dim_lsb, pdim.dim_descending, pdim.elem_width);
      if (phys_bit < 0 || phys_bit > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        ComposeSliceOntoLval(
            lv, 0u, pdim.elem_width,
            std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ConstExpr{.value = Logic4::FromI64(64, phys_bit, true)}, .loc = loc}));
      } else {
        ComposeSliceOntoLval(lv, static_cast<uint32_t>(phys_bit), pdim.elem_width, nullptr);
      }
    } else {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr be,
                            LowerExpr(*packed_idxs[k], sidx, fb, nullptr, pkg_ctx));
      if (IsRealOperand(*be, fb)) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "real index is illegal in a packed select",
                                           packed_idxs[k]->loc));
      }
      if (pdim.elem_width > 1u || pdim.dim_lsb != 0 || !pdim.dim_descending) {
        be = BuildPackedBitLsbExpr(std::move(be), pdim, 0, loc);
      }
      ComposeSliceOntoLval(lv, 0u, pdim.elem_width, std::move(be));
    }
    lv.is_signed = pdim.elem_signed;
  }
  return OkStatus();
}

const lang::DataType* Lowerer::ChaseTypedefAstWithBlocks(const lang::DataType* dt,
                                                         std::string& cur_pkg,
                                                         std::optional<size_t>& eff_sidx,
                                                         const LocalFrameBuilder* fb,
                                                         ClassId* active_cls_io) const {
  const lang::DataType* cur = dt;
  for (uint32_t hops = 0u; hops < 16u && cur != nullptr; ++hops) {
    if (cur->struct_fields.empty() && cur->kind == lang::BaseTypeKind::kNamed &&
        cur->package_name.empty() && cur->scope_segments.empty() && cur_pkg.empty() &&
        block_typedefs_.contains(cur->type_name)) {
      if (const auto bit = block_typedef_asts_.find(cur->type_name);
          bit != block_typedef_asts_.end() && bit->second != nullptr && bit->second != cur) {
        cur = bit->second;
        continue;
      }
    }
    const lang::DataType* next = ChaseTypedefAst(cur, cur_pkg, eff_sidx, fb, active_cls_io);
    if (next == cur) {
      return cur;
    }
    cur = next;
  }
  return cur;
}

const lang::DataType* Lowerer::ResolveSignalAstType(SignalId sid) const {
  if (!sid.IsValid() || sid.Index() >= design_.signals.size()) {
    return nullptr;
  }
  if (const auto pit = pkg_var_ast_types_.find(sid.raw); pit != pkg_var_ast_types_.end()) {
    return pit->second.first;
  }
  const ir::SimSignal& s = design_.signals[sid.Index()];
  if (!s.scope.IsValid() || s.scope.Index() >= scopes_.size()) {
    return nullptr;
  }
  const ScopeContext& sc = scopes_[s.scope.Index()];
  if (sc.elab == nullptr || sc.elab->decl == nullptr) {
    return nullptr;
  }
  for (const lang::ModuleItem& it : sc.elab->decl->items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd != nullptr && vd->name == s.name) {
      return &vd->type;
    }
  }
  for (const lang::PortDecl& pd : sc.elab->decl->ports) {
    if (pd.name == s.name) {
      return &pd.type;
    }
  }
  return nullptr;
}

const lang::DataType* Lowerer::ResolveClassFieldAstType(ClassId owner,
                                                        std::string_view fname) const {
  for (ClassId w = owner; w.IsValid() && w.Index() < design_.classes.size();
       w = design_.classes[w.Index()].base_class) {
    if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()] != nullptr) {
      for (const lang::VarDecl& f : class_ast_by_id_[w.Index()]->fields) {
        if (f.name == fname) {
          return &f.type;
        }
      }
    }
  }
  return nullptr;
}

void Lowerer::CollectStructFieldSubHandleOffsets(const lang::Expr& lhs_ast,
                                                 const StructFieldChain& chain,
                                                 std::optional<size_t> sidx,
                                                 const LocalFrameBuilder* fb,
                                                 std::vector<uint32_t>& offs,
                                                 std::vector<ir::HvlKind>& kinds) const {
  if (chain.leaf_field == nullptr || chain.leaf_field->sub_fields.empty()) {
    return;
  }
  const lang::ResolvedStructField& lf = *chain.leaf_field;
  std::vector<std::string_view> field_names;
  for (const lang::Expr* cur = &lhs_ast; cur != nullptr && cur != chain.root_expr;) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      field_names.push_back(mem->member);
      cur = mem->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      cur = ix->base.get();
    } else {
      break;
    }
  }
  std::ranges::reverse(field_names);

  const lang::Expr* base_e = chain.root_expr;
  while (base_e != nullptr) {
    const auto* ix = std::get_if<lang::IndexExpr>(&base_e->node);
    if (ix == nullptr || !ix->base) break;
    base_e = ix->base.get();
  }
  UnwindChainedStructLeafRoot(base_e, field_names, sidx, fb);

  const lang::DataType* root_dt = nullptr;
  lang::DataType root_probe;
  std::string cur_pkg = current_pkg_ctx_;
  std::optional<size_t> eff_sidx = sidx;
  ClassId cur_cls = current_class_;
  auto probe_from_rt = [&](const lang::ResolvedType& rt) -> const lang::DataType* {
    if (rt.type_name.empty()) return nullptr;
    std::string_view tn = rt.type_name;
    root_probe.kind = lang::BaseTypeKind::kNamed;
    if (const size_t sep = tn.find("::"); sep != std::string_view::npos) {
      root_probe.package_name = std::string(tn.substr(0u, sep));
      root_probe.type_name = std::string(tn.substr(sep + 2u));
    } else {
      root_probe.package_name.clear();
      root_probe.type_name = std::string(tn);
    }
    return &root_probe;
  };
  if (base_e != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&base_e->node); id != nullptr) {
      const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
      if (unqual && fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          if (const auto sit = fb->slot_ast_types.find(lit->second); sit != fb->slot_ast_types.end())
            root_dt = sit->second;
          if (root_dt == nullptr)
            if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end())
              root_dt = probe_from_rt(tit->second);
        } else if (const auto stit = fb->static_types.find(id->name);
                   stit != fb->static_types.end()) {
          root_dt = probe_from_rt(stit->second);
        }
      }
      if (root_dt == nullptr && unqual && current_class_.IsValid())
        root_dt = ResolveClassFieldAstType(current_class_, id->name);
      if (root_dt == nullptr && unqual && sidx.has_value() && *sidx < scopes_.size()) {
        if (const auto sid = scopes_[*sidx].FindDirectSignal(id->name); sid.has_value())
          root_dt = ResolveSignalAstType(*sid);
        if (root_dt == nullptr && scopes_[*sidx].elab != nullptr &&
            scopes_[*sidx].elab->decl != nullptr) {
          for (const lang::ModuleItem& it : scopes_[*sidx].elab->decl->items)
            if (const auto* vd = std::get_if<lang::VarDecl>(&it.node);
                vd != nullptr && vd->name == id->name) {
              root_dt = &vd->type;
              break;
            }
        }
        if (root_dt != nullptr) cur_cls = ClassId::Invalid(), cur_pkg.clear();
      }
      if (root_dt == nullptr && !HasInnerNonPackageBinding(*id, sidx, fb)) {
        if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base_e->loc);
            psid.has_value()) {
          if (const auto pit = pkg_var_ast_types_.find(psid->raw); pit != pkg_var_ast_types_.end())
            root_dt = pit->second.first, cur_pkg = pit->second.second, eff_sidx = std::nullopt,
            cur_cls = ClassId::Invalid();
        } else if (const auto paid = LookupPackageArray(*id, sidx, fb); paid.has_value()) {
          if (const auto pit = pkg_array_ast_types_.find(paid->raw);
              pit != pkg_array_ast_types_.end())
            root_dt = pit->second.first, cur_pkg = pit->second.second, eff_sidx = std::nullopt,
            cur_cls = ClassId::Invalid();
        }
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base_e->node);
               mem != nullptr && mem->base != nullptr) {
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
        root_dt = ResolveClassFieldAstType(cdef->id, mem->member), cur_cls = cdef->id;
        if (root_dt != nullptr && cdef->id.Index() < class_pkg_by_id_.size() &&
            !class_pkg_by_id_[cdef->id.Index()].empty())
          cur_pkg = class_pkg_by_id_[cdef->id.Index()], eff_sidx = std::nullopt;
      }
      if (root_dt == nullptr) {
        const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb);
        if (b.signal.has_value()) root_dt = ResolveSignalAstType(*b.signal);
        if (root_dt == nullptr && b.type != nullptr) root_dt = probe_from_rt(*b.type);
        if (root_dt != nullptr) cur_cls = ClassId::Invalid(), cur_pkg.clear();
      }
    }
  }

  const lang::DataType* cur_dt = root_dt;
  const LocalFrameBuilder* hop_fb = fb;
  for (std::string_view fname : field_names) {
    cur_dt = ChaseTypedefAstWithBlocks(cur_dt, cur_pkg, eff_sidx, hop_fb, &cur_cls);
    hop_fb = nullptr;
    if (cur_dt == nullptr || cur_dt->struct_fields.empty()) {
      cur_dt = nullptr;
      break;
    }
    const lang::DataType* next_dt = nullptr;
    for (const lang::StructFieldDecl& af : cur_dt->struct_fields) {
      if (af.name == fname && af.type != nullptr) {
        next_dt = af.type.get();
        break;
      }
    }
    cur_dt = next_dt;
  }
  if (cur_dt != nullptr) {
    cur_dt = ChaseTypedefAstWithBlocks(cur_dt, cur_pkg, eff_sidx, hop_fb, &cur_cls);
    if (cur_dt == &root_probe) cur_dt = nullptr;
  }

  lang::ResolvedType sub_rt;
  sub_rt.width = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : lf.width;
  sub_rt.is_signed = lf.is_signed, sub_rt.four_state = lf.four_state;
  sub_rt.is_packed = lf.is_packed, sub_rt.struct_fields = lf.sub_fields;
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, cur_pkg);
  const ScopedClassCtx cls_guard(current_class_, cur_cls);
  CollectStructHandleOffsets(cur_dt, sub_rt, eff_sidx, {}, offs);
  AlignStructHandleKinds(sub_rt.struct_fields, offs, kinds);
}

}  // namespace svpp::frontend::detail
