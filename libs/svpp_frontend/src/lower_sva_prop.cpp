/**
 * @file lower_sva_prop.cpp
 * @brief SVA property lowering, sequence-event lowering, and full scope concurrent assertion
 * lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_sva_internal.hpp"

namespace svpp::frontend::detail {

namespace {

ir::IrEdge ConvertEdgeKind(lang::EdgeKind ek) noexcept {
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

// Event actuals must be static, including references nested in expressions.
// Check them during the same traversal that creates the sequence instance.

void AppendUniqueSignals(std::vector<SignalId>& dst, const std::vector<SignalId>& src) {
  for (SignalId s : src) {
    if (s.IsValid() && std::ranges::find(dst, s) == dst.end()) {
      dst.push_back(s);
    }
  }
}

void AppendUniqueClock(std::vector<ir::SvaClockEvent>& dst, const ir::SvaClockEvent& primary,
                       const ir::SvaClockEvent& ev) {
  if (!ev.IsValid() || ev == primary) {
    return;
  }
  if (std::ranges::find(dst, ev) == dst.end()) {
    dst.push_back(ev);
  }
}

void CollectSeqExtraClocks(const ir::SvaSeqNode* n, const ir::SvaClockEvent& primary,
                           std::vector<ir::SvaClockEvent>& out) {
  if (n == nullptr) {
    return;
  }
  if (n->kind == ir::SvaSeqNode::Kind::kClocked) {
    AppendUniqueClock(out, primary, n->clock);
  }
  CollectSeqExtraClocks(n->lhs.get(), primary, out);
  CollectSeqExtraClocks(n->rhs.get(), primary, out);
}

void CollectPropExtraClocks(const ir::SvaPropNode* n, const ir::SvaClockEvent& primary,
                            std::vector<ir::SvaClockEvent>& out) {
  if (n == nullptr) {
    return;
  }
  if (n->kind == ir::SvaPropNode::Kind::kClocked) {
    AppendUniqueClock(out, primary, n->clock);
  }
  CollectSeqExtraClocks(n->seq.get(), primary, out);
  CollectPropExtraClocks(n->lhs.get(), primary, out);
  CollectPropExtraClocks(n->rhs.get(), primary, out);
}

}  // namespace

Result<ir::SvaPropNodePtr> Lowerer::LowerSvaPropNode(
    const lang::SvaPropExpr& prop, size_t sidx, LocalFrameBuilder* fb,
    const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
    const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
    std::optional<lang::EventControl>& inferred_clk, lang::ExprPtr& inferred_disable,
    std::vector<SignalId>& async_abort_signals, uint32_t depth) {
  if (depth > 16u) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "SVA property expansion depth limit exceeded", prop.loc));
  }

  auto make_prop = [&](ir::SvaPropNode::Kind k) {
    auto n = std::make_unique<ir::SvaPropNode>();
    n->kind = k;
    return n;
  };

  auto eval_prop_bound = [&](const lang::ExprPtr& e, uint32_t fallback) -> uint32_t {
    if (e == nullptr) {
      return fallback;
    }
    const lang::Expr* target = e.get();
    lang::ExprPtr owned;
    if (!arg_subst.empty()) {
      owned = CloneAndSubstExpr(*e, arg_subst);
      if (owned != nullptr) {
        target = owned.get();
      }
    }
    if (auto v = EvalStaticI64(*target, sidx); v.has_value() && *v >= 0) {
      return static_cast<uint32_t>(*v);
    }
    return fallback;
  };

  switch (prop.kind) {
    case lang::SvaPropExpr::Kind::kSequence: {
      // Check if this sequence node is actually a named `property` invocation!
      if (prop.seq != nullptr && prop.seq->kind == lang::SvaSeqExpr::Kind::kBool &&
          prop.seq->expr != nullptr) {
        const decltype(lang::CallExpr::args)* call_args = nullptr;
        const ResolvedSvaNamedDecl resolved_prop =
            ResolveSvaNamedDeclExpr(*prop.seq->expr, sidx, /*expect_sequence=*/false, named_decls,
                                    arg_subst, call_args);
        const lang::SvaNamedDecl* pdecl = resolved_prop.decl;
        if (pdecl != nullptr && pdecl->body.root_prop != nullptr) {
          const lang::GenerateContext* caller_gctx = ActiveGenCtxForScope(sidx);
          const lang::GenerateContext* callee_gctx = resolved_prop.gen_ctx;
          std::vector<lang::ExprPtr> owned_args;
          std::unordered_map<std::string, const lang::Expr*> sub_map;
          if (call_args != nullptr) {
            owned_args.reserve(call_args->size());
            for (size_t k = 0; k < pdecl->formal_args.size() && k < call_args->size(); ++k) {
              if ((*call_args)[k] != nullptr) {
                lang::ExprPtr resolved_arg = RewriteSvaExprForCallee(
                    *(*call_args)[k], sidx, caller_gctx, sidx, callee_gctx, fb, arg_subst);
                const lang::Expr* ptr =
                    resolved_arg != nullptr ? resolved_arg.get() : (*call_args)[k].get();
                owned_args.push_back(std::move(resolved_arg));
                sub_map[pdecl->formal_args[k]] = ptr;
              }
            }
          }
          const ScopedGenCtx decl_gen_guard(active_gen_ctx_, active_gen_scope_, callee_gctx, sidx);
          if (!inferred_clk.has_value() && pdecl->body.clock_event.has_value()) {
            inferred_clk = lang::EventControl{};
            inferred_clk->is_star = pdecl->body.clock_event->is_star;
            for (const lang::EventTerm& t : pdecl->body.clock_event->terms) {
              inferred_clk->terms.push_back(lang::EventTerm{
                  .edge = t.edge,
                  .expr = t.expr != nullptr
                              ? RewriteSvaExprForCallee(*t.expr, sidx, callee_gctx, sidx,
                                                        caller_gctx, fb, sub_map,
                                                        /*in_substituted=*/false,
                                                        /*force_root=*/true)
                              : nullptr,
              });
            }
          }
          if (inferred_disable == nullptr && pdecl->body.disable_iff != nullptr) {
            inferred_disable = RewriteSvaExprForCallee(*pdecl->body.disable_iff, sidx, callee_gctx,
                                                       sidx, caller_gctx, fb, sub_map,
                                                       /*in_substituted=*/false,
                                                       /*force_root=*/true);
          }
          auto res = [&] {
            const ScopedValue slots_guard(fb->slot_by_name);
            const ScopedValue types_guard(fb->type_by_name);
            for (const lang::VarDecl& lv : pdecl->local_vars) {
              const lang::ResolvedType rt = ResolveAstTypeQuick(lv.type, sidx);
              Logic4 init_v = DefaultInitForType(rt);
              if (lv.init != nullptr) {
                if (auto sv = EvalStaticLogic(*lv.init, sidx); sv.has_value()) {
                  init_v = sv->Resize(rt.width, rt.is_signed);
                }
              }
              (void)AddLocalSlot(*fb, lv.name, rt, std::move(init_v), lv.unpacked_dims, sidx,
                                 &lv.type);
            }
            return LowerSvaPropNode(*pdecl->body.root_prop, sidx, fb, named_decls, sub_map,
                                    inferred_clk, inferred_disable, async_abort_signals, depth + 1);
          }();
          if (!res.has_value()) {
            return res;
          }
          if (pdecl->body.clock_event.has_value() && !pdecl->body.clock_event->terms.empty()) {
            lang::EventControl sub_ev;
            sub_ev.is_star = pdecl->body.clock_event->is_star;
            for (const lang::EventTerm& t : pdecl->body.clock_event->terms) {
              sub_ev.terms.push_back(lang::EventTerm{
                  .edge = t.edge,
                  .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, sub_map) : nullptr,
              });
            }
            if (const auto clk = ResolveSampledFuncClock(&sub_ev, sidx); clk.has_value()) {
              auto wrapped = make_prop(ir::SvaPropNode::Kind::kClocked);
              wrapped->clock = ir::SvaClockEvent{.sig = clk->first, .edge = clk->second};
              wrapped->lhs = std::move(*res);
              return wrapped;
            }
          }
          return res;
        }
      }

      auto n = make_prop(ir::SvaPropNode::Kind::kSequence);
      n->is_strong = prop.is_strong;
      SVPP_ASSIGN_OR_RETURN(n->seq, LowerSvaSeqNode(*prop.seq, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kOverlapImpl:
    case lang::SvaPropExpr::Kind::kNonOverlapImpl: {
      auto n = make_prop(prop.kind == lang::SvaPropExpr::Kind::kOverlapImpl
                             ? ir::SvaPropNode::Kind::kOverlapImpl
                             : ir::SvaPropNode::Kind::kNonOverlapImpl);
      SVPP_ASSIGN_OR_RETURN(n->seq, LowerSvaSeqNode(*prop.seq, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      SVPP_ASSIGN_OR_RETURN(
          n->rhs, LowerSvaPropNode(*prop.rhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kNot: {
      auto n = make_prop(ir::SvaPropNode::Kind::kNot);
      SVPP_ASSIGN_OR_RETURN(
          n->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kAnd:
    case lang::SvaPropExpr::Kind::kOr:
    case lang::SvaPropExpr::Kind::kUntil:
    case lang::SvaPropExpr::Kind::kSUntil:
    case lang::SvaPropExpr::Kind::kUntilWith:
    case lang::SvaPropExpr::Kind::kSUntilWith: {
      ir::SvaPropNode::Kind k = ir::SvaPropNode::Kind::kAnd;
      if (prop.kind == lang::SvaPropExpr::Kind::kOr) {
        k = ir::SvaPropNode::Kind::kOr;
      } else if (prop.kind == lang::SvaPropExpr::Kind::kUntil) {
        k = ir::SvaPropNode::Kind::kUntil;
      } else if (prop.kind == lang::SvaPropExpr::Kind::kSUntil) {
        k = ir::SvaPropNode::Kind::kSUntil;
      } else if (prop.kind == lang::SvaPropExpr::Kind::kUntilWith) {
        k = ir::SvaPropNode::Kind::kUntilWith;
      } else if (prop.kind == lang::SvaPropExpr::Kind::kSUntilWith) {
        k = ir::SvaPropNode::Kind::kSUntilWith;
      }
      auto n = make_prop(k);
      SVPP_ASSIGN_OR_RETURN(
          n->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      SVPP_ASSIGN_OR_RETURN(
          n->rhs, LowerSvaPropNode(*prop.rhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kIfElse: {
      auto n = make_prop(ir::SvaPropNode::Kind::kIfElse);
      SVPP_ASSIGN_OR_RETURN(n->cond, LowerSvaExprWithSubst(*prop.cond, sidx, fb, arg_subst));
      SVPP_ASSIGN_OR_RETURN(
          n->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      if (prop.rhs != nullptr) {
        SVPP_ASSIGN_OR_RETURN(
            n->rhs, LowerSvaPropNode(*prop.rhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                     inferred_disable, async_abort_signals, depth + 1));
      }
      return n;
    }

    case lang::SvaPropExpr::Kind::kAcceptOn:
    case lang::SvaPropExpr::Kind::kRejectOn:
    case lang::SvaPropExpr::Kind::kSyncAcceptOn:
    case lang::SvaPropExpr::Kind::kSyncRejectOn: {
      ir::SvaPropNode::Kind k = ir::SvaPropNode::Kind::kAcceptOn;
      bool is_async = false;
      if (prop.kind == lang::SvaPropExpr::Kind::kAcceptOn) {
        k = ir::SvaPropNode::Kind::kAcceptOn;
        is_async = true;
      } else if (prop.kind == lang::SvaPropExpr::Kind::kRejectOn) {
        k = ir::SvaPropNode::Kind::kRejectOn;
        is_async = true;
      } else if (prop.kind == lang::SvaPropExpr::Kind::kSyncAcceptOn) {
        k = ir::SvaPropNode::Kind::kSyncAcceptOn;
      } else {
        k = ir::SvaPropNode::Kind::kSyncRejectOn;
      }
      auto n = make_prop(k);
      SVPP_ASSIGN_OR_RETURN(n->cond, LowerSvaExprWithSubst(*prop.cond, sidx, fb, arg_subst));
      if (is_async && n->cond != nullptr) {
        std::vector<SignalId> reads;
        CollectExprReads(*n->cond, reads);
        AppendUniqueSignals(async_abort_signals, reads);
      }
      SVPP_ASSIGN_OR_RETURN(
          n->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kImplies: {
      // IEEE 1800-2023 §16.12.7 & §16.14.8(h): preserve `implies` node so false LHS yields
      // a vacuous pass rather than a non-vacuous pass via `(not lhs) or rhs`.
      auto n = make_prop(ir::SvaPropNode::Kind::kImplies);
      SVPP_ASSIGN_OR_RETURN(
          n->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      SVPP_ASSIGN_OR_RETURN(
          n->rhs, LowerSvaPropNode(*prop.rhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kIff: {
      // IEEE 1800-2023 §16.12.8: `lhs iff rhs` === `(lhs and rhs) or ((not lhs) and (not rhs))`.
      auto both_t = make_prop(ir::SvaPropNode::Kind::kAnd);
      SVPP_ASSIGN_OR_RETURN(
          both_t->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                        inferred_disable, async_abort_signals, depth + 1));
      SVPP_ASSIGN_OR_RETURN(
          both_t->rhs, LowerSvaPropNode(*prop.rhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                        inferred_disable, async_abort_signals, depth + 1));
      auto nl = make_prop(ir::SvaPropNode::Kind::kNot);
      SVPP_ASSIGN_OR_RETURN(
          nl->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                    inferred_disable, async_abort_signals, depth + 1));
      auto nr = make_prop(ir::SvaPropNode::Kind::kNot);
      SVPP_ASSIGN_OR_RETURN(
          nr->lhs, LowerSvaPropNode(*prop.rhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                    inferred_disable, async_abort_signals, depth + 1));
      auto both_f = make_prop(ir::SvaPropNode::Kind::kAnd);
      both_f->lhs = std::move(nl);
      both_f->rhs = std::move(nr);
      auto n = make_prop(ir::SvaPropNode::Kind::kOr);
      n->lhs = std::move(both_t);
      n->rhs = std::move(both_f);
      return n;
    }

    case lang::SvaPropExpr::Kind::kNexttime:
    case lang::SvaPropExpr::Kind::kSNexttime: {
      // IEEE 1800-2023 §16.12.10: `nexttime [n] lhs` / `s_nexttime [n] lhs` (default n = 1).
      const uint32_t delay =
          prop.has_range ? eval_prop_bound(prop.range_min_expr, prop.range_min) : 1u;
      auto n = make_prop(ir::SvaPropNode::Kind::kAlways);
      n->is_strong = (prop.kind == lang::SvaPropExpr::Kind::kSNexttime) || prop.is_strong;
      n->has_range = true;
      n->range_min = delay;
      n->range_max = delay;
      SVPP_ASSIGN_OR_RETURN(
          n->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kAlways:
    case lang::SvaPropExpr::Kind::kSAlways:
    case lang::SvaPropExpr::Kind::kSEventually:
    case lang::SvaPropExpr::Kind::kEventually: {
      ir::SvaPropNode::Kind k = ir::SvaPropNode::Kind::kAlways;
      if (prop.kind == lang::SvaPropExpr::Kind::kSEventually) {
        k = ir::SvaPropNode::Kind::kSEventually;
      } else if (prop.kind == lang::SvaPropExpr::Kind::kEventually) {
        k = ir::SvaPropNode::Kind::kEventually;
      }
      auto n = make_prop(k);
      n->is_strong = (prop.kind == lang::SvaPropExpr::Kind::kSAlways) || prop.is_strong;
      n->has_range = prop.has_range;
      n->range_min = eval_prop_bound(prop.range_min_expr, prop.range_min);
      n->range_max = (prop.range_max == lang::kSvaUnbounded && prop.range_max_expr == nullptr)
                         ? ir::kIrSvaUnbounded
                         : eval_prop_bound(prop.range_max_expr, prop.range_max);
      SVPP_ASSIGN_OR_RETURN(
          n->lhs, LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                                   inferred_disable, async_abort_signals, depth + 1));
      return n;
    }

    case lang::SvaPropExpr::Kind::kClocked: {
      std::optional<lang::EventControl> local_clk;
      if (prop.clock_event.has_value()) {
        local_clk = lang::EventControl{};
        local_clk->is_star = prop.clock_event->is_star;
        for (const lang::EventTerm& t : prop.clock_event->terms) {
          local_clk->terms.push_back(lang::EventTerm{
              .edge = t.edge,
              .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, arg_subst) : nullptr,
          });
        }
        if (!inferred_clk.has_value()) {
          const lang::GenerateContext* cur_gctx = ActiveGenCtxForScope(sidx);
          inferred_clk = lang::EventControl{};
          inferred_clk->is_star = local_clk->is_star;
          for (const lang::EventTerm& t : prop.clock_event->terms) {
            inferred_clk->terms.push_back(lang::EventTerm{
                .edge = t.edge,
                .expr = t.expr != nullptr
                            ? RewriteSvaExprForCallee(*t.expr, sidx, cur_gctx, sidx, nullptr, fb,
                                                      arg_subst, /*in_substituted=*/false,
                                                      /*force_root=*/true)
                            : nullptr,
            });
          }
        }
      }
      if (prop.lhs == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "empty clocked SVA property", prop.loc));
      }
      SVPP_ASSIGN_OR_RETURN(
          ir::SvaPropNodePtr inner,
          LowerSvaPropNode(*prop.lhs, sidx, fb, named_decls, arg_subst, inferred_clk,
                           inferred_disable, async_abort_signals, depth + 1));
      if (local_clk.has_value()) {
        if (const auto clk = ResolveSampledFuncClock(&*local_clk, sidx); clk.has_value()) {
          auto wrapped = make_prop(ir::SvaPropNode::Kind::kClocked);
          wrapped->clock = ir::SvaClockEvent{.sig = clk->first, .edge = clk->second};
          wrapped->lhs = std::move(inner);
          return wrapped;
        }
      }
      return inner;
    }
  }
  return std::unexpected(Error::Make(ErrorCode::kInternal, "unhandled SvaPropExpr kind", prop.loc));
}

// §9.4.2.4. A sequence used as an event has its own static instance. Its
// sampling does not depend on when the procedural statement starts waiting.
Result<std::optional<uint32_t>> Lowerer::LowerSequenceEvent(const lang::Expr& expr, size_t sidx,
                                                            const LocalFrameBuilder* caller) {
  const lang::Expr* target = &expr;
  if (const auto* mem = std::get_if<lang::MemberExpr>(&target->node);
      mem != nullptr && mem->member == "triggered" && mem->base != nullptr) {
    target = mem->base.get();
  } else if (const auto* tcall = std::get_if<lang::CallExpr>(&target->node);
             tcall != nullptr && tcall->args.empty() && tcall->callee != nullptr) {
    if (const auto* tmem = std::get_if<lang::MemberExpr>(&tcall->callee->node);
        tmem != nullptr && tmem->member == "triggered" && tmem->base != nullptr) {
      target = tmem->base.get();
    }
  }
  size_t seq_sidx = sidx;
  std::string seq_name;
  std::string explicit_gen_pfx;
  const lang::CallExpr* call = std::get_if<lang::CallExpr>(&target->node);
  const lang::Expr* callee_expr = (call == nullptr) ? target : call->callee.get();
  if (callee_expr == nullptr) {
    return std::nullopt;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&callee_expr->node); id != nullptr) {
    if (!id->package_scope.empty() ||
        (caller != nullptr &&
         (caller->slot_by_name.contains(id->name) || caller->static_signals.contains(id->name)))) {
      return std::nullopt;
    }
    seq_name = id->name;
  } else if (const auto* hmem = std::get_if<lang::MemberExpr>(&callee_expr->node);
             hmem != nullptr && hmem->base != nullptr) {
    if (const auto hier_sidx = ResolveHierarchicalScopeTarget(*hmem->base, sidx, caller);
        hier_sidx.has_value() && *hier_sidx < scopes_.size()) {
      seq_sidx = *hier_sidx;
      seq_name = hmem->member;
    } else if (const auto gpfx = TryFormatGenBlockPrefix(*hmem->base, sidx); gpfx.has_value()) {
      explicit_gen_pfx = *gpfx;
      seq_name = hmem->member;
    } else {
      return std::nullopt;
    }
  } else {
    return std::nullopt;
  }
  const ScopeContext& ctx = scopes_[seq_sidx];
  const auto& decls = ctx.elab->SvaDecls();
  if (decls.empty()) {
    return std::nullopt;
  }
  const std::unordered_map<std::string, const lang::SvaNamedDecl*> empty_fallback;
  const ResolvedSvaNamedDecl resolved_seq = ResolveSvaNamedDecl(
      seq_sidx, seq_name, /*expect_sequence=*/true, empty_fallback, explicit_gen_pfx);
  if (resolved_seq.decl == nullptr || resolved_seq.decl->body.root_seq == nullptr) {
    return std::nullopt;
  }
  if ((call == nullptr ? 0u : call->args.size()) != resolved_seq.decl->formal_args.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "wrong argument count for sequence event", expr.loc));
  }
  const bool argless = (call == nullptr || call->args.empty());
  const std::string_view seq_pfx = (resolved_seq.gen_ctx != nullptr)
                                       ? std::string_view(resolved_seq.gen_ctx->prefix)
                                       : std::string_view{};
  if (call == nullptr && explicit_gen_pfx.empty() && seq_sidx == sidx) {
    if (const lang::GenerateContext* cgctx = ActiveGenCtxForScope(sidx);
        cgctx != nullptr && !cgctx->prefix.empty()) {
      std::string_view walk = cgctx->prefix;
      while (walk.size() > seq_pfx.size()) {
        if (ctx.HasDirectBinding(fmt::format("{}.{}", walk, seq_name))) {
          return std::nullopt;
        }
        const size_t dot = walk.rfind('.');
        if (dot == std::string_view::npos) {
          break;
        }
        walk = walk.substr(0, dot);
      }
    }
  }
  const std::string cache_key =
      argless ? fmt::format("{}:{}:{}", seq_sidx, seq_pfx, seq_name) : std::string{};
  if (argless) {
    if (const auto cit = seq_event_monitors_.find(cache_key); cit != seq_event_monitors_.end()) {
      return cit->second;
    }
  }
  std::unordered_map<std::string, const lang::SvaNamedDecl*> named_decls;
  const auto& decl_gctxs = ctx.elab->SvaDeclGenCtxs();
  for (size_t di = 0; di < decls.size(); ++di) {
    if (di >= decl_gctxs.size() || decl_gctxs[di] == nullptr || decl_gctxs[di]->prefix.empty()) {
      named_decls.insert_or_assign(decls[di]->name, decls[di]);
    }
  }
  ir::SimConcurrentAssert monitor;
  monitor.scope = ctx.scope_id;
  monitor.loc = expr.loc;
  LocalFrameBuilder frame;
  frame.slots = &monitor.local_vars;
  frame.assignment_forbidden = true;
  std::optional<lang::EventControl> inferred_clk;
  const lang::GenerateContext* caller_gctx = ActiveGenCtxForScope(sidx);
  std::vector<lang::ExprPtr> owned_args;
  std::unordered_map<std::string, const lang::Expr*> sub_map;
  if (call != nullptr && !call->args.empty()) {
    owned_args.reserve(call->args.size());
    SvaExprClone cloner{.event_caller = caller, .event_frame = &frame};
    const std::unordered_map<std::string, const lang::Expr*> empty_subst;
    for (size_t k = 0; k < resolved_seq.decl->formal_args.size() && k < call->args.size(); ++k) {
      if (call->args[k] == nullptr) {
        continue;
      }
      (void)cloner.CloneAndSubstExpr(*call->args[k], empty_subst);
      if (cloner.automatic_arg != nullptr) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "sequence event arguments must be static (IEEE §9.4.2.4)",
                                           cloner.automatic_arg->loc));
      }
      lang::ExprPtr rewritten = RewriteSvaExprForCallee(
          *call->args[k], sidx, caller_gctx, seq_sidx, resolved_seq.gen_ctx, &frame, empty_subst);
      const lang::Expr* ptr = rewritten != nullptr ? rewritten.get() : call->args[k].get();
      owned_args.push_back(std::move(rewritten));
      sub_map[resolved_seq.decl->formal_args[k]] = ptr;
    }
  }
  SVPP_ASSIGN_OR_RETURN(
      monitor.event_sequence,
      LowerSvaSeqDeclBody(resolved_seq, seq_sidx, &frame, named_decls, sub_map,
                          (seq_sidx == sidx) ? caller_gctx : nullptr, inferred_clk, /*depth=*/0));
  const ScopedGenCtx clk_gen_guard(active_gen_ctx_, active_gen_scope_,
                                   (seq_sidx == sidx) ? caller_gctx : resolved_seq.gen_ctx,
                                   seq_sidx);
  const auto clock = ResolveSampledFuncClock(inferred_clk ? &*inferred_clk : nullptr, seq_sidx);
  if (!clock.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "sequence event requires a clock", expr.loc));
  }
  monitor.clock_sig = clock->first;
  monitor.clock_edge = clock->second;
  const auto index = static_cast<uint32_t>(design_.assertions.size());
  monitor.id = index;
  design_.assertions.push_back(std::move(monitor));
  if (argless) {
    seq_event_monitors_.emplace(cache_key, index);
  }
  return index;
}

Status Lowerer::LowerScopeAssertionsFull(size_t sidx) {
  const ScopeContext& ctx = scopes_[sidx];
  std::unordered_map<std::string, const lang::SvaNamedDecl*> named_decls;
  const auto& sva_decls = ctx.elab->SvaDecls();
  const auto& sva_decl_gctxs = ctx.elab->SvaDeclGenCtxs();
  for (size_t di = 0; di < sva_decls.size(); ++di) {
    if (di >= sva_decl_gctxs.size() || sva_decl_gctxs[di] == nullptr ||
        sva_decl_gctxs[di]->prefix.empty()) {
      named_decls.insert_or_assign(sva_decls[di]->name, sva_decls[di]);
    }
  }

  const auto& concurrent_asserts = ctx.elab->ConcurrentAsserts();
  const auto& concurrent_assert_gen_ctxs = ctx.elab->ConcurrentAssertGenCtxs();
  for (size_t cai = 0; cai < concurrent_asserts.size(); ++cai) {
    const lang::ConcurrentAssertDecl* ca = concurrent_asserts[cai];
    if (ca->kind == lang::ConcurrentAssertDecl::Kind::kRestrict) {
      // IEEE 1800-2023 §16.14.4: `restrict property` is formal-only and ignored in simulation.
      continue;
    }
    if (ca->label.starts_with("__svpp_expect_")) {
      // Lowered on demand by `TryLowerExpectStmt` with the caller's automatic local frame.
      continue;
    }
    const lang::GenerateContext* gctx =
        cai < concurrent_assert_gen_ctxs.size() ? concurrent_assert_gen_ctxs[cai].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, gctx, sidx);
    ir::SimConcurrentAssert ir_a;
    ir_a.id = static_cast<uint32_t>(design_.assertions.size());
    ir_a.scope = ctx.scope_id;
    const std::string label_base = (gctx != nullptr && !gctx->prefix.empty())
                                       ? (ctx.elab->full_path + "." + gctx->prefix)
                                       : ctx.elab->full_path;
    ir_a.label = ca->label.empty() ? fmt::format("{}.sva_{}", label_base, ir_a.id)
                                   : (label_base + "." + ca->label);
    ir_a.hier_scope_path = ca->label.empty() ? label_base : ir_a.label;
    if (ca->kind == lang::ConcurrentAssertDecl::Kind::kAssume) {
      ir_a.kind = ir::AssertKind::kAssume;
    } else if (ca->kind == lang::ConcurrentAssertDecl::Kind::kCover) {
      ir_a.kind = ir::AssertKind::kCover;
    } else {
      ir_a.kind = ir::AssertKind::kAssert;
    }
    ir_a.loc = ca->loc;

    LocalFrameBuilder fb;
    fb.slots = &ir_a.local_vars;
    fb.assignment_forbidden = true;
    std::optional<lang::EventControl> inferred_clk;
    lang::ExprPtr inferred_disable;
    std::unordered_map<std::string, const lang::Expr*> top_subst;

    if (ca->prop.clock_event.has_value()) {
      inferred_clk = lang::EventControl{};
      inferred_clk->is_star = ca->prop.clock_event->is_star;
      for (const lang::EventTerm& t : ca->prop.clock_event->terms) {
        inferred_clk->terms.push_back(lang::EventTerm{
            .edge = t.edge,
            .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, {}) : nullptr,
        });
      }
    }
    if (ca->prop.disable_iff != nullptr) {
      inferred_disable = CloneAndSubstExpr(*ca->prop.disable_iff, {});
    }

    if (ca->prop.root_prop != nullptr) {
      SVPP_ASSIGN_OR_RETURN(
          ir_a.root_prop,
          LowerSvaPropNode(*ca->prop.root_prop, sidx, &fb, named_decls, top_subst, inferred_clk,
                           inferred_disable, ir_a.async_abort_signals));
    }

    if (inferred_clk.has_value() && !inferred_clk->terms.empty()) {
      const lang::EventTerm& term = inferred_clk->terms[0];
      ir_a.clock_edge = ConvertEdgeKind(term.edge);
      if (term.expr != nullptr) {
        if (const auto* cid = std::get_if<lang::IdentExpr>(&term.expr->node); cid != nullptr) {
          if (const auto csig = LookupScopeSignal(sidx, cid->name); csig.has_value()) {
            ir_a.clock_sig = *csig;
          }
        } else if (const auto* cmem = std::get_if<lang::MemberExpr>(&term.expr->node);
                   cmem != nullptr) {
          if (auto xmr = TryLowerHierarchicalXmrExpr(*cmem, sidx, nullptr, term.expr->loc);
              xmr.has_value() && xmr->has_value() && **xmr != nullptr) {
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&(**xmr)->node);
                sr != nullptr && sr->signal.IsValid()) {
              ir_a.clock_sig = sr->signal;
            }
          }
        }
      }
    } else if (ctx.default_clocking_idx.has_value()) {
      const ir::SimClockingBlock& cb = design_.clockings[*ctx.default_clocking_idx];
      ir_a.clock_sig = cb.clock_sig;
      ir_a.clock_edge = cb.clock_edge;
    }

    const ir::SvaClockEvent primary_clk{.sig = ir_a.clock_sig, .edge = ir_a.clock_edge};
    CollectPropExtraClocks(ir_a.root_prop.get(), primary_clk, ir_a.extra_clocks);

    if (inferred_disable == nullptr && ctx.elab->DefaultDisableIff() != nullptr &&
        ctx.elab->DefaultDisableIff()->cond != nullptr) {
      inferred_disable = CloneAndSubstExpr(*ctx.elab->DefaultDisableIff()->cond, {});
    }

    if (inferred_disable != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir_a.disable_iff, LowerExpr(*inferred_disable, sidx, &fb, nullptr, {}));
      if (ir_a.disable_iff != nullptr) {
        std::vector<SignalId> dis_reads;
        CollectExprReads(*ir_a.disable_iff, dis_reads);
        AppendUniqueSignals(ir_a.disable_signals, dis_reads);
      }
    }

    fb.assignment_forbidden = false;
    if (ca->pass_stmt != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir_a.pass_stmt, LowerStmt(*ca->pass_stmt, sidx, &fb, {}));
    }
    if (ca->fail_stmt != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir_a.fail_stmt, LowerStmt(*ca->fail_stmt, sidx, &fb, {}));
    }
    design_.assertions.push_back(std::move(ir_a));
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
