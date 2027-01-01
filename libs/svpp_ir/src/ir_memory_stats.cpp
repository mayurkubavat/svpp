// =============================================================================
// svpp_ir/src/ir_memory_stats.cpp — Itemized `SimDesign` IR Memory Telemetry
// =============================================================================

/// @file ir_memory_stats.cpp
/// @brief Implements `SimDesign::ComputeIrMemoryStats()` with SSO-safe string
///        heap accounting, deduplicated shared pointer traversal, and strict
///        11-bucket partitioning.

#include <cstdint>
#include <type_traits>
#include <unordered_set>
#include <variant>

#include "svpp/ir/design.hpp"

namespace svpp::ir {

namespace {

constexpr uint64_t kSharedCtrlBlockBytes = 24u;

template <typename T>
[[nodiscard]] uint64_t VecCap(const std::vector<T>& v) noexcept {
  return static_cast<uint64_t>(v.capacity()) * sizeof(T);
}

[[nodiscard]] uint64_t StrHeap(const std::string& s) noexcept {
  const auto addr = reinterpret_cast<std::uintptr_t>(s.data());
  const auto lo = reinterpret_cast<std::uintptr_t>(&s);
  return (addr >= lo && addr < lo + sizeof(std::string))
             ? 0u
             : (static_cast<uint64_t>(s.capacity()) + 1u);
}

[[nodiscard]] uint64_t LogicHeap(const Logic4& v) noexcept {
  const auto vw = v.ValWords();
  const auto addr = reinterpret_cast<std::uintptr_t>(vw.data());
  const auto lo = reinterpret_cast<std::uintptr_t>(&v);
  return (addr >= lo && addr < lo + sizeof(Logic4))
             ? 0u
             : (static_cast<uint64_t>(vw.size()) * 2u * sizeof(uint32_t));
}

[[nodiscard]] uint64_t StrVec(const std::vector<std::string>& v) noexcept {
  uint64_t total = VecCap(v);
  for (const std::string& s : v)
    total += StrHeap(s);
  return total;
}

template <typename MapT>
[[nodiscard]] uint64_t MapBytes(const MapT& m) noexcept {
  const uint64_t node_sz = sizeof(void*) + sizeof(size_t) + sizeof(typename MapT::value_type);
  return static_cast<uint64_t>(m.bucket_count()) * sizeof(void*) +
         static_cast<uint64_t>(m.size()) * node_sz;
}

template <typename MapT>
[[nodiscard]] uint64_t StrMapBytes(const MapT& m) noexcept {
  uint64_t total = MapBytes(m);
  for (const auto& [k, v] : m) {
    (void)v;
    total += StrHeap(k);
  }
  return total;
}

[[nodiscard]] uint64_t LocalsBytes(const std::vector<LocalSlotMeta>& locals) noexcept {
  uint64_t total = VecCap(locals);
  for (const LocalSlotMeta& lm : locals) {
    total += StrHeap(lm.name) + LogicHeap(lm.init_val) + StrHeap(lm.init_str) +
             VecCap(lm.embedded_handle_offsets);
  }
  return total;
}

[[nodiscard]] uint64_t PrintFieldsBytes(const std::vector<PrintFieldInfo>& fields) noexcept {
  uint64_t total = VecCap(fields);
  for (const PrintFieldInfo& f : fields)
    total += StrHeap(f.name) + PrintFieldsBytes(f.sub_fields);
  return total;
}

[[nodiscard]] uint64_t CovOptsBytes(const CoverageOptionsIR& opts) noexcept {
  return (opts.comment ? StrHeap(*opts.comment) : 0u) + (opts.name ? StrHeap(*opts.name) : 0u);
}

[[nodiscard]] uint64_t BinRangesBytes(const std::vector<BinRangeIR>& ranges) noexcept {
  uint64_t total = VecCap(ranges);
  for (const BinRangeIR& r : ranges) {
    total += (r.low_logic ? LogicHeap(*r.low_logic) : 0u) +
             (r.high_logic ? LogicHeap(*r.high_logic) : 0u);
  }
  return total;
}

[[nodiscard]] uint64_t TimingCondBytes(const std::optional<TimingConditionIR>& c) noexcept {
  return c.has_value() ? VecCap(c->terms) : 0u;
}

template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};

struct IrMemWalker {
  IrMemoryStats& stats;
  std::unordered_set<const void*> seen_shared_exprs;
  std::unordered_set<const void*> seen_constraint_exprs;
  std::unordered_set<const void*> seen_cross_selects;

  template <class... Ps>
  void Exprs(const Ps&... ps) {
    (WalkExpr(ps.get()), ...);
  }
  template <class... Ps>
  void Stmts(const Ps&... ps) {
    (WalkStmt(ps.get()), ...);
  }
  template <class... Ps>
  void CExprs(uint64_t& b, const Ps&... ps) {
    (WalkConstraintExpr(ps, b), ...);
  }

