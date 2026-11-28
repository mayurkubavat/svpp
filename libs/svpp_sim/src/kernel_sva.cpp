#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ranges>
#include <sstream>
#include <unordered_set>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::RecordAssertionEvent(AssertionEvent ev) {
  if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
    owner_kernel_->hook_->OnAssertionEvent(ev);
  }
  assertion_events.push_back(std::move(ev));
}

void Kernel::Impl::ExecSvaActionStmt(const ir::SimDesign& design, StateBuffer& state,
                                     const ir::IrStmt* stmt, uint64_t now) {
  if (stmt == nullptr) {
    return;
  }
  const std::vector<Logic4> empty_locs;
  if (const auto* disp = std::get_if<ir::DisplayIrStmt>(&stmt->node); disp != nullptr) {
    stdout_buf += FormatDisplay(design, state, *disp, empty_locs, now);
    if (disp->kind == ir::DisplayKind::kFatal) {
      stop_requested = true;
    }
  } else if (const auto* blk = std::get_if<ir::BlockIrStmt>(&stmt->node); blk != nullptr) {
    for (const ir::IrStmtPtr& s : blk->stmts) {
      ExecSvaActionStmt(design, state, s.get(), now);
    }
  } else if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&stmt->node); asgn != nullptr) {
    std::vector<Logic4> locs;
    const EvalVal rv = EvalExpr(design, state, *asgn->rhs, locs, now, 0, asgn->lhs.width);
    CommitBlockingLvalue(design, state, asgn->lhs, rv.logic, locs, now, ProcessId::Invalid());
  }
}

