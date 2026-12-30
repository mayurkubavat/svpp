/**
 * @file lower_net_inout.cpp
 * @brief Backing-net allocation, procedural net-write validation, and hierarchical `inout` slice
 * resolution.
 */
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::SimGateKind ConvertGateKind(lang::GateKind k) noexcept {
  switch (k) {
    case lang::GateKind::kAnd:
      return ir::SimGateKind::kAnd;
    case lang::GateKind::kNand:
      return ir::SimGateKind::kNand;
    case lang::GateKind::kOr:
      return ir::SimGateKind::kOr;
    case lang::GateKind::kNor:
      return ir::SimGateKind::kNor;
    case lang::GateKind::kXor:
      return ir::SimGateKind::kXor;
    case lang::GateKind::kXnor:
      return ir::SimGateKind::kXnor;
    case lang::GateKind::kBuf:
      return ir::SimGateKind::kBuf;
    case lang::GateKind::kNot:
      return ir::SimGateKind::kNot;
    case lang::GateKind::kBufif0:
      return ir::SimGateKind::kBufif0;
    case lang::GateKind::kBufif1:
      return ir::SimGateKind::kBufif1;
    case lang::GateKind::kNotif0:
      return ir::SimGateKind::kNotif0;
    case lang::GateKind::kNotif1:
      return ir::SimGateKind::kNotif1;
    case lang::GateKind::kSwitchBidi:
    case lang::GateKind::kSwitchUni:
    case lang::GateKind::kPull:
      return ir::SimGateKind::kBuf;
  }
  return ir::SimGateKind::kBufif1;
}

Logic4 DefaultInitForType(const lang::ResolvedType& rt) {
  if (rt.net_kind == lang::NetKind::kTri0 || rt.net_kind == lang::NetKind::kSupply0) {
    return Logic4::Zero(rt.width, rt.is_signed);
  }
  if (rt.net_kind == lang::NetKind::kTri1 || rt.net_kind == lang::NetKind::kSupply1) {
    Logic4 v = Logic4::Zero(rt.width, rt.is_signed);
    for (uint32_t b = 0; b < rt.width; ++b) {
      v.SetBit(b, Bit4::kOne);
    }
    return v;
  }
  if (rt.net_kind == lang::NetKind::kTrireg) {
    return Logic4::AllX(rt.width, rt.is_signed);
  }
  if (rt.kind == lang::BaseTypeKind::kReal) {
    return Logic4::Zero(64, false);
  }
  if (rt.net_kind != lang::NetKind::kNone) {
    return Logic4::AllZ(rt.width, rt.is_signed);
  }
  if (!rt.four_state) {
    return Logic4::Zero(rt.width, rt.is_signed);
  }
  return Logic4::AllX(rt.width, rt.is_signed);
}

namespace {

Status ProceduralNetError(const std::string& name, SourceLoc loc) {
  return std::unexpected(Error::Make(
      ErrorCode::kElaboration,
      fmt::format("procedural assignment to net '{}' is illegal (IEEE 1800-2023 §6.5)", name),
      loc));
}

std::optional<std::pair<uint32_t, uint32_t>> ExtractStaticBitSlice(
    const ir::OptionalBox<ir::BitSliceTarget>& slice, uint32_t default_w) noexcept {
  if (!slice.has_value()) {
    return std::pair<uint32_t, uint32_t>{0u, default_w};
  }
  uint32_t acc_lsb = 0u;
  for (const ir::BitSliceTarget* cur = &*slice; cur != nullptr; cur = cur->parent.get()) {
    if (cur->lsb_expr != nullptr) {
      return std::nullopt;
    }
    acc_lsb += cur->lsb;
  }
  return std::pair<uint32_t, uint32_t>{acc_lsb, slice->width};
}

std::array<uint32_t, 5> LocationKey(SourceLoc loc) {
  return {loc.file, loc.line, loc.column, loc.expansion_file, loc.expansion_line};
}

}  // namespace

Status Lowerer::CheckProceduralArrayTarget(ArrayId array, SourceLoc loc) const {
  const auto& arr = design_.arrays[array.Index()];
  if (const auto* elem = scopes_[arr.scope.Index()].FindDirectArrayElemType(arr.name);
      elem != nullptr && elem->net_kind != lang::NetKind::kNone) {
    return ProceduralNetError(arr.full_path, loc);
  }
  return OkStatus();
}

