/**
 * @file lower_clocking_bind.cpp
 * @brief Clocking block registration (`RegisterAllClockingBlocksEnhanced`) and
 * clocking/instance-array expression lowering.
 */
// =============================================================================
// lower_clocking_bind.cpp — Lowering for §14 Clocking Blocks, Events & Cycle Delays
// =============================================================================

#include <fmt/format.h>

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

struct ParsedSkew {
  uint64_t ticks = 0;
  bool is_zero_explicit = false;
  bool is_1step = false;
};

ParsedSkew ParseSkewDetail(std::string_view text, const ir::TimescaleInfo& ts) {
  ParsedSkew out;
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
    text.remove_prefix(1);
  }
  if (!text.empty() && text.front() == '#') {
    text.remove_prefix(1);
  }
  if (text.empty() || text == "1step") {
    out.is_1step = true;
    return out;
  }
  size_t digits = 0;
  while (digits < text.size() &&
         (std::isdigit(static_cast<unsigned char>(text[digits])) || text[digits] == '.')) {
    ++digits;
  }
  if (digits == 0u) {
    out.is_1step = true;
    return out;
  }
  const double num = std::strtod(std::string(text.substr(0, digits)).c_str(), nullptr);
  const std::string_view unit = text.substr(digits);
  if (num <= 0.0) {
    out.ticks = 0u;
    out.is_zero_explicit = true;
    return out;
  }
  int32_t lit_exp = ts.unit_exp;
  if (unit == "s") {
    lit_exp = 0;
  } else if (unit == "ms") {
    lit_exp = -3;
  } else if (unit == "us") {
    lit_exp = -6;
  } else if (unit == "ns") {
    lit_exp = -9;
  } else if (unit == "ps") {
    lit_exp = -12;
  } else if (unit == "fs") {
    lit_exp = -15;
  }
  const int32_t exp_diff = lit_exp - ts.precision_exp;
  double ticks_d = num;
  if (exp_diff > 0) {
    for (int32_t i = 0; i < exp_diff; ++i) {
      ticks_d *= 10.0;
    }
  } else if (exp_diff < 0) {
    for (int32_t i = 0; i < -exp_diff; ++i) {
      ticks_d *= 0.1;
    }
  }
  out.ticks = static_cast<uint64_t>(std::llround(ticks_d));
  out.is_zero_explicit = (out.ticks == 0u);
  return out;
}

ir::IrEdge ConvertEventEdge(lang::EdgeKind edge) noexcept {
  switch (edge) {
    case lang::EdgeKind::kNegedge:
      return ir::IrEdge::kNegedge;
    case lang::EdgeKind::kEdge:
      return ir::IrEdge::kEdge;
    case lang::EdgeKind::kPosedge:
      return ir::IrEdge::kPosedge;
    case lang::EdgeKind::kLevel:
      return ir::IrEdge::kLevel;
  }
  return ir::IrEdge::kPosedge;
}

std::optional<size_t> NormalizeArrayOffset(int32_t left, int32_t right, int64_t idx,
                                           size_t count) noexcept {
  if (left <= right) {
    if (idx < left || idx > right) {
      return std::nullopt;
    }
    const auto off = static_cast<size_t>(idx - left);
    return (off < count) ? std::optional<size_t>(off) : std::nullopt;
  }
  if (idx > left || idx < right) {
    return std::nullopt;
  }
  const auto off = static_cast<size_t>(left - idx);
  return (off < count) ? std::optional<size_t>(off) : std::nullopt;
}

}  // namespace

