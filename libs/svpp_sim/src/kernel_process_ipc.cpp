// =============================================================================
// libs/svpp_sim/src/kernel_process_ipc.cpp — IEEE 1800-2023 §9 & §15 Runtime
// =============================================================================
// Implements cohesive runtime support for:
//   - §9.3.2 Shared lexical locals across `fork..join*` & `automatic` capture
//   - §9.6.2 Cross-process & in-process `disable <named_block>`
//   - §9.6.3 / §9.7 Recursive `disable fork` & `process::kill()` with cleanup
//   - §9.7 / §18.14 Per-process RNG (`srandom`, `get_randstate`, `set_randstate`)
//   - §15.3 / §15.4 Dead-waiter-safe FIFO `semaphore` & `mailbox` wakeups
//   - §15.5.4 `wait_order` ordered event tracking
// =============================================================================

/// @file kernel_process_ipc.cpp
/// @brief IEEE 1800-2023 §9 & §15 process lifecycle, `fork..join*`, `wait_order`, IPC, and
/// per-process RNG stability.

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <ranges>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

uint64_t MixSplitMix64(uint64_t x) noexcept {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27u)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31u);
}

}  // namespace

const Logic4& Kernel::Impl::ReadLocalSlot(uint32_t slot,
                                          const std::vector<Logic4>& locals) const noexcept {
  if (&locals == current_locals_base_ && current_shared_cells_ != nullptr &&
      slot < current_shared_cells_->size()) {
    if (const uint32_t cell = (*current_shared_cells_)[slot]; cell != 0u) {
      if (const Logic4* p = hvl_heap.GetLocalCell(cell); p != nullptr) {
        return *p;
      }
    }
  }
  return locals[slot];
}

Logic4& Kernel::Impl::MutLocalSlot(uint32_t slot, std::vector<Logic4>& locals) noexcept {
  if (&locals == current_locals_base_ && current_shared_cells_ != nullptr &&
      slot < current_shared_cells_->size()) {
    if (const uint32_t cell = (*current_shared_cells_)[slot]; cell != 0u) {
      if (Logic4* p = hvl_heap.GetLocalCell(cell); p != nullptr) {
        return *p;
      }
    }
  }
  return locals[slot];
}

std::vector<Logic4> Kernel::Impl::SnapshotEffectiveLocals(
    const std::vector<Logic4>& locals, const std::vector<uint32_t>& shared_cells) const {
  std::vector<Logic4> snap = locals;
  const size_t n = std::min(snap.size(), shared_cells.size());
  for (size_t i = 0; i < n; ++i) {
    if (const uint32_t cell = shared_cells[i]; cell != 0u) {
      if (const Logic4* p = hvl_heap.GetLocalCell(cell); p != nullptr) {
        snap[i] = *p;
      }
    }
  }
  return snap;
}

void Kernel::Impl::PromoteLocalsToSharedCells(std::vector<Logic4>& locals,
                                              std::vector<uint32_t>& shared_cells) {
  if (shared_cells.size() < locals.size()) {
    shared_cells.resize(locals.size(), 0u);
  }
  for (size_t i = 0; i < locals.size(); ++i) {
    if (shared_cells[i] == 0u) {
      shared_cells[i] = hvl_heap.AllocLocalCell(locals[i]);
    }
  }
}

