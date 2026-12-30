/**
 * @file lower_gate_switch.cpp
 * @brief IEEE 1800-2023 §6.6/§10.11/§28 MOS/bidirectional switches, pull sources, drive strengths,
 * delays, `trireg`, and `alias`.
 */
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "lower_gate_switch_util.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

NetKind ConvertNetKind(lang::NetKind nk) noexcept {
  switch (nk) {
    case lang::NetKind::kNone:
      return NetKind::kVar;
    case lang::NetKind::kWire:
    case lang::NetKind::kUwire:
    case lang::NetKind::kTri:
    case lang::NetKind::kInterconnect:
    case lang::NetKind::kUserDefined:
      return NetKind::kWire;
    case lang::NetKind::kTriand:
      return NetKind::kTriand;
    case lang::NetKind::kTrior:
      return NetKind::kTrior;
    case lang::NetKind::kWand:
      return NetKind::kWand;
    case lang::NetKind::kWor:
      return NetKind::kWor;
    case lang::NetKind::kTrireg:
      return NetKind::kTrireg;
    case lang::NetKind::kTri0:
      return NetKind::kTri0;
    case lang::NetKind::kSupply0:
      return NetKind::kSupply0;
    case lang::NetKind::kTri1:
      return NetKind::kTri1;
    case lang::NetKind::kSupply1:
      return NetKind::kSupply1;
  }
  return NetKind::kVar;
}

NetKind MergeNetKind(NetKind a, NetKind b) noexcept {
  static constexpr std::array<NetKind, 9> kOrder = {
      NetKind::kSupply0, NetKind::kSupply1, NetKind::kWand, NetKind::kWor, NetKind::kTriand,
      NetKind::kTrior,   NetKind::kTrireg,  NetKind::kTri0, NetKind::kTri1};
  for (NetKind k : kOrder) {
    if (a == k || b == k) {
      return k;
    }
  }
  return (a != NetKind::kVar) ? a : ((b != NetKind::kVar) ? b : NetKind::kWire);
}

void Lowerer::IndexDelayTokens(std::span<const lang::Token> tokens) {
  tokens_ = tokens;
  token_idx_by_loc_.clear();
  if (tokens.empty()) {
    return;
  }
  token_idx_by_loc_.reserve(tokens.size() / 4u + 16u);
  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].loc.IsKnown()) {
      token_idx_by_loc_.try_emplace(PackLocKey(tokens[i].loc), i);
    }
  }
}

ir::DelayTuple Lowerer::ExtractDelayTupleAfterLoc(SourceLoc loc, size_t sidx,
                                                  bool stop_at_lparen_non_strength) const {
  if (!loc.IsKnown() || tokens_.empty()) {
    return {};
  }
  const auto it = token_idx_by_loc_.find(PackLocKey(loc));
  if (it == token_idx_by_loc_.end()) {
    return {};
  }
  const lang::ElaboratedInstance* elab = (sidx < scopes_.size()) ? scopes_[sidx].elab : nullptr;
  size_t pos = it->second + 1u;
  const size_t scan_limit = std::min(tokens_.size(), pos + 48u);
  while (pos < scan_limit) {
    const std::string& tx = tokens_[pos].text;
    if (tx == ";" || tx == "=" || tx == "endmodule") {
      break;
    }
    if (tx == "#") {
      return ParseHashDelayAt(tokens_, pos, elab);
    }
    if (tx == "(") {
      const bool next_is_strength = (pos + 1u < scan_limit) && IsStrengthKw(tokens_[pos + 1u].text);
      if (!next_is_strength && stop_at_lparen_non_strength) {
        break;
      }
      SkipBalanced(tokens_, pos, scan_limit, "(", ")");
      continue;
    }
    if (tx == "[") {
      SkipBalanced(tokens_, pos, scan_limit, "[", "]");
      continue;
    }
    ++pos;
  }
  return {};
}

