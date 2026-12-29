// =============================================================================
// kernel_sva_ext.cpp — Concurrent SVA Tick Orchestration & Async Abort Engine
// =============================================================================

/// @file kernel_sva_ext.cpp
/// @brief IEEE 1800-2023 §16.12 / §16.14 concurrent SVA monitor tick
///        orchestration, true asynchronous abort evaluation (`disable iff`,
///        `accept_on`, `reject_on`), outcome dispatch, and end-of-simulation
///        strong-property finalization.
///
/// Responsibilities:
///   - `CheckPropAsyncAbort` / `CheckAsyncSvaAbortsForSignal`: evaluates async
///     `disable iff` and `accept_on`/`reject_on` immediately when a watched abort
///     signal changes between clock edges, enforcing overlapping LHS completion
///     on `until_with`/`s_until_with` and never clearing `fired_sva_clocks`.
///   - `EvaluatePendingSvaTicks`: advances all single-clock monitors (and
///     delegates multi-clock monitors to `EvaluateMultiClkSvaTick`) during the
///     Observed region, updates Preponed history rings, flushes queued sequence
///     match calls, and executes Reactive action blocks.
///   - `FinalizePendingSvaAtEndOfSim`: fails unresolved strong attempts when
///     simulation terminates.
///
/// Property stepping lives in `kernel_sva_prop.cpp`; sequence stepping in
/// `kernel_sva.cpp`; sampled-value functions & actions in `kernel_sva_sampled.cpp`.

#include <fmt/format.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_sva_internal.hpp"