void Kernel::Impl::DetachAutoLocalSlots(const ir::SimDesign& design, ProcessId pid,
                                        const std::vector<uint32_t>& auto_slots) {
  if (auto_slots.empty() || !pid.IsValid() || pid.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& pr = procs[pid.Index()];
  const std::vector<ir::LocalSlotMeta>* metas = ActiveLocalMetasForProc(design, pid);
  for (const uint32_t slot : auto_slots) {
    if (slot < pr.shared_local_cells.size() && pr.shared_local_cells[slot] != 0u) {
      pr.shared_local_cells[slot] = 0u;
    }
    if (metas != nullptr && slot < metas->size() && slot < pr.locals.size()) {
      pr.locals[slot] = AllocInitialLocalValue((*metas)[slot]);
    }
  }
}

void Kernel::Impl::SpawnForkChildren(const ir::ForkIrStmt& node, ProcessId parent_pid,
                                     std::vector<Logic4>& parent_locals,
                                     std::vector<uint32_t>& parent_shared_cells,
                                     std::optional<uint32_t> origin_sub_id, ObjectId parent_this,
                                     bool parent_reactive, ScopeId parent_prog, bool& suspended) {
  if (node.branches.empty()) {
    return;
  }
  PromoteLocalsToSharedCells(parent_locals, parent_shared_cells);
  const uint32_t gid = next_fork_group_id++;
  const std::vector<Logic4> locals_copy = parent_locals;
  const std::vector<uint32_t> cells_copy = parent_shared_cells;

  for (const ir::IrStmtPtr& br : node.branches) {
    const ProcessId child_pid(static_cast<uint32_t>(procs.size()));
    ProcRuntime child;
    child.locals = locals_copy;
    child.shared_local_cells = cells_copy;
    child.origin_subprogram_id = origin_sub_id;
    child.parent_proc = parent_pid;
    child.fork_group_id = gid;
    child.current_this = parent_this;
    child.is_reactive = parent_reactive;
    child.owner_scope = (parent_pid.IsValid() && parent_pid.Index() < procs.size())
                            ? procs[parent_pid.Index()].owner_scope
                            : ScopeId::Invalid();
    child.program_scope = parent_prog;
    // IEEE 1800-2023 §18.14.1: deterministic per-child RNG seeded from parent stream
    // strictly in source order (independent of sibling forks or global ProcessId counts).
    uint64_t& parent_rng = ActivePrngState(parent_pid);
    parent_rng = MixSplitMix64(parent_rng);
    child.rng_state = MixSplitMix64(parent_rng ^ 0xA5A5A5A55A5A5A5AULL);
    child.rng_initialized = true;
    child.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = br.get()});
    procs.push_back(std::move(child));
    RegisterGcHvlProc(child_pid);
    if (parent_pid.IsValid() && parent_pid.Index() < procs.size()) {
      RegisterGcHvlProc(parent_pid);
      procs[parent_pid.Index()].AddChildProc(child_pid);
    }
    EnqueueActive(child_pid);
  }
  // Re-establish pointers if `procs.push_back` reallocated the vector.
  if (parent_pid.IsValid() && parent_pid.Index() < procs.size()) {
    if (node.join_kind == ir::IrForkJoinKind::kJoin ||
        node.join_kind == ir::IrForkJoinKind::kJoinAny) {
      BlockProcess(parent_pid, ProcWaitKind::kFork);
      procs[parent_pid.Index()].waiting_fork_group = gid;
      procs[parent_pid.Index()].wait_any_mode = (node.join_kind == ir::IrForkJoinKind::kJoinAny);
      suspended = true;
    }
  }
}

