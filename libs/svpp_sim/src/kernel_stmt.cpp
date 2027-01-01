// =============================================================================
// kernel_stmt.cpp — Procedural Process Frame Machine & Task Frame Management
// =============================================================================

/// @file kernel_stmt.cpp
/// @brief Implements `Kernel::Impl::RunProceduralProcess` (explicit stack-frame
///        interpreter supporting arbitrary task/delay/event suspension),
///        `FinishTaskCallFrame`, and `ActiveLocalMetasForProc`.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <ranges>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Status Kernel::Impl::RunProceduralProcess(const ir::SimDesign& design, StateBuffer& state,
                                          ProcessId pid, uint64_t now,
                                          const std::filesystem::path& work_dir) {
  if (procs[pid.Index()].IsTerminal() || procs[pid.Index()].IsBlocked()) {
    return OkStatus();
  }
  if (procs[pid.Index()].suspended) {
    procs[pid.Index()].resume_pending = true;
    return OkStatus();
  }
  const ProcessId saved_proc = current_proc_;
  struct ScopedCurrentProc {
    ProcessId& cur;
    ProcessId prev;
    ~ScopedCurrentProc() noexcept { cur = prev; }
  } proc_guard{current_proc_, saved_proc};
  current_proc_ = pid;
  mut_state_for_calls_ = &state;
  const ScopedTemplateContext tmpl_guard(*this,
                                         (pid.Index() < design.processes.size())
                                             ? design.ProcessSigTable(design.processes[pid.Index()])
                                             : std::span<const SignalId>{},
                                         (pid.Index() < design.processes.size())
                                             ? design.ProcessArrTable(design.processes[pid.Index()])
                                             : std::span<const ArrayId>{});
  uint64_t activation_loop_iters = 0;

  auto clear_call_ctx = [&]() noexcept {
    if (pid.Index() < procs.size() && procs[pid.Index()].lifecycle == ProcLifecycle::kRunning) {
      procs[pid.Index()].lifecycle = ProcLifecycle::kReady;
      assert(procs[pid.Index()].CheckInvariant());
    }
    mut_state_for_calls_ = nullptr;
    caller_locals_for_calls_ = nullptr;
    current_locals_base_ = nullptr;
    current_shared_cells_ = nullptr;
    current_local_metas_ = nullptr;
    current_subprogram_full_path_ = {};
    current_subprogram_id_.reset();
    active_ref_bindings_ = nullptr;
  };

  procs[pid.Index()].lifecycle = ProcLifecycle::kRunning;
  assert(procs[pid.Index()].CheckInvariant());

  while (!procs[pid.Index()].frames.empty() && !procs[pid.Index()].IsTerminal() &&
         !procs[pid.Index()].IsBlocked() && !procs[pid.Index()].suspended &&
         !ShouldHaltExecution() && !pending_stop.has_value()) {
    // Re-fetch on every iteration because `ForkIrStmt` may append to `procs`!
    ProcRuntime& pr = procs[pid.Index()];
    assert(pr.VerifyActiveTaskFrameIdx());
    caller_locals_for_calls_ = &pr.locals;
    current_locals_base_ = &pr.locals;
    current_shared_cells_ = &pr.shared_local_cells;
    current_this_ = pr.current_this;
    if (pr.active_task_frame_idx >= 0) {
      const ExecFrame& tf = pr.frames[static_cast<size_t>(pr.active_task_frame_idx)];
      if (tf.subprogram_id < design.subprograms.size()) {
        current_local_metas_ = &design.subprograms[tf.subprogram_id].locals;
        current_subprogram_full_path_ = design.subprograms[tf.subprogram_id].full_path;
        current_subprogram_id_ = tf.subprogram_id;
      } else {
        current_local_metas_ = ActiveLocalMetasForProc(design, pid);
        current_subprogram_full_path_ = {};
        current_subprogram_id_.reset();
      }
      active_ref_bindings_ = (tf.payload != nullptr && !tf.payload->ref_bindings.empty())
                                 ? &tf.payload->ref_bindings
                                 : nullptr;
    } else {
      current_local_metas_ =
          (pid.Index() < design.processes.size() && !pr.origin_subprogram_id.has_value())
              ? &design.ProcessLocals(design.processes[pid.Index()])
              : ActiveLocalMetasForProc(design, pid);
      active_ref_bindings_ = nullptr;
      current_subprogram_full_path_ = {};
      current_subprogram_id_.reset();
    }

    ExecFrame& top = pr.frames.back();
    switch (top.kind) {
      case ExecFrame::Kind::kStmt: {
        // Pop statement frame and execute it.
        const ir::IrStmt* cur_stmt = top.stmt;
        pr.frames.pop_back();
        if (cur_stmt == nullptr) {
          continue;
        }

        if (pr.pending_ambiguous_edge || pr.pending_definite_edge) {
          const bool ambig = pr.pending_ambiguous_edge && !pr.pending_definite_edge;
          pr.pending_ambiguous_edge = false;
          pr.pending_definite_edge = false;
          if (ambig && TryExecXPropAmbiguousEdge(design, state, pid, cur_stmt, pr.locals, now)) {
            continue;
          }
        }

        if (debugger.HasActiveBreakpoints() && cur_stmt->loc.IsKnown()) {
          if (skip_line_bp_once.has_value() && *skip_line_bp_once == cur_stmt->loc) {
            skip_line_bp_once.reset();
          } else if (auto hit =
                         debugger.CheckLineHit(design, cur_stmt->loc, now, current_delta, &state);
                     hit.has_value()) {
            pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
            RequeueActiveFront(pid);
            skip_line_bp_once = cur_stmt->loc;
            pending_stop = std::move(*hit);
            break;
          }
        }

        bool suspended = false;
        Status st = StepProceduralStmt(design, state, pid, cur_stmt, now, work_dir, suspended);
        if (st.has_value() && runtime_error.has_value()) {
          st = std::unexpected(*runtime_error);
        }
        if (!st.has_value()) {
          AttachSvCallStackIfNeeded(design, st.error());
          if (runtime_error.has_value()) {
            AttachSvCallStackIfNeeded(design, *runtime_error);
          }
          clear_call_ctx();
          return st;
        }
        if (suspended) {
          break;
        }
        continue;
      }

      case ExecFrame::Kind::kBlock: {
        const auto& blk = std::get<ir::BlockIrStmt>(top.stmt->node);
        if (top.index >= blk.stmts.size()) {
          if (!blk.label.empty()) {
            UnregisterActiveNamedBlock(blk.label, pid);
          }
          pr.frames.pop_back();
          continue;
        }
        const ir::IrStmt* next = blk.stmts[top.index++].get();
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = next});
        continue;
      }

      case ExecFrame::Kind::kFor: {
        MaybeRunAutoGc();
        const auto& fs = std::get<ir::ForIrStmt>(top.stmt->node);
        // Phases: 0 = run init, 1 = check cond & run body, 2 = run step then goto 1.
        if (top.index == 0) {
          top.index = 1;
          for (size_t k = fs.init.size(); k-- > 0;) {
            pr.frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.init[k].get()});
          }
          continue;
        }
        if (top.index == 2) {
          top.index = 1;
          for (size_t k = fs.step.size(); k-- > 0;) {
            pr.frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.step[k].get()});
          }
          continue;
        }
        if (fs.cond != nullptr) {
          const EvalVal c = EvalExpr(design, state, *fs.cond, pr.locals, now, 0);
          if (runtime_error.has_value()) {
            break;
          }
          const bool ftrue = c.logic.IsTrue();
          if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
            owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), top.stmt,
                                                      ftrue ? 0u : 1u);
            if (c.logic.IsKnown() || ftrue) {
              RecordConditionDecision(design, state, fs.cond.get(), ftrue, pr.locals, now, 0);
            }
          }
          if (!ftrue) {
            if (!c.logic.IsKnown() &&
                TryExecXPropLoop(design, state, pid, fs.body.get(), &fs.step, top.stmt->loc, "for",
                                 "", c.logic, pr.locals, now)) {
              pr.frames.pop_back();
              continue;
            }
            pr.frames.pop_back();
            continue;
          }
        } else if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
          owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), top.stmt, 0u);
        }
        if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
          break;
        }
        top.index = 2;
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.body.get()});
        continue;
      }

      case ExecFrame::Kind::kWhile: {
        MaybeRunAutoGc();
        const auto& wh = std::get<ir::WhileIrStmt>(top.stmt->node);
        if (top.index == 0 && wh.is_do_while) {
          if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
            break;
          }
          if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
            owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), top.stmt, 0u);
          }
          top.index = 1;
          pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = wh.body.get()});
          continue;
        }
        const EvalVal c = EvalExpr(design, state, *wh.cond, pr.locals, now, 0);
        if (runtime_error.has_value()) {
          break;
        }
        const bool wtrue = c.logic.IsTrue();
        if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
          owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), top.stmt,
                                                    wtrue ? 0u : 1u);
          if (c.logic.IsKnown() || wtrue) {
            RecordConditionDecision(design, state, wh.cond.get(), wtrue, pr.locals, now, 0);
          }
        }
        if (!wtrue) {
          if (!c.logic.IsKnown() &&
              TryExecXPropLoop(design, state, pid, wh.body.get(), nullptr, top.stmt->loc, "while",
                               "", c.logic, pr.locals, now)) {
            pr.frames.pop_back();
            continue;
          }
          pr.frames.pop_back();
          continue;
        }
        if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
          break;
        }
        top.index = 1;
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = wh.body.get()});
        continue;
      }

      case ExecFrame::Kind::kRepeat: {
        MaybeRunAutoGc();
        if (top.remaining <= 0) {
          if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
            owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), top.stmt, 1u);
          }
          pr.frames.pop_back();
          continue;
        }
        if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
          break;
        }
        --top.remaining;
        const auto& rep = std::get<ir::RepeatIrStmt>(top.stmt->node);
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = rep.body.get()});
        continue;
      }

      case ExecFrame::Kind::kForever: {
        MaybeRunAutoGc();
        if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
          break;
        }
        const auto& fv = std::get<ir::ForeverIrStmt>(top.stmt->node);
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fv.body.get()});
        continue;
      }

      case ExecFrame::Kind::kAlwaysLoop: {
        MaybeRunAutoGc();
        const SourceLoc loc = (top.stmt != nullptr) ? top.stmt->loc : SourceLoc::Unknown();
        if (!CheckLoopBudget(activation_loop_iters, loc)) {
          break;
        }
        const ir::IrStmt* body = top.stmt;
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = body});
        continue;
      }

      case ExecFrame::Kind::kTaskCall: {
        const ir::SimSubprogram& sub = design.subprograms[top.subprogram_id];
        if (top.index >= sub.body.size()) {
          FinishTaskCallFrame(design, state, pr, now, pid);
          continue;
        }
        const ir::IrStmt* next = sub.body[top.index++].get();
        pr.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = next});
        continue;
      }

      case ExecFrame::Kind::kCycleDelay: {
        if (top.remaining <= 0) {
          pr.frames.pop_back();
          continue;
        }
        --top.remaining;
        if (top.cycle_clk.IsValid() && top.cycle_clk.Index() < dynamic_waiters.size()) {
          const ir::IrExpr* cb_iff = nullptr;
          if (top.stmt != nullptr) {
            if (const auto* cd = std::get_if<ir::CycleDelayIrStmt>(&top.stmt->node);
                cd != nullptr && cd->clocking_block_id.has_value() &&
                *cd->clocking_block_id < design.clockings.size()) {
              cb_iff = design.clockings[*cd->clocking_block_id].iff_expr.get();
            }
          }
          BlockProcess(pid, ProcWaitKind::kCycleDelay);
          RegisterDynamicWaiter(pid, top.cycle_clk, top.cycle_edge, nullptr, cb_iff,
                                /*wake_in_observed=*/true);
          break;
        }
        pr.frames.pop_back();
        continue;
      }

      case ExecFrame::Kind::kDpiTaskResume: {
        Status st = StepDpiTaskResumeFrame(design, state, pid, now);
        if (!st.has_value()) {
          AttachSvCallStackIfNeeded(design, st.error());
          if (runtime_error.has_value()) {
            AttachSvCallStackIfNeeded(design, *runtime_error);
          }
          clear_call_ctx();
          return st;
        }
        continue;
      }

      case ExecFrame::Kind::kBlockingIntraDelay: {
        FinishBlockingIntraDelayFrame(design, state, pid, now);
        continue;
      }
    }
    break;
  }

  if (runtime_error.has_value()) {
    AttachSvCallStackIfNeeded(design, *runtime_error);
    clear_call_ctx();
    return std::unexpected(*runtime_error);
  }

  if (procs[pid.Index()].lifecycle == ProcLifecycle::kRunning) {
    procs[pid.Index()].lifecycle = ProcLifecycle::kReady;
    assert(procs[pid.Index()].CheckInvariant());
  }

  if (procs[pid.Index()].frames.empty() && !procs[pid.Index()].IsTerminal() &&
      !procs[pid.Index()].IsBlocked()) {
    const bool is_always_comb =
        pid.Index() < design.processes.size() &&
        (design.processes[pid.Index()].kind == ir::SimProcessKind::kAlwaysComb ||
         design.processes[pid.Index()].kind == ir::SimProcessKind::kAlwaysLatch);
    if (!is_always_comb) {
      MarkProcessFinished(pid);
      NotifyProcessFinished(pid);
    }
  }
  if (pending_stop.has_value() && !procs[pid.Index()].frames.empty() &&
      procs[pid.Index()].lifecycle == ProcLifecycle::kReady) {
    RequeueActiveFront(pid);
  }
  clear_call_ctx();
  return OkStatus();
}

