/// @file lower_expr_width.cpp
/// @brief Packed bit/part-select lowering, real-operand classification, `inside`
///        expression lowering, and canonical type-name string literals.

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

struct PackedBounds {
  int32_t lsb = 0;
  bool descending = true;
};

bool IsDynHvlKind(ir::HvlKind hk) noexcept {
  return hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kQueue ||
         hk == ir::HvlKind::kAssocArray;
}

size_t AggregateUnpackedRank(const lang::AggregateConstValue* agg) noexcept {
  size_t rank = 0u;
  const lang::AggregateConstValue* cur = agg;
  while (cur != nullptr && (cur->IsArray() || cur->IsAssoc())) {
    ++rank;
    if (const auto* arr = cur->AsArray()) {
      cur = arr->elements.empty() ? nullptr : &arr->elements.front();
    } else if (const auto* assoc = cur->AsAssoc()) {
      cur = assoc->entries.empty() ? nullptr : &assoc->entries.begin()->second;
    }
  }
  return rank;
}

PackedBounds BoundsFromResolvedType(const lang::ResolvedType& rt, size_t packed_peeled = 0u) {
  if (packed_peeled == 0u) {
    if (rt.packed_dims.size() == 1u) {
      return PackedBounds{.lsb = rt.packed_dims[0].second,
                          .descending = (rt.packed_dims[0].first >= rt.packed_dims[0].second)};
    }
    return PackedBounds{.lsb = rt.lsb, .descending = (rt.msb >= rt.lsb)};
  }
  if (packed_peeled + 1u == rt.packed_dims.size()) {
    const auto [hi, lo] = rt.packed_dims[packed_peeled];
    return PackedBounds{.lsb = lo, .descending = (hi >= lo)};
  }
  return PackedBounds{};
}

const lang::ResolvedStructField* WalkStructMemberFields(
    const lang::ResolvedType& root_rt, const std::vector<std::string_view>& rev_fields) {
  const std::vector<lang::ResolvedStructField>* cur = &root_rt.struct_fields;
  const lang::ResolvedStructField* leaf = nullptr;
  for (auto it = rev_fields.rbegin(); it != rev_fields.rend(); ++it) {
    leaf = nullptr;
    for (const lang::ResolvedStructField& sf : *cur) {
      if (sf.name == *it) {
        leaf = &sf;
        cur = &sf.sub_fields;
        break;
      }
    }
    if (leaf == nullptr) {
      return nullptr;
    }
  }
  return leaf;
}

ir::IrExprPtr MakeConstI32(int64_t val, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromI64(32, val, true)},
      .loc = loc,
  });
}

}  // namespace