void Kernel::Impl::CancelAllProcessWaits(ProcessId pid) {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& pr = procs[pid.Index()];
  ++pr.wait_gen;
  pr.waiting_on_static_event = false;
  switch (pr.wait_kind) {
    case ProcWaitKind::kNone:
      break;
    case ProcWaitKind::kEvent:
      hvl_heap.CancelWaiter(pid);
      for (SignalId sig : pr.waiting_signals) {
        if (sig.IsValid() && sig.Index() < dynamic_waiters.size()) {
          std::erase_if(dynamic_waiters[sig.Index()],
                        [pid](const DynamicWaiter& dw) { return dw.proc == pid; });
        }
      }
      pr.waiting_signals.clear();
      if (pr.waiting_sva_mon < sva_monitors.size()) {
        std::erase(sva_monitors[pr.waiting_sva_mon].event_waiters, pid);
      }
      pr.waiting_sva_mon = UINT32_MAX;
      break;
    case ProcWaitKind::kCycleDelay:
      for (SignalId sig : pr.waiting_signals) {
        if (sig.IsValid() && sig.Index() < dynamic_waiters.size()) {
          std::erase_if(dynamic_waiters[sig.Index()],
                        [pid](const DynamicWaiter& dw) { return dw.proc == pid; });
        }
      }
      pr.waiting_signals.clear();
      break;
    case ProcWaitKind::kDelay:
      if (pr.waiting_delay_time != UINT64_MAX) {
        if (auto it = time_wheel.find(pr.waiting_delay_time); it != time_wheel.end()) {
          std::erase(it->second.wake_procs, pid);
        }
        pr.waiting_delay_time = UINT64_MAX;
      } else {
        for (auto& [t, slot] : time_wheel) {
          (void)t;
          std::erase(slot.wake_procs, pid);
        }
      }
      break;
    case ProcWaitKind::kInactiveZero:
      std::erase(pr.is_reactive ? re_inactive_queue : inactive_queue, pid);
      break;
    case ProcWaitKind::kFork:
      pr.waiting_fork_group = 0u;
      pr.wait_any_mode = false;
      break;
    case ProcWaitKind::kSemaphore:
    case ProcWaitKind::kMailbox:
      hvl_heap.CancelWaiter(pid);
      break;
    case ProcWaitKind::kCondWait:
      std::erase(cond_waiters, pid);
      std::erase(cond_waiters_always_poll_, pid);
      if (pid.Index() < cond_waiter_dirty_.size() && cond_waiter_dirty_[pid.Index()] != 0u) {
        cond_waiter_dirty_[pid.Index()] = 0u;
        std::erase(dirty_cond_waiters_, pid);
      }
      break;
    case ProcWaitKind::kAwait:
      if (pr.await_target.IsValid() && pr.await_target.Index() < procs.size()) {
        std::erase(procs[pr.await_target.Index()].await_waiters, pid);
      }
      pr.await_target = ProcessId::Invalid();
      break;
    case ProcWaitKind::kExpect:
      if (pr.waiting_sva_mon < sva_monitors.size()) {
        std::erase_if(sva_monitors[pr.waiting_sva_mon].prop_attempts,
                      [pid](const SvaPropAttempt& att) { return att.expect_waiter == pid; });
      }
      pr.waiting_sva_mon = UINT32_MAX;
      break;
    case ProcWaitKind::kWaitOrder:
      std::erase_if(wait_order_waiters, [pid](const WaitOrderWaiter& w) { return w.proc == pid; });
      break;
  }
  pr.wait_kind = ProcWaitKind::kNone;
  if (pr.lifecycle == ProcLifecycle::kBlocked) {
    pr.lifecycle = ProcLifecycle::kReady;
  }
  assert(pr.CheckInvariant());
}

void Kernel::Impl::DrainSemaphoreWaiters(SemaphoreSlot& sem) {
  while (!sem.waiters.empty()) {
    const SemaphoreSlot::Waiter& front = sem.waiters.front();
    if (!front.proc.IsValid() || front.proc.Index() >= procs.size() ||
        !procs[front.proc.Index()].IsBlockedOn(ProcWaitKind::kSemaphore)) {
      sem.waiters.pop_front();
      continue;
    }
    if (sem.keys >= front.requested) {
      const ProcessId w = front.proc;
      sem.keys -= front.requested;
      sem.waiters.pop_front();
      (void)WakeBlockedProcess(w, ProcWaitKind::kSemaphore);
    } else {
      break;  // IEEE §15.3.2 strict FIFO fairness.
    }
  }
}

void Kernel::Impl::DrainAllSemaphores() {
  for (SemaphoreSlot& sem : hvl_heap.Semaphores()) {
    if (!sem.waiters.empty()) {
      DrainSemaphoreWaiters(sem);
    }
  }
}

void Kernel::Impl::WakeNextMailboxGetter(MailboxSlot& mb) {
  while (!mb.get_waiters.empty()) {
    const ProcessId w = mb.get_waiters.front();
    mb.get_waiters.pop_front();
    if (WakeBlockedProcess(w, ProcWaitKind::kMailbox)) {
      return;
    }
  }
}

