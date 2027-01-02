// =============================================================================
// svpp_ir/src/relocate.cpp — Timescale Rescaling & Complete 16-ID Relocation
// =============================================================================

/// @file relocate.cpp
/// @brief Implements `StampMissingTimescales()`, `RescaleDesignTimescale()`,
///        and exhaustive 16-ID `RemapSimDesignIds()` over `SimDesign`.

#include "svpp/ir/relocate.hpp"

#include <fmt/format.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace svpp::ir {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
  using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

[[nodiscard]] uint64_t SatMulU64(uint64_t val, uint64_t factor) noexcept {
  if (val == 0u || factor <= 1u) return val;
  if (val > std::numeric_limits<uint64_t>::max() / factor) {
    return std::numeric_limits<uint64_t>::max();
  }
  return val * factor;
}

template <class IdT>
[[nodiscard]] IdT MapStrong(IdT id, const std::unordered_map<uint32_t, IdT>& ov,
                            uint32_t off) noexcept {
  if (!id.IsValid()) return id;
  if (const auto it = ov.find(id.raw); it != ov.end()) return it->second;
  return IdT(id.raw + off);
}

[[nodiscard]] uint32_t MapDense(uint32_t id, const std::unordered_map<uint32_t, uint32_t>& ov,
                                uint32_t off) noexcept {
  if (const auto it = ov.find(id); it != ov.end()) return it->second;
  return id + off;
}

/// Unified IR visitor for embedded clocking skew rescaling (`skew_factor > 1`)
/// and exhaustive 16-ID / hierarchical path relocation (`reloc != nullptr`).
struct IrMutator {
  const IdRelocationTable* reloc = nullptr;
  uint64_t skew_factor = 1u;
  std::unordered_set<const IrExpr*> seen_shared;
  std::unordered_map<ConstraintExprPtr, ConstraintExprPtr> remapped_cexprs;

  [[nodiscard]] bool Remap() const noexcept { return reloc != nullptr; }
  [[nodiscard]] uint32_t MapFile(uint32_t f) const noexcept {
    return (f == 0u) ? 0u : (f + reloc->file_offset);
  }
  void Loc(SourceLoc& l) const noexcept {
    if (!Remap()) return;
    l.file = MapFile(l.file);
    l.expansion_file = MapFile(l.expansion_file);
  }
  void Scope(ScopeId& s) const noexcept {
    if (Remap()) s = MapStrong(s, reloc->scope_overrides, reloc->scope_offset);
  }
  void Sig(SignalId& s, bool keep_tmpl = true) const noexcept {
    if (!Remap() || !s.IsValid() || (keep_tmpl && IsTemplateSignalSlot(s))) return;
    s = MapStrong(s, reloc->signal_overrides, reloc->signal_offset);
  }
  void Arr(ArrayId& a, bool keep_tmpl = true) const noexcept {
    if (!Remap() || !a.IsValid() || (keep_tmpl && IsTemplateArraySlot(a))) return;
    a = MapStrong(a, reloc->array_overrides, reloc->array_offset);
  }
  void Net(NetId& n) const noexcept {
    if (!Remap() || !n.IsValid()) return;
    if (const auto it = reloc->net_overrides.find(n.raw); it != reloc->net_overrides.end()) {
      n = it->second;
    } else if (const auto it2 = reloc->net_driver_overrides.find(n.raw);
               it2 != reloc->net_driver_overrides.end()) {
      n = it2->second.first;
    } else {
      n = NetId(n.raw + reloc->net_offset);
    }
  }
  void NetDrv(NetId& n, DriverId& d) const noexcept {
    if (!Remap() || !n.IsValid()) return;
    if (const auto it = reloc->net_driver_overrides.find(n.raw);
        it != reloc->net_driver_overrides.end()) {
      n = it->second.first;
      if (d.IsValid()) d = DriverId(d.raw + it->second.second.raw);
    } else {
      Net(n);
    }
  }
  void Proc(ProcessId& p) const noexcept {
    if (Remap() && p.IsValid()) p = ProcessId(p.raw + reloc->process_offset);
  }
  void Tmpl(TemplateId& t) const noexcept {
    if (Remap() && t.IsValid()) t = TemplateId(t.raw + reloc->template_offset);
  }
  void Sub(uint32_t& id) const noexcept {
    if (Remap()) id = MapDense(id, reloc->subprogram_overrides, reloc->subprogram_offset);
  }
  void OptSub(std::optional<uint32_t>& id) const noexcept {
    if (id.has_value()) Sub(*id);
  }
  void Cls(ClassId& c) const noexcept {
    if (Remap()) c = MapStrong(c, reloc->class_overrides, reloc->class_offset);
  }
  void Enm(uint32_t& id) const noexcept {
    if (Remap()) id = MapDense(id, reloc->enum_overrides, reloc->enum_offset);
  }
  void OptEnm(std::optional<uint32_t>& id) const noexcept {
    if (id.has_value()) Enm(*id);
  }
  void Cg(uint32_t& id) const noexcept {
    if (Remap()) id = MapDense(id, reloc->covergroup_overrides, reloc->covergroup_offset);
  }
  void OptCg(std::optional<uint32_t>& id) const noexcept {
    if (id.has_value()) Cg(*id);
  }
  void Clk(uint32_t& id) const noexcept {
    if (Remap()) id = MapDense(id, reloc->clocking_overrides, reloc->clocking_offset);
  }
  void Asrt(uint32_t& id) const noexcept {
    if (Remap()) id += reloc->assertion_offset;
  }
  void Udp(uint32_t& id) const noexcept {
    if (Remap()) id = MapDense(id, reloc->udp_def_overrides, reloc->udp_def_offset);
  }
  template <class Fn>
  void OptU32(OptionalU32& id, Fn&& fn) const noexcept {
    if (Remap() && id.has_value()) {
      uint32_t v = *id;
      fn(v);
      id = OptionalU32(v);
    }
  }
  void Path(std::string& p) const {
    if (!Remap() || reloc->old_root_prefix.empty() ||
        reloc->old_root_prefix == reloc->new_root_prefix || p.find("::") != std::string::npos) {
      return;
    }
    if (p == reloc->old_root_prefix) {
      p = reloc->new_root_prefix;
    } else if (p.size() > reloc->old_root_prefix.size() && p.starts_with(reloc->old_root_prefix) &&
               p[reloc->old_root_prefix.size()] == '.') {
      p.replace(0u, reloc->old_root_prefix.size(), reloc->new_root_prefix);
    }
  }
  void Skew(uint64_t& sk) const noexcept {
    if (skew_factor > 1u) sk = SatMulU64(sk, skew_factor);
  }