Status Lowerer::CheckProceduralTarget(const ir::IrLvalue& target, SourceLoc loc) const {
  if (const auto* sl = std::get_if<ir::SignalLval>(&target.target)) {
    const auto& sig = design_.signals[sl->signal.Index()];
    // A drive through a clocking output uses its own driver (§14.16).
    if (!sl->ClockingBlockId() && sig.net_kind != NetKind::kVar) {
      return ProceduralNetError(sig.full_path, loc);
    }
  } else if (const auto* arr = ir::GetBoxedIf<ir::ArrayLval>(target.target)) {
    return CheckProceduralArrayTarget(arr->array, loc);
  } else if (const auto* cat = std::get_if<ir::ConcatLval>(&target.target)) {
    for (const auto& part : cat->parts) {
      SVPP_RETURN_IF_ERROR(CheckProceduralTarget(part, loc));
    }
  } else if (const auto* stream = ir::GetBoxedIf<ir::StreamLval>(target.target)) {
    for (const auto& item : stream->items) {
      if (item.lval) {
        SVPP_RETURN_IF_ERROR(CheckProceduralTarget(*item.lval, loc));
      } else if (item.fixed_array.IsValid()) {
        SVPP_RETURN_IF_ERROR(CheckProceduralArrayTarget(item.fixed_array, loc));
      }
    }
  }
  return OkStatus();
}

NetId Lowerer::EnsureBackingNet(SignalId sig_id) {
  ir::SimSignal& sig = design_.signals[sig_id.Index()];
  if (sig.backing_net.IsValid()) {
    return sig.backing_net;
  }
  const NetId nid(static_cast<uint32_t>(design_.nets.size()));
  const NetKind nk = (sig.net_kind != NetKind::kVar) ? sig.net_kind : NetKind::kWire;
  design_.nets.push_back(ir::SimNet{
      .id = nid,
      .signal = sig_id,
      .kind = nk,
      .width = sig.width,
      .is_real = sig.is_real,
      .resolution_fn = std::nullopt,
      .drivers = {},
  });
  sig.backing_net = nid;
  return nid;
}

ir::NetDriverTarget Lowerer::AllocNetDriver(SignalId phys_sig, uint32_t slice_lsb, uint32_t width,
                                            SourceLoc loc) {
  const NetId nid = EnsureBackingNet(phys_sig);
  ir::SimNet& net = design_.nets[nid.Index()];
  const DriverId did(static_cast<uint32_t>(net.drivers.size()));
  net.drivers.push_back(ir::NetDriverSlot{
      .id = did,
      .bit_lsb = slice_lsb,
      .width = width,
      .loc = loc,
  });
  return ir::NetDriverTarget{.net = nid, .driver = did, .slice_lsb = slice_lsb, .width = width};
}

Status Lowerer::ResolveParentInoutByName(size_t parent_idx, const std::string& name,
                                         uint32_t child_lsb, uint32_t width, SourceLoc loc,
                                         std::vector<InoutSlice>& out) {
  const ScopeContext& pctx = scopes_[parent_idx];
  if (const auto ait = pctx.inout_aliases.find(name); ait != pctx.inout_aliases.end()) {
    for (const InoutSlice& psl : ait->second) {
      out.push_back(InoutSlice{
          .phys_sig = psl.phys_sig,
          .phys_lsb = psl.phys_lsb,
          .child_lsb = child_lsb + psl.child_lsb,
          .width = psl.width,
      });
    }
    return OkStatus();
  }
  if (const auto sig = LookupScopeSignal(parent_idx, name); sig.has_value()) {
    out.push_back(InoutSlice{
        .phys_sig = *sig,
        .phys_lsb = 0,
        .child_lsb = child_lsb,
        .width = std::min(width, design_.signals[sig->Index()].width),
    });
    return OkStatus();
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("inout port connection '{}' not found in parent scope", name), loc)
          .WithSuggestions(SuggestParentSignal(name, parent_idx)));
}