// IEEE 1800-2023 §6.12. Width alone cannot distinguish a real from a packed 64-bit value.
bool Lowerer::IsRealOperand(const ir::IrExpr& expr, const LocalFrameBuilder* fb) const {
  if (const auto* c = std::get_if<ir::ConstExpr>(&expr.node)) {
    return c->is_real;
  }
  if (const auto* sig = std::get_if<ir::SignalReadExpr>(&expr.node)) {
    return sig->signal.IsValid() && sig->signal.Index() < design_.signals.size() &&
           design_.signals[sig->signal.Index()].is_real;
  }
  if (const auto* read = std::get_if<ir::ArrayReadExpr>(&expr.node);
      read != nullptr && !read->indices.empty() && read->array.IsValid() &&
      read->array.Index() < design_.arrays.size()) {
    const auto& arr = design_.arrays[read->array.Index()];
    if (!arr.scope.IsValid() || arr.scope.Index() >= scopes_.size()) {
      return false;
    }
    const auto& types = scopes_[arr.scope.Index()].array_elem_types;
    const auto elem = types.find(arr.name);
    return elem != types.end() && elem->second.kind == lang::BaseTypeKind::kReal;
  }
  if (const auto* local = std::get_if<ir::LocalReadExpr>(&expr.node)) {
    return fb != nullptr && fb->slots != nullptr && local->slot < fb->slots->size() &&
           (*fb->slots)[local->slot].is_real;
  }
  if (const auto* slice = std::get_if<ir::SliceIrExpr>(&expr.node)) {
    return slice->is_real;
  }
  if (const auto* elem = std::get_if<ir::HvlIndexReadIrExpr>(&expr.node)) {
    return elem->elem_is_real;
  }
  if (const auto* cast = std::get_if<ir::CastIrExpr>(&expr.node)) {
    return cast->to_real;
  }
  if (const auto* call = std::get_if<ir::FuncCallIrExpr>(&expr.node)) {
    return call->subprogram_id < design_.subprograms.size() &&
           design_.subprograms[call->subprogram_id].return_is_real;
  }
  if (const auto* sys = std::get_if<ir::SysFuncIrExpr>(&expr.node)) {
    using Kind = ir::SysFuncKind;
    return sys->kind == Kind::kRealtime || sys->kind == Kind::kItor ||
           sys->kind == Kind::kBitsToReal || sys->kind == Kind::kBitsToShortReal ||
           (sys->kind >= Kind::kSin && sys->kind <= Kind::kHypot);
  }
  if (const auto* op = std::get_if<ir::UnaryIrExpr>(&expr.node)) {
    return (op->op == ir::IrUnaryOp::kPlus || op->op == ir::IrUnaryOp::kMinus) &&
           op->operand != nullptr && IsRealOperand(*op->operand, fb);
  }
  if (const auto* op = std::get_if<ir::BinaryIrExpr>(&expr.node)) {
    using Op = ir::IrBinaryOp;
    const bool arithmetic = op->op == Op::kAdd || op->op == Op::kSub || op->op == Op::kMul ||
                            op->op == Op::kDiv || op->op == Op::kPow;
    return arithmetic && ((op->lhs != nullptr && IsRealOperand(*op->lhs, fb)) ||
                          (op->rhs != nullptr && IsRealOperand(*op->rhs, fb)));
  }
  if (const auto* op = std::get_if<ir::TernaryIrExpr>(&expr.node)) {
    return (op->then_expr != nullptr && IsRealOperand(*op->then_expr, fb)) ||
           (op->else_expr != nullptr && IsRealOperand(*op->else_expr, fb));
  }
  return false;
}

