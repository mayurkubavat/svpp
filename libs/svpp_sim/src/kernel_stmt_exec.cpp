// =============================================================================
// kernel_stmt_exec.cpp — Procedural Statement Dispatch (`StepProceduralStmt`)
// =============================================================================

/// @file kernel_stmt_exec.cpp
/// @brief Implements single-statement procedural dispatch (`StepProceduralStmt`)
///        covering assignments, control flow, delays, event waits, task calls,
///        fork/join, `$cast`, file/time/dump system tasks, IPC events, and SVA
///        assertions.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <ranges>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::ExecFinishOrStop(const ir::SimDesign& design, const StateBuffer& state,
                                    const ir::FinishIrStmt& node, SourceLoc loc,
                                    const std::vector<Logic4>& locals, uint64_t now) {
  std::string loc_str;
  if (loc.IsKnown()) {
    const std::string_view fname = (loc.file > 0u && loc.file <= design.files.size())
                                       ? std::string_view(design.files[loc.file - 1u].path)
                                       : std::string_view("<unknown>");
    loc_str = fmt::format("{}:{}", fname, loc.line);
  }
  if (node.diag_level != nullptr) {
    const EvalVal lv = EvalExpr(design, state, *node.diag_level, locals, now, 0);
    const int64_t diag_lvl = static_cast<int64_t>(lv.logic.Resize(64, true).ToU64().value_or(1u));
    const std::string_view task_name = node.is_stop ? "$stop" : "$finish";
    if (diag_lvl == 1) {
      EmitStdout(fmt::format("{} called at time {}{}\n", task_name, now,
                             loc_str.empty() ? std::string{} : fmt::format(" ({})", loc_str)));
    } else if (diag_lvl >= 2) {
      EmitStdout(fmt::format("{} called at time {}{}, deltas={}\n", task_name, now,
                             loc_str.empty() ? std::string{} : fmt::format(" ({})", loc_str),
                             delta_count));
    }
  }
  if (node.is_stop) {
    if (active_slice_interactive || debugger.HasActiveBreakpoints()) {
      pending_stop = StopEvent{
          .reason = StopReason::kDebugStop,
          .time = now,
          .delta = current_delta,
          .location = std::move(loc_str),
          .detail = fmt::format("$stop at t={}", now),
      };
    } else {
      RequestSvStop();
    }
  } else {
    RequestSystemFinish();
  }
}