  void ExprVec(const std::vector<IrExprPtr>& v, uint64_t& b) {
    b += VecCap(v);
    for (const IrExprPtr& e : v)
      WalkExpr(e.get());
  }

  void StmtVec(const std::vector<IrStmtPtr>& v, uint64_t& b) {
    b += VecCap(v);
    for (const IrStmtPtr& s : v)
      WalkStmt(s.get());
  }

  void CallArgs(const std::vector<IrExprPtr>& args,
                const std::vector<std::optional<IrLvalue>>& lvals, uint64_t& b) {
    ExprVec(args, b);
    b += VecCap(lvals);
    for (const auto& lv : lvals) {
      if (lv)
        WalkLval(*lv, b);
    }
  }

  void BoxLval(const std::unique_ptr<IrLvalue>& lv, uint64_t& b) {
    if (!lv)
      return;
    b += sizeof(IrLvalue);
    WalkLval(*lv, b);
  }

  void WalkConstraintExpr(const ConstraintExprPtr& ptr, uint64_t& b) {
    if (!ptr || !seen_constraint_exprs.insert(ptr.get()).second)
      return;
    b += kSharedCtrlBlockBytes + sizeof(ConstraintExpr);
    std::visit(Overloaded{
                   [&](const CConstExpr& n) { b += LogicHeap(n.value); },
                   [&](const CVarRefExpr& n) { b += StrHeap(n.name); },
                   [&](const CArraySizeExpr& n) { b += StrHeap(n.array_name); },
                   [&](const CArrayIndexExpr& n) {
                     b += StrHeap(n.array_name) + StrHeap(n.field_suffix);
                     WalkConstraintExpr(n.index, b);
                   },
                   [&](const CArrayReduceExpr& n) {
                     b += StrHeap(n.array_name) + StrHeap(n.item_var) + StrHeap(n.index_var);
                     WalkConstraintExpr(n.with_expr, b);
                   },
                   [&](const CUnaryExpr& n) { WalkConstraintExpr(n.operand, b); },
                   [&](const CCastExpr& n) { WalkConstraintExpr(n.operand, b); },
                   [&](const CSliceExpr& n) { WalkConstraintExpr(n.base, b); },
                   [&](const CSysFuncExpr& n) { WalkConstraintExpr(n.arg, b); },
                   [&](const CBinaryExpr& n) { CExprs(b, n.lhs, n.rhs); },
                   [&](const CTernaryExpr& n) { CExprs(b, n.cond, n.then_expr, n.else_expr); },
                   [&](const CInsideExpr& n) {
                     WalkConstraintExpr(n.value, b);
                     b += VecCap(n.ranges);
                     for (const CInsideRange& r : n.ranges)
                       CExprs(b, r.low, r.high);
                   },
                   [&](const CLoopFoldExpr& n) {
                     b += StrHeap(n.iter_var) + StrHeap(n.acc_var);
                     CExprs(b, n.init_expr, n.limit_expr, n.step_expr, n.init_acc, n.body_expr);
                   },
               },
               ptr->node);
  }

  void WalkConstraintItems(const std::vector<ConstraintItem>& items, uint64_t& b) {
    b += VecCap(items);
    for (const ConstraintItem& item : items) {
      std::visit(Overloaded{
                     [&](const ConstraintExprItem& n) { WalkConstraintExpr(n.expr, b); },
                     [&](const DistConstraintItem& n) {
                       WalkConstraintExpr(n.target, b);
                       b += VecCap(n.items);
                       for (const DistItemIR& d : n.items)
                         CExprs(b, d.low, d.high, d.weight);
                     },
                     [&](const SolveOrderItem& n) {
                       b += StrVec(n.before) + StrVec(n.after) + VecCap(n.before_exprs) +
                            VecCap(n.after_exprs);
                       for (const auto& e : n.before_exprs)
                         WalkConstraintExpr(e, b);
                       for (const auto& e : n.after_exprs)
                         WalkConstraintExpr(e, b);
                     },
                     [&](const ImplicationConstraintItem& n) {
                       WalkConstraintExpr(n.cond, b);
                       WalkConstraintItems(n.body, b);
                     },
                     [&](const IfElseConstraintItem& n) {
                       WalkConstraintExpr(n.cond, b);
                       WalkConstraintItems(n.then_body, b);
                       WalkConstraintItems(n.else_body, b);
                     },
                     [&](const UniqueConstraintItem& n) {
                       b += VecCap(n.targets);
                       for (const auto& e : n.targets)
                         WalkConstraintExpr(e, b);
                     },
                     [&](const ForeachConstraintItem& n) {
                       b += StrHeap(n.array_name) + StrHeap(n.iter_var);
                       WalkConstraintItems(n.body, b);
                     },
                 },
                 item.node);
    }
  }

