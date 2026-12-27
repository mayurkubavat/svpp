/**
 * @file lower_sva_ext.cpp
 * @brief SVA expression substitution and sequence AST-to-IR lowering (`LowerSvaSeqNode`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_sva_internal.hpp"

namespace svpp::frontend::detail {

lang::ExprPtr CloneAndSubstExpr(const lang::Expr& expr,
                                const std::unordered_map<std::string, const lang::Expr*>& subst,
                                uint32_t depth) {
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
        auto res = [&] {
          const ScopedValue slots_guard(fb->slot_by_name);
          const ScopedValue types_guard(fb->type_by_name);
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
          return LowerSvaSeqNode(*sdecl->body.root_seq, sidx, fb, named_decls, sub_map,
                                 inferred_clk, depth + 1);
        }();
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
          const bool prev_af = (fb != nullptr) && std::exchange(fb->assignment_forbidden, false);
          auto call_stmt_res = LowerExprAsStmt(*call_e, sidx, fb, {});
          if (fb != nullptr) {
            fb->assignment_forbidden = prev_af;
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr call_stmt, std::move(call_stmt_res));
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

}  // namespace svpp::frontend::detail