Status Kernel::Impl::StepProceduralStmt(const ir::SimDesign& design, StateBuffer& state,
                                        ProcessId pid, const ir::IrStmt* cur_stmt, uint64_t now,
                                        const std::filesystem::path& work_dir, bool& suspended) {
  Status st = OkStatus();
  if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
    const bool is_exec_line = std::visit(
        [](const auto& n) -> bool {
          using N = std::decay_t<decltype(n)>;
          return !std::is_same_v<N, ir::NopStmt> && !std::is_same_v<N, ir::BlockIrStmt> &&
                 !std::is_same_v<N, ir::EventWaitIrStmt> && !std::is_same_v<N, ir::DelayIrStmt> &&
                 !std::is_same_v<N, ir::CycleDelayIrStmt> &&
                 !std::is_same_v<N, ir::WaitEventHandleIrStmt> &&
                 !std::is_same_v<N, ir::WaitOrderIrStmt> && !std::is_same_v<N, ir::ExpectIrStmt> &&
                 !std::is_same_v<N, ir::WaitCondIrStmt> && !std::is_same_v<N, ir::ForeverIrStmt> &&
                 !std::is_same_v<N, ir::ForkIrStmt>;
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
          if (const auto* slv = ir::GetBoxedIf<ir::StreamLval>(node.lhs.target); slv != nullptr) {
            const Logic4 sb =
                EvalStreamSourceBits(design, state, *node.rhs, procs[pid.Index()].locals, now, 0);
            CommitStreamLval(design, state, *slv, sb, procs[pid.Index()].locals, now, pid);
          } else if (const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(node.lhs.target);
                     alv != nullptr && alv->indices.empty() && !alv->slice.has_value() &&
                     std::holds_alternative<ir::ArrayReadExpr>(node.rhs->node) &&
                     std::get<ir::ArrayReadExpr>(node.rhs->node).indices.empty()) {
            const ArrayId dst_aid = ResolveActiveArray(alv->array);
            const ArrayId src_aid =
                ResolveActiveArray(std::get<ir::ArrayReadExpr>(node.rhs->node).array);
            if (dst_aid.IsValid() && src_aid.IsValid() &&
                dst_aid.Index() < design.arrays.size() && src_aid.Index() < design.arrays.size()) {
              const ir::SimArray& dst_arr = design.arrays[dst_aid.Index()];
              const uint32_t n =
                  std::min(dst_arr.total_elems, design.arrays[src_aid.Index()].total_elems);
              std::vector<Logic4> snap;
              snap.reserve(n);
              for (uint32_t i = 0u; i < n; ++i) {
                const std::optional<Logic4> ov =
                    (xprop_overlay_ != nullptr) ? ReadXPropOverlayArr(src_aid, i) : std::nullopt;
                const Logic4 v =
                    ov.has_value()
                        ? *ov
                        : ReadArrayElemWithOverlay(state, src_aid, i)
                              .value_or(Logic4::Zero(dst_arr.elem_width, dst_arr.elem_signed));
                Logic4 val = ResizeForAssign(v, dst_arr.elem_width, dst_arr.elem_signed);
                if (!dst_arr.elem_four_state) {
                  val = val.ToTwoState();
                }
                snap.push_back(std::move(val));
              }
              if (node.non_blocking) {
                uint64_t delay_ticks = 0u;
                if (const ir::IrExpr* idelay = node.IntraDelay(); idelay != nullptr) {
                  const EvalVal dv =
                      EvalExpr(design, state, *idelay, procs[pid.Index()].locals, now, 0);
                  delay_ticks = ScaleDelayToTicks(design, dv, false);
                }
                const bool is_re = pid.IsValid() && pid.Index() < procs.size() &&
                                   procs[pid.Index()].is_reactive;
                auto* arr_q = is_re ? &re_nba_array_queue : &nba_array_queue;
                if (xprop_overlay_ == nullptr && delay_ticks > 0u) {
                  const uint64_t t = (delay_ticks > std::numeric_limits<uint64_t>::max() - now)
                                         ? std::numeric_limits<uint64_t>::max()
                                         : (now + delay_ticks);
                  TimeSlotExtras& ex = time_wheel[t].EnsureExtras();
                  arr_q = is_re ? &ex.delayed_re_nba_arrays : &ex.delayed_nba_arrays;
                }
                for (uint32_t i = 0u; i < n; ++i) {
                  if (xprop_overlay_ != nullptr) {
                    RecordXPropOverlayArrWrite(design, state, dst_aid, i, snap[i], std::nullopt, 0u,
                                               true);
                  } else {
                    arr_q->push_back(NbaArrayWrite{
                        .arr = dst_aid, .linear_idx = i, .value = std::move(snap[i])});
                  }
                }
              } else {
                for (uint32_t i = 0u; i < n; ++i) {
                  CommitArrayWrite(state, dst_aid, i, snap[i]);
                }
              }
            }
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
            const ir::HvlKind lhs_hk = ResolveLvalHvlKind(design, node.lhs);
            if (is_stream_rhs && !rhs.is_string && lhs_hk == ir::HvlKind::kString) {
              rhs.str = detail::UnpackBitsToString(rhs.logic);
              rhs.is_string = true;
            }
            if (is_stream_rhs && lhs_hk != ir::HvlKind::kString &&
                TryAssignStreamToCollection(design, state, node.lhs, rhs.logic,
                                            procs[pid.Index()].locals, now)) {
              // Stream unpacked directly into target queue or dynamic array.
            } else {
              if (is_stream_rhs && lhs_hk != ir::HvlKind::kString &&
                  node.lhs.width > rhs.logic.Width()) {
                rhs.logic =
                    rhs.logic.Resize(node.lhs.width, false).Shl(node.lhs.width - rhs.logic.Width());
              }
              if (node.IntraCycleDelay() != nullptr) {
                ScheduleIntraCycleDrive(design, state, node, rhs.logic, procs[pid.Index()].locals,
                                        now, pid);
              } else if (node.non_blocking) {
                uint64_t nba_delay_ticks = 0u;
                if (const ir::IrExpr* idelay = node.IntraDelay(); idelay != nullptr) {
                  const EvalVal dv =
                      EvalExpr(design, state, *idelay, procs[pid.Index()].locals, now, 0);
                  nba_delay_ticks = ScaleDelayToTicks(design, dv, false);
                }
                const ir::HvlKind rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
                ScheduleNbaLvalue(design, state, node.lhs, rhs.logic, procs[pid.Index()].locals,
                                  now, pid, nba_delay_ticks, rhs_hk);
              } else {
                const ir::HvlKind rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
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
          CheckIfQualifierViolations(design, state, cur_stmt, node, procs[pid.Index()].locals, now);
          const EvalVal c = EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
          if (!c.logic.IsTrue() && !c.logic.IsKnown() &&
              TryExecXPropIf(design, state, pid, cur_stmt, node, c.logic, procs[pid.Index()].locals,
                             now)) {
            return;
          }
          const bool taken = c.logic.IsTrue();
          if (WantsBranchDecisions()) {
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
            owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), cur_stmt,
                                                      taken ? 0u : 1u);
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
            owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), cur_stmt,
                                                      static_cast<uint32_t>(cs.matched_item_idx));
          }
          if (WantsBranchDecisions()) {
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
          const auto n =
              static_cast<int64_t>(cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
          if (n > 0) {
            if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
              owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), cur_stmt, 0u);
            }
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kRepeat, .stmt = cur_stmt, .remaining = n});
          } else if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
            owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), cur_stmt, 1u);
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
            BlockProcess(pid, ProcWaitKind::kInactiveZero);
            if (procs[pid.Index()].is_reactive) {
              re_inactive_queue.push_back(pid);
            } else {
              inactive_queue.push_back(pid);
            }
          } else {
            BlockProcess(pid, ProcWaitKind::kDelay);
            const uint64_t wake_t = (ticks > std::numeric_limits<uint64_t>::max() - now)
                                        ? std::numeric_limits<uint64_t>::max()
                                        : (now + ticks);
            procs[pid.Index()].waiting_delay_time = wake_t;
            time_wheel[wake_t].wake_procs.push_back(pid);
          }
          suspended = true;
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          if (node.body != nullptr) {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
          }
          BlockProcess(pid, ProcWaitKind::kEvent);
          procs[pid.Index()].pending_ambiguous_edge = false;
          procs[pid.Index()].pending_definite_edge = false;
          if (procs[pid.Index()].uses_static_edge_fanout &&
              cur_stmt == procs[pid.Index()].static_event_wait_stmt) {
            for (const ir::Sensitivity& ev : node.events) {
              if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
                  ev.edge == ir::IrEdge::kEdge) {
                procs[pid.Index()].last_clock_sig = ResolveActiveSignal(ev.signal);
                procs[pid.Index()].last_clock_edge = ev.edge;
              }
            }
            procs[pid.Index()].waiting_on_static_event = true;
            suspended = true;
            return;
          }
          if (node.sequence_monitor.has_value()) {
            procs[pid.Index()].waiting_sva_mon = *node.sequence_monitor;
            sva_monitors[*node.sequence_monitor].event_waiters.push_back(pid);
          }
          for (const ir::Sensitivity& ev : node.events) {
            const SignalId ev_sig = ResolveActiveSignal(ev.signal);
            if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
                ev.edge == ir::IrEdge::kEdge) {
              procs[pid.Index()].last_clock_sig = ev_sig;
              procs[pid.Index()].last_clock_edge = ev.edge;
            }
            const bool is_cb = ev.clocking_block_id.has_value();
            const ir::IrExpr* cb_iff = (is_cb && *ev.clocking_block_id < design.clockings.size())
                                           ? design.clockings[*ev.clocking_block_id].iff_expr.get()
                                           : nullptr;
            RegisterDynamicWaiter(pid, ev_sig, ev.edge, ev.iff_expr.get(), cb_iff, is_cb);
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
              const ir::HvlKind rkind = ResolveReceiverHvlKind(design, base, *ofr->obj_expr);
              if (std::holds_alternative<ir::ScopeHandleIrExpr>(ofr->obj_expr->node) ||
                  rkind == ir::HvlKind::kVirtualInterface) {
                if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
                  if (const SignalId sid = LookupScopeSignal(ScopeId(raw_h - 1u), ofr->field_name);
                      sid.IsValid()) {
                    RegisterDynamicWaiter(pid, sid, dev.edge, dev.iff_expr.get());
                  }
                }
              } else if (detail::CanBeClassObjectKind(rkind) && !base.is_string && !base.is_real) {
                if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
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
            } else {
              const EvalVal ev_val =
                  EvalExpr(design, state, *dev.target_expr, procs[pid.Index()].locals, now, 0);
              if (ResolveReceiverHvlKind(design, ev_val, *dev.target_expr) == ir::HvlKind::kEvent) {
                const auto ev_h = static_cast<uint32_t>(ev_val.logic.ToU64().value_or(0));
                if (auto* ev = hvl_heap.GetEvent(ev_h); ev != nullptr) {
                  ev->waiters.push_back(pid);
                }
              }
            }
          }
          suspended = true;
        } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
          const EvalVal c = EvalExpr(design, state, *node.cond, procs[pid.Index()].locals, now, 0);
          if (c.logic.IsTrue()) {
            if (node.body != nullptr) {
              procs[pid.Index()].frames.push_back(
                  ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = node.body.get()});
            }
          } else {
            procs[pid.Index()].frames.push_back(
                ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
            BlockProcess(pid, ProcWaitKind::kCondWait);
            RegisterCondWaiter(design, pid, node.cond.get());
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
                  const uint32_t slot = sub.args[i].local_slot;
                  if (slot < sub.locals.size() && slot < callee_locals.size() &&
                      sub.args[i].dir != ir::ArgDir::kRef &&
                      (sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                       sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
                    if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&node.args[i]->node);
                        ar != nullptr) {
                      const ArrayId ra = ResolveActiveArray(ar->array);
                      if (ra.IsValid() && ra.Index() < design.arrays.size() &&
                          ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
                        callee_locals[slot] = MarshalFixedArrayToContainer(
                            design, state, *ar, sub.locals[slot], procs[pid.Index()].locals, now,
                            0u);
                        continue;
                      }
                    }
                  }
                  const EvalVal av = EvalExpr(design, state, *node.args[i],
                                              procs[pid.Index()].locals, now, 0, sub.args[i].width);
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
                        sub.locals[slot].hvl_kind,
                        ResolveReceiverHvlKind(design, av, *node.args[i]), av.logic,
                        sub.locals[slot].queue_capacity,
                        detail::FixedArrayBoundsOf(sub.locals[slot]), 0u,
                        sub.locals[slot].hvl_elem_four_state);
                  } else {
                    callee_locals[slot] = av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
                  }
                }
              }
              ExecFrame tf;
              tf.kind = ExecFrame::Kind::kTaskCall;
              tf.subprogram_id = node.subprogram_id;
              tf.index = 0;
              TaskCallPayload& tp = tf.EnsurePayload();
              tp.out_lvals = &node.arg_lvals;
              tp.captured_out_targets = CaptureOutTargets(sub, node.arg_lvals, design, state,
                                                          procs[pid.Index()].locals, now, 0);
              tp.ref_bindings =
                  BuildRefBindings(sub, node.arg_lvals, nullptr, procs[pid.Index()].frames.size(),
                                   design, state, now);
              tp.saved_locals = std::move(procs[pid.Index()].locals);
              tp.saved_shared_local_cells = std::move(procs[pid.Index()].shared_local_cells);
              tp.saved_this = procs[pid.Index()].current_this;
              procs[pid.Index()].locals = std::move(callee_locals);
              procs[pid.Index()].shared_local_cells.clear();
              procs[pid.Index()].PushTaskCallFrame(std::move(tf));
              RegisterGcHvlProc(pid);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          while (!procs[pid.Index()].frames.empty() &&
                 procs[pid.Index()].frames.back().kind != ExecFrame::Kind::kTaskCall) {
            procs[pid.Index()].PopFrame();
          }
          if (!procs[pid.Index()].frames.empty() &&
              procs[pid.Index()].frames.back().kind == ExecFrame::Kind::kTaskCall) {
            const ir::SimSubprogram& sub =
                design.subprograms[procs[pid.Index()].frames.back().subprogram_id];
            if (node.value != nullptr && !sub.returns_void &&
                sub.return_slot < procs[pid.Index()].locals.size()) {
              const EvalVal rv = EvalExpr(design, state, *node.value, procs[pid.Index()].locals,
                                          now, 0, sub.return_width);
              if (sub.return_slot < sub.locals.size() &&
                  (sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kDynArray ||
                   sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kQueue ||
                   sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kAssocArray)) {
                const ir::LocalSlotMeta& rm = sub.locals[sub.return_slot];
                procs[pid.Index()].locals[sub.return_slot] = CloneContainerIfNeeded(
                    rm.hvl_kind, ResolveReceiverHvlKind(design, rv, *node.value), rv.logic,
                    rm.queue_capacity, detail::FixedArrayBoundsOf(rm), 0u, rm.hvl_elem_four_state);
              } else if (sub.return_is_real) {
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
            procs[pid.Index()].PopFrame();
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
            procs[pid.Index()].PopFrame();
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
            EmitStdout(FormatDisplay(design, state, node, procs[pid.Index()].locals, now));
            if (node.kind == ir::DisplayKind::kError) {
              ++error_count;
            } else if (node.kind == ir::DisplayKind::kFatal) {
              ++fatal_count;
              RequestSystemFinish();
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
          st = ExecReadMem(design, state, node, procs[pid.Index()].locals, now, work_dir);
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          if (node.is_exit) {
            ExecProgramExit(design, pid);
            suspended = true;
          } else {
            ExecFinishOrStop(design, state, node, cur_stmt->loc, procs[pid.Index()].locals, now);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          if (node != nullptr) {
            ExecImmediateOrDeferredAssert(design, state, pid, cur_stmt, *node, now);
          }
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          const ProcRuntime& cur_pr = procs[pid.Index()];
          std::optional<uint32_t> origin_sub = cur_pr.origin_subprogram_id;
          if (cur_pr.active_task_frame_idx >= 0) {
            origin_sub =
                cur_pr.frames[static_cast<size_t>(cur_pr.active_task_frame_idx)].subprogram_id;
          }
          const ObjectId parent_this = cur_pr.current_this;
          const bool parent_reactive = cur_pr.is_reactive;
          const ScopeId parent_prog = cur_pr.program_scope;
          SpawnForkChildren(node, pid, procs[pid.Index()].locals,
                            procs[pid.Index()].shared_local_cells, origin_sub, parent_this,
                            parent_reactive, parent_prog, suspended);
        } else if constexpr (std::is_same_v<T, ir::WaitForkIrStmt>) {
          bool any_running = false;
          if (const auto& cp = procs[pid.Index()].child_procs; cp != nullptr) {
            for (ProcessId cid : *cp) {
              if (cid.IsValid() && cid.Index() < procs.size() && !procs[cid.Index()].IsTerminal() &&
                  procs[cid.Index()].fork_group_id != 0u) {
                any_running = true;
                break;
              }
            }
          }
          if (any_running) {
            BlockProcess(pid, ProcWaitKind::kFork);
            procs[pid.Index()].waiting_fork_group = 0u;
            procs[pid.Index()].wait_any_mode = false;
            suspended = true;
          }
        } else if constexpr (std::is_same_v<T, ir::DisableForkIrStmt>) {
          DisableDescendants(pid);
        } else if constexpr (std::is_same_v<T, ir::DisableBlockIrStmt>) {
          DisableNamedBlock(design, pid, node.target_block);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
          if (node != nullptr) {
            const EvalVal src_v =
                EvalExpr(design, state, *node->src, procs[pid.Index()].locals, now, 0);
            const bool ok = PerformCheckedCast(
                design, state, node->dest, src_v.logic,
                src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt,
                procs[pid.Index()].locals, now, pid);
            if (!ok && !node->silent_on_fail) {
              runtime_error = Error::Make(ErrorCode::kRuntime,
                                          "$cast failed: incompatible runtime type or enum value",
                                          cur_stmt->loc);
              st = std::unexpected(*runtime_error);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
          ExecFileIoStmt(design, state, node, procs[pid.Index()].locals, now, pid);
        } else if constexpr (std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
          ExecTimeSysTask(design, state, node, procs[pid.Index()].locals, now);
        } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
          ExecDumpControlStmt(design, state, node, procs[pid.Index()].locals, now);
        } else if constexpr (std::is_same_v<T, ir::HdlXmrOpIrStmt>) {
          ExecHdlXmrOpStmt(design, state, node, procs[pid.Index()].locals, now, pid);
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          uint32_t h = 0u;
          if (node.event_sig.IsValid()) {
            h = static_cast<uint32_t>(ReadEffectiveSignal(state, node.event_sig)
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
              const uint64_t target_t = (ticks > std::numeric_limits<uint64_t>::max() - now)
                                            ? std::numeric_limits<uint64_t>::max()
                                            : (now + ticks);
              time_wheel[target_t].EnsureExtras().delayed_event_triggers.emplace_back(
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
            h = static_cast<uint32_t>(ReadEffectiveSignal(state, node.event_sig)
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
            BlockProcess(pid, ProcWaitKind::kEvent);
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
                .stmt = cur_stmt,
                .remaining = n,
                .cycle_clk = clk_sig,
                .cycle_edge = clk_edge,
            });
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
          if (node != nullptr) {
            st = ExecHvlMethodStmt(design, state, pid, cur_stmt, *node, now, suspended);
          }
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
          if (node.expr != nullptr) {
            (void)EvalRandomizeExpr(design, state, *node.expr, procs[pid.Index()].locals, now, 0);
          }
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
  return st;
}

}  // namespace svpp::sim
