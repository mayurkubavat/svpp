/// @file partition_fastpath.cpp
/// @brief Force-target scanning and 2-state <=32-bit, 4-state narrow <=64-bit, and
///        4-state wide <=256-bit fast-path cone eligibility checks consumed by `BuildPartitionPlan`.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <variant>

#include "partition_internal.hpp"

namespace svpp::ir::detail {

namespace {

struct FastCheckCtx {
  const SimDesign& design;
  const std::vector<bool>& forced_sigs;
  const std::vector<LocalSlotMeta>& locals;
  std::span<const SignalId> sig_map;
};

template <bool TwoState32, uint32_t kMaxW = TwoState32 ? 32u : 64u>
bool IsNarrowSignal(const FastCheckCtx& fc, SignalId sig, bool for_write = false) noexcept {
  sig = ResolveTemplateSignal(sig, fc.sig_map);
  if (!sig.IsValid() || sig.Index() >= fc.design.signals.size()) {
    return false;
  }
  if (sig.Index() < fc.forced_sigs.size() && fc.forced_sigs[sig.Index()]) {
    return false;
  }
  const SimSignal& s = fc.design.signals[sig.Index()];
  if (s.hvl_kind != HvlKind::kNone || !s.embedded_handle_offsets.empty() || s.is_real ||
      s.width == 0u || s.width > kMaxW) {
    return false;
  }
  if constexpr (TwoState32) {
    if (s.four_state) {
      return false;
    }
  }
  return !(for_write && s.backing_net.IsValid());
}

template <uint32_t kMaxW>
bool IsFourStateContNetTarget(const SimDesign& design, const std::vector<bool>& forced_sigs,
                              const NetDriverTarget& nt) noexcept {
  if (!nt.net.IsValid() || nt.net.Index() >= design.nets.size() || nt.width == 0u ||
      nt.width > kMaxW) {
    return false;
  }
  const SimNet& net = design.nets[nt.net.Index()];
  if (net.is_real || !net.signal.IsValid() || net.signal.Index() >= design.signals.size()) {
    return false;
  }
  if (net.signal.Index() < forced_sigs.size() && forced_sigs[net.signal.Index()]) {
    return false;
  }
  const SimSignal& s = design.signals[net.signal.Index()];
  return s.hvl_kind == HvlKind::kNone && !s.is_real;
}

/// Returns static self-determined bit width in `[1, kMaxW]` if @p expr qualifies, else `0`.
template <bool TwoState32, uint32_t kMaxW = TwoState32 ? 32u : 64u>
uint32_t IsNarrowExpr(const FastCheckCtx& fc, const IrExpr& expr) noexcept {
  if (expr.cached_width > kMaxW) {
    return 0u;
  }
  return std::visit(
      [&](const auto& node) -> uint32_t {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          if (node.is_real) {
            return 0u;
          }
          if constexpr (TwoState32) {
            if (node.is_unsized_fill || !node.value.IsKnown()) {
              return 0u;
            }
          } else if (node.is_unsized_fill) {
            return (node.value.Width() >= 1u && node.value.Width() <= kMaxW) ? 1u : 0u;
          }
          const uint32_t w = node.value.Width();
          return (w >= 1u && w <= kMaxW) ? w : 0u;
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          const SignalId rs = ResolveTemplateSignal(node.signal, fc.sig_map);
          return IsNarrowSignal<TwoState32, kMaxW>(fc, rs) ? fc.design.signals[rs.Index()].width
                                                           : 0u;
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          if (node.width == 0u || node.width > kMaxW) {
            return 0u;
          }
          if constexpr (TwoState32) {
            if (node.four_state) {
              return 0u;
            }
          }
          if (node.slot < fc.locals.size()) {
            const uint32_t lw = fc.locals[node.slot].width;
            return (lw >= 1u && lw <= kMaxW) ? lw : 0u;
          }
          return node.width;
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.op == IrUnaryOp::kPostInc || node.op == IrUnaryOp::kPreInc ||
              node.op == IrUnaryOp::kPostDec || node.op == IrUnaryOp::kPreDec ||
              node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = IsNarrowExpr<TwoState32, kMaxW>(fc, *node.operand);
          if (ow == 0u) {
            return 0u;
          }
          return (node.op == IrUnaryOp::kPlus || node.op == IrUnaryOp::kMinus ||
                  node.op == IrUnaryOp::kBitNot)
                     ? ow
                     : 1u;
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          if (node.op == IrBinaryOp::kDiv || node.op == IrBinaryOp::kMod ||
              node.op == IrBinaryOp::kPow || node.lhs == nullptr || node.rhs == nullptr) {
            return 0u;
          }
          if constexpr (TwoState32) {
            if (node.op == IrBinaryOp::kWildEq || node.op == IrBinaryOp::kWildNeq ||
                node.op == IrBinaryOp::kImplies || node.op == IrBinaryOp::kIff) {
              return 0u;
            }
          }
          const uint32_t lw = IsNarrowExpr<TwoState32, kMaxW>(fc, *node.lhs);
          const uint32_t rw = IsNarrowExpr<TwoState32, kMaxW>(fc, *node.rhs);
          if (lw == 0u || rw == 0u) {
            return 0u;
          }
          switch (node.op) {
            case IrBinaryOp::kLogAnd:
            case IrBinaryOp::kLogOr:
            case IrBinaryOp::kImplies:
            case IrBinaryOp::kIff:
            case IrBinaryOp::kEq:
            case IrBinaryOp::kNeq:
            case IrBinaryOp::kCaseEq:
            case IrBinaryOp::kCaseNeq:
            case IrBinaryOp::kWildEq:
            case IrBinaryOp::kWildNeq:
            case IrBinaryOp::kLt:
            case IrBinaryOp::kLe:
            case IrBinaryOp::kGt:
            case IrBinaryOp::kGe:
              return 1u;
            case IrBinaryOp::kShl:
            case IrBinaryOp::kShr:
            case IrBinaryOp::kAShl:
            case IrBinaryOp::kAShr:
              return lw;
            default:
              return std::max(lw, rw);
          }
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) {
            return 0u;
          }
          const uint32_t cw = IsNarrowExpr<TwoState32, kMaxW>(fc, *node.cond);
          const uint32_t tw = IsNarrowExpr<TwoState32, kMaxW>(fc, *node.then_expr);
          const uint32_t ew = IsNarrowExpr<TwoState32, kMaxW>(fc, *node.else_expr);
          return (cw > 0u && tw > 0u && ew > 0u) ? std::max(tw, ew) : 0u;
        } else if constexpr (!TwoState32 && std::is_same_v<T, SliceIrExpr>) {
          if (node.tag_check != nullptr || node.is_real || node.is_string ||
              node.hvl_kind != HvlKind::kNone || node.width == 0u || node.width > kMaxW ||
              node.base == nullptr || IsNarrowExpr<false, kMaxW>(fc, *node.base) == 0u) {
            return 0u;
          }
          if (node.lsb_expr != nullptr && IsNarrowExpr<false, kMaxW>(fc, *node.lsb_expr) == 0u) {
            return 0u;
          }
          return node.width;
        } else if constexpr (!TwoState32 && std::is_same_v<T, ConcatIrExpr>) {
          if (node.parts.empty()) {
            return 0u;
          }
          uint32_t sum = 0u;
          for (const IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              return 0u;
            }
            if (const auto* rep = std::get_if<ReplicateIrExpr>(&p->node);
                rep != nullptr && rep->count == 0u) {
              return 0u;
            }
            const uint32_t pw = IsNarrowExpr<false, kMaxW>(fc, *p);
            if (pw == 0u || pw > kMaxW - sum) {
              return 0u;
            }
            sum += pw;
          }
          return (sum >= 1u && sum <= kMaxW) ? sum : 0u;
        } else if constexpr (!TwoState32 && std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr || node.count == 0u || node.count > kMaxW ||
              node.parts.empty()) {
            return 0u;
          }
          uint32_t unit_w = 0u;
          const uint32_t max_unit = kMaxW / node.count;
          for (const IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              return 0u;
            }
            const uint32_t pw = IsNarrowExpr<false, kMaxW>(fc, *p);
            if (pw == 0u || pw > max_unit - unit_w) {
              return 0u;
            }
            unit_w += pw;
          }
          const uint32_t total = unit_w * node.count;
          return (total >= 1u && total <= kMaxW) ? total : 0u;
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > kMaxW || node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = IsNarrowExpr<TwoState32, kMaxW>(fc, *node.operand);
          return (ow == 0u) ? 0u : ((node.target_width > 0u) ? node.target_width : ow);
        } else {
          return 0u;
        }
      },
      expr.node);
}