void Kernel::Impl::WakeNextMailboxPutter(MailboxSlot& mb) {
  while (!mb.put_waiters.empty()) {
    const ProcessId w = mb.put_waiters.front();
    mb.put_waiters.pop_front();
    if (WakeBlockedProcess(w, ProcWaitKind::kMailbox)) {
      return;
    }
  }
}

void Kernel::Impl::DisableDescendants(ProcessId parent_id) {
  if (!parent_id.IsValid() || parent_id.Index() >= procs.size()) {
    return;
  }
  auto& cp = procs[parent_id.Index()].child_procs;
  if (cp == nullptr || cp->empty()) {
    return;
  }
  std::vector<ProcessId> children = std::move(*cp);
  cp->clear();
  for (ProcessId cid : children) {
    if (cid.IsValid() && cid.Index() < procs.size() && !procs[cid.Index()].IsTerminal()) {
      KillProcess(cid);
    }
  }
}

void Kernel::Impl::KillProcess(ProcessId target) {
  if (!target.IsValid() || target.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& pr = procs[target.Index()];
  if (pr.IsTerminal()) {
    return;
  }
  if (target.Index() < is_batch_ff_proc_.size() && is_batch_ff_proc_[target.Index()] != 0u) {
    batch_ff_perturbed_ = true;
  }
  CancelAllProcessWaits(target);
  pr.lifecycle = ProcLifecycle::kKilled;
  pr.wait_kind = ProcWaitKind::kNone;
  pr.suspended = false;
  pr.resume_pending = false;
  assert(pr.CheckInvariant());
  for (ExecFrame& f : pr.frames) {
    if (f.payload != nullptr && f.payload->dpi_fiber != nullptr) {
      f.payload->dpi_fiber->Abort();
      f.payload->dpi_fiber.reset();
    }
  }
  pr.frames.clear();
  pr.active_task_frame_idx = -1;
  DrainAllSemaphores();
  // IEEE 1800-2023 §9.7: `kill()` terminates the target process and all its subprocesses.
  DisableDescendants(target);
  NotifyProcessFinished(target);
}

void Kernel::Impl::DisableNamedBlock(const ir::SimDesign& design, ProcessId caller_pid,
                                     std::string_view target_block) {
  (void)design;
  // IEEE 1800-2023 §9.6.2: terminate all active executions of the named block across processes.
  for (size_t pi = 0; pi < procs.size(); ++pi) {
    if (procs[pi].IsTerminal()) {
      continue;
    }
    auto& fstack = procs[pi].frames;
    std::optional<size_t> match_idx;
    for (size_t fi = fstack.size(); fi-- > 0;) {
      if (fstack[fi].kind == ExecFrame::Kind::kBlock && fstack[fi].stmt != nullptr) {
        if (const auto* blk = std::get_if<ir::BlockIrStmt>(&fstack[fi].stmt->node);
            blk != nullptr && blk->label == target_block) {
          match_idx = fi;
          break;
        }
      }
    }
    if (!match_idx.has_value()) {
      continue;
    }
    if (pi < is_batch_ff_proc_.size() && is_batch_ff_proc_[pi] != 0u) {
      batch_ff_perturbed_ = true;
    }
    const ProcessId target_pid(static_cast<uint32_t>(pi));
    const bool was_waiting_fork = procs[pi].IsBlockedOn(ProcWaitKind::kFork);
    const uint32_t wait_group = procs[pi].waiting_fork_group;
    while (fstack.size() > *match_idx) {
      ExecFrame popped = std::move(fstack.back());
      fstack.pop_back();
      if (popped.payload != nullptr && popped.payload->dpi_fiber != nullptr) {
        popped.payload->dpi_fiber->Abort();
        popped.payload->dpi_fiber.reset();
      }
      if (popped.kind == ExecFrame::Kind::kTaskCall && popped.payload != nullptr) {
        procs[pi].locals = std::move(popped.payload->saved_locals);
        procs[pi].shared_local_cells = std::move(popped.payload->saved_shared_local_cells);
        procs[pi].current_this = popped.payload->saved_this;
      }
    }
    procs[pi].RecomputeActiveTaskFrameIdx();
    CancelAllProcessWaits(target_pid);
    DrainAllSemaphores();
    if (was_waiting_fork && procs[pi].child_procs != nullptr && !procs[pi].child_procs->empty()) {
      std::vector<ProcessId> to_kill;
      for (ProcessId cid : *procs[pi].child_procs) {
        if (cid.IsValid() && cid.Index() < procs.size() && !procs[cid.Index()].IsTerminal() &&
            (wait_group == 0u || procs[cid.Index()].fork_group_id == wait_group)) {
          to_kill.push_back(cid);
        }
      }
      for (ProcessId cid : to_kill) {
        KillProcess(cid);
      }
    }
    if (target_pid != caller_pid) {
      if (procs[pi].frames.empty()) {
        MarkProcessFinished(target_pid);
        NotifyProcessFinished(target_pid);
      } else if (procs[pi].suspended) {
        procs[pi].resume_pending = true;
      } else {
        EnqueueActive(target_pid);
      }
    }
  }
}

void Kernel::Impl::TriggerEventHandle(uint32_t handle, uint64_t now) {
  if (auto* ev = hvl_heap.GetEvent(handle); ev != nullptr) {
    ev->last_triggered_time = now;
    std::vector<ProcessId> waiters = std::move(ev->waiters);
    ev->waiters.clear();
    for (ProcessId w : waiters) {
      (void)WakeBlockedProcess(w, ProcWaitKind::kEvent);
    }
  }

  // IEEE 1800-2023 §15.5.4: advance or fail any active `wait_order` waiters listening on `handle`.
  if (wait_order_waiters.empty() || handle == 0u) {
    return;
  }
  std::vector<WaitOrderWaiter> remaining;
  remaining.reserve(wait_order_waiters.size());
  std::vector<WaitOrderWaiter> snap = std::move(wait_order_waiters);
  wait_order_waiters.clear();
  for (WaitOrderWaiter& w : snap) {
    if (!w.proc.IsValid() || w.proc.Index() >= procs.size() ||
        !procs[w.proc.Index()].IsBlockedOn(ProcWaitKind::kWaitOrder)) {
      continue;
    }
    if (w.next_idx < w.event_handles.size() && w.event_handles[w.next_idx] == handle) {
      ++w.next_idx;
      if (w.next_idx >= w.event_handles.size()) {
        if (w.pass_stmt != nullptr) {
          procs[w.proc.Index()].frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = w.pass_stmt});
        }
        (void)WakeBlockedProcess(w.proc, ProcWaitKind::kWaitOrder);
        continue;
      }
      remaining.push_back(std::move(w));
      continue;
    }
    bool out_of_order = false;
    for (size_t k = w.next_idx + 1u; k < w.event_handles.size(); ++k) {
      if (w.event_handles[k] == handle) {
        out_of_order = true;
        break;
      }
    }
    if (out_of_order) {
      if (w.fail_stmt != nullptr) {
        procs[w.proc.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = w.fail_stmt});
      } else {
        ++error_count;
        EmitStdout("Error: wait_order events triggered out of order (IEEE 1800 §15.5.4)\n");
      }
      (void)WakeBlockedProcess(w.proc, ProcWaitKind::kWaitOrder);
      continue;
    }
    remaining.push_back(std::move(w));
  }
  for (auto& r : remaining) {
    wait_order_waiters.push_back(std::move(r));
  }
}

