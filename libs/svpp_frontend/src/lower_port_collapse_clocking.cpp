/**
 * @file lower_port_collapse_clocking.cpp
 * @brief Clocking-block canonical signal resolution and hierarchical clocking port-collapse
 *        propagation helpers.
 */
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include "lower_internal.hpp"
#include "lower_port_conn_util.hpp"

namespace svpp::frontend::detail {

namespace {

template <typename KeyT>
bool HasKeyName(const std::unordered_map<KeyT, std::unordered_set<std::string>>& tbl, KeyT key,
                const std::string& name) noexcept {
  if (key == nullptr) {
    return false;
  }
  const auto it = tbl.find(key);
  return it != tbl.end() && it->second.contains(name);
}

bool ExprMentionsName(const lang::Expr* e, std::string_view name) noexcept {
  if (e == nullptr) {
    return false;
  }
  return std::visit(
      [&](const auto& nd) -> bool {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          return nd.name == name;
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          return nd.member == name || ExprMentionsName(nd.base.get(), name);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          return ExprMentionsName(nd.base.get(), name) || ExprMentionsName(nd.index.get(), name);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          return ExprMentionsName(nd.base.get(), name) || ExprMentionsName(nd.lhs.get(), name) ||
                 ExprMentionsName(nd.rhs.get(), name);
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          return ExprMentionsName(nd.operand.get(), name);
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          return ExprMentionsName(nd.lhs.get(), name) || ExprMentionsName(nd.rhs.get(), name);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          return ExprMentionsName(nd.cond.get(), name) ||
                 ExprMentionsName(nd.then_expr.get(), name) ||
                 ExprMentionsName(nd.else_expr.get(), name);
        } else {
          return false;
        }
      },
      e->node);
}

}  // namespace

bool ClockingDrivesName(const lang::ElaboratedInstance& inst, std::string_view name) noexcept {
  for (const lang::ClockingDecl* cb : inst.Clockings()) {
    if (cb == nullptr) {
      continue;
    }
    for (const lang::ClockingSignalDecl& cs : cb->signals) {
      if (cs.dir != lang::PortDir::kOutput && cs.dir != lang::PortDir::kInout) {
        continue;
      }
      if (cs.name == name || ExprMentionsName(cs.target_expr.get(), name)) {
        return true;
      }
    }
  }
  return false;
}

bool ClockingRefsName(const lang::ElaboratedInstance& inst, std::string_view name) noexcept {
  for (const lang::ClockingDecl* cb : inst.Clockings()) {
    if (cb == nullptr) {
      continue;
    }
    for (const lang::EventTerm& ev : cb->event.terms) {
      if (ExprMentionsName(ev.expr.get(), name) || ExprMentionsName(ev.iff_expr.get(), name)) {
        return true;
      }
    }
    for (const lang::ClockingSignalDecl& cs : cb->signals) {
      if (cs.name == name || ExprMentionsName(cs.target_expr.get(), name)) {
        return true;
      }
    }
  }
  return false;
}

void PropagateClockingPortRefs(const lang::ElaboratedDesign& elab, PortCollapseAnalysis& analysis) {
  auto record_direct_drives = [&](const lang::ElaboratedInstance& inst) {
    for (const lang::ClockingDecl* cb : inst.Clockings()) {
      if (cb == nullptr) {
        continue;
      }
      for (const lang::ClockingSignalDecl& cs : cb->signals) {
        if (cs.dir != lang::PortDir::kOutput && cs.dir != lang::PortDir::kInout) {
          continue;
        }
        auto& dst = analysis.clocking_driven_inst_signals[&inst];
        if (!cs.name.empty()) {
          dst.insert(cs.name);
        }
        if (cs.target_expr != nullptr) {
          std::unordered_set<std::string> touched;
          CollectAllPlainIdents(cs.target_expr.get(), touched);
          for (const std::string& id : touched) {
            dst.insert(id);
          }
        }
      }
    }
    for (const lang::ElaboratedSignal& p : inst.Ports()) {
      if (HasKeyName(analysis.clocking_inst_signals, &inst, p.name) &&
          HasKeyName(analysis.xmr_written_inst_signals, &inst, p.name)) {
        analysis.clocking_driven_inst_signals[&inst].insert(p.name);
      }
    }
  };
  auto walk = [&](auto&& self, const lang::ElaboratedInstance& parent) -> void {
    record_direct_drives(parent);
    for (const lang::ElaboratedInstance& child : parent.children) {
      self(self, child);
      if (child.inst_ast == nullptr) {
        continue;
      }
      const auto pmap = BuildPortConnMap(*child.inst_ast, child.Ports());
      for (const lang::ElaboratedSignal& cport : child.Ports()) {
        const bool port_clk_driven =
            ClockingDrivesName(child, cport.name) ||
            HasKeyName(analysis.clocking_driven_inst_signals, &child, cport.name);
        const bool port_in_clk = port_clk_driven ||
                                 HasKeyName(analysis.clocking_inst_signals, &child, cport.name) ||
                                 HasKeyName(analysis.clocking_local_names, child.decl, cport.name) ||
                                 ClockingRefsName(child, cport.name);
        if (!port_in_clk) {
          continue;
        }
        const bool propagates_up =
            (cport.port_dir == lang::PortDir::kInout || cport.port_dir == lang::PortDir::kRef ||
             cport.port_dir == lang::PortDir::kOutput ||
             (cport.port_dir == lang::PortDir::kInput && port_clk_driven));
        if (!propagates_up) {
          continue;
        }
        const auto pit = pmap.find(cport.name);
        if (pit == pmap.end()) {
          continue;
        }
        auto& parent_clk = analysis.clocking_inst_signals[&parent];
        if (pit->second.expr == nullptr) {
          parent_clk.insert(cport.name);
          if (port_clk_driven) {
            analysis.clocking_driven_inst_signals[&parent].insert(cport.name);
          }
        } else {
          std::unordered_set<std::string> touched;
          CollectAllPlainIdents(pit->second.expr, touched);
          for (const std::string& id : touched) {
            parent_clk.insert(id);
            if (port_clk_driven) {
              analysis.clocking_driven_inst_signals[&parent].insert(id);
            }
          }
        }
      }
    }
  };
  for (const lang::ElaboratedInstance& root : elab.roots) {
    walk(walk, root);
  }
}

