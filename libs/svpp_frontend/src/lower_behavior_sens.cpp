/**
 * @file lower_behavior_sens.cpp
 * @brief Pass 5 transitive read/write sensitivity collection across expressions, statements, and
 * subprograms.
 */
#include <algorithm>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

using KilledSet = std::unordered_set<size_t>;

template <typename T, typename... Ts>
inline constexpr bool kIsAny = (std::is_same_v<T, Ts> || ...);

void IntersectKilled(KilledSet& dst, const KilledSet& other) {
  if (other.empty()) {
    dst.clear();
    return;
  }
  std::erase_if(dst, [&](size_t sid) { return !other.contains(sid); });
}

struct ExitSlot {
  bool hit = false;
  KilledSet killed;

  void Merge(const KilledSet& cur) {
    if (!hit) {
      killed = cur;
      hit = true;
    } else {
      IntersectKilled(killed, cur);
    }
  }
  bool Finalize(KilledSet& out) {
    if (!hit) {
      return false;
    }
    out = std::move(killed);
    return true;
  }
};

struct FlowCtx {
  struct Block {
    std::string_view label;
    ExitSlot exit;
  };
  struct Loop {
    ExitSlot brk;
    ExitSlot cont;
  };
  std::vector<Block> blocks;
  std::vector<Loop> loops;
};

[[nodiscard]] bool IsWholeSignalWrite(const ir::SimDesign& design,
                                      const ir::SignalLval& sl) noexcept {
  return sl.signal.IsValid() && sl.clocking == nullptr &&
         (!sl.slice.has_value() ||
          (sl.slice->parent == nullptr && sl.slice->lsb_expr == nullptr && sl.slice->lsb == 0u &&
           sl.signal.Index() < design.signals.size() &&
           sl.slice->width == design.signals[sl.signal.Index()].width));
}

void CollectWholeLvalKills(const ir::SimDesign& design, const ir::IrLvalue& lv, KilledSet& killed) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (IsWholeSignalWrite(design, target)) {
            killed.insert(target.signal.Index());
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& part : target.parts) {
            CollectWholeLvalKills(design, part, killed);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
          if (target != nullptr) {
            for (const ir::StreamLvalItem& item : target->items) {
              if (item.lval != nullptr) {
                CollectWholeLvalKills(design, *item.lval, killed);
              }
            }
          }
        }
      },
      lv.target);
}

bool HvlMethodMaySuspend(const ir::SimDesign& design, const std::vector<ir::LocalSlotMeta>* locals,
                         const ir::HvlMethodCallIrStmt& call) {
  std::optional<ir::HvlKind> kind;
  if (call.receiver != nullptr) {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&call.receiver->node);
        sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design.signals.size()) {
      kind = design.signals[sr->signal.Index()].hvl_kind;
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&call.receiver->node);
               lr != nullptr && locals != nullptr && lr->slot < locals->size()) {
      kind = (*locals)[lr->slot].hvl_kind;
    } else if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&call.receiver->node);
               hi != nullptr && hi->elem_kind != ir::HvlKind::kNone) {
      kind = hi->elem_kind;
    } else if (std::holds_alternative<ir::ThisIrExpr>(call.receiver->node)) {
      kind = ir::HvlKind::kClassObject;
    }
  }
  if (!kind.has_value()) {
    return true;
  }
  const ir::HvlKind k = *kind;
  if (k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray || k == ir::HvlKind::kAssocArray ||
      k == ir::HvlKind::kString || k == ir::HvlKind::kCovergroup ||
      k == ir::HvlKind::kFixedArrayRef) {
    return false;
  }
  const std::string_view m = call.method;
  return k == ir::HvlKind::kSemaphore ? (m == "get")
         : k == ir::HvlKind::kMailbox ? (m == "get" || m == "put" || m == "peek")
         : k == ir::HvlKind::kProcess ? (m == "await" || m == "suspend" || m == "kill")
                                      : true;
}

bool StmtMaySuspend(const ir::IrStmt& s, const ir::SimDesign& design,
                    const std::vector<ir::LocalSlotMeta>* locals, std::vector<uint8_t>& visiting);

