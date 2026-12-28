// =============================================================================
// kernel_regions.cpp — IEEE 1800 §4.4 Reactive Regions, §24 Programs & External API
// =============================================================================

/// @file kernel_regions.cpp
/// @brief Implements the IEEE 1800-2023 §4.4 Reactive / Re-Inactive / Re-NBA
///        region execution loop (`StepReactiveRegionSet`), §24 `program` block
///        exit and implicit `$finish` detection (`ExecProgramExit`,
///        `CheckProgramAutoExit`), §9.4.3 `wait(cond)` polling
///        (`PollCondWaiters`), §21.2.3 Postponed `$monitor` handling, and
///        public `Kernel` external callback scheduling and signal accessors.
///
/// Sampled-value clock scanning and §16.4 immediate/deferred assertion
/// execution live in `kernel_regions_assert.cpp`.

#include <fmt/format.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

bool IsTimeOnlyExpr(const ir::IrExpr& expr) noexcept {
  if (const auto* sf = std::get_if<ir::SysFuncIrExpr>(&expr.node); sf != nullptr) {
    return sf->kind == ir::SysFuncKind::kTime || sf->kind == ir::SysFuncKind::kStime;
  }
  return false;
}

[[nodiscard]] uint64_t SaturatingAddTime(uint64_t now, uint64_t delay) noexcept {
  return (delay > std::numeric_limits<uint64_t>::max() - now) ? std::numeric_limits<uint64_t>::max()
                                                              : (now + delay);
}

[[nodiscard]] bool TryCollectWaitCondSensitivity(const ir::SimDesign& design,
                                                 const std::vector<ir::LocalSlotMeta>* local_metas,
                                                 const ir::IrExpr& expr,
                                                 std::vector<SignalId>& sigs,
                                                 std::vector<ArrayId>& arrs) {
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          if (!node.signal.IsValid() || node.signal.Index() >= design.signals.size() ||
              design.signals[node.signal.Index()].hvl_kind != ir::HvlKind::kNone) {
            return false;
          }
          if (std::ranges::find(sigs, node.signal) == sigs.end()) {
            sigs.push_back(node.signal);
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          if (!node.array.IsValid() || node.array.Index() >= design.arrays.size() ||
              design.arrays[node.array.Index()].hvl_elem_kind != ir::HvlKind::kNone) {
            return false;
          }
          if (std::ranges::find(arrs, node.array) == arrs.end()) {
            arrs.push_back(node.array);
          }
          for (const ir::IrExprPtr& idx : node.indices) {
            if (idx != nullptr &&
                !TryCollectWaitCondSensitivity(design, local_metas, *idx, sigs, arrs)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (local_metas == nullptr || node.slot >= local_metas->size() ||
              (*local_metas)[node.slot].hvl_kind != ir::HvlKind::kNone) {
            return false;
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec) {
            return false;
          }
          return node.operand == nullptr ||
                 TryCollectWaitCondSensitivity(design, local_metas, *node.operand, sigs, arrs);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          return (node.lhs == nullptr ||
                  TryCollectWaitCondSensitivity(design, local_metas, *node.lhs, sigs, arrs)) &&
                 (node.rhs == nullptr ||
                  TryCollectWaitCondSensitivity(design, local_metas, *node.rhs, sigs, arrs));
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          return (node.cond == nullptr ||
                  TryCollectWaitCondSensitivity(design, local_metas, *node.cond, sigs, arrs)) &&
                 (node.then_expr == nullptr ||
                  TryCollectWaitCondSensitivity(design, local_metas, *node.then_expr, sigs,
                                                arrs)) &&
                 (node.else_expr == nullptr ||
                  TryCollectWaitCondSensitivity(design, local_metas, *node.else_expr, sigs, arrs));
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            if (p != nullptr &&
                !TryCollectWaitCondSensitivity(design, local_metas, *p, sigs, arrs)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.dyn_count != nullptr &&
              !TryCollectWaitCondSensitivity(design, local_metas, *node.dyn_count, sigs, arrs)) {
            return false;
          }
          for (const ir::IrExprPtr& p : node.parts) {
            if (p != nullptr &&
                !TryCollectWaitCondSensitivity(design, local_metas, *p, sigs, arrs)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return (node.base == nullptr ||
                  TryCollectWaitCondSensitivity(design, local_metas, *node.base, sigs, arrs)) &&
                 (node.lsb_expr == nullptr ||
                  TryCollectWaitCondSensitivity(design, local_metas, *node.lsb_expr, sigs, arrs));
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          return node.operand == nullptr ||
                 TryCollectWaitCondSensitivity(design, local_metas, *node.operand, sigs, arrs);
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          if (node.value != nullptr &&
              !TryCollectWaitCondSensitivity(design, local_metas, *node.value, sigs, arrs)) {
            return false;
          }
          for (const ir::InsideIrRange& r : node.ranges) {
            if (r.low != nullptr &&
                !TryCollectWaitCondSensitivity(design, local_metas, *r.low, sigs, arrs)) {
              return false;
            }
            if (r.high != nullptr &&
                !TryCollectWaitCondSensitivity(design, local_metas, *r.high, sigs, arrs)) {
              return false;
            }
          }
          return true;
        } else {
          return false;
        }
      },
      expr.node);
}

}  // namespace

// =============================================================================
// 1. IEEE 1800-2023 §21.2.3 Postponed `$monitor` / `$monitoron` / `$monitoroff`
// =============================================================================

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
  std::vector<Logic4> scratch_locals = active_monitor.locals_snapshot;
  const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &scratch_locals);
  std::vector<std::string> cur_vals;
  cur_vals.reserve(active_monitor.stmt->args.size());
  for (const ir::IrExprPtr& arg : active_monitor.stmt->args) {
    if (arg == nullptr || IsTimeOnlyExpr(*arg)) {
      cur_vals.emplace_back();
      continue;
    }
    const EvalVal v = EvalExpr(design, state, *arg, scratch_locals, now, 0);
    if (v.is_string) {
      cur_vals.push_back(v.str);
    } else {
      cur_vals.push_back(v.logic.FormatCompactSv());
    }
  }
  const bool changed = active_monitor.force_next || cur_vals != active_monitor.last_arg_vals;
  if (changed) {
    EmitStdout(FormatDisplay(design, state, *active_monitor.stmt, scratch_locals, now));
    active_monitor.last_arg_vals = std::move(cur_vals);
    active_monitor.force_next = false;
  }
}

