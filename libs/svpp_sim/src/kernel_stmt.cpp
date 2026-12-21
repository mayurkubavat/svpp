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
  if (procs[pid.Index()].killed || procs[pid.Index()].finished) {
    return OkStatus();
  }
  if (procs[pid.Index()].suspended) {
    procs[pid.Index()].resume_pending = true;
    return OkStatus();
  }
  current_proc_ = pid;
  mut_state_for_calls_ = &state;
  uint64_t activation_loop_iters = 0;

  auto clear_call_ctx = [&]() noexcept {
    mut_state_for_calls_ = nullptr;
    caller_locals_for_calls_ = nullptr;
    current_locals_base_ = nullptr;
    current_shared_cells_ = nullptr;
    current_local_metas_ = nullptr;
    current_subprogram_full_path_ = {};
    current_subprogram_id_.reset();
    active_ref_bindings_ = nullptr;
  };

  while (!procs[pid.Index()].frames.empty() && !procs[pid.Index()].finished &&
         !procs[pid.Index()].suspended && !procs[pid.Index()].killed && !stop_requested &&
         !pending_stop.has_value()) {
    MaybeRunAutoGc();
    // Re-fetch on every iteration because `ForkIrStmt` may append to `procs`!
    caller_locals_for_calls_ = &procs[pid.Index()].locals;
    current_locals_base_ = &procs[pid.Index()].locals;
    current_shared_cells_ = &procs[pid.Index()].shared_local_cells;
    current_this_ = procs[pid.Index()].current_this;
    current_local_metas_ = ActiveLocalMetasForProc(design, pid);
    active_ref_bindings_ = ActiveRefBindingsForProc(pid);
    current_subprogram_full_path_ = {};
    current_subprogram_id_.reset();
    for (const auto& fr : std::views::reverse(procs[pid.Index()].frames)) {
      if (fr.kind == ExecFrame::Kind::kTaskCall && fr.subprogram_id < design.subprograms.size()) {
        current_subprogram_full_path_ = design.subprograms[fr.subprogram_id].full_path;
        current_subprogram_id_ = fr.subprogram_id;
        break;
      }
    }
    ExecFrame& top = procs[pid.Index()].frames.back();

    if (top.kind == ExecFrame::Kind::kCycleDelay) {
      if (top.remaining <= 0) {
        procs[pid.Index()].frames.pop_back();
        continue;
      }
      --top.remaining;
      if (top.cycle_clk.IsValid() && top.cycle_clk.Index() < dynamic_waiters.size()) {
        procs[pid.Index()].waiting_event = true;
        dynamic_waiters[top.cycle_clk.Index()].push_back(
            DynamicWaiter{.proc = pid, .edge = top.cycle_edge});
        break;
      }
      procs[pid.Index()].frames.pop_back();
      continue;
    }

    if (top.kind == ExecFrame::Kind::kAlwaysLoop) {
      const SourceLoc loc = (top.stmt != nullptr) ? top.stmt->loc : SourceLoc::Unknown();
      if (!CheckLoopBudget(activation_loop_iters, loc)) {
        break;
      }
      const ir::IrStmt* body = top.stmt;
      procs[pid.Index()].frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = body});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kBlock) {
      const auto& blk = std::get<ir::BlockIrStmt>(top.stmt->node);
      if (top.index >= blk.stmts.size()) {
        procs[pid.Index()].frames.pop_back();
        continue;
      }
      const ir::IrStmt* next = blk.stmts[top.index++].get();
      procs[pid.Index()].frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = next});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kDpiTaskResume) {
      SVPP_RETURN_IF_ERROR(StepDpiTaskResumeFrame(design, state, pid, now));
      continue;
    }

    if (top.kind == ExecFrame::Kind::kTaskCall) {
      const ir::SimSubprogram& sub = design.subprograms[top.subprogram_id];
      if (top.index >= sub.body.size()) {
        FinishTaskCallFrame(design, state, procs[pid.Index()], now, pid);
        continue;
      }
      const ir::IrStmt* next = sub.body[top.index++].get();
      procs[pid.Index()].frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = next});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kRepeat) {
      if (top.remaining <= 0) {
        if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
          owner_kernel_->code_cov_->RecordBranchHit(top.stmt, 1u);
        }
        procs[pid.Index()].frames.pop_back();
        continue;
      }
      if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
        break;
      }
      --top.remaining;
      const auto& rep = std::get<ir::RepeatIrStmt>(top.stmt->node);
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = rep.body.get()});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kForever) {
      if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
        break;
      }
      const auto& fv = std::get<ir::ForeverIrStmt>(top.stmt->node);
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fv.body.get()});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kWhile) {
      const auto& wh = std::get<ir::WhileIrStmt>(top.stmt->node);
      if (top.index == 0 && wh.is_do_while) {
        if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
          break;
        }
        if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
          owner_kernel_->code_cov_->RecordBranchHit(top.stmt, 0u);
        }
        top.index = 1;
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = wh.body.get()});
        continue;
      }
      const EvalVal c = EvalExpr(design, state, *wh.cond, procs[pid.Index()].locals, now, 0);
      if (runtime_error.has_value()) {
        break;
      }
      const bool wtrue = c.logic.IsTrue();
      if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
        owner_kernel_->code_cov_->RecordBranchHit(top.stmt, wtrue ? 0u : 1u);
        if (c.logic.IsKnown() || wtrue) {
          RecordConditionDecision(design, state, wh.cond.get(), wtrue, procs[pid.Index()].locals,
                                  now, 0);
        }
      }
      if (!wtrue) {
        if (!c.logic.IsKnown() &&
            TryExecXPropLoop(design, state, pid, wh.body.get(), nullptr, top.stmt->loc, "while", "",
                             c.logic, procs[pid.Index()].locals, now)) {
          procs[pid.Index()].frames.pop_back();
          continue;
        }
        procs[pid.Index()].frames.pop_back();
        continue;
      }
      if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
        break;
      }
      top.index = 1;
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = wh.body.get()});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kFor) {
      const auto& fs = std::get<ir::ForIrStmt>(top.stmt->node);
      // Phases: 0 = run init, 1 = check cond & run body, 2 = run step then goto 1.
      if (top.index == 0) {
        top.index = 1;
        for (size_t k = fs.init.size(); k-- > 0;) {
          procs[pid.Index()].frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.init[k].get()});
        }
        continue;
      }
      if (top.index == 2) {
        top.index = 1;
        for (size_t k = fs.step.size(); k-- > 0;) {
          procs[pid.Index()].frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.step[k].get()});
        }
        continue;
      }
      if (fs.cond != nullptr) {
        const EvalVal c = EvalExpr(design, state, *fs.cond, procs[pid.Index()].locals, now, 0);
        if (runtime_error.has_value()) {
          break;
        }
        const bool ftrue = c.logic.IsTrue();
        if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
          owner_kernel_->code_cov_->RecordBranchHit(top.stmt, ftrue ? 0u : 1u);
          if (c.logic.IsKnown() || ftrue) {
            RecordConditionDecision(design, state, fs.cond.get(), ftrue, procs[pid.Index()].locals,
                                    now, 0);
          }
        }
        if (!ftrue) {
          if (!c.logic.IsKnown() &&
              TryExecXPropLoop(design, state, pid, fs.body.get(), &fs.step, top.stmt->loc, "for",
                               "", c.logic, procs[pid.Index()].locals, now)) {
            procs[pid.Index()].frames.pop_back();
            continue;
          }
          procs[pid.Index()].frames.pop_back();
          continue;
        }
      } else if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
        owner_kernel_->code_cov_->RecordBranchHit(top.stmt, 0u);
      }
      if (!CheckLoopBudget(activation_loop_iters, top.stmt->loc)) {
        break;
      }
      top.index = 2;
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fs.body.get()});
      continue;
    }

    // Kind::kStmt — pop statement frame and execute it.
    const ir::IrStmt* cur_stmt = top.stmt;
    procs[pid.Index()].frames.pop_back();
    if (cur_stmt == nullptr) {
      continue;
    }

    if (procs[pid.Index()].pending_ambiguous_edge || procs[pid.Index()].pending_definite_edge) {
      const bool ambig =
          procs[pid.Index()].pending_ambiguous_edge && !procs[pid.Index()].pending_definite_edge;
      procs[pid.Index()].pending_ambiguous_edge = false;
      procs[pid.Index()].pending_definite_edge = false;
      if (ambig &&
          TryExecXPropAmbiguousEdge(design, state, pid, cur_stmt, procs[pid.Index()].locals, now)) {
        continue;
      }
    }

    if (debugger.HasActiveBreakpoints() && cur_stmt->loc.IsKnown()) {
      if (skip_line_bp_once.has_value() && *skip_line_bp_once == cur_stmt->loc) {
        skip_line_bp_once.reset();
      } else if (auto hit =
                     debugger.CheckLineHit(design, cur_stmt->loc, now, current_delta, &state);
                 hit.has_value()) {
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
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
      clear_call_ctx();
      return st;
    }
    if (suspended) {
      break;
    }
  }

  if (runtime_error.has_value()) {
    clear_call_ctx();
    return std::unexpected(*runtime_error);
  }

  if (procs[pid.Index()].frames.empty() && !procs[pid.Index()].finished) {
    const bool is_always_comb =
        pid.Index() < design.processes.size() &&
        (design.processes[pid.Index()].kind == ir::SimProcessKind::kAlwaysComb ||
         design.processes[pid.Index()].kind == ir::SimProcessKind::kAlwaysLatch);
    if (!is_always_comb) {
      procs[pid.Index()].finished = true;
      NotifyProcessFinished(pid);
    }
  }
  if (pending_stop.has_value() && !procs[pid.Index()].frames.empty() &&
      !procs[pid.Index()].finished && !procs[pid.Index()].waiting_event &&
      !procs[pid.Index()].waiting_delay && !procs[pid.Index()].waiting_fork) {
    RequeueActiveFront(pid);
  }
  clear_call_ctx();
  return OkStatus();
}

