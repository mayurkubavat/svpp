/// @file kernel_hvl_stmt.cpp
/// @brief Procedural HVL method statement execution (events, semaphores, mailboxes, classes,
/// covergroups).

#include <algorithm>
#include <bit>
#include <cstddef>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Status Kernel::Impl::ExecHvlMethodStmt(const ir::SimDesign& design, StateBuffer& state,
                                       ProcessId pid, const ir::IrStmt* cur_stmt,
                                       const ir::HvlMethodCallIrStmt& node, uint64_t now,
                                       bool& suspended) {
  const EvalVal recv =
      IsConstRefExpr(node.receiver.get())
          ? EvalExpr(design, state, *node.receiver, procs[pid.Index()].locals, now, 0)
          : EvalHvlStmtReceiver(design, state, node, procs[pid.Index()].locals, now, 0);
  const ir::HvlKind rkind = ResolveReceiverHvlKind(design, recv, *node.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  if (rkind == ir::HvlKind::kCovergroup) {
    const auto* cg_slot = hvl_heap.GetCovergroup(h);
    if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
      if (node.method == "sample") {
        SampleCovergroupInstance(design, state, h, node.args, procs[pid.Index()].locals, now, 0);
      } else if (node.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
      } else if (node.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
      } else if (node.method == "set_inst_name" && !node.args.empty()) {
        const EvalVal nv =
            EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
        if (auto st = owner_kernel_->coverage_->SetInstName(cg_slot->collector_handle, nv.str);
            !st.has_value()) {
          runtime_error = std::move(st).error();
        }
      }
    }
    return OkStatus();
  }

  if (rkind == ir::HvlKind::kProcess) {
    if (h > 0u && (h - 1u) < procs.size()) {
      const ProcessId target_pid(h - 1u);
      if (node.method == "kill") {
        KillProcess(target_pid);
        if (target_pid == pid) {
          suspended = true;
        }
      } else if (node.method == "suspend") {
        SuspendProcess(target_pid, target_pid == pid);
        if (target_pid == pid && !procs[target_pid.Index()].IsTerminal()) {
          suspended = true;
        }
      } else if (node.method == "resume") {
        ResumeProcess(target_pid);
      } else if (node.method == "await") {
        if (!procs[target_pid.Index()].IsTerminal() && target_pid != pid) {
          auto& aw = procs[target_pid.Index()].await_waiters;
          if (std::ranges::find(aw, pid) == aw.end()) {
            aw.push_back(pid);
          }
          procs[pid.Index()].await_target = target_pid;
          BlockProcess(pid, ProcWaitKind::kAwait);
          suspended = true;
        }
      } else if (node.method == "srandom" && !node.args.empty()) {
        const EvalVal sv =
            EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
        const auto seed =
            static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
        ProcessSrandom(target_pid, seed);
      } else if (node.method == "set_randstate" && !node.args.empty()) {
        const EvalVal sv =
            EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
        ProcessSetRandstate(target_pid, sv.str);
      }
    }
    return OkStatus();
  }

  if (rkind == ir::HvlKind::kSemaphore) {
    auto* sem = hvl_heap.GetSemaphore(h);
    if (sem != nullptr) {
      int64_t n = 1;
      if (!node.args.empty()) {
        const EvalVal nv =
            EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
        n = static_cast<int64_t>(nv.logic.Resize(64, nv.logic.IsSigned()).ToU64().value_or(1));
      }
      if (node.method == "get") {
        while (!sem->waiters.empty() &&
               (!sem->waiters.front().proc.IsValid() ||
                sem->waiters.front().proc.Index() >= procs.size() ||
                !procs[sem->waiters.front().proc.Index()].IsBlockedOn(ProcWaitKind::kSemaphore))) {
          sem->waiters.pop_front();
        }
        if (sem->keys >= n && sem->waiters.empty()) {
          sem->keys -= n;
        } else {
          const bool already_queued = std::ranges::any_of(
              sem->waiters, [pid](const SemaphoreSlot::Waiter& w) { return w.proc == pid; });
          if (!already_queued) {
            sem->waiters.push_back(SemaphoreSlot::Waiter{.proc = pid, .requested = n});
          }
          BlockProcess(pid, ProcWaitKind::kSemaphore);
          suspended = true;
        }
      } else if (node.method == "try_get") {
        if (sem->keys >= n) {
          sem->keys -= n;
        }
      } else if (node.method == "put") {
        sem->keys += n;
        DrainSemaphoreWaiters(*sem);
      }
    }
    return OkStatus();
  }

  if (rkind == ir::HvlKind::kMailbox) {
    auto* mb = hvl_heap.GetMailbox(h);
    if (mb != nullptr) {
      if ((node.method == "put" || node.method == "try_put") && !node.args.empty()) {
        if (mb->bound == 0u || mb->queue.size() < mb->bound) {
          const EvalVal item =
              EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
          HvlValue hv =
              item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
          if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv), cur_stmt->loc)) {
            return std::unexpected(
                runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "heap limit")));
          }
          mb->queue.push_back(std::move(hv));
          WakeNextMailboxGetter(*mb);
        } else if (node.method == "put") {
          if (std::ranges::find(mb->put_waiters, pid) == mb->put_waiters.end()) {
            mb->put_waiters.push_back(pid);
          }
          procs[pid.Index()].frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
          BlockProcess(pid, ProcWaitKind::kMailbox);
          suspended = true;
        }
      } else if ((node.method == "get" || node.method == "peek") && !node.arg_lvals.empty()) {
        if (!mb->queue.empty()) {
          const HvlValue val = mb->queue.front();
          if (node.method == "get") {
            hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(val));
            mb->queue.pop_front();
            WakeNextMailboxPutter(*mb);
          } else {
            // `peek()` leaves the item in place; chain wakeup to next FIFO waiter.
            WakeNextMailboxGetter(*mb);
          }
          if (const std::optional<ir::IrLvalue>& dst = node.arg_lvals[0]; dst.has_value()) {
            CommitBlockingLvalue(
                design, state, *dst, val.bits, procs[pid.Index()].locals, now, pid,
                val.is_string ? std::optional<std::string_view>(val.str) : std::nullopt);
          }
        } else {
          if (std::ranges::find(mb->get_waiters, pid) == mb->get_waiters.end()) {
            mb->get_waiters.push_back(pid);
          }
          procs[pid.Index()].frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
          BlockProcess(pid, ProcWaitKind::kMailbox);
          suspended = true;
        }
      }
    }
    return OkStatus();
  }

  if (recv.is_string || rkind == ir::HvlKind::kString) {
    if (ExecStringBuiltinStmt(design, state, recv, node, procs[pid.Index()].locals, now, pid, 0)) {
      return OkStatus();
    }
  }

  if (rkind == ir::HvlKind::kQueue) {
    if (IsConstRefExpr(node.receiver.get())) {
      return OkStatus();
    }
    return ExecQueueBuiltinStmt(design, state, h, node, procs[pid.Index()].locals, now,
                                cur_stmt->loc, 0);
  }

  if (rkind == ir::HvlKind::kDynArray) {
    if (node.method == "delete" && !IsConstRefExpr(node.receiver.get())) {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (const HvlValue& e : da->elems) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(e));
        }
        da->elems.clear();
      }
    }
    return OkStatus();
  }

  if (rkind == ir::HvlKind::kAssocArray) {
    if (node.method == "delete" && IsConstRefExpr(node.receiver.get())) {
      return OkStatus();
    }
    ExecAssocArrayBuiltinStmt(design, state, h, node, procs[pid.Index()].locals, now, pid, 0);
    return OkStatus();
  }

  std::optional<uint32_t> target_sub_id;
  ObjectId target_this = ObjectId::Invalid();

  // IEEE 1800-2023 §25.9 / §13.3: Virtual interface task / void-function call (`vif.task(...)`).
  // Check before `hvl_heap.GetObject` so scope handles cannot collide with HVL object IDs.
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(node.receiver->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (h > 0u && (h - 1u) < design.scopes.size()) {
      const ir::SimScope& sc = design.scopes[h - 1u];
      if (const auto mit = sc.subprograms.find(node.method); mit != sc.subprograms.end()) {
        target_sub_id = mit->second;
      }
    }
  } else if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
    if (TryExecObjectRngMethodStmt(design, state, ObjectId(h), node, procs[pid.Index()].locals, now,
                                   0)) {
      return OkStatus();
    }
    // OOP class virtual task / void-method call!
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
      target_sub_id = mit->second;
      target_this = ObjectId(h);
    }
  } else if (rkind == ir::HvlKind::kClassObject && h == 0u) {
    ReportNullHandleDeref("calling method", node.method, cur_stmt->loc);
    return std::unexpected(runtime_error.value_or(
        Error::Make(ErrorCode::kRuntime, "null class handle dereference", cur_stmt->loc)));
  }

  if (target_sub_id.has_value() && *target_sub_id < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[*target_sub_id];
    if (!CheckRecursionDepth(sub.full_path, cur_stmt->loc)) {
      return std::unexpected(
          runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "recursion limit")));
    }
    std::vector<Logic4> callee_locals;
    callee_locals.reserve(sub.locals.size());
    for (const ir::LocalSlotMeta& m : sub.locals) {
      callee_locals.push_back(AllocInitialLocalValue(m));
    }
    for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
      if (NeedsArgumentValue(sub.args[i].dir, *node.args[i])) {
        const bool is_def = (i < 64u) && ((node.default_arg_mask & (uint64_t{1} << i)) != 0u);
        const ObjectId saved_this = current_this_;
        const ObjectId saved_proc_this = procs[pid.Index()].current_this;
        if (is_def && target_this.IsValid()) {
          current_this_ = target_this;
          procs[pid.Index()].current_this = target_this;
        }
        const EvalVal av = EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0,
                                    sub.args[i].width);
        current_this_ = saved_this;
        procs[pid.Index()].current_this = saved_proc_this;
        const uint32_t slot = sub.args[i].local_slot;
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          callee_locals[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
        } else if (slot < sub.locals.size() && sub.args[i].dir != ir::ArgDir::kRef &&
                   (sub.locals[slot].hvl_kind == ir::HvlKind::kAssocArray ||
                    sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                    sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
          callee_locals[slot] = CloneContainerIfNeeded(
              sub.locals[slot].hvl_kind, ResolveReceiverHvlKind(design, av, *node.args[i]),
              av.logic, sub.locals[slot].queue_capacity,
              detail::FixedArrayBoundsOf(sub.locals[slot]));
        } else if (sub.args[i].is_real) {
          const double rv = EvalValAsDouble(av);
          callee_locals[slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false);
        } else {
          callee_locals[slot] = av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
        }
      }
    }
    ExecFrame tf;
    tf.kind = ExecFrame::Kind::kTaskCall;
    tf.subprogram_id = *target_sub_id;
    tf.index = 0;
    TaskCallPayload& tp = tf.EnsurePayload();
    tp.out_lvals = &node.arg_lvals;
    tp.captured_out_targets =
        CaptureOutTargets(sub, node.arg_lvals, design, state, procs[pid.Index()].locals, now, 0);
    tp.ref_bindings = BuildRefBindings(sub, node.arg_lvals, nullptr,
                                       procs[pid.Index()].frames.size(), design, state, now);
    tp.saved_locals = std::move(procs[pid.Index()].locals);
    tp.saved_shared_local_cells = std::move(procs[pid.Index()].shared_local_cells);
    tp.saved_this = procs[pid.Index()].current_this;
    procs[pid.Index()].locals = std::move(callee_locals);
    procs[pid.Index()].shared_local_cells.clear();
    procs[pid.Index()].current_this = target_this;
    procs[pid.Index()].PushTaskCallFrame(std::move(tf));
    RegisterGcHvlProc(pid);
  }
  return OkStatus();
}