  template <class... Ps>
  void E(Ps&... ps) { (WalkExpr(ps.get()), ...); }
  template <class... Ps>
  void S(Ps&... ps) { (WalkStmt(ps.get()), ...); }
  void EV(std::vector<IrExprPtr>& v) { for (IrExprPtr& e : v) WalkExpr(e.get()); }
  void SV(std::vector<IrStmtPtr>& v) { for (IrStmtPtr& s : v) WalkStmt(s.get()); }
  void OLV(std::vector<std::optional<IrLvalue>>& v) {
    for (auto& lv : v) { if (lv.has_value()) WalkLval(*lv); }
  }
  void Sigs(std::vector<SignalId>& v, bool keep_tmpl = false) const noexcept {
    for (SignalId& s : v) Sig(s, keep_tmpl);
  }
  void Arrs(std::vector<ArrayId>& v, bool keep_tmpl = false) const noexcept {
    for (ArrayId& a : v) Arr(a, keep_tmpl);
  }
  void Scopes(std::vector<ScopeId>& v) const noexcept { for (ScopeId& s : v) Scope(s); }
  void Paths(std::vector<std::string>& v) const { for (std::string& s : v) Path(s); }
  void ShE(const std::shared_ptr<IrExpr>& e) {
    if (e != nullptr && seen_shared.insert(e.get()).second) WalkExpr(e.get());
  }
  void Slice(BitSliceTarget* sl) {
    for (BitSliceTarget* cur = sl; cur != nullptr; cur = cur->parent.get()) E(cur->lsb_expr);
  }
  void FieldDims(std::vector<ClassFieldDim>& dims) const noexcept {
    for (ClassFieldDim& dm : dims) { Cls(dm.key_class_id); OptEnm(dm.key_enum_id); }
  }
  void Locals(std::vector<LocalSlotMeta>& v) const noexcept {
    for (LocalSlotMeta& lm : v) {
      Cls(lm.class_id);
      OptCg(lm.covergroup_id);
      OptEnm(lm.enum_id);
      Cls(lm.hvl_key_class_id);
      OptEnm(lm.hvl_key_enum_id);
      FieldDims(lm.unpacked_dims);
    }
  }
  void PrintFields(std::vector<PrintFieldInfo>& fields) const noexcept {
    for (PrintFieldInfo& f : fields) { OptEnm(f.enum_id); PrintFields(f.sub_fields); }
  }
  void CExpr(ConstraintExprPtr& expr) {
    if (!Remap() || reloc->file_offset == 0u || expr == nullptr) return;
    if (const auto it = remapped_cexprs.find(expr); it != remapped_cexprs.end()) {
      expr = it->second;
      return;
    }
    auto copy = std::make_shared<ConstraintExpr>(*expr);
    Loc(copy->loc);
    std::visit(Overloaded{
                   [&](CArrayIndexExpr& n) { CExpr(n.index); CHops(n.outer_hops); },
                   [&](CArraySizeExpr& n) { CHops(n.outer_hops); },
                   [&](CArrayReduceExpr& n) { CExpr(n.with_expr); },
                   [&](CUnaryExpr& n) { CExpr(n.operand); },
                   [&](CBinaryExpr& n) { CExpr(n.lhs); CExpr(n.rhs); },
                   [&](CTernaryExpr& n) { CExpr(n.cond); CExpr(n.then_expr); CExpr(n.else_expr); },
                   [&](CSliceExpr& n) { CExpr(n.base); },
                   [&](CCastExpr& n) { CExpr(n.operand); },
                   [&](CSysFuncExpr& n) { CExpr(n.arg); },
                   [&](CInsideExpr& n) {
                     CExpr(n.value);
                     for (CInsideRange& r : n.ranges) { CExpr(r.low); CExpr(r.high); }
                   },
                   [&](CLoopFoldExpr& n) {
                     CExpr(n.init_expr); CExpr(n.limit_expr); CExpr(n.step_expr);
                     CExpr(n.init_acc); CExpr(n.body_expr);
                   },
                   [](CConstExpr&) {}, [](CVarRefExpr&) {},
               },
               copy->node);
    remapped_cexprs.emplace(expr, copy);
    expr = std::move(copy);
  }
  void CHops(std::vector<CIndexedPathHop>& hops) {
    for (CIndexedPathHop& h : hops) CExpr(h.index);
  }
  void CExprVec(std::vector<ConstraintExprPtr>& v) {
    for (ConstraintExprPtr& e : v) CExpr(e);
  }
  void CItem(ConstraintItem& it) {
    Loc(it.loc);
    std::visit(Overloaded{
                   [&](ConstraintExprItem& n) { CExpr(n.expr); },
                   [&](DistConstraintItem& n) {
                     CExpr(n.target);
                     for (DistItemIR& d : n.items) { CExpr(d.low); CExpr(d.high); CExpr(d.weight); }
                   },
                   [&](SolveOrderItem& n) { CExprVec(n.before_exprs); CExprVec(n.after_exprs); },
                   [&](ImplicationConstraintItem& n) {
                     CExpr(n.cond);
                     for (auto& c : n.body) CItem(c);
                   },
                   [&](IfElseConstraintItem& n) {
                     CExpr(n.cond);
                     for (auto& c : n.then_body) CItem(c);
                     for (auto& c : n.else_body) CItem(c);
                   },
                   [&](UniqueConstraintItem& n) { CExprVec(n.targets); },
                   [&](ForeachConstraintItem& n) {
                     CHops(n.outer_hops);
                     for (auto& c : n.body) CItem(c);
                   },
               },
               it.node);
  }
  void CBlock(ConstraintBlockIR& blk) {
    Loc(blk.loc);
    for (ConstraintItem& it : blk.items) CItem(it);
  }
  void Sens(Sensitivity& s) {
    Sig(s.signal);
    OptU32(s.clocking_block_id, [&](uint32_t& v) { Clk(v); });
    ShE(s.iff_expr);
  }
  void TCond(std::optional<TimingConditionIR>& cond) const noexcept {
    if (!cond.has_value()) return;
    for (TimingCondTerm& t : cond->terms) Sig(t.sig, false);
  }
  void BitRef(SignalBitRef& ref) const noexcept { Sig(ref.signal, false); Net(ref.net); }