std::pair<int32_t, bool> Lowerer::ResolvePackedBounds(const lang::Expr& base,
                                                      std::optional<size_t> sidx,
                                                      const LocalFrameBuilder* fb,
                                                      const std::string& pkg_ctx) const {
  auto lookup_pkg_bounds = [&](const std::string& pname,
                               const std::string& name) -> std::optional<PackedBounds> {
    if (pname == "$unit") {
      if (elab_.unit_scope != nullptr) {
        if (const auto pit = elab_.unit_scope->param_types.find(name);
            pit != elab_.unit_scope->param_types.end()) {
          return BoundsFromResolvedType(pit->second);
        }
      }
      if (const auto sit = pkg_signals_.find("$unit"); sit != pkg_signals_.end()) {
        if (const auto it = sit->second.find(name);
            it != sit->second.end() && it->second.IsValid()) {
          const ir::SimSignal& meta = design_.signals[it->second.Index()];
          return PackedBounds{.lsb = meta.lsb, .descending = (meta.msb >= meta.lsb)};
        }
      }
      return std::nullopt;
    }
    if (const auto ptit = elab_.package_param_types.find(pname);
        ptit != elab_.package_param_types.end()) {
      if (const auto it = ptit->second.find(name); it != ptit->second.end()) {
        return BoundsFromResolvedType(it->second);
      }
    }
    if (const auto sit = pkg_signals_.find(pname); sit != pkg_signals_.end()) {
      if (const auto it = sit->second.find(name); it != sit->second.end() && it->second.IsValid()) {
        const ir::SimSignal& meta = design_.signals[it->second.Index()];
        return PackedBounds{.lsb = meta.lsb, .descending = (meta.msb >= meta.lsb)};
      }
    }
    return std::nullopt;
  };

  if (const auto* bid = std::get_if<lang::IdentExpr>(&base.node); bid != nullptr) {
    if (!bid->package_scope.empty()) {
      if (const auto pb = lookup_pkg_bounds(bid->package_scope, bid->name); pb.has_value()) {
        return {pb->lsb, pb->descending};
      }
      return {0, true};
    }
    if (bid->scope_chain.empty()) {
      if (fb != nullptr && fb->slot_by_name.contains(bid->name)) {
        if (const auto tit = fb->type_by_name.find(bid->name); tit != fb->type_by_name.end()) {
          const PackedBounds pb = BoundsFromResolvedType(tit->second);
          return {pb.lsb, pb.descending};
        }
        return {0, true};
      }
      if (fb != nullptr && fb->static_signals.contains(bid->name)) {
        if (const auto stit = fb->static_types.find(bid->name); stit != fb->static_types.end()) {
          const PackedBounds pb = BoundsFromResolvedType(stit->second);
          return {pb.lsb, pb.descending};
        }
        const ir::SimSignal& meta = design_.signals[fb->static_signals.at(bid->name).Index()];
        return {meta.lsb, meta.msb >= meta.lsb};
      }
      if (!pkg_ctx.empty()) {
        if (const auto pb = lookup_pkg_bounds(pkg_ctx, bid->name); pb.has_value()) {
          return {pb->lsb, pb->descending};
        }
        if (const auto pit = elab_.packages.find(pkg_ctx);
            pit != elab_.packages.end() && pit->second != nullptr) {
          for (const lang::ModuleItem& item : pit->second->items) {
            if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == bid->name)) {
              if (const auto pb = lookup_pkg_bounds(imp->package_name, bid->name); pb.has_value()) {
                return {pb->lsb, pb->descending};
              }
            }
          }
        }
      }
      if (sidx.has_value() && *sidx < scopes_.size()) {
        if (const auto sig = LookupScopeSignal(*sidx, bid->name); sig.has_value()) {
          const ir::SimSignal& meta = design_.signals[sig->Index()];
          return {meta.lsb, meta.msb >= meta.lsb};
        }
        if (active_gen_ctx_ != nullptr) {
          if (const auto gpit = active_gen_ctx_->param_types.find(bid->name);
              gpit != active_gen_ctx_->param_types.end()) {
            const PackedBounds pb = BoundsFromResolvedType(gpit->second);
            return {pb.lsb, pb.descending};
          }
        }
        if (scopes_[*sidx].elab != nullptr) {
          if (const auto* pt = scopes_[*sidx].elab->FindParamType(bid->name); pt != nullptr) {
            const PackedBounds pb = BoundsFromResolvedType(*pt);
            return {pb.lsb, pb.descending};
          }
          if (scopes_[*sidx].elab->decl != nullptr) {
            for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
              if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                  imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == bid->name)) {
                if (const auto pb = lookup_pkg_bounds(imp->package_name, bid->name);
                    pb.has_value()) {
                  return {pb->lsb, pb->descending};
                }
              }
            }
          }
        }
      }
      if (const auto pb = lookup_pkg_bounds("$unit", bid->name); pb.has_value()) {
        return {pb->lsb, pb->descending};
      }
      for (const lang::ImportDecl& imp : elab_.unit_imports) {
        if (imp.symbol_name == "*" || imp.symbol_name == bid->name) {
          if (const auto pb = lookup_pkg_bounds(imp.package_name, bid->name); pb.has_value()) {
            return {pb->lsb, pb->descending};
          }
        }
      }
    }
    return {0, true};
  }

  if (const auto* mem = std::get_if<lang::MemberExpr>(&base.node); mem != nullptr) {
    if (const auto chain = TryResolveStructMemberChain(base, sidx, fb);
        chain.has_value() && chain->leaf_field != nullptr) {
      if (chain->leaf_field->packed_dims.size() == 1u) {
        const auto [hi, lo] = chain->leaf_field->packed_dims[0];
        return {lo, hi >= lo};
      }
      return {0, true};
    }
    std::vector<std::string_view> fields;
    const lang::Expr* cur = &base;
    while (cur != nullptr) {
      const auto* cm = std::get_if<lang::MemberExpr>(&cur->node);
      if (cm == nullptr) {
        break;
      }
      fields.push_back(cm->member);
      cur = cm->base.get();
    }
    if (cur != nullptr) {
      if (const auto* rid = std::get_if<lang::IdentExpr>(&cur->node); rid != nullptr) {
        const lang::ResolvedType* root_rt = nullptr;
        if (!rid->package_scope.empty()) {
          if (rid->package_scope == "$unit" && elab_.unit_scope != nullptr) {
            if (const auto it = elab_.unit_scope->param_types.find(rid->name);
                it != elab_.unit_scope->param_types.end()) {
              root_rt = &it->second;
            }
          } else if (const auto ptit = elab_.package_param_types.find(rid->package_scope);
                     ptit != elab_.package_param_types.end()) {
            if (const auto it = ptit->second.find(rid->name); it != ptit->second.end()) {
              root_rt = &it->second;
            }
          }
        } else if (active_gen_ctx_ != nullptr && active_gen_ctx_->param_types.contains(rid->name)) {
          root_rt = &active_gen_ctx_->param_types.at(rid->name);
        } else if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr) {
          root_rt = scopes_[*sidx].elab->FindParamType(rid->name);
        }
        if (root_rt != nullptr && !root_rt->struct_fields.empty()) {
          if (const auto* leaf = WalkStructMemberFields(*root_rt, fields);
              leaf != nullptr && leaf->packed_dims.size() == 1u) {
            const auto [hi, lo] = leaf->packed_dims[0];
            return {lo, hi >= lo};
          }
        }
      }
    }
    if (sidx.has_value() && *sidx < scopes_.size() && mem->base != nullptr) {
      if (const auto ts = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
          ts.has_value() && *ts < scopes_.size()) {
        if (const auto sig = LookupScopeSignal(*ts, mem->member); sig.has_value()) {
          const ir::SimSignal& meta = design_.signals[sig->Index()];
          return {meta.lsb, meta.msb >= meta.lsb};
        }
      }
    }
    return {0, true};
  }

  if (std::holds_alternative<lang::IndexExpr>(base.node)) {
    size_t index_depth = 0u;
    const lang::Expr* cur = &base;
    while (cur != nullptr) {
      const auto* cix = std::get_if<lang::IndexExpr>(&cur->node);
      if (cix == nullptr) {
        break;
      }
      ++index_depth;
      cur = cix->base.get();
    }
    if (cur == nullptr) {
      return {0, true};
    }
    const auto* rid = std::get_if<lang::IdentExpr>(&cur->node);
    if (rid == nullptr) {
      return {0, true};
    }
    auto apply_indexed = [&](const lang::ResolvedType& rt,
                             size_t unpacked_rank) -> std::pair<int32_t, bool> {
      if (index_depth < unpacked_rank) {
        return {0, true};
      }
      const PackedBounds pb = BoundsFromResolvedType(rt, index_depth - unpacked_rank);
      return {pb.lsb, pb.descending};
    };
    if (rid->package_scope.empty() && rid->scope_chain.empty()) {
      if (fb != nullptr && fb->slot_by_name.contains(rid->name)) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[fb->slot_by_name.at(rid->name)];
        size_t urank = (lm.fixed_array_size > 0u || IsDynHvlKind(lm.hvl_kind)) ? 1u : 0u;
        if (IsDynHvlKind(lm.hvl_elem_kind)) {
          ++urank;
        }
        if (const auto tit = fb->type_by_name.find(rid->name); tit != fb->type_by_name.end()) {
          return apply_indexed(tit->second, urank);
        }
        return {0, true};
      }
      if (fb != nullptr && fb->static_arrays.contains(rid->name)) {
        const size_t urank = design_.arrays[fb->static_arrays.at(rid->name).Index()].dims.size();
        if (const auto stit = fb->static_types.find(rid->name); stit != fb->static_types.end()) {
          return apply_indexed(stit->second, urank);
        }
        return {0, true};
      }
      if (sidx.has_value() && *sidx < scopes_.size()) {
        if (const auto aid = LookupScopeArray(*sidx, rid->name); aid.has_value()) {
          const size_t urank = design_.arrays[aid->Index()].dims.size();
          if (const auto etit = scopes_[*sidx].array_elem_types.find(rid->name);
              etit != scopes_[*sidx].array_elem_types.end()) {
            return apply_indexed(etit->second, urank);
          }
          return {0, true};
        }
        if (const auto sig = LookupScopeSignal(*sidx, rid->name); sig.has_value()) {
          const ir::SimSignal& s = design_.signals[sig->Index()];
          size_t urank = (s.fixed_array_size > 0u || IsDynHvlKind(s.hvl_kind)) ? 1u : 0u;
          if (IsDynHvlKind(s.hvl_elem_kind)) {
            ++urank;
          }
          if (const auto stit = scopes_[*sidx].signal_types.find(rid->name);
              stit != scopes_[*sidx].signal_types.end()) {
            return apply_indexed(stit->second, urank);
          }
          return {0, true};
        }
        if (active_gen_ctx_ != nullptr) {
          if (const auto gpit = active_gen_ctx_->param_types.find(rid->name);
              gpit != active_gen_ctx_->param_types.end()) {
            size_t urank = 0u;
            if (const auto ag = active_gen_ctx_->aggregate_params.find(rid->name);
                ag != active_gen_ctx_->aggregate_params.end() && ag->second != nullptr) {
              urank = AggregateUnpackedRank(ag->second.get());
            } else if (active_gen_ctx_->array_params.contains(rid->name)) {
              urank = 1u;
            }
            return apply_indexed(gpit->second, urank);
          }
        }
        if (scopes_[*sidx].elab != nullptr) {
          if (const auto* pt = scopes_[*sidx].elab->FindParamType(rid->name); pt != nullptr) {
            size_t urank = 0u;
            if (const auto* ag = scopes_[*sidx].elab->FindAggregateParam(rid->name);
                ag != nullptr && *ag != nullptr) {
              urank = AggregateUnpackedRank(ag->get());
            } else if (scopes_[*sidx].elab->FindArrayParam(rid->name) != nullptr) {
              urank = 1u;
            }
            return apply_indexed(*pt, urank);
          }
        }
      }
    } else if (!rid->package_scope.empty()) {
      if (const auto ptit = elab_.package_param_types.find(rid->package_scope);
          ptit != elab_.package_param_types.end()) {
        if (const auto it = ptit->second.find(rid->name); it != ptit->second.end()) {
          size_t urank = 0u;
          if (const auto agit = elab_.package_aggregate_params.find(rid->package_scope);
              agit != elab_.package_aggregate_params.end()) {
            if (const auto ait = agit->second.find(rid->name);
                ait != agit->second.end() && ait->second != nullptr) {
              urank = AggregateUnpackedRank(ait->second.get());
            }
          }
          return apply_indexed(it->second, urank);
        }
      }
    }
  }

  return {0, true};
}

