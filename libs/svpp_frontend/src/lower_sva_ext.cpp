// =============================================================================
// lower_sva_ext.cpp — IEEE 1800-2023 §16 Full SVA & §17 Checker Lowering
// =============================================================================
//
// Lowers:
//   - Full §16.9 sequence trees (`##[m:$]`, `[*m:n]`, `[->m:n]`, `[=m:n]`,
//     `throughout`, `intersect`, `within`, `and`, `or`, local variable match items)
//   - Full §16.12 property trees (`|->`, `|=>`, `not`, `and`, `or`, `if/else`,
//     `accept_on`, `reject_on`, `sync_accept_on`, `sync_reject_on`,
//     `always`, `s_eventually`, `eventually [m:n]`, `until`, `s_until`,
//     `until_with`, `s_until_with`)
//   - Recursive named `sequence` / `property` expansion with formal argument
//     substitution and local variable slot allocation
//   - Async abort signal extraction (`disable iff`, `accept_on`, `reject_on`)
//   - Untyped `checker` formal port type inference & sampled-value clock binding
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_internal.hpp"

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
struct SvaExprClone {
  const LocalFrameBuilder* event_caller = nullptr;
  LocalFrameBuilder* event_frame = nullptr;
  const lang::Expr* automatic_arg = nullptr;
  lang::ExprPtr CloneAndSubstExpr(const lang::Expr& expr,
                                  const std::unordered_map<std::string, const lang::Expr*>& subst,
                                  uint32_t depth = 0);
};

lang::ExprPtr CloneAndSubstExpr(const lang::Expr& expr,
                                const std::unordered_map<std::string, const lang::Expr*>& subst,
                                uint32_t depth = 0) {
  return SvaExprClone{}.CloneAndSubstExpr(expr, subst, depth);
}

