// =============================================================================
// kernel_sva_sampled.cpp — Sampled-Value Functions & SVA Action-Block Execution
// =============================================================================

/// @file kernel_sva_sampled.cpp
/// @brief IEEE 1800-2023 §16.9.3 sampled-value functions (`$sampled`, `$past`
///        1..4 args, `$rose`, `$fell`, `$stable`, `$changed`), per-clock
///        Preponed history ring maintenance, assertion event recording, and
///        Reactive-region action-block / sequence match-call execution.
///
/// Key invariants:
///   - `$past(expr, n, en, clk)` keeps `n` as a full 64-bit unsigned tick depth
///     (never narrowing to `uint32_t`, avoiding `1ULL << 32` wraparound). `n == 0`
///     evaluates the current sampled value; negative, unknown, or out-of-range
///     `n` falls back to `initial_state`.
///   - `ExecSvaActionStmt` threads a mutable local-variable vector through
///     `BlockIrStmt`, `IfIrStmt`, `AssignIrStmt`, and task/method calls so local
///     mutations made by earlier statements in an action block are visible to
///     subsequent statements, and schedules NBA (`<=`) writes via
///     `ScheduleNbaLvalue` rather than blocking commits.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_sva_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

struct ScopedSvaExecScope {
  ScopeId& scope_slot;
  std::string_view& sub_path_slot;
  std::optional<uint32_t>& sub_id_slot;
  ScopeId prev_scope;
  std::string_view prev_sub_path;
  std::optional<uint32_t> prev_sub_id;

  ScopedSvaExecScope(ScopeId& ss, std::string_view& sps, std::optional<uint32_t>& sis,
                     ScopeId next_scope, std::string_view next_sub_path) noexcept
      : scope_slot(ss),
        sub_path_slot(sps),
        sub_id_slot(sis),
        prev_scope(ss),
        prev_sub_path(sps),
        prev_sub_id(sis) {
    if (next_scope.IsValid()) {
      scope_slot = next_scope;
    }
    sub_path_slot = next_sub_path;
    sub_id_slot = std::nullopt;
  }

  ~ScopedSvaExecScope() noexcept {
    scope_slot = prev_scope;
    sub_path_slot = prev_sub_path;
    sub_id_slot = prev_sub_id;
  }

  ScopedSvaExecScope(const ScopedSvaExecScope&) = delete;
  ScopedSvaExecScope& operator=(const ScopedSvaExecScope&) = delete;
};

}  // namespace

/// Executes a sequence match-item or action-block task/HVL-method call with
/// mutable access to `locs` so `output`/`ref` mutations propagate to caller blocks.
void Kernel::Impl::ExecSvaMatchCallStmtMut(const ir::SimDesign& design, StateBuffer& state,
                                           const ir::IrStmt* stmt, std::vector<Logic4>& locs,
                                           uint64_t now) {
  if (stmt == nullptr || fatal_count != 0) {
    return;
  }
  if (const auto* tc = std::get_if<ir::TaskCallIrStmt>(&stmt->node); tc != nullptr) {
    if (tc->subprogram_id >= design.subprograms.size()) {
      return;
    }
    ir::FuncCallIrExpr call;
    call.subprogram_id = tc->subprogram_id;
    for (const ir::IrExprPtr& arg : tc->args) {
      if (arg == nullptr) {
        continue;
      }
      const EvalVal av = EvalExpr(design, state, *arg, locs, now, 0);
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = av.is_string
                      ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                      : ir::IrExprVariant(ir::ConstExpr{.value = av.logic, .is_real = av.is_real}),
          .loc = arg->loc,
      }));
    }
    StateBuffer* prev_mut = mut_state_for_calls_;
    std::vector<Logic4>* prev_caller_locs = caller_locals_for_calls_;
    mut_state_for_calls_ = &state;
    caller_locals_for_calls_ = &locs;
    (void)EvalPureOrMutatingFunc(design, state, call, locs, now, 0, &tc->arg_lvals);
    caller_locals_for_calls_ = prev_caller_locs;
    mut_state_for_calls_ = prev_mut;
    return;
  }
  if (const auto* hm = ir::GetBoxedIf<ir::HvlMethodCallIrStmt>(stmt->node); hm != nullptr) {
    StateBuffer* prev_mut = mut_state_for_calls_;
    std::vector<Logic4>* prev_caller_locs = caller_locals_for_calls_;
    mut_state_for_calls_ = &state;
    caller_locals_for_calls_ = &locs;
    ExecSyncHvlMethodStmt(design, state, *hm, locs, now, 0);
    caller_locals_for_calls_ = prev_caller_locs;
    mut_state_for_calls_ = prev_mut;
    return;
  }
  ExecSvaActionStmtMut(design, state, stmt, now, locs, nullptr);
}