bool SubprogramMaySuspend(const ir::SimDesign& design, uint32_t sub_id,
                          std::vector<uint8_t>* visiting = nullptr) {
  if (sub_id >= design.subprograms.size()) {
    return false;
  }
  const ir::SimSubprogram& sub = design.subprograms[sub_id];
  if (sub.is_dpi_import) {
    return sub.is_task;
  }
  std::vector<uint8_t> owned_visiting;
  if (visiting == nullptr) {
    owned_visiting.assign(design.subprograms.size(), 0u);
    visiting = &owned_visiting;
  }
  if ((*visiting)[sub_id] != 0u) {
    return false;
  }
  (*visiting)[sub_id] = 1u;
  return std::ranges::any_of(sub.body, [&](const ir::IrStmtPtr& st) {
    return st != nullptr && StmtMaySuspend(*st, design, &sub.locals, *visiting);
  });
}

bool StmtMaySuspend(const ir::IrStmt& s, const ir::SimDesign& design,
                    const std::vector<ir::LocalSlotMeta>* locals, std::vector<uint8_t>& visiting) {
  auto opt_susp = [&](const ir::IrStmtPtr& st) {
    return st != nullptr && StmtMaySuspend(*st, design, locals, visiting);
  };
  auto vec_susp = [&](const std::vector<ir::IrStmtPtr>& sts) {
    return std::ranges::any_of(sts, opt_susp);
  };
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (kIsAny<T, ir::DelayIrStmt, ir::EventWaitIrStmt, ir::WaitCondIrStmt,
                             ir::WaitEventHandleIrStmt, ir::WaitOrderIrStmt, ir::WaitForkIrStmt,
                             ir::CycleDelayIrStmt, ir::ExpectIrStmt, ir::ForkIrStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          return !node.non_blocking && node.HasIntraTiming();
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          return SubprogramMaySuspend(design, node.subprogram_id, &visiting);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
          return node != nullptr && HvlMethodMaySuspend(design, locals, *node);
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          return vec_susp(node.stmts);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          return opt_susp(node.then_branch) || opt_susp(node.else_branch);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          return std::ranges::any_of(node.items,
                                     [&](const ir::CaseIrItem& ci) { return opt_susp(ci.body); });
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          return vec_susp(node.init) || opt_susp(node.body) || vec_susp(node.step);
        } else if constexpr (kIsAny<T, ir::WhileIrStmt, ir::RepeatIrStmt, ir::ForeverIrStmt>) {
          return opt_susp(node.body);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          return node != nullptr && node->defer_kind == ir::AssertDeferKind::kImmediate &&
                 (opt_susp(node->pass_stmt) || opt_susp(node->fail_stmt));
        }
        return false;
      },
      s.node);
}

struct ReadCollector {
  const ir::SimDesign& design;
  std::vector<SignalId>& out;
  const std::vector<std::vector<SignalId>>* sub_reads = nullptr;
  std::vector<ArrayId>* out_arrays = nullptr;
  const std::vector<std::vector<ArrayId>>* sub_array_reads = nullptr;
  const std::vector<ir::LocalSlotMeta>* locals = nullptr;