Status Lowerer::ResolveParentInoutExpr(size_t parent_idx, const lang::Expr& expr,
                                       uint32_t child_lsb, uint32_t expected_width,
                                       std::vector<InoutSlice>& out, bool* non_lvalue_fallback) {
  auto parent_ident_width = [&](const std::string& name) -> std::optional<uint32_t> {
    const ScopeContext& pctx = scopes_[parent_idx];
    if (const auto ait = pctx.inout_aliases.find(name); ait != pctx.inout_aliases.end()) {
      uint32_t max_end = 0u;
      for (const InoutSlice& psl : ait->second) {
        max_end = std::max(max_end, psl.child_lsb + psl.width);
      }
      if (const auto* rt = pctx.FindDirectSignalType(name); rt != nullptr) {
        return std::max(max_end, rt->width);
      }
      return max_end;
    }
    if (const auto sig = LookupScopeSignal(parent_idx, name); sig.has_value()) {
      return design_.signals[sig->Index()].width;
    }
    return std::nullopt;
  };

  auto emit_parent_ident_phys_slice = [&](const std::string& name, uint32_t rel_lsb, uint32_t width,
                                          SourceLoc loc) -> Status {
    const ScopeContext& pctx = scopes_[parent_idx];
    if (const auto ait = pctx.inout_aliases.find(name); ait != pctx.inout_aliases.end()) {
      const uint32_t req_hi = rel_lsb + width;
      for (const InoutSlice& psl : ait->second) {
        const uint32_t ov_lo = std::max(rel_lsb, psl.child_lsb);
        const uint32_t ov_hi = std::min(req_hi, psl.child_lsb + psl.width);
        if (ov_lo < ov_hi) {
          out.push_back(InoutSlice{
              .phys_sig = psl.phys_sig,
              .phys_lsb = psl.phys_lsb + (ov_lo - psl.child_lsb),
              .child_lsb = child_lsb + (ov_lo - rel_lsb),
              .width = ov_hi - ov_lo,
          });
        }
      }
      return OkStatus();
    }
    if (const auto sig = LookupScopeSignal(parent_idx, name); sig.has_value()) {
      out.push_back(InoutSlice{
          .phys_sig = *sig,
          .phys_lsb = rel_lsb,
          .child_lsb = child_lsb,
          .width = width,
      });
      return OkStatus();
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("inout port connection '{}' not found in parent scope", name), loc)
            .WithSuggestions(SuggestParentSignal(name, parent_idx)));
  };

  auto emit_struct_chain_slice = [&](const StructFieldChain& chain, uint32_t rel_off,
                                     uint32_t width, SourceLoc loc) -> std::optional<Status> {
    if (chain.root_expr == nullptr) {
      return std::nullopt;
    }
    if (const auto* root_id = std::get_if<lang::IdentExpr>(&chain.root_expr->node);
        root_id != nullptr) {
      return emit_parent_ident_phys_slice(root_id->name, chain.lsb_offset + rel_off, width, loc);
    }
    if (const auto* root_mem = std::get_if<lang::MemberExpr>(&chain.root_expr->node);
        root_mem != nullptr) {
      if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*root_mem, parent_idx, nullptr, loc);
          xmr_lv.has_value()) {
        if (!xmr_lv->has_value()) {
          return std::unexpected(std::move(*xmr_lv).error());
        }
        if (const auto* sig_lv = std::get_if<ir::SignalLval>(&(*xmr_lv)->target);
            sig_lv != nullptr) {
          const auto sl_info =
              ExtractStaticBitSlice(sig_lv->slice, design_.signals[sig_lv->signal.Index()].width);
          if (sl_info.has_value()) {
            out.push_back(InoutSlice{
                .phys_sig = sig_lv->signal,
                .phys_lsb = sl_info->first + chain.lsb_offset + rel_off,
                .child_lsb = child_lsb,
                .width = width,
            });
            return OkStatus();
          }
        }
      }
    }
    return std::nullopt;
  };

  auto compute_slice_in_dim = [&](const lang::SliceExpr& sl, const OuterPackedDim& dim,
                                  uint32_t max_width) -> Result<std::pair<uint32_t, uint32_t>> {
    if (sl.lhs == nullptr || sl.rhs == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "invalid slice on inout port connection", expr.loc));
    }
    int64_t rel_lsb = 0;
    uint32_t slice_w = 1u;
    if (sl.kind == lang::SliceKind::kConstRange) {
      SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*sl.lhs, parent_idx));
      SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*sl.rhs, parent_idx));
      const uint64_t diff = (hi >= lo) ? (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo))
                                       : (static_cast<uint64_t>(lo) - static_cast<uint64_t>(hi));
      if (diff == std::numeric_limits<uint64_t>::max()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "out-of-range slice on inout port connection", sl.base->loc));
      }
      const uint64_t span = diff + 1u;
      if (dim.elem_width == 0u ||
          span > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) / dim.elem_width) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "out-of-range slice on inout port connection", sl.base->loc));
      }
      const int64_t lsb_elem = dim.dim_descending ? std::min(hi, lo) : std::max(hi, lo);
      rel_lsb = SafePackedConstBitLsb(lsb_elem, dim.dim_lsb, dim.dim_descending, dim.elem_width);
      slice_w = static_cast<uint32_t>(span * dim.elem_width);
    } else {
      SVPP_ASSIGN_OR_RETURN(const int64_t base_i, EvalStaticI64(*sl.lhs, parent_idx));
      SVPP_ASSIGN_OR_RETURN(const uint32_t w_elems, IndexedPartWidth(*sl.rhs, parent_idx));
      if (dim.elem_width == 0u || w_elems > std::numeric_limits<uint32_t>::max() / dim.elem_width) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "out-of-range slice on inout port connection", sl.base->loc));
      }
      const int64_t elem_off =
          (sl.kind == lang::SliceKind::kIndexedPlus)
              ? (dim.dim_descending ? 0 : static_cast<int64_t>(w_elems) - 1)
              : (dim.dim_descending ? -(static_cast<int64_t>(w_elems) - 1) : 0);
      rel_lsb =
          SafePackedConstBitLsb(base_i, dim.dim_lsb, dim.dim_descending, dim.elem_width, elem_off);
      slice_w = w_elems * dim.elem_width;
    }
    if (rel_lsb < 0 || static_cast<uint64_t>(rel_lsb) + static_cast<uint64_t>(slice_w) >
                           static_cast<uint64_t>(max_width)) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "out-of-range slice on inout port connection", sl.base->loc));
    }
    return std::pair<uint32_t, uint32_t>{static_cast<uint32_t>(rel_lsb), slice_w};
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    const ScopeContext& pctx = scopes_[parent_idx];
    const bool is_scoped_const = !id->package_scope.empty() || !id->scope_chain.empty();
    const bool is_parent_sig =
        !is_scoped_const && (pctx.inout_aliases.contains(id->name) ||
                             LookupScopeSignal(parent_idx, id->name).has_value());
    if (!is_parent_sig && non_lvalue_fallback != nullptr &&
        (is_scoped_const || LookupScopeParam(parent_idx, id->name) != nullptr ||
         (pctx.elab != nullptr && pctx.elab->FindEnumConstant(id->name) != nullptr))) {
      *non_lvalue_fallback = true;
      out.clear();
      return OkStatus();
    }
    return ResolveParentInoutByName(parent_idx, id->name, child_lsb, expected_width, expr.loc, out);
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    if (auto chain = TryResolveStructMemberChain(expr, parent_idx, nullptr); chain.has_value()) {
      if (auto st = emit_struct_chain_slice(*chain, 0u, chain->width, expr.loc); st.has_value()) {
        return std::move(*st);
      }
    }
    if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*mem, parent_idx, nullptr, expr.loc);
        xmr_lv.has_value()) {
      if (!xmr_lv->has_value()) {
        return std::unexpected(std::move(*xmr_lv).error());
      }
      if (const auto* sig_lv = std::get_if<ir::SignalLval>(&(*xmr_lv)->target); sig_lv != nullptr) {
        const auto sl_info =
            ExtractStaticBitSlice(sig_lv->slice, design_.signals[sig_lv->signal.Index()].width);
        if (sl_info.has_value()) {
          out.push_back(InoutSlice{
              .phys_sig = sig_lv->signal,
              .phys_lsb = sl_info->first,
              .child_lsb = child_lsb,
              .width = std::min(expected_width, sl_info->second),
          });
          return OkStatus();
        }
      }
    }
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node);
      sl != nullptr && sl->base != nullptr && sl->lhs != nullptr && sl->rhs != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&sl->base->node); bid != nullptr) {
      const auto max_w = parent_ident_width(bid->name);
      if (!max_w.has_value()) {
        return std::unexpected(
            Error::Make(
                ErrorCode::kElaboration,
                fmt::format("inout port connection '{}' not found in parent scope", bid->name),
                expr.loc)
                .WithSuggestions(SuggestParentSignal(bid->name, parent_idx)));
      }
      const OuterPackedDim dim = ResolveOuterPackedDim(*sl->base, parent_idx, nullptr, "");
      SVPP_ASSIGN_OR_RETURN(const auto rel_sl, compute_slice_in_dim(*sl, dim, *max_w));
      return emit_parent_ident_phys_slice(bid->name, rel_sl.first, rel_sl.second, expr.loc);
    }
    if (const auto* bmem = std::get_if<lang::MemberExpr>(&sl->base->node); bmem != nullptr) {
      if (auto chain = TryResolveStructMemberChain(*sl->base, parent_idx, nullptr);
          chain.has_value()) {
        const OuterPackedDim dim = ResolveOuterPackedDim(*sl->base, parent_idx, nullptr, "");
        SVPP_ASSIGN_OR_RETURN(const auto rel_sl, compute_slice_in_dim(*sl, dim, chain->width));
        if (auto st = emit_struct_chain_slice(*chain, rel_sl.first, rel_sl.second, expr.loc);
            st.has_value()) {
          return std::move(*st);
        }
      }
      if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*bmem, parent_idx, nullptr, expr.loc);
          xmr_lv.has_value()) {
        if (!xmr_lv->has_value()) {
          return std::unexpected(std::move(*xmr_lv).error());
        }
        if (const auto* sig_lv = std::get_if<ir::SignalLval>(&(*xmr_lv)->target);
            sig_lv != nullptr) {
          const auto sl_info =
              ExtractStaticBitSlice(sig_lv->slice, design_.signals[sig_lv->signal.Index()].width);
          if (sl_info.has_value()) {
            const OuterPackedDim dim = ResolveOuterPackedDim(*sl->base, parent_idx, nullptr, "");
            SVPP_ASSIGN_OR_RETURN(const auto rel_sl,
                                  compute_slice_in_dim(*sl, dim, sl_info->second));
            out.push_back(InoutSlice{
                .phys_sig = sig_lv->signal,
                .phys_lsb = sl_info->first + rel_sl.first,
                .child_lsb = child_lsb,
                .width = rel_sl.second,
            });
            return OkStatus();
          }
        }
      }
    }
  }
  if (const auto* idx = std::get_if<lang::IndexExpr>(&expr.node);
      idx != nullptr && idx->base != nullptr && idx->index != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&idx->base->node); bid != nullptr) {
      const auto max_w = parent_ident_width(bid->name);
      if (!max_w.has_value()) {
        return std::unexpected(
            Error::Make(
                ErrorCode::kElaboration,
                fmt::format("inout port connection '{}' not found in parent scope", bid->name),
                expr.loc)
                .WithSuggestions(SuggestParentSignal(bid->name, parent_idx)));
      }
      SVPP_ASSIGN_OR_RETURN(const int64_t bit, EvalStaticI64(*idx->index, parent_idx));
      const OuterPackedDim dim = ResolveOuterPackedDim(*idx->base, parent_idx, nullptr, "");
      const int64_t rel_lsb =
          SafePackedConstBitLsb(bit, dim.dim_lsb, dim.dim_descending, dim.elem_width);
      const uint32_t elem_w = std::max<uint32_t>(1u, dim.elem_width);
      if (rel_lsb < 0 || static_cast<uint64_t>(rel_lsb) + static_cast<uint64_t>(elem_w) >
                             static_cast<uint64_t>(*max_w)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "out-of-range index on inout port connection", expr.loc));
      }
      return emit_parent_ident_phys_slice(bid->name, static_cast<uint32_t>(rel_lsb), elem_w,
                                          expr.loc);
    }
    if (const auto* bmem = std::get_if<lang::MemberExpr>(&idx->base->node); bmem != nullptr) {
      if (auto chain = TryResolveStructMemberChain(*idx->base, parent_idx, nullptr);
          chain.has_value()) {
        SVPP_ASSIGN_OR_RETURN(const int64_t bit, EvalStaticI64(*idx->index, parent_idx));
        const OuterPackedDim dim = ResolveOuterPackedDim(*idx->base, parent_idx, nullptr, "");
        const int64_t rel_lsb =
            SafePackedConstBitLsb(bit, dim.dim_lsb, dim.dim_descending, dim.elem_width);
        const uint32_t elem_w = std::max<uint32_t>(1u, dim.elem_width);
        if (rel_lsb < 0 || static_cast<uint64_t>(rel_lsb) + static_cast<uint64_t>(elem_w) >
                               static_cast<uint64_t>(chain->width)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "out-of-range index on inout port connection", expr.loc));
        }
        if (auto st =
                emit_struct_chain_slice(*chain, static_cast<uint32_t>(rel_lsb), elem_w, expr.loc);
            st.has_value()) {
          return std::move(*st);
        }
      }
      if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*bmem, parent_idx, nullptr, expr.loc);
          xmr_lv.has_value()) {
        if (!xmr_lv->has_value()) {
          return std::unexpected(std::move(*xmr_lv).error());
        }
        if (const auto* sig_lv = std::get_if<ir::SignalLval>(&(*xmr_lv)->target);
            sig_lv != nullptr) {
          const auto sl_info =
              ExtractStaticBitSlice(sig_lv->slice, design_.signals[sig_lv->signal.Index()].width);
          if (sl_info.has_value()) {
            SVPP_ASSIGN_OR_RETURN(const int64_t bit, EvalStaticI64(*idx->index, parent_idx));
            const OuterPackedDim dim = ResolveOuterPackedDim(*idx->base, parent_idx, nullptr, "");
            const int64_t rel_lsb =
                SafePackedConstBitLsb(bit, dim.dim_lsb, dim.dim_descending, dim.elem_width);
            const uint32_t elem_w = std::max<uint32_t>(1u, dim.elem_width);
            if (rel_lsb < 0 || static_cast<uint64_t>(rel_lsb) + static_cast<uint64_t>(elem_w) >
                                   static_cast<uint64_t>(sl_info->second)) {
              return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                 "out-of-range index on inout port connection",
                                                 expr.loc));
            }
            out.push_back(InoutSlice{
                .phys_sig = sig_lv->signal,
                .phys_lsb = sl_info->first + static_cast<uint32_t>(rel_lsb),
                .child_lsb = child_lsb,
                .width = elem_w,
            });
            return OkStatus();
          }
        }
      }
    }
  }
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
    // Concatenation `{nib_a, nib_b}`: MSB-first elements!
    std::vector<uint32_t> elem_widths;
    uint32_t total = 0;
    for (const lang::ExprPtr& el : cat->elements) {
      const uint32_t ew = InferAstExprWidth(*el, parent_idx, nullptr);
      elem_widths.push_back(ew);
      total += ew;
    }
    uint32_t cur_lsb = child_lsb + total;
    for (size_t i = 0; i < cat->elements.size(); ++i) {
      cur_lsb -= elem_widths[i];
      SVPP_RETURN_IF_ERROR(ResolveParentInoutExpr(parent_idx, *cat->elements[i], cur_lsb,
                                                  elem_widths[i], out, non_lvalue_fallback));
      if (non_lvalue_fallback != nullptr && *non_lvalue_fallback) {
        out.clear();
        return OkStatus();
      }
    }
    return OkStatus();
  }
  if (non_lvalue_fallback != nullptr) {
    *non_lvalue_fallback = true;
    out.clear();
    return OkStatus();
  }
  return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                     "unsupported inout port connection expression", expr.loc));
}