template <uint32_t kMaxW>
bool IsStaticBitSlice(const BitSliceTarget& slice) noexcept {
  if constexpr (kMaxW == 64u) {
    return IsStaticNarrowBitSlice(slice);
  }
  size_t depth = 0u;
  for (const BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (++depth > 64u || cur->lsb_expr != nullptr || cur->width == 0u || cur->width > kMaxW) {
      return false;
    }
  }
  return depth > 0u;
}

template <uint32_t kMaxW>
bool IsNarrowSliceTarget4s(const FastCheckCtx& fc, const BitSliceTarget& slice) noexcept {
  if (IsStaticBitSlice<kMaxW>(slice)) {
    return true;
  }
  return slice.parent == nullptr && slice.lsb_expr != nullptr && slice.width >= 1u &&
         slice.width <= kMaxW && IsNarrowExpr<false, kMaxW>(fc, *slice.lsb_expr) > 0u;
}

template <bool TwoState32, uint32_t kMaxW = TwoState32 ? 32u : 64u>
bool IsNarrowLval(const FastCheckCtx& fc, const IrLvalue& lval) noexcept {
  if (lval.hvl_kind != HvlKind::kNone || lval.is_real || lval.width == 0u || lval.width > kMaxW) {
    return false;
  }
  if constexpr (TwoState32) {
    if (lval.four_state) {
      return false;
    }
  }
  if (const auto* sl = std::get_if<SignalLval>(&lval.target); sl != nullptr) {
    if (sl->ClockingSkew() != 0u || sl->ClockingBlockId().has_value() ||
        !IsNarrowSignal<TwoState32, kMaxW>(fc, sl->signal, /*for_write=*/true)) {
      return false;
    }
    if constexpr (TwoState32) {
      return !sl->slice.has_value();
    } else {
      return !sl->slice.has_value() || IsNarrowSliceTarget4s<kMaxW>(fc, *sl->slice);
    }
  }
  if (const auto* ll = std::get_if<LocalLval>(&lval.target); ll != nullptr) {
    if constexpr (TwoState32) {
      return !ll->four_state && !ll->slice.has_value() && ll->width >= 1u && ll->width <= kMaxW;
    } else {
      return ll->width >= 1u && ll->width <= kMaxW &&
             (!ll->slice.has_value() || IsNarrowSliceTarget4s<kMaxW>(fc, *ll->slice));
    }
  }
  if constexpr (!TwoState32) {
    if (const auto* cat = std::get_if<ConcatLval>(&lval.target); cat != nullptr) {
      if (cat->parts.empty()) {
        return false;
      }
      uint32_t sum = 0u;
      for (const IrLvalue& part : cat->parts) {
        if (!IsNarrowLval<false, kMaxW>(fc, part) || part.width > kMaxW - sum) {
          return false;
        }
        sum += part.width;
      }
      return sum == lval.width;
    }
  }
  return false;
}