  void WalkConstraintBlock(const ConstraintBlockIR& blk, uint64_t& b) {
    b += StrHeap(blk.name);
    WalkConstraintItems(blk.items, b);
  }

  void WalkCrossSelect(const CrossSelectExprPtr& ptr, uint64_t& b) {
    if (!ptr || !seen_cross_selects.insert(ptr.get()).second)
      return;
    b += kSharedCtrlBlockBytes + sizeof(CrossSelectExpr);
    std::visit(Overloaded{
                   [&](const CrossBinsofExpr& n) {
                     b += StrHeap(n.coverpoint) + StrHeap(n.bin_name) +
                          BinRangesBytes(n.intersect_ranges);
                   },
                   [&](const CrossSelectNot& n) { WalkCrossSelect(n.operand, b); },
                   [&](const CrossSelectBinOp& n) {
                     WalkCrossSelect(n.lhs, b);
                     WalkCrossSelect(n.rhs, b);
                   },
               },
               ptr->node);
  }

  void WalkSlice(const BitSliceTarget* slice, uint64_t& b) {
    for (const BitSliceTarget* cur = slice; cur != nullptr; cur = cur->parent.get()) {
      b += sizeof(BitSliceTarget);
      WalkExpr(cur->lsb_expr.get());
    }
  }

  void WalkLval(const IrLvalue& lv, uint64_t& b) {
    std::visit(Overloaded{
                   [&](const SignalLval& t) {
                     WalkSlice(t.slice.get(), b);
                     b += t.clocking ? sizeof(ClockingDriveMeta) : 0u;
                   },
                   [&](const std::unique_ptr<ArrayLval>& t) {
                     if (!t)
                       return;
                     b += sizeof(ArrayLval);
                     ExprVec(t->indices, b);
                     WalkSlice(t->slice.get(), b);
                   },
                   [&](const LocalLval& t) { WalkSlice(t.slice.get(), b); },
                   [&](const ConcatLval& t) {
                     b += VecCap(t.parts);
                     for (const IrLvalue& p : t.parts)
                       WalkLval(p, b);
                   },
                   [&](const std::unique_ptr<HvlIndexLval>& t) {
                     if (!t)
                       return;
                     b += sizeof(HvlIndexLval);
                     Exprs(t->handle_expr, t->key_expr);
                     WalkSlice(t->slice.get(), b);
                   },
                   [&](const std::unique_ptr<ObjFieldLval>& t) {
                     if (!t)
                       return;
                     b += sizeof(ObjFieldLval) + StrHeap(t->field_name) + StrHeap(t->clocking_name);
                     WalkExpr(t->obj_expr.get());
                     WalkSlice(t->slice.get(), b);
                   },
                   [&](const ArrayRefLval&) {},
                   [&](const std::unique_ptr<StreamLval>& t) {
                     if (!t)
                       return;
                     b += sizeof(StreamLval) + VecCap(t->items);
                     WalkExpr(t->slice_size_expr.get());
                     for (const StreamLvalItem& item : t->items)
                       BoxLval(item.lval, b);
                   },
               },
               lv.target);
  }

  void WalkRandomizePayload(const RandomizeIrExpr& n, uint64_t& b) {
    b += sizeof(RandomizeIrExpr) + StrVec(n.only_fields) + VecCap(n.std_targets) +
         StrVec(n.std_target_names) + VecCap(n.std_target_decls) + VecCap(n.captured_state);
    WalkExpr(n.receiver.get());
    for (const IrLvalue& lv : n.std_targets)
      WalkLval(lv, b);
    for (const RandFieldDecl& fd : n.std_target_decls)
      b += StrHeap(fd.name);
    if (n.inline_constraint)
      WalkConstraintBlock(*n.inline_constraint, b);
    for (const auto& [name, expr] : n.captured_state) {
      b += StrHeap(name);
      WalkExpr(expr.get());
    }
  }

  void WalkSharedExpr(const std::shared_ptr<IrExpr>& ptr) {
    if (!ptr || !seen_shared_exprs.insert(ptr.get()).second)
      return;
    stats.expr_nodes_bytes += kSharedCtrlBlockBytes;
    WalkExpr(ptr.get());
  }

