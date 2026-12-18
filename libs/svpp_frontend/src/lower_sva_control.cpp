// =============================================================================
// lower_sva_control.cpp — IEEE 1800-2023 §20.11 Assertion Control & §16.17 Expect
// =============================================================================
//
// Lowers:
//   - `$asserton`, `$assertoff`, `$assertkill`, `$assertpasson`, `$assertpassoff`,
//     `$assertfailon`, `$assertfailoff`, `$assertnonvacuouson`, `$assertvacuousoff`,
//     and `$assertcontrol(ctrl, atype, dtype, levels, scope_or_assert_list...)`
//     (both parenthesized and paren-less forms, with omitted/empty middle args)
//   - Procedural blocking `expect (property_spec) [pass_stmt] [else fail_stmt]`
//     sentinel lowered into `ir::ExpectIrStmt` + `SimConcurrentAssert(is_expect=true)`
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

ir::IrExprPtr MakeI32Const(int64_t val, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromI64(32, val, true)},
      .loc = loc,
  });
}

std::optional<int64_t> ShorthandAssertControlCode(std::string_view name) noexcept {
  if (name == "$asserton") {
    return 3;
  }
  if (name == "$assertoff") {
    return 4;
  }
  if (name == "$assertkill") {
    return 5;
  }
  if (name == "$assertpasson") {
    return 6;
  }
  if (name == "$assertpassoff") {
    return 7;
  }
  if (name == "$assertfailon") {
    return 8;
  }
  if (name == "$assertfailoff") {
    return 9;
  }
  if (name == "$assertnonvacuouson") {
    return 10;
  }
  if (name == "$assertvacuousoff") {
    return 11;
  }
  return std::nullopt;
}

std::optional<std::string> ExtractRootPath(const lang::Expr& arg) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&arg.node);
      id != nullptr && id->name == "$root") {
    return "";
  }
  if (const auto* m = std::get_if<lang::MemberExpr>(&arg.node);
      m != nullptr && m->base != nullptr) {
    if (auto p = ExtractRootPath(*m->base); p.has_value()) {
      return p->empty() ? m->member : (*p + "." + m->member);
    }
  }
  return std::nullopt;
}

std::optional<std::string> ExtractDottedIdentPath(const lang::Expr& arg) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&arg.node);
      id != nullptr && id->package_scope.empty()) {
    return id->name;
  }
  if (const auto* m = std::get_if<lang::MemberExpr>(&arg.node);
      m != nullptr && m->base != nullptr) {
    if (auto p = ExtractDottedIdentPath(*m->base); p.has_value()) {
      return *p + "." + m->member;
    }
  }
  return std::nullopt;
}

ir::IrEdge ConvertSvaEdge(lang::EdgeKind ek) noexcept {
  switch (ek) {
    case lang::EdgeKind::kNegedge:
      return ir::IrEdge::kNegedge;
    case lang::EdgeKind::kEdge:
      return ir::IrEdge::kEdge;
    case lang::EdgeKind::kLevel:
      return ir::IrEdge::kLevel;
    case lang::EdgeKind::kPosedge:
    default:
      return ir::IrEdge::kPosedge;
  }
}