void Kernel::Impl::FinishTaskCallFrame(const ir::SimDesign& design, StateBuffer& state,
                                       ProcRuntime& pr, uint64_t now, ProcessId pid) {
  ExecFrame tf = std::move(pr.frames.back());
  const int32_t popped_idx = static_cast<int32_t>(pr.frames.size() - 1u);
  pr.frames.pop_back();
  if (popped_idx == pr.active_task_frame_idx) {
    pr.active_task_frame_idx = (tf.payload != nullptr) ? tf.payload->prev_task_frame_idx : -1;
  }
  assert(pr.VerifyActiveTaskFrameIdx());
  const ir::SimSubprogram& sub = design.subprograms[tf.subprogram_id];
  std::vector<Logic4> callee_locals = SnapshotEffectiveLocals(pr.locals, pr.shared_local_cells);
  const std::vector<std::optional<ir::IrLvalue>>* out_lvals = nullptr;
  if (tf.payload != nullptr) {
    pr.locals = std::move(tf.payload->saved_locals);
    pr.shared_local_cells = std::move(tf.payload->saved_shared_local_cells);
    pr.current_this = tf.payload->saved_this;
    out_lvals = tf.payload->out_lvals;
  } else {
    pr.locals.clear();
    pr.shared_local_cells.clear();
    pr.current_this = ObjectId::Invalid();
  }
  current_this_ = pr.current_this;
  caller_locals_for_calls_ = &pr.locals;
  current_locals_base_ = &pr.locals;
  current_shared_cells_ = &pr.shared_local_cells;
  current_local_metas_ = ActiveLocalMetasForProc(design, pid);
  active_ref_bindings_ = ActiveRefBindingsForProc(pid);
  if (tf.payload != nullptr && !tf.payload->captured_out_targets.empty()) {
    CommitCapturedOutArgs(design, &state, state, sub, tf.payload->captured_out_targets,
                          callee_locals, pr.locals, now, pid);
    if (out_lvals != nullptr) {
      for (size_t i = 0; i < sub.args.size() && i < out_lvals->size(); ++i) {
        const std::optional<ir::IrLvalue>& lv = (*out_lvals)[i];
        const uint32_t slot = sub.args[i].local_slot;
        const bool already_sliced =
            (i < tf.payload->captured_out_targets.size() &&
             tf.payload->captured_out_targets[i].has_value() &&
             (tf.payload->captured_out_targets[i]->kind == CapturedOutTarget::Kind::kArraySlice ||
              tf.payload->captured_out_targets[i]->kind ==
                  CapturedOutTarget::Kind::kArraySliceOob));
        if (!already_sliced &&
            (sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
            lv.has_value() && slot < sub.locals.size() && slot < callee_locals.size()) {
          (void)WritebackContainerToFixedArray(design, state, *lv, sub.locals[slot],
                                               callee_locals[slot], pr.locals, now, 0u);
        }
      }
    }
  } else if (out_lvals != nullptr) {
    for (size_t i = 0; i < sub.args.size() && i < out_lvals->size(); ++i) {
      const std::optional<ir::IrLvalue>& lv = (*out_lvals)[i];
      if ((sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
          lv.has_value()) {
        const uint32_t slot = sub.args[i].local_slot;
        if (slot >= callee_locals.size()) {
          continue;
        }
        const ir::HvlKind rhs_hk =
            (slot < sub.locals.size()) ? sub.locals[slot].hvl_kind : ir::HvlKind::kNone;
        if (slot < sub.locals.size() &&
            WritebackContainerToFixedArray(design, state, *lv, sub.locals[slot],
                                           callee_locals[slot], pr.locals, now, 0u)) {
          continue;
        }
        std::optional<std::string> str_opt;
        if (rhs_hk == ir::HvlKind::kString) {
          str_opt = LookupLocalString(callee_locals[slot].ToU64().value_or(0));
        }
        CommitBlockingLvalue(
            design, state, *lv, callee_locals[slot], pr.locals, now, pid,
            str_opt.has_value() ? std::optional<std::string_view>(*str_opt) : std::nullopt, rhs_hk);
      }
    }
  }
  if (!pr.frames.empty() && pr.frames.back().kind == ExecFrame::Kind::kDpiTaskResume) {
    TaskCallPayload& rp = pr.frames.back().EnsurePayload();
    rp.dpi_export_result_args.clear();
    rp.dpi_export_result_args.reserve(sub.args.size());
    for (size_t i = 0; i < sub.args.size(); ++i) {
      DpiArgVal dv;
      const uint32_t slot = sub.args[i].local_slot;
      if (slot < callee_locals.size()) {
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          dv.is_string = true;
          dv.str = LookupLocalString(callee_locals[slot].ToU64().value_or(0));
        } else if (sub.args[i].is_real || sub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
                   sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal) {
          dv.is_real = true;
          dv.real_val =
              std::bit_cast<double>(callee_locals[slot].Resize(64, false).ToU64().value_or(0));
          dv.bits = callee_locals[slot].Resize(64, false);
        } else {
          dv.bits = callee_locals[slot].Resize(sub.args[i].width, sub.args[i].is_signed);
        }
      }
      rp.dpi_export_result_args.push_back(std::move(dv));
    }
    DpiArgVal ret;
    if (!sub.returns_void && !sub.is_task && sub.return_slot < callee_locals.size()) {
      if (sub.return_is_real || sub.return_dpi_type == ir::DpiTypeKind::kReal ||
          sub.return_dpi_type == ir::DpiTypeKind::kShortReal) {
        ret.is_real = true;
        ret.real_val = std::bit_cast<double>(
            callee_locals[sub.return_slot].Resize(64, false).ToU64().value_or(0));
        ret.bits = callee_locals[sub.return_slot].Resize(64, false);
      } else {
        ret.bits = callee_locals[sub.return_slot].Resize(sub.return_width, sub.return_signed);
      }
    }
    rp.dpi_export_result_ret = std::move(ret);
  }
}

const std::vector<ir::LocalSlotMeta>* Kernel::Impl::ActiveLocalMetasForProc(
    const ir::SimDesign& design, ProcessId pid) const {
  const ProcRuntime& pr = procs[pid.Index()];
  assert(pr.VerifyActiveTaskFrameIdx());
  if (pr.active_task_frame_idx >= 0) {
    const ExecFrame& frame = pr.frames[static_cast<size_t>(pr.active_task_frame_idx)];
    if (frame.subprogram_id < design.subprograms.size()) {
      return &design.subprograms[frame.subprogram_id].locals;
    }
  }
  if (const auto origin_sub = pr.origin_subprogram_id;
      origin_sub.has_value() && *origin_sub < design.subprograms.size()) {
    return &design.subprograms[*origin_sub].locals;
  }
  ProcessId cur = pid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    if (cur.Index() < design.processes.size()) {
      return &design.ProcessLocals(design.processes[cur.Index()]);
    }
    cur = procs[cur.Index()].parent_proc;
  }
  return nullptr;
}

