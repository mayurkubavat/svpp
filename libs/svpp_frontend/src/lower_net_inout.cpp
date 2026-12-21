/**
 * @file lower_net_inout.cpp
 * @brief Backing-net allocation, procedural net-write validation, and hierarchical `inout` slice
 * resolution.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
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

}  // namespace

Status Lowerer::CheckProceduralArrayTarget(ArrayId array, SourceLoc loc) const {
  const auto& arr = design_.arrays[array.Index()];
  const auto& types = scopes_[arr.scope.Index()].array_elem_types;
  if (const auto it = types.find(arr.name);
      it != types.end() && it->second.net_kind != lang::NetKind::kNone) {
    return ProceduralNetError(arr.full_path, loc);
  }
  return OkStatus();
}

Status Lowerer::CheckProceduralTarget(const ir::IrLvalue& target, SourceLoc loc) const {
  if (const auto* sl = std::get_if<ir::SignalLval>(&target.target)) {
    const auto& sig = design_.signals[sl->signal.Index()];
    // A drive through a clocking output uses its own driver (§14.16).
    if (!sl->clocking_block_id && sig.net_kind != NetKind::kVar) {
      return ProceduralNetError(sig.full_path, loc);
    }
  } else if (const auto* arr = std::get_if<ir::ArrayLval>(&target.target)) {
    return CheckProceduralArrayTarget(arr->array, loc);
  } else if (const auto* cat = std::get_if<ir::ConcatLval>(&target.target)) {
    for (const auto& part : cat->parts) {
      SVPP_RETURN_IF_ERROR(CheckProceduralTarget(part, loc));
    }
  } else if (const auto* stream = std::get_if<ir::StreamLval>(&target.target)) {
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
                                       std::vector<InoutSlice>& out) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    return ResolveParentInoutByName(parent_idx, id->name, child_lsb, expected_width, expr.loc, out);
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&sl->base->node); bid != nullptr) {
      SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*sl->lhs, parent_idx));
      SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*sl->rhs, parent_idx));
      const auto w = static_cast<uint32_t>(std::abs(hi - lo) + 1);
      const auto bit_lo = static_cast<uint32_t>(std::min(hi, lo));
      return ResolveParentInoutSlice(parent_idx, bid->name, bit_lo, w, child_lsb, expr.loc, out);
    }
  }
  if (const auto* idx = std::get_if<lang::IndexExpr>(&expr.node); idx != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&idx->base->node); bid != nullptr) {
      SVPP_ASSIGN_OR_RETURN(const int64_t bit, EvalStaticI64(*idx->index, parent_idx));
      return ResolveParentInoutSlice(parent_idx, bid->name, static_cast<uint32_t>(bit), 1u,
                                     child_lsb, expr.loc, out);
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
      SVPP_RETURN_IF_ERROR(
          ResolveParentInoutExpr(parent_idx, *cat->elements[i], cur_lsb, elem_widths[i], out));
    }
    return OkStatus();
  }
  return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                     "unsupported inout port connection expression", expr.loc));
}

}  // namespace svpp::frontend::detail