bool Lowerer::IsParentSignalInClocking(size_t parent_ctx_idx, const std::string& parent_name,
                                       SignalId psig_id) const noexcept {
  const ScopeContext& pctx = scopes_[parent_ctx_idx];
  const ir::SimSignal& psig = design_.signals[psig_id.Index()];
  auto inst_sig_in_clk = [&](const lang::ElaboratedInstance* ei,
                             const std::string& nm) -> bool {
    if (ei == nullptr) {
      return false;
    }
    return port_collapse_.clocking_xmr_leaf_names.contains(nm) ||
           HasKeyName(port_collapse_.clocking_inst_signals, ei, nm) ||
           HasKeyName(port_collapse_.clocking_local_names, ei->decl, nm) ||
           ClockingRefsName(*ei, nm);
  };
  if (inst_sig_in_clk(pctx.elab, parent_name)) {
    return true;
  }
  if (psig.scope == pctx.scope_id && psig.name != parent_name &&
      inst_sig_in_clk(pctx.elab, psig.name)) {
    return true;
  }
  if (psig.scope.IsValid() && psig.scope.Index() < scopes_.size()) {
    const lang::ElaboratedInstance* owner_elab = scopes_[psig.scope.Index()].elab;
    if (owner_elab != nullptr && owner_elab != pctx.elab &&
        inst_sig_in_clk(owner_elab, psig.name)) {
      return true;
    }
  }
  return false;
}

bool Lowerer::IsProvablyUndrivenParentVar(size_t parent_ctx_idx, const std::string& parent_name,
                                          SignalId psig_id) const noexcept {
  if (preserve_port_signals_ || parent_ctx_idx >= scopes_.size() || !psig_id.IsValid() ||
      psig_id.Index() >= design_.signals.size()) {
    return false;
  }
  const ir::SimSignal& psig = design_.signals[psig_id.Index()];
  if (psig.is_const || psig.is_real || psig.hvl_kind != ir::HvlKind::kNone ||
      psig.is_user_nettype || !psig.embedded_handle_offsets.empty() || !psig.scope.IsValid() ||
      psig.scope.Index() >= scopes_.size() || scopes_[psig.scope.Index()].scope_id != psig.scope) {
    return false;
  }
  auto check_undriven_in = [&](const ScopeContext& sc, const std::string& nm) noexcept -> bool {
    if (nm.empty() || sc.elab == nullptr || sc.elab->decl == nullptr) {
      return false;
    }
    if (sc.signals_with_init.contains(nm) ||
        HasKeyName(port_collapse_.body_written_local_names, sc.elab->decl, nm) ||
        HasKeyName(port_collapse_.xmr_written_inst_signals, sc.elab, nm) ||
        port_collapse_.xmr_written_leaf_names.contains(nm) ||
        HasKeyName(port_collapse_.forced_local_names, sc.elab->decl, nm) ||
        HasKeyName(port_collapse_.forced_inst_signals, sc.elab, nm) ||
        port_collapse_.forced_xmr_leaf_names.contains(nm) ||
        sc.child_non_input_port_writers.contains(nm)) {
      return false;
    }
    return true;
  };
  const ScopeContext& pctx = scopes_[parent_ctx_idx];
  const ScopeContext& owner_ctx = scopes_[psig.scope.Index()];
  if (!check_undriven_in(owner_ctx, psig.name)) {
    return false;
  }
  if (const size_t dot = psig.name.rfind('.'); dot != std::string::npos) {
    const std::string leaf = psig.name.substr(dot + 1u);
    if (!check_undriven_in(owner_ctx, leaf)) {
      return false;
    }
  }
  if (!parent_name.empty() && (psig.scope != pctx.scope_id || parent_name != psig.name)) {
    if (!check_undriven_in(pctx, parent_name)) {
      return false;
    }
  }
  if (owner_ctx.parent_ctx_idx.has_value() && owner_ctx.elab != nullptr) {
    for (const lang::ElaboratedSignal& pp : owner_ctx.elab->Ports()) {
      if (pp.name == psig.name &&
          (pp.port_dir == lang::PortDir::kInput || pp.port_dir == lang::PortDir::kInout)) {
        return false;
      }
    }
  }
  return true;
}

