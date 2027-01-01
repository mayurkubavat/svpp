// =============================================================================
// kernel_regions_assert.cpp — IEEE §16.3–16.4 Immediate & Deferred Asserts
// =============================================================================

/// @file kernel_regions_assert.cpp
/// @brief Implements IEEE 1800-2023 §16.3–16.4 immediate, observed-deferred
///        (`assert #0`), and final-deferred (`assert final`) assertion execution
///        and process glitch-flushing.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

// =============================================================================
// 1. IEEE 1800-2023 §16.3–16.4 Immediate & Deferred Assertion Execution
// =============================================================================

void Kernel::Impl::FlushDeferredAssertionsForProcess(ProcessId pid) {
  auto erase_for = [&](std::vector<DeferredAssertEntry>& q) {
    std::erase_if(q, [&](const DeferredAssertEntry& e) { return e.owner_proc == pid; });
  };
  erase_for(observed_deferred_asserts);
  erase_for(final_deferred_asserts);
}

void Kernel::Impl::ExecImmediateOrDeferredAssert(const ir::SimDesign& design, StateBuffer& state,
                                                 ProcessId pid, const ir::IrStmt* cur_stmt,
                                                 const ir::AssertIrStmt& node, uint64_t now) {
  const std::string resolved_label =
      node.label.empty() ? fmt::format("{}_assert_L{}",
                                       node.defer_kind == ir::AssertDeferKind::kObserved ? "def0"
                                       : node.defer_kind == ir::AssertDeferKind::kFinal  ? "final"
                                                                                         : "imm",
                                       cur_stmt->loc.line)
                         : node.label;
  const SvaControlState ctl = GetImmAssertControl(node, resolved_label);
  if (!ctl.enabled) {
    return;
  }

  const EvalVal c = EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
  const bool ok = c.logic.IsTrue();

  if (node.defer_kind != ir::AssertDeferKind::kImmediate) {
    DeferredAssertEntry entry{
        .owner_proc = pid,
        .scope = ActiveScopeId(design),
        .subprogram_full_path = std::string(current_subprogram_full_path_),
        .time = now,
        .stmt = cur_stmt,
        .passed = ok,
        .evaluated_text = c.logic.FormatCompactSv(),
        .locals_snapshot = procs[pid.Index()].locals,
    };
    // §16.4: Evaluate by-value arguments along with the assertion expression.
    // The actual output and severity effects remain deferred until reporting.
    const ir::IrStmt* action = ok ? node.pass_stmt.get() : node.fail_stmt.get();
    if (action != nullptr) {
      if (const auto* display = std::get_if<ir::DisplayIrStmt>(&action->node)) {
        std::vector<Logic4> scratch_locals = entry.locals_snapshot;
        const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &scratch_locals);
        entry.sampled_display = FormatDisplay(design, state, *display, scratch_locals, now);
      }
    }
    procs[pid.Index()].last_deferred_assert_time = now;
    if (node.defer_kind == ir::AssertDeferKind::kObserved) {
      observed_deferred_asserts.push_back(std::move(entry));
    } else {
      final_deferred_asserts.push_back(std::move(entry));
    }
    return;
  }

  const char* kstr = "assert";
  if (node.kind == ir::AssertKind::kAssume) {
    kstr = "assume";
  } else if (node.kind == ir::AssertKind::kCover) {
    kstr = "cover";
  }
  AssertionStats& stats = EnsureAssertionStats(resolved_label, kstr, false);
  ++stats.attempts;
  const bool has_fail_action = (node.fail_stmt != nullptr);
  AssertionOutcome outcome = AssertionOutcome::kPass;
  if (node.kind == ir::AssertKind::kCover) {
    outcome = ok ? AssertionOutcome::kCover : AssertionOutcome::kVacuous;
    if (ok) {
      ++assertions_covered;
      ++stats.cover_count;
    }
  } else if (ok) {
    outcome = AssertionOutcome::kPass;
    ++assertions_passed;
    ++stats.nonvacuous_pass_count;
  } else {
    outcome = AssertionOutcome::kFail;
    ++assertions_failed;
    if (!has_fail_action) {
      ++assertions_failed_unhandled;
    }
    ++stats.fail_count;
  }
  if (outcome == AssertionOutcome::kFail || NeedsNonFailAssertionEvent()) {
    RecordAssertionEvent(AssertionEvent{
        .time = now,
        .cycle = 0,
        .scope = node.scope.IsValid() ? node.scope : ActiveScopeId(design),
        .label = resolved_label,
        .kind = kstr,
        .outcome = outcome,
        .is_concurrent = false,
        .has_fail_action = has_fail_action,
        .loc = cur_stmt->loc,
        .message =
            ok ? fmt::format("({}) passed", node.cond_text)
               : fmt::format("({}) failed (evaluated {})", node.cond_text, c.logic.FormatCompactSv()),
    });
  } else {
    ++dropped_nonfail_assertion_events_;
  }
  if (ok) {
    if (ctl.pass_nonvacuous_enabled && node.pass_stmt != nullptr) {
      ++stats.pass_action_count;
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.pass_stmt.get()});
    }
  } else if (ctl.fail_enabled && node.fail_stmt != nullptr) {
    ++stats.fail_action_count;
    procs[pid.Index()].frames.push_back(
        ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.fail_stmt.get()});
  }
}