Status Lowerer::ResolveSignalBitRef(size_t sidx, const lang::Expr& expr, bool ensure_net,
                                    ir::SignalBitRef& out) {
  const ScopeContext& ctx = scopes_[sidx];

  auto bind_signal = [&](SignalId sid, uint32_t lsb, uint32_t w) {
    out.signal = sid;
    out.lsb = lsb;
    out.width = w;
    if (ensure_net && design_.signals[sid.Index()].net_kind != NetKind::kVar) {
      out.net = EnsureBackingNet(sid);
    } else {
      out.net = design_.signals[sid.Index()].backing_net;
    }
  };

  auto eval_i64 = [&](const lang::Expr& e) { return EvalStaticI64(e, sidx); };
  auto eval_indexed_w = [&](const lang::Expr& e) { return IndexedPartWidth(e, sidx); };

  // Unwrap an optional outermost `SliceExpr` and any chain of `IndexExpr`s down to the root ident.
  const lang::Expr* cur = &expr;
  const lang::SliceExpr* outer_slice = nullptr;
  if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node); sl != nullptr) {
    outer_slice = sl;
    cur = sl->base.get();
  }
  std::vector<const lang::Expr*> indices_rev;
  while (cur != nullptr) {
    if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      indices_rev.push_back(ix->index.get());
      cur = ix->base.get();
    } else {
      break;
    }
  }
  const auto* root_id = (cur != nullptr) ? std::get_if<lang::IdentExpr>(&cur->node) : nullptr;
  if (root_id == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unsupported switch or alias terminal", expr.loc));
  }
  std::vector<const lang::Expr*> indices(indices_rev.rbegin(), indices_rev.rend());

  // Case A: Unpacked `SimArray` element (with optional trailing packed index/slice selects).
  if (const auto arr_opt = LookupScopeArray(sidx, root_id->name); arr_opt.has_value()) {
    const ArrayId aid = *arr_opt;
    const ir::SimArray& arr = design_.arrays[aid.Index()];
    const size_t n_unpacked = arr.dims.size();
    if (indices.size() < n_unpacked) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("unpacked array '{}' requires {} index(es) in switch/alias terminal",
                      root_id->name, n_unpacked),
          expr.loc));
    }
    uint32_t linear_idx = 0u;
    for (size_t d = 0u; d < n_unpacked; ++d) {
      SVPP_ASSIGN_OR_RETURN(const int64_t idx_val, eval_i64(*indices[d]));
      const auto norm = arr.NormalizeIndex(d, idx_val);
      if (!norm.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("array index {} out of bounds for '{}' dimension {}", idx_val, arr.name, d),
            indices[d]->loc));
      }
      linear_idx = linear_idx * arr.dims[d].count + *norm;
    }

    const lang::ResolvedType* elem_rt = FindArrayElemType(aid);
    const int32_t fallback_msb =
        (arr.elem_width > 0u) ? static_cast<int32_t>(arr.elem_width - 1u) : 0;
    const std::span<const lang::Expr* const> packed_indices(indices.data() + n_unpacked,
                                                            indices.size() - n_unpacked);
    SVPP_ASSIGN_OR_RETURN(
        const auto bit_range,
        ResolvePackedSelectRange(elem_rt, arr.elem_width, fallback_msb, 0, packed_indices,
                                 outer_slice, eval_i64, eval_indexed_w, expr.loc));

    const SignalId proxy_sig = EnsureArrayElemNetBridge(aid, linear_idx, expr.loc);
    const NetId proxy_net = design_.signals[proxy_sig.Index()].backing_net;
    out.signal = proxy_sig;
    out.net = proxy_net;
    out.lsb = bit_range.first;
    out.width = bit_range.second;
    return OkStatus();
  }

  // Case B1: `inout` port aliased directly to parent physical net slices.
  if (const auto ait = ctx.inout_aliases.find(root_id->name);
      ait != ctx.inout_aliases.end() && !ait->second.empty()) {
    const lang::ResolvedType* rt = ctx.FindDirectSignalType(root_id->name);
    uint32_t total_w = 0u;
    for (const InoutSlice& sl : ait->second) {
      total_w = std::max(total_w, sl.child_lsb + sl.width);
    }
    if (rt != nullptr && rt->width > 0u) {
      total_w = rt->width;
    }
    const int32_t fallback_msb = (total_w > 0u) ? static_cast<int32_t>(total_w - 1u) : 0;
    SVPP_ASSIGN_OR_RETURN(
        const auto bit_range,
        ResolvePackedSelectRange(rt, total_w, fallback_msb, 0, indices, outer_slice, eval_i64,
                                 eval_indexed_w, expr.loc));
    for (const InoutSlice& sl : ait->second) {
      if (bit_range.first >= sl.child_lsb &&
          bit_range.first + bit_range.second <= sl.child_lsb + sl.width) {
        bind_signal(sl.phys_sig, sl.phys_lsb + (bit_range.first - sl.child_lsb), bit_range.second);
        return OkStatus();
      }
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unsupported split inout alias terminal", expr.loc));
  }

  // Case B2: Packed `SimSignal` (scalar, 1D vector, or multi-dimensional packed array).
  if (const auto sig_opt = LookupScopeSignal(sidx, root_id->name); sig_opt.has_value()) {
    const SignalId sid = *sig_opt;
    const ir::SimSignal& sig = design_.signals[sid.Index()];
    const lang::ResolvedType* rt = FindSignalType(sid);
    SVPP_ASSIGN_OR_RETURN(
        const auto bit_range,
        ResolvePackedSelectRange(rt, sig.width, sig.msb, sig.lsb, indices, outer_slice, eval_i64,
                                 eval_indexed_w, expr.loc));
    bind_signal(sid, bit_range.first, bit_range.second);
    return OkStatus();
  }

  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("unknown terminal/alias signal '{}'", root_id->name), expr.loc));
}