lang::ExprPtr SvaExprClone::CloneAndSubstExpr(
    const lang::Expr& expr, const std::unordered_map<std::string, const lang::Expr*>& subst,
    uint32_t depth) {
  if (depth > 32u) {
    return nullptr;
  }
  return std::visit(
      [&](const auto& node) -> lang::ExprPtr {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (node.package_scope.empty() && node.scope_chain.empty()) {
            if (event_caller != nullptr && event_frame != nullptr) {
              if (event_caller->slot_by_name.contains(node.name)) {
                automatic_arg = &expr;
              } else if (auto signal = event_caller->static_signals.find(node.name);
                         signal != event_caller->static_signals.end()) {
                event_frame->static_signals.insert(*signal);
              }
            }
            if (const auto it = subst.find(node.name); it != subst.end() && it->second != nullptr) {
              return CloneAndSubstExpr(*it->second, {}, depth + 1);
            }
          }
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::IdentExpr{
                      .package_scope = node.package_scope, .scope_chain = {}, .name = node.name},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::IntLiteralExpr> ||
                             std::is_same_v<T, lang::RealLiteralExpr> ||
                             std::is_same_v<T, lang::TimeLiteralExpr> ||
                             std::is_same_v<T, lang::StringLiteralExpr> ||
                             std::is_same_v<T, lang::DollarExpr> ||
                             std::is_same_v<T, lang::NullExpr> ||
                             std::is_same_v<T, lang::ThisExpr> ||
                             std::is_same_v<T, lang::SuperExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{.node = node, .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::UnaryExpr{
                      .op = node.op,
                      .operand = node.operand != nullptr
                                     ? CloneAndSubstExpr(*node.operand, subst, depth + 1)
                                     : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::BinaryExpr{
                      .op = node.op,
                      .lhs = node.lhs != nullptr ? CloneAndSubstExpr(*node.lhs, subst, depth + 1)
                                                 : nullptr,
                      .rhs = node.rhs != nullptr ? CloneAndSubstExpr(*node.rhs, subst, depth + 1)
                                                 : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::TernaryExpr{
                      .cond = node.cond != nullptr ? CloneAndSubstExpr(*node.cond, subst, depth + 1)
                                                   : nullptr,
                      .then_expr = node.then_expr != nullptr
                                       ? CloneAndSubstExpr(*node.then_expr, subst, depth + 1)
                                       : nullptr,
                      .else_expr = node.else_expr != nullptr
                                       ? CloneAndSubstExpr(*node.else_expr, subst, depth + 1)
                                       : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::MemberExpr{
                      .base = node.base != nullptr ? CloneAndSubstExpr(*node.base, subst, depth + 1)
                                                   : nullptr,
                      .member = node.member,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::IndexExpr{
                      .base = node.base != nullptr ? CloneAndSubstExpr(*node.base, subst, depth + 1)
                                                   : nullptr,
                      .index = node.index != nullptr
                                   ? CloneAndSubstExpr(*node.index, subst, depth + 1)
                                   : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::SliceExpr{
                      .base = node.base != nullptr ? CloneAndSubstExpr(*node.base, subst, depth + 1)
                                                   : nullptr,
                      .kind = node.kind,
                      .lhs = node.lhs != nullptr ? CloneAndSubstExpr(*node.lhs, subst, depth + 1)
                                                 : nullptr,
                      .rhs = node.rhs != nullptr ? CloneAndSubstExpr(*node.rhs, subst, depth + 1)
                                                 : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          lang::ConcatExpr cat;
          for (const lang::ExprPtr& el : node.elements) {
            cat.elements.push_back(el != nullptr ? CloneAndSubstExpr(*el, subst, depth + 1)
                                                 : nullptr);
          }
          return std::make_unique<lang::Expr>(lang::Expr{.node = std::move(cat), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          lang::CallExpr call;
          call.callee =
              node.callee != nullptr ? CloneAndSubstExpr(*node.callee, subst, depth + 1) : nullptr;
          for (const lang::ExprPtr& a : node.args) {
            call.args.push_back(a != nullptr ? CloneAndSubstExpr(*a, subst, depth + 1) : nullptr);
          }
          if (node.clocking_arg != nullptr) {
            auto ev = std::make_unique<lang::EventControl>();
            ev->is_star = node.clocking_arg->is_star;
            for (const lang::EventTerm& term : node.clocking_arg->terms) {
              ev->terms.push_back(lang::EventTerm{
                  .edge = term.edge,
                  .expr = term.expr != nullptr ? CloneAndSubstExpr(*term.expr, subst, depth + 1)
                                               : nullptr,
              });
            }
            call.clocking_arg = std::move(ev);
          }
          return std::make_unique<lang::Expr>(lang::Expr{.node = std::move(call), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::CastExpr{
                      .target_type = node.target_type,
                      .package_scope = node.package_scope,
                      .width_expr = node.width_expr != nullptr
                                        ? CloneAndSubstExpr(*node.width_expr, subst, depth + 1)
                                        : nullptr,
                      .operand = node.operand != nullptr
                                     ? CloneAndSubstExpr(*node.operand, subst, depth + 1)
                                     : nullptr,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
          return std::make_unique<lang::Expr>(lang::Expr{
              .node =
                  lang::AssignExpr{
                      .compound_op = node.compound_op,
                      .lhs = node.lhs != nullptr ? CloneAndSubstExpr(*node.lhs, subst, depth + 1)
                                                 : nullptr,
                      .rhs = node.rhs != nullptr ? CloneAndSubstExpr(*node.rhs, subst, depth + 1)
                                                 : nullptr,
                  },
              .loc = expr.loc,
          });
        } else {
          return nullptr;
        }
      },
      expr.node);
}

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

Result<ir::IrExprPtr> Lowerer::LowerSvaExprWithSubst(
    const lang::Expr& expr, size_t sidx, LocalFrameBuilder* fb,
    const std::unordered_map<std::string, const lang::Expr*>& arg_subst) {
  if (arg_subst.empty()) {
    return LowerExpr(expr, sidx, fb, nullptr, {});
  }
  lang::ExprPtr subst_expr = CloneAndSubstExpr(expr, arg_subst);
  if (subst_expr != nullptr) {
    return LowerExpr(*subst_expr, sidx, fb, nullptr, {});
  }
  return LowerExpr(expr, sidx, fb, nullptr, {});
}

Result<ir::SvaSeqNodePtr> Lowerer::LowerSvaSeqNode(
    const lang::SvaSeqExpr& seq, size_t sidx, LocalFrameBuilder* fb,
    const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
    const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
    std::optional<lang::EventControl>& inferred_clk, uint32_t depth) {
  if (depth > 16u) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "SVA sequence expansion depth limit exceeded", seq.loc));
  }

  auto make_node = [&](ir::SvaSeqNode::Kind k) {
    auto n = std::make_unique<ir::SvaSeqNode>();
    n->kind = k;
    return n;
  };

  auto eval_sva_bound = [&](const lang::ExprPtr& e, uint32_t fallback) -> uint32_t {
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

  switch (seq.kind) {
    case lang::SvaSeqExpr::Kind::kBool: {
      if (seq.expr == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "empty SVA boolean sequence step", seq.loc));
      }
      // Check for named `sequence` reference or invocation.
      const lang::SvaNamedDecl* sdecl = nullptr;
      const decltype(lang::CallExpr::args)* call_args = nullptr;
      if (const auto* id = std::get_if<lang::IdentExpr>(&seq.expr->node);
          id != nullptr && id->package_scope.empty() && !arg_subst.contains(id->name)) {
        if (const auto it = named_decls.find(id->name);
            it != named_decls.end() && it->second->is_sequence) {
          sdecl = it->second;
        }
      } else if (const auto* call = std::get_if<lang::CallExpr>(&seq.expr->node); call != nullptr) {
        if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
            cid != nullptr && cid->package_scope.empty()) {
          if (const auto it = named_decls.find(cid->name);
              it != named_decls.end() && it->second->is_sequence) {
            sdecl = it->second;
            call_args = &call->args;
          }
        }
      }

      if (sdecl != nullptr && sdecl->body.root_seq != nullptr) {
        std::vector<lang::ExprPtr> owned_subst_args;
        std::unordered_map<std::string, const lang::Expr*> sub_map = arg_subst;
        if (call_args != nullptr) {
          owned_subst_args.reserve(call_args->size());
          for (size_t k = 0; k < sdecl->formal_args.size() && k < call_args->size(); ++k) {
            if ((*call_args)[k] != nullptr) {
              lang::ExprPtr resolved_arg = CloneAndSubstExpr(*(*call_args)[k], arg_subst);
              const lang::Expr* ptr =
                  resolved_arg != nullptr ? resolved_arg.get() : (*call_args)[k].get();
              owned_subst_args.push_back(std::move(resolved_arg));
              sub_map[sdecl->formal_args[k]] = ptr;
            }
          }
        }
        if (!inferred_clk.has_value() && sdecl->body.clock_event.has_value()) {
          inferred_clk = lang::EventControl{};
          inferred_clk->is_star = sdecl->body.clock_event->is_star;
          for (const lang::EventTerm& t : sdecl->body.clock_event->terms) {
            inferred_clk->terms.push_back(lang::EventTerm{
                .edge = t.edge,
                .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, sub_map) : nullptr,
            });
          }
        }
        // Register sequence-local variables into `fb` (restoring prior bindings on exit).
        const auto saved_slots = fb->slot_by_name;
        const auto saved_types = fb->type_by_name;
        for (const lang::VarDecl& lv : sdecl->local_vars) {
          const lang::ResolvedType rt = ResolveAstTypeQuick(lv.type, sidx);
          Logic4 init_v = DefaultInitForType(rt);
          if (lv.init != nullptr) {
            if (auto sv = EvalStaticLogic(*lv.init, sidx); sv.has_value()) {
              init_v = sv->Resize(rt.width, rt.is_signed);
            }
          }
          (void)AddLocalSlot(*fb, lv.name, rt, std::move(init_v), lv.unpacked_dims);
        }
        auto res = LowerSvaSeqNode(*sdecl->body.root_seq, sidx, fb, named_decls, sub_map,
                                   inferred_clk, depth + 1);
        fb->slot_by_name = saved_slots;
        fb->type_by_name = saved_types;
        if (!res.has_value()) {
          return res;
        }
        if (sdecl->body.clock_event.has_value() && !sdecl->body.clock_event->terms.empty()) {
          lang::EventControl sub_ev;
          sub_ev.is_star = sdecl->body.clock_event->is_star;
          for (const lang::EventTerm& t : sdecl->body.clock_event->terms) {
            sub_ev.terms.push_back(lang::EventTerm{
                .edge = t.edge,
                .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, sub_map) : nullptr,
            });
          }
          if (const auto clk = ResolveSampledFuncClock(&sub_ev, sidx); clk.has_value()) {
            auto wrapped = make_node(ir::SvaSeqNode::Kind::kClocked);
            wrapped->clock = ir::SvaClockEvent{.sig = clk->first, .edge = clk->second};
            wrapped->lhs = std::move(*res);
            return wrapped;
          }
        }
        return res;
      }

      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                            LowerSvaExprWithSubst(*seq.expr, sidx, fb, arg_subst));
      auto n = make_node(ir::SvaSeqNode::Kind::kBool);
      n->expr = std::move(ie);
      return n;
    }

    case lang::SvaSeqExpr::Kind::kConcat: {
      auto n = make_node(ir::SvaSeqNode::Kind::kConcat);
      if (seq.lhs != nullptr) {
        SVPP_ASSIGN_OR_RETURN(n->lhs, LowerSvaSeqNode(*seq.lhs, sidx, fb, named_decls, arg_subst,
                                                      inferred_clk, depth + 1));
      }
      SVPP_ASSIGN_OR_RETURN(n->rhs, LowerSvaSeqNode(*seq.rhs, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      n->min_val = eval_sva_bound(seq.min_expr, seq.min_val);
      n->max_val = (seq.max_val == lang::kSvaUnbounded && seq.max_expr == nullptr)
                       ? ir::kIrSvaUnbounded
                       : eval_sva_bound(seq.max_expr, seq.max_val);
      return n;
    }

    case lang::SvaSeqExpr::Kind::kRepeat: {
      auto n = make_node(ir::SvaSeqNode::Kind::kRepeat);
      SVPP_ASSIGN_OR_RETURN(n->lhs, LowerSvaSeqNode(*seq.lhs, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      if (seq.repeat_kind == lang::SvaRepeatKind::kGoto) {
        n->repeat_kind = ir::IrSvaRepeatKind::kGoto;
      } else if (seq.repeat_kind == lang::SvaRepeatKind::kNonConsecutive) {
        n->repeat_kind = ir::IrSvaRepeatKind::kNonConsecutive;
      } else {
        n->repeat_kind = ir::IrSvaRepeatKind::kConsecutive;
      }
      n->min_val = eval_sva_bound(seq.min_expr, seq.min_val);
      n->max_val = (seq.max_val == lang::kSvaUnbounded && seq.max_expr == nullptr)
                       ? ir::kIrSvaUnbounded
                       : eval_sva_bound(seq.max_expr, seq.max_val);
      return n;
    }

    case lang::SvaSeqExpr::Kind::kThroughout: {
      auto n = make_node(ir::SvaSeqNode::Kind::kThroughout);
      SVPP_ASSIGN_OR_RETURN(n->expr, LowerSvaExprWithSubst(*seq.expr, sidx, fb, arg_subst));
      SVPP_ASSIGN_OR_RETURN(n->rhs, LowerSvaSeqNode(*seq.rhs, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      return n;
    }

    case lang::SvaSeqExpr::Kind::kIntersect:
    case lang::SvaSeqExpr::Kind::kWithin:
    case lang::SvaSeqExpr::Kind::kAnd:
    case lang::SvaSeqExpr::Kind::kOr: {
      ir::SvaSeqNode::Kind k = ir::SvaSeqNode::Kind::kAnd;
      if (seq.kind == lang::SvaSeqExpr::Kind::kIntersect) {
        k = ir::SvaSeqNode::Kind::kIntersect;
      } else if (seq.kind == lang::SvaSeqExpr::Kind::kWithin) {
        k = ir::SvaSeqNode::Kind::kWithin;
      } else if (seq.kind == lang::SvaSeqExpr::Kind::kOr) {
        k = ir::SvaSeqNode::Kind::kOr;
      }
      auto n = make_node(k);
      SVPP_ASSIGN_OR_RETURN(n->lhs, LowerSvaSeqNode(*seq.lhs, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      SVPP_ASSIGN_OR_RETURN(n->rhs, LowerSvaSeqNode(*seq.rhs, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      return n;
    }

    case lang::SvaSeqExpr::Kind::kMatchItem: {
      auto n = make_node(ir::SvaSeqNode::Kind::kMatchItem);
      SVPP_ASSIGN_OR_RETURN(n->lhs, LowerSvaSeqNode(*seq.lhs, sidx, fb, named_decls, arg_subst,
                                                    inferred_clk, depth + 1));
      struct OrderedMatchEntry {
        uint32_t line = 0;
        uint32_t col = 0;
        size_t tie = 0;
        bool is_call = false;
        size_t idx = 0;
      };
      std::vector<OrderedMatchEntry> order;
      order.reserve(seq.match_items.size() + seq.match_calls.size());
      for (size_t i = 0; i < seq.match_items.size(); ++i) {
        order.push_back(OrderedMatchEntry{
            .line = seq.match_items[i].loc.line,
            .col = seq.match_items[i].loc.column,
            .tie = i,
            .is_call = false,
            .idx = i,
        });
      }
      for (size_t i = 0; i < seq.match_calls.size(); ++i) {
        const SourceLoc cloc = (seq.match_calls[i] != nullptr) ? seq.match_calls[i]->loc : seq.loc;
        order.push_back(OrderedMatchEntry{
            .line = cloc.line,
            .col = cloc.column,
            .tie = seq.match_items.size() + i,
            .is_call = true,
            .idx = i,
        });
      }
      std::ranges::sort(order, [](const OrderedMatchEntry& a, const OrderedMatchEntry& b) {
        if (a.line != b.line) {
          return a.line < b.line;
        }
        if (a.col != b.col) {
          return a.col < b.col;
        }
        return a.tie < b.tie;
      });
      for (const OrderedMatchEntry& oe : order) {
        if (!oe.is_call) {
          const lang::SvaLocalAssignAst& ma = seq.match_items[oe.idx];
          const auto lit = fb->slot_by_name.find(ma.var_name);
          if (lit == fb->slot_by_name.end()) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                fmt::format("unknown SVA local variable '{}' in sequence match item", ma.var_name),
                ma.loc));
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ir_rhs,
                                LowerSvaExprWithSubst(*ma.rhs, sidx, fb, arg_subst));
          ir::SvaLocalAssignIr item;
          item.local_slot = lit->second;
          if (ma.compound_op.has_value()) {
            item.compound_op = ConvertBinaryOp(*ma.compound_op);
          }
          item.rhs = std::move(ir_rhs);
          n->match_items.push_back(std::move(item));
        } else if (seq.match_calls[oe.idx] != nullptr) {
          const lang::Expr* call_e = seq.match_calls[oe.idx].get();
          lang::ExprPtr subst_call;
          if (!arg_subst.empty()) {
            subst_call = CloneAndSubstExpr(*call_e, arg_subst);
            if (subst_call != nullptr) {
              call_e = subst_call.get();
            }
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr call_stmt, LowerExprAsStmt(*call_e, sidx, fb, {}));
          ir::SvaLocalAssignIr item;
          item.call_stmt = std::move(call_stmt);
          n->match_items.push_back(std::move(item));
        }
      }
      return n;
    }

    case lang::SvaSeqExpr::Kind::kClocked: {
      std::optional<lang::EventControl> local_clk;
      if (seq.clock_event.has_value()) {
        local_clk = lang::EventControl{};
        local_clk->is_star = seq.clock_event->is_star;
        for (const lang::EventTerm& t : seq.clock_event->terms) {
          local_clk->terms.push_back(lang::EventTerm{
              .edge = t.edge,
              .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, arg_subst) : nullptr,
          });
        }
        if (!inferred_clk.has_value()) {
          inferred_clk = lang::EventControl{};
          inferred_clk->is_star = local_clk->is_star;
          for (const lang::EventTerm& t : local_clk->terms) {
            inferred_clk->terms.push_back(lang::EventTerm{
                .edge = t.edge,
                .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, {}) : nullptr,
            });
          }
        }
      }
      if (seq.lhs == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "empty clocked SVA sequence", seq.loc));
      }
      SVPP_ASSIGN_OR_RETURN(
          ir::SvaSeqNodePtr inner,
          LowerSvaSeqNode(*seq.lhs, sidx, fb, named_decls, arg_subst, inferred_clk, depth + 1));
      if (local_clk.has_value()) {
        if (const auto clk = ResolveSampledFuncClock(&*local_clk, sidx); clk.has_value()) {
          auto wrapped = make_node(ir::SvaSeqNode::Kind::kClocked);
          wrapped->clock = ir::SvaClockEvent{.sig = clk->first, .edge = clk->second};
          wrapped->lhs = std::move(inner);
          return wrapped;
        }
      }
      return inner;
    }
  }
  return std::unexpected(Error::Make(ErrorCode::kInternal, "unhandled SvaSeqExpr kind", seq.loc));
}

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
        const lang::SvaNamedDecl* pdecl = nullptr;
        const decltype(lang::CallExpr::args)* call_args = nullptr;
        if (const auto* id = std::get_if<lang::IdentExpr>(&prop.seq->expr->node);
            id != nullptr && id->package_scope.empty() && !arg_subst.contains(id->name)) {
          if (const auto it = named_decls.find(id->name);
              it != named_decls.end() && !it->second->is_sequence) {
            pdecl = it->second;
          }
        } else if (const auto* call = std::get_if<lang::CallExpr>(&prop.seq->expr->node);
                   call != nullptr) {
          if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
              cid != nullptr && cid->package_scope.empty()) {
            if (const auto it = named_decls.find(cid->name);
                it != named_decls.end() && !it->second->is_sequence) {
              pdecl = it->second;
              call_args = &call->args;
            }
          }
        }
        if (pdecl != nullptr && pdecl->body.root_prop != nullptr) {
          std::vector<lang::ExprPtr> owned_args;
          std::unordered_map<std::string, const lang::Expr*> sub_map = arg_subst;
          if (call_args != nullptr) {
            owned_args.reserve(call_args->size());
            for (size_t k = 0; k < pdecl->formal_args.size() && k < call_args->size(); ++k) {
              if ((*call_args)[k] != nullptr) {
                lang::ExprPtr resolved_arg = CloneAndSubstExpr(*(*call_args)[k], arg_subst);
                const lang::Expr* ptr =
                    resolved_arg != nullptr ? resolved_arg.get() : (*call_args)[k].get();
                owned_args.push_back(std::move(resolved_arg));
                sub_map[pdecl->formal_args[k]] = ptr;
              }
            }
          }
          if (!inferred_clk.has_value() && pdecl->body.clock_event.has_value()) {
            inferred_clk = lang::EventControl{};
            inferred_clk->is_star = pdecl->body.clock_event->is_star;
            for (const lang::EventTerm& t : pdecl->body.clock_event->terms) {
              inferred_clk->terms.push_back(lang::EventTerm{
                  .edge = t.edge,
                  .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, sub_map) : nullptr,
              });
            }
          }
          if (inferred_disable == nullptr && pdecl->body.disable_iff != nullptr) {
            inferred_disable = CloneAndSubstExpr(*pdecl->body.disable_iff, sub_map);
          }
          const auto saved_slots = fb->slot_by_name;
          const auto saved_types = fb->type_by_name;
          for (const lang::VarDecl& lv : pdecl->local_vars) {
            const lang::ResolvedType rt = ResolveAstTypeQuick(lv.type, sidx);
            Logic4 init_v = DefaultInitForType(rt);
            if (lv.init != nullptr) {
              if (auto sv = EvalStaticLogic(*lv.init, sidx); sv.has_value()) {
                init_v = sv->Resize(rt.width, rt.is_signed);
              }
            }
            (void)AddLocalSlot(*fb, lv.name, rt, std::move(init_v), lv.unpacked_dims);
          }
          auto res =
              LowerSvaPropNode(*pdecl->body.root_prop, sidx, fb, named_decls, sub_map, inferred_clk,
                               inferred_disable, async_abort_signals, depth + 1);
          fb->slot_by_name = saved_slots;
          fb->type_by_name = saved_types;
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
          inferred_clk = lang::EventControl{};
          inferred_clk->is_star = local_clk->is_star;
          for (const lang::EventTerm& t : local_clk->terms) {
            inferred_clk->terms.push_back(lang::EventTerm{
                .edge = t.edge,
                .expr = t.expr != nullptr ? CloneAndSubstExpr(*t.expr, {}) : nullptr,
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
  const lang::CallExpr* call = std::get_if<lang::CallExpr>(&target->node);
  const lang::Expr* callee_expr = (call == nullptr) ? target : call->callee.get();
  if (callee_expr == nullptr) {
    return std::nullopt;
  }
  lang::Expr synth_ident;
  const lang::Expr* clone_target = target;
  if (const auto* id = std::get_if<lang::IdentExpr>(&callee_expr->node); id != nullptr) {
    if (!id->package_scope.empty() ||
        (caller != nullptr &&
         (caller->slot_by_name.contains(id->name) || caller->static_signals.contains(id->name)))) {
      return std::nullopt;
    }
    seq_name = id->name;
  } else if (const auto* hmem = std::get_if<lang::MemberExpr>(&callee_expr->node);
             hmem != nullptr && hmem->base != nullptr && call == nullptr) {
    const auto hier_sidx = ResolveHierarchicalScopeTarget(*hmem->base, sidx, caller);
    if (!hier_sidx.has_value() || *hier_sidx >= scopes_.size()) {
      return std::nullopt;
    }
    seq_sidx = *hier_sidx;
    seq_name = hmem->member;
    synth_ident.node = lang::IdentExpr{.name = seq_name};
    synth_ident.loc = expr.loc;
    clone_target = &synth_ident;
  } else {
    return std::nullopt;
  }
  const ScopeContext& ctx = scopes_[seq_sidx];
  if (ctx.elab->sva_decls.empty()) {
    return std::nullopt;
  }
  const auto& decls = ctx.elab->sva_decls;
  const auto it = std::ranges::find_if(
      decls, [&](const auto* decl) { return decl->is_sequence && decl->name == seq_name; });
  if (it == decls.end()) {
    return std::nullopt;
  }
  if ((call == nullptr ? 0u : call->args.size()) != (*it)->formal_args.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "wrong argument count for sequence event", expr.loc));
  }
  const bool argless = (call == nullptr || call->args.empty());
  const std::string cache_key = argless ? fmt::format("{}:{}", seq_sidx, seq_name) : std::string{};
  if (argless) {
    if (const auto cit = seq_event_monitors_.find(cache_key); cit != seq_event_monitors_.end()) {
      return cit->second;
    }
  }
  std::unordered_map<std::string, const lang::SvaNamedDecl*> named_decls;
  for (const auto* decl : decls) {
    named_decls.insert_or_assign(decl->name, decl);
  }
  ir::SimConcurrentAssert monitor;
  monitor.scope = ctx.scope_id;
  monitor.loc = expr.loc;
  LocalFrameBuilder frame;
  frame.slots = &monitor.local_vars;
  std::optional<lang::EventControl> inferred_clk;
  lang::SvaSeqExpr instance;
  SvaExprClone cloner{.event_caller = caller, .event_frame = &frame};
  instance.expr = cloner.CloneAndSubstExpr(*clone_target, {});
  if (cloner.automatic_arg != nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "sequence event arguments must be static (IEEE §9.4.2.4)",
                                       cloner.automatic_arg->loc));
  }
  instance.loc = expr.loc;
  SVPP_ASSIGN_OR_RETURN(monitor.event_sequence,
                        LowerSvaSeqNode(instance, seq_sidx, &frame, named_decls, {}, inferred_clk));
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
  for (const lang::SvaNamedDecl* nd : ctx.elab->sva_decls) {
    named_decls.insert_or_assign(nd->name, nd);
  }

  for (size_t cai = 0; cai < ctx.elab->concurrent_asserts.size(); ++cai) {
    const lang::ConcurrentAssertDecl* ca = ctx.elab->concurrent_asserts[cai];
    if (ca->kind == lang::ConcurrentAssertDecl::Kind::kRestrict) {
      // IEEE 1800-2023 §16.14.4: `restrict property` is formal-only and ignored in simulation.
      continue;
    }
    if (ca->label.starts_with("__svpp_expect_")) {
      // Lowered on demand by `TryLowerExpectStmt` with the caller's automatic local frame.
      continue;
    }
    const lang::GenerateContext* gctx = cai < ctx.elab->concurrent_assert_gen_ctxs.size()
                                            ? ctx.elab->concurrent_assert_gen_ctxs[cai].get()
                                            : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, gctx);
    ir::SimConcurrentAssert ir_a;
    ir_a.id = static_cast<uint32_t>(design_.assertions.size());
    ir_a.scope = ctx.scope_id;
    const std::string label_base = (gctx != nullptr && !gctx->prefix.empty())
                                       ? (ctx.elab->full_path + "." + gctx->prefix)
                                       : ctx.elab->full_path;
    ir_a.label = ca->label.empty() ? fmt::format("{}.sva_{}", label_base, ir_a.id)
                                   : (label_base + "." + ca->label);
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
        }
      }
    } else if (ctx.default_clocking_idx.has_value()) {
      const ir::SimClockingBlock& cb = design_.clockings[*ctx.default_clocking_idx];
      ir_a.clock_sig = cb.clock_sig;
      ir_a.clock_edge = cb.clock_edge;
    }

    const ir::SvaClockEvent primary_clk{.sig = ir_a.clock_sig, .edge = ir_a.clock_edge};
    CollectPropExtraClocks(ir_a.root_prop.get(), primary_clk, ir_a.extra_clocks);

    if (inferred_disable == nullptr && ctx.elab->default_disable_iff != nullptr &&
        ctx.elab->default_disable_iff->cond != nullptr) {
      inferred_disable = CloneAndSubstExpr(*ctx.elab->default_disable_iff->cond, {});
    }

    if (inferred_disable != nullptr) {
      SVPP_ASSIGN_OR_RETURN(ir_a.disable_iff, LowerExpr(*inferred_disable, sidx, &fb, nullptr, {}));
      if (ir_a.disable_iff != nullptr) {
        std::vector<SignalId> dis_reads;
        CollectExprReads(*ir_a.disable_iff, dis_reads);
        AppendUniqueSignals(ir_a.disable_signals, dis_reads);
      }
    }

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
