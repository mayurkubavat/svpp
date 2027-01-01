// =============================================================================
// kernel_sva_control.cpp — IEEE 1800-2023 §20.11 Control & §16.17 `expect`
// =============================================================================

/// @file kernel_sva_control.cpp
/// @brief IEEE 1800-2023 §20.11 assertion control system tasks, §16.14.8
///        per-assertion vacuity statistics, and §16.17 procedural `expect`.
///
/// Implements:
///   - `$assertcontrol`, `$asserton`, `$assertoff`, `$assertkill`,
///     `$assertpasson`, `$assertpassoff`, `$assertfailon`, `$assertfailoff`,
///     `$assertnonvacuouson`, `$assertvacuousoff`
///   - Hierarchical `levels` filtering (`0` = all descendants, `1` = target
///     scope, `N` = `N` levels deep), `assertion_type` bitmask (`Concurrent`,
///     `SimpleImmediate`, `ObservedDeferred`, `FinalDeferred`, `Expect`), and
///     `directive_type` bitmask (`Assert`, `Cover`, `Assume`, `Expect`)
///   - Per-assertion `AssertionStats` tracking (`vacuous_pass_count`,
///     `nonvacuous_pass_count`, `fail_count`, `disabled_count`, `killed_count`,
///     `pass_action_count`, `fail_action_count`)
///   - Procedural blocking `expect (property_spec)` attempt spawning & Reactive
///     process resumption (deferring start when the current time slot's clock
///     edge has already fired)

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "kernel_sva_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr uint32_t kTypeConcurrent = 1u;
constexpr uint32_t kTypeSimpleImm = 2u;
constexpr uint32_t kTypeObservedDef = 4u;
constexpr uint32_t kTypeFinalDef = 8u;
constexpr uint32_t kTypeExpect = 16u;

constexpr uint32_t kDirAssert = 1u;
constexpr uint32_t kDirCover = 2u;
constexpr uint32_t kDirAssume = 4u;
constexpr uint32_t kDirExpect = 8u;

uint64_t MakeImmCtlKey(ScopeId scope, ir::AssertDeferKind dk, ir::AssertKind ak) noexcept {
  const uint64_t sid = scope.IsValid() ? static_cast<uint64_t>(scope.raw) : 0xFFFF'FFFFULL;
  return (sid << 8u) | (static_cast<uint64_t>(dk) << 4u) | static_cast<uint64_t>(ak);
}

uint32_t AssertTypeBitForDefer(ir::AssertDeferKind dk) noexcept {
  if (dk == ir::AssertDeferKind::kObserved) {
    return kTypeObservedDef;
  }
  if (dk == ir::AssertDeferKind::kFinal) {
    return kTypeFinalDef;
  }
  return kTypeSimpleImm;
}

uint32_t DirectiveBitForKind(ir::AssertKind ak) noexcept {
  if (ak == ir::AssertKind::kCover) {
    return kDirCover;
  }
  if (ak == ir::AssertKind::kAssume) {
    return kDirAssume;
  }
  if (ak == ir::AssertKind::kExpect) {
    return kDirExpect;
  }
  return kDirAssert;
}

bool MatchesTypeAndDirective(bool is_concurrent, bool is_expect, ir::AssertDeferKind defer_kind,
                             ir::AssertKind kind, uint32_t atype_mask,
                             uint32_t dtype_mask) noexcept {
  if (is_expect || kind == ir::AssertKind::kExpect) {
    const bool at_ok = (atype_mask & kTypeExpect) != 0u;
    const bool dt_exp = (dtype_mask & kDirExpect) != 0u;
    if (dt_exp) {
      return at_ok || ((atype_mask & kTypeConcurrent) != 0u);
    }
    if (!at_ok) {
      return false;
    }
    // IEEE 1800-2023 §20.11: when `Expect` (16) is selected in assertion_type with default
    // directive_type (7) or explicit Expect-only assertion_type, `expect` matches.
    return (dtype_mask == (kDirAssert | kDirCover | kDirAssume)) || (atype_mask == kTypeExpect);
  }
  const uint32_t ab = is_concurrent ? kTypeConcurrent : AssertTypeBitForDefer(defer_kind);
  const uint32_t db = DirectiveBitForKind(kind);
  return ((atype_mask & ab) != 0u) && ((dtype_mask & db) != 0u);
}