SignalId Lowerer::EnsureArrayElemNetBridge(ArrayId aid, uint32_t linear_idx, SourceLoc loc) {
  for (const ir::ArrayElemNetBridgeIR& existing : design_.gate_switch.array_bridges) {
    if (existing.array == aid && existing.linear_index == linear_idx) {
      return existing.proxy_signal;
    }
  }
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  const lang::ResolvedType* elem_rt = FindArrayElemType(aid);
  NetKind elem_nk = arr.net_kind;
  if (elem_nk == NetKind::kVar && elem_rt != nullptr) {
    elem_nk = ConvertNetKind(elem_rt->net_kind);
  }
  if (elem_nk == NetKind::kVar) {
    elem_nk = NetKind::kWire;
  }
  const ScopeId arr_scope = arr.scope;
  const uint32_t elem_w = arr.elem_width;
  const int32_t elem_msb = (elem_w > 0u) ? static_cast<int32_t>(elem_w - 1u) : 0;
  const bool elem_signed = arr.elem_signed;
  const bool elem_4s = arr.elem_four_state;
  const Logic4 elem_init = arr.elem_init;
  const SignalId proxy_sig(static_cast<uint32_t>(design_.signals.size()));
  const std::string proxy_name = fmt::format("__arr_alias_{}_{}", aid.raw, linear_idx);
  design_.signals.push_back(ir::SimSignal{
      .id = proxy_sig,
      .scope = arr_scope,
      .name = proxy_name,
      .full_path = fmt::format("{}.{}", design_.scopes[arr_scope.Index()].full_path, proxy_name),
      .width = elem_w,
      .msb = elem_msb,
      .lsb = 0,
      .is_signed = elem_signed,
      .four_state = elem_4s,
      .net_kind = elem_nk,
      .init_val = elem_init,
      .backing_net = NetId::Invalid(),
      .loc = loc,
  });
  const NetId proxy_net = EnsureBackingNet(proxy_sig);
  const ir::NetDriverTarget ndt = AllocNetDriver(proxy_sig, 0u, elem_w, loc);
  design_.gate_switch.array_bridges.push_back(ir::ArrayElemNetBridgeIR{
      .array = aid,
      .linear_index = linear_idx,
      .proxy_signal = proxy_sig,
      .proxy_net = proxy_net,
      .array_driver = ndt.driver,
  });
  return proxy_sig;
}

