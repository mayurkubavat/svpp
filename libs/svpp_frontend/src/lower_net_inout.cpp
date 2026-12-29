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
  auto register_vars = [&](const std::string& pname, std::span<const lang::ModuleItem> items) {
    const bool is_unit = pname == "$unit";
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, is_unit ? std::string{} : pname);
    auto& pmap = pkg_signals_[pname];
    for (const lang::ModuleItem& item : items) {
      const auto* vd = std::get_if<lang::VarDecl>(&item.node);
      if (vd == nullptr) {
        continue;
      }
      if (pmap.contains(vd->name)) {
        if (is_unit) {
          RecordLowerError(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("duplicate compilation-unit variable '{}'", vd->name), vd->loc));
        }
        continue;
      }
      const lang::ResolvedType rt = ResolveAstTypeQuick(vd->type, std::nullopt);
      ir::HvlKind hk = ir::HvlKind::kNone;
      ClassId cid = ClassId::Invalid();
      if (rt.kind == lang::BaseTypeKind::kString) {
        hk = ir::HvlKind::kString;
      } else if (rt.kind == lang::BaseTypeKind::kNamed) {
        if (const auto cit = design_.class_by_name.find(rt.type_name);
            cit != design_.class_by_name.end()) {
          hk = ir::HvlKind::kClassObject;
          cid = cit->second;
        }
      }
      bool key_is_str = false;
      ClassId key_cid = ClassId::Invalid();
      std::optional<uint32_t> key_eid;
      uint32_t key_w = 0u;
      bool key_sg = true;
      uint32_t fixed_arr_sz = 0u;
      int64_t fixed_arr_lo = 0;
      bool fixed_arr_desc = false;
      const auto* td_ud = EffectiveUnpackedDims(vd->type, nullptr, std::nullopt);
      const auto& eff_udims = *EffectiveUnpackedDims(vd->type, &vd->unpacked_dims, std::nullopt);
      const size_t td_n = !rt.unpacked_dims.empty() ? rt.unpacked_dims.size()
                                                    : (td_ud != nullptr ? td_ud->size() : 0u);
      const size_t total_udims = vd->unpacked_dims.size() + td_n;
      const bool use_rt_udim = vd->unpacked_dims.empty() && !rt.unpacked_dims.empty();
      if (use_rt_udim || !eff_udims.empty()) {
        const auto dkind = use_rt_udim ? rt.unpacked_dims[0].kind : eff_udims[0].kind;
        lang::RangeDim assoc_ud;
        if (use_rt_udim && dkind == lang::RangeDim::Kind::kAssociative) {
          assoc_ud.kind = dkind;
          assoc_ud.assoc_key_type = rt.unpacked_dims[0].assoc_key_type;
        }
        if (dkind == lang::RangeDim::Kind::kQueue) {
          hk = ir::HvlKind::kQueue;
        } else if (dkind == lang::RangeDim::Kind::kDynamic) {
          hk = ir::HvlKind::kDynArray;
        } else if (const auto aki = TryResolveAssocKeyDim(use_rt_udim ? assoc_ud : eff_udims[0]);
                   aki.has_value()) {
          hk = ir::HvlKind::kAssocArray;
          key_is_str = aki->is_string;
          key_w = aki->key_width;
          key_sg = aki->key_signed;
          key_cid = aki->key_class_id;
          key_eid = aki->key_enum_id;
        } else if (!is_unit && use_rt_udim &&
                   (dkind == lang::RangeDim::Kind::kSize ||
                    dkind == lang::RangeDim::Kind::kRange)) {
          const auto& d0 = rt.unpacked_dims[0];
          hk = ir::HvlKind::kDynArray;
          fixed_arr_sz = std::min<uint32_t>(d0.count, 1'048'576u);
          fixed_arr_lo = std::min(d0.left, d0.right);
          fixed_arr_desc = (d0.left > d0.right);
        } else if (!is_unit && !use_rt_udim && dkind == lang::RangeDim::Kind::kSize &&
                   eff_udims[0].msb != nullptr) {
          hk = ir::HvlKind::kDynArray;
          const auto n = EvalStaticI64(*eff_udims[0].msb, scopes_.size()).value_or(0);
          fixed_arr_sz = static_cast<uint32_t>(std::clamp<int64_t>(n, 0, 1'048'576));
        } else if (!is_unit && !use_rt_udim && dkind == lang::RangeDim::Kind::kRange &&
                   eff_udims[0].msb != nullptr && eff_udims[0].lsb != nullptr) {
          hk = ir::HvlKind::kDynArray;
          const int64_t l = EvalStaticI64(*eff_udims[0].msb, scopes_.size()).value_or(0);
          const int64_t r = EvalStaticI64(*eff_udims[0].lsb, scopes_.size()).value_or(0);
          const uint64_t diff = (l >= r) ? (static_cast<uint64_t>(l) - static_cast<uint64_t>(r))
                                         : (static_cast<uint64_t>(r) - static_cast<uint64_t>(l));
          fixed_arr_sz = static_cast<uint32_t>(std::min<uint64_t>(diff, 1'048'575u) + 1u);
          fixed_arr_lo = std::min(l, r);
          fixed_arr_desc = (l > r);
        }
        if (is_unit &&
            (total_udims != 1u || (hk != ir::HvlKind::kQueue && hk != ir::HvlKind::kDynArray &&
                                   hk != ir::HvlKind::kAssocArray))) {
          RecordLowerError(Error::Make(ErrorCode::kUnsupportedConstruct,
                                       fmt::format("fixed or multidimensional compilation-unit "
                                                   "array '{}' is unsupported",
                                                   vd->name),
                                       vd->loc),
                           DiagnosticCode::kParseUnsupportedConstruct);
          continue;
        }
      }
      const bool is_real = rt.kind == lang::BaseTypeKind::kReal;
      Logic4 init_val =
          (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : DefaultInitForType(rt);
      bool needs_init = vd->init != nullptr;
      if (needs_init && hk == ir::HvlKind::kNone && !is_real) {
        // Never fold a $unit initializer against the first module's parameters.
        const size_t eval_scope = is_unit ? scopes_.size() : 0;
        if (auto cv = EvalStaticLogic(*vd->init, eval_scope); cv.has_value()) {
          init_val = cv->Resize(rt.width, rt.is_signed);
          needs_init = false;
        }
      }
      std::vector<uint32_t> emb_offs;
      std::vector<ir::HvlKind> emb_kinds;
      if (!rt.struct_fields.empty()) {
        CollectEmbeddedStructHandles(rt.struct_fields, 0u, emb_offs, emb_kinds);
      }
      const SignalId sid(static_cast<uint32_t>(design_.signals.size()));
      design_.signals.push_back(ir::SimSignal{
          .id = sid,
          .scope = root_scope,
          .name = pname + "::" + vd->name,
          .full_path = pname + "::" + vd->name,
          .width = (hk != ir::HvlKind::kNone) ? 64u : rt.width,
          .msb = rt.msb,
          .lsb = rt.lsb,
          .is_signed = rt.is_signed,
          .four_state = (hk != ir::HvlKind::kNone) ? false : rt.four_state,
          .net_kind = NetKind::kVar,
          .hvl_kind = hk,
          .class_id = cid,
          .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(rt) : std::nullopt,
          .hvl_key_is_string = key_is_str,
          .hvl_key_width = key_w,
          .hvl_key_signed = key_sg,
          .hvl_key_class_id = key_cid,
          .hvl_key_enum_id = key_eid,
          .hvl_elem_is_string = (rt.kind == lang::BaseTypeKind::kString),
          .hvl_elem_is_real = is_real && hk != ir::HvlKind::kNone,
          .hvl_elem_kind =
              total_udims == 1u && ClassifyHvlKind(rt, {}) == ir::HvlKind::kProcess
                  ? ir::HvlKind::kProcess
                  : LookupInnerElemHvlKind(vd->type, vd->unpacked_dims, std::nullopt),
          .hvl_elem_width = rt.width,
          .hvl_elem_signed = rt.is_signed,
          .hvl_elem_four_state = rt.four_state,
          .queue_capacity = OuterQueueCapacity(vd->type, vd->unpacked_dims, std::nullopt),
          .elem_queue_capacity = InnerQueueCapacity(vd->type, vd->unpacked_dims, std::nullopt),
          .fixed_array_size = fixed_arr_sz,
          .fixed_array_lo = fixed_arr_lo,
          .fixed_array_descending = fixed_arr_desc,
          .is_port = false,
          .is_inout = false,
          .init_val = std::move(init_val),
          .backing_net = NetId::Invalid(),
          .embedded_handle_offsets = std::move(emb_offs),
          .embedded_handle_kinds = std::move(emb_kinds),
          .loc = vd->loc,
          .is_real = is_real && hk == ir::HvlKind::kNone,
          .is_shortreal = rt.is_shortreal,
      });
      if (hk == ir::HvlKind::kNone && rt.packed_dims.size() >= 2u) {
        design_.signal_packed_dims.emplace(sid.raw, rt.packed_dims);
      }
      if (total_udims == 1u && eff_udims.size() == 1u) {
        BindStaticProcessArray(design_.signals.back(), eff_udims[0], scopes_.size());
      }
      if (root_scope.IsValid() && root_scope.Index() < scopes_.size()) {
        scopes_[root_scope.Index()].signal_types.emplace(
            pname + "::" + vd->name, InternScopeType(rt, /*is_borrowed=*/false));
      }
      pmap.emplace(vd->name, sid);
      if (needs_init) {
        global_inits_.push_back({.decl = vd, .signal = sid, .pkg_name = is_unit ? "" : pname});
      }
    }
  };
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl != nullptr) {
      register_vars(pname, pdecl->items);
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
  register_vars("$unit", unit_items);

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

}  // namespace svpp::frontend::detail