  void WalkLval(IrLvalue& lv) {
    Cls(lv.class_id);
    OptU32(lv.covergroup_id, [&](uint32_t& v) { Cg(v); });
    OptU32(lv.enum_id, [&](uint32_t& v) { Enm(v); });
    std::visit(Overloaded{
                   [&](SignalLval& t) {
                     Sig(t.signal);
                     Slice(t.slice.get());
                     if (t.clocking != nullptr) {
                       Skew(t.clocking->skew);
                       if (t.clocking->block_id.has_value()) Clk(*t.clocking->block_id);
                       NetDrv(t.clocking->net_id, t.clocking->net_driver);
                     }
                   },
                   [&](std::unique_ptr<ArrayLval>& t) {
                     if (!t) return;
                     Arr(t->array); EV(t->indices); Slice(t->slice.get());
                   },
                   [&](LocalLval& t) { Slice(t.slice.get()); },
                   [&](ConcatLval& t) { for (IrLvalue& p : t.parts) WalkLval(p); },
                   [&](std::unique_ptr<HvlIndexLval>& t) {
                     if (!t) return;
                     Sig(t->handle_sig); E(t->handle_expr, t->key_expr); Slice(t->slice.get());
                   },
                   [&](std::unique_ptr<ObjFieldLval>& t) {
                     if (!t) return;
                     Skew(t->clocking_skew); E(t->obj_expr); Slice(t->slice.get());
                   },
                   [&](ArrayRefLval& t) { Arr(t.array); },
                   [&](std::unique_ptr<StreamLval>& t) {
                     if (!t) return;
                     E(t->slice_size_expr);
                     for (StreamLvalItem& it : t->items) {
                       if (it.lval != nullptr) WalkLval(*it.lval);
                       Arr(it.fixed_array);
                     }
                   },
               },
               lv.target);
  }

  void WalkRand(RandomizeIrExpr* n) {
    if (n == nullptr) return;
    E(n->receiver);
    for (IrLvalue& lv : n->std_targets) WalkLval(lv);
    for (RandFieldDecl& fd : n->std_target_decls) Loc(fd.loc);
    if (n->inline_constraint.has_value()) CBlock(*n->inline_constraint);
    for (auto& [k, e] : n->captured_state) { (void)k; E(e); }
  }