// =============================================================================
// 2. IEEE 1800-2023 §24 Program Exit & §9.4.3 Condition Waiter Polling
// =============================================================================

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
        if (procs[i].program_scope == prog_scope && !procs[i].IsTerminal()) {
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
        design.processes[i].kind == ir::SimProcessKind::kInitial && !procs[i].IsTerminal()) {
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
          design.processes[i].kind == ir::SimProcessKind::kInitial && !procs[i].IsTerminal()) {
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
        design.processes[i].kind == ir::SimProcessKind::kInitial && !procs[i].IsTerminal()) {
      return;
    }
  }
  pending_implicit_finish = true;
}

bool Kernel::Impl::RegisterCondWaiter(const ir::SimDesign& design, ProcessId pid,
                                      const ir::IrExpr* cond) {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return false;
  }
  if (std::ranges::find(cond_waiters, pid) == cond_waiters.end()) {
    cond_waiters.push_back(pid);
  }
  const bool has_shared_locals = !procs[pid.Index()].shared_local_cells.empty();
  const bool has_ref_bindings = ActiveRefBindingsForProc(pid) != nullptr;
  std::vector<SignalId> sigs;
  std::vector<ArrayId> arrs;
  const bool subscribed = cond != nullptr && !has_shared_locals && !has_ref_bindings &&
                          TryCollectWaitCondSensitivity(
                              design, ActiveLocalMetasForProc(design, pid), *cond, sigs, arrs);
  if (subscribed) {
    const uint64_t gen = procs[pid.Index()].wait_gen;
    auto upsert_sub = [&](std::vector<CondWaiterSub>& vec) {
      for (CondWaiterSub& entry : vec) {
        if (entry.proc == pid) {
          entry.wait_gen = gen;
          return;
        }
      }
      vec.push_back(CondWaiterSub{.proc = pid, .wait_gen = gen});
    };
    for (SignalId s : sigs) {
      if (s.Index() < cond_waiters_by_sig_.size()) {
        upsert_sub(cond_waiters_by_sig_[s.Index()]);
        SetSignalHookFlag(s, kHookCondWaiter);
      }
    }
    for (ArrayId a : arrs) {
      if (a.Index() < cond_waiters_by_arr_.size()) {
        upsert_sub(cond_waiters_by_arr_[a.Index()]);
      }
    }
  } else if (std::ranges::find(cond_waiters_always_poll_, pid) == cond_waiters_always_poll_.end()) {
    cond_waiters_always_poll_.push_back(pid);
  }
  return subscribed;
}

