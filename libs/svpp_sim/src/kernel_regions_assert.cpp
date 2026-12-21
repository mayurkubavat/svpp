// =============================================================================
// kernel_regions_assert.cpp — Sample-Clock Scan & IEEE §16.4 Deferred Asserts
// =============================================================================

/// @file kernel_regions_assert.cpp
/// @brief Implements program/SVA runtime initialization
///        (`InitProgramAndSvaRuntime`), AST scanning for sampled-value clocks
///        and gated `$past` sites (`$past`/`$rose`/`$fell`/`$stable`/`$changed`),
///        and IEEE 1800-2023 §16.4 immediate, observed-deferred (`assert #0`),
///        and final-deferred (`assert final`) assertion execution and process
///        glitch-flushing.

#include <fmt/format.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr size_t kMinSvaHistoryDepth = 64u;
constexpr size_t kDynamicSvaHistoryDepth = 4096u;

uint64_t MakeSampleClockKeyLocal(SignalId sig, ir::IrEdge edge) noexcept {
  return (static_cast<uint64_t>(sig.raw) << 2u) | static_cast<uint64_t>(edge);
}

struct SampleClockScanCtx {
  std::vector<std::vector<ir::IrEdge>>& table;
  size_t& max_history_depth;
  std::vector<detail::GatedPastSite>& gated_sites;
  std::unordered_map<uint64_t, std::vector<size_t>>& gated_by_clock;
  std::unordered_map<const ir::SysFuncIrExpr*, size_t>& gated_by_node;
};

void RegisterSampleClock(std::vector<std::vector<ir::IrEdge>>& table, SignalId sig,
                         ir::IrEdge edge) {
  if (!sig.IsValid() || sig.Index() >= table.size()) {
    return;
  }
  auto& edges = table[sig.Index()];
  if (std::ranges::find(edges, edge) == edges.end()) {
    edges.push_back(edge);
  }
}

void ScanExprSampleClocks(const ir::IrExpr* expr, SampleClockScanCtx& ctx, SignalId cur_clk,
                          ir::IrEdge cur_edge) {
  if (expr == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          const SignalId eff_clk = node.clock_sig.IsValid() ? node.clock_sig : cur_clk;
          const ir::IrEdge eff_edge = node.clock_sig.IsValid() ? node.clock_edge : cur_edge;
          if (node.clock_sig.IsValid()) {
            RegisterSampleClock(ctx.table, node.clock_sig, node.clock_edge);
          }
          if (node.kind == ir::SysFuncKind::kPast) {
            size_t site_depth = kMinSvaHistoryDepth;
            if (node.args.size() >= 2u && node.args[1] != nullptr) {
              if (const auto* ce = std::get_if<ir::ConstExpr>(&node.args[1]->node); ce != nullptr) {
                const uint64_t n = std::max<uint64_t>(1u, ce->value.ToU64().value_or(1u));
                const size_t needed = static_cast<size_t>(std::min<uint64_t>(n + 2u, 1'048'576u));
                site_depth = std::max(site_depth, needed);
                ctx.max_history_depth = std::max(ctx.max_history_depth, needed);
              } else {
                site_depth = std::max(site_depth, kDynamicSvaHistoryDepth);
                ctx.max_history_depth = std::max(ctx.max_history_depth, kDynamicSvaHistoryDepth);
              }
            }
            if (node.args.size() >= 3u && node.args[2] != nullptr && eff_clk.IsValid() &&
                !ctx.gated_by_node.contains(&node)) {
              RegisterSampleClock(ctx.table, eff_clk, eff_edge);
              const uint64_t key = MakeSampleClockKeyLocal(eff_clk, eff_edge);
              const size_t idx = ctx.gated_sites.size();
              ctx.gated_sites.push_back(detail::GatedPastSite{
                  .node = &node,
                  .clock_key = key,
                  .max_depth = site_depth,
                  .values = {},
              });
              ctx.gated_by_clock[key].push_back(idx);
              ctx.gated_by_node.emplace(&node, idx);
            }
          }
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          ScanExprSampleClocks(node.rhs.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          ScanExprSampleClocks(node.operand.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          ScanExprSampleClocks(node.lhs.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.rhs.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.then_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.else_expr.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                             std::is_same_v<T, ir::ReplicateIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            ScanExprSampleClocks(p.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          ScanExprSampleClocks(node.base.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.lsb_expr.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          ScanExprSampleClocks(node.operand.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge);
          }
        }
      },
      expr->node);
}

void ScanStmtSampleClocks(const ir::IrStmt* stmt, SampleClockScanCtx& ctx, SignalId cur_clk,
                          ir::IrEdge cur_edge) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            ScanStmtSampleClocks(s.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          ScanExprSampleClocks(node.rhs.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.then_branch.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.else_branch.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          ScanExprSampleClocks(node.selector.get(), ctx, cur_clk, cur_edge);
          for (const ir::CaseIrItem& it : node.items) {
            ScanStmtSampleClocks(it.body.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::WaitCondIrStmt>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::CycleDelayIrStmt> ||
                             std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          SignalId next_clk = cur_clk;
          ir::IrEdge next_edge = cur_edge;
          for (const ir::Sensitivity& ev : node.events) {
            if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
                ev.edge == ir::IrEdge::kEdge) {
              RegisterSampleClock(ctx.table, ev.signal, ev.edge);
              next_clk = ev.signal;
              next_edge = ev.edge;
            }
          }
          ScanStmtSampleClocks(node.body.get(), ctx, next_clk, next_edge);
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.pass_stmt.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.fail_stmt.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& b : node.branches) {
            ScanStmtSampleClocks(b.get(), ctx, cur_clk, cur_edge);
          }
        }
      },
      stmt->node);
}