Result<ir::IrExprPtr> Lowerer::LowerPackedBitSelect(const lang::IndexExpr& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  const auto [base_lsb, base_descending] = ResolvePackedBounds(*node.base, sidx, fb, pkg_ctx);

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr b_e, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr i_e, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
  if (IsRealOperand(*b_e, fb)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", loc));
  }
  if (IsRealOperand(*i_e, fb)) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration, "real index is illegal in a packed select", node.index->loc));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(b_e),
                              .lsb_expr = std::move(i_e),
                              .width = 1,
                              .result_signed = false,
                              .base_lsb = base_lsb,
                              .base_descending = base_descending,
                              .raw_zero_based = false,
                              .index_offset = 0},
      .loc = loc,
  });
}

// IEEE 1800-2023 §7.4.3. Read and write selects require a positive constant
// width. The IR uses a signed offset to account for part-select direction.
Result<uint32_t> Lowerer::IndexedPartWidth(const lang::Expr& width, size_t sidx,
                                           const LocalFrameBuilder* fb) const {
  SVPP_ASSIGN_OR_RETURN(const int64_t value, EvalStaticI64(width, sidx, fb));
  if (value <= 0 || !std::in_range<int32_t>(value)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    "indexed part-select width must be positive and fit in 31 bits", width.loc));
  }
  return static_cast<uint32_t>(value);
}