  void RecordSignal(SignalId sid, const KilledSet* killed) const {
    if (sid.IsValid() && (killed == nullptr || !killed->contains(sid.Index()))) {
      out.push_back(sid);
    }
  }
  void RecordArray(ArrayId aid) const {
    if (out_arrays != nullptr && aid.IsValid()) {
      out_arrays->push_back(aid);
    }
  }
  template <typename Ptr>
  void OptExpr(const Ptr& e, const KilledSet* killed) const {
    if (e != nullptr) {
      Expr(*e, killed);
    }
  }
  template <typename... Es>
  void OptExprs(const KilledSet* killed, const Es&... es) const {
    (OptExpr(es, killed), ...);
  }
  void ExprVec(const std::vector<ir::IrExprPtr>& exprs, const KilledSet* killed) const {
    for (const ir::IrExprPtr& e : exprs) {
      OptExpr(e, killed);
    }
  }
  void BitSlice(const ir::BitSliceTarget* slice, const KilledSet* killed) const {
    for (const ir::BitSliceTarget* cur = slice; cur != nullptr; cur = cur->parent.get()) {
      OptExpr(cur->lsb_expr, killed);
    }
  }
  void OptLvals(const std::vector<std::optional<ir::IrLvalue>>& lvs,
                const KilledSet* killed) const {
    for (const std::optional<ir::IrLvalue>& lv : lvs) {
      if (lv.has_value()) {
        Lval(*lv, killed);
      }
    }
  }
  void Lval(const ir::IrLvalue& lv, const KilledSet* killed) const {
    std::visit(
        [&](const auto& target) {
          using T = std::decay_t<decltype(target)>;
          if constexpr (kIsAny<T, ir::SignalLval, ir::LocalLval>) {
            BitSlice(target.slice.get(), killed);
          } else if constexpr (kIsAny<T, std::unique_ptr<ir::ArrayLval>,
                                      std::unique_ptr<ir::HvlIndexLval>,
                                      std::unique_ptr<ir::ObjFieldLval>>) {
            if (target != nullptr) {
              if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
                ExprVec(target->indices, killed);
              } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>) {
                OptExprs(killed, target->handle_expr, target->key_expr);
              } else {
                OptExpr(target->obj_expr, killed);
              }
              BitSlice(target->slice.get(), killed);
            }
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            for (const ir::IrLvalue& part : target.parts) {
              Lval(part, killed);
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
            if (target != nullptr) {
              OptExpr(target->slice_size_expr, killed);
              for (const ir::StreamLvalItem& item : target->items) {
                if (item.lval != nullptr) {
                  Lval(*item.lval, killed);
                }
              }
            }
          }
        },
        lv.target);
  }
  void CallArgs(uint32_t sub_id, const std::vector<ir::IrExprPtr>& args,
                const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                const KilledSet* killed) const {
    const auto* formals =
        (sub_id < design.subprograms.size()) ? &design.subprograms[sub_id].args : nullptr;
    for (size_t i = 0; i < args.size(); ++i) {
      if (formals != nullptr && i < formals->size() && (*formals)[i].dir == ir::ArgDir::kOutput) {
        continue;
      }
      OptExpr(args[i], killed);
    }
    OptLvals(arg_lvals, killed);
  }
  void SubprogramReads(uint32_t sub_id, const KilledSet* killed) const {
    if (sub_reads != nullptr && sub_id < sub_reads->size()) {
      for (SignalId sr : (*sub_reads)[sub_id]) {
        RecordSignal(sr, killed);
      }
    }
    if (out_arrays != nullptr && sub_array_reads != nullptr && sub_id < sub_array_reads->size()) {
      const auto& ars = (*sub_array_reads)[sub_id];
      out_arrays->insert(out_arrays->end(), ars.begin(), ars.end());
    }
  }
  void Expr(const ir::IrExpr& e, const KilledSet* killed) const {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            RecordSignal(node.signal, killed);
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            RecordArray(node.array);
            ExprVec(node.indices, killed);
          } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
            OptExpr(node.rhs, killed);
            if (node.lhs != nullptr) {
              Lval(*node.lhs, killed);
            }
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            OptExpr(node.operand, killed);
            if (node.incdec_lval != nullptr) {
              Lval(*node.incdec_lval, killed);
            }
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            OptExprs(killed, node.lhs, node.rhs);
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            OptExprs(killed, node.cond, node.then_expr, node.else_expr);
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                               std::is_same_v<T, ir::ReplicateIrExpr>) {
            if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
              OptExpr(node.dyn_count, killed);
            }
            ExprVec(node.parts, killed);
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            OptExprs(killed, node.base, node.lsb_expr);
          } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
            OptExpr(node.index_expr, killed);
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            OptExpr(node.operand, killed);
          } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
            OptExpr(node.obj_expr, killed);
          } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
            ExprVec(node.args, killed);
            OptLvals(node.arg_lvals, killed);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
            if (node != nullptr) {
              OptExpr(node->receiver, killed);
              ExprVec(node->args, killed);
              OptLvals(node->arg_lvals, killed);
            }
          } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
            OptExpr(node.slice_size_expr, killed);
            for (const ir::StreamIrItem& it : node.items) {
              RecordArray(it.fixed_array);
              OptExpr(it.expr, killed);
            }
          } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
            RecordArray(node.fixed_array);
            OptExprs(killed, node.collection_expr, node.with_expr);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
            if (node != nullptr) {
              ExprVec(node->elems, killed);
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
            if (node != nullptr) {
              OptExpr(node->size_or_bound, killed);
              ExprVec(node->args, killed);
            }
          } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
            OptExpr(node.value, killed);
            for (const ir::InsideIrRange& r : node.ranges) {
              OptExprs(killed, r.low, r.high);
            }
          } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
            RecordSignal(node.handle_sig, killed);
            OptExprs(killed, node.handle_expr, node.key_expr);
          } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
            CallArgs(node.subprogram_id, node.args, node.arg_lvals, killed);
            SubprogramReads(node.subprogram_id,
                            SubprogramMaySuspend(design, node.subprogram_id) ? nullptr : killed);
          }
        },
        e.node);
  }
  void IsolatedStmt(const ir::IrStmtPtr& st, KilledSet& killed, FlowCtx& flow) const {
    if (st == nullptr) {
      return;
    }
    KilledSet sub_killed = killed;
    if (Stmt(*st, sub_killed, flow)) {
      IntersectKilled(killed, sub_killed);
    }
  }
  void MergeBranch(const ir::IrStmtPtr& st, const KilledSet& base, ExitSlot& slot,
                   FlowCtx& flow) const {
    KilledSet k = base;
    if (st == nullptr || Stmt(*st, k, flow)) {
      slot.Merge(k);
    }
  }
  bool StmtList(const std::vector<ir::IrStmtPtr>& stmts, KilledSet& killed, FlowCtx& flow) const {
    for (const ir::IrStmtPtr& st : stmts) {
      if (st != nullptr && !Stmt(*st, killed, flow)) {
        return false;
      }
    }
    return true;
  }
  bool LoopFixedPoint(const ir::IrExprPtr* cond, const ir::IrStmtPtr& body,
                      const std::vector<ir::IrStmtPtr>* step, bool is_do_while,
                      bool can_exit_on_cond, KilledSet& killed, FlowCtx& flow) const {
    KilledSet iter_killed = killed;
    ExitSlot next;
    FlowCtx::Loop lf;
    while (true) {
      const size_t prev_size = iter_killed.size();
      if (!is_do_while && cond != nullptr) {
        OptExpr(*cond, &iter_killed);
      }
      flow.loops.emplace_back();
      KilledSet body_killed = iter_killed;
      const bool body_falls = body != nullptr ? Stmt(*body, body_killed, flow) : true;
      lf = std::move(flow.loops.back());
      flow.loops.pop_back();
      next = ExitSlot{};
      if (body_falls) {
        next.Merge(body_killed);
      }
      if (lf.cont.hit) {
        next.Merge(lf.cont.killed);
      }
      if (next.hit) {
        if (step != nullptr) {
          if (StmtList(*step, next.killed, flow)) {
            IntersectKilled(iter_killed, next.killed);
          }
        } else {
          if (is_do_while && cond != nullptr) {
            OptExpr(*cond, &next.killed);
          }
          IntersectKilled(iter_killed, next.killed);
        }
      }
      if (iter_killed.size() >= prev_size) {
        break;
      }
    }
    ExitSlot exit_out;
    if (is_do_while && next.hit) {
      exit_out.Merge(next.killed);
    } else if (!is_do_while && can_exit_on_cond) {
      exit_out.Merge(iter_killed);
    }
    if (lf.brk.hit) {
      exit_out.Merge(lf.brk.killed);
    }
    return exit_out.Finalize(killed);
  }
  bool Stmt(const ir::IrStmt& s, KilledSet& killed, FlowCtx& flow) const {
    return std::visit(
        [&](const auto& node) -> bool {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            const bool has_label = !node.label.empty();
            if (has_label) {
              flow.blocks.push_back(FlowCtx::Block{.label = node.label});
            }
            const bool falls = StmtList(node.stmts, killed, flow);
            if (!has_label) {
              return falls;
            }
            ExitSlot ex = std::move(flow.blocks.back().exit);
            flow.blocks.pop_back();
            if (falls) {
              ex.Merge(killed);
            }
            return ex.Finalize(killed);
          } else if constexpr (std::is_same_v<T, ir::DisableBlockIrStmt>) {
            for (size_t i = flow.blocks.size(); i-- > 0u;) {
              if (flow.blocks[i].label == node.target_block) {
                flow.blocks[i].exit.Merge(killed);
                return false;
              }
            }
            killed.clear();
          } else if constexpr (std::is_same_v<T, ir::BreakIrStmt> ||
                               std::is_same_v<T, ir::ContinueIrStmt>) {
            if (!flow.loops.empty()) {
              (std::is_same_v<T, ir::BreakIrStmt> ? flow.loops.back().brk : flow.loops.back().cont)
                  .Merge(killed);
              return false;
            }
            killed.clear();
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            OptExpr(node.rhs, &killed);
            Lval(node.lhs, &killed);
            if (node.intra != nullptr) {
              OptExprs(&killed, node.intra->delay, node.intra->cycle_delay);
            }
            if (!node.non_blocking) {
              if (node.HasIntraTiming()) {
                killed.clear();
              } else {
                CollectWholeLvalKills(design, node.lhs, killed);
              }
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            OptExpr(node.cond, &killed);
            ExitSlot branch_out;
            MergeBranch(node.then_branch, killed, branch_out, flow);
            MergeBranch(node.else_branch, killed, branch_out, flow);
            return branch_out.Finalize(killed);
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            OptExpr(node.selector, &killed);
            bool has_default = false;
            ExitSlot case_out;
            for (const ir::CaseIrItem& ci : node.items) {
              has_default = has_default || ci.is_default;
              ExprVec(ci.patterns, &killed);
              MergeBranch(ci.body, killed, case_out, flow);
            }
            if (!has_default) {
              case_out.Merge(killed);
            }
            return case_out.Finalize(killed);
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            return StmtList(node.init, killed, flow) &&
                   LoopFixedPoint(&node.cond, node.body, &node.step, false, true, killed, flow);
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            return LoopFixedPoint(&node.cond, node.body, nullptr, node.is_do_while, true, killed,
                                  flow);
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            OptExpr(node.count, &killed);
            return LoopFixedPoint(nullptr, node.body, nullptr, false, true, killed, flow);
          } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
            return LoopFixedPoint(nullptr, node.body, nullptr, false, false, killed, flow);
          } else if constexpr (kIsAny<T, ir::DelayIrStmt, ir::CycleDelayIrStmt, ir::WaitCondIrStmt,
                                      ir::WaitEventHandleIrStmt>) {
            if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
              OptExpr(node.delay, &killed);
            } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
              OptExpr(node.cycles, &killed);
            }
            killed.clear();
            if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
              OptExpr(node.cond, &killed);
            }
            return node.body != nullptr ? Stmt(*node.body, killed, flow) : true;
          } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
            killed.clear();
            for (const ir::Sensitivity& ev : node.events) {
              OptExpr(ev.iff_expr, &killed);
            }
            for (const ir::DynamicSensitivity& dev : node.dynamic_events) {
              OptExprs(&killed, dev.target_expr, dev.iff_expr);
            }
            return node.body != nullptr ? Stmt(*node.body, killed, flow) : true;
          } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt> ||
                               std::is_same_v<T, ir::ExpectIrStmt>) {
            killed.clear();
            if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt>) {
              ExprVec(node.events, &killed);
            }
            IsolatedStmt(node.pass_stmt, killed, flow);
            IsolatedStmt(node.fail_stmt, killed, flow);
          } else if constexpr (std::is_same_v<T, ir::WaitForkIrStmt>) {
            killed.clear();
          } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
            killed.clear();
            for (const ir::IrStmtPtr& br : node.branches) {
              if (br != nullptr) {
                KilledSet br_killed;
                static_cast<void>(Stmt(*br, br_killed, flow));
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
            OptExpr(node.value, &killed);
            return false;
          } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
            ExprVec(node.args, &killed);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
            if (node != nullptr) {
              OptExpr(node->cond, &killed);
              // IEEE 1800-2023 §9.2.2.2 & §16.4: deferred assertion action blocks execute in
              // Observed/Postponed and must not add combinational feedback to `always_comb`.
              if (node->defer_kind == ir::AssertDeferKind::kImmediate) {
                IsolatedStmt(node->pass_stmt, killed, flow);
                IsolatedStmt(node->fail_stmt, killed, flow);
              }
            }
          } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
            OptExprs(&killed, node.control_type, node.assertion_type, node.directive_type,
                     node.levels);
          } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
            BitSlice(node.slice.get(), &killed);
            OptExpr(node.rhs, &killed);
            if ((node.kind == ir::ForceReleaseIrStmt::Kind::kRelease ||
                 node.kind == ir::ForceReleaseIrStmt::Kind::kDeassign) &&
                node.signal.IsValid()) {
              killed.erase(node.signal.Index());
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
            if (node != nullptr) {
              OptExpr(node->src, &killed);
              Lval(node->dest, &killed);
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
            if (node != nullptr) {
              OptExpr(node->receiver, &killed);
              if (node->receiver_lval.has_value()) {
                Lval(*node->receiver_lval, &killed);
              }
              ExprVec(node->args, &killed);
              OptLvals(node->arg_lvals, &killed);
              if (HvlMethodMaySuspend(design, locals, *node)) {
                killed.clear();
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
            RecordArray(node.fixed_array);
            OptExprs(&killed, node.collection_expr, node.with_expr);
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            CallArgs(node.subprogram_id, node.args, node.arg_lvals, &killed);
            if (SubprogramMaySuspend(design, node.subprogram_id)) {
              killed.clear();
            }
            SubprogramReads(node.subprogram_id, &killed);
          }
          return true;
        },
        s.node);
  }
};

}  // namespace