/// Returns depth from `target_scope` down to `cand_scope` (0 = same scope, 1 = direct child, ...),
/// or `std::nullopt` if `cand_scope` is not inside `target_scope`.
std::optional<int64_t> ScopeRelativeDepth(const ir::SimDesign& design, ScopeId target_scope,
                                          ScopeId cand_scope) noexcept {
  if (!target_scope.IsValid() || !cand_scope.IsValid()) {
    return std::nullopt;
  }
  int64_t depth = 0;
  ScopeId cur = cand_scope;
  for (uint32_t hops = 0; hops < 256u && cur.IsValid() && cur.Index() < design.scopes.size();
       ++hops) {
    if (cur == target_scope) {
      return depth;
    }
    cur = design.scopes[cur.Index()].parent;
    ++depth;
  }
  return std::nullopt;
}

bool MatchesScopeList(const ir::SimDesign& design, ScopeId cand_scope, std::string_view label,
                      const std::vector<std::string>& targets, int64_t levels) {
  auto depth_ok = [levels](int64_t d) noexcept { return (levels <= 0) || (d < levels); };

  if (targets.empty()) {
    if (levels <= 0) {
      return true;
    }
    // Check depth from root (top-level modules have depth 0).
    if (!cand_scope.IsValid() || cand_scope.Index() >= design.scopes.size()) {
      return true;
    }
    int64_t depth = 0;
    ScopeId cur = cand_scope;
    while (cur.IsValid() && cur.Index() < design.scopes.size() &&
           design.scopes[cur.Index()].parent.IsValid()) {
      cur = design.scopes[cur.Index()].parent;
      ++depth;
    }
    return depth_ok(depth);
  }

  for (const std::string& tp : targets) {
    if (tp == "$root") {
      if (levels <= 0) {
        return true;
      }
      int64_t depth = 0;
      ScopeId cur = cand_scope;
      while (cur.IsValid() && cur.Index() < design.scopes.size() &&
             design.scopes[cur.Index()].parent.IsValid()) {
        cur = design.scopes[cur.Index()].parent;
        ++depth;
      }
      if (depth_ok(depth)) {
        return true;
      }
      continue;
    }
    if (const auto sc = design.FindScope(tp); sc.has_value()) {
      if (const auto d = ScopeRelativeDepth(design, *sc, cand_scope);
          d.has_value() && depth_ok(*d)) {
        return true;
      }
      continue;
    }
    // Check if `tp` matches the assertion label (exact or dotted suffix).
    if (!label.empty() && (label == tp || (label.size() > tp.size() && label.ends_with(tp) &&
                                           label[label.size() - tp.size() - 1u] == '.'))) {
      return true;
    }
  }
  return false;
}

/// Applies IEEE 1800-2023 Table 20-5 `control_type` to `ctl`. Returns true if `Kill` took effect.
template <typename CtlT>
bool ApplyControlType(CtlT& ctl, int64_t control_type) noexcept {
  if (control_type == 1) {  // Lock
    ctl.locked = true;
    return false;
  }
  if (control_type == 2) {  // Unlock
    ctl.locked = false;
    return false;
  }
  if (ctl.locked) {
    return false;
  }
  switch (control_type) {
    case 3:  // On
      ctl.enabled = true;
      return false;
    case 4:  // Off
      ctl.enabled = false;
      return false;
    case 5:  // Kill
      ctl.enabled = false;
      return true;
    case 6:  // PassOn
      ctl.pass_nonvacuous_enabled = true;
      ctl.pass_vacuous_enabled = true;
      return false;
    case 7:  // PassOff
      ctl.pass_nonvacuous_enabled = false;
      ctl.pass_vacuous_enabled = false;
      return false;
    case 8:  // FailOn
      ctl.fail_enabled = true;
      return false;
    case 9:  // FailOff
      ctl.fail_enabled = false;
      return false;
    case 10:  // NonvacuousOn
      ctl.pass_nonvacuous_enabled = true;
      return false;
    case 11:  // VacuousOff
      ctl.pass_vacuous_enabled = false;
      return false;
    default:
      return false;
  }
}