bool Lowerer::LvalHasNetDriverTarget(const ir::IrLvalue& lv) const noexcept {
  if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target); sl != nullptr) {
    return sl->signal.IsValid() && design_.signals[sl->signal.Index()].backing_net.IsValid();
  }
  if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>(lv.target); al != nullptr) {
    return al->array.IsValid() && design_.arrays[al->array.Index()].net_kind != NetKind::kVar;
  }
  if (const auto* cl = std::get_if<ir::ConcatLval>(&lv.target); cl != nullptr) {
    for (const ir::IrLvalue& part : cl->parts) {
      if (LvalHasNetDriverTarget(part)) {
        return true;
      }
    }
  }
  return false;
}

std::optional<ir::NetDriverTarget> Lowerer::TryAllocNetDriverForLval(const ir::IrLvalue& lv,
                                                                     SourceLoc loc) {
  if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target); sl != nullptr) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    if (s.backing_net.IsValid() && (!sl->slice.has_value() || (sl->slice->parent == nullptr &&
                                                               sl->slice->lsb_expr == nullptr))) {
      const uint32_t slice_lsb = sl->slice.has_value() ? sl->slice->lsb : 0u;
      const uint32_t width = sl->slice.has_value() ? sl->slice->width : s.width;
      return AllocNetDriver(sl->signal, slice_lsb, width, loc);
    }
    return std::nullopt;
  }
  if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>(lv.target); al != nullptr) {
    const ir::SimArray& arr = design_.arrays[al->array.Index()];
    if (arr.net_kind == NetKind::kVar || al->indices.size() != arr.dims.size()) {
      return std::nullopt;
    }
    if (al->slice.has_value() && (al->slice->parent != nullptr || al->slice->lsb_expr != nullptr)) {
      return std::nullopt;
    }
    uint32_t linear_idx = 0u;
    for (size_t d = 0u; d < arr.dims.size(); ++d) {
      if (al->indices[d] == nullptr) {
        return std::nullopt;
      }
      const auto* ce = std::get_if<ir::ConstExpr>(&al->indices[d]->node);
      if (ce == nullptr || !ce->value.IsKnown()) {
        return std::nullopt;
      }
      const auto idx_u64 = ce->value.Resize(64u, ce->value.IsSigned()).ToU64();
      if (!idx_u64.has_value()) {
        return std::nullopt;
      }
      const auto norm = arr.NormalizeIndex(d, static_cast<int64_t>(*idx_u64));
      if (!norm.has_value()) {
        return std::nullopt;
      }
      linear_idx = linear_idx * arr.dims[d].count + *norm;
    }
    const SignalId proxy_sig = EnsureArrayElemNetBridge(al->array, linear_idx, loc);
    const uint32_t slice_lsb = al->slice.has_value() ? al->slice->lsb : 0u;
    const uint32_t width = al->slice.has_value() ? al->slice->width : arr.elem_width;
    return AllocNetDriver(proxy_sig, slice_lsb, width, loc);
  }
  return std::nullopt;
}

void Lowerer::EmitSignalAlias(size_t ctx_idx, const std::string& name, SignalId target, NetKind nk,
                              bool is_port, bool is_input_port, bool is_inout) {
  const ScopeId sc_id = scopes_[ctx_idx].scope_id;
  const std::string full_path = JoinHierPath(design_.scopes[sc_id.Index()].full_path, name);
  if (design_.FindSignalAlias(full_path).has_value() || design_.FindSignal(full_path).has_value()) {
    return;
  }
  const auto alias_idx = static_cast<uint32_t>(design_.signal_aliases.size());
  design_.signal_aliases.push_back(ir::SimSignalAlias{
      .scope = sc_id,
      .name = name,
      .full_path = full_path,
      .target = target,
      .net_kind = nk,
      .is_port = is_port,
      .is_input_port = is_input_port,
      .is_inout = is_inout,
      .ip_protected = false,
  });
  design_.scopes[sc_id.Index()].signal_aliases.push_back(alias_idx);
  design_.InsertSignalAliasPath(alias_idx);
}