void Kernel::Impl::ExecSvaActionStmtMut(const ir::SimDesign& design, StateBuffer& state,
                                        const ir::IrStmt* stmt, uint64_t now,
                                        std::vector<Logic4>& locs,
                                        const std::string* sampled_display) {
  // A normal `$finish` can still finalize pending assertions. Only a `$fatal`
  // severity task aborts remaining action statements (including queued ones).
  if (stmt == nullptr || fatal_count != 0) {
    return;
  }
  if (const auto* disp = std::get_if<ir::DisplayIrStmt>(&stmt->node); disp != nullptr) {
    if (sampled_display != nullptr) {
      EmitStdout(*sampled_display);
    } else {
      EmitStdout(FormatDisplay(design, state, *disp, locs, now));
    }
    if (disp->kind == ir::DisplayKind::kError) {
      ++error_count;
    } else if (disp->kind == ir::DisplayKind::kFatal) {
      ++fatal_count;
      RequestSystemFinish();
    }
  } else if (const auto* blk = std::get_if<ir::BlockIrStmt>(&stmt->node); blk != nullptr) {
    std::string nested_path;
    std::optional<ScopedSvaExecScope> blk_guard;
    if (!blk->label.empty()) {
      if (!current_subprogram_full_path_.empty()) {
        nested_path.reserve(current_subprogram_full_path_.size() + 1u + blk->label.size());
        nested_path.append(current_subprogram_full_path_);
        nested_path.push_back('.');
        nested_path.append(blk->label);
      } else {
        const ScopeId sid = ActiveScopeId(design);
        if (sid.IsValid() && sid.Index() < design.scopes.size()) {
          nested_path = design.scopes[sid.Index()].full_path + "." + blk->label;
        } else {
          nested_path = blk->label;
        }
      }
      blk_guard.emplace(current_scope_override_, current_subprogram_full_path_,
                        current_subprogram_id_, ScopeId::Invalid(), nested_path);
    }
    for (const ir::IrStmtPtr& s : blk->stmts) {
      ExecSvaActionStmtMut(design, state, s.get(), now, locs, nullptr);
      if (fatal_count != 0) {
        return;
      }
    }
  } else if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&stmt->node); asgn != nullptr) {
    if (asgn->rhs == nullptr) {
      return;
    }
    const EvalVal rv = EvalExpr(design, state, *asgn->rhs, locs, now, 0, asgn->lhs.width);
    if (asgn->non_blocking) {
      uint64_t delay_ticks = 0u;
      if (const ir::IrExpr* idelay = asgn->IntraDelay(); idelay != nullptr) {
        const EvalVal dv = EvalExpr(design, state, *idelay, locs, now, 0);
        delay_ticks = ScaleDelayToTicks(design, dv, false);
      }
      StateBuffer* prev_mut = mut_state_for_calls_;
      mut_state_for_calls_ = &state;
      ScheduleNbaLvalue(design, state, asgn->lhs, rv.logic, locs, now, ProcessId::Invalid(),
                        delay_ticks);
      mut_state_for_calls_ = prev_mut;
    } else {
      const std::optional<std::string_view> rhs_str =
          rv.is_string ? std::optional<std::string_view>(rv.str) : std::nullopt;
      CommitBlockingLvalue(design, state, asgn->lhs, rv.logic, locs, now, ProcessId::Invalid(),
                           rhs_str);
    }
  } else if (const auto* ifst = std::get_if<ir::IfIrStmt>(&stmt->node); ifst != nullptr) {
    if (ifst->cond != nullptr &&
        EvalExpr(design, state, *ifst->cond, locs, now, 0).logic.IsTrue()) {
      ExecSvaActionStmtMut(design, state, ifst->then_branch.get(), now, locs, nullptr);
    } else if (ifst->else_branch != nullptr) {
      ExecSvaActionStmtMut(design, state, ifst->else_branch.get(), now, locs, nullptr);
    }
  } else if (const auto* ac = std::get_if<ir::AssertControlIrStmt>(&stmt->node); ac != nullptr) {
    ExecAssertControlStmt(design, state, *ac, locs, now);
  } else if (const auto* fin = std::get_if<ir::FinishIrStmt>(&stmt->node); fin != nullptr) {
    if (!fin->is_exit) {
      ExecFinishOrStop(design, state, *fin, stmt->loc, locs, now);
    }
  } else if (const auto* trig = std::get_if<ir::TriggerEventIrStmt>(&stmt->node); trig != nullptr) {
    uint32_t h = 0u;
    if (trig->event_sig.IsValid()) {
      h = static_cast<uint32_t>(ReadEffectiveSignal(state, trig->event_sig)
                                    .value_or(Logic4::Zero(64))
                                    .ToU64()
                                    .value_or(0));
    } else if (trig->event_expr != nullptr) {
      const EvalVal ev_v = EvalExpr(design, state, *trig->event_expr, locs, now, 0);
      h = static_cast<uint32_t>(ev_v.logic.ToU64().value_or(0));
    }
    if (trig->non_blocking) {
      re_nba_event_triggers.push_back(h);
    } else {
      TriggerEventHandle(h, now);
    }
  } else if (std::holds_alternative<ir::TaskCallIrStmt>(stmt->node) ||
             std::holds_alternative<std::unique_ptr<ir::HvlMethodCallIrStmt>>(stmt->node)) {
    ExecSvaMatchCallStmtMut(design, state, stmt, locs, now);
  }
}

