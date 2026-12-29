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

}  // namespace

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerClockingOrArrayLvalue(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb) {
  const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
  if (mem == nullptr) {
    return std::nullopt;
  }

  // 1. Nested clocking output drive: `bus.cb.sig <= ...`, `top.cb.sig <= ...`,
  //    `u_sub.if_arr[i].cb.sig <= ...`, `gen[i].if_inst.cb.sig <= ...`, `vif.cb.sig <= ...`
  if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&mem->base->node);
      inner_mem != nullptr) {
    const auto if_res = ResolveHierarchicalIfaceExpr(*inner_mem->base, sidx, fb, true, true);
    if (if_res.has_value() && !if_res->oob_error.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, if_res->oob_error, expr.loc));
    }
    auto check_cb_mp = [&](std::string_view iface_name) -> Status {
      if (if_res.has_value() && !if_res->modport.empty() && !iface_name.empty()) {
        SVPP_RETURN_IF_ERROR(ValidateModportAccess(iface_name, if_res->modport, inner_mem->member,
                                                   true, expr.loc));
      }
      return ValidateModportExprAccess(*inner_mem->base, inner_mem->member, true, sidx, fb,
                                       expr.loc);
    };
    const std::optional<size_t> target_sidx =
        (if_res.has_value() && if_res->scope_idx.has_value())
            ? if_res->scope_idx
            : ResolveHierarchicalScopeTarget(*inner_mem->base, sidx, fb);
    if (target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
      for (uint32_t cbi = 0; cbi < design_.clockings.size(); ++cbi) {
        const ir::SimClockingBlock& cb = design_.clockings[cbi];
        if (cb.owner_scope == iface_scope && cb.name == inner_mem->member) {
          const std::string_view iname =
              scopes_[*target_sidx].elab ? std::string_view(scopes_[*target_sidx].elab->module_name)
                                         : std::string_view{};
          if (auto mst = check_cb_mp(iname); !mst.has_value()) {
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
          NetId nid = NetId::Invalid();
          DriverId ndrv = DriverId::Invalid();
          if (const auto nit = cb.output_net_drivers.find(mem->member);
              nit != cb.output_net_drivers.end()) {
            nid = nit->second.first;
            ndrv = nit->second.second;
          }
          return ir::IrLvalue{
              .target =
                  ir::SignalLval{.signal = csig,
                                 .slice = std::nullopt,
                                 .clocking = std::make_unique<ir::ClockingDriveMeta>(
                                     ir::ClockingDriveMeta{.skew = cb.output_skews.at(mem->member),
                                                           .block_id = cbi,
                                                           .net_id = nid,
                                                           .net_driver = ndrv})},
              .width = s.width,
              .is_signed = s.is_signed,
              .four_state = s.four_state,
              .hvl_kind = s.hvl_kind,
              .class_id = s.class_id,
              .enum_id = s.enum_id};
        }
      }
    }
    if (const auto vif_cb = LookupVifClocking(*inner_mem->base, inner_mem->member, mem->member,
                                              ClockingLookupDir::kWrite, sidx, fb);
        vif_cb.has_value()) {
      if (auto mst = check_cb_mp(ResolveVifInterfaceType(*inner_mem->base, sidx, fb));
          !mst.has_value()) {
        return std::unexpected(std::move(mst).error());
      }
      if (vif_cb->direction_mismatch) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("cannot drive non-output clocking signal '{}.{}'",
                                    inner_mem->member, mem->member),
                        expr.loc));
      }
      auto vif_e = LowerExpr(*inner_mem->base, sidx, fb, nullptr, current_pkg_ctx_);
      if (!vif_e.has_value()) {
        return std::unexpected(std::move(vif_e).error());
      }
      return ir::IrLvalue{.target = std::make_unique<ir::ObjFieldLval>(
                              ir::ObjFieldLval{.obj_expr = std::move(*vif_e),
                                               .field_name = mem->member,
                                               .clocking_skew = vif_cb->skew,
                                               .clocking_name = inner_mem->member}),
                          .width = vif_cb->signal_width,
                          .is_signed = false,
                          .four_state = true,
                          .hvl_kind = ir::HvlKind::kNone};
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
        NetId nid = NetId::Invalid();
        DriverId ndrv = DriverId::Invalid();
        if (const auto nit = cb.output_net_drivers.find(mem->member);
            nit != cb.output_net_drivers.end()) {
          nid = nit->second.first;
          ndrv = nit->second.second;
        }
        return ir::IrLvalue{
            .target =
                ir::SignalLval{.signal = csig,
                               .slice = std::nullopt,
                               .clocking = std::make_unique<ir::ClockingDriveMeta>(
                                   ir::ClockingDriveMeta{.skew = cb.output_skews.at(mem->member),
                                                         .block_id = cbi,
                                                         .net_id = nid,
                                                         .net_driver = ndrv})},
            .width = s.width,
            .is_signed = s.is_signed,
            .four_state = s.four_state,
            .hvl_kind = s.hvl_kind,
            .class_id = s.class_id,
            .enum_id = s.enum_id};
      }
    }
  }

  // 3. Hierarchical interface / instance-array element signal lvalue (`u_sub.if_arr[i].sig = ...`).
  if (const auto base_if = ResolveHierarchicalIfaceExpr(*mem->base, sidx, fb, true, false);
      base_if.has_value()) {
    const bool is_iface_or_arr =
        !base_if->oob_error.empty() || base_if->dyn_array.has_value() ||
        std::holds_alternative<lang::IndexExpr>(mem->base->node) ||
        (base_if->scope_idx.has_value() && *base_if->scope_idx < scopes_.size() &&
         scopes_[*base_if->scope_idx].elab != nullptr &&
         scopes_[*base_if->scope_idx].elab->is_interface);
    if (is_iface_or_arr) {
      if (!base_if->oob_error.empty()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration, base_if->oob_error, expr.loc));
      }
      const size_t sample = base_if->scope_idx.value_or(
          (base_if->dyn_array.has_value() && !base_if->dyn_array->elem_scope_indices.empty())
              ? base_if->dyn_array->elem_scope_indices[0]
              : scopes_.size());
      if (!base_if->modport.empty() && sample < scopes_.size() && scopes_[sample].elab != nullptr) {
        if (auto mst = ValidateModportAccess(scopes_[sample].elab->module_name, base_if->modport,
                                             mem->member, true, expr.loc);
            !mst.has_value()) {
          return std::unexpected(std::move(mst).error());
        }
      }
      if (base_if->scope_idx.has_value()) {
        if (const auto sid = scopes_[*base_if->scope_idx].FindDirectSignal(mem->member);
            sid.has_value()) {
          MarkNonLocalRef();
          const ir::SimSignal& s = design_.signals[sid->Index()];
          return ir::IrLvalue{.target = ir::SignalLval{.signal = *sid, .slice = std::nullopt},
                              .width = s.width,
                              .is_signed = s.is_signed,
                              .four_state = s.four_state,
                              .is_real = s.is_real,
                              .hvl_kind = s.hvl_kind,
                              .class_id = s.class_id,
                              .enum_id = s.enum_id};
        }
      } else if (base_if->dyn_array.has_value()) {
        auto base_e = LowerExpr(*mem->base, sidx, fb, nullptr, current_pkg_ctx_);
        if (!base_e.has_value()) {
          return std::unexpected(std::move(base_e).error());
        }
        ir::IrLvalue lv{
            .target = std::make_unique<ir::ObjFieldLval>(ir::ObjFieldLval{
                .obj_expr = std::move(*base_e), .field_name = mem->member, .clocking_skew = 0}),
            .width = 64u,
            .is_signed = false,
            .four_state = true};
        if (sample < scopes_.size()) {
          if (const auto sid = scopes_[sample].FindDirectSignal(mem->member); sid.has_value()) {
            const ir::SimSignal& s = design_.signals[sid->Index()];
            lv.width = s.width;
            lv.is_signed = s.is_signed;
            lv.four_state = s.four_state;
            lv.is_real = s.is_real;
            lv.hvl_kind = s.hvl_kind;
            lv.class_id = s.class_id;
            lv.enum_id = s.enum_id;
          }
        }
        return lv;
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
      const auto if_res = ResolveHierarchicalIfaceExpr(*mem->base, sidx, fb, true, true);
      const std::optional<size_t> target_sidx =
          (if_res.has_value() && if_res->scope_idx.has_value())
              ? if_res->scope_idx
              : ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
      if (target_sidx.has_value() && *target_sidx < scopes_.size()) {
        const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
        for (const ir::SimClockingBlock& cb : design_.clockings) {
          if (cb.owner_scope == iface_scope && cb.name == mem->member) {
            return true;
          }
        }
      }
      if (LookupVifClocking(*mem->base, mem->member, {}, ClockingLookupDir::kAny, sidx, fb)
              .has_value()) {
        return true;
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
  MarkNonLocalRef();

  ir::EventWaitIrStmt ew;
  auto body = LowerStmt(*node.body, sidx, fb, pkg_ctx);
  if (!body.has_value()) {
    return std::unexpected(std::move(body).error());
  }
  ew.body = std::move(*body);

  for (const lang::EventTerm& term : node.control.terms) {
    std::shared_ptr<ir::IrExpr> term_iff;
    if (term.iff_expr != nullptr) {
      auto ie = LowerExpr(*term.iff_expr, sidx, fb, nullptr, pkg_ctx);
      if (!ie.has_value()) {
        return std::unexpected(std::move(ie).error());
      }
      term_iff = std::shared_ptr<ir::IrExpr>(std::move(*ie));
    }
    if (term.edge == lang::EdgeKind::kLevel) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node);
          id != nullptr && sidx.has_value()) {
        bool resolved = false;
        for (uint32_t cbi = 0; cbi < design_.clockings.size(); ++cbi) {
          const ir::SimClockingBlock& cb = design_.clockings[cbi];
          if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == id->name) {
            if (cb.clock_sig.IsValid()) {
              ew.events.push_back(ir::Sensitivity{.signal = cb.clock_sig,
                                                  .edge = cb.clock_edge,
                                                  .iff_expr = std::move(term_iff),
                                                  .clocking_block_id = cbi});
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
        const auto if_res = ResolveHierarchicalIfaceExpr(*mem->base, sidx, fb, true, true);
        auto check_ev_mp = [&](std::string_view iface_name) -> Status {
          if (if_res.has_value() && !if_res->modport.empty() && !iface_name.empty()) {
            SVPP_RETURN_IF_ERROR(
                ValidateModportAccess(iface_name, if_res->modport, mem->member, false, loc));
          }
          return ValidateModportExprAccess(*mem->base, mem->member, false, sidx, fb, loc);
        };
        const std::optional<size_t> target_sidx =
            (if_res.has_value() && if_res->scope_idx.has_value())
                ? if_res->scope_idx
                : ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
        if (target_sidx.has_value() && *target_sidx < scopes_.size()) {
          const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
          bool resolved = false;
          for (uint32_t cbi = 0; cbi < design_.clockings.size(); ++cbi) {
            const ir::SimClockingBlock& cb = design_.clockings[cbi];
            if (cb.owner_scope == iface_scope && cb.name == mem->member) {
              const std::string_view iname =
                  scopes_[*target_sidx].elab
                      ? std::string_view(scopes_[*target_sidx].elab->module_name)
                      : std::string_view{};
              if (auto mst = check_ev_mp(iname); !mst.has_value()) {
                return std::unexpected(std::move(mst).error());
              }
              if (cb.clock_sig.IsValid()) {
                ew.events.push_back(ir::Sensitivity{.signal = cb.clock_sig,
                                                    .edge = cb.clock_edge,
                                                    .iff_expr = std::move(term_iff),
                                                    .clocking_block_id = cbi});
              }
              resolved = true;
              break;
            }
          }
          if (resolved) {
            continue;
          }
        }
        if (LookupVifClocking(*mem->base, mem->member, {}, ClockingLookupDir::kAny, sidx, fb)
                .has_value()) {
          if (auto mst = check_ev_mp(ResolveVifInterfaceType(*mem->base, sidx, fb));
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
          auto base_e = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
          if (!base_e.has_value()) {
            return std::unexpected(std::move(base_e).error());
          }
          ew.dynamic_events.push_back(ir::DynamicSensitivity{.target_expr = std::move(*base_e),
                                                             .edge = ir::IrEdge::kPosedge,
                                                             .clocking_name = mem->member,
                                                             .iff_expr = std::move(term_iff)});
          continue;
        }
      }
    }

    const ir::IrEdge e = ConvertEventEdge(term.edge);
    auto ev_e = LowerExpr(*term.expr, sidx, fb, nullptr, pkg_ctx);
    if (!ev_e.has_value()) {
      return std::unexpected(std::move(ev_e).error());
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

std::optional<uint32_t> Lowerer::ResolveCycleDelayClocking(std::optional<size_t> sidx) const {
  if (sidx.has_value() && *sidx < scopes_.size()) {
    if (const auto def_cb = scopes_[*sidx].default_clocking_idx; def_cb.has_value()) {
      return *def_cb;
    }
    ScopeId cur_parent = design_.scopes[scopes_[*sidx].scope_id.Index()].parent;
    while (cur_parent.IsValid()) {
      const size_t pidx = cur_parent.Index();
      if (pidx < scopes_.size()) {
        if (const auto pdef = scopes_[pidx].default_clocking_idx; pdef.has_value()) {
          return *pdef;
        }
      }
      cur_parent = design_.scopes[cur_parent.Index()].parent;
    }
  }
  for (uint32_t i = 0; i < design_.clockings.size(); ++i) {
    if (design_.clockings[i].is_default && design_.clockings[i].clock_sig.IsValid()) {
      return i;
    }
  }
  if (!design_.clockings.empty()) {
    return static_cast<uint32_t>(design_.clockings.size() - 1u);
  }
  return std::nullopt;
}

std::pair<SignalId, ir::IrEdge> Lowerer::ResolveCycleDelayClock(std::optional<size_t> sidx) const {
  if (const auto cb_idx = ResolveCycleDelayClocking(sidx); cb_idx.has_value()) {
    const ir::SimClockingBlock& cb = design_.clockings[*cb_idx];
    return {cb.clock_sig, cb.clock_edge};
  }
  return {SignalId::Invalid(), ir::IrEdge::kPosedge};
}

std::optional<std::pair<SignalId, ir::IrEdge>> Lowerer::ResolveClockingDriveClock(
    const lang::Expr& lhs_expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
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
    const auto if_res = ResolveHierarchicalIfaceExpr(*inner_mem->base, sidx, fb, true, true);
    const std::optional<size_t> target_sidx =
        (if_res.has_value() && if_res->scope_idx.has_value())
            ? if_res->scope_idx
            : ResolveHierarchicalScopeTarget(*inner_mem->base, sidx, fb);
    if (target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
      for (const ir::SimClockingBlock& cb : design_.clockings) {
        if (cb.owner_scope == iface_scope && cb.name == inner_mem->member) {
          return std::make_pair(cb.clock_sig, cb.clock_edge);
        }
      }
    }
    if (const auto vif_cb = LookupVifClocking(*inner_mem->base, inner_mem->member, mem->member,
                                              ClockingLookupDir::kWrite, sidx, fb);
        vif_cb.has_value() && vif_cb->ir_cb != nullptr) {
      return std::make_pair(vif_cb->ir_cb->clock_sig, vif_cb->ir_cb->clock_edge);
    }
  }
  return std::nullopt;
}

void NormalizeMatchesCaseGuardTokens(lang::PreprocessOutput& pp_out) {
  using K = lang::TokenKind;
  auto& toks = pp_out.tokens;
  struct CaseFrame {
    bool is_matches = false;
    bool expecting_arm = false;
    int begin_depth = 0;
  };
  std::vector<CaseFrame> stack;
  for (size_t i = 0; i < toks.size(); ++i) {
    const K k = toks[i].kind;
    if (k == K::kKwCase || k == K::kKwCasex || k == K::kKwCasez) {
      // Scan past `(<selector>)` to check for `matches`.
      size_t j = i + 1u;
      if (j < toks.size() && toks[j].Is(K::kLParen)) {
        int pdepth = 1;
        ++j;
        while (j < toks.size() && pdepth > 0) {
          if (toks[j].Is(K::kLParen)) {
            ++pdepth;
          } else if (toks[j].Is(K::kRParen)) {
            --pdepth;
          }
          ++j;
        }
      }
      const bool is_m = (j < toks.size() && toks[j].Is(K::kKwMatches));
      stack.push_back(CaseFrame{.is_matches = is_m, .expecting_arm = is_m, .begin_depth = 0});
      if (is_m) {
        i = j;
      }
      continue;
    }
    if (stack.empty()) {
      continue;
    }
    if (k == K::kKwEndcase) {
      stack.pop_back();
      if (!stack.empty() && stack.back().is_matches && stack.back().begin_depth == 0) {
        stack.back().expecting_arm = true;
      }
      continue;
    }
    CaseFrame& top = stack.back();
    if (!top.is_matches) {
      continue;
    }
    if (top.expecting_arm) {
      if (k == K::kKwDefault) {
        size_t j = i + 1u;
        if (j < toks.size() && toks[j].Is(K::kColon)) {
          i = j;
        }
        top.expecting_arm = false;
        continue;
      }
      if (k == K::kKwTagged) {
        int pdepth = 0;
        int bdepth = 0;
        int kdepth = 0;
        for (size_t j = i + 1u; j < toks.size(); ++j) {
          const K tk = toks[j].kind;
          if (tk == K::kLParen) {
            ++pdepth;
          } else if (tk == K::kRParen) {
            --pdepth;
          } else if (tk == K::kLBrace || tk == K::kTickLBrace) {
            ++bdepth;
          } else if (tk == K::kRBrace) {
            --bdepth;
          } else if (tk == K::kLBracket) {
            ++kdepth;
          } else if (tk == K::kRBracket) {
            --kdepth;
          } else if (pdepth == 0 && bdepth == 0 && kdepth == 0) {
            if (tk == K::kAmpAmp && toks[j].text == "&&&") {
              toks[j].kind = K::kComma;
              toks[j].text = ",";
            } else if (tk == K::kColon) {
              i = j;
              top.expecting_arm = false;
              break;
            } else if (tk == K::kKwEndcase) {
              break;
            }
          }
        }
        continue;
      }
    } else {
      if (k == K::kKwBegin || k == K::kKwFork) {
        ++top.begin_depth;
      } else if (k == K::kKwEnd || k == K::kKwJoin || k == K::kKwJoinAny || k == K::kKwJoinNone) {
        if (top.begin_depth > 0) {
          --top.begin_depth;
        }
        if (top.begin_depth == 0 && (i + 1u >= toks.size() || !toks[i + 1u].Is(K::kKwElse))) {
          top.expecting_arm = true;
        }
      } else if (top.begin_depth == 0 && k == K::kSemicolon) {
        if (i + 1u >= toks.size() || !toks[i + 1u].Is(K::kKwElse)) {
          top.expecting_arm = true;
        }
      } else if (top.begin_depth == 0 && k == K::kLParen) {
        // Skip balanced parenthesized conditions/headers (`if (...)`, `for (...;...;...)`).
        int pdepth = 1;
        while (i + 1u < toks.size() && pdepth > 0) {
          ++i;
          if (toks[i].Is(K::kLParen)) {
            ++pdepth;
          } else if (toks[i].Is(K::kRParen)) {
            --pdepth;
          }
        }
      }
    }
  }
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerBitsCall(const lang::CallExpr& call,
                                                               std::optional<size_t> sidx,
                                                               LocalFrameBuilder* fb,
                                                               const std::string& pkg_ctx,
                                                               SourceLoc loc) {
  (void)pkg_ctx;
  if (call.args.size() != 1u || call.args[0] == nullptr) {
    return std::nullopt;
  }
  const lang::Expr& arg = *call.args[0];
  if (const auto* ta = std::get_if<lang::TypeArgExpr>(&arg.node);
      ta != nullptr && ta->type != nullptr) {
    const lang::ResolvedType rt = ResolveDataTypeFull(*ta->type, sidx);
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(32u, rt.width, true)},
        .loc = loc,
    });
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&arg.node); id != nullptr) {
    if (const auto bit = block_typedefs_.find(id->name); bit != block_typedefs_.end()) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(32u, bit->second.width, true)},
          .loc = loc,
      });
    }
    if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
      const auto& penv = class_param_envs_[current_class_.Index()];
      if (const auto tpit = penv.type_params.find(id->name); tpit != penv.type_params.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tpit->second.width, true)},
            .loc = loc,
        });
      }
      if (const auto tdit = penv.typedefs.find(id->name); tdit != penv.typedefs.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tdit->second.width, true)},
            .loc = loc,
        });
      }
    }
    std::string target_pkg = id->package_scope;
    if (target_pkg.empty()) {
      target_pkg = pkg_ctx;
    }
    if (target_pkg.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_pkg_by_id_.size()) {
      target_pkg = class_pkg_by_id_[current_class_.Index()];
    }
    auto search_pkg_typedef =
        [&](const std::string& pname) -> std::optional<Result<ir::IrExprPtr>> {
      if (const auto ptit = elab_.package_typedefs.find(pname);
          ptit != elab_.package_typedefs.end()) {
        if (const auto tit = ptit->second.find(id->name); tit != ptit->second.end()) {
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = Logic4::FromU64(32u, tit->second.width, true)},
              .loc = loc,
          });
        }
      }
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(pname);
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto tdit = pit->second.find(id->name);
            tdit != pit->second.end() && tdit->second != nullptr) {
          const lang::ResolvedType rt = ResolveDataTypeFull(tdit->second->type, sidx);
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = Logic4::FromU64(32u, rt.width, true)},
              .loc = loc,
          });
        }
      }
      return std::nullopt;
    };
    if (!target_pkg.empty()) {
      if (auto found = search_pkg_typedef(target_pkg); found.has_value()) {
        return found;
      }
      if (const auto iit = pkg_imports_by_pkg_.find(target_pkg); iit != pkg_imports_by_pkg_.end()) {
        for (const lang::ImportDecl* imp : iit->second.imports) {
          if (imp->symbol_name == "*" || imp->symbol_name == id->name) {
            if (auto found = search_pkg_typedef(imp->package_name); found.has_value()) {
              return found;
            }
          }
        }
      }
    }
    if (id->package_scope.empty()) {
      for (const lang::ImportDecl& imp : elab_.unit_imports) {
        if (imp.symbol_name == "*" || imp.symbol_name == id->name) {
          if (auto found = search_pkg_typedef(imp.package_name); found.has_value()) {
            return found;
          }
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto* td = scopes_[*sidx].elab->FindTypedef(id->name); td != nullptr) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(32u, td->width, true)},
            .loc = loc,
        });
      }
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(
                                      32u, static_cast<uint64_t>(arr.total_elems) * arr.elem_width,
                                      true)},
            .loc = loc,
        });
      }
    }
  }
  return std::nullopt;
}

ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept {
  using L = lang::UnaryOp;
  using C = ir::CUnaryOp;
  static constexpr std::pair<L, C> kMap[] = {
      {L::kMinus, C::kMinus},   {L::kBitNot, C::kBitNot},   {L::kLogNot, C::kLogNot},
      {L::kRedAnd, C::kRedAnd}, {L::kRedNand, C::kRedNand}, {L::kRedOr, C::kRedOr},
      {L::kRedNor, C::kRedNor}, {L::kRedXor, C::kRedXor},   {L::kRedXnor, C::kRedXnor},
  };
  for (const auto& [l, c] : kMap)
    if (l == op)
      return c;
  return C::kPlus;
}

ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept {
  using L = lang::BinaryOp;
  using C = ir::CBinaryOp;
  static constexpr std::pair<L, C> kMap[] = {
      {L::kSub, C::kSub},       {L::kMul, C::kMul},         {L::kDiv, C::kDiv},
      {L::kMod, C::kMod},       {L::kBitAnd, C::kBitAnd},   {L::kBitOr, C::kBitOr},
      {L::kBitXor, C::kBitXor}, {L::kBitXnor, C::kBitXnor}, {L::kLogAnd, C::kLogAnd},
      {L::kLogOr, C::kLogOr},   {L::kImplies, C::kImplies}, {L::kIff, C::kIff},
      {L::kEq, C::kEq},         {L::kCaseEq, C::kEq},       {L::kWildEq, C::kEq},
      {L::kNeq, C::kNeq},       {L::kCaseNeq, C::kNeq},     {L::kWildNeq, C::kNeq},
      {L::kLt, C::kLt},         {L::kLe, C::kLe},           {L::kGt, C::kGt},
      {L::kGe, C::kGe},         {L::kShl, C::kShl},         {L::kShr, C::kShr},
      {L::kAShl, C::kAShl},     {L::kAShr, C::kAShr},
  };
  for (const auto& [l, c] : kMap)
    if (l == op)
      return c;
  return C::kAdd;
}