void Lowerer::RegisterDriverStrengthDelay(NetId net, DriverId driver, SignalId direct_sig,
                                          ProcessId proc, ScopeId scope, std::string prim_name,
                                          const lang::DriveStrengthSpec& drive_str,
                                          ir::DelayTuple delays, double scale) {
  const ir::DriveStrengthPair pair = ConvertDriveStrengthPair(drive_str);
  const bool has_str = !drive_str.Empty() && !pair.IsDefaultStrong();
  const bool has_del = !delays.Empty();
  if (!has_str && !has_del) {
    return;
  }
  const size_t idx = design_.gate_switch.driver_meta.size();
  design_.gate_switch.driver_meta.push_back(ir::DriverStrengthDelayIR{
      .net = net,
      .driver = driver,
      .direct_signal = direct_sig,
      .proc = proc,
      .scope = scope,
      .prim_name = std::move(prim_name),
      .strength = pair,
      .delays = std::move(delays),
      .unit_to_precision_scale = scale,
      .has_strength = has_str,
      .has_delay = has_del,
  });
  if (net.IsValid() && driver.IsValid()) {
    design_.gate_switch.driver_meta_by_key.emplace(ir::GateSwitchIR::MakeDriverKey(net, driver),
                                                   idx);
  }
  if (proc.IsValid()) {
    design_.gate_switch.driver_meta_by_proc.emplace(proc.raw, idx);
  }
}