namespace svpp::sim {

using namespace detail;

/// Evaluates asynchronous `accept_on`/`reject_on` aborts across a live property
/// tree between clock ticks without advancing synchronous sequence state.
SvaPropEvalStatus Kernel::Impl::CheckPropAsyncAbort(const ir::SimDesign& design,
                                                    const StateBuffer& live_state,
                                                    SvaPropRuntimeState& p, uint64_t now) {
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return SvaPropEvalStatus::kPending;
  }
  switch (n->kind) {
    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn: {
      if (n->cond != nullptr &&
          EvalExpr(design, live_state, *n->cond, p.locals, now, 0).logic.IsTrue()) {
        return (n->kind == ir::SvaPropNode::Kind::kAcceptOn) ? SvaPropEvalStatus::kPass
                                                             : SvaPropEvalStatus::kFail;
      }
      return p.sub_l != nullptr ? CheckPropAsyncAbort(design, live_state, *p.sub_l, now)
                                : SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn:
    case ir::SvaPropNode::Kind::kIfElse:
    case ir::SvaPropNode::Kind::kClocked:
      return p.sub_l != nullptr ? CheckPropAsyncAbort(design, live_state, *p.sub_l, now)
                                : SvaPropEvalStatus::kPending;

    case ir::SvaPropNode::Kind::kNot: {
      if (p.sub_l == nullptr) {
        return SvaPropEvalStatus::kPending;
      }
      const SvaPropEvalStatus s = CheckPropAsyncAbort(design, live_state, *p.sub_l, now);
      if (s == SvaPropEvalStatus::kPass) {
        return SvaPropEvalStatus::kFail;
      }
      if (s == SvaPropEvalStatus::kVacuousPass) {
        return SvaPropEvalStatus::kVacuousFail;
      }
      if (s == SvaPropEvalStatus::kFail) {
        return SvaPropEvalStatus::kPass;
      }
      if (s == SvaPropEvalStatus::kVacuousFail) {
        return SvaPropEvalStatus::kVacuousPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const SvaPropEvalStatus s = CheckPropAsyncAbort(design, live_state, *sub, now);
        if (IsSvaPropFail(s)) {
          return SvaPropEvalStatus::kFail;
        }
        if (s == SvaPropEvalStatus::kPass) {
          p.any_conseq_passed = true;
        } else if (s == SvaPropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      if (p.seq_inst == nullptr && p.pending_next_conseq.empty() && p.subs.empty()) {
        if (!p.ante_ever_matched) {
          return SvaPropEvalStatus::kVacuousPass;
        }
        return p.any_conseq_passed ? SvaPropEvalStatus::kPass : SvaPropEvalStatus::kVacuousPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kAnd: {
      if (!p.l_done && p.sub_l != nullptr) {
        const SvaPropEvalStatus ls = CheckPropAsyncAbort(design, live_state, *p.sub_l, now);
        if (IsSvaPropFail(ls)) {
          return SvaPropEvalStatus::kFail;
        }
        if (ls != SvaPropEvalStatus::kPending) {
          p.l_done = true;
          p.l_vac = (ls == SvaPropEvalStatus::kVacuousPass);
          p.sub_l.reset();
        }
      }
      if (!p.r_done && p.sub_r != nullptr) {
        const SvaPropEvalStatus rs = CheckPropAsyncAbort(design, live_state, *p.sub_r, now);
        if (IsSvaPropFail(rs)) {
          return SvaPropEvalStatus::kFail;
        }
        if (rs != SvaPropEvalStatus::kPending) {
          p.r_done = true;
          p.r_vac = (rs == SvaPropEvalStatus::kVacuousPass);
          p.sub_r.reset();
        }
      }
      if (p.l_done && p.r_done) {
        return (p.l_vac && p.r_vac) ? SvaPropEvalStatus::kVacuousPass : SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOr: {
      SvaPropEvalStatus best_pass = SvaPropEvalStatus::kPending;
      if (p.sub_l != nullptr) {
        const SvaPropEvalStatus ls = CheckPropAsyncAbort(design, live_state, *p.sub_l, now);
        if (ls == SvaPropEvalStatus::kPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (ls == SvaPropEvalStatus::kVacuousPass) {
          best_pass = SvaPropEvalStatus::kVacuousPass;
        } else if (IsSvaPropFail(ls)) {
          p.sub_l.reset();
        }
      }
      if (p.sub_r != nullptr) {
        const SvaPropEvalStatus rs = CheckPropAsyncAbort(design, live_state, *p.sub_r, now);
        if (rs == SvaPropEvalStatus::kPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (rs == SvaPropEvalStatus::kVacuousPass) {
          best_pass = SvaPropEvalStatus::kVacuousPass;
        } else if (IsSvaPropFail(rs)) {
          p.sub_r.reset();
        }
      }
      if (best_pass != SvaPropEvalStatus::kPending) {
        return best_pass;
      }
      return (p.sub_l == nullptr && p.sub_r == nullptr) ? SvaPropEvalStatus::kFail
                                                        : SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kImplies: {
      if (!p.l_done && p.sub_l != nullptr) {
        const SvaPropEvalStatus ls = CheckPropAsyncAbort(design, live_state, *p.sub_l, now);
        if (IsSvaPropFail(ls)) {
          return SvaPropEvalStatus::kVacuousPass;
        }
        if (ls == SvaPropEvalStatus::kPass || ls == SvaPropEvalStatus::kVacuousPass) {
          p.l_done = true;
          p.sub_l.reset();
        }
      }
      if (p.sub_r != nullptr) {
        const SvaPropEvalStatus rs = CheckPropAsyncAbort(design, live_state, *p.sub_r, now);
        if (rs != SvaPropEvalStatus::kPending) {
          if (p.l_done) {
            return rs;
          }
          if (rs == SvaPropEvalStatus::kPass || rs == SvaPropEvalStatus::kVacuousPass) {
            p.r_done = true;
            p.r_vac = (rs == SvaPropEvalStatus::kVacuousPass);
            p.sub_r.reset();
          }
        }
      }
      if (p.l_done && p.r_done) {
        return p.r_vac ? SvaPropEvalStatus::kVacuousPass : SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kAlways: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const SvaPropEvalStatus s = CheckPropAsyncAbort(design, live_state, *sub, now);
        if (IsSvaPropFail(s)) {
          return SvaPropEvalStatus::kFail;
        }
        if (s == SvaPropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kSEventually:
    case ir::SvaPropNode::Kind::kEventually: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const SvaPropEvalStatus s = CheckPropAsyncAbort(design, live_state, *sub, now);
        if (s == SvaPropEvalStatus::kPass || s == SvaPropEvalStatus::kVacuousPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (s == SvaPropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kUntil:
    case ir::SvaPropNode::Kind::kSUntil:
    case ir::SvaPropNode::Kind::kUntilWith:
    case ir::SvaPropNode::Kind::kSUntilWith: {
      const bool is_with = (n->kind == ir::SvaPropNode::Kind::kUntilWith ||
                            n->kind == ir::SvaPropNode::Kind::kSUntilWith);
      // 1. Check async aborts on pending RHS sub-attempts and latch earliest match tick.
      if (!p.until_matched_tick.has_value()) {
        std::vector<SvaPropRuntimeState::UntilSub> kept_rhs;
        for (auto& rs : p.until_rhs_subs) {
          const SvaPropEvalStatus s = CheckPropAsyncAbort(design, live_state, *rs.prop, now);
          if (s == SvaPropEvalStatus::kPass || s == SvaPropEvalStatus::kVacuousPass) {
            if (!p.until_matched_tick.has_value() || rs.tick < *p.until_matched_tick) {
              p.until_matched_tick = rs.tick;
            }
          } else if (s == SvaPropEvalStatus::kPending) {
            kept_rhs.push_back(std::move(rs));
          }
        }
        if (p.until_matched_tick.has_value()) {
          p.until_rhs_subs.clear();
        } else {
          p.until_rhs_subs = std::move(kept_rhs);
        }
      }

      // 2. Check every required LHS sub-attempt (tick <= match for overlapping
      //    `until_with`/`s_until_with`, tick < match for `until`/`s_until`).
      //    Never return kPass while any required LHS sub-attempt is still pending.
      std::vector<SvaPropRuntimeState::UntilSub> kept_lhs;
      for (auto& ls : p.until_lhs_subs) {
        if (!IsUntilLhsRequired(p, is_with, ls.tick)) {
          continue;
        }
        const SvaPropEvalStatus s = CheckPropAsyncAbort(design, live_state, *ls.prop, now);
        if (IsSvaPropFail(s)) {
          return SvaPropEvalStatus::kFail;
        }
        if (s == SvaPropEvalStatus::kPending) {
          kept_lhs.push_back(std::move(ls));
        }
      }
      p.until_lhs_subs = std::move(kept_lhs);

      if (p.until_matched_tick.has_value() && p.until_lhs_subs.empty()) {
        return SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    default:
      return SvaPropEvalStatus::kPending;
  }
}

namespace {

struct ExpectActionPair {
  const ir::IrStmt* pass_stmt = nullptr;
  const ir::IrStmt* fail_stmt = nullptr;
};

ExpectActionPair GetExpectActions(const ir::IrStmt* expect_stmt) noexcept {
  if (expect_stmt == nullptr) {
    return {};
  }
  if (const auto* es = std::get_if<ir::ExpectIrStmt>(&expect_stmt->node); es != nullptr) {
    return {.pass_stmt = es->pass_stmt.get(), .fail_stmt = es->fail_stmt.get()};
  }
  return {};
}

}  // namespace

/// Records assertion statistics and events for a terminal property outcome,
/// resumes procedural `expect` waiters, or queues the pass/fail action block.
/// Returns true iff `status` is terminal and the attempt should be retired.
bool Kernel::Impl::DispatchSvaOutcome(const ir::SimConcurrentAssert& a, SvaMonitorState& mon,
                                      const SvaPropAttempt& att, SvaPropEvalStatus status,
                                      uint64_t now, bool is_async,
                                      std::vector<QueuedSvaMatchCall>& queued_actions) {
  const char* kstr = SvaAssertKindStr(a.kind);
  AssertionStats& stats = (mon.stats_idx < assertion_stats.size()) ? assertion_stats[mon.stats_idx]
                                                                   : [&]() -> AssertionStats& {
    AssertionStats& st = EnsureAssertionStats(a.label, kstr, true);
    mon.stats_idx = static_cast<size_t>(&st - assertion_stats.data());
    return st;
  }();
  const ExpectActionPair exp_acts = GetExpectActions(att.expect_stmt);
  const ir::IrStmt* pass_s = att.expect_waiter.IsValid() ? exp_acts.pass_stmt : a.pass_stmt.get();
  const ir::IrStmt* fail_s = att.expect_waiter.IsValid() ? exp_acts.fail_stmt : a.fail_stmt.get();

  if (status == SvaPropEvalStatus::kPass) {
    if (a.kind == ir::AssertKind::kCover) {
      ++assertions_covered;
      ++stats.cover_count;
      RecordAssertionEvent(AssertionEvent{
          .time = now,
          .cycle = mon.cycle,
          .label = a.label,
          .kind = kstr,
          .outcome = AssertionOutcome::kCover,
          .is_concurrent = true,
          .loc = a.loc,
          .message = is_async
                         ? fmt::format("covered via accept_on (started cycle {})", att.start_cycle)
                         : fmt::format("covered (started cycle {})", att.start_cycle),
      });
    } else {
      ++assertions_passed;
      ++stats.nonvacuous_pass_count;
      RecordAssertionEvent(AssertionEvent{
          .time = now,
          .cycle = mon.cycle,
          .label = a.label,
          .kind = kstr,
          .outcome = AssertionOutcome::kPass,
          .is_concurrent = true,
          .loc = a.loc,
          .message = is_async
                         ? fmt::format("accepted via accept_on (started cycle {})", att.start_cycle)
                         : fmt::format("passed (started cycle {})", att.start_cycle),
      });
    }
    const bool run_pass = mon.ctl.pass_nonvacuous_enabled && (pass_s != nullptr);
    if (run_pass) {
      ++stats.pass_action_count;
    }
    if (att.expect_waiter.IsValid()) {
      ResumeExpectWaiter(att.expect_waiter, run_pass ? pass_s : nullptr);
    } else if (run_pass) {
      queued_actions.push_back(QueuedSvaMatchCall{.stmt = pass_s,
                                                  .locals = att.root->locals,
                                                  .scope = a.scope,
                                                  .scope_path = a.hier_scope_path});
    }
    return true;
  }

  if (status == SvaPropEvalStatus::kVacuousPass) {
    if (a.kind != ir::AssertKind::kCover) {
      ++assertions_vacuous;
      ++stats.vacuous_pass_count;
      if (trace_vacuous_asserts_) {
        RecordAssertionEvent(AssertionEvent{
            .time = now,
            .cycle = mon.cycle,
            .label = a.label,
            .kind = kstr,
            .outcome = AssertionOutcome::kVacuous,
            .is_concurrent = true,
            .loc = a.loc,
            .message = is_async ? "vacuous pass" : "vacuous pass (antecedent false)",
        });
      }
      const bool run_pass = mon.ctl.pass_vacuous_enabled && (pass_s != nullptr);
      if (run_pass) {
        ++stats.pass_action_count;
      }
      if (att.expect_waiter.IsValid()) {
        ResumeExpectWaiter(att.expect_waiter, run_pass ? pass_s : nullptr);
      } else if (run_pass) {
        queued_actions.push_back(QueuedSvaMatchCall{.stmt = pass_s,
                                                    .locals = att.root->locals,
                                                    .scope = a.scope,
                                                    .scope_path = a.hier_scope_path});
      }
    }
    return true;
  }

  if (IsSvaPropFail(status)) {
    if (a.kind != ir::AssertKind::kCover) {
      const bool has_fail_action = (fail_s != nullptr);
      ++assertions_failed;
      if (!has_fail_action) {
        ++assertions_failed_unhandled;
      }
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
          .message = is_async
                         ? fmt::format("assertion '{}' rejected via reject_on at t={} (started "
                                       "cycle {})",
                                       a.label, now, att.start_cycle)
                         : fmt::format("assertion '{}' failed at t={} cycle={} (started cycle {})",
                                       a.label, now, mon.cycle, att.start_cycle),
      });
      const bool run_fail = mon.ctl.fail_enabled && has_fail_action;
      if (run_fail) {
        ++stats.fail_action_count;
      }
      if (att.expect_waiter.IsValid()) {
        ResumeExpectWaiter(att.expect_waiter, run_fail ? fail_s : nullptr);
      } else if (run_fail) {
        queued_actions.push_back(QueuedSvaMatchCall{.stmt = fail_s,
                                                    .locals = att.root->locals,
                                                    .scope = a.scope,
                                                    .scope_path = a.hier_scope_path});
      }
    }
    return true;
  }

  return false;
}

void Kernel::Impl::CheckAsyncSvaAbortsForList(const ir::SimDesign& design, StateBuffer& state,
                                              const std::vector<uint32_t>& aids, uint64_t now) {
  if (aids.empty()) {
    return;
  }
  const std::vector<Logic4> empty_locs;
  for (uint32_t aid : aids) {
    if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
      continue;
    }
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    SvaMonitorState& mon = sva_monitors[aid];
    if (mon.prop_attempts.empty() && mon.multiclk_attempts.empty()) {
      continue;
    }
    const char* kstr = SvaAssertKindStr(a.kind);
    const SvaHistoryRing* prev_hist = active_sva_history_;
    active_sva_history_ = LookupClockSvaHistory(a.clock_sig, a.clock_edge);

    if (a.disable_iff != nullptr &&
        EvalExpr(design, state, *a.disable_iff, empty_locs, now, 0).logic.IsTrue()) {
      std::vector<SvaPropAttempt> aborted = std::move(mon.prop_attempts);
      mon.prop_attempts.clear();
      mon.multiclk_attempts.clear();
      ++assertions_disabled;
      ++MonitorAssertionStats(aid, a).disabled_count;
      RecordAssertionEvent(AssertionEvent{
          .time = now,
          .cycle = mon.cycle,
          .label = a.label,
          .kind = kstr,
          .outcome = AssertionOutcome::kDisabled,
          .is_concurrent = true,
          .loc = a.loc,
          .message = "asynchronously disabled via disable iff",
      });
      for (const SvaPropAttempt& att : aborted) {
        if (att.expect_waiter.IsValid()) {
          ResumeExpectWaiter(att.expect_waiter, nullptr);
        }
      }
      active_sva_history_ = prev_hist;
      continue;
    }

    std::vector<QueuedSvaMatchCall> queued_actions;
    if (!mon.prop_attempts.empty()) {
      std::vector<SvaPropAttempt> attempts = std::move(mon.prop_attempts);
      mon.prop_attempts.clear();
      std::vector<SvaPropAttempt> surviving;
      for (SvaPropAttempt& att : attempts) {
        if (att.root == nullptr) {
          continue;
        }
        const SvaPropEvalStatus st_res = CheckPropAsyncAbort(design, state, *att.root, now);
        if (!DispatchSvaOutcome(a, mon, att, st_res, now, true, queued_actions)) {
          surviving.push_back(std::move(att));
        }
      }
      mon.prop_attempts = std::move(surviving);
    }
    if (!mon.multiclk_attempts.empty()) {
      CheckMultiClkAsyncAborts(design, state, aid, a, mon, now, queued_actions);
    }
    active_sva_history_ = prev_hist;
    FlushPendingSvaMatchCalls(design, state, now);
    for (const QueuedSvaMatchCall& act : queued_actions) {
      ExecSvaActionStmt(design, state, act.stmt, now, &act.locals, nullptr, act.scope,
                        act.scope_path);
    }
  }
}

void Kernel::Impl::CheckAsyncSvaAbortsForSignal(const ir::SimDesign& design, StateBuffer& state,
                                                SignalId sig, uint64_t now) {
  if (sig.IsValid() && sig.Index() < sva_by_async_abort.size()) {
    CheckAsyncSvaAbortsForList(design, state, sva_by_async_abort[sig.Index()], now);
  }
}

void Kernel::Impl::CheckAsyncSvaAbortsForArray(const ir::SimDesign& design, StateBuffer& state,
                                               ArrayId arr, uint64_t now) {
  if (arr.IsValid() && arr.Index() < sva_by_async_abort_array.size()) {
    CheckAsyncSvaAbortsForList(design, state, sva_by_async_abort_array[arr.Index()], now);
  }
}

void Kernel::Impl::EvaluatePendingSvaTicks(const ir::SimDesign& design, StateBuffer& state,
                                           uint64_t now) {
  if (pending_sva_ticks.empty()) {
    return;
  }
  std::vector<uint32_t> ticks = std::move(pending_sva_ticks);
  pending_sva_ticks.clear();
  for (uint32_t aid : ticks) {
    if (aid < pending_sva_tick_queued_.size()) {
      pending_sva_tick_queued_[aid] = 0u;
    }
  }
  const std::vector<Logic4> empty_locs;

  for (uint32_t aid : ticks) {
    if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
      continue;
    }
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    if (!a.extra_clocks.empty()) {
      EvaluateMultiClkSvaTick(design, state, aid, now);
      continue;
    }
    SvaMonitorState& mon = sva_monitors[aid];
    ++mon.cycle;

    const SvaHistoryRing* prev_hist = active_sva_history_;
    active_sva_history_ = LookupClockSvaHistory(a.clock_sig, a.clock_edge);
    const char* kstr = SvaAssertKindStr(a.kind);

    bool disabled = false;
    if (a.disable_iff != nullptr) {
      disabled = EvalExpr(design, state, *a.disable_iff, empty_locs, now, 0).logic.IsTrue();
    }
    if (disabled) {
      if (!mon.prop_attempts.empty()) {
        std::vector<SvaPropAttempt> aborted;
        std::vector<SvaPropAttempt> skipped;
        for (SvaPropAttempt& att : mon.prop_attempts) {
          if (att.skip_tick_time.has_value() && *att.skip_tick_time == now) {
            att.skip_tick_time.reset();
            skipped.push_back(std::move(att));
          } else {
            aborted.push_back(std::move(att));
          }
        }
        mon.prop_attempts = std::move(skipped);
        if (!aborted.empty()) {
          ++assertions_disabled;
          ++MonitorAssertionStats(aid, a).disabled_count;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kDisabled,
              .is_concurrent = true,
              .loc = a.loc,
              .message = "disabled via disable iff",
          });
          for (const SvaPropAttempt& att : aborted) {
            if (att.expect_waiter.IsValid()) {
              ResumeExpectWaiter(att.expect_waiter, nullptr);
            }
          }
        }
      }
      active_sva_history_ = prev_hist;
      continue;
    }

    if (a.event_sequence != nullptr) {
      std::vector<Logic4> init_locs;
      init_locs.reserve(a.local_vars.size());
      for (const ir::LocalSlotMeta& lm : a.local_vars) {
        init_locs.push_back(lm.init_val);
      }
      mon.event_attempts.push_back(MakeSvaSeqState(a.event_sequence.get(), std::move(init_locs)));
      bool matched = false;
      std::erase_if(mon.event_attempts, [&](const auto& attempt) {
        const auto step = StepSvaSeq(design, preponed_state, a, *attempt, now);
        matched |= !step.matches.empty();
        return !step.alive;
      });
      if (matched) {
        mon.last_event_match_time = now;
        for (ProcessId pid : mon.event_waiters) {
          (void)WakeBlockedProcess(pid, ProcWaitKind::kEvent);
        }
        mon.event_waiters.clear();
      }
      active_sva_history_ = prev_hist;
      continue;
    }

    // 1. Step all existing (older) attempts first to preserve exact FIFO evaluation & action order.
    std::vector<QueuedSvaMatchCall> queued_actions;
    std::vector<SvaPropAttempt> surviving;
    if (!mon.prop_attempts.empty()) {
      std::vector<SvaPropAttempt> attempts = std::move(mon.prop_attempts);
      mon.prop_attempts.clear();
      surviving.reserve(attempts.size() + 1u);
      for (SvaPropAttempt& att : attempts) {
        if (att.root == nullptr) {
          continue;
        }
        if (att.skip_tick_time.has_value() && *att.skip_tick_time == now) {
          att.skip_tick_time.reset();
          surviving.push_back(std::move(att));
          continue;
        }
        const SvaPropEvalStatus status =
            StepSvaProp(design, preponed_state, state, a, *att.root, now);
        if (!DispatchSvaOutcome(a, mon, att, status, now, false, queued_actions)) {
          surviving.push_back(std::move(att));
        }
      }
    }

    // 2. Spawn and evaluate the fresh attempt for this clock tick.
    if (a.root_prop != nullptr && !a.is_expect && mon.ctl.enabled) {
      const bool simple_impl =
          a.local_vars.empty() &&
          (a.root_prop->kind == ir::SvaPropNode::Kind::kOverlapImpl ||
           a.root_prop->kind == ir::SvaPropNode::Kind::kNonOverlapImpl) &&
          a.root_prop->seq != nullptr && a.root_prop->seq->kind == ir::SvaSeqNode::Kind::kBool &&
          a.root_prop->seq->expr != nullptr && a.root_prop->seq->match_items.empty();
      if (simple_impl) {
        // Evaluate boolean antecedent ONCE: zero heap allocations when false, and pre-consumed
        // `SvaPropRuntimeState` when true so side-effecting antecedents never evaluate twice.
        const EvalVal ante_v =
            EvalExpr(design, preponed_state, *a.root_prop->seq->expr, empty_locs, now, 0);
        AssertionStats& stats = MonitorAssertionStats(aid, a);
        ++stats.attempts;
        if (!ante_v.logic.IsTrue()) {
          if (a.kind != ir::AssertKind::kCover) {
            ++assertions_vacuous;
            ++stats.vacuous_pass_count;
            if (trace_vacuous_asserts_) {
              RecordAssertionEvent(AssertionEvent{
                  .time = now,
                  .cycle = mon.cycle,
                  .label = a.label,
                  .kind = kstr,
                  .outcome = AssertionOutcome::kVacuous,
                  .is_concurrent = true,
                  .loc = a.loc,
                  .message = "vacuous pass (antecedent false)",
              });
            }
            if (mon.ctl.pass_vacuous_enabled && a.pass_stmt != nullptr) {
              ++stats.pass_action_count;
              queued_actions.push_back(QueuedSvaMatchCall{.stmt = a.pass_stmt.get(),
                                                          .locals = {},
                                                          .scope = a.scope,
                                                          .scope_path = a.hier_scope_path});
            }
          }
        } else {
          auto root = std::make_unique<SvaPropRuntimeState>();
          root->node = a.root_prop.get();
          root->ante_ever_matched = true;
          SvaPropAttempt fresh;
          fresh.start_cycle = mon.cycle;
          fresh.start_time = now;
          if (a.root_prop->kind == ir::SvaPropNode::Kind::kOverlapImpl) {
            root->subs.push_back(std::unique_ptr<SvaPropRuntimeState>(
                MakeSvaPropState(a.root_prop->rhs.get(), {}).release()));
            fresh.root = SvaPropRuntimePtr(root.release());
            const SvaPropEvalStatus status =
                StepSvaProp(design, preponed_state, state, a, *fresh.root, now);
            if (!DispatchSvaOutcome(a, mon, fresh, status, now, false, queued_actions)) {
              surviving.push_back(std::move(fresh));
            }
          } else {
            // `|=>` defers consequent evaluation until the NEXT clock tick.
            root->pending_next_conseq.emplace_back();
            fresh.root = SvaPropRuntimePtr(root.release());
            surviving.push_back(std::move(fresh));
          }
        }
      } else {
        std::vector<Logic4> init_locs;
        init_locs.reserve(a.local_vars.size());
        for (const ir::LocalSlotMeta& lm : a.local_vars) {
          init_locs.push_back(lm.init_val);
        }
        SvaPropAttempt fresh;
        fresh.start_cycle = mon.cycle;
        fresh.start_time = now;
        fresh.root = MakeSvaPropState(a.root_prop.get(), std::move(init_locs));
        ++MonitorAssertionStats(aid, a).attempts;
        const SvaPropEvalStatus status =
            StepSvaProp(design, preponed_state, state, a, *fresh.root, now);
        if (!DispatchSvaOutcome(a, mon, fresh, status, now, false, queued_actions)) {
          surviving.push_back(std::move(fresh));
        }
      }
    }
    mon.prop_attempts = std::move(surviving);

    active_sva_history_ = prev_hist;
    FlushPendingSvaMatchCalls(design, state, now);
    for (const QueuedSvaMatchCall& act : queued_actions) {
      ExecSvaActionStmt(design, state, act.stmt, now, &act.locals, nullptr, act.scope,
                        act.scope_path);
    }
  }
  fired_sva_clocks.clear();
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
        const ir::IrStmt* fail_s = att.expect_waiter.IsValid()
                                       ? GetExpectActions(att.expect_stmt).fail_stmt
                                       : a.fail_stmt.get();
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