void Kernel::Impl::MarkCondWaitersDirtyVec(std::vector<CondWaiterSub>& vec) {
  for (size_t i = 0; i < vec.size();) {
    const CondWaiterSub entry = vec[i];
    const ProcessId wpid = entry.proc;
    if (!wpid.IsValid() || wpid.Index() >= procs.size() ||
        !procs[wpid.Index()].IsBlockedOn(ProcWaitKind::kCondWait) ||
        procs[wpid.Index()].wait_gen != entry.wait_gen) {
      vec[i] = vec.back();
      vec.pop_back();
      continue;
    }
    if (wpid.Index() >= cond_waiter_dirty_.size()) {
      cond_waiter_dirty_.resize(wpid.Index() + 1u, 0u);
    }
    if (cond_waiter_dirty_[wpid.Index()] == 0u) {
      cond_waiter_dirty_[wpid.Index()] = 1u;
      dirty_cond_waiters_.push_back(wpid);
    }
    ++i;
  }
}

void Kernel::Impl::MarkCondWaitersDirtyForSignal(SignalId sig) {
  if (sig.IsValid() && sig.Index() < cond_waiters_by_sig_.size()) {
    MarkCondWaitersDirtyVec(cond_waiters_by_sig_[sig.Index()]);
    if (cond_waiters_by_sig_[sig.Index()].empty() && sig.Index() < signal_hook_flags_.size()) {
      signal_hook_flags_[sig.Index()] &= static_cast<uint8_t>(~kHookCondWaiter);
    }
  }
}

void Kernel::Impl::MarkCondWaitersDirtyForArray(ArrayId arr) {
  if (arr.IsValid() && arr.Index() < cond_waiters_by_arr_.size()) {
    MarkCondWaitersDirtyVec(cond_waiters_by_arr_[arr.Index()]);
  }
}

void Kernel::Impl::RebuildCondWaiterSubscriptions(const ir::SimDesign& design) {
  cond_waiters_by_sig_.assign(design.signals.size(), {});
  cond_waiters_by_arr_.assign(design.arrays.size(), {});
  cond_waiters_always_poll_.clear();
  dirty_cond_waiters_.clear();
  cond_waiter_dirty_.assign(procs.size(), 0u);

  const std::vector<ProcessId> existing = std::move(cond_waiters);
  cond_waiters.clear();
  for (ProcessId wpid : existing) {
    if (!wpid.IsValid() || wpid.Index() >= procs.size() ||
        !procs[wpid.Index()].IsBlockedOn(ProcWaitKind::kCondWait) ||
        procs[wpid.Index()].frames.empty()) {
      continue;
    }
    const ExecFrame& topf = procs[wpid.Index()].frames.back();
    const ir::IrExpr* cond = nullptr;
    if (topf.kind == ExecFrame::Kind::kStmt && topf.stmt != nullptr) {
      if (const auto* wc = std::get_if<ir::WaitCondIrStmt>(&topf.stmt->node); wc != nullptr) {
        cond = wc->cond.get();
      }
    }
    if (RegisterCondWaiter(design, wpid, cond) && wpid.Index() < cond_waiter_dirty_.size() &&
        cond_waiter_dirty_[wpid.Index()] == 0u) {
      cond_waiter_dirty_[wpid.Index()] = 1u;
      dirty_cond_waiters_.push_back(wpid);
    }
  }
}

