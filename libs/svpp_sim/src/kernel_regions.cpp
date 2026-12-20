// =============================================================================
// kernel_regions.cpp — IEEE 1800-2023 §4.4 Stratified Regions, §24 Program & §16.4 Deferred Asserts
// =============================================================================
//
// Implements:
//   - Full §4.4 Reactive / Re-Inactive / Re-NBA region loop with Active loopback
//   - §24 `program` block process routing, `$exit`, and automatic program exit
//   - §16.4 Observed (`assert #0`) & Final (`assert final`) deferred assertions
//     with process re-execution glitch-flushing
//   - §21.2.3 Postponed `$monitor` / `$monitoron` / `$monitoroff`
//   - Sampled-value clock registration for procedural `$past`/`$rose`/`$fell`/`$stable`/`$changed`
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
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

bool IsTimeOnlyExpr(const ir::IrExpr& expr) noexcept {
  if (const auto* sf = std::get_if<ir::SysFuncIrExpr>(&expr.node); sf != nullptr) {
    return sf->kind == ir::SysFuncKind::kTime || sf->kind == ir::SysFuncKind::kStime;
  }
  return false;
}

}  // namespace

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
    // §16.4. Evaluate by-value arguments along with the assertion expression.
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

void Kernel::Impl::HandleMonitorStmt(const ir::DisplayIrStmt& node, ProcessId pid) {
  if (node.kind == ir::DisplayKind::kMonitorOn) {
    active_monitor.enabled = true;
    return;
  }
  if (node.kind == ir::DisplayKind::kMonitorOff) {
    active_monitor.enabled = false;
    return;
  }
  active_monitor.stmt = &node;
  active_monitor.locals_snapshot = procs[pid.Index()].locals;
  active_monitor.last_arg_vals.clear();
  active_monitor.force_next = true;
  active_monitor.enabled = true;
}

void Kernel::Impl::FlushMonitorPostponed(const ir::SimDesign& design, const StateBuffer& state,
                                         uint64_t now) {
  if (active_monitor.stmt == nullptr || !active_monitor.enabled) {
    return;
  }
  std::vector<std::string> cur_vals;
  cur_vals.reserve(active_monitor.stmt->args.size());
  for (const ir::IrExprPtr& arg : active_monitor.stmt->args) {
    if (arg == nullptr || IsTimeOnlyExpr(*arg)) {
      cur_vals.emplace_back();
      continue;
    }
    const EvalVal v = EvalExpr(design, state, *arg, active_monitor.locals_snapshot, now, 0);
    if (v.is_string) {
      cur_vals.push_back(v.str);
    } else {
      cur_vals.push_back(v.logic.FormatCompactSv());
    }
  }
  const bool changed = active_monitor.force_next || cur_vals != active_monitor.last_arg_vals;
  if (changed) {
    stdout_buf +=
        FormatDisplay(design, state, *active_monitor.stmt, active_monitor.locals_snapshot, now);
    active_monitor.last_arg_vals = std::move(cur_vals);
    active_monitor.force_next = false;
  }
}