void Kernel::Impl::RecordAssertionEvent(AssertionEvent ev) {
  if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
    owner_kernel_->hook_->OnAssertionEvent(ev);
  }
  assertion_events.push_back(std::move(ev));
}

void Kernel::Impl::ExecSvaActionStmt(const ir::SimDesign& design, StateBuffer& state,
                                     const ir::IrStmt* stmt, uint64_t now,
                                     const std::vector<Logic4>* locals_override,
                                     const std::string* sampled_display, ScopeId scope,
                                     std::string_view sub_path) {
  if (stmt == nullptr || fatal_count != 0) {
    return;
  }
  const ScopedSvaExecScope scope_guard(current_scope_override_, current_subprogram_full_path_,
                                       current_subprogram_id_, scope, sub_path);
  std::vector<Logic4> locs =
      (locals_override != nullptr) ? *locals_override : std::vector<Logic4>{};
  const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &locs);
  ExecSvaActionStmtMut(design, state, stmt, now, locs, sampled_display);
}

void Kernel::Impl::ExecSvaMatchCallStmt(const ir::SimDesign& design, StateBuffer& state,
                                        const ir::IrStmt* stmt, const std::vector<Logic4>& locals,
                                        uint64_t now, ScopeId scope, std::string_view sub_path) {
  if (stmt == nullptr || fatal_count != 0) {
    return;
  }
  const ScopedSvaExecScope scope_guard(current_scope_override_, current_subprogram_full_path_,
                                       current_subprogram_id_, scope, sub_path);
  std::vector<Logic4> mut_locs = locals;
  const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &mut_locs);
  ExecSvaMatchCallStmtMut(design, state, stmt, mut_locs, now);
}

void Kernel::Impl::FlushPendingSvaMatchCalls(const ir::SimDesign& design, StateBuffer& state,
                                             uint64_t now) {
  if (pending_sva_match_calls.empty()) {
    return;
  }
  std::vector<QueuedSvaMatchCall> calls = std::move(pending_sva_match_calls);
  pending_sva_match_calls.clear();
  for (const QueuedSvaMatchCall& c : calls) {
    ExecSvaMatchCallStmt(design, state, c.stmt, c.locals, now, c.scope, c.scope_path);
  }
}