void Kernel::Impl::FinishTaskCallFrame(const ir::SimDesign& design, StateBuffer& state,
                                       ProcRuntime& pr, uint64_t now, ProcessId pid) {
  ExecFrame tf = std::move(pr.frames.back());
  pr.frames.pop_back();
  const ir::SimSubprogram& sub = design.subprograms[tf.subprogram_id];
  std::vector<Logic4> callee_locals = SnapshotEffectiveLocals(pr.locals, pr.shared_local_cells);
  pr.locals = std::move(tf.saved_locals);
  pr.shared_local_cells = std::move(tf.saved_shared_local_cells);
  pr.current_this = tf.saved_this;
  current_this_ = tf.saved_this;
  caller_locals_for_calls_ = &pr.locals;
  current_locals_base_ = &pr.locals;
  current_shared_cells_ = &pr.shared_local_cells;
  current_local_metas_ = ActiveLocalMetasForProc(design, pid);
  active_ref_bindings_ = ActiveRefBindingsForProc(pid);
  if (tf.out_lvals != nullptr) {
    for (size_t i = 0; i < sub.args.size() && i < tf.out_lvals->size(); ++i) {
      const std::optional<ir::IrLvalue>& lv = (*tf.out_lvals)[i];
      if ((sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
          lv.has_value()) {
        const uint32_t slot = sub.args[i].local_slot;
        std::optional<std::string> str_opt;
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          str_opt = LookupLocalString(callee_locals[slot].ToU64().value_or(0));
        }
        CommitBlockingLvalue(
            design, state, *lv, callee_locals[slot], pr.locals, now, pid,
            str_opt.has_value() ? std::optional<std::string_view>(*str_opt) : std::nullopt);
      }
    }
  }
  if (!pr.frames.empty() && pr.frames.back().kind == ExecFrame::Kind::kDpiTaskResume) {
    ExecFrame& rf = pr.frames.back();
    rf.dpi_export_result_args.clear();
    rf.dpi_export_result_args.reserve(sub.args.size());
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
      rf.dpi_export_result_args.push_back(std::move(dv));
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
    rf.dpi_export_result_ret = std::move(ret);
  }
}

const std::vector<ir::LocalSlotMeta>* Kernel::Impl::ActiveLocalMetasForProc(
    const ir::SimDesign& design, ProcessId pid) const {
  const auto& frames = procs[pid.Index()].frames;
  for (const auto& frame : std::views::reverse(frames)) {
    if (frame.kind == ExecFrame::Kind::kTaskCall &&
        frame.subprogram_id < design.subprograms.size()) {
      return &design.subprograms[frame.subprogram_id].locals;
    }
  }
  if (const auto origin_sub = procs[pid.Index()].origin_subprogram_id;
      origin_sub.has_value() && *origin_sub < design.subprograms.size()) {
    return &design.subprograms[*origin_sub].locals;
  }
  ProcessId cur = pid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    if (cur.Index() < design.processes.size()) {
      return &design.processes[cur.Index()].locals;
    }
    cur = procs[cur.Index()].parent_proc;
  }
  return nullptr;
}

}  // namespace svpp::sim
