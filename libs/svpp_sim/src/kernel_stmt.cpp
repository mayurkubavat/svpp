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

Status Kernel::Impl::RunProceduralProcess(const ir::SimDesign& design, StateBuffer& state,
                                          ProcessId pid, uint64_t now,
                                          const std::filesystem::path& work_dir) {
  if (procs[pid.Index()].suspended || procs[pid.Index()].killed || procs[pid.Index()].finished) {
    return OkStatus();
  }
  current_proc_ = pid;
  mut_state_for_calls_ = &state;

  while (!procs[pid.Index()].frames.empty() && !procs[pid.Index()].finished &&
         !procs[pid.Index()].suspended && !procs[pid.Index()].killed && !stop_requested) {
    // Re-fetch on every iteration because `ForkIrStmt` may append to `procs`!
    caller_locals_for_calls_ = &procs[pid.Index()].locals;
    current_this_ = procs[pid.Index()].current_this;
    current_local_metas_ = ActiveLocalMetasForProc(design, pid);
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
        procs[pid.Index()].frames.pop_back();
        continue;
      }
      --top.remaining;
      const auto& rep = std::get<ir::RepeatIrStmt>(top.stmt->node);
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = rep.body.get()});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kForever) {
      const auto& fv = std::get<ir::ForeverIrStmt>(top.stmt->node);
      procs[pid.Index()].frames.push_back(
          ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = fv.body.get()});
      continue;
    }

    if (top.kind == ExecFrame::Kind::kWhile) {
      const auto& wh = std::get<ir::WhileIrStmt>(top.stmt->node);
      if (top.index == 0 && wh.is_do_while) {
        top.index = 1;
        procs[pid.Index()].frames.push_back(
            ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = wh.body.get()});
        continue;
      }
      const EvalVal c = EvalExpr(design, state, *wh.cond, procs[pid.Index()].locals, now, 0);
      if (!c.logic.IsTrue()) {
        procs[pid.Index()].frames.pop_back();
        continue;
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
        if (!c.logic.IsTrue()) {
          procs[pid.Index()].frames.pop_back();
          continue;
        }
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

    bool suspended = false;
    Status st = OkStatus();
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::NopStmt>) {
            // nothing
          } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kBlock, .stmt = cur_stmt, .index = 0});
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            const EvalVal rhs = EvalExpr(design, state, *node.rhs, procs[pid.Index()].locals, now,
                                         0, node.lhs.width);
            if (node.non_blocking) {
              ScheduleNbaLvalue(design, state, node.lhs, rhs.logic, procs[pid.Index()].locals, now,
                                pid);
            } else {
              CommitBlockingLvalue(
                  design, state, node.lhs, rhs.logic, procs[pid.Index()].locals, now, pid,
                  rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt);
            }
          } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
            if (node.is_force && node.rhs != nullptr) {
              const EvalVal v =
                  EvalExpr(design, state, *node.rhs, procs[pid.Index()].locals, now, 0);
              const auto prev = state.ReadEffective(node.signal);
              const auto changed = state.Force(node.signal, v.logic);
              const auto cur = state.ReadEffective(node.signal);
              if (changed.has_value() && *changed && prev.has_value() && cur.has_value()) {
                OnSignalChanged(node.signal, *prev, *cur, pid);
              }
            } else {
              const auto prev = state.ReadEffective(node.signal);
              const auto changed = state.Release(node.signal);
              const auto cur = state.ReadEffective(node.signal);
              if (changed.has_value() && *changed && prev.has_value() && cur.has_value()) {
                OnSignalChanged(node.signal, *prev, *cur, pid);
              }
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            const EvalVal c =
                EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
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
            if (taken) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.then_branch.get()});
            } else if (node.else_branch != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.else_branch.get()});
            }
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            const EvalVal sel =
                EvalExpr(design, state, *node.selector, procs[pid.Index()].locals, now, 0);
            const ir::CaseIrItem* def_item = nullptr;
            bool matched = false;
            int32_t matched_arm = -1;
            int32_t arm_idx = 0;
            for (const ir::CaseIrItem& item : node.items) {
              if (item.is_default) {
                def_item = &item;
                continue;
              }
              for (const ir::IrExprPtr& pat : item.patterns) {
                const EvalVal pv = EvalExpr(design, state, *pat, procs[pid.Index()].locals, now, 0);
                const bool eq = (node.kind == ir::IrCaseKind::kCase)
                                    ? EvalCaseEq(sel.logic, pv.logic, false).IsTrue()
                                    : EvalWildEq(sel.logic, pv.logic, false).IsTrue();
                if (eq) {
                  procs[pid.Index()].frames.push_back(
                      ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = item.body.get()});
                  matched = true;
                  matched_arm = arm_idx;
                  break;
                }
              }
              if (matched)
                break;
              ++arm_idx;
            }
            if (!matched && def_item != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = def_item->body.get()});
            }
            if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
              const char* ckind = "case";
              if (node.kind == ir::IrCaseKind::kCasex) {
                ckind = "casex";
              } else if (node.kind == ir::IrCaseKind::kCasez) {
                ckind = "casez";
              }
              owner_kernel_->hook_->OnBranchDecision(BranchDecision{
                  .time = now,
                  .delta = current_delta,
                  .process = pid,
                  .loc = cur_stmt->loc,
                  .kind = ckind,
                  .condition = node.selector_text,
                  .evaluated = sel.logic.FormatCompactSv(),
                  .taken = matched || (def_item != nullptr),
                  .arm_index = matched_arm,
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
            const auto n = static_cast<int64_t>(
                cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
            if (n > 0) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kRepeat, .stmt = cur_stmt, .remaining = n});
            }
          } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kForever, .stmt = cur_stmt});
          } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
            const EvalVal dv =
                EvalExpr(design, state, *node.delay, procs[pid.Index()].locals, now, 0);
            const uint64_t ticks = dv.logic.ToU64().value_or(0);
            if (node.body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
            }
            if (ticks == 0u) {
              inactive_queue.push_back(pid);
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
            for (const ir::Sensitivity& ev : node.events) {
              dynamic_waiters[ev.signal.Index()].push_back(
                  DynamicWaiter{.proc = pid, .edge = ev.edge});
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
              suspended = true;
            }
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            if (node.subprogram_id < design.subprograms.size()) {
              const ir::SimSubprogram& sub = design.subprograms[node.subprogram_id];
              if (sub.is_dpi_import) {
                (void)EvalDpiCall(design, state, sub, node.args, node.arg_lvals,
                                  procs[pid.Index()].locals, now, 0);
                if (runtime_error.has_value()) {
                  st = std::unexpected(*runtime_error);
                }
              } else {
                std::vector<Logic4> callee_locals;
                callee_locals.reserve(sub.locals.size());
                for (const ir::LocalSlotMeta& m : sub.locals) {
                  callee_locals.push_back(m.init_val);
                }
                for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
                  if (sub.args[i].dir != ir::ArgDir::kOutput) {
                    const EvalVal av =
                        EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0,
                                 sub.args[i].width);
                    callee_locals[sub.args[i].local_slot] =
                        av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
                  }
                }
                ExecFrame tf;
                tf.kind = ExecFrame::Kind::kTaskCall;
                tf.subprogram_id = node.subprogram_id;
                tf.index = 0;
                tf.out_lvals = &node.arg_lvals;
                tf.saved_locals = std::move(procs[pid.Index()].locals);
                tf.saved_this = procs[pid.Index()].current_this;
                procs[pid.Index()].locals = std::move(callee_locals);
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
                procs[pid.Index()].locals[sub.return_slot] =
                    rv.logic.Resize(sub.return_width, sub.return_signed);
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
              strobe_queue.push_back(
                  StrobeEntry{.stmt = &node, .locals_snapshot = procs[pid.Index()].locals});
            } else {
              stdout_buf += FormatDisplay(design, state, node, procs[pid.Index()].locals, now);
              if (node.kind == ir::DisplayKind::kFatal) {
                stop_requested = true;
              }
            }
          } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
            st = ExecReadMem(design, state, node, procs[pid.Index()].locals, now, work_dir);
          } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
            stop_requested = true;
          } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
            const EvalVal c =
                EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
            const bool ok = c.logic.IsTrue();
            const char* kstr = "assert";
            if (node.kind == ir::AssertKind::kAssume) {
              kstr = "assume";
            } else if (node.kind == ir::AssertKind::kCover) {
              kstr = "cover";
            }
            AssertionOutcome outcome = AssertionOutcome::kPass;
            if (node.kind == ir::AssertKind::kCover) {
              outcome = ok ? AssertionOutcome::kCover : AssertionOutcome::kVacuous;
              if (ok) {
                ++assertions_covered;
              }
            } else if (ok) {
              outcome = AssertionOutcome::kPass;
              ++assertions_passed;
            } else {
              outcome = AssertionOutcome::kFail;
              ++assertions_failed;
            }
            RecordAssertionEvent(AssertionEvent{
                .time = now,
                .cycle = 0,
                .label = node.label.empty() ? fmt::format("imm_assert_L{}", cur_stmt->loc.line)
                                            : node.label,
                .kind = kstr,
                .outcome = outcome,
                .is_concurrent = false,
                .loc = cur_stmt->loc,
                .message = ok ? fmt::format("({}) passed", node.cond_text)
                              : fmt::format("({}) failed (evaluated {})", node.cond_text,
                                            c.logic.FormatCompactSv()),
            });
            if (ok) {
              if (node.pass_stmt != nullptr) {
                procs[pid.Index()].frames.push_back(
                    ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.pass_stmt.get()});
              }
            } else if (node.fail_stmt != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.fail_stmt.get()});
            }
          } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
            // IEEE 1800-2023 §9.3.2: fork..join / join_any / join_none
            if (!node.branches.empty()) {
              const uint32_t gid = next_fork_group_id++;
              const std::vector<Logic4> parent_locals = procs[pid.Index()].locals;
              const ObjectId parent_this = procs[pid.Index()].current_this;
              for (const ir::IrStmtPtr& br : node.branches) {
                const ProcessId child_pid(static_cast<uint32_t>(procs.size()));
                ProcRuntime child;
                child.locals = parent_locals;
                child.parent_proc = pid;
                child.fork_group_id = gid;
                child.current_this = parent_this;
                child.frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = br.get()});
                procs.push_back(std::move(child));
                EnqueueActive(child_pid);
              }
              if (node.join_kind == ir::IrForkJoinKind::kJoin ||
                  node.join_kind == ir::IrForkJoinKind::kJoinAny) {
                procs[pid.Index()].waiting_fork = true;
                procs[pid.Index()].waiting_fork_group = gid;
                procs[pid.Index()].wait_any_mode = (node.join_kind == ir::IrForkJoinKind::kJoinAny);
                suspended = true;
              }
            }
          } else if constexpr (std::is_same_v<T, ir::WaitForkIrStmt>) {
            // IEEE 1800-2023 §9.6.1: suspend until all active children finish.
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
            // IEEE 1800-2023 §9.6.2: unwind execution stack out of named `begin : lbl` block.
            auto& fstack = procs[pid.Index()].frames;
            bool found = false;
            for (const auto& frame : std::views::reverse(fstack)) {
              if (frame.kind == ExecFrame::Kind::kBlock && frame.stmt != nullptr) {
                if (const auto* blk = std::get_if<ir::BlockIrStmt>(&frame.stmt->node);
                    blk != nullptr && blk->label == node.target_block) {
                  found = true;
                  break;
                }
              }
            }
            if (found) {
              while (!fstack.empty()) {
                ExecFrame popped = std::move(fstack.back());
                fstack.pop_back();
                if (popped.kind == ExecFrame::Kind::kBlock && popped.stmt != nullptr) {
                  if (const auto* blk = std::get_if<ir::BlockIrStmt>(&popped.stmt->node);
                      blk != nullptr && blk->label == node.target_block) {
                    break;
                  }
                }
              }
            }
          } else if constexpr (std::is_same_v<T, ir::CastIrStmt>) {
            // IEEE 1800-2023 §6.24.2: task form of `$cast` raises runtime error on mismatch.
            const EvalVal src_v =
                EvalExpr(design, state, *node.src, procs[pid.Index()].locals, now, 0);
            const bool ok = PerformCheckedCast(
                design, state, node.dest, src_v.logic,
                src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt,
                procs[pid.Index()].locals, now, pid);
            if (!ok) {
              runtime_error = Error::Make(ErrorCode::kRuntime,
                                          "$cast failed: incompatible runtime type or enum value",
                                          cur_stmt->loc);
              stop_requested = true;
              st = std::unexpected(*runtime_error);
            }
          } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
            const auto fd = (node.fd_expr != nullptr)
                                ? static_cast<int32_t>(EvalExpr(design, state, *node.fd_expr,
                                                                procs[pid.Index()].locals, now, 0)
                                                           .logic.Resize(32, true)
                                                           .ToU64()
                                                           .value_or(0))
                                : 0;
            if (node.kind == ir::FileIoIrStmt::Kind::kFclose) {
              if (const auto fit = open_files.find(fd); fit != open_files.end()) {
                fit->second->stream.close();
                open_files.erase(fit);
              }
            } else if (node.kind == ir::FileIoIrStmt::Kind::kFwrite ||
                       node.kind == ir::FileIoIrStmt::Kind::kFdisplay) {
              if (const auto fit = open_files.find(fd);
                  fit != open_files.end() && fit->second->stream.is_open()) {
                std::string formatted =
                    FormatDisplayArgs(design, state, node.args, procs[pid.Index()].locals, now);
                fit->second->stream << formatted;
                if (node.kind == ir::FileIoIrStmt::Kind::kFdisplay) {
                  fit->second->stream << '\n';
                }
                fit->second->stream.flush();
              }
            } else if (node.kind == ir::FileIoIrStmt::Kind::kFgets) {
              if (const auto fit = open_files.find(fd);
                  fit != open_files.end() && fit->second->stream.is_open() &&
                  !node.arg_lvals.empty() && node.arg_lvals[0].has_value()) {
                std::string line;
                if (std::getline(fit->second->stream, line)) {
                  if (!fit->second->stream.eof()) {
                    line.push_back('\n');
                  }
                  CommitBlockingLvalue(design, state, *node.arg_lvals[0], Logic4::Zero(64),
                                       procs[pid.Index()].locals, now, pid, std::string_view(line));
                }
              }
            } else if (node.kind == ir::FileIoIrStmt::Kind::kFscanf && !node.args.empty()) {
              const EvalVal fmt_v =
                  EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
              (void)ExecFscanfImpl(design, fd, fmt_v.str, node.arg_lvals, 1u,
                                   procs[pid.Index()].locals, now);
            }
          } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
            // IEEE 1800-2023 §15.5.1: `-> ev` (immediate) vs `->> ev` (NBA region).
            const uint32_t h = node.event_sig.IsValid()
                                   ? static_cast<uint32_t>(state.ReadEffective(node.event_sig)
                                                               .value_or(Logic4::Zero(64))
                                                               .ToU64()
                                                               .value_or(0))
                                   : 0u;
            if (node.non_blocking) {
              nba_event_triggers.push_back(h);
            } else {
              TriggerEventHandle(h, now);
            }
          } else if constexpr (std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
            const uint32_t h = node.event_sig.IsValid()
                                   ? static_cast<uint32_t>(state.ReadEffective(node.event_sig)
                                                               .value_or(Logic4::Zero(64))
                                                               .ToU64()
                                                               .value_or(0))
                                   : 0u;
            if (node.body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
            }
            if (auto* ev = hvl_heap.GetEvent(h); ev != nullptr) {
              ev->waiters.push_back(pid);
              procs[pid.Index()].waiting_event = true;
              suspended = true;
            }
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
            const EvalVal recv =
                EvalExpr(design, state, *node.receiver, procs[pid.Index()].locals, now, 0);
            const ir::HvlKind rkind = InferReceiverHvlKind(design, *node.receiver);
            const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

            if (rkind == ir::HvlKind::kCovergroup) {
              const auto* cg_slot = hvl_heap.GetCovergroup(h);
              if (cg_slot != nullptr && owner_kernel_ != nullptr &&
                  owner_kernel_->coverage_ != nullptr) {
                if (node.method == "sample") {
                  SampleCovergroupInstance(design, state, h, node.args, procs[pid.Index()].locals,
                                           now, 0);
                } else if (node.method == "start") {
                  owner_kernel_->coverage_->Start(cg_slot->collector_handle);
                } else if (node.method == "stop") {
                  owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
                }
              }
            } else if (rkind == ir::HvlKind::kProcess) {
              if (h > 0u && (h - 1u) < procs.size()) {
                const ProcessId target_pid(h - 1u);
                if (node.method == "kill") {
                  KillProcess(target_pid);
                  if (target_pid == pid) {
                    suspended = true;
                  }
                } else if (node.method == "suspend") {
                  if (!procs[target_pid.Index()].finished && !procs[target_pid.Index()].killed) {
                    procs[target_pid.Index()].suspended = true;
                    if (target_pid == pid) {
                      suspended = true;
                    }
                  }
                } else if (node.method == "resume") {
                  if (procs[target_pid.Index()].suspended && !procs[target_pid.Index()].finished &&
                      !procs[target_pid.Index()].killed) {
                    procs[target_pid.Index()].suspended = false;
                    EnqueueActive(target_pid);
                  }
                } else if (node.method == "await") {
                  if (!procs[target_pid.Index()].finished && target_pid != pid) {
                    procs[target_pid.Index()].await_waiters.push_back(pid);
                    suspended = true;
                  }
                }
              }
            } else if (rkind == ir::HvlKind::kSemaphore) {
              auto* sem = hvl_heap.GetSemaphore(h);
              if (sem != nullptr) {
                int64_t n = 1;
                if (!node.args.empty()) {
                  const EvalVal nv =
                      EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                  n = static_cast<int64_t>(
                      nv.logic.Resize(64, nv.logic.IsSigned()).ToU64().value_or(1));
                }
                if (node.method == "get") {
                  if (sem->keys >= n && sem->waiters.empty()) {
                    sem->keys -= n;
                  } else {
                    sem->waiters.push_back(SemaphoreSlot::Waiter{.proc = pid, .requested = n});
                    procs[pid.Index()].frames.push_back(
                        ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
                    suspended = true;
                  }
                } else if (node.method == "put") {
                  sem->keys += n;
                  while (!sem->waiters.empty() && sem->keys >= sem->waiters.front().requested) {
                    const ProcessId w = sem->waiters.front().proc;
                    sem->waiters.pop_front();
                    EnqueueActive(w);
                  }
                }
              }
            } else if (rkind == ir::HvlKind::kMailbox) {
              auto* mb = hvl_heap.GetMailbox(h);
              if (mb != nullptr) {
                if (node.method == "put" && !node.args.empty()) {
                  if (mb->bound == 0u || mb->queue.size() < mb->bound) {
                    const EvalVal item =
                        EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                    mb->queue.push_back(item.is_string ? HvlValue::FromString(item.str)
                                                       : HvlValue::FromLogic(item.logic));
                    if (!mb->get_waiters.empty()) {
                      const ProcessId w = mb->get_waiters.front();
                      mb->get_waiters.pop_front();
                      EnqueueActive(w);
                    }
                  } else {
                    mb->put_waiters.push_back(pid);
                    procs[pid.Index()].frames.push_back(
                        ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
                    suspended = true;
                  }
                } else if ((node.method == "get" || node.method == "peek") &&
                           !node.arg_lvals.empty()) {
                  if (!mb->queue.empty()) {
                    const HvlValue val = mb->queue.front();
                    if (node.method == "get") {
                      mb->queue.pop_front();
                      if (!mb->put_waiters.empty()) {
                        const ProcessId w = mb->put_waiters.front();
                        mb->put_waiters.pop_front();
                        EnqueueActive(w);
                      }
                    }
                    if (node.arg_lvals[0].has_value()) {
                      CommitBlockingLvalue(
                          design, state, *node.arg_lvals[0], val.bits, procs[pid.Index()].locals,
                          now, pid,
                          val.is_string ? std::optional<std::string_view>(val.str) : std::nullopt);
                    }
                  } else {
                    mb->get_waiters.push_back(pid);
                    procs[pid.Index()].frames.push_back(
                        ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
                    suspended = true;
                  }
                }
              }
            } else if (rkind == ir::HvlKind::kQueue) {
              auto* q = hvl_heap.GetQueue(h);
              if (q != nullptr) {
                if (node.method == "push_back" && !node.args.empty()) {
                  const EvalVal v =
                      EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                  q->elems.push_back(v.is_string ? HvlValue::FromString(v.str)
                                                 : HvlValue::FromLogic(v.logic));
                } else if (node.method == "push_front" && !node.args.empty()) {
                  const EvalVal v =
                      EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                  q->elems.push_front(v.is_string ? HvlValue::FromString(v.str)
                                                  : HvlValue::FromLogic(v.logic));
                } else if (node.method == "pop_back" && !q->elems.empty()) {
                  q->elems.pop_back();
                } else if (node.method == "pop_front" && !q->elems.empty()) {
                  q->elems.pop_front();
                } else if (node.method == "insert" && node.args.size() >= 2) {
                  const auto idx = static_cast<size_t>(
                      EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0)
                          .logic.ToU64()
                          .value_or(0));
                  const EvalVal v =
                      EvalExpr(design, state, *node.args[1], procs[pid.Index()].locals, now, 0);
                  const size_t pos = std::min(idx, q->elems.size());
                  q->elems.insert(
                      q->elems.begin() + static_cast<std::ptrdiff_t>(pos),
                      v.is_string ? HvlValue::FromString(v.str) : HvlValue::FromLogic(v.logic));
                } else if (node.method == "delete") {
                  if (node.args.empty()) {
                    q->elems.clear();
                  } else {
                    const auto idx = static_cast<size_t>(
                        EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0)
                            .logic.ToU64()
                            .value_or(0));
                    if (idx < q->elems.size()) {
                      q->elems.erase(q->elems.begin() + static_cast<std::ptrdiff_t>(idx));
                    }
                  }
                }
              }
            } else if (rkind == ir::HvlKind::kDynArray) {
              if (node.method == "delete") {
                if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
                  da->elems.clear();
                }
              }
            } else if (rkind == ir::HvlKind::kAssocArray) {
              if (node.method == "delete") {
                if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
                  if (node.args.empty()) {
                    aa->int_map.clear();
                    aa->str_map.clear();
                  } else {
                    const EvalVal kv =
                        EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
                    if (aa->key_is_string) {
                      aa->str_map.erase(kv.str);
                    } else {
                      const auto key = static_cast<int64_t>(
                          kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
                      aa->int_map.erase(key);
                    }
                  }
                }
              }
            } else if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
              // OOP class virtual task / void-method call!
              const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
              if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
                const ir::SimSubprogram& sub = design.subprograms[mit->second];
                std::vector<Logic4> callee_locals;
                callee_locals.reserve(sub.locals.size());
                for (const ir::LocalSlotMeta& m : sub.locals) {
                  callee_locals.push_back(m.init_val);
                }
                for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
                  if (sub.args[i].dir != ir::ArgDir::kOutput) {
                    const EvalVal av =
                        EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0,
                                 sub.args[i].width);
                    callee_locals[sub.args[i].local_slot] =
                        av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
                  }
                }
                ExecFrame tf;
                tf.kind = ExecFrame::Kind::kTaskCall;
                tf.subprogram_id = mit->second;
                tf.index = 0;
                tf.out_lvals = &node.arg_lvals;
                tf.saved_locals = std::move(procs[pid.Index()].locals);
                tf.saved_this = procs[pid.Index()].current_this;
                procs[pid.Index()].locals = std::move(callee_locals);
                procs[pid.Index()].current_this = ObjectId(h);
                procs[pid.Index()].frames.push_back(std::move(tf));
              }
            }
          } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
            (void)EvalRandomizeExpr(design, state, node.expr, procs[pid.Index()].locals, now, 0);
          } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
            ExecCrvModeStmt(design, state, node, procs[pid.Index()].locals, now, 0);
          } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
            ExecCovDbStmt(design, state, node, procs[pid.Index()].locals, now, 0);
          }
        },
        cur_stmt->node);

    if (!st.has_value()) {
      mut_state_for_calls_ = nullptr;
      caller_locals_for_calls_ = nullptr;
      return st;
    }
    if (suspended) {
      break;
    }
  }

  if (procs[pid.Index()].frames.empty() && !procs[pid.Index()].finished) {
    const bool is_always_comb =
        pid.Index() < design.processes.size() &&
        design.processes[pid.Index()].kind == ir::SimProcessKind::kAlwaysComb;
    if (!is_always_comb) {
      procs[pid.Index()].finished = true;
      NotifyProcessFinished(pid);
    }
  }
  mut_state_for_calls_ = nullptr;
  caller_locals_for_calls_ = nullptr;
  current_local_metas_ = nullptr;
  return OkStatus();
}

void Kernel::Impl::FinishTaskCallFrame(const ir::SimDesign& design, StateBuffer& state,
                                       ProcRuntime& pr, uint64_t now, ProcessId pid) {
  ExecFrame tf = std::move(pr.frames.back());
  pr.frames.pop_back();
  const ir::SimSubprogram& sub = design.subprograms[tf.subprogram_id];
  std::vector<Logic4> callee_locals = std::move(pr.locals);
  pr.locals = std::move(tf.saved_locals);
  pr.current_this = tf.saved_this;
  current_this_ = tf.saved_this;
  if (tf.out_lvals != nullptr) {
    for (size_t i = 0; i < sub.args.size() && i < tf.out_lvals->size(); ++i) {
      const std::optional<ir::IrLvalue>& lv = (*tf.out_lvals)[i];
      if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
        CommitBlockingLvalue(design, state, *lv, callee_locals[sub.args[i].local_slot], pr.locals,
                             now, pid);
      }
    }
  }
}

}  // namespace svpp::sim