const detail::SvaHistoryRing* Kernel::Impl::LookupClockSvaHistory(SignalId sig,
                                                                  ir::IrEdge edge) const noexcept {
  if (!sig.IsValid()) {
    return nullptr;
  }
  if (const auto it = clock_sva_history.find(MakeSampleClockKey(sig, edge));
      it != clock_sva_history.end()) {
    return &it->second;
  }
  return nullptr;
}

std::shared_ptr<const detail::SvaSampledSnapshot> Kernel::Impl::CaptureSvaSampledSnapshot(
    const ir::SimDesign& design, const StateBuffer& src) const {
  auto snap = std::make_shared<SvaSampledSnapshot>();
  if (sva_history_needs_full_arrays_) {
    auto full = std::make_shared<StateBuffer>();
    full->CopyAllPlanesFrom(src);
    snap->fallback_full = std::move(full);
    return snap;
  }
  if (sva_history_needs_full_signals_) {
    auto full = std::make_shared<StateBuffer>();
    full->CopySignalPlanesFrom(src);
    snap->fallback_full = std::move(full);
  } else {
    snap->signal_vals.reserve(sva_history_signals_.size());
    for (SignalId sid : sva_history_signals_) {
      snap->signal_vals.push_back(src.ReadEffective(sid).value_or(Logic4::AllX(1)));
    }
  }
  for (ArrayId aid : sva_history_arrays_) {
    if (!aid.IsValid() || aid.Index() >= design.arrays.size()) {
      continue;
    }
    const ir::SimArray& arr = design.arrays[aid.Index()];
    std::vector<Logic4> elems;
    elems.reserve(arr.total_elems);
    for (uint32_t e = 0; e < arr.total_elems; ++e) {
      elems.push_back(src.ReadArrayElem(aid, e).value_or(arr.elem_init));
    }
    snap->arrays.emplace(aid.raw, std::move(elems));
  }
  return snap;
}

void Kernel::Impl::RecordSampledClockEdge(SignalId sig, const Logic4& old_val,
                                          const Logic4& new_val) {
  if (!sig.IsValid() || sig.Index() >= tracked_sample_clocks.size()) {
    return;
  }
  const auto& edges = tracked_sample_clocks[sig.Index()];
  if (edges.empty()) {
    return;
  }
  const Bit4 old_lsb = old_val.Bit(0);
  const Bit4 new_lsb = new_val.Bit(0);
  for (ir::IrEdge edge : edges) {
    if (MatchesEdge(edge, old_lsb, new_lsb)) {
      const uint64_t key = MakeSampleClockKey(sig, edge);
      if (std::ranges::find(pending_sample_clock_ticks, key) == pending_sample_clock_ticks.end()) {
        pending_sample_clock_ticks.push_back(key);
      }
    }
  }
}

void Kernel::Impl::CommitPendingSampledClockHistory(const ir::SimDesign& design, uint64_t now) {
  if (pending_sample_clock_ticks.empty()) {
    return;
  }
  static const std::vector<Logic4> kEmptyLocals;
  std::shared_ptr<const SvaSampledSnapshot> shared_snap;
  for (uint64_t key : pending_sample_clock_ticks) {
    if (const auto dit = clock_history_depth_.find(key);
        dit != clock_history_depth_.end() && dit->second > 0u) {
      if (shared_snap == nullptr) {
        shared_snap = CaptureSvaSampledSnapshot(design, preponed_state);
      }
      auto& hist = clock_sva_history[key];
      hist.push_back(shared_snap);
      if (hist.size() > dit->second) {
        hist.pop_front();
      }
    }
    if (const auto git = gated_past_by_clock.find(key); git != gated_past_by_clock.end()) {
      for (const size_t sidx : git->second) {
        GatedPastSite& site = gated_past_sites[sidx];
        if (site.node == nullptr || site.node->args.size() < 3u || site.node->args[0] == nullptr ||
            site.node->args[2] == nullptr) {
          continue;
        }
        const EvalVal en_v =
            EvalExpr(design, preponed_state, *site.node->args[2], kEmptyLocals, now, 0u);
        if (en_v.logic.IsTrue()) {
          const EvalVal val_v =
              EvalExpr(design, preponed_state, *site.node->args[0], kEmptyLocals, now, 0u);
          site.values.push_back(val_v.logic);
          if (site.values.size() > site.max_depth) {
            site.values.pop_front();
          }
        }
      }
    }
  }
  pending_sample_clock_ticks.clear();
}