std::string MakeScopedImmLabelKey(ScopeId sc, std::string_view label) {
  return fmt::format("{}#{}", sc.raw, label);
}

template <typename CtlT>
bool ApplyVpiControlOp(CtlT& ctl, AssertionControlOp op) noexcept {
  if (op == AssertionControlOp::kLock) {
    ctl.locked = true;
    return false;
  }
  if (op == AssertionControlOp::kUnlock) {
    ctl.locked = false;
    return false;
  }
  if (ctl.locked) {
    return false;
  }
  switch (op) {
    case AssertionControlOp::kEnable:
      ctl.enabled = true;
      return false;
    case AssertionControlOp::kDisable:
      ctl.enabled = false;
      return false;
    case AssertionControlOp::kKill:
      return true;
    case AssertionControlOp::kReset:
      ctl.enabled = true;
      ctl.pass_nonvacuous_enabled = true;
      ctl.pass_vacuous_enabled = true;
      ctl.fail_enabled = true;
      return true;
    default:
      return false;
  }
}

std::string ResolveDeferredLabel(const ir::AssertIrStmt& as, const ir::IrStmt* stmt) {
  if (!as.label.empty()) {
    return as.label;
  }
  const uint32_t line = (stmt != nullptr) ? stmt->loc.line : 0u;
  if (as.defer_kind == ir::AssertDeferKind::kObserved) {
    return fmt::format("def0_assert_L{}", line);
  }
  if (as.defer_kind == ir::AssertDeferKind::kFinal) {
    return fmt::format("final_assert_L{}", line);
  }
  return fmt::format("imm_assert_L{}", line);
}

}  // namespace

AssertionStats& Kernel::Impl::EnsureAssertionStats(std::string_view label, std::string_view kind,
                                                   bool is_concurrent) {
  const std::string key(label);
  if (const auto it = assertion_stats_index.find(key); it != assertion_stats_index.end()) {
    return assertion_stats[it->second];
  }
  const size_t idx = assertion_stats.size();
  assertion_stats_index.emplace(key, idx);
  assertion_stats.push_back(AssertionStats{
      .label = key,
      .kind = std::string(kind),
      .is_concurrent = is_concurrent,
  });
  return assertion_stats[idx];
}

Kernel::Impl::SvaControlState Kernel::Impl::GetImmAssertControl(
    const ir::AssertIrStmt& as, const std::string& resolved_label) const {
  if (as.scope.IsValid()) {
    if (const auto sit = imm_assert_label_ctl.find(MakeScopedImmLabelKey(as.scope, resolved_label));
        sit != imm_assert_label_ctl.end()) {
      return sit->second;
    }
  }
  if (const auto lit = imm_assert_label_ctl.find(resolved_label);
      lit != imm_assert_label_ctl.end()) {
    return lit->second;
  }
  const uint64_t key = MakeImmCtlKey(as.scope, as.defer_kind, as.kind);
  if (const auto it = imm_assert_ctl.find(key); it != imm_assert_ctl.end()) {
    return it->second;
  }
  return SvaControlState{};
}

void Kernel::Impl::ResumeExpectWaiter(ProcessId pid, const ir::IrStmt* action_stmt) {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& pr = procs[pid.Index()];
  if (!pr.IsBlockedOn(ProcWaitKind::kExpect)) {
    return;
  }
  if (action_stmt != nullptr) {
    pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = action_stmt});
  }
  (void)WakeBlockedProcess(pid, ProcWaitKind::kExpect, /*enqueue_reactive_only=*/true);
}