Result<ir::IrExprPtr> Lowerer::LowerPackedSliceExpr(const lang::SliceExpr& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  const auto [base_lsb, base_descending] = ResolvePackedBounds(*node.base, sidx, fb, pkg_ctx);
  const PackedBounds bounds{.lsb = base_lsb, .descending = base_descending};
  const size_t eval_sidx = sidx.value_or(scopes_.size());

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr b_e, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
  if (IsRealOperand(*b_e, fb)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", loc));
  }
  if (node.kind == lang::SliceKind::kConstRange) {
    bool base_is_queue = false;
    if (const auto* id = std::get_if<lang::IdentExpr>(&node.base->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          const ir::HvlKind hk = (*fb->slots)[lit->second].hvl_kind;
          base_is_queue = (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray);
        }
      }
      if (!base_is_queue && current_class_.IsValid()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
          const ir::HvlKind hk = cdef.fields[fit->second].hvl_kind;
          base_is_queue = (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray);
        }
      }
      if (!base_is_queue && sidx.has_value()) {
        if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
          const ir::HvlKind hk = design_.signals[sig->Index()].hvl_kind;
          base_is_queue = (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray);
        }
      }
    }
    std::optional<int64_t> hi_res;
    std::optional<int64_t> lo_res;
    if (!base_is_queue) {
      if (auto hr = EvalStaticI64(*node.lhs, eval_sidx, fb); hr.has_value()) {
        hi_res = *hr;
      }
      if (auto lr = EvalStaticI64(*node.rhs, eval_sidx, fb); lr.has_value()) {
        lo_res = *lr;
      }
    }
    if (base_is_queue || !hi_res.has_value() || !lo_res.has_value()) {
      // Reject non-constant `[i:j]` range slices on packed integral vectors (IEEE 1800 §11.5.1),
      // while preserving dynamic slicing on queues, dynamic arrays, strings, and class fields.
      auto is_packed_integral_base = [&](const ir::IrExpr& e) -> bool {
        if (const auto* sr = std::get_if<ir::SignalReadExpr>(&e.node); sr != nullptr) {
          return sr->signal.IsValid() && sr->signal.Index() < design_.signals.size() &&
                 design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kNone;
        }
        if (const auto* lr = std::get_if<ir::LocalReadExpr>(&e.node); lr != nullptr) {
          return fb != nullptr && fb->slots != nullptr && lr->slot < fb->slots->size() &&
                 (*fb->slots)[lr->slot].hvl_kind == ir::HvlKind::kNone;
        }
        if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e.node); ar != nullptr) {
          return ar->array.IsValid() && ar->array.Index() < design_.arrays.size() &&
                 design_.arrays[ar->array.Index()].hvl_elem_kind == ir::HvlKind::kNone;
        }
        if (const auto* ce = std::get_if<ir::CastIrExpr>(&e.node); ce != nullptr) {
          return !ce->to_string;
        }
        return std::holds_alternative<ir::ConstExpr>(e.node) ||
               std::holds_alternative<ir::SliceIrExpr>(e.node) ||
               std::holds_alternative<ir::ConcatIrExpr>(e.node) ||
               std::holds_alternative<ir::ReplicateIrExpr>(e.node) ||
               std::holds_alternative<ir::UnaryIrExpr>(e.node) ||
               std::holds_alternative<ir::BinaryIrExpr>(e.node);
      };
      // IEEE 1800-2023 §7.10.1: Queue/dynarray slice `q[lo:hi]` (constant or dynamic bounds).
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lo_e, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr hi_e, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
      if (!base_is_queue && (IsRealOperand(*lo_e, fb) || IsRealOperand(*hi_e, fb))) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "real index is illegal in a packed select", loc));
      }
      if (!base_is_queue && is_packed_integral_base(*b_e)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            "packed part-select range bounds must be constant expressions (use +: or -: for "
            "indexed part-selects)",
            loc));
      }
      std::vector<ir::IrExprPtr> slice_args;
      slice_args.push_back(std::move(lo_e));
      slice_args.push_back(std::move(hi_e));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlMethodCallIrExpr{.receiver = std::move(b_e),
                                          .method = "__slice",
                                          .args = std::move(slice_args),
                                          .arg_lvals = {}},
          .loc = loc,
      });
    }
    const int64_t hi = *hi_res;
    const int64_t lo = *lo_res;
    const auto w = static_cast<uint32_t>(std::abs(hi - lo) + 1);
    // Normalize constant slice to signed 0-based physical LSB so partial negative OOB (e.g.
    // `v[1:-2]`) and non-zero/ascending ranges (`[7:4]`, `[0:7]`) produce exact IEEE X padding.
    const int64_t phys_lsb = bounds.descending
                                 ? (std::min(hi, lo) - static_cast<int64_t>(bounds.lsb))
                                 : (static_cast<int64_t>(bounds.lsb) - std::max(hi, lo));
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(b_e),
                                .lsb_expr = MakeConstI32(phys_lsb, loc),
                                .width = w,
                                .result_signed = false,
                                .base_lsb = bounds.lsb,
                                .base_descending = bounds.descending,
                                .raw_zero_based = true,
                                .index_offset = 0},
        .loc = loc,
    });
  }

  SVPP_ASSIGN_OR_RETURN(const uint32_t w, IndexedPartWidth(*node.rhs, eval_sidx, fb));
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_idx, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
  if (IsRealOperand(*base_idx, fb)) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "real index is illegal in a packed select", node.lhs->loc));
  }
  // Compute signed `index_offset` so `v[1 -: 4]` never wraps through unsigned subtraction:
  // - descending `+:` -> phys = raw - base_lsb             (offset = 0)
  // - descending `-:` -> phys = (raw - (w - 1)) - base_lsb (offset = -(w - 1))
  // - ascending  `+:` -> phys = base_lsb - (raw + (w - 1)) (offset = +(w - 1))
  // - ascending  `-:` -> phys = base_lsb - raw             (offset = 0)
  int32_t idx_off = 0;
  if (bounds.descending && node.kind == lang::SliceKind::kIndexedMinus) {
    idx_off = -static_cast<int32_t>(w - 1u);
  } else if (!bounds.descending && node.kind == lang::SliceKind::kIndexedPlus) {
    idx_off = static_cast<int32_t>(w - 1u);
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(b_e),
                              .lsb_expr = std::move(base_idx),
                              .width = w,
                              .result_signed = false,
                              .base_lsb = bounds.lsb,
                              .base_descending = bounds.descending,
                              .raw_zero_based = false,
                              .index_offset = idx_off},
      .loc = loc,
  });
}