namespace {

struct SvaReadOverlayGuard {
  const SvaSampledSnapshot*& overlay_slot;
  const SvaSampledSnapshot* prev_overlay;
  size_t& shift_slot;
  size_t prev_shift;

  SvaReadOverlayGuard(const SvaSampledSnapshot*& ov, const SvaSampledSnapshot* next_ov, size_t& sh,
                      size_t next_sh) noexcept
      : overlay_slot(ov), prev_overlay(ov), shift_slot(sh), prev_shift(sh) {
    overlay_slot = next_ov;
    shift_slot = next_sh;
  }
  ~SvaReadOverlayGuard() noexcept {
    overlay_slot = prev_overlay;
    shift_slot = prev_shift;
  }
  SvaReadOverlayGuard(const SvaReadOverlayGuard&) = delete;
  SvaReadOverlayGuard& operator=(const SvaReadOverlayGuard&) = delete;
};

struct SampledFuncGuard {
  bool& slot;
  bool prev;
  SampledFuncGuard(bool& s, bool enable) noexcept : slot(s), prev(s) {
    if (enable) {
      slot = true;
    }
  }
  ~SampledFuncGuard() noexcept { slot = prev; }
  SampledFuncGuard(const SampledFuncGuard&) = delete;
  SampledFuncGuard& operator=(const SampledFuncGuard&) = delete;
};

}  // namespace