int64_t Kernel::Impl::ProcessStatusCode(ProcessId tpid) const noexcept {
  if (!tpid.IsValid() || tpid.Index() >= procs.size()) {
    return 0;  // FINISHED
  }
  const ProcRuntime& target = procs[tpid.Index()];
  if (target.IsKilled()) {
    return 4;  // KILLED
  }
  if (target.IsFinished()) {
    return 0;  // FINISHED
  }
  if (target.suspended) {
    return 3;  // SUSPENDED
  }
  if (target.lifecycle == ProcLifecycle::kBlocked) {
    return 2;  // WAITING
  }
  return 1;  // RUNNING (kRunning or kReady)
}

void Kernel::Impl::FlushObservedClockingWaiters() {
  if (pending_clocking_event_waiters.empty()) {
    return;
  }
  std::vector<PendingClockingWake> ready = std::move(pending_clocking_event_waiters);
  pending_clocking_event_waiters.clear();
  for (const PendingClockingWake& pw : ready) {
    if (!pw.proc.IsValid() || pw.proc.Index() >= procs.size()) {
      continue;
    }
    ProcRuntime& pr = procs[pw.proc.Index()];
    if (pr.wait_gen == pw.wait_gen &&
        (pr.IsBlockedOn(ProcWaitKind::kEvent) || pr.IsBlockedOn(ProcWaitKind::kCycleDelay))) {
      pr.pending_definite_edge = true;
      (void)WakeBlockedProcess(pw.proc);
    }
  }
}