Result<ir::IrExprPtr> Lowerer::LowerInsideExpr(const lang::InsideExpr& node,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  ir::InsideIrExpr ie;
  if (node.value != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ie.value, LowerExpr(*node.value, sidx, fb, nullptr, pkg_ctx));
  }
  for (const lang::InsideRange& r : node.ranges) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lo, LowerExpr(*r.low, sidx, fb, nullptr, pkg_ctx));
    ir::IrExprPtr hi;
    if (r.high != nullptr) {
      SVPP_ASSIGN_OR_RETURN(hi, LowerExpr(*r.high, sidx, fb, nullptr, pkg_ctx));
    }
    ie.ranges.push_back(ir::InsideIrRange{
        .low = std::move(lo),
        .high = std::move(hi),
        .is_tol_plus_minus = r.high != nullptr && r.is_tol_plus_minus,
        .is_tol_plus_pct = r.high != nullptr && r.is_tol_plus_pct,
    });
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(ie), .loc = loc});
}

Result<ir::IrExprPtr> Lowerer::LowerStringLiteralExpr(const lang::StringLiteralExpr& node,
                                                      std::optional<size_t> sidx,
                                                      SourceLoc loc) const {
  std::string val = node.value;
  if (val.starts_with("__svpp_type__:")) {
    const std::string tname = val.substr(14u);
    if (sidx.has_value()) {
      if (const auto* td = scopes_[*sidx].elab->FindTypedef(tname); td != nullptr) {
        const lang::ResolvedType& rt = *td;
        std::string canon;
        switch (rt.kind) {
          case lang::BaseTypeKind::kLogic:
            canon = "logic";
            break;
          case lang::BaseTypeKind::kBit:
            canon = "bit";
            break;
          case lang::BaseTypeKind::kInt:
            canon = "int";
            break;
          case lang::BaseTypeKind::kReal:
            canon = "real";
            break;
          case lang::BaseTypeKind::kString:
            canon = "string";
            break;
          default:
            canon = rt.type_name.empty() ? tname : rt.type_name;
            break;
        }
        if (rt.kind == lang::BaseTypeKind::kLogic || rt.kind == lang::BaseTypeKind::kBit) {
          if (rt.width > 1u || rt.msb != 0 || rt.lsb != 0) {
            canon += fmt::format("[{}:{}]", rt.msb, rt.lsb);
          }
        }
        val = "__svpp_type__:" + canon;
      }
    }
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(val)}, .loc = loc});
}

}  // namespace svpp::frontend::detail