void AppendUniqueSigs(std::vector<SignalId>& dst, const std::vector<SignalId>& src) {
  for (SignalId s : src) {
    if (s.IsValid() && std::ranges::find(dst, s) == dst.end()) {
      dst.push_back(s);
    }
  }
}

}  // namespace

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerAssertControlStmt(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx) {
  std::string_view name;
  const decltype(lang::CallExpr::args)* args_ptr = nullptr;

  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
      id != nullptr && !id->name.empty() && id->name.front() == '$') {
    name = id->name;
  } else if (const auto* call = std::get_if<lang::CallExpr>(&expr.node);
             call != nullptr && call->callee != nullptr) {
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && !cid->name.empty() && cid->name.front() == '$') {
      name = cid->name;
      args_ptr = &call->args;
    }
  }
  if (name.empty()) {
    return std::nullopt;
  }

  const bool is_generic = (name == "$assertcontrol");
  const auto short_code = ShorthandAssertControlCode(name);
  if (!is_generic && !short_code.has_value()) {
    return std::nullopt;
  }

  ir::AssertControlIrStmt ac;
  size_t scope_start_idx = 0;

  if (is_generic) {
    if (args_ptr == nullptr || args_ptr->empty() || (*args_ptr)[0] == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "$assertcontrol requires control_type", expr.loc));
    }
    {
      auto ctrl_e = LowerExpr(*(*args_ptr)[0], sidx, fb, nullptr, pkg_ctx);
      if (!ctrl_e.has_value()) {
        return std::unexpected(std::move(ctrl_e).error());
      }
      ac.control_type = std::move(*ctrl_e);
    }
    if (args_ptr->size() >= 2u && (*args_ptr)[1] != nullptr) {
      auto at_e = LowerExpr(*(*args_ptr)[1], sidx, fb, nullptr, pkg_ctx);
      if (!at_e.has_value()) {
        return std::unexpected(std::move(at_e).error());
      }
      ac.assertion_type = std::move(*at_e);
    } else {
      // IEEE 1800-2023 §20.11 default assertion_type: all 5 types (1|2|4|8|16 = 31).
      ac.assertion_type = MakeI32Const(31, expr.loc);
    }
    if (args_ptr->size() >= 3u && (*args_ptr)[2] != nullptr) {
      auto dt_e = LowerExpr(*(*args_ptr)[2], sidx, fb, nullptr, pkg_ctx);
      if (!dt_e.has_value()) {
        return std::unexpected(std::move(dt_e).error());
      }
      ac.directive_type = std::move(*dt_e);
    } else {
      // IEEE 1800-2023 §20.11 default directive_type: Assert|Cover|Assume (1|2|4 = 7).
      ac.directive_type = MakeI32Const(7, expr.loc);
    }
    if (args_ptr->size() >= 4u && (*args_ptr)[3] != nullptr) {
      auto lv_e = LowerExpr(*(*args_ptr)[3], sidx, fb, nullptr, pkg_ctx);
      if (!lv_e.has_value()) {
        return std::unexpected(std::move(lv_e).error());
      }
      ac.levels = std::move(*lv_e);
    } else {
      ac.levels = MakeI32Const(0, expr.loc);
    }
    scope_start_idx = 4u;
  } else {
    ac.control_type = MakeI32Const(*short_code, expr.loc);
    // IEEE 1800-2023 §20.12 shorthand tasks default to Concurrent|Immediate|ObsDef|FinDef (15).
    ac.assertion_type = MakeI32Const(15, expr.loc);
    ac.directive_type = MakeI32Const(7, expr.loc);
    if (args_ptr != nullptr && !args_ptr->empty() && (*args_ptr)[0] != nullptr) {
      auto lv_e = LowerExpr(*(*args_ptr)[0], sidx, fb, nullptr, pkg_ctx);
      if (!lv_e.has_value()) {
        return std::unexpected(std::move(lv_e).error());
      }
      ac.levels = std::move(*lv_e);
    } else {
      ac.levels = MakeI32Const(0, expr.loc);
    }
    scope_start_idx = 1u;
  }

  // Resolve target scopes and/or individual assertion labels.
  if (args_ptr != nullptr) {
    for (size_t i = scope_start_idx; i < args_ptr->size(); ++i) {
      if ((*args_ptr)[i] == nullptr) {
        continue;
      }
      const lang::Expr& targ = *(*args_ptr)[i];
      if (const auto* slit = std::get_if<lang::StringLiteralExpr>(&targ.node); slit != nullptr) {
        ac.target_paths.push_back(slit->value);
        continue;
      }
      if (auto rp = ExtractRootPath(targ); rp.has_value()) {
        ac.target_paths.push_back(rp->empty() ? "$root" : *rp);
        continue;
      }
      if (auto target_sidx = ResolveHierarchicalScopeTarget(targ, sidx, fb);
          target_sidx.has_value() && *target_sidx < scopes_.size()) {
        ac.target_paths.push_back(design_.scopes[scopes_[*target_sidx].scope_id.Index()].full_path);
        continue;
      }
      // Check `scope_expr.assert_label` (targeting a specific named assertion inside a scope).
      if (const auto* mem = std::get_if<lang::MemberExpr>(&targ.node);
          mem != nullptr && mem->base != nullptr) {
        if (auto base_sidx = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
            base_sidx.has_value() && *base_sidx < scopes_.size()) {
          const std::string& sp = design_.scopes[scopes_[*base_sidx].scope_id.Index()].full_path;
          ac.target_paths.push_back(sp + "." + mem->member);
          continue;
        }
      }
      // Fallback: bare identifier or dotted path (assertion label in current scope or module path).
      if (auto dp = ExtractDottedIdentPath(targ); dp.has_value()) {
        if (design_.scope_by_path.contains(*dp)) {
          ac.target_paths.push_back(*dp);
        } else if (sidx.has_value() && *sidx < scopes_.size()) {
          const std::string& cur_path = design_.scopes[scopes_[*sidx].scope_id.Index()].full_path;
          const std::string qual = cur_path + "." + *dp;
          ac.target_paths.push_back(qual);
        } else {
          ac.target_paths.push_back(*dp);
        }
      }
    }
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ac), .loc = expr.loc});
}

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerExpectStmt(const lang::IfStmt& node,
                                                                 std::optional<size_t> sidx,
                                                                 LocalFrameBuilder* fb,
                                                                 const std::string& pkg_ctx,
                                                                 SourceLoc loc) {
  if (node.cond == nullptr) {
    return std::nullopt;
  }
  const auto* call = std::get_if<lang::CallExpr>(&node.cond->node);
  if (call == nullptr || call->callee == nullptr || call->args.size() != 1u ||
      call->args[0] == nullptr) {
    return std::nullopt;
  }
  const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
  if (cid == nullptr || cid->name != "$__svpp_expect_stmt") {
    return std::nullopt;
  }
  const auto* key_lit = std::get_if<lang::StringLiteralExpr>(&call->args[0]->node);
  if (key_lit == nullptr || !sidx.has_value() || *sidx >= scopes_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "invalid expect statement scope", loc));
  }

  const ScopeContext& ctx = scopes_[*sidx];
  const lang::ConcurrentAssertDecl* ca = nullptr;
  for (const lang::ConcurrentAssertDecl* cand : ctx.elab->concurrent_asserts) {
    if (cand != nullptr && cand->label == key_lit->value) {
      ca = cand;
      break;
    }
  }
  if (ca == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("missing lowered expect property template '{}'", key_lit->value), loc));
  }

  std::unordered_map<std::string, const lang::SvaNamedDecl*> named_decls;
  for (const lang::SvaNamedDecl* nd : ctx.elab->sva_decls) {
    named_decls.insert_or_assign(nd->name, nd);
  }

  // Extract optional user label from `__svpp_expect_<N>__<user_label>`.
  std::string short_label;
  const std::string_view key_sv = key_lit->value;
  if (const size_t sep = key_sv.find("__", 14u); sep != std::string_view::npos) {
    short_label = std::string(key_sv.substr(sep + 2u));
  }
  const auto aid = static_cast<uint32_t>(design_.assertions.size());
  const std::string full_label = short_label.empty()
                                     ? fmt::format("{}.expect_L{}", ctx.elab->full_path, loc.line)
                                     : (ctx.elab->full_path + "." + short_label);

  ir::SimConcurrentAssert ir_a;
  ir_a.id = aid;
  ir_a.scope = ctx.scope_id;
  ir_a.label = full_label;
  ir_a.kind = ir::AssertKind::kExpect;
  ir_a.is_expect = true;
  ir_a.loc = loc;

  // Build local frame inheriting caller's automatic slots (IEEE §16.17: automatic variables
  // referenced in `expect` are captured at statement execution time) plus any SVA locals.
  LocalFrameBuilder exp_fb;
  if (fb != nullptr) {
    exp_fb.slot_by_name = fb->slot_by_name;
    exp_fb.type_by_name = fb->type_by_name;
    exp_fb.static_signals = fb->static_signals;
    exp_fb.static_types = fb->static_types;
    exp_fb.static_arrays = fb->static_arrays;
    if (fb->slots != nullptr) {
      ir_a.local_vars = *fb->slots;
    }
  }
  exp_fb.slots = &ir_a.local_vars;

  std::optional<lang::EventControl> inferred_clk;
  lang::ExprPtr inferred_disable;
  std::unordered_map<std::string, const lang::Expr*> top_subst;

  if (ca->prop.clock_event.has_value()) {
    inferred_clk = lang::EventControl{};
    inferred_clk->is_star = ca->prop.clock_event->is_star;
    for (const lang::EventTerm& t : ca->prop.clock_event->terms) {
      inferred_clk->terms.push_back(lang::EventTerm{
          .edge = t.edge,
          .expr = nullptr,
      });
    }
  }
  const lang::EventControl* explicit_clk_ptr =
      ca->prop.clock_event.has_value() ? &(*ca->prop.clock_event) : nullptr;

  if (ca->prop.root_prop != nullptr) {
    auto rp = LowerSvaPropNode(*ca->prop.root_prop, *sidx, &exp_fb, named_decls, top_subst,
                               inferred_clk, inferred_disable, ir_a.async_abort_signals);
    if (!rp.has_value()) {
      return std::unexpected(std::move(rp).error());
    }
    ir_a.root_prop = std::move(*rp);
  }

  // Bind clock signal: explicit `@(...)` on `expect`, or inferred from named property, or default.
  const lang::EventControl* clk_ev = explicit_clk_ptr;
  if (clk_ev == nullptr && inferred_clk.has_value() && !inferred_clk->terms.empty()) {
    clk_ev = &(*inferred_clk);
  }
  if (clk_ev != nullptr && !clk_ev->terms.empty()) {
    const lang::EventTerm& term = clk_ev->terms[0];
    ir_a.clock_edge = ConvertSvaEdge(term.edge);
    if (term.expr != nullptr) {
      if (const auto* clk_id = std::get_if<lang::IdentExpr>(&term.expr->node); clk_id != nullptr) {
        if (const auto csig = LookupScopeSignal(*sidx, clk_id->name); csig.has_value()) {
          ir_a.clock_sig = *csig;
        }
      }
    }
  } else if (ctx.default_clocking_idx.has_value()) {
    const ir::SimClockingBlock& cb = design_.clockings[*ctx.default_clocking_idx];
    ir_a.clock_sig = cb.clock_sig;
    ir_a.clock_edge = cb.clock_edge;
  }

  // Bind `disable iff`: explicit on `expect`, inferred from named property, or `default disable
  // iff`.
  const lang::Expr* dis_expr = ca->prop.disable_iff.get();
  if (dis_expr == nullptr && inferred_disable != nullptr) {
    dis_expr = inferred_disable.get();
  }
  if (dis_expr == nullptr && ctx.elab->default_disable_iff != nullptr) {
    dis_expr = ctx.elab->default_disable_iff->cond.get();
  }
  if (dis_expr != nullptr) {
    auto dis_ir = LowerExpr(*dis_expr, sidx, &exp_fb, nullptr, pkg_ctx);
    if (!dis_ir.has_value()) {
      return std::unexpected(std::move(dis_ir).error());
    }
    ir_a.disable_iff = std::move(*dis_ir);
    if (ir_a.disable_iff != nullptr) {
      std::vector<SignalId> dis_reads;
      CollectExprReads(*ir_a.disable_iff, dis_reads);
      AppendUniqueSigs(ir_a.disable_signals, dis_reads);
    }
  }

  design_.assertions.push_back(std::move(ir_a));

  ir::ExpectIrStmt exp_stmt;
  exp_stmt.assertion_id = aid;
  exp_stmt.scope = ctx.scope_id;
  exp_stmt.label = full_label;
  if (node.then_branch != nullptr) {
    auto ps = LowerStmt(*node.then_branch, sidx, fb, pkg_ctx);
    if (!ps.has_value()) {
      return std::unexpected(std::move(ps).error());
    }
    if (!std::holds_alternative<ir::NopStmt>((*ps)->node)) {
      exp_stmt.pass_stmt = std::move(*ps);
    }
  }
  if (node.else_branch != nullptr) {
    auto fs = LowerStmt(*node.else_branch, sidx, fb, pkg_ctx);
    if (!fs.has_value()) {
      return std::unexpected(std::move(fs).error());
    }
    if (!std::holds_alternative<ir::NopStmt>((*fs)->node)) {
      exp_stmt.fail_stmt = std::move(*fs);
    }
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(exp_stmt), .loc = loc});
}

}  // namespace svpp::frontend::detail