void Kernel::Impl::ExecWaitOrderStmt(const ir::SimDesign& design, const StateBuffer& state,
                                     ProcessId pid, const ir::WaitOrderIrStmt& node, SourceLoc loc,
                                     uint64_t now, bool& suspended) {
  std::vector<uint32_t> handles;
  handles.reserve(node.events.size());
  for (const ir::IrExprPtr& ev_expr : node.events) {
    if (ev_expr == nullptr) {
      continue;
    }
    const EvalVal ev_v = EvalExpr(design, state, *ev_expr, procs[pid.Index()].locals, now, 0);
    handles.push_back(static_cast<uint32_t>(ev_v.logic.ToU64().value_or(0)));
  }
  size_t start_idx = 0;
  // IEEE 1800-2023 §15.5.4: the first event may already be triggered in the current time step.
  if (!handles.empty()) {
    if (const auto* ev0 = hvl_heap.GetEvent(handles[0]); ev0 != nullptr &&
                                                         ev0->last_triggered_time.has_value() &&
                                                         *ev0->last_triggered_time == now) {
      start_idx = 1u;
    }
  }
  if (start_idx >= handles.size()) {
    if (node.pass_stmt != nullptr) {
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.pass_stmt.get()});
    }
    return;
  }
  wait_order_waiters.push_back(WaitOrderWaiter{
      .proc = pid,
      .event_handles = std::move(handles),
      .next_idx = start_idx,
      .pass_stmt = node.pass_stmt.get(),
      .fail_stmt = node.fail_stmt.get(),
      .loc = loc,
  });
  BlockProcess(pid, ProcWaitKind::kWaitOrder);
  suspended = true;
}