  void WalkExpr(IrExpr* expr) {
    if (expr == nullptr) return;
    Loc(expr->loc);
    if (Remap() && expr->format_print != nullptr) {
      OptEnm(expr->format_print->enum_id);
      Arr(expr->format_print->array_id);
      OptEnm(expr->format_print->elem_enum_id);
      PrintFields(expr->format_print->members);
    }
    std::visit(Overloaded{
                   [&](SignalReadExpr& n) { Sig(n.signal); },
                   [&](ArrayReadExpr& n) { Arr(n.array); EV(n.indices); },
                   [&](UnaryIrExpr& n) {
                     E(n.operand);
                     if (n.incdec_lval != nullptr) WalkLval(*n.incdec_lval);
                   },
                   [&](BinaryIrExpr& n) { E(n.lhs, n.rhs); },
                   [&](TernaryIrExpr& n) { E(n.cond, n.then_expr, n.else_expr); },
                   [&](ConcatIrExpr& n) { EV(n.parts); },
                   [&](ReplicateIrExpr& n) { E(n.dyn_count); EV(n.parts); },
                   [&](SliceIrExpr& n) { E(n.base, n.lsb_expr); },
                   [&](CastIrExpr& n) { E(n.operand); },
                   [&](SysFuncIrExpr& n) {
                     EV(n.args); OLV(n.arg_lvals); Arr(n.array_target); Sig(n.clock_sig);
                     if (Remap() && n.kind == SysFuncKind::kSeqTriggered && !n.args.empty() &&
                         n.args[0] != nullptr) {
                       if (auto* c = std::get_if<ConstExpr>(&n.args[0]->node)) {
                         if (const auto mid = c->value.ToU64(); mid.has_value()) {
                           c->value = Logic4::FromU64(
                               c->value.Width(), *mid + reloc->assertion_offset, c->value.IsSigned());
                         }
                       }
                     }
                   },
                   [&](FuncCallIrExpr& n) { Sub(n.subprogram_id); EV(n.args); OLV(n.arg_lvals); },
                   [&](std::unique_ptr<HvlNewIrExpr>& n) {
                     if (!n) return;
                     Cls(n->class_id); OptCg(n->covergroup_id); E(n->size_or_bound); EV(n->args);
                   },
                   [&](std::unique_ptr<HvlMethodCallIrExpr>& n) {
                     if (!n) return;
                     E(n->receiver); EV(n->args); OLV(n->arg_lvals); OptSub(n->static_subprogram_id);
                   },
                   [&](HvlIndexReadIrExpr& n) { Sig(n.handle_sig); E(n.handle_expr, n.key_expr); },
                   [&](ObjFieldReadIrExpr& n) { Skew(n.input_skew); E(n.obj_expr); },
                   [&](ScopeHandleIrExpr& n) { Scope(n.interface_scope); },
                   [&](ScopeArrayIndexIrExpr& n) { Scopes(n.elem_scopes); E(n.index_expr); },
                   [&](std::unique_ptr<RandomizeIrExpr>& n) { WalkRand(n.get()); },
                   [&](CrvModeIrExpr& n) { E(n.obj_expr); },
                   [&](StreamIrExpr& n) {
                     E(n.slice_size_expr);
                     for (StreamIrItem& it : n.items) { E(it.expr); Arr(it.fixed_array); }
                   },
                   [&](ArrayMethodIrExpr& n) { Arr(n.fixed_array); E(n.collection_expr, n.with_expr); },
                   [&](std::unique_ptr<CollectionLitIrExpr>& n) { if (n) EV(n->elems); },
                   [&](InsideIrExpr& n) {
                     E(n.value);
                     for (InsideIrRange& r : n.ranges) E(r.low, r.high);
                   },
                   [&](AssignmentIrExpr& n) {
                     if (n.lhs != nullptr) WalkLval(*n.lhs);
                     E(n.rhs);
                   },
                   [](ConstExpr&) {}, [](StringConstExpr&) {}, [](LocalReadExpr&) {},
                   [](ThisIrExpr&) {}, [](NullIrExpr&) {}, [](DollarIrExpr&) {},
                   [](CovTypeQueryIrExpr&) {},
               },
               expr->node);
  }