// IEEE 1800-2023 §3.12.1, §26.2. Only an unqualified name outside a package may
// fall back to $unit, after locals, class members and enclosing scopes.
std::optional<SignalId> Lowerer::LookupUnitVariable(const lang::IdentExpr& id,
                                                    SourceLoc use) const {
  if (!id.package_scope.empty() || !id.scope_chain.empty() || !current_pkg_ctx_.empty() ||
      (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size() &&
       !class_pkg_by_id_[current_class_.Index()].empty())) {
    return std::nullopt;
  }
  const auto unit = pkg_signals_.find("$unit");
  if (unit == pkg_signals_.end()) {
    return std::nullopt;
  }
  const auto it = unit->second.find(id.name);
  if (it == unit->second.end()) {
    return std::nullopt;
  }
  if (early_unit_uses_.contains(LocationKey(use))) {
    return std::nullopt;
  }
  return it->second;
}

void Lowerer::RegisterGlobalVars(std::span<const lang::ModuleItem> unit_items,
                                 std::span<const lang::Token> tokens) {
  const ScopeId root_scope = design_.scopes.empty() ? ScopeId::Invalid() : design_.scopes[0].id;
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl != nullptr) {
      RegisterPackageVarItems(pname, pdecl->items, root_scope);
    }
  }
  for (const lang::ModuleItem& item : unit_items) {
    const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
    if (pd == nullptr || pd->default_value == nullptr) {
      continue;
    }
    if (pd->type.kind == lang::BaseTypeKind::kString) {
      if (auto sv = EvalStaticString(*pd->default_value, scopes_.size()); sv.has_value()) {
        unit_params_.insert_or_assign(pd->name, std::move(*sv));
      }
    } else if (auto sv = EvalStaticString(*pd->default_value, scopes_.size()); sv.has_value()) {
      const bool is_explicit_integral =
          pd->type.kind == lang::BaseTypeKind::kByte || pd->type.kind == lang::BaseTypeKind::kBit ||
          pd->type.kind == lang::BaseTypeKind::kInt ||
          pd->type.kind == lang::BaseTypeKind::kInteger ||
          pd->type.kind == lang::BaseTypeKind::kShortint ||
          pd->type.kind == lang::BaseTypeKind::kLongint ||
          (pd->type.kind == lang::BaseTypeKind::kLogic && !pd->type.packed_dims.empty());
      if (is_explicit_integral) {
        const lang::ResolvedType rt = ResolveAstTypeQuick(pd->type, std::nullopt);
        unit_params_.insert_or_assign(pd->name,
                                      PackStringLiteralToLogic4(*sv, rt.width, rt.is_signed));
      } else {
        unit_params_.insert_or_assign(pd->name, std::move(*sv));
      }
    } else if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&pd->default_value->node);
               rl != nullptr) {
      unit_params_.insert_or_assign(pd->name, rl->value);
    } else if (auto cv = EvalStaticLogic(*pd->default_value, scopes_.size()); cv.has_value()) {
      const lang::ResolvedType rt = ResolveAstTypeQuick(pd->type, std::nullopt);
      unit_params_.insert_or_assign(pd->name,
                                    rt.width > 0u ? cv->Resize(rt.width, rt.is_signed) : *cv);
    }
  }
  RegisterPackageVarItems("$unit", unit_items, root_scope);

  // The preprocessor has already flattened files, includes and macro expansions.
  // Record only uses preceding their declaration. Physical file IDs and macro
  // definition lines alone cannot establish compilation-unit order.
  auto pending = pkg_signals_.at("$unit");
  for (const auto& token : tokens) {
    if (pending.empty()) {
      break;
    }
    if (token.kind != lang::TokenKind::kIdent) {
      continue;
    }
    const auto it = pending.find(token.text);
    if (it == pending.end()) {
      continue;
    }
    if (token.loc == design_.signals[it->second.Index()].loc) {
      pending.erase(it);
    } else {
      early_unit_uses_.insert(LocationKey(token.loc));
    }
  }
}