void ScanSvaSeqSampleClocks(const ir::SvaSeqNode* seq, SampleClockScanCtx& ctx, SignalId cur_clk,
                            ir::IrEdge cur_edge) {
  if (seq == nullptr) {
    return;
  }
  if (seq->kind == ir::SvaSeqNode::Kind::kClocked && seq->clock.sig.IsValid()) {
    cur_clk = seq->clock.sig;
    cur_edge = seq->clock.edge;
  }
  ScanExprSampleClocks(seq->expr.get(), ctx, cur_clk, cur_edge);
  for (const ir::SvaLocalAssignIr& mi : seq->match_items) {
    ScanExprSampleClocks(mi.rhs.get(), ctx, cur_clk, cur_edge);
  }
  ScanSvaSeqSampleClocks(seq->lhs.get(), ctx, cur_clk, cur_edge);
  ScanSvaSeqSampleClocks(seq->rhs.get(), ctx, cur_clk, cur_edge);
}

void ScanSvaPropSampleClocks(const ir::SvaPropNode* prop, SampleClockScanCtx& ctx, SignalId cur_clk,
                             ir::IrEdge cur_edge) {
  if (prop == nullptr) {
    return;
  }
  if (prop->kind == ir::SvaPropNode::Kind::kClocked && prop->clock.sig.IsValid()) {
    cur_clk = prop->clock.sig;
    cur_edge = prop->clock.edge;
  }
  ScanSvaSeqSampleClocks(prop->seq.get(), ctx, cur_clk, cur_edge);
  ScanExprSampleClocks(prop->cond.get(), ctx, cur_clk, cur_edge);
  ScanSvaPropSampleClocks(prop->lhs.get(), ctx, cur_clk, cur_edge);
  ScanSvaPropSampleClocks(prop->rhs.get(), ctx, cur_clk, cur_edge);
}

}  // namespace

// =============================================================================
// 1. Program Scope, SVA Async-Abort & Sampled-Clock Runtime Initialization
// =============================================================================