Kernel::Impl::EvalVal Kernel::Impl::EvalSampledValueFunc(const ir::SimDesign& design,
                                                         const StateBuffer& state,
                                                         const ir::SysFuncIrExpr& node,
                                                         const std::vector<Logic4>& locals,
                                                         uint64_t now, uint32_t rec_depth) {
  if (node.args.empty() || node.args[0] == nullptr) {
    return EvalVal{.is_string = false, .logic = Bool1(false)};
  }

  if (node.kind == ir::SysFuncKind::kSampled) {
    const StateBuffer* sample_st =
        (preponed_state.SignalCount() == state.SignalCount()) ? &preponed_state : &state;
    const SvaReadOverlayGuard guard(sva_read_overlay_, nullptr, sva_history_shift_, 0u);
    const SampledFuncGuard sguard(in_sampled_func_, true);
    return EvalExpr(design, *sample_st, *node.args[0], locals, now, rec_depth + 1);
  }

  const SvaHistoryRing* hist = nullptr;
  const StateBuffer* cur_st = &state;
  if (active_sva_history_ != nullptr && !node.clock_sig.IsValid()) {
    hist = active_sva_history_;
  } else {
    SignalId csig = node.clock_sig;
    ir::IrEdge cedge = node.clock_edge;
    if (!csig.IsValid() && current_proc_.IsValid() && current_proc_.Index() < procs.size() &&
        procs[current_proc_.Index()].last_clock_sig.IsValid()) {
      csig = procs[current_proc_.Index()].last_clock_sig;
      cedge = procs[current_proc_.Index()].last_clock_edge;
    }
    hist = LookupClockSvaHistory(csig, cedge);
    if (sva_history_shift_ == 0u && preponed_state.SignalCount() == state.SignalCount()) {
      cur_st = &preponed_state;
    }
  }

  auto eval_in_snap = [&](const std::shared_ptr<const SvaSampledSnapshot>& snap,
                          const ir::IrExpr& target_expr, size_t next_shift) -> EvalVal {
    if (snap == nullptr) {
      const SvaReadOverlayGuard guard(sva_read_overlay_, nullptr, sva_history_shift_, next_shift);
      return EvalExpr(design, *cur_st, target_expr, locals, now, rec_depth + 1);
    }
    const StateBuffer& eval_st = (snap->fallback_full != nullptr) ? *snap->fallback_full : *cur_st;
    const SvaSampledSnapshot* ov =
        (!snap->signal_vals.empty() || !snap->arrays.empty()) ? snap.get() : nullptr;
    const SvaReadOverlayGuard guard(sva_read_overlay_, ov, sva_history_shift_, next_shift);
    return EvalExpr(design, eval_st, target_expr, locals, now, rec_depth + 1);
  };
  constexpr size_t kMaxShift = std::numeric_limits<size_t>::max();

  if (node.kind == ir::SysFuncKind::kPast) {
    uint64_t n = 1u;
    if (node.args.size() >= 2u && node.args[1] != nullptr) {
      const EvalVal nv = EvalExpr(design, *cur_st, *node.args[1], locals, now, rec_depth + 1);
      const std::optional<uint64_t> raw_n = nv.logic.ToU64();
      // Reject unknown/wide (>64b) or negative signed tick depths without 32-bit truncation.
      const bool is_neg = nv.logic.IsSigned() && nv.logic.Width() > 0u &&
                          nv.logic.Bit(nv.logic.Width() - 1u) == Bit4::kOne;
      if (!raw_n.has_value() || is_neg) {
        return eval_in_snap(sva_initial_snapshot, *node.args[0], kMaxShift);
      }
      n = *raw_n;
      if (n == 0u) {
        const SampledFuncGuard sguard(in_sampled_func_, cur_st == &preponed_state);
        return EvalExpr(design, *cur_st, *node.args[0], locals, now, rec_depth + 1);
      }
    }
    const ir::IrExpr* en_expr = (node.args.size() >= 3u) ? node.args[2].get() : nullptr;
    if (en_expr != nullptr && sva_history_shift_ == 0u) {
      if (const auto git = gated_past_by_node.find(&node); git != gated_past_by_node.end()) {
        const GatedPastSite& site = gated_past_sites[git->second];
        if (n <= static_cast<uint64_t>(site.values.size())) {
          const size_t idx = site.values.size() - static_cast<size_t>(n);
          return EvalVal{.is_string = false, .logic = site.values[idx]};
        }
        return eval_in_snap(sva_initial_snapshot, *node.args[0], kMaxShift);
      }
    }
    const uint64_t total_n = (sva_history_shift_ > std::numeric_limits<uint64_t>::max() - n)
                                 ? std::numeric_limits<uint64_t>::max()
                                 : (static_cast<uint64_t>(sva_history_shift_) + n);
    if (hist != nullptr && !hist->empty()) {
      if (en_expr == nullptr) {
        if (total_n <= static_cast<uint64_t>(hist->size())) {
          const size_t idx = hist->size() - static_cast<size_t>(total_n);
          return eval_in_snap((*hist)[idx], *node.args[0], static_cast<size_t>(total_n));
        }
        return eval_in_snap(sva_initial_snapshot, *node.args[0], kMaxShift);
      }
      if (sva_history_shift_ < hist->size() && n <= static_cast<uint64_t>(hist->size())) {
        uint64_t matched = 0u;
        for (size_t i = hist->size() - sva_history_shift_; i-- > 0;) {
          const size_t sh = hist->size() - i;
          if (eval_in_snap((*hist)[i], *en_expr, sh).logic.IsTrue()) {
            ++matched;
            if (matched == n) {
              return eval_in_snap((*hist)[i], *node.args[0], sh);
            }
          }
        }
      }
    }
    return eval_in_snap(sva_initial_snapshot, *node.args[0], kMaxShift);
  }

  const EvalVal cur_v = [&]() {
    const SampledFuncGuard sguard(in_sampled_func_, cur_st == &preponed_state);
    return EvalExpr(design, *cur_st, *node.args[0], locals, now, rec_depth + 1);
  }();
  const size_t prev_shift =
      (sva_history_shift_ < kMaxShift) ? (sva_history_shift_ + 1u) : kMaxShift;
  const bool have_prev = (hist != nullptr && prev_shift <= hist->size());
  const std::shared_ptr<const SvaSampledSnapshot>& prev_snap =
      have_prev ? (*hist)[hist->size() - prev_shift] : sva_initial_snapshot;
  const EvalVal prev_v = eval_in_snap(prev_snap, *node.args[0], have_prev ? prev_shift : kMaxShift);

  if (node.kind == ir::SysFuncKind::kStable) {
    return EvalVal{.is_string = false, .logic = EvalCaseEq(prev_v.logic, cur_v.logic, false)};
  }
  if (node.kind == ir::SysFuncKind::kChanged) {
    return EvalVal{.is_string = false,
                   .logic = Bool1(!EvalCaseEq(prev_v.logic, cur_v.logic, false).IsTrue())};
  }
  const Bit4 pb = prev_v.logic.Bit(0);
  const Bit4 cb = cur_v.logic.Bit(0);
  if (node.kind == ir::SysFuncKind::kRose) {
    return EvalVal{.is_string = false, .logic = Bool1(pb != Bit4::kOne && cb == Bit4::kOne)};
  }
  return EvalVal{.is_string = false, .logic = Bool1(pb != Bit4::kZero && cb == Bit4::kZero)};
}