bool Lowerer::HasInnerNonPackageBinding(const lang::IdentExpr& id, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb) const {
  if (!id.package_scope.empty() || !id.scope_chain.empty()) {
    return false;
  }
  if (fb != nullptr &&
      (fb->slot_by_name.contains(id.name) || fb->static_signals.contains(id.name) ||
       fb->static_arrays.contains(id.name) || fb->local_val_params.contains(id.name) ||
       fb->local_real_params.contains(id.name) || fb->local_str_params.contains(id.name) ||
       fb->local_array_params.contains(id.name))) {
    return true;
  }
  if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
    if (cur.field_index.contains(id.name) || cur.static_fields.contains(id.name)) {
      return true;
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size()) {
    const ScopeBinding b = LookupScopeBinding(*sidx, id.name);
    if (b.signal.has_value() || b.array.has_value()) {
      return true;
    }
    if (LookupScopeParam(*sidx, id.name) != nullptr) {
      return true;
    }
    if (scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->FindParamType(id.name) != nullptr) {
      return true;
    }
  }
  return false;
}

std::optional<ClassId> Lowerer::ResolveArrayElemClassId(ArrayId aid, const lang::ResolvedType* elem,
                                                        std::optional<size_t> sidx) const {
  if (!aid.IsValid() || aid.Index() >= design_.arrays.size() || elem == nullptr) {
    return std::nullopt;
  }
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  if (const auto pit = pkg_array_ast_types_.find(aid.raw); pit != pkg_array_ast_types_.end()) {
    const ScopedPkgCtx pg(current_pkg_ctx_, pit->second.second);
    const ScopedClassCtx cg(current_class_, ClassId::Invalid());
    const auto* saved_imp = active_local_imports_;
    active_local_imports_ = nullptr;
    const auto cid = LookupClassByName(elem->type_name, std::nullopt);
    active_local_imports_ = saved_imp;
    return cid;
  }
  const std::optional<size_t> sc =
      (arr.scope.IsValid() && arr.scope.Index() < scopes_.size())
          ? std::optional<size_t>{arr.scope.Index()}
          : sidx;
  return LookupClassByName(elem->type_name, sc);
}