void Kernel::Impl::ExecProgramExit(const ir::SimDesign& design, ProcessId pid) {
  if (pid.Index() >= procs.size()) {
    return;
  }
  const ScopeId prog_scope = procs[pid.Index()].program_scope;
  if (prog_scope.IsValid() && prog_scope.Index() < program_scope_exited.size()) {
    if (!program_scope_exited[prog_scope.Index()]) {
      program_scope_exited[prog_scope.Index()] = true;
      for (size_t i = 0; i < procs.size(); ++i) {
        if (i < design.processes.size() && design.processes[i].kind == ir::SimProcessKind::kFinal) {
          continue;
        }
        if (procs[i].program_scope == prog_scope && !procs[i].finished) {
          KillProcess(ProcessId(static_cast<uint32_t>(i)));
        }
      }
    }
  } else {
    KillProcess(pid);
  }

  // IEEE 1800 §24.7: when all programs have exited and no design `initial` processes remain live,
  // schedule an implicit `$finish` after the current time slot settles (so Re-NBA, Active
  // loopback, and Postponed `$strobe`/`$monitor`/`assert final` complete cleanly).
  if (all_program_scopes.empty()) {
    return;
  }
  for (ScopeId ps : all_program_scopes) {
    if (ps.Index() < program_scope_exited.size() && !program_scope_exited[ps.Index()]) {
      return;
    }
  }
  bool any_design_initial_alive = false;
  for (size_t i = 0; i < design.processes.size() && i < procs.size(); ++i) {
    if (!design.processes[i].is_reactive &&
        design.processes[i].kind == ir::SimProcessKind::kInitial && !procs[i].finished &&
        !procs[i].killed) {
      any_design_initial_alive = true;
      break;
    }
  }
  if (!any_design_initial_alive) {
    pending_implicit_finish = true;
  }
}

void Kernel::Impl::CheckProgramAutoExit(const ir::SimDesign& design, ProcessId finished_pid) {
  if (finished_pid.Index() >= procs.size() || all_program_scopes.empty()) {
    return;
  }
  const ScopeId prog_scope = procs[finished_pid.Index()].program_scope;
  if (prog_scope.IsValid() && prog_scope.Index() < program_scope_exited.size() &&
      !program_scope_exited[prog_scope.Index()]) {
    for (size_t i = 0; i < design.processes.size() && i < procs.size(); ++i) {
      if (procs[i].program_scope == prog_scope &&
          design.processes[i].kind == ir::SimProcessKind::kInitial && !procs[i].finished &&
          !procs[i].killed) {
        return;
      }
    }
    ExecProgramExit(design, finished_pid);
    return;
  }

  // If a module `initial` finished after all programs already exited, check implicit `$finish`.
  for (ScopeId ps : all_program_scopes) {
    if (ps.Index() < program_scope_exited.size() && !program_scope_exited[ps.Index()]) {
      return;
    }
  }
  for (size_t i = 0; i < design.processes.size() && i < procs.size(); ++i) {
    if (!design.processes[i].is_reactive &&
        design.processes[i].kind == ir::SimProcessKind::kInitial && !procs[i].finished &&
        !procs[i].killed) {
      return;
    }
  }
  pending_implicit_finish = true;
}

bool Kernel::Impl::PollCondWaiters(const ir::SimDesign& design, const StateBuffer& state,
                                   uint64_t now) {
  if (cond_waiters.empty()) {
    return false;
  }
  std::vector<ProcessId> still_waiting;
  still_waiting.reserve(cond_waiters.size());
  bool any_woke = false;
  const std::vector<ProcessId> snap_waiters = std::move(cond_waiters);
  cond_waiters.clear();
  for (const ProcessId wpid : snap_waiters) {
    if (wpid.Index() >= procs.size() || procs[wpid.Index()].killed ||
        procs[wpid.Index()].frames.empty()) {
      continue;
    }
    const ExecFrame& topf = procs[wpid.Index()].frames.back();
    if (topf.kind != ExecFrame::Kind::kStmt || topf.stmt == nullptr) {
      continue;
    }
    const auto* wc = std::get_if<ir::WaitCondIrStmt>(&topf.stmt->node);
    if (wc == nullptr || wc->cond == nullptr) {
      continue;
    }
    const ObjectId saved_this = current_this_;
    const ProcessId saved_proc = current_proc_;
    const auto* saved_metas = current_local_metas_;
    const std::vector<Logic4>* saved_base = current_locals_base_;
    std::vector<uint32_t>* saved_shared = current_shared_cells_;
    current_this_ = procs[wpid.Index()].current_this;
    current_proc_ = wpid;
    current_local_metas_ = ActiveLocalMetasForProc(design, wpid);
    current_locals_base_ = &procs[wpid.Index()].locals;
    current_shared_cells_ = &procs[wpid.Index()].shared_local_cells;
    const EvalVal cv = EvalExpr(design, state, *wc->cond, procs[wpid.Index()].locals, now, 0);
    current_shared_cells_ = saved_shared;
    current_locals_base_ = saved_base;
    current_local_metas_ = saved_metas;
    current_this_ = saved_this;
    current_proc_ = saved_proc;
    if (cv.logic.IsTrue()) {
      if (procs[wpid.Index()].suspended) {
        procs[wpid.Index()].resume_pending = true;
      } else {
        EnqueueActive(wpid);
        any_woke = true;
      }
    } else {
      still_waiting.push_back(wpid);
    }
  }
  cond_waiters = std::move(still_waiting);
  return any_woke;
}