Status Lowerer::LowerSwitchOrPullInst(size_t sidx, const lang::GateInstDecl& gate) {
  const ScopeContext& ctx = scopes_[sidx];
  const double scale = ScopeUnitToPrecisionScale(design_, ctx.scope_id);

  // 1. IEEE 1800-2023 §28.10 `pullup` / `pulldown`.
  if (gate.kind == lang::GateKind::kPull) {
    if (gate.terminals.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "pull primitive requires 1 terminal", gate.loc));
    }
    const bool is_pullup = (gate.primitive_kw == "pullup");
    ir::SignalBitRef target;
    SVPP_RETURN_IF_ERROR(
        ResolveSignalBitRef(sidx, *gate.terminals[0], /*ensure_net=*/true, target));
    const ir::NetDriverTarget ndt =
        AllocNetDriver(target.signal, target.lsb, target.width, gate.loc);
    target.net = ndt.net;
    const ir::StrengthLevel str =
        is_pullup ? ConvertDriveStrength(gate.drive_strength.strength1, ir::StrengthLevel::kPull)
                  : ConvertDriveStrength(gate.drive_strength.strength0, ir::StrengthLevel::kPull);
    design_.gate_switch.pulls.push_back(ir::PullPrimitiveIR{
        .is_pullup = is_pullup,
        .scope = ctx.scope_id,
        .inst_name = gate.inst_name.empty() ? gate.primitive_kw : gate.inst_name,
        .target = target,
        .driver = ndt.driver,
        .strength = str,
        .loc = gate.loc,
    });
    return OkStatus();
  }

  // 2. MOS (`nmos`/`pmos`/`cmos`/`r*`) and Passive (`tran*`/`rtran*`) switches.
  const auto sk_opt = ParseSwitchPrimKind(gate.primitive_kw);
  if (!sk_opt.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("unknown switch primitive '{}'", gate.primitive_kw), gate.loc));
  }
  const ir::SwitchPrimKind sk = *sk_opt;
  const bool is_bidi = ir::IsPassiveBidiSwitch(sk);
  const bool is_cmos = (sk == ir::SwitchPrimKind::kCmos || sk == ir::SwitchPrimKind::kRcmos);
  const bool has_ctrl = (sk != ir::SwitchPrimKind::kTran && sk != ir::SwitchPrimKind::kRtran);
  const size_t min_terms = is_cmos ? 4u : (has_ctrl ? 3u : 2u);
  if (gate.terminals.size() < min_terms) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("switch primitive '{}' requires {} terminals", gate.primitive_kw, min_terms),
        gate.loc));
  }

  ir::SwitchPrimitiveIR sw;
  sw.kind = sk;
  sw.scope = ctx.scope_id;
  sw.inst_name = gate.inst_name.empty() ? gate.primitive_kw : gate.inst_name;
  sw.loc = gate.loc;
  sw.delays = ExtractDelayTupleAfterLoc(gate.loc, sidx, /*stop_at_lparen_non_strength=*/true);
  sw.unit_to_precision_scale = scale;

  SVPP_RETURN_IF_ERROR(
      ResolveSignalBitRef(sidx, *gate.terminals[0], /*ensure_net=*/true, sw.term_a));

  // Helper to resolve a signal or arbitrary expression (synthesizing a temp net if needed).
  auto resolve_expr_ref = [&](const lang::Expr& expr, size_t idx_tag,
                              bool ensure_net) -> Result<ir::SignalBitRef> {
    ir::SignalBitRef ref;
    if (ResolveSignalBitRef(sidx, expr, ensure_net, ref).has_value()) {
      return ref;
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered, LowerExpr(expr, sidx, nullptr, nullptr, ""));
    const uint32_t w = std::max<uint32_t>(1u, InferAstExprWidth(expr, sidx, nullptr));
    const SignalId tmp_id(static_cast<uint32_t>(design_.signals.size()));
    const std::string tmp_name =
        fmt::format("__sw_term_{}_{}_{}", sidx, design_.gate_switch.switches.size(), idx_tag);
    design_.signals.push_back(ir::SimSignal{
        .id = tmp_id,
        .scope = ctx.scope_id,
        .name = tmp_name,
        .full_path = fmt::format("{}.{}", design_.scopes[ctx.scope_id.Index()].full_path, tmp_name),
        .width = w,
        .is_signed = false,
        .four_state = true,
        .net_kind = NetKind::kWire,
        .init_val = Logic4::AllX(w, false),
    });
    AddDirectContAssign(ctx.scope_id, tmp_id, std::move(lowered), gate.loc);
    return ir::SignalBitRef{.signal = tmp_id, .net = NetId::Invalid(), .lsb = 0, .width = w};
  };

  if (is_bidi) {
    SVPP_RETURN_IF_ERROR(
        ResolveSignalBitRef(sidx, *gate.terminals[1], /*ensure_net=*/true, sw.term_b));
  } else {
    SVPP_ASSIGN_OR_RETURN(sw.term_b, resolve_expr_ref(*gate.terminals[1], 99u, false));
  }

  if (has_ctrl) {
    SVPP_ASSIGN_OR_RETURN(ir::SignalBitRef cn, resolve_expr_ref(*gate.terminals[2], 0u, false));
    sw.ctrl_n = cn;
  }
  if (is_cmos) {
    SVPP_ASSIGN_OR_RETURN(ir::SignalBitRef cp, resolve_expr_ref(*gate.terminals[3], 1u, false));
    sw.ctrl_p = cp;
  }

  sw.width = std::min(sw.term_a.width, sw.term_b.width);
  if (gate.array_range.has_value() && gate.array_range->msb != nullptr &&
      gate.array_range->lsb != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*gate.array_range->msb, sidx));
    SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*gate.array_range->lsb, sidx));
    sw.width = static_cast<uint32_t>(std::abs(hi - lo) + 1);
  }

  if (!is_bidi) {
    const ir::NetDriverTarget ndt =
        AllocNetDriver(sw.term_a.signal, sw.term_a.lsb, sw.width, gate.loc);
    sw.term_a.net = ndt.net;
    sw.out_driver = ndt.driver;
  } else {
    // Ensure both passive terminals have backing nets so switch network graph tracks them.
    if (sw.term_a.signal.IsValid()) {
      sw.term_a.net = EnsureBackingNet(sw.term_a.signal);
    }
    if (sw.term_b.signal.IsValid()) {
      sw.term_b.net = EnsureBackingNet(sw.term_b.signal);
    }
  }

  design_.gate_switch.switches.push_back(std::move(sw));
  return OkStatus();
}