  void WalkExpr(const IrExpr* expr) {
    if (expr == nullptr)
      return;
    uint64_t& eb = stats.expr_nodes_bytes;
    stats.expr_nodes_count += 1u;
    eb += sizeof(IrExpr);
    if (expr->format_print) {
      eb += sizeof(FormatPrintInfo) + PrintFieldsBytes(expr->format_print->members);
    }
    std::visit(
        Overloaded{
            [&](const ConstExpr& n) { eb += LogicHeap(n.value); },
            [&](const StringConstExpr& n) { eb += StrHeap(n.value); },
            [&](const ArrayReadExpr& n) { ExprVec(n.indices, eb); },
            [&](const AssignmentIrExpr& n) { BoxLval(n.lhs, eb), WalkExpr(n.rhs.get()); },
            [&](const UnaryIrExpr& n) { WalkExpr(n.operand.get()), BoxLval(n.incdec_lval, eb); },
            [&](const BinaryIrExpr& n) { Exprs(n.lhs, n.rhs); },
            [&](const TernaryIrExpr& n) { Exprs(n.cond, n.then_expr, n.else_expr); },
            [&](const ConcatIrExpr& n) { ExprVec(n.parts, eb); },
            [&](const ReplicateIrExpr& n) { WalkExpr(n.dyn_count.get()), ExprVec(n.parts, eb); },
            [&](const SliceIrExpr& n) {
              Exprs(n.base, n.lsb_expr);
              if (n.tag_check)
                eb += sizeof(TaggedMemberCheck) + StrHeap(n.tag_check->member);
            },
            [&](const CastIrExpr& n) { WalkExpr(n.operand.get()); },
            [&](const SysFuncIrExpr& n) { CallArgs(n.args, n.arg_lvals, eb); },
            [&](const FuncCallIrExpr& n) { CallArgs(n.args, n.arg_lvals, eb); },
            [&](const std::unique_ptr<HvlNewIrExpr>& n) {
              if (!n)
                return;
              eb += sizeof(HvlNewIrExpr) + StrHeap(n->inst_name);
              WalkExpr(n->size_or_bound.get());
              ExprVec(n->args, eb);
            },
            [&](const std::unique_ptr<HvlMethodCallIrExpr>& n) {
              if (!n)
                return;
              eb += sizeof(HvlMethodCallIrExpr) + StrHeap(n->method);
              WalkExpr(n->receiver.get());
              CallArgs(n->args, n->arg_lvals, eb);
            },
            [&](const HvlIndexReadIrExpr& n) { Exprs(n.handle_expr, n.key_expr); },
            [&](const ObjFieldReadIrExpr& n) {
              eb += StrHeap(n.field_name) + StrHeap(n.clocking_name);
              WalkExpr(n.obj_expr.get());
            },
            [&](const ScopeArrayIndexIrExpr& n) {
              eb += VecCap(n.elem_scopes);
              WalkExpr(n.index_expr.get());
            },
            [&](const std::unique_ptr<RandomizeIrExpr>& n) {
              if (n)
                WalkRandomizePayload(*n, eb);
            },
            [&](const CrvModeIrExpr& n) {
              eb += StrHeap(n.target_name), WalkExpr(n.obj_expr.get());
            },
            [&](const CovTypeQueryIrExpr& n) { eb += StrHeap(n.covergroup_type); },
            [&](const StreamIrExpr& n) {
              WalkExpr(n.slice_size_expr.get());
              eb += VecCap(n.items);
              for (const StreamIrItem& it : n.items)
                WalkExpr(it.expr.get());
            },
            [&](const ArrayMethodIrExpr& n) { Exprs(n.collection_expr, n.with_expr); },
            [&](const std::unique_ptr<CollectionLitIrExpr>& n) {
              if (!n)
                return;
              eb += sizeof(CollectionLitIrExpr) + VecCap(n->assoc_keys) + VecCap(n->assoc_str_keys);
              for (const auto& sk : n->assoc_str_keys)
                eb += sk ? StrHeap(*sk) : 0u;
              ExprVec(n->elems, eb);
            },
            [&](const InsideIrExpr& n) {
              WalkExpr(n.value.get());
              eb += VecCap(n.ranges);
              for (const InsideIrRange& r : n.ranges)
                Exprs(r.low, r.high);
            },
            [&](const auto&) {},
        },
        expr->node);
  }