template <bool TwoState32, uint32_t kMaxW = TwoState32 ? 32u : 64u>
bool IsNarrowStmt(const FastCheckCtx& fc, const IrStmt& stmt,
                  uint32_t loop_budget = kMaxNarrowForTripCount,
                  bool in_loop = false) noexcept {
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NopStmt>) {
          return true;
        } else if constexpr (!TwoState32 &&
                             (std::is_same_v<T, BreakIrStmt> ||
                              std::is_same_v<T, ContinueIrStmt>)) {
          return in_loop;
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            if (s != nullptr && !IsNarrowStmt<TwoState32, kMaxW>(fc, *s, loop_budget, in_loop)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          return !node.HasIntraTiming() && node.rhs != nullptr &&
                 IsNarrowLval<TwoState32, kMaxW>(fc, node.lhs) &&
                 IsNarrowExpr<TwoState32, kMaxW>(fc, *node.rhs) > 0u;
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          if (node.qualifier != IrBranchQualifier::kNone || node.cond == nullptr ||
              IsNarrowExpr<TwoState32, kMaxW>(fc, *node.cond) == 0u) {
            return false;
          }
          if (node.then_branch != nullptr &&
              !IsNarrowStmt<TwoState32, kMaxW>(fc, *node.then_branch, loop_budget, in_loop)) {
            return false;
          }
          if (node.else_branch != nullptr &&
              !IsNarrowStmt<TwoState32, kMaxW>(fc, *node.else_branch, loop_budget, in_loop)) {
            return false;
          }
          return true;
        } else if constexpr (!TwoState32 && std::is_same_v<T, CaseIrStmt>) {
          if (node.qualifier != IrBranchQualifier::kNone || node.kind == IrCaseKind::kCaseInside ||
              node.selector == nullptr || IsNarrowExpr<false, kMaxW>(fc, *node.selector) == 0u) {
            return false;
          }
          for (const CaseIrItem& item : node.items) {
            for (const IrExprPtr& pat : item.patterns) {
              if (pat == nullptr || IsNarrowExpr<false, kMaxW>(fc, *pat) == 0u) {
                return false;
              }
            }
            if (item.body != nullptr &&
                !IsNarrowStmt<false, kMaxW>(fc, *item.body, loop_budget, in_loop)) {
              return false;
            }
          }
          return true;
        } else if constexpr (!TwoState32 && std::is_same_v<T, ForIrStmt>) {
          const auto trips = TrySimulateBoundedFor(node, fc.locals.size(), loop_budget);
          if (!trips.has_value()) return false;
          const auto& ia = std::get<AssignIrStmt>(node.init[0]->node);
          const auto& sa = std::get<AssignIrStmt>(node.step[0]->node);
          if (IsNarrowExpr<false, kMaxW>(fc, *ia.rhs) == 0u ||
              IsNarrowExpr<false, kMaxW>(fc, *node.cond) == 0u ||
              IsNarrowExpr<false, kMaxW>(fc, *sa.rhs) == 0u) {
            return false;
          }
          const uint32_t child_budget = (*trips > 0u) ? (loop_budget / *trips) : 0u;
          return IsNarrowStmt<false, kMaxW>(fc, *node.body, child_budget, /*in_loop=*/true);
        } else {
          return false;
        }
      },
      stmt.node);
}