void Kernel::Impl::FinalizePendingSvaAtEndOfSim(const ir::SimDesign& design, StateBuffer& state,
                                                uint64_t now) {
  for (size_t aid = 0; aid < design.assertions.size() && aid < sva_monitors.size(); ++aid) {
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    if (a.kind == ir::AssertKind::kCover) {
      continue;
    }
    SvaMonitorState& mon = sva_monitors[aid];
    const char* kstr = SvaAssertKindStr(a.kind);
    std::vector<SvaPropAttempt> attempts = std::move(mon.prop_attempts);
    mon.prop_attempts.clear();
    std::vector<SvaMultiClkAttemptPtr> mc_attempts = std::move(mon.multiclk_attempts);
    mon.multiclk_attempts.clear();
    std::vector<QueuedSvaMatchCall> queued_actions;
    auto record_strong_fail = [&](uint32_t start_cycle, const std::vector<Logic4>& locs,
                                  const ir::IrStmt* fail_s) {
      const bool has_fail_action = (fail_s != nullptr);
      ++assertions_failed;
      if (!has_fail_action) {
        ++assertions_failed_unhandled;
      }
      AssertionStats& stats = MonitorAssertionStats(static_cast<uint32_t>(aid), a);
      ++stats.fail_count;
      RecordAssertionEvent(AssertionEvent{
          .time = now,
          .cycle = mon.cycle,
          .label = a.label,
          .kind = kstr,
          .outcome = AssertionOutcome::kFail,
          .is_concurrent = true,
          .has_fail_action = has_fail_action,
          .loc = a.loc,
          .message = fmt::format(
              "strong assertion '{}' unresolved at end of simulation (started cycle {})", a.label,
              start_cycle),
      });
      if (mon.ctl.fail_enabled && has_fail_action) {
        ++stats.fail_action_count;
        queued_actions.push_back(QueuedSvaMatchCall{.stmt = fail_s,
                                                    .locals = locs,
                                                    .scope = a.scope,
                                                    .scope_path = a.hier_scope_path});
      }
    };
    for (const SvaPropAttempt& att : attempts) {
      if (att.root != nullptr && FinalizeSvaPropEndOfSim(*att.root) == SvaPropEvalStatus::kFail) {
        const ir::IrStmt* fail_s = a.fail_stmt.get();
        if (att.expect_waiter.IsValid()) {
          const auto* es = (att.expect_stmt != nullptr)
                               ? std::get_if<ir::ExpectIrStmt>(&att.expect_stmt->node)
                               : nullptr;
          fail_s = (es != nullptr) ? es->fail_stmt.get() : nullptr;
        }
        record_strong_fail(att.start_cycle, att.root->locals, fail_s);
      }
    }
    for (const auto& att : mc_attempts) {
      if (att != nullptr && FinalizeSvaMultiClkEndOfSim(*att) == SvaPropEvalStatus::kFail) {
        record_strong_fail(SvaMultiClkAttemptStartCycle(*att), SvaMultiClkAttemptLocals(*att),
                           a.fail_stmt.get());
      }
    }
    for (const QueuedSvaMatchCall& act : queued_actions) {
      ExecSvaActionStmt(design, state, act.stmt, now, &act.locals, nullptr, act.scope,
                        act.scope_path);
    }
  }
}

}  // namespace svpp::sim
