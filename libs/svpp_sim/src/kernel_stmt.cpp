#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <ranges>
#include <sstream>
#include <unordered_set>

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

    // Kind::kStmt — pop statement frame and execute it!
    const ir::IrStmt* cur_stmt = top.stmt;
    procs[pid.Index()].frames.pop_back();
    if (cur_stmt == nullptr) {
      continue;
    }

    // If this activation woke on an ambiguous edge (`0->x`, `x->1`, `1->x`, `x->0`) and no
    // definite edge occurred simultaneously, merge body effects against pre-edge state.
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

    // Check line breakpoints before executing `cur_stmt` (push back & pause cleanly on hit).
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
    Status st = OkStatus();
    if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
      const bool is_exec_line = std::visit(
          [](const auto& n) -> bool {
            using N = std::decay_t<decltype(n)>;
            return !std::is_same_v<N, ir::NopStmt> && !std::is_same_v<N, ir::BlockIrStmt> &&
                   !std::is_same_v<N, ir::EventWaitIrStmt> && !std::is_same_v<N, ir::DelayIrStmt> &&
                   !std::is_same_v<N, ir::CycleDelayIrStmt> &&
                   !std::is_same_v<N, ir::WaitEventHandleIrStmt> &&
                   !std::is_same_v<N, ir::WaitOrderIrStmt> &&
                   !std::is_same_v<N, ir::ExpectIrStmt> && !std::is_same_v<N, ir::WaitCondIrStmt> &&
                   !std::is_same_v<N, ir::ForeverIrStmt> && !std::is_same_v<N, ir::ForkIrStmt>;
          },
          cur_stmt->node);
      if (is_exec_line) {
        ProcessId owner_pid = pid;
        for (uint32_t hop = 0; hop < 64u && owner_pid.Index() >= design.processes.size() &&
                               owner_pid.Index() < procs.size();
             ++hop) {
          const ProcessId par = procs[owner_pid.Index()].parent_proc;
          if (!par.IsValid() || par == owner_pid) {
            break;
          }
          owner_pid = par;
        }
        const ScopeId line_scope = (owner_pid.Index() < design.processes.size())
                                       ? design.processes[owner_pid.Index()].scope
                                       : ScopeId::Invalid();
        owner_kernel_->code_cov_->RecordLineHit(line_scope, cur_stmt->loc);
      }
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::NopStmt>) {
            // nothing
          } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            DetachAutoLocalSlots(design, pid, node.auto_local_slots);
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kBlock, .stmt = cur_stmt, .index = 0});
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            if (const auto* slv = std::get_if<ir::StreamLval>(&node.lhs.target); slv != nullptr) {
              const Logic4 sb =
                  EvalStreamSourceBits(design, state, *node.rhs, procs[pid.Index()].locals, now, 0);
              CommitStreamLval(design, state, *slv, sb, procs[pid.Index()].locals, now, pid);
            } else if (ResolveLvalHvlKind(design, node.lhs) == ir::HvlKind::kQueue &&
                       std::holds_alternative<ir::ConcatIrExpr>(node.rhs->node)) {
              const auto& cat = std::get<ir::ConcatIrExpr>(node.rhs->node);
              const Logic4 qh =
                  EvalQueueConcatToHandle(design, state, cat, procs[pid.Index()].locals, now, 0);
              CommitBlockingLvalue(design, state, node.lhs, qh, procs[pid.Index()].locals, now, pid,
                                   std::nullopt, ir::HvlKind::kQueue);
            } else {
              EvalVal rhs = EvalExpr(design, state, *node.rhs, procs[pid.Index()].locals, now, 0,
                                     node.lhs.width);
              CoerceAssignRhs(design, node.lhs, rhs);
              const bool is_stream_rhs = std::holds_alternative<ir::StreamIrExpr>(node.rhs->node);
              if (is_stream_rhs && !rhs.is_string &&
                  TryAssignStreamToCollection(design, state, node.lhs, rhs.logic,
                                              procs[pid.Index()].locals, now)) {
                // Stream unpacked directly into target queue or dynamic array.
              } else {
                if (is_stream_rhs && !rhs.is_string && node.lhs.width > rhs.logic.Width()) {
                  rhs.logic = rhs.logic.Resize(node.lhs.width, false)
                                  .Shl(node.lhs.width - rhs.logic.Width());
                }
                if (node.intra_cycle_delay != nullptr) {
                  ScheduleIntraCycleDrive(design, state, node, rhs.logic, procs[pid.Index()].locals,
                                          now, pid);
                } else if (node.non_blocking) {
                  uint64_t nba_delay_ticks = 0u;
                  if (node.intra_delay != nullptr) {
                    const EvalVal dv = EvalExpr(design, state, *node.intra_delay,
                                                procs[pid.Index()].locals, now, 0);
                    nba_delay_ticks = ScaleDelayToTicks(design, dv, false);
                  }
                  ScheduleNbaLvalue(design, state, node.lhs, rhs.logic, procs[pid.Index()].locals,
                                    now, pid, nba_delay_ticks);
                } else {
                  const ir::HvlKind rhs_hk = InferReceiverHvlKind(design, *node.rhs);
                  CommitBlockingLvalue(
                      design, state, node.lhs, rhs.logic, procs[pid.Index()].locals, now, pid,
                      rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt,
                      rhs_hk);
                }
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
            if (node.kind == ir::ForceReleaseIrStmt::Kind::kForce && node.rhs != nullptr) {
              const Status f_st =
                  ApplySvForce(design, state, node, procs[pid.Index()].locals, now, pid);
              (void)f_st;
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kRelease) {
              const Status r_st =
                  ApplySvRelease(design, state, node, procs[pid.Index()].locals, now, pid);
              (void)r_st;
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kAssign && node.rhs != nullptr) {
              ApplyProcAssign(design, state, node.signal, node.rhs.get(), node.rhs_reads,
                              procs[pid.Index()].locals, now, pid);
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kDeassign) {
              ApplyProcDeassign(node.signal);
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            CheckIfQualifierViolations(design, state, cur_stmt, node, procs[pid.Index()].locals,
                                       now);
            const EvalVal c =
                EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
            if (!c.logic.IsTrue() && !c.logic.IsKnown() &&
                TryExecXPropIf(design, state, pid, cur_stmt, node, c.logic,
                               procs[pid.Index()].locals, now)) {
              return;
            }
            const bool taken = c.logic.IsTrue();
            if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
              owner_kernel_->hook_->OnBranchDecision(BranchDecision{
                  .time = now,
                  .delta = current_delta,
                  .process = pid,
                  .loc = cur_stmt->loc,
                  .kind = "if",
                  .condition = node.cond_text,
                  .evaluated = c.logic.FormatCompactSv(),
                  .taken = taken,
                  .arm_index = taken ? 0 : (node.else_branch != nullptr ? 1 : -1),
              });
            }
            if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
              owner_kernel_->code_cov_->RecordBranchHit(cur_stmt, taken ? 0u : 1u);
              if (c.logic.IsKnown() || taken) {
                RecordConditionDecision(design, state, node.cond.get(), taken,
                                        procs[pid.Index()].locals, now, 0);
              }
            }
            if (taken) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.then_branch.get()});
            } else if (node.else_branch != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.else_branch.get()});
            }
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            CheckCaseQualifierViolations(design, state, cur_stmt, node, procs[pid.Index()].locals,
                                         now);
            if (TryExecXPropCase(design, state, pid, cur_stmt, node, procs[pid.Index()].locals,
                                 now)) {
              return;
            }
            const CaseSelectResult cs =
                EvalCaseSelect(design, state, node, procs[pid.Index()].locals, now, 0);
            if (cs.chosen_body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cs.chosen_body});
            }
            if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr &&
                cs.matched_item_idx >= 0) {
              owner_kernel_->code_cov_->RecordBranchHit(cur_stmt,
                                                        static_cast<uint32_t>(cs.matched_item_idx));
            }
            if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
              const char* ckind = "case";
              if (node.kind == ir::IrCaseKind::kCasex) {
                ckind = "casex";
              } else if (node.kind == ir::IrCaseKind::kCasez) {
                ckind = "casez";
              } else if (node.kind == ir::IrCaseKind::kCaseInside) {
                ckind = "case_inside";
              }
              owner_kernel_->hook_->OnBranchDecision(BranchDecision{
                  .time = now,
                  .delta = current_delta,
                  .process = pid,
                  .loc = cur_stmt->loc,
                  .kind = ckind,
                  .condition = node.selector_text,
                  .evaluated = cs.selector_val.logic.FormatCompactSv(),
                  .taken = cs.chosen_body != nullptr,
                  .arm_index = cs.matched_arm,
              });
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kFor, .stmt = cur_stmt, .index = 0});
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kWhile, .stmt = cur_stmt, .index = 0});
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            const EvalVal cnt =
                EvalExpr(design, state, *node.count, procs[pid.Index()].locals, now, 0);
            if (!cnt.logic.IsKnown() &&
                TryExecXPropLoop(design, state, pid, node.body.get(), nullptr, cur_stmt->loc,
                                 "repeat", "", cnt.logic, procs[pid.Index()].locals, now)) {
              return;
            }
            const auto n = static_cast<int64_t>(
                cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
            if (n > 0) {
              if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
                owner_kernel_->code_cov_->RecordBranchHit(cur_stmt, 0u);
              }
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kRepeat, .stmt = cur_stmt, .remaining = n});
            } else if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
              owner_kernel_->code_cov_->RecordBranchHit(cur_stmt, 1u);
            }
          } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kForever, .stmt = cur_stmt});
          } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
            const EvalVal dv =
                EvalExpr(design, state, *node.delay, procs[pid.Index()].locals, now, 0);
            const uint64_t ticks = ScaleDelayToTicks(design, dv, node.is_step);
            if (node.body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
            }
            if (ticks == 0u) {
              if (procs[pid.Index()].is_reactive) {
                re_inactive_queue.push_back(pid);
              } else {
                inactive_queue.push_back(pid);
              }
            } else {
              procs[pid.Index()].waiting_delay = true;
              time_wheel[now + ticks].wake_procs.push_back(pid);
            }
            suspended = true;
          } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
            if (node.body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
            }
            procs[pid.Index()].waiting_event = true;
            procs[pid.Index()].pending_ambiguous_edge = false;
            procs[pid.Index()].pending_definite_edge = false;
            if (node.sequence_monitor.has_value()) {
              sva_monitors[*node.sequence_monitor].event_waiters.push_back(pid);
            }
            for (const ir::Sensitivity& ev : node.events) {
              if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
                  ev.edge == ir::IrEdge::kEdge) {
                procs[pid.Index()].last_clock_sig = ev.signal;
                procs[pid.Index()].last_clock_edge = ev.edge;
              }
              dynamic_waiters[ev.signal.Index()].push_back(
                  DynamicWaiter{.proc = pid, .edge = ev.edge, .iff_expr = ev.iff_expr.get()});
            }
            for (const ir::DynamicSensitivity& dev : node.dynamic_events) {
              if (dev.target_expr == nullptr) {
                continue;
              }
              if (RegisterDynamicClockingWaiter(design, state, pid, dev, procs[pid.Index()].locals,
                                                now)) {
                continue;
              }
              if (const auto* ofr = std::get_if<ir::ObjFieldReadIrExpr>(&dev.target_expr->node);
                  ofr != nullptr && ofr->obj_expr != nullptr) {
                const EvalVal base =
                    EvalExpr(design, state, *ofr->obj_expr, procs[pid.Index()].locals, now, 0);
                const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
                const ir::HvlKind rkind = InferReceiverHvlKind(design, *ofr->obj_expr);
                if (std::holds_alternative<ir::ScopeHandleIrExpr>(ofr->obj_expr->node) ||
                    rkind == ir::HvlKind::kVirtualInterface) {
                  if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
                    const ir::SimScope& sc = design.scopes[raw_h - 1u];
                    for (SignalId sid : sc.signals) {
                      if (design.signals[sid.Index()].name == ofr->field_name) {
                        dynamic_waiters[sid.Index()].push_back(DynamicWaiter{
                            .proc = pid, .edge = dev.edge, .iff_expr = dev.iff_expr.get()});
                        break;
                      }
                    }
                  }
                } else if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
                  const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
                  if (const auto fit = cdef.field_index.find(ofr->field_name);
                      fit != cdef.field_index.end() &&
                      cdef.fields[fit->second].hvl_kind == ir::HvlKind::kEvent) {
                    const auto ev_h =
                        static_cast<uint32_t>(obj->fields[fit->second].bits.ToU64().value_or(0));
                    if (auto* ev = hvl_heap.GetEvent(ev_h); ev != nullptr) {
                      ev->waiters.push_back(pid);
                    }
                  }
                }
              }
            }
            suspended = true;
          } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
            const EvalVal c =
                EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
            if (c.logic.IsTrue()) {
              if (node.body != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
              }
            } else {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
              if (std::ranges::find(cond_waiters, pid) == cond_waiters.end()) {
                cond_waiters.push_back(pid);
              }
              suspended = true;
            }
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            if (node.subprogram_id < design.subprograms.size()) {
              const ir::SimSubprogram& sub = design.subprograms[node.subprogram_id];
              if (sub.is_dpi_import) {
                if (sub.is_task && sub.dpi_is_context) {
                  st = StartOrResumeDpiTaskFiber(design, state, pid, sub, node.args, node.arg_lvals,
                                                 now);
                } else {
                  (void)EvalDpiCall(design, state, sub, node.args, node.arg_lvals,
                                    procs[pid.Index()].locals, now, 0);
                  if (runtime_error.has_value()) {
                    st = std::unexpected(*runtime_error);
                  }
                }
              } else if (!CheckRecursionDepth(sub.full_path, cur_stmt->loc)) {
                st = std::unexpected(runtime_error.value_or(
                    Error::Make(ErrorCode::kResourceLimit, "recursion limit")));
              } else {
                std::vector<Logic4> callee_locals;
                callee_locals.reserve(sub.locals.size());
                for (const ir::LocalSlotMeta& m : sub.locals) {
                  callee_locals.push_back(AllocInitialLocalValue(m));
                }
                for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
                  if (NeedsArgumentValue(sub.args[i].dir, *node.args[i])) {
                    const EvalVal av =
                        EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0,
                                 sub.args[i].width);
                    const uint32_t slot = sub.args[i].local_slot;
                    if (slot < sub.locals.size() &&
                        sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
                      callee_locals[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
                    } else if (sub.args[i].is_real) {
                      const double rv = EvalValAsDouble(av);
                      callee_locals[slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false);
                    } else if (slot < sub.locals.size() && sub.args[i].dir != ir::ArgDir::kRef &&
                               (sub.locals[slot].hvl_kind == ir::HvlKind::kAssocArray ||
                                sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                                sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
                      callee_locals[slot] = CloneContainerIfNeeded(
                          sub.locals[slot].hvl_kind, InferReceiverHvlKind(design, *node.args[i]),
                          av.logic, sub.locals[slot].queue_capacity);
                    } else {
                      callee_locals[slot] =
                          av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
                    }
                  }
                }
                ExecFrame tf;
                tf.kind = ExecFrame::Kind::kTaskCall;
                tf.subprogram_id = node.subprogram_id;
                tf.index = 0;
                tf.out_lvals = &node.arg_lvals;
                tf.ref_bindings =
                    BuildRefBindings(sub, node.arg_lvals, nullptr, procs[pid.Index()].frames.size(),
                                     design, state, now);
                tf.saved_locals = std::move(procs[pid.Index()].locals);
                tf.saved_shared_local_cells = std::move(procs[pid.Index()].shared_local_cells);
                tf.saved_this = procs[pid.Index()].current_this;
                procs[pid.Index()].locals = std::move(callee_locals);
                procs[pid.Index()].shared_local_cells.clear();
                procs[pid.Index()].frames.push_back(std::move(tf));
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
            while (!procs[pid.Index()].frames.empty() &&
                   procs[pid.Index()].frames.back().kind != ExecFrame::Kind::kTaskCall) {
              procs[pid.Index()].frames.pop_back();
            }
            if (!procs[pid.Index()].frames.empty() &&
                procs[pid.Index()].frames.back().kind == ExecFrame::Kind::kTaskCall) {
              const ir::SimSubprogram& sub =
                  design.subprograms[procs[pid.Index()].frames.back().subprogram_id];
              if (node.value != nullptr && !sub.returns_void &&
                  sub.return_slot < procs[pid.Index()].locals.size()) {
                const EvalVal rv = EvalExpr(design, state, *node.value, procs[pid.Index()].locals,
                                            now, 0, sub.return_width);
                if (sub.return_is_real) {
                  const double dv = EvalValAsDouble(rv);
                  procs[pid.Index()].locals[sub.return_slot] =
                      Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
                } else {
                  procs[pid.Index()].locals[sub.return_slot] =
                      rv.logic.Resize(sub.return_width, sub.return_signed);
                }
              }
              FinishTaskCallFrame(design, state, procs[pid.Index()], now, pid);
            }
          } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
            while (!procs[pid.Index()].frames.empty()) {
              const auto k = procs[pid.Index()].frames.back().kind;
              procs[pid.Index()].frames.pop_back();
              if (k == ExecFrame::Kind::kFor || k == ExecFrame::Kind::kWhile ||
                  k == ExecFrame::Kind::kRepeat || k == ExecFrame::Kind::kForever) {
                break;
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
            while (!procs[pid.Index()].frames.empty()) {
              const auto k = procs[pid.Index()].frames.back().kind;
              if (k == ExecFrame::Kind::kFor || k == ExecFrame::Kind::kWhile ||
                  k == ExecFrame::Kind::kRepeat || k == ExecFrame::Kind::kForever) {
                break;
              }
              procs[pid.Index()].frames.pop_back();
            }
          } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
            if (node.kind == ir::DisplayKind::kStrobe) {
              strobe_queue.push_back(StrobeEntry{
                  .stmt = &node,
                  .locals_snapshot = SnapshotEffectiveLocals(procs[pid.Index()].locals,
                                                             procs[pid.Index()].shared_local_cells),
              });
            } else if (node.kind == ir::DisplayKind::kMonitor ||
                       node.kind == ir::DisplayKind::kMonitorOn ||
                       node.kind == ir::DisplayKind::kMonitorOff) {
              HandleMonitorStmt(node, pid);
            } else {
              stdout_buf += FormatDisplay(design, state, node, procs[pid.Index()].locals, now);
              if (node.kind == ir::DisplayKind::kError) {
                ++error_count;
              } else if (node.kind == ir::DisplayKind::kFatal) {
                ++fatal_count;
                stop_requested = true;
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
            st = ExecReadMem(design, state, node, procs[pid.Index()].locals, now, work_dir);
          } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
            if (node.is_exit) {
              ExecProgramExit(design, pid);
              suspended = true;
            } else {
              stop_requested = true;
            }
          } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
            ExecImmediateOrDeferredAssert(design, state, pid, cur_stmt, node, now);
          } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
            // IEEE 1800-2023 §9.3.2: fork..join / join_any / join_none with shared lexical locals.
            std::optional<uint32_t> origin_sub = procs[pid.Index()].origin_subprogram_id;
            for (const auto& fr : std::views::reverse(procs[pid.Index()].frames)) {
              if (fr.kind == ExecFrame::Kind::kTaskCall) {
                origin_sub = fr.subprogram_id;
                break;
              }
            }
            const ObjectId parent_this = procs[pid.Index()].current_this;
            const bool parent_reactive = procs[pid.Index()].is_reactive;
            const ScopeId parent_prog = procs[pid.Index()].program_scope;
            SpawnForkChildren(node, pid, procs[pid.Index()].locals,
                              procs[pid.Index()].shared_local_cells, origin_sub, parent_this,
                              parent_reactive, parent_prog, suspended);
          } else if constexpr (std::is_same_v<T, ir::WaitForkIrStmt>) {
            // IEEE 1800-2023 §9.6.1: suspend until all immediate active children finish.
            bool any_running = false;
            for (const ProcRuntime& c : procs) {
              if (c.parent_proc == pid && !c.finished) {
                any_running = true;
                break;
              }
            }
            if (any_running) {
              procs[pid.Index()].waiting_fork = true;
              procs[pid.Index()].waiting_fork_group = 0u;
              procs[pid.Index()].wait_any_mode = false;
              suspended = true;
            }
          } else if constexpr (std::is_same_v<T, ir::DisableForkIrStmt>) {
            // IEEE 1800-2023 §9.6.3: terminate all child processes spawned by this process.
            DisableDescendants(pid);
          } else if constexpr (std::is_same_v<T, ir::DisableBlockIrStmt>) {
            // IEEE 1800-2023 §9.6.2: unwind named `begin : lbl` block (in-process & cross-process).
            DisableNamedBlock(design, pid, node.target_block);
          } else if constexpr (std::is_same_v<T, ir::CastIrStmt>) {
            // IEEE 1800-2023 §6.24.2: task form of `$cast` raises runtime error on mismatch.
            const EvalVal src_v =
                EvalExpr(design, state, *node.src, procs[pid.Index()].locals, now, 0);
            const bool ok = PerformCheckedCast(
                design, state, node.dest, src_v.logic,
                src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt,
                procs[pid.Index()].locals, now, pid);
            if (!ok && !node.silent_on_fail) {
              runtime_error = Error::Make(ErrorCode::kRuntime,
                                          "$cast failed: incompatible runtime type or enum value",
                                          cur_stmt->loc);
              stop_requested = true;
              st = std::unexpected(*runtime_error);
            }
          } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
            ExecFileIoStmt(design, state, node, procs[pid.Index()].locals, now, pid);
          } else if constexpr (std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
            ExecTimeSysTask(design, state, node, procs[pid.Index()].locals, now);
          } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
            ExecDumpControlStmt(design, state, node, procs[pid.Index()].locals, now);
          } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
            // IEEE 1800-2023 §15.5.1: `-> ev` (immediate) vs `->> [#delay] ev` (NBA region).
            uint32_t h = 0u;
            if (node.event_sig.IsValid()) {
              h = static_cast<uint32_t>(state.ReadEffective(node.event_sig)
                                            .value_or(Logic4::Zero(64))
                                            .ToU64()
                                            .value_or(0));
            } else if (node.local_slot.has_value() &&
                       *node.local_slot < procs[pid.Index()].locals.size()) {
              h = static_cast<uint32_t>(
                  ReadLocalSlot(*node.local_slot, procs[pid.Index()].locals).ToU64().value_or(0));
            } else if (node.event_expr != nullptr) {
              const EvalVal ev_v =
                  EvalExpr(design, state, *node.event_expr, procs[pid.Index()].locals, now, 0);
              h = static_cast<uint32_t>(ev_v.logic.ToU64().value_or(0));
            }
            if (node.non_blocking) {
              uint64_t ticks = 0u;
              if (node.delay != nullptr) {
                const EvalVal dv =
                    EvalExpr(design, state, *node.delay, procs[pid.Index()].locals, now, 0);
                ticks = ScaleDelayToTicks(design, dv, false);
              }
              if (ticks > 0u) {
                time_wheel[now + ticks].delayed_event_triggers.emplace_back(
                    h, procs[pid.Index()].is_reactive);
              } else if (procs[pid.Index()].is_reactive) {
                re_nba_event_triggers.push_back(h);
              } else {
                nba_event_triggers.push_back(h);
              }
            } else {
              TriggerEventHandle(h, now);
            }
          } else if constexpr (std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
            uint32_t h = 0u;
            if (node.event_sig.IsValid()) {
              h = static_cast<uint32_t>(state.ReadEffective(node.event_sig)
                                            .value_or(Logic4::Zero(64))
                                            .ToU64()
                                            .value_or(0));
            } else if (node.local_slot.has_value() &&
                       *node.local_slot < procs[pid.Index()].locals.size()) {
              h = static_cast<uint32_t>(
                  ReadLocalSlot(*node.local_slot, procs[pid.Index()].locals).ToU64().value_or(0));
            }
            if (node.body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
            }
            if (auto* ev = hvl_heap.GetEvent(h); ev != nullptr) {
              ev->waiters.push_back(pid);
              procs[pid.Index()].waiting_event = true;
              procs[pid.Index()].pending_ambiguous_edge = false;
              procs[pid.Index()].pending_definite_edge = false;
              suspended = true;
            }
          } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt>) {
            ExecWaitOrderStmt(design, state, pid, node, cur_stmt->loc, now, suspended);
          } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
            const EvalVal cv =
                EvalExpr(design, state, *node.cycles, procs[pid.Index()].locals, now, 0);
            const auto n = static_cast<int64_t>(cv.logic.ToU64().value_or(0));
            if (node.body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
            }
            SignalId clk_sig = node.clock_sig;
            ir::IrEdge clk_edge = node.clock_edge;
            if (!clk_sig.IsValid() && !design.clockings.empty()) {
              clk_sig = design.clockings[0].clock_sig;
              clk_edge = design.clockings[0].clock_edge;
            }
            if (n > 0 && clk_sig.IsValid()) {
              procs[pid.Index()].frames.push_back(ExecFrame{
                  .kind = ExecFrame::Kind::kCycleDelay,
                  .remaining = n,
                  .cycle_clk = clk_sig,
                  .cycle_edge = clk_edge,
              });
            }
          } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrStmt>) {
            st = ExecHvlMethodStmt(design, state, pid, cur_stmt, node, now, suspended);
          } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
            (void)EvalRandomizeExpr(design, state, node.expr, procs[pid.Index()].locals, now, 0);
          } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
            ExecCrvModeStmt(design, state, node, procs[pid.Index()].locals, now, 0);
          } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
            ExecCovDbStmt(design, state, node, procs[pid.Index()].locals, now, 0);
          } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
            ExecAssertControlStmt(design, state, node, procs[pid.Index()].locals, now);
          } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
            ExecExpectStmt(design, state, pid, cur_stmt, node, now, suspended);
          } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
            ExecArrayMethodStmt(design, state, node, procs[pid.Index()].locals, now, 0);
          }
        },
        cur_stmt->node);

    if (st.has_value() && runtime_error.has_value()) {
      st = std::unexpected(*runtime_error);
    }
    if (!st.has_value()) {
      mut_state_for_calls_ = nullptr;
      caller_locals_for_calls_ = nullptr;
      current_locals_base_ = nullptr;
      current_shared_cells_ = nullptr;
      current_local_metas_ = nullptr;
      current_subprogram_full_path_ = {};
      current_subprogram_id_.reset();
      active_ref_bindings_ = nullptr;
      return st;
    }
    if (suspended) {
      break;
    }
  }

  if (runtime_error.has_value()) {
    mut_state_for_calls_ = nullptr;
    caller_locals_for_calls_ = nullptr;
    current_locals_base_ = nullptr;
    current_shared_cells_ = nullptr;
    current_local_metas_ = nullptr;
    current_subprogram_full_path_ = {};
    current_subprogram_id_.reset();
    active_ref_bindings_ = nullptr;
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
  mut_state_for_calls_ = nullptr;
  caller_locals_for_calls_ = nullptr;
  current_locals_base_ = nullptr;
  current_shared_cells_ = nullptr;
  current_local_metas_ = nullptr;
  current_subprogram_full_path_ = {};
  active_ref_bindings_ = nullptr;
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
