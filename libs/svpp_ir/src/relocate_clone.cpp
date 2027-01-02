// =============================================================================
// svpp_ir/src/relocate_clone.cpp — Deep Cloner for Move-Only `SimDesign` IR
// =============================================================================

/// @file relocate_clone.cpp
/// @brief Implements deep cloning of move-only `SimDesign`, `SimProcess`,
///        `SimSubprogram`, and `SimCovergroup` IR trees for MSIE-Lite linking.

#include "relocate_internal.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace svpp::ir {

namespace {

template <class T, class Fn>
std::vector<T> MapVec(const std::vector<T>& in, Fn&& fn) {
  std::vector<T> out;
  out.reserve(in.size());
  for (const T& x : in) out.push_back(fn(x));
  return out;
}

template <class T, class Fn>
std::unique_ptr<T> CloneBox(const std::unique_ptr<T>& p, Fn&& fn) {
  return p ? std::make_unique<T>(fn(*p)) : nullptr;
}

struct IrCloner {
  std::unordered_map<const IrExpr*, std::shared_ptr<IrExpr>> shared_exprs;

  std::shared_ptr<IrExpr> Sh(const std::shared_ptr<IrExpr>& e) {
    if (!e) return nullptr;
    if (const auto it = shared_exprs.find(e.get()); it != shared_exprs.end()) return it->second;
    std::shared_ptr<IrExpr> sp(CloneExpr(e.get()));
    shared_exprs.emplace(e.get(), sp);
    return sp;
  }

  std::unique_ptr<BitSliceTarget> SlPtr(const BitSliceTarget* sl) {
    return sl ? std::make_unique<BitSliceTarget>(
                    BitSliceTarget{SlPtr(sl->parent.get()), sl->lsb, sl->width, E(sl->lsb_expr)})
              : nullptr;
  }

  OptionalBox<BitSliceTarget> Sl(const OptionalBox<BitSliceTarget>& sl) {
    return OptionalBox<BitSliceTarget>(SlPtr(sl.get()));
  }

  IrExprPtr E(const IrExprPtr& p) { return CloneExpr(p.get()); }
  IrStmtPtr S(const IrStmtPtr& p) { return CloneStmt(p.get()); }

  std::vector<IrExprPtr> EV(const std::vector<IrExprPtr>& v) {
    return MapVec(v, [&](const auto& e) { return E(e); });
  }

  std::vector<IrStmtPtr> SV(const std::vector<IrStmtPtr>& v) {
    return MapVec(v, [&](const auto& s) { return S(s); });
  }

  std::vector<std::optional<IrLvalue>> OLV(const std::vector<std::optional<IrLvalue>>& v) {
    return MapVec(v, [&](const auto& lv) -> std::optional<IrLvalue> {
      return lv ? std::optional<IrLvalue>(LV(*lv)) : std::nullopt;
    });
  }

  Sensitivity Sens(const Sensitivity& s) {
    return {s.signal, s.edge, Sh(s.iff_expr), s.clocking_block_id};
  }