void Kernel::Impl::CommitNbaSignalWrite(const ir::SimDesign& design, StateBuffer& state,
                                        const NbaSignalWrite& w) {
  if (w.net_id.IsValid() && w.net_id.Index() < net_drivers.size() && w.net_driver.IsValid() &&
      w.net_driver.Index() < net_drivers[w.net_id.Index()].size()) {
    if (!w.slice_lsb.has_value()) {
      CommitNetDriverWrite(design, state, w.net_id, w.net_driver, w.value, w.driver);
    } else {
      const Logic4& cur = net_drivers[w.net_id.Index()][w.net_driver.Index()];
      const Logic4 updated = ApplySliceWrite(cur, w.value, *w.slice_lsb, w.slice_width);
      CommitNetDriverWrite(design, state, w.net_id, w.net_driver, updated, w.driver);
    }
    return;
  }
  if (!w.slice_lsb.has_value()) {
    CommitSignalWrite(design, state, w.sig, w.value, w.driver);
  } else if (const auto cur = state.ReadDriven(w.sig); cur.has_value()) {
    CommitSignalWrite(design, state, w.sig,
                      ApplySliceWrite(*cur, w.value, *w.slice_lsb, w.slice_width), w.driver);
  }
}

void Kernel::Impl::EnqueueClockingSignalWrite(const ir::SimDesign& design, StateBuffer* state,
                                              SignalId sig, const ir::ClockingDriveMeta& meta,
                                              Logic4 val, std::optional<int64_t> slice_lsb,
                                              uint32_t slice_w, uint64_t now, ProcessId driver,
                                              uint64_t delay_ticks, bool is_nba) {
  // IEEE 1800-2023 §14.16.2: synchronous clocking drive executed off the clocking edge
  // defers to the next clocking event (plus output skew).
  if (is_nba && delay_ticks == 0u && meta.block_id.has_value() &&
      *meta.block_id < design.clockings.size() && !IsAtClockingEvent(*meta.block_id, now)) {
    const ir::SimClockingBlock& cb = design.clockings[*meta.block_id];
    if (cb.clock_sig.IsValid()) {
      const auto cslice = slice_lsb.has_value()
                              ? std::optional<ClockingSlice>(ClockingSlice{*slice_lsb, slice_w})
                              : std::nullopt;
      EnqueuePendingCycleSignalDrive(cb.clock_sig, cb.clock_edge, cb.iff_expr.get(), 1u, sig,
                                     meta.skew, cslice, std::move(val), driver, meta.net_id,
                                     meta.net_driver, /*is_cb_drive=*/true);
      return;
    }
  }
  const uint64_t total_delay =
      (delay_ticks > std::numeric_limits<uint64_t>::max() - meta.skew)
          ? std::numeric_limits<uint64_t>::max()
          : (delay_ticks + meta.skew);
  if (total_delay > 0u && state != nullptr) {
    const auto cslice = slice_lsb.has_value()
                            ? std::optional<ClockingSlice>(ClockingSlice{*slice_lsb, slice_w})
                            : std::nullopt;
    ScheduleClockingSkewWrite(design, *state, sig, std::move(val), total_delay, now, driver, cslice,
                              meta.net_id, meta.net_driver);
    return;
  }
  NbaSignalWrite nw{.sig = sig,
                    .slice_lsb = slice_lsb,
                    .slice_width = slice_w,
                    .value = std::move(val),
                    .driver = driver,
                    .net_id = meta.net_id,
                    .net_driver = meta.net_driver};
  if (!is_nba && state != nullptr) {
    CommitNbaSignalWrite(design, *state, nw);
    return;
  }
  re_nba_signal_queue.push_back(std::move(nw));
}