  void WalkStmt(const IrStmt* stmt) {
    if (stmt == nullptr)
      return;
    uint64_t& sb = stats.stmt_nodes_bytes;
    stats.stmt_nodes_count += 1u;
    sb += sizeof(IrStmt);
    std::visit(
        Overloaded{
            [&](const BlockIrStmt& n) {
              sb += StrHeap(n.label) + VecCap(n.auto_local_slots);
              StmtVec(n.stmts, sb);
            },
            [&](const AssignIrStmt& n) {
              WalkLval(n.lhs, sb);
              WalkExpr(n.rhs.get());
              if (n.intra) {
                sb += sizeof(AssignIntraDelay);
                Exprs(n.intra->delay, n.intra->cycle_delay);
              }
            },
            [&](const ForceReleaseIrStmt& n) {
              WalkSlice(n.slice.get(), sb);
              WalkExpr(n.rhs.get());
              sb += VecCap(n.rhs_reads);
            },
            [&](const IfIrStmt& n) {
              sb += StrHeap(n.cond_text);
              WalkExpr(n.cond.get());
              Stmts(n.then_branch, n.else_branch);
            },
            [&](const CaseIrStmt& n) {
              sb += StrHeap(n.selector_text) + VecCap(n.items);
              WalkExpr(n.selector.get());
              for (const CaseIrItem& it : n.items)
                ExprVec(it.patterns, sb), WalkStmt(it.body.get());
            },
            [&](const ForIrStmt& n) {
              StmtVec(n.init, sb);
              WalkExpr(n.cond.get());
              StmtVec(n.step, sb);
              WalkStmt(n.body.get());
            },
            [&](const WhileIrStmt& n) { WalkExpr(n.cond.get()), WalkStmt(n.body.get()); },
            [&](const WaitCondIrStmt& n) { WalkExpr(n.cond.get()), WalkStmt(n.body.get()); },
            [&](const RepeatIrStmt& n) { WalkExpr(n.count.get()), WalkStmt(n.body.get()); },
            [&](const ForeverIrStmt& n) { WalkStmt(n.body.get()); },
            [&](const WaitEventHandleIrStmt& n) { WalkStmt(n.body.get()); },
            [&](const DelayIrStmt& n) { WalkExpr(n.delay.get()), WalkStmt(n.body.get()); },
            [&](const EventWaitIrStmt& n) {
              sb += VecCap(n.events) + n.array_events.HeapBytes() + VecCap(n.dynamic_events);
              for (const Sensitivity& ev : n.events)
                WalkSharedExpr(ev.iff_expr);
              for (const DynamicSensitivity& de : n.dynamic_events) {
                sb += StrHeap(de.clocking_name);
                WalkExpr(de.target_expr.get());
                WalkSharedExpr(de.iff_expr);
              }
              WalkStmt(n.body.get());
            },
            [&](const TaskCallIrStmt& n) { CallArgs(n.args, n.arg_lvals, sb); },
            [&](const ReturnIrStmt& n) { WalkExpr(n.value.get()); },
            [&](const DisplayIrStmt& n) { ExprVec(n.args, sb); },
            [&](const TimeSysTaskIrStmt& n) { ExprVec(n.args, sb); },
            [&](const ReadMemIrStmt& n) { Exprs(n.filename_expr, n.start_expr, n.finish_expr); },
            [&](const FinishIrStmt& n) { WalkExpr(n.diag_level.get()); },
            [&](const std::unique_ptr<AssertIrStmt>& n) {
              if (!n)
                return;
              sb += sizeof(AssertIrStmt) + StrHeap(n->label) + StrHeap(n->cond_text);
              WalkExpr(n->cond.get());
              Stmts(n->pass_stmt, n->fail_stmt);
            },
            [&](const AssertControlIrStmt& n) {
              Exprs(n.control_type, n.assertion_type, n.directive_type, n.levels);
              sb += StrVec(n.target_paths);
            },
            [&](const ExpectIrStmt& n) {
              sb += StrHeap(n.label);
              Stmts(n.pass_stmt, n.fail_stmt);
            },
            [&](const ForkIrStmt& n) { StmtVec(n.branches, sb); },
            [&](const DisableBlockIrStmt& n) { sb += StrHeap(n.target_block); },
            [&](const std::unique_ptr<CastIrStmt>& n) {
              if (!n)
                return;
              sb += sizeof(CastIrStmt);
              WalkLval(n->dest, sb);
              WalkExpr(n->src.get());
            },
            [&](const FileIoIrStmt& n) {
              WalkExpr(n.fd_expr.get());
              CallArgs(n.args, n.arg_lvals, sb);
            },
            [&](const TriggerEventIrStmt& n) { Exprs(n.event_expr, n.delay); },
            [&](const WaitOrderIrStmt& n) {
              ExprVec(n.events, sb);
              Stmts(n.pass_stmt, n.fail_stmt);
            },
            [&](const std::unique_ptr<HvlMethodCallIrStmt>& n) {
              if (!n)
                return;
              sb += sizeof(HvlMethodCallIrStmt) + StrHeap(n->method);
              WalkExpr(n->receiver.get());
              if (n->receiver_lval)
                WalkLval(*n->receiver_lval, sb);
              CallArgs(n->args, n->arg_lvals, sb);
            },
            [&](const CycleDelayIrStmt& n) { WalkExpr(n.cycles.get()), WalkStmt(n.body.get()); },
            [&](const RandomizeIrStmt& n) {
              if (n.expr)
                WalkRandomizePayload(*n.expr, sb);
            },
            [&](const CrvModeIrStmt& n) {
              sb += StrHeap(n.target_name);
              Exprs(n.obj_expr, n.value_expr);
            },
            [&](const CovDbIrStmt& n) { WalkExpr(n.path_expr.get()); },
            [&](const ArrayMethodIrStmt& n) { Exprs(n.collection_expr, n.with_expr); },
            [&](const DumpControlIrStmt& n) {
              Exprs(n.path_or_stream_expr, n.level_or_limit_or_id_expr, n.label_or_status_expr);
              sb += StrVec(n.target_paths);
            },
            [&](const HdlXmrOpIrStmt& n) { Exprs(n.arg0, n.arg1); },
            [&](const auto&) {},
        },
        stmt->node);
  }