template <bool TwoState32, uint32_t kMaxW = TwoState32 ? 32u : 64u>
bool AllLocalsNarrow(const std::vector<LocalSlotMeta>& locals) noexcept {
  for (const LocalSlotMeta& lm : locals) {
    if (lm.hvl_kind != HvlKind::kNone || lm.is_real || lm.width == 0u || lm.width > kMaxW) {
      return false;
    }
    if constexpr (TwoState32) {
      if (lm.four_state) {
        return false;
      }
    }
  }
  return true;
}

template <bool TwoState32, uint32_t kMaxW>
bool IsConeEligible(const SimDesign& design, const PartitionPlan& plan, size_t proc_idx,
                    const FastCheckCtx& fc, const IrStmt* body, const IrExpr* cont_rhs) noexcept {
  const SimProcess& proc = design.processes[proc_idx];
  if (!AllLocalsNarrow<TwoState32, kMaxW>(fc.locals)) return false;
  if (plan.parallel_eligible[proc_idx] && proc.kind == SimProcessKind::kContinuousAssign) {
    if (proc.cont_net_target.has_value()) {
      if constexpr (TwoState32) return false;
      return cont_rhs != nullptr &&
             IsFourStateContNetTarget<kMaxW>(design, plan.signal_is_forced_target,
                                             *proc.cont_net_target) &&
             IsNarrowExpr<false, kMaxW>(fc, *cont_rhs) > 0u;
    }
    return body != nullptr && IsNarrowStmt<TwoState32, kMaxW>(fc, *body);
  }
  if (plan.parallel_comb_eligible[proc_idx] && body != nullptr) {
    return IsNarrowStmt<TwoState32, kMaxW>(fc, *body);
  }
  if ((plan.parallel_level_comb[proc_idx] || plan.parallel_ff_eligible[proc_idx]) &&
      body != nullptr) {
    if (const auto* ew = std::get_if<EventWaitIrStmt>(&body->node);
        ew != nullptr && ew->array_events.empty() && ew->body != nullptr) {
      return IsNarrowStmt<TwoState32, kMaxW>(fc, *ew->body);
    }
  }
  return false;
}

}  // namespace