void Kernel::Impl::SeedTopLevelProcessRngs() {
  for (size_t i = 0; i < procs.size(); ++i) {
    procs[i].rng_state =
        MixSplitMix64(prng_state ^ (static_cast<uint64_t>(i + 1u) * 0x9E3779B97F4A7C15ULL));
    procs[i].rng_initialized = true;
  }
}

void Kernel::Impl::SeedNewObjectRng(ObjectId oid) {
  auto* obj = hvl_heap.GetObject(oid);
  if (obj == nullptr) {
    return;
  }
  uint64_t& thread_rng = ActivePrngState(current_proc_);
  thread_rng = MixSplitMix64(thread_rng);
  obj->rng_state = MixSplitMix64(thread_rng ^ 0x517CC1B727220A95ULL);
  obj->rng_initialized = true;
}

uint64_t& Kernel::Impl::ActivePrngState(ProcessId pid) {
  if (pid.IsValid() && pid.Index() < procs.size()) {
    ProcRuntime& pr = procs[pid.Index()];
    if (!pr.rng_initialized) {
      pr.rng_state =
          MixSplitMix64(prng_state ^ (static_cast<uint64_t>(pid.raw + 1u) * 0x9E3779B97F4A7C15ULL));
      pr.rng_initialized = true;
    }
    return pr.rng_state;
  }
  return prng_state;
}

uint64_t& Kernel::Impl::ObjectRngState(ObjectId oid) {
  if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
    if (!obj->rng_initialized) {
      SeedNewObjectRng(oid);
    }
    return obj->rng_state;
  }
  return ActivePrngState(current_proc_);
}

