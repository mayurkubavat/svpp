/// @file lower_sva.cpp
/// @brief SVA sequence event normalization, untyped checker port inference,
///        and sampled-value function clock resolution.

#include <fmt/format.h>

#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

// §9.4.2.4. The SDK checks bare names in process sensitivity lists as nets
// before lowering. Express a declared sequence reference as its equivalent
// zero-argument call, leaving unknown names for the normal net diagnostics.
void NormalizeSequenceEvents(lang::CompilationUnit& unit) {
  for (auto& module : unit.modules) {
    std::unordered_set<std::string_view> sequences;
    for (const auto& item : module.items) {
      const auto* seq = std::get_if<lang::SvaNamedDecl>(&item.node);
      if (seq != nullptr && seq->is_sequence) {
        sequences.insert(seq->name);
      }
    }
    if (sequences.empty()) {
      continue;
    }
    for (auto& item : module.items) {
      auto* proc = std::get_if<lang::ProcessDecl>(&item.node);
      if (proc == nullptr || proc->body == nullptr) {
        continue;
      }
      auto* ctrl = std::get_if<lang::EventCtrlStmt>(&proc->body->node);
      if (ctrl == nullptr || ctrl->control.terms.size() != 1u) {
        continue;
      }
      auto& term = ctrl->control.terms[0];
      if (term.edge != lang::EdgeKind::kLevel || term.expr == nullptr) {
        continue;
      }
      const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node);
      if (id != nullptr && id->package_scope.empty() && sequences.contains(id->name)) {
        const auto loc = term.expr->loc;
        lang::CallExpr call;
        call.callee = std::move(term.expr);
        term.expr = std::make_unique<lang::Expr>(lang::Expr{.node = std::move(call), .loc = loc});
      }
    }
  }
}

Status Lowerer::LowerScopeAssertions(size_t sidx) {
  return LowerScopeAssertionsFull(sidx);
}

lang::ElaboratedSignal Lowerer::ResolveCheckerUntypedPort(const lang::ElaboratedSignal& port,
                                                          size_t parent_ctx_idx,
                                                          const lang::Expr* conn_expr) const {
  lang::ElaboratedSignal out = port;
  const ScopeContext& pctx = scopes_[parent_ctx_idx];
  const std::string lookup_name = [&]() -> std::string {
    if (conn_expr == nullptr) {
      return port.name;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&conn_expr->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      return id->name;
    }
    return {};
  }();

  if (!lookup_name.empty()) {
    if (const auto tit = pctx.signal_types.find(lookup_name); tit != pctx.signal_types.end()) {
      out.type = tit->second;
      out.type.net_kind = lang::NetKind::kNone;
      return out;
    }
  }
  if (conn_expr != nullptr) {
    const uint32_t w = InferAstExprWidth(*conn_expr, parent_ctx_idx, nullptr);
    if (w > 1u) {
      out.type.width = w;
      out.type.msb = static_cast<int32_t>(w - 1u);
      out.type.lsb = 0;
    }
  }
  return out;
}

std::optional<std::pair<SignalId, ir::IrEdge>> Lowerer::ResolveSampledFuncClock(
    const lang::EventControl* explicit_ev, std::optional<size_t> sidx) const {
  auto to_ir_edge = [](lang::EdgeKind ek) noexcept {
    if (ek == lang::EdgeKind::kNegedge) {
      return ir::IrEdge::kNegedge;
    }
    if (ek == lang::EdgeKind::kEdge) {
      return ir::IrEdge::kEdge;
    }
    if (ek == lang::EdgeKind::kLevel) {
      return ir::IrEdge::kLevel;
    }
    return ir::IrEdge::kPosedge;
  };
  if (explicit_ev != nullptr && !explicit_ev->terms.empty() && sidx.has_value()) {
    const lang::EventTerm& term = explicit_ev->terms[0];
    if (term.expr != nullptr) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node); id != nullptr) {
        if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
          return std::make_pair(*sid, to_ir_edge(term.edge));
        }
      }
    }
  }
  if (current_proc_clock_.has_value()) {
    return current_proc_clock_;
  }
  if (sidx.has_value()) {
    const auto cb_idx = scopes_[*sidx].default_clocking_idx;
    if (cb_idx.has_value()) {
      const ir::SimClockingBlock& cb = design_.clockings[*cb_idx];
      if (cb.clock_sig.IsValid()) {
        return std::make_pair(cb.clock_sig, cb.clock_edge);
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