const lang::ResolvedType* Lowerer::LookupSubprogramArgType(uint32_t sub_id, size_t arg_idx) const {
  for (const PendingSubprogram& ps : pending_subprograms_) {
    if (ps.id == sub_id && ps.decl != nullptr && arg_idx < ps.decl->args.size()) {
      if (!ps.decl->args[arg_idx].unpacked_dims.empty()) {
        return nullptr;
      }
      const lang::DataType& dt = ps.decl->args[arg_idx].type;
      if (dt.kind != lang::BaseTypeKind::kNamed) {
        return nullptr;
      }
      if (!dt.package_name.empty()) {
        if (const auto ptit = elab_.package_typedefs.find(dt.package_name);
            ptit != elab_.package_typedefs.end()) {
          if (const auto it = ptit->second.find(dt.type_name); it != ptit->second.end()) {
            return &it->second;
          }
        }
      }
      if (ps.owner_class.IsValid()) {
        ClassId walk = ps.owner_class;
        for (uint32_t g = 0u; g < 32u && walk.IsValid(); ++g) {
          if (walk.Index() < class_param_envs_.size()) {
            const ClassParamEnv& penv = class_param_envs_[walk.Index()];
            if (const auto tpit = penv.type_params.find(dt.type_name);
                tpit != penv.type_params.end()) {
              return &tpit->second;
            }
            if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
              return &tdit->second;
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
      if (const auto sidx_opt = ps.scope_idx;
          sidx_opt.has_value() && scopes_[*sidx_opt].elab != nullptr) {
        if (const auto* td = scopes_[*sidx_opt].elab->FindTypedef(dt.type_name); td != nullptr) {
          return td;
        }
      }
      if (!ps.pkg_name.empty()) {
        if (const auto ptit = elab_.package_typedefs.find(ps.pkg_name);
            ptit != elab_.package_typedefs.end()) {
          if (const auto it = ptit->second.find(dt.type_name); it != ptit->second.end()) {
            return &it->second;
          }
        }
      }
      if (dt.package_name.empty()) {
        if (const auto it = all_package_typedefs_.find(dt.type_name);
            it != all_package_typedefs_.end()) {
          return it->second;
        }
      }
      return nullptr;
    }
  }
  return nullptr;
}

}  // namespace svpp::frontend::detail