void Kernel::Impl::ProcessSrandom(ProcessId target, int64_t seed) {
  if (!target.IsValid() || target.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& pr = procs[target.Index()];
  pr.rng_state = MixSplitMix64(static_cast<uint64_t>(seed));
  pr.rng_initialized = true;
}

std::string Kernel::Impl::ProcessGetRandstate(ProcessId target) {
  const uint64_t st = ActivePrngState(target);
  return fmt::format("SVPP_RNG:{:016x}", st);
}

void Kernel::Impl::ProcessSetRandstate(ProcessId target, std::string_view state_str) {
  if (!target.IsValid() || target.Index() >= procs.size()) {
    return;
  }
  if (state_str.starts_with("SVPP_RNG:")) {
    state_str.remove_prefix(9u);
  } else if (state_str.starts_with("SVPP_OBJ_RNG:")) {
    state_str.remove_prefix(13u);
  }
  const std::string hex_copy(state_str);
  char* end_ptr = nullptr;
  const uint64_t parsed = std::strtoull(hex_copy.c_str(), &end_ptr, 16);
  if (end_ptr != hex_copy.c_str()) {
    procs[target.Index()].rng_state = parsed;
    procs[target.Index()].rng_initialized = true;
  }
}

void Kernel::Impl::ObjectSrandom(ObjectId target, int64_t seed) {
  auto* obj = hvl_heap.GetObject(target);
  if (obj == nullptr) {
    return;
  }
  obj->rng_state = MixSplitMix64(static_cast<uint64_t>(seed));
  obj->rng_initialized = true;
  if (owner_kernel_ != nullptr && owner_kernel_->solver_ != nullptr) {
    owner_kernel_->solver_->ResetObjectState(target);
  }
}

std::string Kernel::Impl::ObjectGetRandstate(ObjectId target) {
  const uint64_t st = ObjectRngState(target);
  return fmt::format("SVPP_OBJ_RNG:{:016x}", st);
}

void Kernel::Impl::ObjectSetRandstate(ObjectId target, std::string_view state_str) {
  auto* obj = hvl_heap.GetObject(target);
  if (obj == nullptr) {
    return;
  }
  if (state_str.starts_with("SVPP_OBJ_RNG:")) {
    state_str.remove_prefix(13u);
  } else if (state_str.starts_with("SVPP_RNG:")) {
    state_str.remove_prefix(9u);
  }
  const std::string hex_copy(state_str);
  char* end_ptr = nullptr;
  const uint64_t parsed = std::strtoull(hex_copy.c_str(), &end_ptr, 16);
  if (end_ptr != hex_copy.c_str()) {
    obj->rng_state = parsed;
    obj->rng_initialized = true;
  }
}

uint32_t Kernel::Impl::NextProcessSolveSeed(ProcessId pid) {
  uint64_t& st = ActivePrngState(pid);
  st = MixSplitMix64(st);
  const uint64_t mixed = MixSplitMix64(st ^ 0xD6E8FEB86659FD93ULL);
  const auto seed32 = static_cast<uint32_t>(mixed ^ (mixed >> 32u));
  return (seed32 == 0u) ? 1u : seed32;
}

uint32_t Kernel::Impl::NextObjectSolveSeed(ObjectId oid) {
  uint64_t& st = ObjectRngState(oid);
  st = MixSplitMix64(st);
  const uint64_t mixed = MixSplitMix64(st ^ 0xD6E8FEB86659FD93ULL);
  const auto seed32 = static_cast<uint32_t>(mixed ^ (mixed >> 32u));
  return (seed32 == 0u) ? 1u : seed32;
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::TryEvalObjectRngMethodExpr(
    const ir::SimDesign& design, const StateBuffer& state, ObjectId oid,
    const ir::HvlMethodCallIrExpr& mc, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  if (mc.method == "get_randstate") {
    return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = ObjectGetRandstate(oid)};
  }
  if (mc.method == "srandom" && !mc.args.empty()) {
    const EvalVal sv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
    const auto seed =
        static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
    ObjectSrandom(oid, seed);
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (mc.method == "set_randstate" && !mc.args.empty()) {
    const EvalVal sv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
    ObjectSetRandstate(oid, sv.str);
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  return std::nullopt;
}

bool Kernel::Impl::TryExecObjectRngMethodStmt(const ir::SimDesign& design, const StateBuffer& state,
                                              ObjectId oid, const ir::HvlMethodCallIrStmt& node,
                                              const std::vector<Logic4>& locals, uint64_t now,
                                              uint32_t rec_depth) {
  if (node.method == "srandom" && !node.args.empty()) {
    const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
    const auto seed =
        static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
    ObjectSrandom(oid, seed);
    return true;
  }
  if (node.method == "set_randstate" && !node.args.empty()) {
    const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
    ObjectSetRandstate(oid, sv.str);
    return true;
  }
  if (node.method == "get_randstate") {
    (void)ObjectGetRandstate(oid);
    return true;
  }
  return false;
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::EvalProcessMethodExpr(
    const ir::SimDesign& design, const StateBuffer& state, uint32_t h,
    const ir::HvlMethodCallIrExpr& mc, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  const ProcessId tpid =
      (h > 0u && (h - 1u) < procs.size()) ? ProcessId(h - 1u) : ProcessId::Invalid();
  if (mc.method == "status") {
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, ProcessStatusCode(tpid), true)};
  }
  if (mc.method == "get_randstate") {
    return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = ProcessGetRandstate(tpid)};
  }
  if (mc.method == "srandom" && !mc.args.empty() && tpid.IsValid()) {
    const EvalVal sv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
    const auto seed =
        static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
    ProcessSrandom(tpid, seed);
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (mc.method == "set_randstate" && !mc.args.empty() && tpid.IsValid()) {
    const EvalVal sv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
    ProcessSetRandstate(tpid, sv.str);
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  return std::nullopt;
}

std::vector<uint32_t>* Kernel::Impl::ResolveRefSharedCells(const RefBinding& rb) {
  if (rb.sync_shared_cells != nullptr) {
    return rb.sync_shared_cells;
  }
  if (rb.proc_frame_owner.has_value() && current_proc_.IsValid() &&
      current_proc_.Index() < procs.size()) {
    auto& frames = procs[current_proc_.Index()].frames;
    if (*rb.proc_frame_owner < frames.size() && frames[*rb.proc_frame_owner].payload != nullptr) {
      return &frames[*rb.proc_frame_owner].payload->saved_shared_local_cells;
    }
  }
  return nullptr;
}

void Kernel::Impl::NotifyForkChildFinished(ProcessId child_id) {
  const ProcessId parent_id = procs[child_id.Index()].parent_proc;
  if (!parent_id.IsValid() || parent_id.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& parent = procs[parent_id.Index()];
  if (parent.child_procs != nullptr) {
    auto& children = *parent.child_procs;
    for (size_t i = 0; i < children.size(); ++i) {
      if (children[i] == child_id) {
        children[i] = children.back();
        children.pop_back();
        break;
      }
    }
  }
  if (!parent.IsTerminal() && procs[child_id.Index()].child_procs != nullptr &&
      !procs[child_id.Index()].child_procs->empty()) {
    std::vector<ProcessId> grand = std::move(*procs[child_id.Index()].child_procs);
    procs[child_id.Index()].child_procs->clear();
    for (ProcessId gc : grand) {
      if (gc.IsValid() && gc.Index() < procs.size() && !procs[gc.Index()].IsTerminal()) {
        procs[gc.Index()].parent_proc = parent_id;
        procs[gc.Index()].fork_group_id = 0u;
        parent.AddChildProc(gc);
      }
    }
  }
  if (!parent.IsBlockedOn(ProcWaitKind::kFork)) {
    return;
  }
  const uint32_t group = parent.waiting_fork_group;
  const uint32_t child_fg = procs[child_id.Index()].fork_group_id;
  if (parent.wait_any_mode) {
    if (child_fg != 0u && (group == 0u || child_fg == group)) {
      (void)WakeBlockedProcess(parent_id, ProcWaitKind::kFork);
    }
    return;
  }
  bool any_running = false;
  if (parent.child_procs != nullptr) {
    for (ProcessId cid : *parent.child_procs) {
      if (cid.IsValid() && cid.Index() < procs.size() && !procs[cid.Index()].IsTerminal()) {
        const uint32_t cfg = procs[cid.Index()].fork_group_id;
        if ((group == 0u && cfg != 0u) || (group != 0u && cfg == group)) {
          any_running = true;
          break;
        }
      }
    }
  }
  if (!any_running) {
    (void)WakeBlockedProcess(parent_id, ProcWaitKind::kFork);
  }
}

void Kernel::Impl::NotifyProcessFinished(ProcessId pid) {
  if (pid.Index() < procs.size()) {
    std::vector<ProcessId> waiters = std::move(procs[pid.Index()].await_waiters);
    procs[pid.Index()].await_waiters.clear();
    for (ProcessId w : waiters) {
      (void)WakeBlockedProcess(w, ProcWaitKind::kAwait);
    }
  }
  NotifyForkChildFinished(pid);
  if (owner_kernel_ != nullptr) {
    CheckProgramAutoExit(owner_kernel_->design_, pid);
  }
}

}  // namespace svpp::sim