void Lowerer::FinalizeProcessSensitivities() {
  // 1. Collect signals & unpacked arrays directly read by every subprogram.
  std::vector<std::vector<SignalId>> sub_reads(design_.subprograms.size());
  std::vector<std::vector<ArrayId>> sub_array_reads(design_.subprograms.size());
  for (size_t i = 0; i < design_.subprograms.size(); ++i) {
    KilledSet sub_killed;
    FlowCtx sub_flow;
    const ReadCollector sub_ctx{design_,          sub_reads[i], nullptr,
                                &sub_array_reads[i], nullptr,      &design_.subprograms[i].locals};
    static_cast<void>(sub_ctx.StmtList(design_.subprograms[i].body, sub_killed, sub_flow));
  }
  auto sort_unique = [](auto& vec) {
    std::ranges::sort(vec);
    vec.erase(std::ranges::unique(vec).begin(), vec.end());
  };
  auto record_net_write = [&](const std::optional<ir::NetDriverTarget>& nt,
                              std::vector<SignalId>& out_writes) {
    if (nt.has_value() && nt->net.IsValid() && nt->net.Index() < design_.nets.size()) {
      if (const SignalId s = design_.nets[nt->net.Index()].signal; s.IsValid()) {
        out_writes.push_back(s);
      }
    }
  };
  auto collect_slots = [&](auto& dst, const auto& src, auto is_slot, auto slot_idx) {
    for (const auto id : src) {
      if (is_slot(id)) {
        dst.push_back(slot_idx(id));
      }
    }
    sort_unique(dst);
  };

  // 1b. Collect template-relative read/write slots ONCE per `ProcessTemplate`.
  for (ir::ProcessTemplate& tmpl : design_.process_templates) {
    std::vector<SignalId> raw_reads;
    std::vector<ArrayId> raw_arr_reads;
    std::vector<SignalId> raw_writes;
    std::vector<ArrayId> raw_arr_writes;
    const ReadCollector trc{design_,        raw_reads,       &sub_reads,
                            &raw_arr_reads, &sub_array_reads, &tmpl.locals};
    trc.OptExpr(tmpl.cont_rhs, nullptr);
    if (tmpl.body != nullptr) {
      KilledSet tmpl_killed;
      FlowCtx tmpl_flow;
      static_cast<void>(trc.Stmt(*tmpl.body, tmpl_killed, tmpl_flow));
      CollectStmtWrites(*tmpl.body, raw_writes, &raw_arr_writes);
    }
    tmpl.read_sig_slots.clear();
    collect_slots(tmpl.read_sig_slots, raw_reads, ir::IsTemplateSignalSlot,
                  ir::TemplateSignalSlotIndex);
    tmpl.read_arr_slots.clear();
    collect_slots(tmpl.read_arr_slots, raw_arr_reads, ir::IsTemplateArraySlot,
                  ir::TemplateArraySlotIndex);
    tmpl.write_sig_slots.clear();
    if (tmpl.cont_net_width > 0u) {
      tmpl.write_sig_slots.push_back(tmpl.cont_net_target_slot);
    }
    collect_slots(tmpl.write_sig_slots, raw_writes, ir::IsTemplateSignalSlot,
                  ir::TemplateSignalSlotIndex);
    tmpl.write_arr_slots.clear();
    collect_slots(tmpl.write_arr_slots, raw_arr_writes, ir::IsTemplateArraySlot,
                  ir::TemplateArraySlotIndex);
  }

  // 2. Populate `read_signals`, `read_arrays`, `write_signals`, and sensitivity lists for
  // continuous assigns, gates, and always_comb.
  auto expand_slots = [](const auto& slots, const auto& tbl, auto& dst) {
    dst.reserve(slots.size());
    for (uint32_t slot : slots) {
      if (slot < tbl.size() && tbl[slot].IsValid()) {
        dst.push_back(tbl[slot]);
      }
    }
  };
  for (ir::SimProcess& proc : design_.processes) {
    std::vector<SignalId> reads;
    std::vector<ArrayId> array_reads;
    std::vector<SignalId> writes;
    std::vector<ArrayId> array_writes;
    if (proc.template_id.IsValid() && proc.template_id.Index() < design_.process_templates.size()) {
      const ir::ProcessTemplate& tmpl = design_.process_templates[proc.template_id.Index()];
      const auto sig_tbl = design_.ProcessSigTable(proc);
      const auto arr_tbl = design_.ProcessArrTable(proc);
      expand_slots(tmpl.read_sig_slots, sig_tbl, reads);
      expand_slots(tmpl.read_arr_slots, arr_tbl, array_reads);
      expand_slots(tmpl.write_sig_slots, sig_tbl, writes);
      expand_slots(tmpl.write_arr_slots, arr_tbl, array_writes);
    } else {
      const ReadCollector rc{design_, reads, &sub_reads, &array_reads, &sub_array_reads,
                             &proc.locals};
      rc.OptExpr(proc.cont_rhs, nullptr);
      record_net_write(proc.cont_net_target, writes);
      if (proc.gate_spec.has_value()) {
        const auto& gs = *proc.gate_spec;
        rc.OptExprs(nullptr, gs.data_expr, gs.ctrl_expr);
        rc.ExprVec(gs.extra_inputs, nullptr);
        if (gs.direct_target.has_value()) {
          CollectLvalWrites(*gs.direct_target, writes);
        }
        record_net_write(gs.net_target, writes);
      }
      if (proc.body != nullptr) {
        KilledSet proc_killed;
        FlowCtx proc_flow;
        static_cast<void>(rc.Stmt(*proc.body, proc_killed, proc_flow));
        CollectStmtWrites(*proc.body, writes, &array_writes);
      }
    }
    sort_unique(reads);
    proc.read_signals = reads;
    sort_unique(array_writes);
    sort_unique(array_reads);
    const bool is_comb_or_latch = proc.kind == ir::SimProcessKind::kAlwaysComb ||
                                  proc.kind == ir::SimProcessKind::kAlwaysLatch;
    if (is_comb_or_latch && !array_writes.empty()) {
      // IEEE 1800-2023 §9.2.2.2.1(b) / §9.2.2.3: exclude unpacked arrays written within the same
      // `always_comb` or `always_latch`.
      std::erase_if(array_reads,
                    [&](ArrayId aid) { return std::ranges::binary_search(array_writes, aid); });
    }
    proc.read_arrays = array_reads;
    sort_unique(writes);
    proc.write_signals = writes;
    if (is_comb_or_latch || proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive) {
      proc.sensitivity.clear();
      for (SignalId sid : proc.read_signals) {
        // IEEE 1800-2023 §9.2.2.2.1(b) / §9.2.2.3: exclude signals written within the same block.
        if (is_comb_or_latch && std::ranges::binary_search(proc.write_signals, sid)) {
          continue;
        }
        proc.sensitivity.push_back(ir::Sensitivity{.signal = sid, .edge = ir::IrEdge::kLevel});
      }
    }
  }
}