void ClassifyProcessFastPath(const SimDesign& design, PartitionPlan& plan,
                             size_t proc_idx) noexcept {
  if (plan.four_state_wide256_cone_eligible.size() != design.processes.size()) {
    plan.four_state_wide256_cone_eligible.assign(design.processes.size(), false);
  }
  const SimProcess& proc = design.processes[proc_idx];
  const IrStmt* body = design.ProcessBody(proc);
  const IrExpr* cont_rhs = design.ProcessContRhs(proc);
  const FastCheckCtx fc{.design = design,
                        .forced_sigs = plan.signal_is_forced_target,
                        .locals = design.ProcessLocals(proc),
                        .sig_map = design.ProcessSigTable(proc)};

  // 1. 2-state <=32b fast path (per-signal force guard, no global kill).
  if (IsConeEligible<true, 32u>(design, plan, proc_idx, fc, body, cont_rhs)) {
    plan.two_state_cone_eligible[proc_idx] = true;
    return;
  }
  // 2. 4-state narrow <=64b fast path.
  if (IsConeEligible<false, 64u>(design, plan, proc_idx, fc, body, cont_rhs)) {
    plan.four_state_narrow_cone_eligible[proc_idx] = true;
    return;
  }
  // 3. 4-state wide 65..256b stack-resident fast path.
  plan.four_state_wide256_cone_eligible[proc_idx] =
      IsConeEligible<false, 256u>(design, plan, proc_idx, fc, body, cont_rhs);
}

void ScanStmtForceTargets(const IrStmt* stmt, std::vector<bool>& forced_sigs,
                          bool& any_force) noexcept {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ForceReleaseIrStmt>) {
          any_force = true;
          if (node.signal.IsValid() && node.signal.Index() < forced_sigs.size()) {
            forced_sigs[node.signal.Index()] = true;
          }
        } else if constexpr (std::is_same_v<T, HdlXmrOpIrStmt>) {
          any_force = true;
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            ScanStmtForceTargets(s.get(), forced_sigs, any_force);
          }
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          ScanStmtForceTargets(node.then_branch.get(), forced_sigs, any_force);
          ScanStmtForceTargets(node.else_branch.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          for (const CaseIrItem& item : node.items) {
            ScanStmtForceTargets(item.body.get(), forced_sigs, any_force);
          }
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& s : node.init) {
            ScanStmtForceTargets(s.get(), forced_sigs, any_force);
          }
          for (const IrStmtPtr& s : node.step) {
            ScanStmtForceTargets(s.get(), forced_sigs, any_force);
          }
          ScanStmtForceTargets(node.body.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<AssertIrStmt>>) {
          if (node != nullptr) {
            ScanStmtForceTargets(node->pass_stmt.get(), forced_sigs, any_force);
            ScanStmtForceTargets(node->fail_stmt.get(), forced_sigs, any_force);
          }
        } else if constexpr (std::is_same_v<T, ExpectIrStmt> ||
                             std::is_same_v<T, WaitOrderIrStmt>) {
          ScanStmtForceTargets(node.pass_stmt.get(), forced_sigs, any_force);
          ScanStmtForceTargets(node.fail_stmt.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, WhileIrStmt> || std::is_same_v<T, RepeatIrStmt> ||
                             std::is_same_v<T, ForeverIrStmt> || std::is_same_v<T, DelayIrStmt> ||
                             std::is_same_v<T, EventWaitIrStmt> ||
                             std::is_same_v<T, WaitCondIrStmt> ||
                             std::is_same_v<T, WaitEventHandleIrStmt> ||
                             std::is_same_v<T, CycleDelayIrStmt>) {
          ScanStmtForceTargets(node.body.get(), forced_sigs, any_force);
        } else if constexpr (std::is_same_v<T, ForkIrStmt>) {
          for (const IrStmtPtr& b : node.branches) {
            ScanStmtForceTargets(b.get(), forced_sigs, any_force);
          }
        }
      },
      stmt->node);
}

