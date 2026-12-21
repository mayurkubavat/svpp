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

Result<ir::IrExprPtr> Lowerer::LowerPackedBitSelect(const lang::IndexExpr& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  PackedBounds bounds;
  if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
    if (fb != nullptr && fb->slot_by_name.contains(bid->name)) {
      // Local automatic variable shadows any module-level signal; recover its own packed bounds.
      if (const auto tit = fb->type_by_name.find(bid->name); tit != fb->type_by_name.end()) {
        bounds.lsb = tit->second.lsb;
        bounds.descending = (tit->second.msb >= tit->second.lsb);
      }
    } else if (fb != nullptr && fb->static_signals.contains(bid->name)) {
      const ir::SimSignal& meta = design_.signals[fb->static_signals.at(bid->name).Index()];
      bounds.lsb = meta.lsb;
      bounds.descending = (meta.msb >= meta.lsb);
    } else if (sidx.has_value()) {
      if (const auto sig = LookupScopeSignal(*sidx, bid->name); sig.has_value()) {
        const ir::SimSignal& meta = design_.signals[sig->Index()];
        bounds.lsb = meta.lsb;
        bounds.descending = (meta.msb >= meta.lsb);
      }
    }
  } else if (sidx.has_value()) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&node.base->node); mem != nullptr) {
      if (const auto* root = std::get_if<lang::IdentExpr>(&mem->base->node); root != nullptr) {
        if (const auto cit = scopes_[*sidx].child_scopes.find(root->name);
            cit != scopes_[*sidx].child_scopes.end()) {
          const ScopeContext& cctx = scopes_[cit->second];
          if (const auto sit = cctx.signals.find(mem->member); sit != cctx.signals.end()) {
            const ir::SimSignal& meta = design_.signals[sit->second.Index()];
            bounds.lsb = meta.lsb;
            bounds.descending = (meta.msb >= meta.lsb);
          }
        }
      }
    }
  }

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
                              .base_lsb = bounds.lsb,
                              .base_descending = bounds.descending,
                              .raw_zero_based = false,
                              .index_offset = 0},
      .loc = loc,
  });
}

// IEEE 1800-2023 §7.4.3. Read and write selects require a positive constant
// width. The IR uses a signed offset to account for part-select direction.
Result<uint32_t> Lowerer::IndexedPartWidth(const lang::Expr& width, size_t sidx) const {
  SVPP_ASSIGN_OR_RETURN(const int64_t value, EvalStaticI64(width, sidx));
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
  PackedBounds bounds;
  if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
    if (fb != nullptr && fb->slot_by_name.contains(bid->name)) {
      // Local automatic variable shadows any module-level signal; recover its own packed bounds.
      if (const auto tit = fb->type_by_name.find(bid->name); tit != fb->type_by_name.end()) {
        bounds.lsb = tit->second.lsb;
        bounds.descending = (tit->second.msb >= tit->second.lsb);
      }
    } else if (fb != nullptr && fb->static_signals.contains(bid->name)) {
      const ir::SimSignal& meta = design_.signals[fb->static_signals.at(bid->name).Index()];
      bounds.lsb = meta.lsb;
      bounds.descending = (meta.msb >= meta.lsb);
    } else if (sidx.has_value()) {
      if (const auto sig = LookupScopeSignal(*sidx, bid->name); sig.has_value()) {
        const ir::SimSignal& meta = design_.signals[sig->Index()];
        bounds.lsb = meta.lsb;
        bounds.descending = (meta.msb >= meta.lsb);
      }
    }
  } else if (sidx.has_value()) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&node.base->node); mem != nullptr) {
      if (const auto* root = std::get_if<lang::IdentExpr>(&mem->base->node); root != nullptr) {
        if (const auto cit = scopes_[*sidx].child_scopes.find(root->name);
            cit != scopes_[*sidx].child_scopes.end()) {
          const ScopeContext& cctx = scopes_[cit->second];
          if (const auto sit = cctx.signals.find(mem->member); sit != cctx.signals.end()) {
            const ir::SimSignal& meta = design_.signals[sit->second.Index()];
            bounds.lsb = meta.lsb;
            bounds.descending = (meta.msb >= meta.lsb);
          }
        }
      }
    }
  }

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
      if (auto hr = EvalStaticI64(*node.lhs, sidx.value_or(0)); hr.has_value()) {
        hi_res = *hr;
      }
      if (auto lr = EvalStaticI64(*node.rhs, sidx.value_or(0)); lr.has_value()) {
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

  SVPP_ASSIGN_OR_RETURN(const uint32_t w, IndexedPartWidth(*node.rhs, sidx.value_or(0)));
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
    ie.ranges.push_back(ir::InsideIrRange{.low = std::move(lo), .high = std::move(hi)});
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
      if (const auto tit = scopes_[*sidx].elab->typedefs.find(tname);
          tit != scopes_[*sidx].elab->typedefs.end()) {
        const lang::ResolvedType& rt = tit->second;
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