  void WalkStmt(IrStmt* stmt) {
    if (stmt == nullptr) return;
    Loc(stmt->loc);
    std::visit(Overloaded{
                   [&](BlockIrStmt& s) { SV(s.stmts); },
                   [&](AssignIrStmt& s) {
                     WalkLval(s.lhs); E(s.rhs);
                     if (s.intra != nullptr) {
                       E(s.intra->delay, s.intra->cycle_delay); Sig(s.intra->cycle_clk);
                     }
                   },
                   [&](ForceReleaseIrStmt& s) {
                     Sig(s.signal); Slice(s.slice.get()); E(s.rhs); Sigs(s.rhs_reads, true);
                   },
                   [&](IfIrStmt& s) { E(s.cond); S(s.then_branch, s.else_branch); },
                   [&](CaseIrStmt& s) {
                     E(s.selector);
                     for (CaseIrItem& it : s.items) { EV(it.patterns); S(it.body); }
                   },
                   [&](ForIrStmt& s) { SV(s.init); E(s.cond); SV(s.step); S(s.body); },
                   [&](WhileIrStmt& s) { E(s.cond); S(s.body); },
                   [&](RepeatIrStmt& s) { E(s.count); S(s.body); },
                   [&](ForeverIrStmt& s) { S(s.body); },
                   [&](DelayIrStmt& s) { E(s.delay); S(s.body); },
                   [&](EventWaitIrStmt& s) {
                     for (Sensitivity& ev : s.events) Sens(ev);
                     for (ArrayId& a : s.array_events) Arr(a);
                     for (DynamicSensitivity& dev : s.dynamic_events) {
                       E(dev.target_expr); ShE(dev.iff_expr);
                     }
                     if (s.sequence_monitor.has_value()) Asrt(*s.sequence_monitor);
                     S(s.body);
                   },
                   [&](WaitCondIrStmt& s) { E(s.cond); S(s.body); },
                   [&](TaskCallIrStmt& s) { Sub(s.subprogram_id); EV(s.args); OLV(s.arg_lvals); },
                   [&](ReturnIrStmt& s) { E(s.value); },
                   [&](DisplayIrStmt& s) { EV(s.args); },
                   [&](ReadMemIrStmt& s) { Arr(s.array); E(s.filename_expr, s.start_expr, s.finish_expr); },
                   [&](FinishIrStmt& s) { E(s.diag_level); },
                   [&](std::unique_ptr<AssertIrStmt>& s) {
                     if (!s) return;
                     Scope(s->scope); E(s->cond); S(s->pass_stmt, s->fail_stmt);
                   },
                   [&](AssertControlIrStmt& s) {
                     E(s.control_type, s.assertion_type, s.directive_type, s.levels);
                     Paths(s.target_paths);
                   },
                   [&](ExpectIrStmt& s) { Asrt(s.assertion_id); Scope(s.scope); S(s.pass_stmt, s.fail_stmt); },
                   [&](ForkIrStmt& s) { SV(s.branches); },
                   [&](std::unique_ptr<CastIrStmt>& s) {
                     if (!s) return;
                     WalkLval(s->dest); E(s->src);
                   },
                   [&](FileIoIrStmt& s) { E(s.fd_expr); Arr(s.array_target); EV(s.args); OLV(s.arg_lvals); },
                   [&](TriggerEventIrStmt& s) { Sig(s.event_sig); E(s.event_expr, s.delay); },
                   [&](WaitEventHandleIrStmt& s) { Sig(s.event_sig); S(s.body); },
                   [&](WaitOrderIrStmt& s) { EV(s.events); S(s.pass_stmt, s.fail_stmt); },
                   [&](std::unique_ptr<HvlMethodCallIrStmt>& s) {
                     if (!s) return;
                     E(s->receiver);
                     if (s->receiver_lval.has_value()) WalkLval(*s->receiver_lval);
                     EV(s->args); OLV(s->arg_lvals); OptSub(s->static_subprogram_id);
                   },
                   [&](CycleDelayIrStmt& s) {
                     E(s.cycles); Sig(s.clock_sig);
                     OptU32(s.clocking_block_id, [&](uint32_t& v) { Clk(v); });
                     S(s.body);
                   },
                   [&](RandomizeIrStmt& s) { WalkRand(s.expr.get()); },
                   [&](CrvModeIrStmt& s) { E(s.obj_expr, s.value_expr); },
                   [&](CovDbIrStmt& s) { E(s.path_expr); },
                   [&](ArrayMethodIrStmt& s) { Arr(s.fixed_array); E(s.collection_expr, s.with_expr); },
                   [&](TimeSysTaskIrStmt& s) { Scope(s.target_scope); EV(s.args); },
                   [&](DumpControlIrStmt& s) {
                     E(s.path_or_stream_expr, s.level_or_limit_or_id_expr, s.label_or_status_expr);
                     Paths(s.target_paths);
                   },
                   [&](HdlXmrOpIrStmt& s) { E(s.arg0, s.arg1); Scope(s.caller_scope); },
                   [](NopStmt&) {}, [](BreakIrStmt&) {}, [](ContinueIrStmt&) {},
                   [](WaitForkIrStmt&) {}, [](DisableForkIrStmt&) {}, [](DisableBlockIrStmt&) {},
               },
               stmt->node);
  }

  void SvaSeq(SvaSeqNode* n) {
    if (n == nullptr) return;
    E(n->expr); SvaSeq(n->lhs.get()); SvaSeq(n->rhs.get()); Sig(n->clock.sig);
    for (SvaLocalAssignIr& m : n->match_items) { E(m.rhs); S(m.call_stmt); }
  }

  void SvaProp(SvaPropNode* n) {
    if (n == nullptr) return;
    SvaSeq(n->seq.get()); E(n->cond); SvaProp(n->lhs.get()); SvaProp(n->rhs.get()); Sig(n->clock.sig);
  }