ir::FuncCallIrExpr Kernel::Impl::BuildEvaluatedMethodCall(
    const ir::SimDesign& design, const StateBuffer& state, uint32_t target_sub_id,
    ObjectId target_this, const std::vector<ir::IrExprPtr>& args, uint64_t default_arg_mask,
    const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
    const std::vector<std::optional<ir::IrLvalue>>* arg_lvals) {
  ir::FuncCallIrExpr call;
  call.subprogram_id = target_sub_id;
  if (target_sub_id >= design.subprograms.size()) {
    return call;
  }
  const ir::SimSubprogram& sub = design.subprograms[target_sub_id];
  const bool has_non_input = std::ranges::any_of(
      sub.args, [](const ir::SubprogramArgMeta& m) { return m.dir != ir::ArgDir::kInput; });
  call.args.reserve(args.size());
  for (size_t i = 0u; i < args.size(); ++i) {
    const ir::IrExprPtr& a = args[i];
    if (a == nullptr) {
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(32u, true)}, .loc = SourceLoc::Unknown()}));
      continue;
    }
    const ir::SubprogramArgMeta* am = (i < sub.args.size()) ? &sub.args[i] : nullptr;
    const ir::LocalSlotMeta* lm = (am != nullptr && am->local_slot < sub.locals.size())
                                      ? &sub.locals[am->local_slot]
                                      : nullptr;
    if (am != nullptr && !NeedsArgumentValue(am->dir, *a)) {
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(am->width, am->is_signed)},
          .loc = a->loc,
      }));
      continue;
    }
    const bool is_def = (i < 64u) && ((default_arg_mask & (uint64_t{1} << i)) != 0u);
    const ObjectId saved_this = current_this_;
    if (is_def && target_this.IsValid()) {
      current_this_ = target_this;
    }
    const bool is_non_ref_seq =
        (am != nullptr && am->dir != ir::ArgDir::kRef && lm != nullptr &&
         (lm->hvl_kind == ir::HvlKind::kQueue || lm->hvl_kind == ir::HvlKind::kDynArray));
    if (is_non_ref_seq) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&a->node); ar != nullptr) {
        const ArrayId ra = ResolveActiveArray(ar->array);
        if (ra.IsValid() && ra.Index() < design.arrays.size() &&
            ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
          Logic4 h =
              MarshalFixedArrayToContainer(design, state, *ar, *lm, locals, now, rec_depth + 1u);
          current_this_ = saved_this;
          call.args.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = std::move(h)}, .loc = a->loc}));
          if (ShouldHaltExecution()) {
            break;
          }
          continue;
        }
      }
    }
    const std::optional<uint32_t> ctx_w =
        (am != nullptr)
            ? std::optional<uint32_t>(
                  (lm != nullptr && lm->hvl_kind != ir::HvlKind::kNone) ? 64u : am->width)
            : std::nullopt;
    const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1u, ctx_w);
    const ir::HvlKind arg_hk = ResolveReceiverHvlKind(design, av, *a);
    current_this_ = saved_this;
    if (ShouldHaltExecution()) {
      break;
    }
    if (av.is_string) {
      call.args.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = av.str}, .loc = a->loc}));
    } else if (am != nullptr && am->dir != ir::ArgDir::kRef && lm != nullptr &&
               (lm->hvl_kind == ir::HvlKind::kAssocArray || lm->hvl_kind == ir::HvlKind::kQueue ||
                lm->hvl_kind == ir::HvlKind::kDynArray)) {
      const bool allow_elide = !CanLaterArgsOrOutTargetsMutate(args, arg_lvals, i, has_non_input);
      Logic4 converted = CloneInputArgIfNeeded(target_sub_id, i, *lm, arg_hk, av.logic,
                                               av.is_fresh_temp_container, allow_elide);
      call.args.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = std::move(converted)}, .loc = a->loc}));
      if (ShouldHaltExecution()) {
        break;
      }
    } else {
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = av.logic, .is_real = av.is_real}, .loc = a->loc}));
    }
  }
  return call;
}