Status Lowerer::LowerScopeAliases(size_t sidx) {
  const ScopeContext& ctx = scopes_[sidx];
  const lang::ElaboratedInstance& elab = *ctx.elab;
  const auto& aliases = elab.Aliases();
  const auto& alias_gen_ctxs = elab.AliasGenCtxs();
  for (size_t ai = 0; ai < aliases.size(); ++ai) {
    const lang::AliasDecl* al = aliases[ai];
    if (al == nullptr || al->nets.size() < 2u) {
      continue;
    }
    const lang::GenerateContext* gctx =
        (ai < alias_gen_ctxs.size()) ? alias_gen_ctxs[ai].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, gctx, sidx);

    // Flatten each alias operand into ordered bit-slice segments (LSB-first).
    auto flatten_operand = [&](const lang::Expr& expr,
                               std::vector<ir::SignalBitRef>& parts) -> Status {
      if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
        // Concat `{hi, lo}` is MSB-first; collect LSB-first.
        for (size_t i = cat->elements.size(); i-- > 0u;) {
          ir::SignalBitRef ref;
          SVPP_RETURN_IF_ERROR(
              ResolveSignalBitRef(sidx, *cat->elements[i], /*ensure_net=*/true, ref));
          if (ref.signal.IsValid()) {
            ref.net = EnsureBackingNet(ref.signal);
          }
          parts.push_back(ref);
        }
        return OkStatus();
      }
      ir::SignalBitRef ref;
      SVPP_RETURN_IF_ERROR(ResolveSignalBitRef(sidx, expr, /*ensure_net=*/true, ref));
      if (ref.signal.IsValid()) {
        ref.net = EnsureBackingNet(ref.signal);
      }
      parts.push_back(ref);
      return OkStatus();
    };

    std::vector<std::vector<ir::SignalBitRef>> operand_parts(al->nets.size());
    uint32_t total_width = UINT32_MAX;
    for (size_t i = 0; i < al->nets.size(); ++i) {
      SVPP_RETURN_IF_ERROR(flatten_operand(*al->nets[i], operand_parts[i]));
      uint32_t w = 0;
      for (const auto& p : operand_parts[i]) {
        w += p.width;
      }
      total_width = std::min(total_width, w);
    }
    if (total_width == 0u || total_width == UINT32_MAX) {
      continue;
    }

    // Fast path: every operand is a single contiguous slice of the same width.
    bool all_single = true;
    for (const auto& op : operand_parts) {
      if (op.size() != 1u) {
        all_single = false;
        break;
      }
    }
    if (all_single) {
      ir::NetAliasIR na;
      na.scope = ctx.scope_id;
      na.width = total_width;
      na.loc = al->loc;
      for (const auto& op : operand_parts) {
        ir::SignalBitRef r = op[0];
        r.width = total_width;
        na.members.push_back(r);
      }
      design_.gate_switch.aliases.push_back(std::move(na));
    } else {
      // Bit-by-bit pairing for concatenated aliases (`alias {hi, lo} = bus;`).
      auto bit_ref_at = [](const std::vector<ir::SignalBitRef>& parts,
                           uint32_t bit) -> ir::SignalBitRef {
        uint32_t off = 0;
        for (const auto& p : parts) {
          if (bit < off + p.width) {
            return ir::SignalBitRef{
                .signal = p.signal,
                .net = p.net,
                .lsb = p.lsb + (bit - off),
                .width = 1u,
            };
          }
          off += p.width;
        }
        return ir::SignalBitRef{};
      };
      for (uint32_t b = 0; b < total_width; ++b) {
        ir::NetAliasIR na;
        na.scope = ctx.scope_id;
        na.width = 1u;
        na.loc = al->loc;
        for (const auto& op : operand_parts) {
          na.members.push_back(bit_ref_at(op, b));
        }
        design_.gate_switch.aliases.push_back(std::move(na));
      }
    }
  }
  return OkStatus();
}