void Kernel::Impl::ExecAssertControlStmt(const ir::SimDesign& design, StateBuffer& state,
                                         const ir::AssertControlIrStmt& node,
                                         const std::vector<Logic4>& locals, uint64_t now) {
  const int64_t ctrl_type = (node.control_type != nullptr)
                                ? static_cast<int64_t>(static_cast<int32_t>(
                                      EvalExpr(design, state, *node.control_type, locals, now, 0)
                                          .logic.ToU64()
                                          .value_or(0u)))
                                : 0;
  const uint32_t atype_mask =
      (node.assertion_type != nullptr)
          ? static_cast<uint32_t>(EvalExpr(design, state, *node.assertion_type, locals, now, 0)
                                      .logic.ToU64()
                                      .value_or(31u))
          : 31u;
  const uint32_t dtype_mask =
      (node.directive_type != nullptr)
          ? static_cast<uint32_t>(EvalExpr(design, state, *node.directive_type, locals, now, 0)
                                      .logic.ToU64()
                                      .value_or(7u))
          : 7u;
  const int64_t levels =
      (node.levels != nullptr)
          ? static_cast<int64_t>(static_cast<int32_t>(
                EvalExpr(design, state, *node.levels, locals, now, 0).logic.ToU64().value_or(0u)))
          : 0;

  // 1. Update concurrent & `expect` monitors.
  for (size_t aid = 0; aid < design.assertions.size() && aid < sva_monitors.size(); ++aid) {
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    if (a.event_sequence != nullptr) {
      continue;
    }
    if (!MatchesTypeAndDirective(true, a.is_expect, ir::AssertDeferKind::kImmediate, a.kind,
                                 atype_mask, dtype_mask)) {
      continue;
    }
    if (!MatchesScopeList(design, a.scope, a.label, node.target_paths, levels)) {
      continue;
    }
    SvaMonitorState& mon = sva_monitors[aid];
    const bool did_kill = ApplyControlType(mon.ctl, ctrl_type);
    if (did_kill && !mon.prop_attempts.empty()) {
      std::vector<SvaPropAttempt> killed = std::move(mon.prop_attempts);
      mon.prop_attempts.clear();
      const char* kstr = SvaAssertKindStr(a.kind);
      AssertionStats& st = EnsureAssertionStats(a.label, kstr, true);
      for (const SvaPropAttempt& att : killed) {
        ++assertions_killed;
        ++st.killed_count;
        if (NeedsNonFailAssertionEvent()) {
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .scope = a.scope,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kDisabled,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("killed via $assertkill (started cycle {})", att.start_cycle),
          });
        } else {
          ++dropped_nonfail_assertion_events_;
        }
        if (att.expect_waiter.IsValid()) {
          ResumeExpectWaiter(att.expect_waiter, nullptr);
        }
      }
    }
    if (did_kill && !mon.multiclk_attempts.empty()) {
      const size_t mc_count = mon.multiclk_attempts.size();
      mon.multiclk_attempts.clear();
      const char* kstr = SvaAssertKindStr(a.kind);
      AssertionStats& st = EnsureAssertionStats(a.label, kstr, true);
      for (size_t k = 0; k < mc_count; ++k) {
        ++assertions_killed;
        ++st.killed_count;
        if (NeedsNonFailAssertionEvent()) {
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .scope = a.scope,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kDisabled,
              .is_concurrent = true,
              .loc = a.loc,
              .message = "multi-clock attempt killed via $assertkill",
          });
        } else {
          ++dropped_nonfail_assertion_events_;
        }
      }
    }
  }

  // 2. Update immediate & deferred assertion control table across matching scopes.
  static constexpr std::array<ir::AssertDeferKind, 3> kDefers = {
      ir::AssertDeferKind::kImmediate,
      ir::AssertDeferKind::kObserved,
      ir::AssertDeferKind::kFinal,
  };
  static constexpr std::array<ir::AssertKind, 3> kKinds = {
      ir::AssertKind::kAssert,
      ir::AssertKind::kAssume,
      ir::AssertKind::kCover,
  };

  for (const ir::SimScope& sc : design.scopes) {
    if (!MatchesScopeList(design, sc.id, {}, node.target_paths, levels)) {
      continue;
    }
    for (ir::AssertDeferKind dk : kDefers) {
      for (ir::AssertKind ak : kKinds) {
        if (!MatchesTypeAndDirective(false, false, dk, ak, atype_mask, dtype_mask)) {
          continue;
        }
        const uint64_t key = MakeImmCtlKey(sc.id, dk, ak);
        (void)ApplyControlType(imm_assert_ctl[key], ctrl_type);
      }
    }
  }

  // 2b. Per-label targets (when user targets a specific immediate/deferred assertion by name).
  for (const std::string& tp : node.target_paths) {
    if (tp != "$root" && !design.FindScope(tp).has_value()) {
      (void)ApplyControlType(imm_assert_label_ctl[tp], ctrl_type);
    }
  }

  // 3. On Kill, immediately flush matching queued deferred immediate assertions (`#0` and `final`).
  if (ctrl_type == 5) {
    auto purge_deferred = [&](std::vector<DeferredAssertEntry>& queue) {
      std::erase_if(queue, [&](const DeferredAssertEntry& e) {
        if (e.stmt == nullptr) {
          return false;
        }
        const auto* as = ir::GetBoxedIf<ir::AssertIrStmt>(e.stmt->node);
        if (as == nullptr) {
          return false;
        }
        if (!MatchesTypeAndDirective(false, false, as->defer_kind, as->kind, atype_mask,
                                     dtype_mask)) {
          return false;
        }
        const std::string lbl = ResolveDeferredLabel(*as, e.stmt);
        if (!MatchesScopeList(design, as->scope, lbl, node.target_paths, levels)) {
          return false;
        }
        const SvaControlState ctl = GetImmAssertControl(*as, lbl);
        if (ctl.locked) {
          return false;
        }
        ++assertions_killed;
        const char* kstr = SvaAssertKindStr(as->kind);
        ++EnsureAssertionStats(lbl, kstr, false).killed_count;
        RecordAssertionEvent(AssertionEvent{
            .time = now,
            .cycle = 0,
            .scope = as->scope.IsValid() ? as->scope : e.scope,
            .label = lbl,
            .kind = kstr,
            .outcome = AssertionOutcome::kDisabled,
            .is_concurrent = false,
            .loc = e.stmt->loc,
            .message = "deferred assertion killed via $assertkill",
        });
        return true;
      });
    };
    if ((atype_mask & kTypeObservedDef) != 0u) {
      purge_deferred(observed_deferred_asserts);
    }
    if ((atype_mask & kTypeFinalDef) != 0u) {
      purge_deferred(final_deferred_asserts);
    }
  }
}