std::string_view StripTrailingSpecParams(std::string_view name) noexcept {
  if (name.size() < 3u || name.back() != ')')
    return name;
  int depth = 0;
  bool in_str = false;
  for (size_t i = name.size(); i-- > 0u;) {
    const char c = name[i];
    if (c == '"' && (i == 0u || name[i - 1u] != '\\'))
      in_str = !in_str;
    else if (!in_str && c == ')')
      ++depth;
    else if (!in_str && c == '(' && --depth == 0)
      return (i > 0u && name[i - 1u] == '#') ? name.substr(0u, i - 1u) : name;
  }
  return name;
}

void RedirectBareDefaultClassMaps(
    ir::SimDesign& design,
    std::unordered_map<const lang::ElaboratedInstance*, std::unordered_map<std::string, ClassId>>&
        inst_local_classes,
    std::unordered_map<std::string, std::unordered_map<std::string, ClassId>>& pkg_classes,
    std::unordered_map<std::string, ClassId>& unit_classes_by_name, ClassId tmpl_cid,
    ClassId spec_cid, const lang::ElaboratedInstance* base_owner, const std::string& owner_pkg,
    const std::string& canon_base, const std::string& decl_name) {
  auto redir = [&](auto& tbl, const std::string& key) {
    if (const auto it = tbl.find(key); it != tbl.end() && it->second == tmpl_cid)
      it->second = spec_cid;
  };
  std::string local_name = canon_base;
  const std::string pfx = (base_owner != nullptr)
                              ? (base_owner->full_path + "::")
                              : (!owner_pkg.empty() ? (owner_pkg + "::") : std::string("$unit::"));
  if (local_name.starts_with(pfx))
    local_name.erase(0u, pfx.size());
  redir(design.class_by_name, canon_base), redir(design.class_by_name, local_name);
  redir(design.class_by_name, decl_name);
  if (base_owner != nullptr) {
    if (const auto oit = inst_local_classes.find(base_owner); oit != inst_local_classes.end())
      redir(oit->second, local_name), redir(oit->second, decl_name);
  } else if (!owner_pkg.empty()) {
    redir(design.class_by_name, owner_pkg + "::" + local_name);
    if (const auto pit = pkg_classes.find(owner_pkg); pit != pkg_classes.end())
      redir(pit->second, local_name), redir(pit->second, decl_name);
  } else {
    redir(design.class_by_name, "$unit::" + local_name);
    redir(unit_classes_by_name, local_name), redir(unit_classes_by_name, decl_name);
  }
}

}  // namespace svpp::frontend::detail