namespace {

enum class SubVisitState : uint8_t {
  kUnvisited = 0,
  kVisiting = 1,
  kVisited = 2,
};

constexpr uint32_t SaturatingAddCost(uint32_t base, uint32_t delta) noexcept {
  return (base > std::numeric_limits<uint32_t>::max() - delta)
             ? std::numeric_limits<uint32_t>::max()
             : (base + delta);
}

bool IsNumericSubSignal(const SimDesign& design, SignalId sig) noexcept {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return false;
  }
  const SimSignal& meta = design.signals[sig.Index()];
  return meta.hvl_kind == HvlKind::kNone && !meta.is_real;
}

bool IsNumericSubArray(const SimDesign& design, ArrayId arr) noexcept {
  if (!arr.IsValid() || arr.Index() >= design.arrays.size()) {
    return false;
  }
  const SimArray& meta = design.arrays[arr.Index()];
  return meta.hvl_elem_kind == HvlKind::kNone && !meta.elem_is_real;
}

bool EvalSubPureDfs(const SimDesign& design, uint32_t sub_id, std::vector<SubVisitState>& visit,
                    std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs);

bool IsPureSubExpr(const SimDesign& design, const IrExpr& expr, std::vector<SubVisitState>& visit,
                   std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  cost = SaturatingAddCost(cost, 1u);
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          return !node.is_real;
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          return IsNumericSubSignal(design, node.signal);
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          if (!IsNumericSubArray(design, node.array) ||
              node.indices.size() != design.arrays[node.array.Index()].dims.size()) {
            return false;
          }
          for (const IrExprPtr& idx : node.indices) {
            if (idx != nullptr && !IsPureSubExpr(design, *idx, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.op == IrUnaryOp::kPostInc || node.op == IrUnaryOp::kPreInc ||
              node.op == IrUnaryOp::kPostDec || node.op == IrUnaryOp::kPreDec) {
            return false;
          }
          return node.operand == nullptr ||
                 IsPureSubExpr(design, *node.operand, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          return (node.lhs == nullptr ||
                  IsPureSubExpr(design, *node.lhs, visit, pure_subs, sub_costs, cost)) &&
                 (node.rhs == nullptr ||
                  IsPureSubExpr(design, *node.rhs, visit, pure_subs, sub_costs, cost));
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          return (node.cond == nullptr ||
                  IsPureSubExpr(design, *node.cond, visit, pure_subs, sub_costs, cost)) &&
                 (node.then_expr == nullptr ||
                  IsPureSubExpr(design, *node.then_expr, visit, pure_subs, sub_costs, cost)) &&
                 (node.else_expr == nullptr ||
                  IsPureSubExpr(design, *node.else_expr, visit, pure_subs, sub_costs, cost));
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          return std::ranges::all_of(node.parts, [&](const IrExprPtr& el) {
            return el == nullptr || IsPureSubExpr(design, *el, visit, pure_subs, sub_costs, cost);
          });
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr &&
              !IsPureSubExpr(design, *node.dyn_count, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          return std::ranges::all_of(node.parts, [&](const IrExprPtr& el) {
            return el == nullptr || IsPureSubExpr(design, *el, visit, pure_subs, sub_costs, cost);
          });
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          if (node.tag_check || node.is_real || node.is_string || node.hvl_kind != HvlKind::kNone)
            return false;
          return (node.base == nullptr ||
                  IsPureSubExpr(design, *node.base, visit, pure_subs, sub_costs, cost)) &&
                 (node.lsb_expr == nullptr ||
                  IsPureSubExpr(design, *node.lsb_expr, visit, pure_subs, sub_costs, cost));
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id)
            return false;
          return node.operand == nullptr ||
                 IsPureSubExpr(design, *node.operand, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr &&
              !IsPureSubExpr(design, *node.value, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          return std::ranges::all_of(node.ranges, [&](const InsideIrRange& r) {
            return (r.low == nullptr ||
                    IsPureSubExpr(design, *r.low, visit, pure_subs, sub_costs, cost)) &&
                   (r.high == nullptr ||
                    IsPureSubExpr(design, *r.high, visit, pure_subs, sub_costs, cost));
          });
        } else if constexpr (std::is_same_v<T, SysFuncIrExpr>) {
          switch (node.kind) {
            case SysFuncKind::kIsUnknown:
            case SysFuncKind::kOneHot:
            case SysFuncKind::kOneHot0:
            case SysFuncKind::kCountOnes:
            case SysFuncKind::kClog2:
            case SysFuncKind::kSigned:
            case SysFuncKind::kUnsigned:
            case SysFuncKind::kBits:
              return node.args.size() == 1u && node.args[0] != nullptr &&
                     IsPureSubExpr(design, *node.args[0], visit, pure_subs, sub_costs, cost);
            default:
              return false;
          }
        } else if constexpr (std::is_same_v<T, FuncCallIrExpr>) {
          if (node.preserve_this || node.subprogram_id >= design.subprograms.size() ||
              !EvalSubPureDfs(design, node.subprogram_id, visit, pure_subs, sub_costs)) {
            return false;
          }
          for (const IrExprPtr& a : node.args) {
            if (a != nullptr && !IsPureSubExpr(design, *a, visit, pure_subs, sub_costs, cost))
              return false;
          }
          cost = SaturatingAddCost(cost, sub_costs[node.subprogram_id]);
          return true;
        } else {
          return false;
        }
      },
      expr.node);
}

bool IsPureSubSlice(const SimDesign& design, const BitSliceTarget& slice,
                    std::vector<SubVisitState>& visit, std::vector<bool>& pure_subs,
                    std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  for (const BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (cur->lsb_expr != nullptr &&
        !IsPureSubExpr(design, *cur->lsb_expr, visit, pure_subs, sub_costs, cost)) {
      return false;
    }
  }
  return true;
}

bool IsPureSubLocalLvalue(const SimDesign& design, const IrLvalue& lval,
                          std::vector<SubVisitState>& visit, std::vector<bool>& pure_subs,
                          std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  if (lval.hvl_kind != HvlKind::kNone || lval.is_real) {
    return false;
  }
  return std::visit(
      [&](const auto& target) -> bool {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, LocalLval>) {
          return !target.slice.has_value() ||
                 IsPureSubSlice(design, *target.slice, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            if (!IsPureSubLocalLvalue(design, part, visit, pure_subs, sub_costs, cost)) {
              return false;
            }
          }
          return true;
        } else {
          return false;
        }
      },
      lval.target);
}

bool IsPureSubStmt(const SimDesign& design, const IrStmt& stmt, std::vector<SubVisitState>& visit,
                   std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs, uint32_t& cost) {
  cost = SaturatingAddCost(cost, 1u);
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NopStmt> || std::is_same_v<T, BreakIrStmt> ||
                      std::is_same_v<T, ContinueIrStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          return std::ranges::all_of(node.stmts, [&](const IrStmtPtr& s) {
            return s == nullptr || IsPureSubStmt(design, *s, visit, pure_subs, sub_costs, cost);
          });
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          return !node.non_blocking && !node.HasIntraTiming() && node.rhs != nullptr &&
                 IsPureSubLocalLvalue(design, node.lhs, visit, pure_subs, sub_costs, cost) &&
                 IsPureSubExpr(design, *node.rhs, visit, pure_subs, sub_costs, cost);
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          return node.cond != nullptr &&
                 IsPureSubExpr(design, *node.cond, visit, pure_subs, sub_costs, cost) &&
                 (node.then_branch == nullptr ||
                  IsPureSubStmt(design, *node.then_branch, visit, pure_subs, sub_costs, cost)) &&
                 (node.else_branch == nullptr ||
                  IsPureSubStmt(design, *node.else_branch, visit, pure_subs, sub_costs, cost));
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          if (node.selector == nullptr ||
              !IsPureSubExpr(design, *node.selector, visit, pure_subs, sub_costs, cost)) {
            return false;
          }
          for (const CaseIrItem& item : node.items) {
            for (const IrExprPtr& pat : item.patterns) {
              if (pat != nullptr && !IsPureSubExpr(design, *pat, visit, pure_subs, sub_costs, cost))
                return false;
            }
            if (item.body != nullptr &&
                !IsPureSubStmt(design, *item.body, visit, pure_subs, sub_costs, cost))
              return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& init : node.init) {
            if (init != nullptr && !IsPureSubStmt(design, *init, visit, pure_subs, sub_costs, cost))
              return false;
          }
          if (node.cond != nullptr &&
              !IsPureSubExpr(design, *node.cond, visit, pure_subs, sub_costs, cost))
            return false;
          for (const IrStmtPtr& step : node.step) {
            if (step != nullptr && !IsPureSubStmt(design, *step, visit, pure_subs, sub_costs, cost))
              return false;
          }
          uint32_t body_cost = 0u;
          if (node.body != nullptr &&
              !IsPureSubStmt(design, *node.body, visit, pure_subs, sub_costs, body_cost))
            return false;
          cost = SaturatingAddCost(cost, body_cost > (std::numeric_limits<uint32_t>::max() / 4u)
                                             ? std::numeric_limits<uint32_t>::max()
                                             : (body_cost * 4u));
          return true;
        } else if constexpr (std::is_same_v<T, ReturnIrStmt>) {
          return node.value == nullptr ||
                 IsPureSubExpr(design, *node.value, visit, pure_subs, sub_costs, cost);
        } else {
          return false;
        }
      },
      stmt.node);
}