bool Kernel::Impl::PollCondWaiters(const ir::SimDesign& design, const StateBuffer& state,
                                   uint64_t now) {
  if (dirty_cond_waiters_.empty() && cond_waiters_always_poll_.empty()) {
    return false;
  }
  bool any_woke = false;
  auto eval_cond_waiter = [&](ProcessId wpid, bool& still_blocked) {
    still_blocked = false;
    if (!wpid.IsValid() || wpid.Index() >= procs.size() ||
        !procs[wpid.Index()].IsBlockedOn(ProcWaitKind::kCondWait) ||
        procs[wpid.Index()].frames.empty()) {
      std::erase(cond_waiters, wpid);
      return;
    }
    const ExecFrame& topf = procs[wpid.Index()].frames.back();
    if (topf.kind != ExecFrame::Kind::kStmt || topf.stmt == nullptr) {
      std::erase(cond_waiters, wpid);
      return;
    }
    const auto* wc = std::get_if<ir::WaitCondIrStmt>(&topf.stmt->node);
    if (wc == nullptr || wc->cond == nullptr) {
      std::erase(cond_waiters, wpid);
      return;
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
    EvalVal cv;
    {
      const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &procs[wpid.Index()].locals);
      cv = EvalExpr(design, state, *wc->cond, procs[wpid.Index()].locals, now, 0);
    }
    current_shared_cells_ = saved_shared;
    current_locals_base_ = saved_base;
    current_local_metas_ = saved_metas;
    current_this_ = saved_this;
    current_proc_ = saved_proc;
    if (cv.logic.IsTrue()) {
      std::erase(cond_waiters, wpid);
      if (WakeBlockedProcess(wpid, ProcWaitKind::kCondWait) && !procs[wpid.Index()].suspended) {
        any_woke = true;
      }
    } else {
      still_blocked = true;
    }
  };

  if (!dirty_cond_waiters_.empty()) {
    const std::vector<ProcessId> snap_dirty = std::move(dirty_cond_waiters_);
    dirty_cond_waiters_.clear();
    for (const ProcessId wpid : snap_dirty) {
      if (wpid.IsValid() && wpid.Index() < cond_waiter_dirty_.size()) {
        cond_waiter_dirty_[wpid.Index()] = 0u;
      }
      bool still_blocked = false;
      eval_cond_waiter(wpid, still_blocked);
    }
  }

  if (!cond_waiters_always_poll_.empty()) {
    const std::vector<ProcessId> snap_always = std::move(cond_waiters_always_poll_);
    cond_waiters_always_poll_.clear();
    for (const ProcessId wpid : snap_always) {
      bool still_blocked = false;
      eval_cond_waiter(wpid, still_blocked);
      if (still_blocked &&
          std::ranges::find(cond_waiters_always_poll_, wpid) == cond_waiters_always_poll_.end()) {
        cond_waiters_always_poll_.push_back(wpid);
      }
    }
  }
  return any_woke;
}

// =============================================================================
// 3. IEEE 1800-2023 §4.4 Reactive / Re-Inactive / Re-NBA Region Step
// =============================================================================