Status Lowerer::RegisterAllClockingBlocksEnhanced() {
  auto resolve_sig_in_scope = [&](size_t sidx, const lang::Expr* e) -> SignalId {
    if (e == nullptr) {
      return SignalId::Invalid();
    }
    const ScopeContext& ctx = scopes_[sidx];
    if (const auto* id = std::get_if<lang::IdentExpr>(&e->node); id != nullptr) {
      if (const auto sit = ctx.signals.find(id->name); sit != ctx.signals.end()) {
        return sit->second;
      }
      return SignalId::Invalid();
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&e->node); mem != nullptr) {
      if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node); bid != nullptr) {
        if (const auto cit = ctx.child_scopes.find(bid->name); cit != ctx.child_scopes.end()) {
          const ScopeContext& cctx = scopes_[cit->second];
          if (const auto sit = cctx.signals.find(mem->member); sit != cctx.signals.end()) {
            return sit->second;
          }
        }
      }
    }
    return SignalId::Invalid();
  };

  // Pass A: Register all clocking block definitions (non-ref).
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    const lang::ElaboratedInstance& elab = *ctx.elab;
    for (const lang::ClockingDecl* cb : elab.Clockings()) {
      if (cb->is_default_ref) {
        continue;
      }
      ir::SimClockingBlock ir_cb;
      ir_cb.name = cb->name;
      ir_cb.owner_scope = ctx.scope_id;
      ir_cb.is_default = cb->is_default;
      if (!cb->event.terms.empty()) {
        const auto& term = cb->event.terms[0];
        ir_cb.clock_edge = ConvertEventEdge(term.edge);
        ir_cb.clock_sig = resolve_sig_in_scope(sidx, term.expr.get());
        if (term.iff_expr != nullptr) {
          if (auto ie = LowerExpr(*term.iff_expr, sidx, nullptr, nullptr, ""); ie.has_value()) {
            ir_cb.iff_expr = std::shared_ptr<ir::IrExpr>(std::move(*ie));
          }
        }
      }
      const ParsedSkew def_in = ParseSkewDetail(cb->default_input_skew, design_.timescale);
      const ParsedSkew def_out = ParseSkewDetail(cb->default_output_skew, design_.timescale);
      ir_cb.input_skew = def_in.ticks;
      ir_cb.default_input_is_zero = def_in.is_zero_explicit;
      ir_cb.output_skew = def_out.ticks;

      for (const lang::ClockingSignalDecl& csig : cb->signals) {
        SignalId target_sid = SignalId::Invalid();
        if (csig.target_expr != nullptr) {
          target_sid = resolve_sig_in_scope(sidx, csig.target_expr.get());
        } else if (const auto sit = ctx.signals.find(csig.name); sit != ctx.signals.end()) {
          target_sid = sit->second;
        }
        if (!target_sid.IsValid()) {
          continue;
        }
        ir_cb.signals.emplace(csig.name, target_sid);
        const bool has_in_skew = !csig.skew_text.empty();
        if (csig.dir == lang::PortDir::kInput || csig.dir == lang::PortDir::kInout) {
          if (has_in_skew) {
            const ParsedSkew ps = ParseSkewDetail(csig.skew_text, design_.timescale);
            ir_cb.input_skews[csig.name] = ps.ticks;
            ir_cb.input_is_zero_skew[csig.name] = ps.is_zero_explicit;
          } else {
            ir_cb.input_skews[csig.name] = ir_cb.input_skew;
            ir_cb.input_is_zero_skew[csig.name] = ir_cb.default_input_is_zero;
          }
        }
        if (csig.dir == lang::PortDir::kOutput || csig.dir == lang::PortDir::kInout) {
          const std::string& otxt =
              (csig.dir == lang::PortDir::kInout && !csig.out_skew_text.empty())
                  ? csig.out_skew_text
                  : ((csig.dir == lang::PortDir::kOutput) ? csig.skew_text : csig.out_skew_text);
          ir_cb.output_skews[csig.name] =
              !otxt.empty() ? ParseSkewDetail(otxt, design_.timescale).ticks : ir_cb.output_skew;
        }
      }
      const auto cb_idx = static_cast<uint32_t>(design_.clockings.size());
      design_.clockings.push_back(std::move(ir_cb));
      if (cb->is_default) {
        if (scopes_[sidx].default_clocking_idx.has_value()) {
          const Error err = Error::Make(
              ErrorCode::kElaboration,
              "duplicate 'default clocking' declaration in the same scope (IEEE 1800-2023 §14.12)",
              cb->loc);
          if (!Recovering()) {
            return std::unexpected(err);
          }
          RecordLowerError(err);
        } else {
          scopes_[sidx].default_clocking_idx = cb_idx;
        }
      }
    }
  }

  if (design_.clockings.empty()) {
    return OkStatus();
  }

  std::unordered_map<uint32_t, uint32_t> first_clocking_by_scope;
  std::unordered_map<uint32_t, std::unordered_map<std::string, uint32_t>> clocking_by_scope_name;
  first_clocking_by_scope.reserve(design_.clockings.size());
  for (uint32_t i = 0; i < design_.clockings.size(); ++i) {
    const uint32_t owner_raw = design_.clockings[i].owner_scope.raw;
    first_clocking_by_scope.try_emplace(owner_raw, i);
    clocking_by_scope_name[owner_raw].try_emplace(design_.clockings[i].name, i);
  }

  // Pass B: Resolve `default clocking cb;` / `default clocking bus.cb;` reference declarations.
  for (ScopeContext& scope : scopes_) {
    const lang::ElaboratedInstance& elab = *scope.elab;
    for (const lang::ClockingDecl* cb : elab.Clockings()) {
      if (!cb->is_default_ref) {
        continue;
      }
      ScopeId target_scope = scope.scope_id;
      if (!cb->default_ref_scope.empty()) {
        if (const auto cit = scope.child_scopes.find(cb->default_ref_scope);
            cit != scope.child_scopes.end()) {
          target_scope = scopes_[cit->second].scope_id;
        }
      }
      if (const auto sit = clocking_by_scope_name.find(target_scope.raw);
          sit != clocking_by_scope_name.end()) {
        if (const auto nit = sit->second.find(cb->name); nit != sit->second.end()) {
          const uint32_t i = nit->second;
          if (scope.default_clocking_idx.has_value()) {
            const Error err = Error::Make(ErrorCode::kElaboration,
                                          "duplicate 'default clocking' declaration in the same "
                                          "scope (IEEE 1800-2023 §14.12)",
                                          cb->loc);
            if (!Recovering()) {
              return std::unexpected(err);
            }
            RecordLowerError(err);
          } else {
            scope.default_clocking_idx = i;
            design_.clockings[i].is_default = true;
          }
        }
      }
    }
  }

  // Pass C: Fallback default clocking for scopes without an explicit `default clocking`.
  for (ScopeContext& scope : scopes_) {
    if (scope.default_clocking_idx.has_value()) {
      continue;
    }
    if (const auto it = first_clocking_by_scope.find(scope.scope_id.raw);
        it != first_clocking_by_scope.end()) {
      scope.default_clocking_idx = it->second;
      continue;
    }
    for (const auto& [cname, ch_sidx] : scope.child_scopes) {
      (void)cname;
      const ScopeId ch_sid = scopes_[ch_sidx].scope_id;
      if (const auto it = first_clocking_by_scope.find(ch_sid.raw);
          it != first_clocking_by_scope.end()) {
        scope.default_clocking_idx = it->second;
        break;
      }
    }
  }
  return OkStatus();
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerClockingOrArrayExpr(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx) {
  // 1. Instance array element handle (`ifs[i]` -> `ScopeHandleIrExpr` or `ScopeArrayIndexIrExpr`).
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node);
      ix != nullptr && sidx.has_value()) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&ix->base->node); aid != nullptr) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto ait = ctx.instance_arrays.find(aid->name); ait != ctx.instance_arrays.end()) {
        const InstanceArrayCtx& arr = ait->second;
        if (auto cidx = EvalStaticI64(*ix->index, *sidx); cidx.has_value()) {
          if (auto off =
                  NormalizeArrayOffset(arr.left, arr.right, *cidx, arr.elem_scope_indices.size());
              off.has_value()) {
            const ScopeId esid = scopes_[arr.elem_scope_indices[*off]].scope_id;
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ScopeHandleIrExpr{.interface_scope = esid}, .loc = expr.loc});
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("interface array index {} out of range [{}:{}] on '{}'",
                                      *cidx, arr.left, arr.right, aid->name),
                          expr.loc));
        }
        auto idx_ir = LowerExpr(*ix->index, sidx, fb, nullptr, pkg_ctx);
        if (!idx_ir.has_value()) {
          return std::unexpected(std::move(idx_ir).error());
        }
        std::vector<ScopeId> esids;
        esids.reserve(arr.elem_scope_indices.size());
        for (size_t esidx : arr.elem_scope_indices) {
          esids.push_back(scopes_[esidx].scope_id);
        }
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ScopeArrayIndexIrExpr{.left = arr.left,
                                                         .right = arr.right,
                                                         .elem_scopes = std::move(esids),
                                                         .index_expr = std::move(*idx_ir)},
                       .loc = expr.loc});
      }
    }
    return std::nullopt;
  }

  // 2. Member expression: clocking reads (`cb.sig`, `bus.cb.sig`, `ifs[i].cb.sig`, `vif.cb.sig`),
  //    interface array signal reads (`ifs[i].sig`), and modport validation on `bus.sig`/`vif.sig`.
  const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
  if (mem == nullptr) {
    return std::nullopt;
  }

  // 2a. Nested clocking read: `<base>.<cb_name>.<sig>` (child interface or hierarchical scope).
  if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&mem->base->node);
      inner_mem != nullptr) {
    if (const auto target_sidx = ResolveHierarchicalScopeTarget(*inner_mem->base, sidx, fb);
        target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
      for (const ir::SimClockingBlock& cb : design_.clockings) {
        if (cb.owner_scope == iface_scope && cb.name == inner_mem->member) {
          if (auto mst = ValidateModportExprAccess(*inner_mem->base, cb.name, /*is_write=*/false,
                                                   sidx, fb, expr.loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
          if (!cb.input_skews.contains(mem->member)) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                fmt::format("cannot read non-input clocking signal '{}.{}'", cb.name, mem->member),
                expr.loc));
          }
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ObjFieldReadIrExpr{.obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                                 .node = ir::ScopeHandleIrExpr{.interface_scope =
                                                                                   iface_scope},
                                                 .loc = expr.loc}),
                                             .field_name = mem->member,
                                             .preponed_sample = true,
                                             .input_skew = cb.input_skews.at(mem->member),
                                             .clocking_name = cb.name},
              .loc = expr.loc});
        }
      }
    }
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.name == inner_mem->member) {
        if (auto mst = ValidateModportExprAccess(*inner_mem->base, cb.name, /*is_write=*/false,
                                                 sidx, fb, expr.loc);
            !mst.has_value()) {
          return std::unexpected(std::move(mst).error());
        }
        if (cb.signals.contains(mem->member) && !cb.input_skews.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("cannot read non-input clocking signal '{}.{}'", cb.name, mem->member),
              expr.loc));
        }
        auto vif_e = LowerExpr(*inner_mem->base, sidx, fb, nullptr, pkg_ctx);
        if (!vif_e.has_value()) {
          return std::unexpected(std::move(vif_e).error());
        }
        uint64_t iskew = cb.input_skew;
        if (const auto iit = cb.input_skews.find(mem->member); iit != cb.input_skews.end()) {
          iskew = iit->second;
        }
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*vif_e),
                                                      .field_name = mem->member,
                                                      .preponed_sample = true,
                                                      .input_skew = iskew,
                                                      .clocking_name = cb.name},
                       .loc = expr.loc});
      }
    }
  }

  // 2b. Direct clocking block read in current scope (`cb.data`).
  if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
      bid != nullptr && sidx.has_value()) {
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == bid->name) {
        if (!cb.signals.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("unknown signal '{}' in clocking block '{}'", mem->member, cb.name),
              expr.loc));
        }
        if (!cb.input_skews.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("cannot read non-input clocking signal '{}.{}'", cb.name, mem->member),
              expr.loc));
        }
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ObjFieldReadIrExpr{.obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                               .node = ir::ScopeHandleIrExpr{.interface_scope =
                                                                                 cb.owner_scope},
                                               .loc = expr.loc}),
                                           .field_name = mem->member,
                                           .preponed_sample = true,
                                           .input_skew = cb.input_skews.at(mem->member),
                                           .clocking_name = cb.name},
            .loc = expr.loc});
      }
    }
  }

  // 2c. Interface array signal read (`ifs[i].data`).
  if (const auto* bix = std::get_if<lang::IndexExpr>(&mem->base->node);
      bix != nullptr && sidx.has_value()) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&bix->base->node); aid != nullptr) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto ait = ctx.instance_arrays.find(aid->name); ait != ctx.instance_arrays.end()) {
        if (const auto mpit = ctx.interface_port_modports.find(aid->name);
            mpit != ctx.interface_port_modports.end() && !ait->second.elem_scope_indices.empty()) {
          const std::string& mname = scopes_[ait->second.elem_scope_indices[0]].elab->module_name;
          if (auto mst = ValidateModportAccess(mname, mpit->second, mem->member, /*is_write=*/false,
                                               expr.loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
        }
        if (auto cidx = EvalStaticI64(*bix->index, *sidx); cidx.has_value()) {
          if (auto off = NormalizeArrayOffset(ait->second.left, ait->second.right, *cidx,
                                              ait->second.elem_scope_indices.size());
              off.has_value()) {
            const ScopeContext& ectx = scopes_[ait->second.elem_scope_indices[*off]];
            if (const auto sit = ectx.signals.find(mem->member); sit != ectx.signals.end()) {
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::SignalReadExpr{.signal = sit->second}, .loc = expr.loc});
            }
          }
        }
        auto base_e = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
        if (!base_e.has_value()) {
          return std::unexpected(std::move(base_e).error());
        }
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*base_e),
                                                      .field_name = mem->member,
                                                      .preponed_sample = false},
                       .loc = expr.loc});
      }
    }
  }

  // 2d. Validate modport membership for plain `bus.sig` / `vif.sig` reads (fall through if valid).
  if (auto mst = ValidateModportExprAccess(*mem->base, mem->member, /*is_write=*/false, sidx, fb,
                                           expr.loc);
      !mst.has_value()) {
    return std::unexpected(std::move(mst).error());
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