void Kernel::Impl::FlushObservedDeferredAsserts(const ir::SimDesign& design, StateBuffer& state,
                                                uint64_t now) {
  if (observed_deferred_asserts.empty()) {
    return;
  }
  std::vector<DeferredAssertEntry> entries = std::move(observed_deferred_asserts);
  observed_deferred_asserts.clear();

  for (const DeferredAssertEntry& e : entries) {
    if (e.stmt == nullptr) {
      continue;
    }
    const auto* as = ir::GetBoxedIf<ir::AssertIrStmt>(e.stmt->node);
    if (as == nullptr) {
      continue;
    }
    const std::string resolved_label =
        as->label.empty() ? fmt::format("def0_assert_L{}", e.stmt->loc.line) : as->label;
    const SvaControlState ctl = GetImmAssertControl(*as, resolved_label);
    const char* kstr = "assert";
    if (as->kind == ir::AssertKind::kAssume) {
      kstr = "assume";
    } else if (as->kind == ir::AssertKind::kCover) {
      kstr = "cover";
    }
    AssertionStats& stats = EnsureAssertionStats(resolved_label, kstr, false);
    ++stats.attempts;
    const bool has_fail_action = (as->fail_stmt != nullptr);
    AssertionOutcome outcome = AssertionOutcome::kPass;
    if (as->kind == ir::AssertKind::kCover) {
      outcome = e.passed ? AssertionOutcome::kCover : AssertionOutcome::kVacuous;
      if (e.passed) {
        ++assertions_covered;
        ++stats.cover_count;
      }
    } else if (e.passed) {
      outcome = AssertionOutcome::kPass;
      ++assertions_passed;
      ++stats.nonvacuous_pass_count;
    } else {
      outcome = AssertionOutcome::kFail;
      ++assertions_failed;
      if (!has_fail_action) {
        ++assertions_failed_unhandled;
      }
      ++stats.fail_count;
    }
    if (outcome == AssertionOutcome::kFail || NeedsNonFailAssertionEvent()) {
      RecordAssertionEvent(AssertionEvent{
          .time = now,
          .cycle = 0,
          .scope = as->scope.IsValid() ? as->scope : e.scope,
          .label = resolved_label,
          .kind = kstr,
          .outcome = outcome,
          .is_concurrent = false,
          .has_fail_action = has_fail_action,
          .loc = e.stmt->loc,
          .message = e.passed ? fmt::format("({}) passed (deferred #0)", as->cond_text)
                              : fmt::format("({}) failed (deferred #0, evaluated {})",
                                            as->cond_text, e.evaluated_text),
      });
    } else {
      ++dropped_nonfail_assertion_events_;
    }
    const bool allow_act = e.passed ? ctl.pass_nonvacuous_enabled : ctl.fail_enabled;
    const ir::IrStmt* act = e.passed ? as->pass_stmt.get() : as->fail_stmt.get();
    if (allow_act && act != nullptr) {
      if (e.passed) {
        ++stats.pass_action_count;
      } else {
        ++stats.fail_action_count;
      }
      ExecSvaActionStmt(design, state, act, now, &e.locals_snapshot, &e.sampled_display, e.scope,
                        e.subprogram_full_path);
    }
  }
}