ir::FuncCallIrExpr Kernel::Impl::BuildEvaluatedMethodCall(
    const ir::SimDesign& design, const StateBuffer& state, uint32_t target_sub_id,
    ObjectId target_this, const std::vector<ir::IrExprPtr>& args, uint64_t default_arg_mask,
    const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth) {
  const ir::SimSubprogram& sub = design.subprograms[target_sub_id];
  ir::FuncCallIrExpr call;
  call.subprogram_id = target_sub_id;
  call.args.reserve(args.size());
  for (size_t i = 0; i < args.size(); ++i) {
    const ir::IrExprPtr& a = args[i];
    if (i < sub.args.size() && !NeedsArgumentValue(sub.args[i].dir, *a)) {
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(sub.args[i].width, sub.args[i].is_signed)},
          .loc = a->loc,
      }));
      continue;
    }
    const bool is_def = (i < 64u) && ((default_arg_mask & (uint64_t{1} << i)) != 0u);
    const ObjectId saved_this = current_this_;
    if (is_def && target_this.IsValid()) {
      current_this_ = target_this;
    }
    const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
    current_this_ = saved_this;
    if (ShouldHaltExecution()) {
      break;
    }
    call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = av.is_string
                    ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                    : ir::IrExprVariant(ir::ConstExpr{.value = av.logic, .is_real = av.is_real}),
        .loc = a->loc,
    }));
  }
  return call;
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::TryCallUpfDpiBridge(
    const ir::SimDesign& design, const ir::SimSubprogram& sub,
    const std::vector<DpiArgVal>& dpi_args, uint64_t now) {
  if (owner_kernel_ == nullptr || owner_kernel_->lp_ == nullptr ||
      !sub.dpi_c_name.starts_with("sclp_dpi_")) {
    return std::nullopt;
  }
  PowerIntentEngine& lp = *owner_kernel_->lp_;
  const std::string_view arg0 =
      !dpi_args.empty() ? std::string_view(dpi_args[0].str) : std::string_view{};
  const double arg1_real = (dpi_args.size() >= 2u) ? dpi_args[1].real_val : 1.0;
  const std::string_view arg1_str =
      (dpi_args.size() >= 2u) ? std::string_view(dpi_args[1].str) : std::string_view{};
  const std::string_view arg2_str =
      (dpi_args.size() >= 3u) ? std::string_view(dpi_args[2].str) : std::string_view{};

  auto apply_immediate_lp = [&]() {
    if (mut_state_for_calls_ == nullptr) {
      return;
    }
    std::vector<SignalId> changed;
    if (auto st = lp.OnPostDelta(now, current_delta, *mut_state_for_calls_, changed);
        !st.has_value()) {
      runtime_error = st.error();
      return;
    }
    auto pevs = lp.DrainPendingEvents();
    for (auto& ev : pevs) {
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnPowerDomainEvent(ev);
      }
      power_events.push_back(std::move(ev));
    }
    auto psts = lp.DrainPendingPstTransitions();
    for (auto& tr : psts) {
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnPstTransitionEvent(tr);
      }
      pst_transitions.push_back(std::move(tr));
    }
    for (SignalId sig : changed) {
      if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
        continue;
      }
      if (const auto cur = mut_state_for_calls_->ReadEffective(sig); cur.has_value()) {
        const Logic4 prev =
            (sig.Index() < lp_prev_state.size()) ? lp_prev_state[sig.Index()] : *cur;
        OnSignalChanged(sig, prev, *cur, ProcessId::Invalid());
      }
    }
  };

  if (sub.dpi_c_name == "sclp_dpi_supply_on") {
    const bool ok = lp.SupplyOn(arg0, arg1_real);
    apply_immediate_lp();
    return EvalVal{.is_string = false, .logic = Bool1(ok)};
  }
  if (sub.dpi_c_name == "sclp_dpi_supply_off") {
    const bool ok = lp.SupplyOff(arg0);
    apply_immediate_lp();
    return EvalVal{.is_string = false, .logic = Bool1(ok)};
  }
  if (sub.dpi_c_name == "sclp_dpi_supply_partial_on") {
    const bool ok = lp.SupplyPartialOn(arg0, arg1_real);
    apply_immediate_lp();
    return EvalVal{.is_string = false, .logic = Bool1(ok)};
  }
  if (sub.dpi_c_name == "sclp_dpi_supply_undetermined") {
    const bool ok = lp.SupplyUndetermined(arg0);
    apply_immediate_lp();
    return EvalVal{.is_string = false, .logic = Bool1(ok)};
  }
  if (sub.dpi_c_name == "sclp_dpi_supply_exists") {
    return EvalVal{.is_string = false, .logic = Bool1(lp.SupplyExists(arg0))};
  }
  if (sub.dpi_c_name == "sclp_dpi_get_supply_state") {
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, lp.GetSupplyState(arg0), true)};
  }
  if (sub.dpi_c_name == "sclp_dpi_get_supply_voltage") {
    const double v = lp.GetSupplyVoltage(arg0);
    return EvalVal{.is_string = false,
                   .is_real = true,
                   .real_val = v,
                   .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(v), false)};
  }
  if (sub.dpi_c_name == "sclp_dpi_get_domain_simstate") {
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromI64(32, lp.GetDomainSimstateInt(arg0), true)};
  }
  if (sub.dpi_c_name == "sclp_dpi_bind_checker") {
    const bool ok = lp.BindRuntimeChecker(arg0, arg1_str, arg2_str);
    return EvalVal{.is_string = false, .logic = Bool1(ok)};
  }
  return std::nullopt;
}

}  // namespace svpp::sim