bool EvalSubPureDfs(const SimDesign& design, uint32_t sub_id, std::vector<SubVisitState>& visit,
                    std::vector<bool>& pure_subs, std::vector<uint32_t>& sub_costs) {
  if (sub_id >= design.subprograms.size()) return false;
  if (visit[sub_id] == SubVisitState::kVisited) return pure_subs[sub_id];
  if (visit[sub_id] == SubVisitState::kVisiting) return false;  // Reject direct/mutual recursion.
  visit[sub_id] = SubVisitState::kVisiting;

  const SimSubprogram& sub = design.subprograms[sub_id];
  bool ok = !sub.is_task && !sub.is_dpi_import && !sub.returns_void && !sub.return_is_real &&
            !sub.return_is_shortreal && sub.return_slot < sub.locals.size();
  ok = ok && std::ranges::all_of(sub.locals, [](const LocalSlotMeta& lm) {
         return lm.hvl_kind == HvlKind::kNone && !lm.is_real && lm.embedded_handle_offsets.empty();
       });
  ok = ok && std::ranges::all_of(sub.args, [&](const SubprogramArgMeta& arg) {
         return arg.dir == ArgDir::kInput && !arg.is_real && !arg.is_shortreal &&
                !arg.is_open_array && arg.dpi_fixed_dims.empty() &&
                arg.local_slot < sub.locals.size();
       });
  uint32_t cost = 1u;
  ok = ok && std::ranges::all_of(sub.body, [&](const IrStmtPtr& st) {
         return st == nullptr || IsPureSubStmt(design, *st, visit, pure_subs, sub_costs, cost);
       });

  pure_subs[sub_id] = ok;
  sub_costs[sub_id] = std::max<uint32_t>(1u, cost);
  visit[sub_id] = SubVisitState::kVisited;
  return ok;
}

}  // namespace

void BuildPureSubprogramMask(const SimDesign& design, std::vector<bool>& pure_subs,
                             std::vector<uint32_t>& sub_costs) {
  const size_t n = design.subprograms.size();
  pure_subs.assign(n, false);
  sub_costs.assign(n, 1u);
  std::vector<SubVisitState> visit(n, SubVisitState::kUnvisited);
  for (uint32_t i = 0; i < n; ++i) {
    if (visit[i] == SubVisitState::kUnvisited) (void)EvalSubPureDfs(design, i, visit, pure_subs, sub_costs);
  }
}

}  // namespace svpp::ir::detail