  IrLvalue LV(const IrLvalue& lv) {
    auto tgt = std::visit(
        [&](const auto& t) -> decltype(IrLvalue::target) {
          using T = std::decay_t<decltype(t)>;
          if constexpr (std::is_same_v<T, ArrayRefLval>) {
            return t;
          } else if constexpr (std::is_same_v<T, SignalLval>) {
            return SignalLval{t.signal, Sl(t.slice),
                              t.clocking ? std::make_unique<ClockingDriveMeta>(*t.clocking)
                                         : nullptr};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayLval>>) {
            return CloneBox(t, [&](const auto& a) {
              return ArrayLval{a.array, EV(a.indices), Sl(a.slice)};
            });
          } else if constexpr (std::is_same_v<T, LocalLval>) {
            return LocalLval{t.slot, t.width, t.is_signed, t.four_state, Sl(t.slice)};
          } else if constexpr (std::is_same_v<T, ConcatLval>) {
            return ConcatLval{MapVec(t.parts, [&](const auto& p) { return LV(p); })};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlIndexLval>>) {
            return CloneBox(t, [&](const auto& h) {
              return HvlIndexLval{h.handle_sig, h.local_slot, E(h.handle_expr), h.kind,
                                  h.elem_is_real, E(h.key_expr), Sl(h.slice)};
            });
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ObjFieldLval>>) {
            return CloneBox(t, [&](const auto& o) {
              return ObjFieldLval{E(o.obj_expr), o.field_name, o.clocking_skew, o.clocking_name,
                                  Sl(o.slice)};
            });
          } else {
            static_assert(std::is_same_v<T, std::unique_ptr<StreamLval>>);
            return CloneBox(t, [&](const auto& s) {
              return StreamLval{
                  s.is_left, s.slice_size, E(s.slice_size_expr),
                  MapVec(s.items, [&](const auto& it) {
                    return StreamLvalItem{
                        it.lval ? std::make_unique<IrLvalue>(LV(*it.lval)) : nullptr,
                        it.fixed_array, it.hvl_kind, it.elem_width, it.elem_signed,
                        it.elem_is_string};
                  })};
            });
          }
        },
        lv.target);
    return {std::move(tgt), lv.width,      lv.is_signed,     lv.four_state, lv.is_real,
            lv.hvl_kind,    lv.class_id,   lv.covergroup_id, lv.enum_id};
  }

  std::unique_ptr<RandomizeIrExpr> Rand(const RandomizeIrExpr* n) {
    if (!n) return nullptr;
    auto c = std::make_unique<RandomizeIrExpr>();
    c->is_std_randomize = n->is_std_randomize;
    c->check_only = n->check_only;
    c->receiver = E(n->receiver);
    c->only_fields = n->only_fields;
    c->std_targets = MapVec(n->std_targets, [&](const auto& lv) { return LV(lv); });
    c->std_target_names = n->std_target_names;
    c->std_target_decls = n->std_target_decls;
    c->inline_constraint = n->inline_constraint;
    for (const auto& [k, e] : n->captured_state) c->captured_state.emplace_back(k, E(e));
    return c;
  }