  void WalkAllTrees(SimDesign& design) {
    for (SimClockingBlock& cb : design.clockings) ShE(cb.iff_expr);
    for (ProcessTemplate& t : design.process_templates) { S(t.body); E(t.cont_rhs); }
    for (SimProcess& p : design.processes) {
      for (Sensitivity& ev : p.sensitivity) Sens(ev);
      S(p.body); E(p.cont_rhs);
      if (p.gate_spec.has_value()) {
        E(p.gate_spec->data_expr, p.gate_spec->ctrl_expr);
        EV(p.gate_spec->extra_inputs);
        if (p.gate_spec->direct_target.has_value()) WalkLval(*p.gate_spec->direct_target);
      }
    }
    for (SimSubprogram& sub : design.subprograms) SV(sub.body);
    for (SimCovergroup& cg : design.covergroups) {
      for (Sensitivity& ev : cg.event_sensitivity) Sens(ev);
      for (SimCoverpointRuntime& cp : cg.runtime_coverpoints) {
        E(cp.expr, cp.iff_expr); EV(cp.bin_iff_exprs);
      }
      for (SimCrossRuntime& cr : cg.runtime_crosses) { E(cr.iff_expr); EV(cr.bin_iff_exprs); }
    }
    for (SimConcurrentAssert& a : design.assertions) {
      E(a.disable_iff);
      for (SimSvaSeqStep& st : a.antecedent) E(st.expr);
      for (SimSvaSeqStep& st : a.consequent) E(st.expr);
      SvaProp(a.root_prop.get()); SvaSeq(a.event_sequence.get()); S(a.pass_stmt, a.fail_stmt);
    }
  }
};

}  // namespace

void StampMissingTimescales(SimDesign& design) {
  for (SimScope& sc : design.scopes) {
    if (!sc.has_timescale) { sc.timescale = design.timescale; sc.has_timescale = true; }
  }
  for (SimSubprogram& sub : design.subprograms) {
    if (!sub.has_timescale) { sub.timescale = design.timescale; sub.has_timescale = true; }
  }
}

Status RescaleDesignTimescale(SimDesign& design, int32_t target_precision_exp) {
  if (target_precision_exp == design.timescale.precision_exp) return OkStatus();
  if (target_precision_exp > design.timescale.precision_exp) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("cannot coarsen design timescale precision from 10^{} to 10^{}",
                    design.timescale.precision_exp, target_precision_exp)));
  }
  const int64_t diff64 = static_cast<int64_t>(design.timescale.precision_exp) -
                         static_cast<int64_t>(target_precision_exp);
  if (diff64 > 18) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("timescale precision shift 10^{} exceeds uint64 scaling bound (18)", diff64)));
  }
  uint64_t int_factor = 1u;
  double dbl_factor = 1.0;
  for (int64_t i = 0; i < diff64; ++i) {
    int_factor *= 10u;
    dbl_factor *= 10.0;
  }
  design.timescale.precision_exp = target_precision_exp;
  if (design.timescale.unit_exp < target_precision_exp) {
    design.timescale.unit_exp = target_precision_exp;
  }
  for (SimClockingBlock& cb : design.clockings) {
    cb.input_skew = SatMulU64(cb.input_skew, int_factor);
    cb.output_skew = SatMulU64(cb.output_skew, int_factor);
    for (auto& [k, v] : cb.input_skews) { (void)k; v = SatMulU64(v, int_factor); }
    for (auto& [k, v] : cb.output_skews) { (void)k; v = SatMulU64(v, int_factor); }
  }
  IrMutator mut{.reloc = nullptr, .skew_factor = int_factor};
  mut.WalkAllTrees(design);
  for (UdpInstanceIR& u : design.gls.udp_instances) u.unit_to_precision_scale *= dbl_factor;
  for (SpecifyPathIR& sp : design.gls.specify_paths) sp.unit_to_precision_scale *= dbl_factor;
  for (TimingCheckIR& tc : design.gls.timing_checks) tc.unit_to_precision_scale *= dbl_factor;
  for (SwitchPrimitiveIR& sw : design.gate_switch.switches) sw.unit_to_precision_scale *= dbl_factor;
  for (NetStrengthDelayIR& nm : design.gate_switch.net_meta) nm.unit_to_precision_scale *= dbl_factor;
  for (DriverStrengthDelayIR& dm : design.gate_switch.driver_meta) {
    dm.unit_to_precision_scale *= dbl_factor;
  }
  return OkStatus();
}