SignalId Lowerer::FollowCanonicalClockingSignal(SignalId sid) const {
  std::unordered_set<uint32_t> visited;
  while (sid.IsValid() && sid.Index() < design_.signals.size() &&
         visited.insert(sid.raw).second) {
    const ir::SimSignal& sig = design_.signals[sid.Index()];
    if (!sig.scope.IsValid() || sig.scope.Index() >= scopes_.size()) {
      break;
    }
    const ScopeContext& sc = scopes_[sig.scope.Index()];
    if (const auto ait = sc.inout_aliases.find(sig.name);
        ait != sc.inout_aliases.end() && ait->second.size() == 1u) {
      const InoutSlice& s0 = ait->second[0];
      if (s0.phys_sig.IsValid() && s0.phys_sig.Index() < design_.signals.size() &&
          s0.phys_lsb == 0u && s0.child_lsb == 0u &&
          s0.width == design_.signals[s0.phys_sig.Index()].width && s0.width == sig.width &&
          s0.phys_sig != sid) {
        sid = s0.phys_sig;
        continue;
      }
    }
    if (const auto ds = sc.FindDirectSignal(sig.name); ds.has_value() && *ds != sid) {
      sid = *ds;
      continue;
    }
    bool redirected = false;
    if (sc.scope_id.IsValid() && sc.scope_id.Index() < design_.scopes.size()) {
      for (uint32_t aidx : design_.scopes[sc.scope_id.Index()].signal_aliases) {
        if (aidx < design_.signal_aliases.size() &&
            design_.signal_aliases[aidx].name == sig.name &&
            design_.signal_aliases[aidx].target.IsValid() &&
            design_.signal_aliases[aidx].target != sid) {
          sid = design_.signal_aliases[aidx].target;
          redirected = true;
          break;
        }
      }
    }
    if (!redirected) {
      break;
    }
  }
  return sid;
}

SignalId Lowerer::ResolveNamedClockingSignal(size_t sc_idx, const std::string& name) const {
  if (sc_idx >= scopes_.size()) {
    return SignalId::Invalid();
  }
  const ScopeContext& sc = scopes_[sc_idx];
  if (const auto sid = LookupScopeSignal(sc_idx, name); sid.has_value()) {
    return FollowCanonicalClockingSignal(*sid);
  }
  if (const auto ait = sc.inout_aliases.find(name);
      ait != sc.inout_aliases.end() && ait->second.size() == 1u) {
    const InoutSlice& s0 = ait->second[0];
    const auto* st = sc.FindDirectSignalType(name);
    const bool child_w_ok = (st == nullptr || s0.width == st->width);
    if (s0.phys_sig.IsValid() && s0.phys_sig.Index() < design_.signals.size() &&
        s0.phys_lsb == 0u && s0.child_lsb == 0u &&
        s0.width == design_.signals[s0.phys_sig.Index()].width && child_w_ok) {
      return FollowCanonicalClockingSignal(s0.phys_sig);
    }
  }
  if (sc.scope_id.IsValid() && sc.scope_id.Index() < design_.scopes.size()) {
    for (uint32_t aidx : design_.scopes[sc.scope_id.Index()].signal_aliases) {
      if (aidx < design_.signal_aliases.size() && design_.signal_aliases[aidx].name == name &&
          design_.signal_aliases[aidx].target.IsValid()) {
        return FollowCanonicalClockingSignal(design_.signal_aliases[aidx].target);
      }
    }
  }
  return SignalId::Invalid();
}

