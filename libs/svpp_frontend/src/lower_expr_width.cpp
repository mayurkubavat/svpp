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

Result<ir::IrExprPtr> Lowerer::LowerPackedBitSelect(const lang::IndexExpr& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  PackedBounds bounds;
  if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
    if (fb != nullptr && fb->slot_by_name.contains(bid->name)) {
      // Local automatic variable shadows any module-level signal with non-zero/ascending bounds.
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

Result<ir::IrExprPtr> Lowerer::LowerPackedSliceExpr(const lang::SliceExpr& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  PackedBounds bounds;
  if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
    if (fb != nullptr && fb->slot_by_name.contains(bid->name)) {
      // Local automatic variable shadows any module-level signal with non-zero/ascending bounds.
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
      // IEEE 1800-2023 §7.10.1: Queue/dynarray slice `q[lo:hi]` (constant or dynamic bounds).
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lo_e, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr hi_e, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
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

  SVPP_ASSIGN_OR_RETURN(const int64_t w_i64, EvalStaticI64(*node.rhs, sidx.value_or(0)));
  const auto w = static_cast<uint32_t>(std::max<int64_t>(1, w_i64));
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_idx, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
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