void RemapSimDesignIds(SimDesign& design, const IdRelocationTable& reloc) {
  IrMutator m{.reloc = &reloc, .skew_factor = 1u};
  for (SourceFileInfo& f : design.files) f.id = m.MapFile(f.id);
  for (SimScope& sc : design.scopes) {
    m.Scope(sc.id); m.Scope(sc.parent); m.Path(sc.full_path);
    m.Scopes(sc.children); m.Sigs(sc.signals); m.Arrs(sc.arrays);
    m.Sigs(sc.template_sig_table); m.Arrs(sc.template_arr_table);
    for (uint32_t& aidx : sc.signal_aliases) aidx += reloc.alias_offset;
    for (auto& [k, sub_id] : sc.subprograms) { (void)k; m.Sub(sub_id); }
  }
  for (SimSignal& s : design.signals) {
    m.Sig(s.id, false); m.Scope(s.scope); m.Path(s.full_path);
    m.Cls(s.class_id); m.OptCg(s.covergroup_id); m.OptEnm(s.enum_id);
    m.Cls(s.hvl_key_class_id); m.OptEnm(s.hvl_key_enum_id);
    m.Net(s.backing_net); m.Loc(s.loc);
  }
  if (!design.signal_packed_dims.empty()) {
    std::unordered_map<uint32_t, std::vector<std::pair<int32_t, int32_t>>> next;
    next.reserve(design.signal_packed_dims.size());
    for (auto& [sid_raw, dims] : design.signal_packed_dims) {
      SignalId sid(sid_raw); m.Sig(sid, false);
      next.emplace(sid.raw, std::move(dims));
    }
    design.signal_packed_dims = std::move(next);
  }
  if (!design.signal_unpacked_dims.empty()) {
    std::unordered_map<uint32_t, std::vector<ClassFieldDim>> next;
    next.reserve(design.signal_unpacked_dims.size());
    for (auto& [sid_raw, dims] : design.signal_unpacked_dims) {
      m.FieldDims(dims);
      SignalId sid(sid_raw); m.Sig(sid, false);
      next.emplace(sid.raw, std::move(dims));
    }
    design.signal_unpacked_dims = std::move(next);
  }
  for (SimSignalAlias& al : design.signal_aliases) {
    m.Scope(al.scope); m.Path(al.full_path); m.Sig(al.target, false);
  }
  for (SimArray& a : design.arrays) {
    m.Arr(a.id, false); m.Scope(a.scope); m.Path(a.full_path); m.Loc(a.loc);
  }
  for (SimNet& net : design.nets) {
    const NetId old_net = net.id;
    m.Net(net.id); m.Sig(net.signal, false); m.OptSub(net.resolution_fn);
    uint32_t drv_off = 0u;
    if (old_net.IsValid()) {
      if (const auto it = reloc.net_driver_overrides.find(old_net.raw);
          it != reloc.net_driver_overrides.end()) {
        drv_off = it->second.second.raw;
      }
    }
    for (NetDriverSlot& drv : net.drivers) {
      if (drv.id.IsValid()) drv.id = DriverId(drv.id.raw + drv_off);
      m.Loc(drv.loc);
    }
  }
  for (SimEnumDef& e : design.enums) m.Enm(e.id);
  for (SimClassDef& c : design.classes) {
    m.Cls(c.id); m.Cls(c.base_class);
    for (ClassId& ic : c.implemented_interfaces) m.Cls(ic);
    for (ClassFieldMeta& f : c.fields) {
      m.Cls(f.class_id); m.OptEnm(f.enum_id); m.OptCg(f.covergroup_id);
      m.Cls(f.hvl_key_class_id); m.OptEnm(f.hvl_key_enum_id);
      m.Cls(f.owner_class); m.FieldDims(f.unpacked_dims);
    }
    for (auto& [k, sid] : c.static_fields) { (void)k; m.Sig(sid, false); }
    for (auto& [k, acc] : c.static_field_access) { (void)k; m.Cls(acc.owner_class); }
    for (auto& [k, sid] : c.static_methods) { (void)k; m.Sub(sid); }
    for (auto& [k, acc] : c.static_method_access) { (void)k; m.Cls(acc.owner_class); }
    for (auto& [k, sid] : c.vtable) { (void)k; m.Sub(sid); }
    for (auto& [k, acc] : c.method_access) { (void)k; m.Cls(acc.owner_class); }
    m.OptSub(c.constructor_id);
  }
  for (auto& [k, cid] : design.class_by_name) { (void)k; m.Cls(cid); }
  for (ConstraintClassIR& cc : design.constraint_classes) {
    m.Cls(cc.class_id);
    for (RandFieldDecl& fd : cc.fields) m.Loc(fd.loc);
    for (ConstraintBlockIR& blk : cc.constraints) m.CBlock(blk);
  }
  for (SimCovergroup& cg : design.covergroups) {
    m.Cg(cg.id); m.Scope(cg.owner_scope); m.Cls(cg.owner_class); m.Loc(cg.spec.loc);
    for (CoverpointIR& cp : cg.spec.coverpoints) {
      m.Loc(cp.loc); for (BinSpecIR& b : cp.bins) m.Loc(b.loc);
    }
    for (CrossIR& cr : cg.spec.crosses) {
      m.Loc(cr.loc); for (CrossBinSpecIR& b : cr.bins) m.Loc(b.loc);
    }
    m.Locals(cg.sample_arg_slots);
  }
  for (auto& [k, id] : design.covergroup_by_name) { (void)k; m.Cg(id); }
  for (SimClockingBlock& cb : design.clockings) {
    m.Scope(cb.owner_scope); m.Sig(cb.clock_sig, false);
    for (auto& [k, sid] : cb.signals) { (void)k; m.Sig(sid, false); }
    for (auto& [k, aid] : cb.arrays) { (void)k; m.Arr(aid, false); }
    for (auto& [k, nd] : cb.output_net_drivers) { (void)k; m.NetDrv(nd.first, nd.second); }
  }
  for (SimSubprogram& sub : design.subprograms) {
    m.Sub(sub.id); m.Path(sub.full_path); m.Scope(sub.dpi_scope); m.Scope(sub.owner_scope);
    m.Locals(sub.locals); m.Loc(sub.loc);
  }
  for (SimDpiExport& ex : design.dpi_exports) { m.Sub(ex.subprogram_id); m.Scope(ex.scope); }
  for (SimConcurrentAssert& a : design.assertions) {
    m.Asrt(a.id); m.Path(a.hier_scope_path); m.Scope(a.scope); m.Sig(a.clock_sig, false);
    for (SvaClockEvent& ce : a.extra_clocks) m.Sig(ce.sig, false);
    m.Sigs(a.disable_signals); m.Sigs(a.async_abort_signals); m.Locals(a.local_vars); m.Loc(a.loc);
  }
  for (ProcessTemplate& t : design.process_templates) {
    m.Tmpl(t.id); m.Locals(t.locals); m.Loc(t.loc);
  }
  for (SimProcess& p : design.processes) {
    m.Proc(p.id); m.Scope(p.scope); m.Tmpl(p.template_id); m.Locals(p.locals);
    if (p.cont_net_target.has_value()) m.NetDrv(p.cont_net_target->net, p.cont_net_target->driver);
    if (p.gate_spec.has_value() && p.gate_spec->net_target.has_value()) {
      m.NetDrv(p.gate_spec->net_target->net, p.gate_spec->net_target->driver);
    }
    m.Sigs(p.read_signals); m.Arrs(p.read_arrays); m.Sigs(p.write_signals); m.Loc(p.loc);
  }

  m.WalkAllTrees(design);

  for (auto& [k, idx] : design.gls.udp_def_by_name) { (void)k; m.Udp(idx); }
  for (UdpInstanceIR& u : design.gls.udp_instances) {
    m.Udp(u.udp_def_idx); m.Scope(u.parent_scope); m.Scope(u.udp_scope);
    m.Sig(u.output_sig, false); m.NetDrv(u.output_net, u.output_driver);
    m.Sigs(u.input_sigs); m.Path(u.inst_path);
  }
  for (SpecifyPathIR& sp : design.gls.specify_paths) {
    m.Scope(sp.scope); m.Path(sp.scope_path);
    m.Sig(sp.src_sig, false); m.Sig(sp.dst_sig, false); m.TCond(sp.cond);
  }
  for (TimingCheckIR& tc : design.gls.timing_checks) {
    m.Scope(tc.scope); m.Path(tc.scope_path);
    m.Sig(tc.ref_sig, false); m.Sig(tc.data_sig, false); m.Sig(tc.notifier_sig, false);
    m.Sig(tc.delayed_ref_sig, false); m.Sig(tc.delayed_data_sig, false);
    m.TCond(tc.ref_cond); m.TCond(tc.data_cond);
    m.TCond(tc.timestamp_cond); m.TCond(tc.timecheck_cond);
  }
  GateSwitchIR& gs = design.gate_switch;
  for (SwitchPrimitiveIR& sw : gs.switches) {
    m.Scope(sw.scope); m.Sig(sw.term_a.signal, false);
    if (sw.out_driver.IsValid()) {
      m.NetDrv(sw.term_a.net, sw.out_driver);
    } else {
      m.Net(sw.term_a.net);
    }
    m.BitRef(sw.term_b);
    if (sw.ctrl_n.has_value()) m.BitRef(*sw.ctrl_n);
    if (sw.ctrl_p.has_value()) m.BitRef(*sw.ctrl_p);
    m.Loc(sw.loc);
  }
  for (PullPrimitiveIR& pl : gs.pulls) {
    m.Scope(pl.scope); m.Sig(pl.target.signal, false); m.NetDrv(pl.target.net, pl.driver);
    m.Loc(pl.loc);
  }
  for (NetAliasIR& al : gs.aliases) {
    m.Scope(al.scope); for (SignalBitRef& ref : al.members) m.BitRef(ref); m.Loc(al.loc);
  }
  for (ArrayElemNetBridgeIR& br : gs.array_bridges) {
    m.Arr(br.array, false); m.Sig(br.proxy_signal, false); m.NetDrv(br.proxy_net, br.array_driver);
  }
  gs.net_meta_by_net.clear();
  for (size_t i = 0; i < gs.net_meta.size(); ++i) {
    m.Net(gs.net_meta[i].net); m.Sig(gs.net_meta[i].signal, false);
    if (gs.net_meta[i].net.IsValid()) gs.net_meta_by_net[gs.net_meta[i].net.raw] = i;
  }
  gs.driver_meta_by_key.clear();
  gs.driver_meta_by_proc.clear();
  for (size_t i = 0; i < gs.driver_meta.size(); ++i) {
    DriverStrengthDelayIR& dm = gs.driver_meta[i];
    m.NetDrv(dm.net, dm.driver); m.Sig(dm.direct_signal, false); m.Proc(dm.proc); m.Scope(dm.scope);
    if (dm.net.IsValid() && dm.driver.IsValid()) {
      gs.driver_meta_by_key[GateSwitchIR::MakeDriverKey(dm.net, dm.driver)] = i;
    }
    if (dm.proc.IsValid()) gs.driver_meta_by_proc[dm.proc.raw] = i;
  }
}

}  // namespace svpp::ir