  void WalkSvaSeq(const SvaSeqNode* seq) {
    if (seq == nullptr)
      return;
    stats.other_bytes += sizeof(SvaSeqNode) + VecCap(seq->match_items);
    WalkExpr(seq->expr.get());
    WalkSvaSeq(seq->lhs.get());
    WalkSvaSeq(seq->rhs.get());
    for (const SvaLocalAssignIr& mi : seq->match_items) {
      WalkExpr(mi.rhs.get());
      WalkStmt(mi.call_stmt.get());
    }
  }

  void WalkSvaProp(const SvaPropNode* prop) {
    if (prop == nullptr)
      return;
    stats.other_bytes += sizeof(SvaPropNode);
    WalkSvaSeq(prop->seq.get());
    WalkExpr(prop->cond.get());
    WalkSvaProp(prop->lhs.get());
    WalkSvaProp(prop->rhs.get());
  }
};

}  // namespace

IrMemoryStats SimDesign::ComputeIrMemoryStats() const {
  IrMemoryStats stats{};
  IrMemWalker walker{.stats = stats};

  stats.signals_bytes += VecCap(signals) + VecCap(signal_aliases);
  std::unordered_set<const void*> seen_struct_layouts;
  for (const SimSignal& s : signals) {
    stats.signals_bytes += StrHeap(s.name) + LogicHeap(s.init_val);
    stats.signal_full_path_bytes += StrHeap(s.full_path);
    if (s.struct_fields && !s.struct_fields->empty() &&
        seen_struct_layouts.insert(s.struct_fields.get()).second) {
      stats.unique_struct_layouts += 1u;
      const auto& vec = *s.struct_fields;
      stats.struct_fields_bytes +=
          kSharedCtrlBlockBytes + sizeof(std::vector<StructFieldInfo>) + VecCap(vec);
      for (const StructFieldInfo& f : vec)
        stats.struct_fields_bytes += StrHeap(f.name);
    }
  }
  for (const SimSignalAlias& a : signal_aliases) {
    stats.signals_bytes += StrHeap(a.name);
    stats.alias_full_path_bytes += StrHeap(a.full_path);
  }

  stats.arrays_bytes += VecCap(arrays);
  for (const SimArray& a : arrays) {
    stats.arrays_bytes += StrHeap(a.name) + VecCap(a.dims) + LogicHeap(a.elem_init);
    stats.array_full_path_bytes += StrHeap(a.full_path);
  }

  stats.scopes_bytes += VecCap(scopes);
  for (const SimScope& sc : scopes) {
    stats.scopes_bytes += StrHeap(sc.name) + StrHeap(sc.module_name) +
                          StrVec(sc.ip_rights.viewport_signals) + VecCap(sc.children) +
                          VecCap(sc.signals) + VecCap(sc.signal_aliases) + VecCap(sc.arrays) +
                          VecCap(sc.template_sig_table) + VecCap(sc.template_arr_table) +
                          VecCap(sc.localparams) + StrMapBytes(sc.subprograms);
    for (const auto& [ln, lv] : sc.localparams)
      stats.scopes_bytes += StrHeap(ln) + LogicHeap(lv);
    stats.scope_full_path_bytes += StrHeap(sc.full_path);
  }

  stats.paths_bytes = stats.signal_full_path_bytes + stats.array_full_path_bytes +
                      stats.alias_full_path_bytes + stats.scope_full_path_bytes +
                      signal_path_index.HeapBytes() + alias_path_index.HeapBytes() +
                      array_path_index.HeapBytes() + scope_path_index.HeapBytes();

  stats.process_templates_bytes += VecCap(process_templates);
  stats.unique_process_templates = static_cast<uint64_t>(process_templates.size());
  for (const ProcessTemplate& tmpl : process_templates) {
    stats.process_templates_bytes += LocalsBytes(tmpl.locals) + VecCap(tmpl.sig_slots) +
                                     VecCap(tmpl.arr_slots) + VecCap(tmpl.read_sig_slots) +
                                     VecCap(tmpl.read_arr_slots) + VecCap(tmpl.write_sig_slots) +
                                     VecCap(tmpl.write_arr_slots);
    walker.WalkStmt(tmpl.body.get());
    walker.WalkExpr(tmpl.cont_rhs.get());
  }

  stats.processes_bytes += VecCap(processes);
  for (const SimProcess& p : processes) {
    if (p.template_id.IsValid()) {
      stats.templated_processes += 1u;
    }
    stats.processes_bytes += VecCap(p.sensitivity) + LocalsBytes(p.locals) +
                             VecCap(p.read_signals) + VecCap(p.read_arrays) +
                             VecCap(p.write_signals);
    for (const Sensitivity& s : p.sensitivity)
      walker.WalkSharedExpr(s.iff_expr);
    walker.WalkStmt(p.body.get());
    walker.WalkExpr(p.cont_rhs.get());
    if (p.gate_spec) {
      walker.Exprs(p.gate_spec->data_expr, p.gate_spec->ctrl_expr);
      walker.ExprVec(p.gate_spec->extra_inputs, stats.processes_bytes);
      if (p.gate_spec->direct_target) {
        walker.WalkLval(*p.gate_spec->direct_target, stats.processes_bytes);
      }
    }
  }

  stats.subprograms_bytes += VecCap(subprograms);
  for (const SimSubprogram& sp : subprograms) {
    stats.subprograms_bytes +=
        StrHeap(sp.full_path) + StrHeap(sp.dpi_c_name) + VecCap(sp.args) + LocalsBytes(sp.locals);
    for (const SubprogramArgMeta& arg : sp.args)
      stats.subprograms_bytes += StrHeap(arg.name);
    walker.StmtVec(sp.body, stats.subprograms_bytes);
  }

  uint64_t& ob = stats.other_bytes;
  ob += sizeof(SimDesign) + VecCap(files) + VecCap(nets) + VecCap(enums) + VecCap(classes) +
        VecCap(constraint_classes) + VecCap(covergroups) + VecCap(clockings) + VecCap(dpi_exports) +
        VecCap(assertions) + StrMapBytes(class_by_name) + StrMapBytes(covergroup_by_name);
  for (const SourceFileInfo& f : files)
    ob += StrHeap(f.path);
  for (const SimNet& net : nets)
    ob += VecCap(net.drivers);
  for (const SimEnumDef& e : enums) {
    ob += StrHeap(e.name) + VecCap(e.members);
    for (const auto& [mn, mv] : e.members)
      ob += StrHeap(mn) + LogicHeap(mv);
  }
  for (const SimClassDef& c : classes) {
    ob += StrHeap(c.name) + VecCap(c.implemented_interfaces) + VecCap(c.fields) +
          StrMapBytes(c.field_index) + StrMapBytes(c.static_fields) +
          StrMapBytes(c.static_field_access) + StrMapBytes(c.static_methods) +
          StrMapBytes(c.static_method_access) + StrMapBytes(c.vtable) +
          StrMapBytes(c.method_access) + StrVec(c.unimplemented_pure_virtuals);
    for (const ClassFieldMeta& fm : c.fields) {
      ob += StrHeap(fm.name) + LogicHeap(fm.init_val) + StrHeap(fm.init_str) +
            VecCap(fm.embedded_handle_offsets) + VecCap(fm.unpacked_dims);
    }
  }
  for (const ConstraintClassIR& cc : constraint_classes) {
    ob += StrHeap(cc.name) + VecCap(cc.fields) + VecCap(cc.constraints);
    for (const RandFieldDecl& fd : cc.fields)
      ob += StrHeap(fd.name);
    for (const ConstraintBlockIR& blk : cc.constraints)
      walker.WalkConstraintBlock(blk, ob);
  }
  for (const SimCovergroup& cg : covergroups) {
    ob += StrHeap(cg.name) + StrHeap(cg.spec.name) + CovOptsBytes(cg.spec.options) +
          CovOptsBytes(cg.spec.type_options) + VecCap(cg.spec.coverpoints) +
          VecCap(cg.spec.crosses) + VecCap(cg.event_sensitivity) +
          LocalsBytes(cg.sample_arg_slots) + VecCap(cg.runtime_coverpoints) +
          VecCap(cg.runtime_crosses);
    for (const CoverpointIR& cp : cg.spec.coverpoints) {
      ob += StrHeap(cp.name) + VecCap(cp.bins) + CovOptsBytes(cp.options) +
            CovOptsBytes(cp.type_options);
      for (const BinSpecIR& b : cp.bins) {
        ob += StrHeap(b.name) + BinRangesBytes(b.ranges) + VecCap(b.wildcard_patterns) +
              VecCap(b.transitions);
        for (const auto& seq : b.transitions) {
          ob += VecCap(seq);
          for (const TransStepIR& st : seq)
            ob += BinRangesBytes(st.values);
        }
      }
    }
    for (const CrossIR& cr : cg.spec.crosses) {
      ob += StrHeap(cr.name) + StrVec(cr.coverpoints) + VecCap(cr.bins) + CovOptsBytes(cr.options) +
            CovOptsBytes(cr.type_options);
      for (const CrossBinSpecIR& cb : cr.bins) {
        ob += StrHeap(cb.name);
        walker.WalkCrossSelect(cb.select, ob);
      }
    }
    for (const Sensitivity& s : cg.event_sensitivity)
      walker.WalkSharedExpr(s.iff_expr);
    for (const SimCoverpointRuntime& rcp : cg.runtime_coverpoints) {
      ob += StrHeap(rcp.name);
      walker.Exprs(rcp.expr, rcp.iff_expr);
      walker.ExprVec(rcp.bin_iff_exprs, ob);
    }
    for (const SimCrossRuntime& rcr : cg.runtime_crosses) {
      ob += StrHeap(rcr.name);
      walker.WalkExpr(rcr.iff_expr.get());
      walker.ExprVec(rcr.bin_iff_exprs, ob);
    }
  }
  for (const SimClockingBlock& cb : clockings) {
    ob += StrHeap(cb.name) + StrMapBytes(cb.signals) + StrMapBytes(cb.input_skews) +
          StrMapBytes(cb.input_is_zero_skew) + StrMapBytes(cb.output_skews);
    walker.WalkSharedExpr(cb.iff_expr);
  }
  for (const SimDpiExport& ex : dpi_exports)
    ob += StrHeap(ex.c_name) + StrHeap(ex.sv_name);
  for (const SimConcurrentAssert& a : assertions) {
    ob += StrHeap(a.label) + VecCap(a.extra_clocks) + VecCap(a.disable_signals) +
          VecCap(a.async_abort_signals) + VecCap(a.antecedent) + VecCap(a.consequent) +
          LocalsBytes(a.local_vars);
    walker.WalkExpr(a.disable_iff.get());
    for (const SimSvaSeqStep& st : a.antecedent)
      walker.WalkExpr(st.expr.get());
    for (const SimSvaSeqStep& st : a.consequent)
      walker.WalkExpr(st.expr.get());
    walker.WalkSvaProp(a.root_prop.get());
    walker.WalkSvaSeq(a.event_sequence.get());
    walker.Stmts(a.pass_stmt, a.fail_stmt);
  }

  ob += VecCap(gls.udp_defs) + VecCap(gls.udp_instances) + VecCap(gls.specify_paths) +
        VecCap(gls.timing_checks) + StrMapBytes(gls.udp_def_by_name);
  for (const UdpDefIR& u : gls.udp_defs) {
    ob += StrHeap(u.name) + StrVec(u.port_names) + VecCap(u.rows);
    for (const UdpTableRowIR& row : u.rows)
      ob += VecCap(row.inputs);
  }
  for (const UdpInstanceIR& ui : gls.udp_instances) {
    ob += VecCap(ui.input_sigs) + StrHeap(ui.inst_path) + VecCap(ui.delays.values);
  }
  for (const SpecifyPathIR& sp : gls.specify_paths) {
    ob += StrHeap(sp.scope_path) + StrHeap(sp.module_name) + StrHeap(sp.src_port) +
          StrHeap(sp.dst_port) + TimingCondBytes(sp.cond) + StrHeap(sp.cond_text) +
          VecCap(sp.delays.values);
  }
  for (const TimingCheckIR& tc : gls.timing_checks) {
    ob += StrHeap(tc.scope_path) + StrHeap(tc.module_name) + StrHeap(tc.ref_port) +
          StrHeap(tc.data_port) + TimingCondBytes(tc.ref_cond) + TimingCondBytes(tc.data_cond) +
          TimingCondBytes(tc.timestamp_cond) + TimingCondBytes(tc.timecheck_cond) +
          StrHeap(tc.notifier_name) + StrHeap(tc.delayed_ref_name) + StrHeap(tc.delayed_data_name);
  }

  ob += VecCap(gate_switch.switches) + VecCap(gate_switch.pulls) + VecCap(gate_switch.aliases) +
        VecCap(gate_switch.array_bridges) + VecCap(gate_switch.net_meta) +
        VecCap(gate_switch.driver_meta) + MapBytes(gate_switch.net_meta_by_net) +
        MapBytes(gate_switch.driver_meta_by_key) + MapBytes(gate_switch.driver_meta_by_proc);
  for (const SwitchPrimitiveIR& sw : gate_switch.switches) {
    ob += StrHeap(sw.inst_name) + VecCap(sw.delays.values);
  }
  for (const PullPrimitiveIR& p : gate_switch.pulls)
    ob += StrHeap(p.inst_name);
  for (const NetAliasIR& al : gate_switch.aliases)
    ob += VecCap(al.members);
  for (const NetStrengthDelayIR& nm : gate_switch.net_meta)
    ob += VecCap(nm.net_delay.values);
  for (const DriverStrengthDelayIR& dm : gate_switch.driver_meta) {
    ob += StrHeap(dm.prim_name) + VecCap(dm.delays.values);
  }

  stats.total_bytes = stats.signals_bytes + stats.arrays_bytes + stats.scopes_bytes +
                      stats.processes_bytes + stats.process_templates_bytes +
                      stats.expr_nodes_bytes + stats.stmt_nodes_bytes + stats.subprograms_bytes +
                      stats.struct_fields_bytes + stats.paths_bytes + stats.other_bytes;
  return stats;
}

}  // namespace svpp::ir
