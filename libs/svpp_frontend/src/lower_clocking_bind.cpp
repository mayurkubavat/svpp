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
    for (const lang::ClockingDecl* cb : elab.clockings) {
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

  // Pass B: Resolve `default clocking cb;` / `default clocking bus.cb;` reference declarations.
  for (ScopeContext& scope : scopes_) {
    const lang::ElaboratedInstance& elab = *scope.elab;
    for (const lang::ClockingDecl* cb : elab.clockings) {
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
      for (uint32_t i = 0; i < design_.clockings.size(); ++i) {
        if (design_.clockings[i].owner_scope == target_scope &&
            design_.clockings[i].name == cb->name) {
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
          break;
        }
      }
    }
  }

  // Pass C: Fallback default clocking for scopes without an explicit `default clocking`.
  for (ScopeContext& scope : scopes_) {
    if (scope.default_clocking_idx.has_value()) {
      continue;
    }
    for (uint32_t i = 0; i < design_.clockings.size(); ++i) {
      if (design_.clockings[i].owner_scope == scope.scope_id) {
        scope.default_clocking_idx = i;
        break;
      }
    }
    if (scope.default_clocking_idx.has_value()) {
      continue;
    }
    for (const auto& [cname, ch_sidx] : scope.child_scopes) {
      (void)cname;
      const ScopeId ch_sid = scopes_[ch_sidx].scope_id;
      for (uint32_t i = 0; i < design_.clockings.size(); ++i) {
        if (design_.clockings[i].owner_scope == ch_sid) {
          scope.default_clocking_idx = i;
          break;
        }
      }
      if (scope.default_clocking_idx.has_value()) {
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

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerClockingOrArrayLvalue(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb) {
  const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
  if (mem == nullptr) {
    return std::nullopt;
  }

  // 1. Nested clocking output drive: `bus.cb.sig <= ...`, `top.cb.sig <= ...`, `ifs[i].cb.sig <=
  // ...`, `vif.cb.sig <= ...`
  if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&mem->base->node);
      inner_mem != nullptr) {
    if (const auto target_sidx = ResolveHierarchicalScopeTarget(*inner_mem->base, sidx, fb);
        target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
      for (uint32_t cbi = 0; cbi < design_.clockings.size(); ++cbi) {
        const ir::SimClockingBlock& cb = design_.clockings[cbi];
        if (cb.owner_scope == iface_scope && cb.name == inner_mem->member) {
          if (auto mst = ValidateModportExprAccess(*inner_mem->base, cb.name, /*is_write=*/true,
                                                   sidx, fb, expr.loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
          if (!cb.output_skews.contains(mem->member)) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            fmt::format("cannot drive non-output clocking signal '{}.{}'", cb.name,
                                        mem->member),
                            expr.loc));
          }
          const SignalId csig = cb.signals.at(mem->member);
          const ir::SimSignal& s = design_.signals[csig.Index()];
          return ir::IrLvalue{
              .target = ir::SignalLval{.signal = csig,
                                       .slice = std::nullopt,
                                       .clocking_skew = cb.output_skews.at(mem->member),
                                       .clocking_block_id = cbi},
              .width = s.width,
              .is_signed = s.is_signed,
              .four_state = s.four_state,
              .hvl_kind = s.hvl_kind,
              .class_id = s.class_id,
              .enum_id = s.enum_id};
        }
      }
    }
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.name == inner_mem->member) {
        if (auto mst = ValidateModportExprAccess(*inner_mem->base, cb.name, /*is_write=*/true, sidx,
                                                 fb, expr.loc);
            !mst.has_value()) {
          return std::unexpected(std::move(mst).error());
        }
        if (cb.signals.contains(mem->member) && !cb.output_skews.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("cannot drive non-output clocking signal '{}.{}'", cb.name, mem->member),
              expr.loc));
        }
        auto vif_e = LowerExpr(*inner_mem->base, sidx, fb, nullptr, "");
        if (!vif_e.has_value()) {
          return std::unexpected(std::move(vif_e).error());
        }
        uint64_t oskew = cb.output_skew;
        if (const auto oit = cb.output_skews.find(mem->member); oit != cb.output_skews.end()) {
          oskew = oit->second;
        }
        uint32_t w = 64u;
        if (const auto csit = cb.signals.find(mem->member); csit != cb.signals.end()) {
          w = design_.signals[csit->second.Index()].width;
        }
        return ir::IrLvalue{.target = ir::ObjFieldLval{.obj_expr = std::move(*vif_e),
                                                       .field_name = mem->member,
                                                       .clocking_skew = oskew,
                                                       .clocking_name = cb.name},
                            .width = w,
                            .is_signed = false,
                            .four_state = true,
                            .hvl_kind = ir::HvlKind::kNone};
      }
    }
  }

  // 2. Direct clocking block output drive (`cb.sig <= ...`).
  if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
      bid != nullptr && sidx.has_value()) {
    for (uint32_t cbi = 0; cbi < design_.clockings.size(); ++cbi) {
      const ir::SimClockingBlock& cb = design_.clockings[cbi];
      if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == bid->name) {
        if (!cb.signals.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("unknown signal '{}' in clocking block '{}'", mem->member, cb.name),
              expr.loc));
        }
        if (!cb.output_skews.contains(mem->member)) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("cannot drive non-output clocking signal '{}.{}'", cb.name, mem->member),
              expr.loc));
        }
        const SignalId csig = cb.signals.at(mem->member);
        const ir::SimSignal& s = design_.signals[csig.Index()];
        return ir::IrLvalue{
            .target = ir::SignalLval{.signal = csig,
                                     .slice = std::nullopt,
                                     .clocking_skew = cb.output_skews.at(mem->member),
                                     .clocking_block_id = cbi},
            .width = s.width,
            .is_signed = s.is_signed,
            .four_state = s.four_state,
            .hvl_kind = s.hvl_kind,
            .class_id = s.class_id,
            .enum_id = s.enum_id};
      }
    }
  }

  // 3. Interface array element signal lvalue (`ifs[i].sig = ...`).
  if (const auto* bix = std::get_if<lang::IndexExpr>(&mem->base->node);
      bix != nullptr && sidx.has_value()) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&bix->base->node); aid != nullptr) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto ait = ctx.instance_arrays.find(aid->name); ait != ctx.instance_arrays.end()) {
        if (const auto mpit = ctx.interface_port_modports.find(aid->name);
            mpit != ctx.interface_port_modports.end() && !ait->second.elem_scope_indices.empty()) {
          const std::string& mname = scopes_[ait->second.elem_scope_indices[0]].elab->module_name;
          if (auto mst = ValidateModportAccess(mname, mpit->second, mem->member, /*is_write=*/true,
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
              const ir::SimSignal& s = design_.signals[sit->second.Index()];
              return ir::IrLvalue{
                  .target = ir::SignalLval{.signal = sit->second, .slice = std::nullopt},
                  .width = s.width,
                  .is_signed = s.is_signed,
                  .four_state = s.four_state,
                  .hvl_kind = s.hvl_kind};
            }
          }
        }
        auto base_e = LowerExpr(*mem->base, sidx, fb, nullptr, "");
        if (!base_e.has_value()) {
          return std::unexpected(std::move(base_e).error());
        }
        return ir::IrLvalue{.target = ir::ObjFieldLval{.obj_expr = std::move(*base_e),
                                                       .field_name = mem->member,
                                                       .clocking_skew = 0},
                            .width = 64,
                            .is_signed = false,
                            .four_state = true,
                            .hvl_kind = ir::HvlKind::kNone};
      }
    }
  }

  // 4. Enforce modport direction on `bus.sig = ...` / `vif.sig = ...`!
  if (auto mst =
          ValidateModportExprAccess(*mem->base, mem->member, /*is_write=*/true, sidx, fb, expr.loc);
      !mst.has_value()) {
    return std::unexpected(std::move(mst).error());
  }
  return std::nullopt;
}

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerClockingEventCtrl(
    const lang::EventCtrlStmt& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, SourceLoc loc) {
  if (node.control.is_star || node.control.terms.empty()) {
    return std::nullopt;
  }

  auto is_clocking_term = [&](const lang::EventTerm& term) -> bool {
    if (term.edge != lang::EdgeKind::kLevel || term.expr == nullptr) {
      return false;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node);
        id != nullptr && sidx.has_value()) {
      for (const ir::SimClockingBlock& cb : design_.clockings) {
        if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == id->name) {
          return true;
        }
      }
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&term.expr->node); mem != nullptr) {
      for (const ir::SimClockingBlock& cb : design_.clockings) {
        if (cb.name == mem->member) {
          return true;
        }
      }
    }
    return false;
  };

  bool any_cb = false;
  for (const lang::EventTerm& term : node.control.terms) {
    if (is_clocking_term(term)) {
      any_cb = true;
      break;
    }
  }
  if (!any_cb) {
    return std::nullopt;
  }

  ir::EventWaitIrStmt ew;
  auto body = LowerStmt(*node.body, sidx, fb, pkg_ctx);
  if (!body.has_value()) {
    return std::unexpected(std::move(body).error());
  }
  ew.body = std::move(*body);

  for (const lang::EventTerm& term : node.control.terms) {
    if (term.edge == lang::EdgeKind::kLevel) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node);
          id != nullptr && sidx.has_value()) {
        bool resolved = false;
        for (const ir::SimClockingBlock& cb : design_.clockings) {
          if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == id->name) {
            if (cb.clock_sig.IsValid()) {
              ew.events.push_back(ir::Sensitivity{
                  .signal = cb.clock_sig, .edge = cb.clock_edge, .iff_expr = cb.iff_expr});
            }
            resolved = true;
            break;
          }
        }
        if (resolved) {
          continue;
        }
      }
      if (const auto* mem = std::get_if<lang::MemberExpr>(&term.expr->node); mem != nullptr) {
        if (const auto target_sidx = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
            target_sidx.has_value() && *target_sidx < scopes_.size()) {
          const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
          bool resolved = false;
          for (const ir::SimClockingBlock& cb : design_.clockings) {
            if (cb.owner_scope == iface_scope && cb.name == mem->member) {
              if (auto mst = ValidateModportExprAccess(*mem->base, cb.name, /*is_write=*/false,
                                                       sidx, fb, loc);
                  !mst.has_value()) {
                return std::unexpected(std::move(mst).error());
              }
              if (cb.clock_sig.IsValid()) {
                ew.events.push_back(ir::Sensitivity{
                    .signal = cb.clock_sig, .edge = cb.clock_edge, .iff_expr = cb.iff_expr});
              }
              resolved = true;
              break;
            }
          }
          if (resolved) {
            continue;
          }
        }
        bool matched_cb_name = false;
        for (const ir::SimClockingBlock& cb : design_.clockings) {
          if (cb.name == mem->member) {
            matched_cb_name = true;
            break;
          }
        }
        if (matched_cb_name) {
          if (auto mst = ValidateModportExprAccess(*mem->base, mem->member, /*is_write=*/false,
                                                   sidx, fb, loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
          auto base_e = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
          if (!base_e.has_value()) {
            return std::unexpected(std::move(base_e).error());
          }
          ew.dynamic_events.push_back(ir::DynamicSensitivity{.target_expr = std::move(*base_e),
                                                             .edge = ir::IrEdge::kPosedge,
                                                             .clocking_name = mem->member});
          continue;
        }
      }
    }

    const ir::IrEdge e = ConvertEventEdge(term.edge);
    auto ev_e = LowerExpr(*term.expr, sidx, fb, nullptr, pkg_ctx);
    if (!ev_e.has_value()) {
      return std::unexpected(std::move(ev_e).error());
    }
    std::shared_ptr<ir::IrExpr> term_iff;
    if (term.iff_expr != nullptr) {
      auto ie = LowerExpr(*term.iff_expr, sidx, fb, nullptr, pkg_ctx);
      if (!ie.has_value()) {
        return std::unexpected(std::move(ie).error());
      }
      term_iff = std::shared_ptr<ir::IrExpr>(std::move(*ie));
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&(*ev_e)->node); sr != nullptr) {
      ew.events.push_back(
          ir::Sensitivity{.signal = sr->signal, .edge = e, .iff_expr = std::move(term_iff)});
    } else {
      ew.dynamic_events.push_back(ir::DynamicSensitivity{
          .target_expr = std::move(*ev_e), .edge = e, .iff_expr = std::move(term_iff)});
    }
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ew), .loc = loc});
}