  IrExprPtr CloneExpr(const IrExpr* expr) {
    if (!expr) return nullptr;
    auto node = std::visit(
        [&](const auto& n) -> IrExprVariant {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ConstExpr> || std::is_same_v<T, StringConstExpr> ||
                        std::is_same_v<T, SignalReadExpr> || std::is_same_v<T, LocalReadExpr> ||
                        std::is_same_v<T, ThisIrExpr> || std::is_same_v<T, NullIrExpr> ||
                        std::is_same_v<T, DollarIrExpr> || std::is_same_v<T, ScopeHandleIrExpr> ||
                        std::is_same_v<T, CovTypeQueryIrExpr>) {
            return n;
          } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
            return ArrayReadExpr{n.array, EV(n.indices)};
          } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
            return UnaryIrExpr{
                n.op, E(n.operand),
                n.incdec_lval ? std::make_unique<IrLvalue>(LV(*n.incdec_lval)) : nullptr};
          } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
            return BinaryIrExpr{n.op, E(n.lhs), E(n.rhs)};
          } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
            return TernaryIrExpr{E(n.cond), E(n.then_expr), E(n.else_expr)};
          } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
            return ConcatIrExpr{EV(n.parts)};
          } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
            return ReplicateIrExpr{n.count, E(n.dyn_count), EV(n.parts)};
          } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
            return SliceIrExpr{
                E(n.base),        E(n.lsb_expr),  n.width,          n.result_signed,
                n.base_lsb,       n.base_descending, n.raw_zero_based, n.is_real,
                n.is_string,      n.index_offset, n.hvl_kind,       n.four_state,
                n.tag_check ? std::make_unique<TaggedMemberCheck>(*n.tag_check) : nullptr};
          } else if constexpr (std::is_same_v<T, CastIrExpr>) {
            return CastIrExpr{n.target_width,          n.target_signed, n.to_real,
                              n.to_string,             n.to_string_id,  n.from_real_to_int,
                              n.to_two_state,          n.self_determined_operand,
                              E(n.operand)};
          } else if constexpr (std::is_same_v<T, SysFuncIrExpr>) {
            return SysFuncIrExpr{n.kind, EV(n.args), OLV(n.arg_lvals), n.array_target,
                                 n.clock_sig, n.clock_edge};
          } else if constexpr (std::is_same_v<T, FuncCallIrExpr>) {
            return FuncCallIrExpr{n.subprogram_id, n.preserve_this, EV(n.args), OLV(n.arg_lvals)};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlNewIrExpr>>) {
            return CloneBox(n, [&](const auto& h) {
              return HvlNewIrExpr{
                  h.kind,                h.class_id,         h.covergroup_id,
                  h.inst_name,           E(h.size_or_bound), EV(h.args),
                  h.elem_width,          h.elem_signed,      h.elem_four_state,
                  h.elem_is_string,      h.elem_is_handle,   h.elem_kind,
                  h.elem_max_bound,      h.elem_handle_offsets, h.elem_handle_kinds,
                  h.elem_default_val,    h.is_shallow_copy,  h.default_arg_mask,
                  h.fixed_index_lo,      h.fixed_index_descending};
            });
          } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlMethodCallIrExpr>>) {
            return CloneBox(n, [&](const auto& h) {
              return HvlMethodCallIrExpr{E(h.receiver), h.method, EV(h.args), OLV(h.arg_lvals),
                                         h.default_arg_mask, h.static_subprogram_id};
            });
          } else if constexpr (std::is_same_v<T, HvlIndexReadIrExpr>) {
            return HvlIndexReadIrExpr{n.handle_sig, n.local_slot, E(n.handle_expr), n.kind,
                                      n.elem_kind, n.elem_is_real, E(n.key_expr)};
          } else if constexpr (std::is_same_v<T, ObjFieldReadIrExpr>) {
            return ObjFieldReadIrExpr{E(n.obj_expr), n.field_name, n.preponed_sample, n.input_skew,
                                      n.clocking_name};
          } else if constexpr (std::is_same_v<T, ScopeArrayIndexIrExpr>) {
            return ScopeArrayIndexIrExpr{n.left, n.right, n.elem_scopes, E(n.index_expr)};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<RandomizeIrExpr>>) {
            return Rand(n.get());
          } else if constexpr (std::is_same_v<T, CrvModeIrExpr>) {
            return CrvModeIrExpr{n.is_constraint_mode, E(n.obj_expr), n.target_name};
          } else if constexpr (std::is_same_v<T, StreamIrExpr>) {
            return StreamIrExpr{
                n.is_left, n.slice_size, E(n.slice_size_expr),
                MapVec(n.items, [&](const auto& it) {
                  return StreamIrItem{E(it.expr), it.fixed_array, it.hvl_kind, it.elem_width,
                                      it.elem_is_string};
                })};
          } else if constexpr (std::is_same_v<T, ArrayMethodIrExpr>) {
            return ArrayMethodIrExpr{n.kind,           n.fixed_array, E(n.collection_expr),
                                     n.collection_kind, n.elem_width, n.elem_signed,
                                     n.elem_is_string, n.index_is_string, n.item_slot,
                                     n.index_slot,     E(n.with_expr)};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<CollectionLitIrExpr>>) {
            return CloneBox(n, [&](const auto& c) {
              return CollectionLitIrExpr{
                  c.kind,               c.elem_width,       c.elem_signed,     c.elem_four_state,
                  c.elem_is_string,     c.elem_is_handle,   c.key_is_string,   c.key_width,
                  c.key_signed,         c.elem_kind,        c.elem_handle_offsets,
                  c.elem_handle_kinds,  c.assoc_keys,       c.assoc_str_keys,  c.is_concat,
                  EV(c.elems)};
            });
          } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
            return InsideIrExpr{
                E(n.value), MapVec(n.ranges, [&](const auto& r) {
                  return InsideIrRange{E(r.low), E(r.high), r.is_tol_plus_minus, r.is_tol_plus_pct};
                })};
          } else {
            static_assert(std::is_same_v<T, AssignmentIrExpr>);
            return AssignmentIrExpr{n.lhs ? std::make_unique<IrLvalue>(LV(*n.lhs)) : nullptr,
                                    E(n.rhs)};
          }
        },
        expr->node);
    return std::make_unique<IrExpr>(IrExpr{
        std::move(node), expr->loc, expr->cached_width, expr->cached_signed,
        expr->format_print ? std::make_unique<FormatPrintInfo>(*expr->format_print) : nullptr});
  }

  IrStmtPtr CloneStmt(const IrStmt* stmt) {
    if (!stmt) return nullptr;
    auto node = std::visit(
        [&](const auto& s) -> IrStmtVariant {
          using T = std::decay_t<decltype(s)>;
          if constexpr (std::is_same_v<T, NopStmt> || std::is_same_v<T, BreakIrStmt> ||
                        std::is_same_v<T, ContinueIrStmt> || std::is_same_v<T, WaitForkIrStmt> ||
                        std::is_same_v<T, DisableForkIrStmt> ||
                        std::is_same_v<T, DisableBlockIrStmt>) {
            return s;
          } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
            return BlockIrStmt{s.label, SV(s.stmts), s.auto_local_slots};
          } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
            return AssignIrStmt{s.non_blocking, s.is_deposit, LV(s.lhs), E(s.rhs),
                                CloneBox(s.intra, [&](const auto& d) {
                                  return AssignIntraDelay{E(d.delay), E(d.cycle_delay), d.cycle_clk,
                                                          d.cycle_edge};
                                })};
          } else if constexpr (std::is_same_v<T, ForceReleaseIrStmt>) {
            return ForceReleaseIrStmt{s.kind, s.signal, Sl(s.slice), E(s.rhs), s.rhs_reads};
          } else if constexpr (std::is_same_v<T, IfIrStmt>) {
            return IfIrStmt{s.qualifier, E(s.cond), s.cond_text, S(s.then_branch),
                            S(s.else_branch)};
          } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
            return CaseIrStmt{s.kind, s.qualifier, E(s.selector), s.selector_text,
                              MapVec(s.items, [&](const auto& it) {
                                return CaseIrItem{it.is_default, EV(it.patterns), S(it.body)};
                              })};
          } else if constexpr (std::is_same_v<T, ForIrStmt>) {
            return ForIrStmt{SV(s.init), E(s.cond), SV(s.step), S(s.body)};
          } else if constexpr (std::is_same_v<T, WhileIrStmt>) {
            return WhileIrStmt{s.is_do_while, E(s.cond), S(s.body)};
          } else if constexpr (std::is_same_v<T, RepeatIrStmt>) {
            return RepeatIrStmt{E(s.count), S(s.body)};
          } else if constexpr (std::is_same_v<T, ForeverIrStmt>) {
            return ForeverIrStmt{S(s.body)};
          } else if constexpr (std::is_same_v<T, DelayIrStmt>) {
            return DelayIrStmt{E(s.delay), S(s.body), s.is_step};
          } else if constexpr (std::is_same_v<T, EventWaitIrStmt>) {
            EventWaitIrStmt c;
            c.events = MapVec(s.events, [&](const auto& ev) { return Sens(ev); });
            if (!s.array_events.empty()) {
              c.array_events = std::vector<ArrayId>(s.array_events.begin(), s.array_events.end());
            }
            c.dynamic_events = MapVec(s.dynamic_events, [&](const auto& d) {
              return DynamicSensitivity{E(d.target_expr), d.edge, d.clocking_name, Sh(d.iff_expr)};
            });
            c.sequence_monitor = s.sequence_monitor;
            c.body = S(s.body);
            return c;
          } else if constexpr (std::is_same_v<T, WaitCondIrStmt>) {
            return WaitCondIrStmt{E(s.cond), S(s.body)};
          } else if constexpr (std::is_same_v<T, TaskCallIrStmt>) {
            return TaskCallIrStmt{s.subprogram_id, s.preserve_this, EV(s.args), OLV(s.arg_lvals)};
          } else if constexpr (std::is_same_v<T, ReturnIrStmt>) {
            return ReturnIrStmt{E(s.value)};
          } else if constexpr (std::is_same_v<T, DisplayIrStmt>) {
            return DisplayIrStmt{s.kind, EV(s.args)};
          } else if constexpr (std::is_same_v<T, ReadMemIrStmt>) {
            return ReadMemIrStmt{s.is_hex,  s.is_write,        E(s.filename_expr),
                                 s.array,   E(s.start_expr),   E(s.finish_expr)};
          } else if constexpr (std::is_same_v<T, FinishIrStmt>) {
            return FinishIrStmt{s.is_stop, s.is_exit, E(s.diag_level)};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<AssertIrStmt>>) {
            return CloneBox(s, [&](const auto& a) {
              return AssertIrStmt{a.kind,     a.defer_kind, a.scope,          a.label,
                                  a.cond_text, E(a.cond),   S(a.pass_stmt),   S(a.fail_stmt)};
            });
          } else if constexpr (std::is_same_v<T, AssertControlIrStmt>) {
            return AssertControlIrStmt{E(s.control_type), E(s.assertion_type), E(s.directive_type),
                                       E(s.levels), s.target_paths};
          } else if constexpr (std::is_same_v<T, ExpectIrStmt>) {
            return ExpectIrStmt{s.assertion_id, s.scope, s.label, S(s.pass_stmt), S(s.fail_stmt)};
          } else if constexpr (std::is_same_v<T, ForkIrStmt>) {
            return ForkIrStmt{s.join_kind, SV(s.branches)};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<CastIrStmt>>) {
            return CloneBox(s, [&](const auto& c) {
              return CastIrStmt{LV(c.dest), E(c.src), c.silent_on_fail};
            });
          } else if constexpr (std::is_same_v<T, FileIoIrStmt>) {
            return FileIoIrStmt{s.kind, E(s.fd_expr), s.array_target, EV(s.args), OLV(s.arg_lvals)};
          } else if constexpr (std::is_same_v<T, TriggerEventIrStmt>) {
            return TriggerEventIrStmt{s.non_blocking, s.event_sig, s.local_slot, E(s.event_expr),
                                      E(s.delay)};
          } else if constexpr (std::is_same_v<T, WaitEventHandleIrStmt>) {
            return WaitEventHandleIrStmt{s.event_sig, s.local_slot, S(s.body)};
          } else if constexpr (std::is_same_v<T, WaitOrderIrStmt>) {
            return WaitOrderIrStmt{EV(s.events), S(s.pass_stmt), S(s.fail_stmt)};
          } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlMethodCallIrStmt>>) {
            return CloneBox(s, [&](const auto& h) {
              return HvlMethodCallIrStmt{
                  E(h.receiver),
                  h.receiver_lval ? std::optional<IrLvalue>(LV(*h.receiver_lval)) : std::nullopt,
                  h.method,
                  EV(h.args),
                  OLV(h.arg_lvals),
                  h.default_arg_mask,
                  h.static_subprogram_id};
            });
          } else if constexpr (std::is_same_v<T, CycleDelayIrStmt>) {
            return CycleDelayIrStmt{E(s.cycles), s.clock_sig, s.clock_edge, s.clocking_block_id,
                                    S(s.body)};
          } else if constexpr (std::is_same_v<T, RandomizeIrStmt>) {
            return RandomizeIrStmt{Rand(s.expr.get())};
          } else if constexpr (std::is_same_v<T, CrvModeIrStmt>) {
            return CrvModeIrStmt{s.is_constraint_mode, E(s.obj_expr), s.target_name,
                                 E(s.value_expr)};
          } else if constexpr (std::is_same_v<T, CovDbIrStmt>) {
            return CovDbIrStmt{s.is_load, E(s.path_expr)};
          } else if constexpr (std::is_same_v<T, ArrayMethodIrStmt>) {
            return ArrayMethodIrStmt{s.kind,           s.fixed_array, E(s.collection_expr),
                                     s.collection_kind, s.elem_width, s.elem_signed,
                                     s.elem_is_string, s.item_slot,   s.index_slot,
                                     E(s.with_expr)};
          } else if constexpr (std::is_same_v<T, TimeSysTaskIrStmt>) {
            return TimeSysTaskIrStmt{s.kind, s.target_scope, EV(s.args)};
          } else if constexpr (std::is_same_v<T, DumpControlIrStmt>) {
            return DumpControlIrStmt{s.kind, E(s.path_or_stream_expr),
                                     E(s.level_or_limit_or_id_expr), E(s.label_or_status_expr),
                                     s.target_paths};
          } else {
            static_assert(std::is_same_v<T, HdlXmrOpIrStmt>);
            return HdlXmrOpIrStmt{s.kind, E(s.arg0), E(s.arg1), s.caller_scope};
          }
        },
        stmt->node);
    return std::make_unique<IrStmt>(IrStmt{std::move(node), stmt->loc});
  }

  SvaSeqNodePtr SvaSeq(const SvaSeqNode* n) {
    if (!n) return nullptr;
    return std::make_unique<SvaSeqNode>(SvaSeqNode{
        n->kind, E(n->expr), SvaSeq(n->lhs.get()), SvaSeq(n->rhs.get()), n->min_val, n->max_val,
        n->repeat_kind, n->clock, MapVec(n->match_items, [&](const auto& m) {
          return SvaLocalAssignIr{m.local_slot, m.compound_op, E(m.rhs), S(m.call_stmt)};
        })});
  }

  SvaPropNodePtr SvaProp(const SvaPropNode* n) {
    if (!n) return nullptr;
    return std::make_unique<SvaPropNode>(SvaPropNode{
        n->kind, n->is_strong, n->has_range, n->range_min, n->range_max, SvaSeq(n->seq.get()),
        E(n->cond), SvaProp(n->lhs.get()), SvaProp(n->rhs.get()), n->clock});
  }

  SimProcess CloneProc(const SimProcess& p) {
    std::optional<GateEvalSpec> gs;
    if (p.gate_spec) {
      const auto& g = *p.gate_spec;
      gs = GateEvalSpec{
          g.kind, g.width, E(g.data_expr), E(g.ctrl_expr), EV(g.extra_inputs), g.net_target,
          g.direct_target ? std::optional<IrLvalue>(LV(*g.direct_target)) : std::nullopt};
    }
    return {p.id,
            p.scope,
            p.template_id,
            p.kind,
            p.is_reactive,
            p.is_var_init,
            MapVec(p.sensitivity, [&](const auto& s) { return Sens(s); }),
            p.locals,
            S(p.body),
            E(p.cont_rhs),
            p.cont_net_target,
            std::move(gs),
            p.read_signals,
            p.read_arrays,
            p.write_signals,
            p.loc};
  }

  ProcessTemplate CloneTmpl(const ProcessTemplate& t) {
    return {t.id,
            t.kind,
            t.locals,
            S(t.body),
            E(t.cont_rhs),
            t.sig_slots,
            t.arr_slots,
            t.read_sig_slots,
            t.read_arr_slots,
            t.write_sig_slots,
            t.write_arr_slots,
            t.cont_net_target_slot,
            t.cont_net_slice_lsb,
            t.cont_net_width,
            t.loc};
  }

  SimSubprogram CloneSub(const SimSubprogram& s) {
    return {s.id,
            s.full_path,
            s.timescale,
            s.has_timescale,
            s.is_task,
            s.is_automatic,
            s.returns_void,
            s.return_slot,
            s.return_width,
            s.return_signed,
            s.return_four_state,
            s.return_is_real,
            s.return_is_shortreal,
            s.is_dpi_import,
            s.dpi_is_context,
            s.dpi_c_name,
            s.dpi_scope,
            s.owner_scope,
            s.return_dpi_type,
            s.args,
            s.locals,
            SV(s.body),
            s.loc};
  }

  SimCovergroup CloneCg(const SimCovergroup& cg) {
    return {cg.id,
            cg.name,
            cg.owner_scope,
            cg.owner_class,
            cg.spec,
            MapVec(cg.event_sensitivity, [&](const auto& s) { return Sens(s); }),
            cg.sample_arg_slots,
            MapVec(cg.runtime_coverpoints, [&](const auto& cp) {
              return SimCoverpointRuntime{cp.name, cp.width, cp.is_signed, E(cp.expr),
                                          E(cp.iff_expr), EV(cp.bin_iff_exprs)};
            }),
            MapVec(cg.runtime_crosses, [&](const auto& cr) {
              return SimCrossRuntime{cr.name, E(cr.iff_expr), EV(cr.bin_iff_exprs)};
            })};
  }

  SimConcurrentAssert CloneAssert(const SimConcurrentAssert& a) {
    auto steps = [&](const auto& v) {
      return MapVec(v, [&](const auto& st) {
        return SimSvaSeqStep{st.min_delay, st.max_delay, E(st.expr)};
      });
    };
    return {a.id,
            a.label,
            a.hier_scope_path,
            a.scope,
            a.kind,
            a.is_expect,
            a.clock_sig,
            a.clock_edge,
            a.extra_clocks,
            E(a.disable_iff),
            a.disable_signals,
            a.async_abort_signals,
            a.implication,
            steps(a.antecedent),
            steps(a.consequent),
            SvaProp(a.root_prop.get()),
            SvaSeq(a.event_sequence.get()),
            a.local_vars,
            S(a.pass_stmt),
            S(a.fail_stmt),
            a.loc};
  }

  SimDesign CloneDesign(const SimDesign& src) {
    SimDesign d;
    d.timescale = src.timescale;
    d.files = src.files;
    d.scopes = src.scopes;
    d.signals = src.signals;
    d.signal_packed_dims = src.signal_packed_dims;
    d.signal_unpacked_dims = src.signal_unpacked_dims;
    d.signal_aliases = src.signal_aliases;
    d.arrays = src.arrays;
    d.nets = src.nets;
    d.enums = src.enums;
    d.classes = src.classes;
    d.constraint_classes = src.constraint_classes;
    d.dpi_exports = src.dpi_exports;
    d.gls = src.gls;
    d.gate_switch = src.gate_switch;
    d.class_by_name = src.class_by_name;
    d.covergroup_by_name = src.covergroup_by_name;
    d.covergroups = MapVec(src.covergroups, [&](const auto& x) { return CloneCg(x); });
    d.clockings = MapVec(src.clockings, [&](SimClockingBlock cb) {
      cb.iff_expr = Sh(cb.iff_expr);
      return cb;
    });
    d.subprograms = MapVec(src.subprograms, [&](const auto& x) { return CloneSub(x); });
    d.assertions = MapVec(src.assertions, [&](const auto& x) { return CloneAssert(x); });
    d.process_templates =
        MapVec(src.process_templates, [&](const auto& x) { return CloneTmpl(x); });
    d.processes = MapVec(src.processes, [&](const auto& x) { return CloneProc(x); });
    d.RebuildPathIndices();
    return d;
  }
};

}  // namespace

SimDesign CloneSimDesign(const SimDesign& src) {
  IrCloner cloner;
  return cloner.CloneDesign(src);
}

SimProcess CloneSimProcess(const SimProcess& src) {
  IrCloner cloner;
  return cloner.CloneProc(src);
}

SimSubprogram CloneSimSubprogram(const SimSubprogram& src) {
  IrCloner cloner;
  return cloner.CloneSub(src);
}

SimCovergroup CloneSimCovergroup(const SimCovergroup& src) {
  IrCloner cloner;
  return cloner.CloneCg(src);
}

}  // namespace svpp::ir