void Kernel::Impl::WriteLocalLval(const ir::LocalLval& lv, const Logic4& rhs,
                                  std::vector<Logic4>& locals, const ir::SimDesign& design,
                                  const StateBuffer& state, uint64_t now, uint32_t rec_depth) {
  if (lv.slot >= locals.size()) {
    return;
  }
  auto commit_local = [&](Logic4 v, std::optional<int64_t> ov_off, uint32_t ov_w) {
    if (!lv.four_state) {
      if (!v.IsKnown()) {
        WarnTwoStateXLoss(design, "local variable", std::nullopt, std::nullopt, v, now);
      }
      v = v.ToTwoState();
    }
    if (xprop_overlay_ != nullptr) {
      locals[lv.slot] = std::move(v);
      RecordXPropOverlayLocalWrite(lv.slot, lv.width, ov_off, ov_w);
      return;
    }
    Logic4& dst = MutLocalSlot(lv.slot, locals);
    dst = v;
    if (&dst != &locals[lv.slot]) {
      locals[lv.slot] = std::move(v);
      if (!expr_waiters_by_obj_field_.empty()) {
        NotifyLocalCellChanged((*current_shared_cells_)[lv.slot]);
      }
    }
  };
  if (!lv.slice.has_value()) {
    commit_local(ResizeForAssign(rhs, lv.width, lv.is_signed), std::nullopt, 0u);
  } else {
    const Logic4 cur = ReadLocalSlot(lv.slot, locals);
    const ResolvedBitSlice r =
        ResolveBitSliceChain(*lv.slice, cur.Width(), [&](const ir::IrExpr& e) {
          return EvalExpr(design, state, e, locals, now, rec_depth).logic;
        });
    if (r.unknown) {
      if (IsXPropEnabled(current_proc_)) {
        const auto tw = static_cast<int64_t>(cur.Width());
        ApplyXPropUnknownLocalSliceWrite(
            lv, r.unknown_idx, rhs, r.width, locals,
            static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
            static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
      }
      return;
    }
    const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo,
                                   std::min<int64_t>(r.clip_hi, static_cast<int64_t>(cur.Width())));
    if (!cl.has_value()) {
      return;
    }
    commit_local(ApplySliceWrite(cur, rhs, r.lsb, r.width, r.clip_lo, r.clip_hi),
                 static_cast<int64_t>(cl->dst_bit_offset), cl->write_width);
  }
}

}  // namespace svpp::sim