Result<bool> Kernel::Impl::StepReactiveRegionSet(const ir::SimDesign& design, StateBuffer& state,
                                                 uint64_t now,
                                                 const std::filesystem::path& work_dir,
                                                 const RunSliceOpts& slice,
                                                 uint64_t& deltas_this_slice,
                                                 bool& paused_by_step) {
  // 1. REACTIVE REGION (IEEE 1800-2023 §4.4.2.6 — program block processes)
  if (!reactive_queue.empty()) {
    current_region = SimRegion::kReactive;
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
      if (ShouldHaltExecution()) {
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
    current_region = SimRegion::kReInactive;
    while (!re_inactive_queue.empty()) {
      const ProcessId ipid = re_inactive_queue.front();
      re_inactive_queue.pop_front();
      (void)WakeBlockedProcess(ipid, ProcWaitKind::kInactiveZero);
    }
    return true;
  }

  // 3. RE-NBA REGION (IEEE 1800-2023 §4.4.2.8 — program `<=` updates & `->>` triggers)
  if (!re_nba_signal_queue.empty() || !re_nba_array_queue.empty() ||
      !re_nba_event_triggers.empty()) {
    current_region = SimRegion::kReNba;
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

// =============================================================================
// 4. Public External Callback Scheduling & Signal Mutation APIs
// =============================================================================

void Kernel::ScheduleAfterDelay(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->rw_synch_callbacks.push_back(std::move(cb));
  } else {
    const uint64_t target = SaturatingAddTime(now_, delay);
    impl_->time_wheel[target].EnsureExtras().ext_callbacks.push_back(std::move(cb));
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
    impl_->time_wheel[*abs_time].EnsureExtras().start_of_sim_time_callbacks.push_back(
        std::move(cb));
  }
}

void Kernel::ScheduleNbaSynch(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->nba_synch_callbacks.push_back(std::move(cb));
  } else {
    const uint64_t target = SaturatingAddTime(now_, delay);
    impl_->time_wheel[target].EnsureExtras().nba_synch_callbacks.push_back(std::move(cb));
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
    const uint64_t target = SaturatingAddTime(now_, delay);
    impl_->time_wheel[target].EnsureExtras().rw_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleReadOnlySynch(ExternalCallback cb) {
  if (cb) {
    impl_->ro_synch_callbacks.push_back(std::move(cb));
    impl_->time_slot_settled = false;
  }
}

void Kernel::ScheduleReadOnlySynchAfterDelay(uint64_t delay, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (delay == 0u) {
    impl_->ro_synch_callbacks.push_back(std::move(cb));
    impl_->time_slot_settled = false;
  } else {
    const uint64_t target = SaturatingAddTime(now_, delay);
    impl_->time_wheel[target].EnsureExtras().ro_synch_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleAtEndOfSimTime(std::optional<uint64_t> abs_time, ExternalCallback cb) {
  if (!cb) {
    return;
  }
  if (!abs_time.has_value() || *abs_time <= now_) {
    impl_->end_of_sim_time_callbacks.push_back(std::move(cb));
    impl_->time_slot_settled = false;
  } else {
    impl_->time_wheel[*abs_time].EnsureExtras().end_of_sim_time_callbacks.push_back(std::move(cb));
  }
}

void Kernel::ScheduleNextSimTime(ExternalCallback cb) {
  if (cb) {
    impl_->next_sim_time_callbacks.push_back(std::move(cb));
  }
}

void Kernel::RequestFinish() {
  impl_->RequestSystemFinish();
}

Status Kernel::FinishSession() {
  SVPP_RETURN_IF_ERROR(impl_->EnsureInitialized());
  if (impl_->term_state != Impl::SimTermState::kStoppedExternally) {
    impl_->term_state = Impl::SimTermState::kFinishedBySysTask;
  }
  return impl_->RunFinalBlocksIfNeeded();
}

void Kernel::SyncRunResultSummary(RunResult& out) const {
  out.end_time = now_;
  out.delta_count = impl_->delta_count;
  out.stopped_externally = (impl_->term_state == Impl::SimTermState::kStoppedExternally);
  out.stdout_text = impl_->stdout_buf;
  out.assertions_passed = impl_->assertions_passed;
  out.assertions_failed = impl_->assertions_failed;
  out.assertions_vacuous = impl_->assertions_vacuous;
  out.assertions_covered = impl_->assertions_covered;
  out.assertions_disabled = impl_->assertions_disabled;
  out.assertions_killed = impl_->assertions_killed;
  out.error_count = impl_->error_count;
  out.fatal_count = impl_->fatal_count;
  out.xprop_merges = impl_->xprop_merges;
  out.xprop_2state_losses = impl_->xprop_2state_losses;
  out.assertion_events = impl_->assertion_events;
  out.assertion_stats = impl_->assertion_stats;
  out.illegal_bin_hits = impl_->illegal_bin_hits;
  out.power_events = impl_->power_events;
  out.pst_transitions = impl_->pst_transitions;
}

std::string_view Kernel::StdoutText() const noexcept {
  return impl_->stdout_buf;
}

Status Kernel::ExternalDeposit(SignalId sig, const Logic4& val) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  impl_->CommitSignalWrite(design_, state_, sig, val, ProcessId::Invalid());
  impl_->time_slot_settled = false;
  return OkStatus();
}

Status Kernel::ExternalForce(SignalId sig, const Logic4& val) {
  SVPP_RETURN_IF_ERROR(impl_->ApplyForce(design_, state_, sig, val, ProcessId::Invalid()));
  impl_->time_slot_settled = false;
  return OkStatus();
}

Status Kernel::ExternalForceSlice(SignalId sig, uint32_t lsb, uint32_t width, const Logic4& val) {
  SVPP_RETURN_IF_ERROR(
      impl_->ApplyForceSlice(design_, state_, sig, lsb, width, val, ProcessId::Invalid()));
  impl_->time_slot_settled = false;
  return OkStatus();
}

Status Kernel::ExternalRelease(SignalId sig) {
  SVPP_RETURN_IF_ERROR(impl_->ApplyRelease(design_, state_, sig, ProcessId::Invalid()));
  impl_->time_slot_settled = false;
  return OkStatus();
}

Status Kernel::ExternalReleaseSlice(SignalId sig, uint32_t lsb, uint32_t width) {
  SVPP_RETURN_IF_ERROR(
      impl_->ApplyReleaseSlice(design_, state_, sig, lsb, width, ProcessId::Invalid()));
  impl_->time_slot_settled = false;
  return OkStatus();
}

Status Kernel::ExternalWriteArrayElem(ArrayId arr, uint32_t linear_idx, const Logic4& val) {
  if (!arr.IsValid() || arr.Index() >= design_.arrays.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid ArrayId"));
  }
  if (linear_idx >= design_.arrays[arr.Index()].total_elems) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "array element index out of bounds"));
  }
  impl_->CommitArrayWrite(state_, arr, linear_idx, val, std::nullopt, 0u);
  impl_->time_slot_settled = false;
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