SignalId Lowerer::ResolveClockingSignalExpr(size_t sidx, const lang::Expr* expr) const {
  if (expr == nullptr || sidx >= scopes_.size()) {
    return SignalId::Invalid();
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr->node); id != nullptr) {
    return ResolveNamedClockingSignal(sidx, id->name);
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr->node);
      mem != nullptr && mem->base != nullptr) {
    if (const auto ts = ResolveHierarchicalScopeTarget(*mem->base, sidx, nullptr);
        ts.has_value() && *ts < scopes_.size()) {
      return ResolveNamedClockingSignal(*ts, mem->member);
    }
    if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node); bid != nullptr) {
      if (const auto cit = scopes_[sidx].child_scopes.find(bid->name);
          cit != scopes_[sidx].child_scopes.end()) {
        return ResolveNamedClockingSignal(cit->second, mem->member);
      }
    }
  }
  return SignalId::Invalid();
}

SignalId Lowerer::TryBindPartialInoutClockingSignal(size_t sidx,
                                                    const lang::ClockingSignalDecl& csig,
                                                    SourceLoc loc) {
  if (sidx >= scopes_.size()) {
    return SignalId::Invalid();
  }
  size_t target_sidx = sidx;
  std::string target_name = csig.name;
  if (csig.target_expr != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&csig.target_expr->node); id != nullptr) {
      target_name = id->name;
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&csig.target_expr->node);
               mem != nullptr && mem->base != nullptr) {
      if (const auto ts = ResolveHierarchicalScopeTarget(*mem->base, sidx, nullptr);
          ts.has_value() && *ts < scopes_.size()) {
        target_sidx = *ts;
        target_name = mem->member;
      } else {
        return SignalId::Invalid();
      }
    } else {
      return SignalId::Invalid();
    }
  }
  const ScopeContext& tsc = scopes_[target_sidx];
  const auto ait = tsc.inout_aliases.find(target_name);
  if (ait == tsc.inout_aliases.end() || ait->second.empty()) {
    return SignalId::Invalid();
  }
  const std::vector<InoutSlice> slices = ait->second;
  uint32_t child_w = 0u;
  bool child_signed = false;
  bool child_4s = true;
  if (const auto* st = tsc.FindDirectSignalType(target_name); st != nullptr && st->width > 0u) {
    child_w = st->width;
    child_signed = st->is_signed;
    child_4s = st->four_state;
  } else {
    for (const InoutSlice& sl : slices) {
      child_w = std::max(child_w, sl.child_lsb + sl.width);
    }
  }
  if (child_w == 0u) {
    return SignalId::Invalid();
  }
  const SignalId proxy_sid(static_cast<uint32_t>(design_.signals.size()));
  const ir::SimScope& sim_sc = design_.scopes[tsc.scope_id.Index()];
  const std::string proxy_name =
      "__cb_slice_" + target_name + "_" + std::to_string(proxy_sid.raw);
  design_.signals.push_back(ir::SimSignal{
      .id = proxy_sid,
      .scope = tsc.scope_id,
      .name = proxy_name,
      .full_path = JoinHierPath(sim_sc.full_path, proxy_name),
      .width = child_w,
      .msb = static_cast<int32_t>(child_w - 1u),
      .lsb = 0,
      .is_signed = child_signed,
      .four_state = child_4s,
      .net_kind = NetKind::kVar,
      .init_val = Logic4::AllZ(child_w, child_signed),
      .loc = loc,
  });
  design_.scopes[tsc.scope_id.Index()].signals.push_back(proxy_sid);
  if (csig.dir == lang::PortDir::kInput) {
    AddDirectContAssign(tsc.scope_id, proxy_sid, BuildInoutReadExpr(slices, loc), loc);
  }
  if (csig.dir == lang::PortDir::kOutput || csig.dir == lang::PortDir::kInout) {
    for (const InoutSlice& sl : slices) {
      if (!sl.phys_sig.IsValid() || sl.phys_sig.Index() >= design_.signals.size() ||
          sl.width == 0u) {
        continue;
      }
      ir::IrExprPtr rhs = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::SignalReadExpr{.signal = proxy_sid}, .loc = loc});
      if (sl.child_lsb != 0u || sl.width != child_w) {
        rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::SliceIrExpr{.base = std::move(rhs),
                                    .lsb_expr = MakeConstU32(sl.child_lsb, loc),
                                    .width = sl.width,
                                    .result_signed = false,
                                    .base_lsb = 0,
                                    .base_descending = true,
                                    .raw_zero_based = true},
            .loc = loc,
        });
      }
      ir::SimProcess proc;
      proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
      proc.scope = tsc.scope_id;
      proc.kind = ir::SimProcessKind::kContinuousAssign;
      proc.loc = loc;
      proc.cont_net_target = AllocNetDriver(sl.phys_sig, sl.phys_lsb, sl.width, loc);
      proc.cont_rhs = std::move(rhs);
      design_.processes.push_back(std::move(proc));
    }
  }
  return proxy_sid;
}

}  // namespace svpp::frontend::detail