Result<bool> Kernel::Impl::StepReactiveRegionSet(const ir::SimDesign& design, StateBuffer& state,
                                                 uint64_t now,
                                                 const std::filesystem::path& work_dir,
                                                 const RunSliceOpts& slice,
                                                 uint64_t& deltas_this_slice,
                                                 bool& paused_by_step) {
  // 1. REACTIVE REGION (IEEE 1800-2023 §4.4.2.6 — program block processes)
  if (!reactive_queue.empty()) {
    time_slot_settled = false;
    ++delta_count;
    ++current_delta;
    ++deltas_this_slice;
    const uint64_t max_deltas = owner_kernel_->options_.max_deltas_per_time;
    if (max_deltas > 0u && current_delta > max_deltas) {
      return std::unexpected(
          Error::Make(ErrorCode::kWatchdogTimeout,
                      fmt::format("delta-cycle limit ({}) exceeded in Reactive region at time {}",
                                  max_deltas, now)));
    }
    std::vector<ProcessId> wave;
    while (!reactive_queue.empty()) {
      const ProcessId pid = reactive_queue.front();
      reactive_queue.pop_front();
      procs[pid.Index()].queued_active = false;
      wave.push_back(pid);
    }
    for (size_t i = 0; i < wave.size(); ++i) {
      if (CheckExternalStop()) {
        break;
      }
      SVPP_RETURN_IF_ERROR(RunProceduralProcess(design, state, wave[i], now, work_dir));
      if (runtime_error.has_value()) {
        return std::unexpected(*runtime_error);
      }
      if (pending_stop.has_value()) {
        for (size_t k = i + 1u; k < wave.size(); ++k) {
          EnqueueActive(wave[k]);
        }
        break;
      }
      if (stop_requested) {
        break;
      }
    }
    if (!pending_stop.has_value() && slice.max_deltas > 0u &&
        deltas_this_slice >= slice.max_deltas) {
      paused_by_step = true;
    }
    return true;
  }

  // 2. RE-INACTIVE REGION (IEEE 1800-2023 §4.4.2.7 — program `#0` resumptions)
  if (!re_inactive_queue.empty()) {
    while (!re_inactive_queue.empty()) {
      EnqueueActive(re_inactive_queue.front());
      re_inactive_queue.pop_front();
    }
    return true;
  }

  // 3. RE-NBA REGION (IEEE 1800-2023 §4.4.2.8 — program `<=` updates & `->>` triggers)
  if (!re_nba_signal_queue.empty() || !re_nba_array_queue.empty() ||
      !re_nba_event_triggers.empty()) {
    time_slot_settled = false;
    std::vector<NbaSignalWrite> sig_writes = std::move(re_nba_signal_queue);
    std::vector<NbaArrayWrite> arr_writes = std::move(re_nba_array_queue);
    std::vector<uint32_t> ev_triggers = std::move(re_nba_event_triggers);
    re_nba_signal_queue.clear();
    re_nba_array_queue.clear();
    re_nba_event_triggers.clear();

    for (const auto& w : sig_writes) {
      if (!w.slice_lsb.has_value()) {
        CommitSignalWrite(design, state, w.sig, w.value, w.driver);
      } else {
        const auto cur = state.ReadDriven(w.sig);
        if (cur.has_value()) {
          const Logic4 updated = ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width);
          CommitSignalWrite(design, state, w.sig, updated, w.driver);
        }
      }
    }
    for (const auto& w : arr_writes) {
      CommitArrayWrite(state, w.arr, w.linear_idx, w.value, w.slice_lsb, w.slice_width);
    }
    for (uint32_t eh : ev_triggers) {
      TriggerEventHandle(eh, now);
    }
    return true;
  }

  return false;
}