void Kernel::Impl::FlushFinalDeferredAsserts(const ir::SimDesign& design, StateBuffer& state,
                                             uint64_t now) {
  if (final_deferred_asserts.empty()) {
    return;
  }
  std::vector<DeferredAssertEntry> entries = std::move(final_deferred_asserts);
  final_deferred_asserts.clear();

  for (const DeferredAssertEntry& e : entries) {
    if (e.stmt == nullptr) {
      continue;
    }
    const auto* as = ir::GetBoxedIf<ir::AssertIrStmt>(e.stmt->node);
    if (as == nullptr) {
      continue;
    }
    const std::string resolved_label =
        as->label.empty() ? fmt::format("final_assert_L{}", e.stmt->loc.line) : as->label;
    const SvaControlState ctl = GetImmAssertControl(*as, resolved_label);
    const char* kstr = "assert";
    if (as->kind == ir::AssertKind::kAssume) {
      kstr = "assume";
    } else if (as->kind == ir::AssertKind::kCover) {
      kstr = "cover";
    }
    AssertionStats& stats = EnsureAssertionStats(resolved_label, kstr, false);
    ++stats.attempts;
    const bool has_fail_action = (as->fail_stmt != nullptr);
    AssertionOutcome outcome = AssertionOutcome::kPass;
    if (as->kind == ir::AssertKind::kCover) {
      outcome = e.passed ? AssertionOutcome::kCover : AssertionOutcome::kVacuous;
      if (e.passed) {
        ++assertions_covered;
        ++stats.cover_count;
      }
    } else if (e.passed) {
      outcome = AssertionOutcome::kPass;
      ++assertions_passed;
      ++stats.nonvacuous_pass_count;
    } else {
      outcome = AssertionOutcome::kFail;
      ++assertions_failed;
      if (!has_fail_action) {
        ++assertions_failed_unhandled;
      }
      ++stats.fail_count;
    }
    if (outcome == AssertionOutcome::kFail || NeedsNonFailAssertionEvent()) {
      RecordAssertionEvent(AssertionEvent{
          .time = now,
          .cycle = 0,
          .scope = as->scope.IsValid() ? as->scope : e.scope,
          .label = resolved_label,
          .kind = kstr,
          .outcome = outcome,
          .is_concurrent = false,
          .has_fail_action = has_fail_action,
          .loc = e.stmt->loc,
          .message = e.passed ? fmt::format("({}) passed (deferred final)", as->cond_text)
                              : fmt::format("({}) failed (deferred final, evaluated {})",
                                            as->cond_text, e.evaluated_text),
      });
    } else {
      ++dropped_nonfail_assertion_events_;
    }
    const bool allow_act = e.passed ? ctl.pass_nonvacuous_enabled : ctl.fail_enabled;
    const ir::IrStmt* act = e.passed ? as->pass_stmt.get() : as->fail_stmt.get();
    if (allow_act && act != nullptr) {
      if (e.passed) {
        ++stats.pass_action_count;
      } else {
        ++stats.fail_action_count;
      }
      ExecSvaActionStmt(design, state, act, now, &e.locals_snapshot, &e.sampled_display, e.scope,
                        e.subprogram_full_path);
    }
  }
}

}  // namespace svpp::sim