void Kernel::Impl::ExecExpectStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                  const ir::IrStmt* cur_stmt, const ir::ExpectIrStmt& node,
                                  uint64_t now, bool& suspended) {
  (void)state;
  if (node.assertion_id >= design.assertions.size() || node.assertion_id >= sva_monitors.size()) {
    return;
  }
  const ir::SimConcurrentAssert& a = design.assertions[node.assertion_id];
  SvaMonitorState& mon = sva_monitors[node.assertion_id];
  if (!mon.ctl.enabled || a.root_prop == nullptr) {
    return;
  }

  // Capture caller's current automatic local slots plus default values for any SVA-local slots.
  std::vector<Logic4> init_locs;
  init_locs.reserve(a.local_vars.size());
  const auto& caller_locs = procs[pid.Index()].locals;
  for (size_t i = 0; i < a.local_vars.size(); ++i) {
    if (i < caller_locs.size()) {
      init_locs.push_back(caller_locs[i]);
    } else {
      init_locs.push_back(a.local_vars[i].init_val);
    }
  }

  SvaPropAttempt att;
  att.start_cycle = mon.cycle + 1u;
  att.start_time = now;
  att.expect_waiter = pid;
  att.expect_stmt = cur_stmt;
  // IEEE 1800-2023 §16.17: evaluation starts on the FIRST clocking event AFTER `expect` is reached.
  // If the clock edge in the current time slot already fired (`aid` is already in pending ticks),
  // skip this time slot's Observed tick and start on the next edge.
  if (IsSvaTickPending(node.assertion_id)) {
    att.skip_tick_time = now;
  }
  att.root = MakeSvaPropState(a.root_prop.get(), std::move(init_locs));
  mon.prop_attempts.push_back(std::move(att));
  ++MonitorAssertionStats(node.assertion_id, a, "expect").attempts;

  procs[pid.Index()].waiting_sva_mon = node.assertion_id;
  BlockProcess(pid, ProcWaitKind::kExpect);
  suspended = true;
}