void Kernel::ScheduleAfterDelay(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[now_ + delay].ext_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleAtStartOfSimTime(std::optional<uint64_t> abs_time, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (!abs_time.has_value()) {
    impl_->next_start_of_sim_time_callbacks.push_back(std::move(cb));
    return;
  }
  if (*abs_time <= now_) {
    impl_->start_of_sim_time_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[*abs_time].start_of_sim_time_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleNbaSynch(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->nba_synch_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[now_ + delay].nba_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadWriteSynch(ExternalCallback cb) {
  if (cb) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadWriteSynchAfterDelay(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[now_ + delay].rw_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadOnlySynch(ExternalCallback cb) {
  if (cb) {
    impl_->ro_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadOnlySynchAfterDelay(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->ro_synch_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[now_ + delay].ro_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleAtEndOfSimTime(std::optional<uint64_t> abs_time, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (!abs_time.has_value() || *abs_time <= now_) {
    impl_->end_of_sim_time_callbacks.push_back(std::move(cb));
  } else {
    impl_->time_wheel[*abs_time].end_of_sim_time_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleNextSimTime(ExternalCallback cb) {
  if (cb) {
    impl_->next_sim_time_callbacks.push_back(std::move(cb));
  }
}

void Kernel::RequestFinish() {
  impl_->stop_requested = true;
}

Status Kernel::ExternalDeposit(SignalId sig, const Logic4& val) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  impl_->CommitSignalWrite(design_, state_, sig, val, ProcessId::Invalid());
  return OkStatus();
}

Status Kernel::ExternalForce(SignalId sig, const Logic4& val) {
  return impl_->ApplyForce(design_, state_, sig, val, ProcessId::Invalid());
}

Status Kernel::ExternalRelease(SignalId sig) {
  return impl_->ApplyRelease(design_, state_, sig, ProcessId::Invalid());
}

Status Kernel::ExternalWriteArrayElem(ArrayId arr, uint32_t linear_idx, const Logic4& val) {
  if (!arr.IsValid() || arr.Index() >= design_.arrays.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid ArrayId"));
  }
  if (linear_idx >= design_.arrays[arr.Index()].total_elems) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "array element index out of bounds"));
  }
  impl_->CommitArrayWrite(state_, arr, linear_idx, val, std::nullopt, 0u);
  return OkStatus();
}

std::string Kernel::ReadStringSignal(SignalId sig) const {
  if (!sig.IsValid() || sig.Index() >= impl_->string_signals.size()) {
    return {};
  }
  return impl_->string_signals[sig.Index()];
}

Status Kernel::ExternalWriteStringSignal(SignalId sig, std::string val) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  if (sig.Index() >= impl_->string_signals.size()) {
    impl_->string_signals.resize(design_.signals.size());
  }
  const bool changed = (impl_->string_signals[sig.Index()] != val);
  impl_->string_signals[sig.Index()] = std::move(val);
  if (changed && hook_ != nullptr) {
    const Logic4 cur = state_.ReadEffective(sig).value_or(Logic4::Zero(64, false));
    hook_->OnValueChange(now_, impl_->current_delta, sig, cur, ProcessId::Invalid());
  }
  return OkStatus();
}

}  // namespace svpp::sim
