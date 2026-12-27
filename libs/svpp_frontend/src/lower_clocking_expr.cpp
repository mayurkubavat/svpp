/**
 * @file lower_clocking_expr.cpp
 * @brief Clocking lvalue/event-control lowering and `##N` / clocking-drive clock resolution.
 */
#include <fmt/format.h>

#include <algorithm>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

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
            if (const auto sid = ectx.FindDirectSignal(mem->member); sid.has_value()) {
              const ir::SimSignal& s = design_.signals[sid->Index()];
              return ir::IrLvalue{.target = ir::SignalLval{.signal = *sid, .slice = std::nullopt},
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