AssertionStats& Kernel::Impl::MonitorAssertionStats(uint32_t aid, const ir::SimConcurrentAssert& a,
                                                    std::string_view kind_override) {
  if (aid < sva_monitors.size()) {
    SvaMonitorState& mon = sva_monitors[aid];
    if (mon.stats_idx < assertion_stats.size()) {
      return assertion_stats[mon.stats_idx];
    }
    const std::string_view kstr =
        kind_override.empty() ? std::string_view(SvaAssertKindStr(a.kind)) : kind_override;
    AssertionStats& st = EnsureAssertionStats(a.label, kstr, true);
    mon.stats_idx = static_cast<size_t>(&st - assertion_stats.data());
    return st;
  }
  const std::string_view kstr =
      kind_override.empty() ? std::string_view(SvaAssertKindStr(a.kind)) : kind_override;
  return EnsureAssertionStats(a.label, kstr, true);
}

bool Kernel::ApplyAssertionControl(AssertionControlOp op, std::optional<uint32_t> concurrent_idx,
                                   ScopeId scope, std::string_view label) {
  if (impl_ == nullptr) {
    return false;
  }
  const uint64_t now = now_;
  const bool record_kill = (op == AssertionControlOp::kKill);

  auto kill_concurrent = [&](size_t aid) {
    const ir::SimConcurrentAssert& a = design_.assertions[aid];
    Kernel::Impl::SvaMonitorState& mon = impl_->sva_monitors[aid];
    const char* kstr = SvaAssertKindStr(a.kind);
    if (!mon.prop_attempts.empty()) {
      std::vector<Kernel::Impl::SvaPropAttempt> killed = std::move(mon.prop_attempts);
      mon.prop_attempts.clear();
      AssertionStats& st = impl_->MonitorAssertionStats(static_cast<uint32_t>(aid), a);
      for (const auto& att : killed) {
        if (record_kill) {
          ++impl_->assertions_killed;
          ++st.killed_count;
          impl_->PushAssertionEventBounded(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .scope = a.scope,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kDisabled,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("killed via vpi_control (started cycle {})", att.start_cycle),
          });
        }
        if (att.expect_waiter.IsValid()) {
          impl_->ResumeExpectWaiter(att.expect_waiter, nullptr);
        }
      }
    }
    if (!mon.multiclk_attempts.empty()) {
      const size_t mc_count = mon.multiclk_attempts.size();
      mon.multiclk_attempts.clear();
      if (record_kill) {
        AssertionStats& st = impl_->MonitorAssertionStats(static_cast<uint32_t>(aid), a);
        for (size_t k = 0; k < mc_count; ++k) {
          ++impl_->assertions_killed;
          ++st.killed_count;
          impl_->PushAssertionEventBounded(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .scope = a.scope,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kDisabled,
              .is_concurrent = true,
              .loc = a.loc,
              .message = "multi-clock attempt killed via vpi_control",
          });
        }
      }
    }
  };

  auto purge_deferred = [&](std::optional<ScopeId> tgt_scope, std::string_view tgt_label) {
    auto purge_q = [&](std::vector<Kernel::Impl::DeferredAssertEntry>& queue) {
      std::erase_if(queue, [&](const Kernel::Impl::DeferredAssertEntry& e) {
        if (e.stmt == nullptr) {
          return false;
        }
        const auto* as = ir::GetBoxedIf<ir::AssertIrStmt>(e.stmt->node);
        if (as == nullptr) {
          return false;
        }
        const std::string lbl = ResolveDeferredLabel(*as, e.stmt);
        const ScopeId eff_sc = as->scope.IsValid() ? as->scope : e.scope;
        if (tgt_scope.has_value() && eff_sc != *tgt_scope) {
          return false;
        }
        if (!tgt_label.empty() && lbl != tgt_label) {
          return false;
        }
        if (impl_->GetImmAssertControl(*as, lbl).locked) {
          return false;
        }
        if (record_kill) {
          ++impl_->assertions_killed;
          const char* kstr = SvaAssertKindStr(as->kind);
          ++impl_->EnsureAssertionStats(lbl, kstr, false).killed_count;
          impl_->PushAssertionEventBounded(AssertionEvent{
              .time = now,
              .cycle = 0,
              .scope = eff_sc,
              .label = lbl,
              .kind = kstr,
              .outcome = AssertionOutcome::kDisabled,
              .is_concurrent = false,
              .loc = e.stmt->loc,
              .message = "deferred assertion killed via vpi_control",
          });
        }
        return true;
      });
    };
    purge_q(impl_->observed_deferred_asserts);
    purge_q(impl_->final_deferred_asserts);
  };

  if (concurrent_idx.has_value()) {
    const size_t aid = *concurrent_idx;
    if (aid >= design_.assertions.size() || aid >= impl_->sva_monitors.size() ||
        design_.assertions[aid].event_sequence != nullptr) {
      return false;
    }
    if (ApplyVpiControlOp(impl_->sva_monitors[aid].ctl, op)) {
      kill_concurrent(aid);
    }
    return true;
  }

  if (scope.IsValid() || !label.empty()) {
    const std::string key =
        scope.IsValid() ? MakeScopedImmLabelKey(scope, label) : std::string(label);
    if (ApplyVpiControlOp(impl_->imm_assert_label_ctl[key], op)) {
      purge_deferred(scope.IsValid() ? std::optional<ScopeId>(scope) : std::nullopt, label);
    }
    return true;
  }

  // System-wide assertion control across all concurrent, expect, immediate, and deferred asserts.
  for (size_t aid = 0; aid < design_.assertions.size() && aid < impl_->sva_monitors.size(); ++aid) {
    if (design_.assertions[aid].event_sequence != nullptr) {
      continue;
    }
    if (ApplyVpiControlOp(impl_->sva_monitors[aid].ctl, op)) {
      kill_concurrent(aid);
    }
  }
  static constexpr std::array<ir::AssertDeferKind, 3> kDefers = {
      ir::AssertDeferKind::kImmediate,
      ir::AssertDeferKind::kObserved,
      ir::AssertDeferKind::kFinal,
  };
  static constexpr std::array<ir::AssertKind, 3> kKinds = {
      ir::AssertKind::kAssert,
      ir::AssertKind::kAssume,
      ir::AssertKind::kCover,
  };
  for (const ir::SimScope& sc : design_.scopes) {
    for (ir::AssertDeferKind dk : kDefers) {
      for (ir::AssertKind ak : kKinds) {
        (void)ApplyVpiControlOp(impl_->imm_assert_ctl[MakeImmCtlKey(sc.id, dk, ak)], op);
      }
    }
  }
  for (auto& [k, ctl] : impl_->imm_assert_label_ctl) {
    (void)ApplyVpiControlOp(ctl, op);
  }
  if (op == AssertionControlOp::kKill || op == AssertionControlOp::kReset) {
    purge_deferred(std::nullopt, {});
  }
  return true;
}

}  // namespace svpp::sim