void Lowerer::LowerNetStrengthAndDelays() {
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    const double scale = ScopeUnitToPrecisionScale(design_, ctx.scope_id);
    for (const auto& [name, sid] : ctx.signals) {
      const ir::SimSignal& sig = design_.signals[sid.Index()];
      if (sig.scope != ctx.scope_id || sig.net_kind == NetKind::kVar) {
        continue;
      }
      const auto* rt = ctx.FindDirectSignalType(name);
      const lang::ChargeStrength cs =
          (rt != nullptr) ? rt->charge_strength : lang::ChargeStrength::kNone;
      SourceLoc decl_loc = sig.loc;
      if (decl_loc.IsKnown()) {
        if (const auto lit = token_idx_by_loc_.find(PackLocKey(decl_loc));
            lit != token_idx_by_loc_.end()) {
          int depth = 0;
          for (size_t back = lit->second; back > 0u;) {
            const std::string& prev_tx = tokens_[--back].text;
            if (prev_tx == ")") {
              ++depth;
            } else if (prev_tx == "(" && depth > 0) {
              --depth;
            } else if (depth == 0 && (prev_tx == ";" || prev_tx == "begin" || prev_tx == "end")) {
              break;
            } else if (depth == 0 && IsNetDeclKw(prev_tx)) {
              decl_loc = tokens_[back].loc;
              break;
            }
          }
        }
      }
      ir::DelayTuple net_del =
          ExtractDelayTupleAfterLoc(decl_loc, sidx, /*stop_at_lparen_non_strength=*/false);
      const bool is_trireg = (sig.net_kind == NetKind::kTrireg);
      if (!is_trireg && net_del.Empty()) {
        continue;
      }
      const NetId nid = EnsureBackingNet(sid);
      ir::NetStrengthDelayIR meta;
      meta.net = nid;
      meta.signal = sid;
      meta.charge_strength = ConvertChargeStrength(cs);
      meta.unit_to_precision_scale = scale;
      if (is_trireg && net_del.values.size() >= 3u) {
        // IEEE 1800-2023 §6.6.4.1: 3rd delay on `trireg #(rise, fall, decay)` is charge decay.
        meta.has_trireg_decay = true;
        meta.trireg_decay = net_del.values[2];
        ir::DelayTuple rf{.values = {net_del.values[0], net_del.values[1]}};
        if (rf.values[0].Select(ir::MtmCorner::kTyp) > 0.0 ||
            rf.values[1].Select(ir::MtmCorner::kTyp) > 0.0) {
          meta.net_delay = std::move(rf);
          meta.has_net_delay = true;
        }
      } else if (!net_del.Empty()) {
        meta.net_delay = std::move(net_del);
        meta.has_net_delay = true;
      }
      const size_t idx = design_.gate_switch.net_meta.size();
      design_.gate_switch.net_meta.push_back(std::move(meta));
      design_.gate_switch.net_meta_by_net.insert_or_assign(nid.raw, idx);
    }
  }
}

void Lowerer::AttachUdpDelaysAndNets() {
  for (ir::UdpInstanceIR& inst : design_.gls.udp_instances) {
    if (inst.output_sig.IsValid() &&
        design_.signals[inst.output_sig.Index()].net_kind != NetKind::kVar) {
      const ir::NetDriverTarget ndt =
          AllocNetDriver(inst.output_sig, 0u, 1u, design_.signals[inst.output_sig.Index()].loc);
      inst.output_net = ndt.net;
      inst.output_driver = ndt.driver;
    }
  }
}

}  // namespace svpp::frontend::detail
