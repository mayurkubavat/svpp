// =============================================================================
// lower_gate_switch.cpp — IEEE 1800-2023 §6.6 / §10.11 / §28 Gate, Switch,
//                         Strength, Trireg, Delay & Alias Lowering
// =============================================================================
//
// Lowers:
//   1. Directed MOS switches (`nmos`, `pmos`, `cmos`, `rnmos`, `rpmos`, `rcmos`)
//   2. Bidirectional passive switches (`tran`, `rtran`, `tranif0`, `tranif1`,
//      `rtranif0`, `rtranif1`)
//   3. Pull sources (`pullup`, `pulldown`) with explicit or default Pull strength
//   4. 8-level drive strengths `(strength0, strength1)` on logic/tri gates and
//      continuous assignments
//   5. `#d`, `#(rise, fall)`, `#(rise, fall, turnoff/decay)` (including
//      `min:typ:max` triplets) on gates, switches, continuous assigns, nets,
//      and `trireg (small|medium|large)` capacitive charge storage/decay
//   6. IEEE 1800-2023 §10.11 net `alias a = b [= c ...];` statements
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

[[nodiscard]] ir::StrengthLevel ConvertDriveStrength(lang::DriveStrength ds,
                                                     ir::StrengthLevel fallback) noexcept {
  switch (ds) {
    case lang::DriveStrength::kNone:
      return fallback;
    case lang::DriveStrength::kSupply0:
    case lang::DriveStrength::kSupply1:
      return ir::StrengthLevel::kSupply;
    case lang::DriveStrength::kStrong0:
    case lang::DriveStrength::kStrong1:
      return ir::StrengthLevel::kStrong;
    case lang::DriveStrength::kPull0:
    case lang::DriveStrength::kPull1:
      return ir::StrengthLevel::kPull;
    case lang::DriveStrength::kWeak0:
    case lang::DriveStrength::kWeak1:
      return ir::StrengthLevel::kWeak;
    case lang::DriveStrength::kHighz0:
    case lang::DriveStrength::kHighz1:
      return ir::StrengthLevel::kHighZ;
  }
  return fallback;
}

[[nodiscard]] ir::DriveStrengthPair ConvertDriveStrengthPair(
    const lang::DriveStrengthSpec& spec) noexcept {
  return ir::DriveStrengthPair{
      .s0 = ConvertDriveStrength(spec.strength0, ir::StrengthLevel::kStrong),
      .s1 = ConvertDriveStrength(spec.strength1, ir::StrengthLevel::kStrong),
  };
}

[[nodiscard]] ir::StrengthLevel ConvertChargeStrength(lang::ChargeStrength cs) noexcept {
  switch (cs) {
    case lang::ChargeStrength::kSmall:
      return ir::StrengthLevel::kSmall;
    case lang::ChargeStrength::kMedium:
    case lang::ChargeStrength::kNone:
      return ir::StrengthLevel::kMedium;
    case lang::ChargeStrength::kLarge:
      return ir::StrengthLevel::kLarge;
  }
  return ir::StrengthLevel::kMedium;
}