std::pair<SignalId, ir::IrEdge> Lowerer::ResolveCycleDelayClock(std::optional<size_t> sidx) const {
  if (sidx.has_value() && *sidx < scopes_.size()) {
    if (const auto def_cb = scopes_[*sidx].default_clocking_idx; def_cb.has_value()) {
      const ir::SimClockingBlock& cb = design_.clockings[*def_cb];
      return {cb.clock_sig, cb.clock_edge};
    }
    ScopeId cur_parent = design_.scopes[scopes_[*sidx].scope_id.Index()].parent;
    while (cur_parent.IsValid()) {
      const size_t pidx = cur_parent.Index();
      if (pidx < scopes_.size()) {
        if (const auto pdef = scopes_[pidx].default_clocking_idx; pdef.has_value()) {
          const ir::SimClockingBlock& cb = design_.clockings[*pdef];
          return {cb.clock_sig, cb.clock_edge};
        }
      }
      cur_parent = design_.scopes[cur_parent.Index()].parent;
    }
  }
  for (const ir::SimClockingBlock& cb : design_.clockings) {
    if (cb.is_default && cb.clock_sig.IsValid()) {
      return {cb.clock_sig, cb.clock_edge};
    }
  }
  if (!design_.clockings.empty()) {
    return {design_.clockings.back().clock_sig, design_.clockings.back().clock_edge};
  }
  return {SignalId::Invalid(), ir::IrEdge::kPosedge};
}

std::optional<std::pair<SignalId, ir::IrEdge>> Lowerer::ResolveClockingDriveClock(
    const lang::Expr& lhs_expr, std::optional<size_t> sidx) const {
  const auto* mem = std::get_if<lang::MemberExpr>(&lhs_expr.node);
  if (mem == nullptr) {
    return std::nullopt;
  }
  if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
      bid != nullptr && sidx.has_value()) {
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == bid->name) {
        return std::make_pair(cb.clock_sig, cb.clock_edge);
      }
    }
  }
  if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&mem->base->node);
      inner_mem != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&inner_mem->base->node);
        bid != nullptr && sidx.has_value()) {
      if (const auto cit = scopes_[*sidx].child_scopes.find(bid->name);
          cit != scopes_[*sidx].child_scopes.end()) {
        const ScopeId iface_scope = scopes_[cit->second].scope_id;
        for (const ir::SimClockingBlock& cb : design_.clockings) {
          if (cb.owner_scope == iface_scope && cb.name == inner_mem->member) {
            return std::make_pair(cb.clock_sig, cb.clock_edge);
          }
        }
      }
    }
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.name == inner_mem->member) {
        return std::make_pair(cb.clock_sig, cb.clock_edge);
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