void Kernel::Impl::EvaluatePendingSvaTicks(const ir::SimDesign& design, StateBuffer& state,
                                           uint64_t now) {
  if (pending_sva_ticks.empty()) {
    return;
  }
  std::vector<uint32_t> ticks = std::move(pending_sva_ticks);
  pending_sva_ticks.clear();
  const std::vector<Logic4> empty_locs;

  for (uint32_t aid : ticks) {
    if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
      continue;
    }
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    SvaMonitorState& mon = sva_monitors[aid];
    ++mon.cycle;

    active_sva_history_ = &mon.history;
    const char* kstr = "assert";
    if (a.kind == ir::AssertKind::kAssume) {
      kstr = "assume";
    } else if (a.kind == ir::AssertKind::kCover) {
      kstr = "cover";
    }

    // Check `disable iff` using preponed sampled values (IEEE 1800 §16.12.1).
    bool disabled = false;
    if (a.disable_iff != nullptr) {
      const EvalVal dv = EvalExpr(design, preponed_state, *a.disable_iff, empty_locs, now, 0);
      disabled = dv.logic.IsTrue();
    }
    if (disabled) {
      if (!mon.attempts.empty()) {
        mon.attempts.clear();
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
      }
      mon.history.push_back(preponed_state);
      if (mon.history.size() > 64u) {
        mon.history.pop_front();
      }
      active_sva_history_ = nullptr;
      continue;
    }

    // Spawn a fresh attempt at this clock tick.
    SvaAttempt fresh;
    fresh.start_cycle = mon.cycle;
    fresh.start_time = now;
    if (a.implication == ir::SvaImplication::kNone) {
      if (!a.consequent.empty()) {
        fresh.ante_ever_matched = true;
        fresh.frontier.push_back(SvaNfaState{
            .in_consequent = true,
            .step_idx = 0,
            .wait_min = a.consequent[0].min_delay,
            .wait_max = a.consequent[0].max_delay,
        });
      }
    } else if (!a.antecedent.empty()) {
      fresh.frontier.push_back(SvaNfaState{
          .in_consequent = false,
          .step_idx = 0,
          .wait_min = a.antecedent[0].min_delay,
          .wait_max = a.antecedent[0].max_delay,
      });
    }
    if (!fresh.frontier.empty()) {
      mon.attempts.push_back(std::move(fresh));
    }

    // Advance every live attempt across this clock tick (NFA frontier expansion).
    std::vector<SvaAttempt> surviving;
    for (SvaAttempt& att : mon.attempts) {
      bool attempt_passed = false;
      std::vector<SvaNfaState> next_frontier;
      std::vector<SvaNfaState> work = std::move(att.frontier);

      for (size_t wi = 0; wi < work.size(); ++wi) {
        const SvaNfaState st = work[wi];
        const auto& seq = st.in_consequent ? a.consequent : a.antecedent;
        if (st.step_idx >= seq.size()) {
          continue;
        }

        // If this state can STILL wait to evaluate at a future cycle, preserve a decremented
        // copy.
        if (st.wait_max > 0u) {
          next_frontier.push_back(SvaNfaState{
              .in_consequent = st.in_consequent,
              .step_idx = st.step_idx,
              .wait_min = (st.wait_min > 0u) ? (st.wait_min - 1u) : 0u,
              .wait_max = st.wait_max - 1u,
          });
        }

        // If `wait_min == 0`, evaluate `seq[st.step_idx]` at this cycle!
        if (st.wait_min == 0u) {
          const EvalVal ev =
              EvalExpr(design, preponed_state, *seq[st.step_idx].expr, empty_locs, now, 0);
          if (ev.logic.IsTrue()) {
            const uint32_t next_idx = st.step_idx + 1u;
            if (next_idx < seq.size()) {
              const uint32_t dmin = seq[next_idx].min_delay;
              const uint32_t dmax = seq[next_idx].max_delay;
              if (dmin == 0u) {
                // Zero-delay `##0` evaluates in the SAME cycle.
                work.push_back(SvaNfaState{
                    .in_consequent = st.in_consequent,
                    .step_idx = next_idx,
                    .wait_min = 0,
                    .wait_max = 0,
                });
                if (dmax > 0u) {
                  next_frontier.push_back(SvaNfaState{
                      .in_consequent = st.in_consequent,
                      .step_idx = next_idx,
                      .wait_min = 0,
                      .wait_max = dmax - 1u,
                  });
                }
              } else {
                next_frontier.push_back(SvaNfaState{
                    .in_consequent = st.in_consequent,
                    .step_idx = next_idx,
                    .wait_min = dmin - 1u,
                    .wait_max = dmax - 1u,
                });
              }
            } else if (!st.in_consequent) {
              // Antecedent matched! Transition into consequent (`|->` same cycle, `|=>` next).
              att.ante_ever_matched = true;
              if (a.consequent.empty()) {
                attempt_passed = true;
              } else if (a.implication == ir::SvaImplication::kOverlap) {
                work.push_back(SvaNfaState{
                    .in_consequent = true,
                    .step_idx = 0,
                    .wait_min = a.consequent[0].min_delay,
                    .wait_max = a.consequent[0].max_delay,
                });
              } else {
                next_frontier.push_back(SvaNfaState{
                    .in_consequent = true,
                    .step_idx = 0,
                    .wait_min = a.consequent[0].min_delay,
                    .wait_max = a.consequent[0].max_delay,
                });
              }
            } else {
              // Consequent sequence completed!
              attempt_passed = true;
            }
          }
        }
      }

      if (attempt_passed) {
        if (a.kind == ir::AssertKind::kCover) {
          ++assertions_covered;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kCover,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("covered (started cycle {})", att.start_cycle),
          });
        } else {
          ++assertions_passed;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kPass,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("passed (started cycle {})", att.start_cycle),
          });
        }
        ExecSvaActionStmt(design, state, a.pass_stmt.get(), now);
      } else if (!next_frontier.empty()) {
        att.frontier = std::move(next_frontier);
        surviving.push_back(std::move(att));
      } else if (!att.ante_ever_matched && a.implication != ir::SvaImplication::kNone) {
        if (a.kind != ir::AssertKind::kCover) {
          ++assertions_vacuous;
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
      } else if (a.kind != ir::AssertKind::kCover) {
        ++assertions_failed;
        RecordAssertionEvent(AssertionEvent{
            .time = now,
            .cycle = mon.cycle,
            .label = a.label,
            .kind = kstr,
            .outcome = AssertionOutcome::kFail,
            .is_concurrent = true,
            .loc = a.loc,
            .message = fmt::format("assertion '{}' failed at t={} cycle={} (started cycle {})",
                                   a.label, now, mon.cycle, att.start_cycle),
        });
        ExecSvaActionStmt(design, state, a.fail_stmt.get(), now);
      }
    }
    mon.attempts = std::move(surviving);

    mon.history.push_back(preponed_state);
    if (mon.history.size() > 64u) {
      mon.history.pop_front();
    }
    active_sva_history_ = nullptr;
  }
}

}  // namespace svpp::sim