[[nodiscard]] std::optional<ir::SwitchPrimKind> ParseSwitchPrimKind(std::string_view kw) noexcept {
  static constexpr std::array<std::pair<std::string_view, ir::SwitchPrimKind>, 12> kTable = {{
      {"nmos", ir::SwitchPrimKind::kNmos},
      {"pmos", ir::SwitchPrimKind::kPmos},
      {"cmos", ir::SwitchPrimKind::kCmos},
      {"rnmos", ir::SwitchPrimKind::kRnmos},
      {"rpmos", ir::SwitchPrimKind::kRpmos},
      {"rcmos", ir::SwitchPrimKind::kRcmos},
      {"tran", ir::SwitchPrimKind::kTran},
      {"rtran", ir::SwitchPrimKind::kRtran},
      {"tranif0", ir::SwitchPrimKind::kTranif0},
      {"tranif1", ir::SwitchPrimKind::kTranif1},
      {"rtranif0", ir::SwitchPrimKind::kRtranif0},
      {"rtranif1", ir::SwitchPrimKind::kRtranif1},
  }};
  for (const auto& [name, kind] : kTable) {
    if (name == kw) {
      return kind;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<double> ParseTokenNumber(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  std::string tmp;
  tmp.reserve(text.size());
  for (char c : text) {
    if (c != '_') {
      tmp.push_back(c);
    }
  }
  char* end = nullptr;
  const double v = std::strtod(tmp.c_str(), &end);
  if (end == tmp.c_str() || *end != '\0' || !std::isfinite(v)) {
    return std::nullopt;
  }
  return v;
}

[[nodiscard]] uint64_t PackLocKey(SourceLoc loc) noexcept {
  return (static_cast<uint64_t>(loc.file & 0xFFFFFu) << 44u) |
         (static_cast<uint64_t>(loc.line & 0xFFFFFFu) << 20u) |
         static_cast<uint64_t>(loc.column & 0xFFFFFu);
}

[[nodiscard]] std::optional<double> ParseDelayScalar(std::span<const lang::Token> toks, size_t& pos,
                                                     size_t limit,
                                                     const lang::ElaboratedInstance* elab) {
  if (pos >= limit) {
    return std::nullopt;
  }
  double sign = 1.0;
  if (toks[pos].text == "-") {
    sign = -1.0;
    ++pos;
  } else if (toks[pos].text == "+") {
    ++pos;
  }
  if (pos >= limit) {
    return std::nullopt;
  }
  if (const auto num = ParseTokenNumber(toks[pos].text); num.has_value()) {
    ++pos;
    return sign * (*num);
  }
  if (elab != nullptr && toks[pos].kind == lang::TokenKind::kIdent) {
    if (const auto pit = elab->params.find(toks[pos].text); pit != elab->params.end()) {
      if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
        if (const auto uv = lv->ToU64(); uv.has_value()) {
          ++pos;
          return sign * static_cast<double>(*uv);
        }
      } else if (const auto* dv = std::get_if<double>(&pit->second);
                 dv != nullptr && std::isfinite(*dv)) {
        ++pos;
        return sign * (*dv);
      }
    }
  }
  return std::nullopt;
}

[[nodiscard]] ir::DelayTriplet ParseDelayTripletTokens(std::span<const lang::Token> toks,
                                                       size_t& pos, size_t limit,
                                                       const lang::ElaboratedInstance* elab) {
  const auto v0 = ParseDelayScalar(toks, pos, limit, elab);
  if (!v0.has_value()) {
    return ir::DelayTriplet{};
  }
  if (pos < limit && toks[pos].text == ":") {
    ++pos;
    const auto v1 = ParseDelayScalar(toks, pos, limit, elab);
    std::optional<double> v2;
    if (pos < limit && toks[pos].text == ":") {
      ++pos;
      v2 = ParseDelayScalar(toks, pos, limit, elab);
    }
    return ir::DelayTriplet{.min_val = v0, .typ_val = v1, .max_val = v2};
  }
  return ir::DelayTriplet::Single(*v0);
}

[[nodiscard]] ir::DelayTuple ParseHashDelayAt(std::span<const lang::Token> toks, size_t hash_idx,
                                              const lang::ElaboratedInstance* elab) {
  ir::DelayTuple tup;
  size_t pos = hash_idx + 1u;
  if (pos >= toks.size()) {
    return tup;
  }
  if (toks[pos].text == "(") {
    ++pos;
    size_t depth = 1;
    size_t end = pos;
    while (end < toks.size() && depth > 0u) {
      if (toks[end].text == "(") {
        ++depth;
      } else if (toks[end].text == ")") {
        --depth;
        if (depth == 0u) {
          break;
        }
      }
      ++end;
    }
    while (pos < end) {
      if (toks[pos].text == "(") {
        ++pos;
        ir::DelayTriplet tri = ParseDelayTripletTokens(toks, pos, end, elab);
        if (tri.HasAny()) {
          tup.values.push_back(tri);
        }
        while (pos < end && toks[pos].text != ")") {
          ++pos;
        }
        if (pos < end && toks[pos].text == ")") {
          ++pos;
        }
      } else {
        ir::DelayTriplet tri = ParseDelayTripletTokens(toks, pos, end, elab);
        if (tri.HasAny()) {
          tup.values.push_back(tri);
        } else {
          ++pos;
        }
      }
      if (pos < end && toks[pos].text == ",") {
        ++pos;
      }
    }
    return tup;
  }
  ir::DelayTriplet tri = ParseDelayTripletTokens(toks, pos, toks.size(), elab);
  if (tri.HasAny()) {
    tup.values.push_back(tri);
  }
  return tup;
}

[[nodiscard]] bool IsStrengthKw(std::string_view s) noexcept {
  static constexpr std::array<std::string_view, 13> kKws = {
      "supply0", "supply1", "strong0", "strong1", "pull0",  "pull1", "weak0",
      "weak1",   "highz0",  "highz1",  "small",   "medium", "large"};
  return std::ranges::find(kKws, s) != kKws.end();
}

[[nodiscard]] bool IsNetDeclKw(std::string_view s) noexcept {
  static constexpr std::array<std::string_view, 13> kKws = {
      "wire",  "tri",    "tri0",    "tri1",    "wand",  "wor",         "triand",
      "trior", "trireg", "supply0", "supply1", "uwire", "interconnect"};
  return std::ranges::find(kKws, s) != kKws.end();
}

void SkipBalanced(std::span<const lang::Token> toks, size_t& pos, size_t limit,
                  std::string_view open_ch, std::string_view close_ch) noexcept {
  int depth = 1;
  ++pos;
  while (pos < limit && depth > 0) {
    if (toks[pos].text == open_ch) {
      ++depth;
    } else if (toks[pos].text == close_ch) {
      --depth;
    }
    ++pos;
  }
}

[[nodiscard]] double ScopeUnitToPrecisionScale(const ir::SimDesign& design,
                                               ScopeId scope_id) noexcept {
  const ir::SimScope& sc = design.scopes[scope_id.Index()];
  const int32_t scope_unit = sc.has_timescale ? sc.timescale.unit_exp : design.timescale.unit_exp;
  const int32_t exp_diff = scope_unit - design.timescale.precision_exp;
  return std::pow(10.0, static_cast<double>(exp_diff));
}

}  // namespace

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

  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (const auto ait = ctx.inout_aliases.find(id->name);
        ait != ctx.inout_aliases.end() && !ait->second.empty()) {
      const InoutSlice& sl = ait->second[0];
      bind_signal(sl.phys_sig, sl.phys_lsb, sl.width);
      return OkStatus();
    }
    if (const auto sit = ctx.signals.find(id->name); sit != ctx.signals.end()) {
      const ir::SimSignal& sig = design_.signals[sit->second.Index()];
      bind_signal(sit->second, 0u, sig.width);
      return OkStatus();
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("unknown terminal/alias signal '{}'", id->name),
                                       expr.loc));
  }

  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    const auto* bid = std::get_if<lang::IdentExpr>(&ix->base->node);
    if (bid == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "unsupported indexed terminal expression", expr.loc));
    }
    SVPP_ASSIGN_OR_RETURN(const int64_t bit, EvalStaticI64(*ix->index, sidx));
    if (const auto ait = ctx.inout_aliases.find(bid->name);
        ait != ctx.inout_aliases.end() && !ait->second.empty()) {
      int32_t base_min = 0;
      if (const auto tit = ctx.signal_types.find(bid->name); tit != ctx.signal_types.end()) {
        base_min = std::min(tit->second.msb, tit->second.lsb);
      }
      const auto rel = static_cast<uint32_t>(std::abs(bit - base_min));
      for (const InoutSlice& sl : ait->second) {
        if (rel >= sl.child_lsb && rel < sl.child_lsb + sl.width) {
          bind_signal(sl.phys_sig, sl.phys_lsb + (rel - sl.child_lsb), 1u);
          return OkStatus();
        }
      }
    }
    if (const auto sit = ctx.signals.find(bid->name); sit != ctx.signals.end()) {
      const ir::SimSignal& sig = design_.signals[sit->second.Index()];
      const auto rel =
          static_cast<uint32_t>(std::abs(bit - static_cast<int64_t>(std::min(sig.msb, sig.lsb))));
      bind_signal(sit->second, rel, 1u);
      return OkStatus();
    }
  }

  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    const auto* bid = std::get_if<lang::IdentExpr>(&sl->base->node);
    if (bid != nullptr && sl->lhs != nullptr && sl->rhs != nullptr) {
      SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*sl->lhs, sidx));
      SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*sl->rhs, sidx));
      const auto w = static_cast<uint32_t>(std::abs(hi - lo) + 1);
      const int64_t min_idx = std::min(hi, lo);
      if (const auto sit = ctx.signals.find(bid->name); sit != ctx.signals.end()) {
        const ir::SimSignal& sig = design_.signals[sit->second.Index()];
        const auto rel = static_cast<uint32_t>(
            std::abs(min_idx - static_cast<int64_t>(std::min(sig.msb, sig.lsb))));
        bind_signal(sit->second, rel, w);
        return OkStatus();
      }
    }
  }

  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported switch or alias terminal", expr.loc));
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
  for (const lang::AliasDecl* al : elab.aliases) {
    if (al == nullptr || al->nets.size() < 2u) {
      continue;
    }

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
      if (sig.net_kind == NetKind::kVar) {
        continue;
      }
      const auto tit = ctx.signal_types.find(name);
      const lang::ChargeStrength cs = (tit != ctx.signal_types.end()) ? tit->second.charge_strength
                                                                      : lang::ChargeStrength::kNone;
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