void Kernel::Impl::InitProgramAndSvaRuntime(const ir::SimDesign& design) {
  program_scope_exited.assign(design.scopes.size(), false);
  all_program_scopes.clear();
  for (const ir::SimScope& sc : design.scopes) {
    if (sc.is_program) {
      all_program_scopes.push_back(sc.id);
    }
  }

  for (size_t i = 0; i < design.processes.size() && i < procs.size(); ++i) {
    const ir::SimProcess& proc = design.processes[i];
    procs[i].is_reactive = proc.is_reactive;
    if (proc.scope.IsValid() && proc.scope.Index() < design.scopes.size() &&
        design.scopes[proc.scope.Index()].is_program) {
      procs[i].program_scope = proc.scope;
    }
  }

  sva_by_async_abort.assign(design.signals.size(), {});
  tracked_sample_clocks.assign(design.signals.size(), {});
  sva_history_limit_ = kMinSvaHistoryDepth;
  gated_past_sites.clear();
  gated_past_by_clock.clear();
  gated_past_by_node.clear();
  SampleClockScanCtx scan_ctx{
      .table = tracked_sample_clocks,
      .max_history_depth = sva_history_limit_,
      .gated_sites = gated_past_sites,
      .gated_by_clock = gated_past_by_clock,
      .gated_by_node = gated_past_by_node,
  };

  for (uint32_t i = 0; i < design.assertions.size(); ++i) {
    const ir::SimConcurrentAssert& a = design.assertions[i];
    if (a.clock_sig.IsValid()) {
      RegisterSampleClock(tracked_sample_clocks, a.clock_sig, a.clock_edge);
    }
    for (const ir::SvaClockEvent& ec : a.extra_clocks) {
      RegisterSampleClock(tracked_sample_clocks, ec.sig, ec.edge);
    }
    ScanSvaPropSampleClocks(a.root_prop.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanSvaSeqSampleClocks(a.event_sequence.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanStmtSampleClocks(a.pass_stmt.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanStmtSampleClocks(a.fail_stmt.get(), scan_ctx, a.clock_sig, a.clock_edge);
    auto reg_abort = [&](SignalId s) {
      if (s.IsValid() && s.Index() < sva_by_async_abort.size()) {
        auto& vec = sva_by_async_abort[s.Index()];
        if (std::ranges::find(vec, i) == vec.end()) {
          vec.push_back(i);
        }
      }
    };
    for (SignalId s : a.disable_signals) {
      reg_abort(s);
    }
    for (SignalId s : a.async_abort_signals) {
      reg_abort(s);
    }
  }

  for (const ir::SimClockingBlock& cb : design.clockings) {
    if (cb.clock_sig.IsValid()) {
      RegisterSampleClock(tracked_sample_clocks, cb.clock_sig, cb.clock_edge);
    }
  }
  for (const ir::SimProcess& proc : design.processes) {
    ScanStmtSampleClocks(proc.body.get(), scan_ctx, SignalId::Invalid(), ir::IrEdge::kPosedge);
    ScanExprSampleClocks(proc.cont_rhs.get(), scan_ctx, SignalId::Invalid(), ir::IrEdge::kPosedge);
  }
  for (const ir::SimSubprogram& sub : design.subprograms) {
    for (const ir::IrStmtPtr& st : sub.body) {
      ScanStmtSampleClocks(st.get(), scan_ctx, SignalId::Invalid(), ir::IrEdge::kPosedge);
    }
  }
}

// =============================================================================
// 2. IEEE 1800-2023 §16.3–16.4 Immediate & Deferred Assertion Execution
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
        entry.sampled_display = FormatDisplay(design, state, *display, entry.locals_snapshot, now);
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
    ++stats.fail_count;
  }
  RecordAssertionEvent(AssertionEvent{
      .time = now,
      .cycle = 0,
      .label = resolved_label,
      .kind = kstr,
      .outcome = outcome,
      .is_concurrent = false,
      .loc = cur_stmt->loc,
      .message =
          ok ? fmt::format("({}) passed", node.cond_text)
             : fmt::format("({}) failed (evaluated {})", node.cond_text, c.logic.FormatCompactSv()),
  });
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
    const auto* as = std::get_if<ir::AssertIrStmt>(&e.stmt->node);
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
      ++stats.fail_count;
    }
    RecordAssertionEvent(AssertionEvent{
        .time = now,
        .cycle = 0,
        .label = resolved_label,
        .kind = kstr,
        .outcome = outcome,
        .is_concurrent = false,
        .loc = e.stmt->loc,
        .message = e.passed ? fmt::format("({}) passed (deferred #0)", as->cond_text)
                            : fmt::format("({}) failed (deferred #0, evaluated {})", as->cond_text,
                                          e.evaluated_text),
    });
    const bool allow_act = e.passed ? ctl.pass_nonvacuous_enabled : ctl.fail_enabled;
    const ir::IrStmt* act = e.passed ? as->pass_stmt.get() : as->fail_stmt.get();
    if (allow_act && act != nullptr) {
      if (e.passed) {
        ++stats.pass_action_count;
      } else {
        ++stats.fail_action_count;
      }
      ExecSvaActionStmt(design, state, act, now, &e.locals_snapshot, &e.sampled_display);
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
    const auto* as = std::get_if<ir::AssertIrStmt>(&e.stmt->node);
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
      ++stats.fail_count;
    }
    RecordAssertionEvent(AssertionEvent{
        .time = now,
        .cycle = 0,
        .label = resolved_label,
        .kind = kstr,
        .outcome = outcome,
        .is_concurrent = false,
        .loc = e.stmt->loc,
        .message = e.passed ? fmt::format("({}) passed (deferred final)", as->cond_text)
                            : fmt::format("({}) failed (deferred final, evaluated {})",
                                          as->cond_text, e.evaluated_text),
    });
    const bool allow_act = e.passed ? ctl.pass_nonvacuous_enabled : ctl.fail_enabled;
    const ir::IrStmt* act = e.passed ? as->pass_stmt.get() : as->fail_stmt.get();
    if (allow_act && act != nullptr) {
      if (e.passed) {
        ++stats.pass_action_count;
      } else {
        ++stats.fail_action_count;
      }
      ExecSvaActionStmt(design, state, act, now, &e.locals_snapshot, &e.sampled_display);
    }
  }
}

}  // namespace svpp::sim