void Lowerer::CollectExprReads(const ir::IrExpr& e, std::vector<SignalId>& out,
                               const std::vector<std::vector<SignalId>>* sub_reads,
                               std::vector<ArrayId>* out_arrays,
                               const std::vector<std::vector<ArrayId>>* sub_array_reads) const {
  const ReadCollector ctx{design_, out, sub_reads, out_arrays, sub_array_reads};
  ctx.Expr(e, nullptr);
}

void Lowerer::CollectStmtReads(const ir::IrStmt& s, std::vector<SignalId>& out,
                               const std::vector<std::vector<SignalId>>* sub_reads,
                               std::vector<ArrayId>* out_arrays,
                               const std::vector<std::vector<ArrayId>>* sub_array_reads) const {
  const ReadCollector ctx{design_, out, sub_reads, out_arrays, sub_array_reads};
  KilledSet killed;
  FlowCtx flow;
  static_cast<void>(ctx.Stmt(s, killed, flow));
}

void Lowerer::CollectLvalWrites(const ir::IrLvalue& lv, std::vector<SignalId>& out,
                                std::vector<ArrayId>* out_arrays) const {
  std::visit(
      [&](const auto& t) {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (t.signal.IsValid()) {
            out.push_back(t.signal);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (out_arrays != nullptr && t != nullptr && t->array.IsValid()) {
            out_arrays->push_back(t->array);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          if (out_arrays != nullptr && t.array.IsValid()) {
            out_arrays->push_back(t.array);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& p : t.parts) {
            CollectLvalWrites(p, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
          if (t != nullptr) {
            for (const ir::StreamLvalItem& it : t->items) {
              if (it.lval != nullptr) {
                CollectLvalWrites(*it.lval, out, out_arrays);
              }
            }
          }
        }
      },
      lv.target);
}

void Lowerer::CollectStmtWrites(const ir::IrStmt& s, std::vector<SignalId>& out,
                                std::vector<ArrayId>* out_arrays) const {
  auto rec_vec = [&](const std::vector<ir::IrStmtPtr>& stmts) {
    for (const ir::IrStmtPtr& st : stmts) {
      CollectStmtWrites(*st, out, out_arrays);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          rec_vec(node.stmts);
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectLvalWrites(node.lhs, out, out_arrays);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          CollectStmtWrites(*node.then_branch, out, out_arrays);
          if (node.else_branch != nullptr) {
            CollectStmtWrites(*node.else_branch, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& ci : node.items) {
            CollectStmtWrites(*ci.body, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          rec_vec(node.init);
          rec_vec(node.step);
          CollectStmtWrites(*node.body, out, out_arrays);
        } else if constexpr (kIsAny<T, ir::WhileIrStmt, ir::RepeatIrStmt, ir::ForeverIrStmt,
                                    ir::DelayIrStmt, ir::EventWaitIrStmt>) {
          CollectStmtWrites(*node.body, out, out_arrays);
        }
      },
      s.node);
}

}  // namespace svpp::frontend::detail
