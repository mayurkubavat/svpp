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
    uint32_t qh = h;
    if (qh == 0u && node.receiver != nullptr &&
        (node.method == "push_back" || node.method == "push_front" || node.method == "insert")) {
      if (std::holds_alternative<ir::SliceIrExpr>(node.receiver->node) ||
          std::holds_alternative<ir::TernaryIrExpr>(node.receiver->node)) {
        qh = EnsureStructQueueHandle(design, state, node, procs[pid.Index()].locals, now, pid);
      }
      if (qh == 0u) {
        qh = EnsureWritableContainerForStmt(design, state, node, rkind, procs[pid.Index()].locals,
                                            now, pid);
      }
    }
    return ExecQueueBuiltinStmt(design, state, qh, node, procs[pid.Index()].locals, now,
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
  } else if (detail::CanBeClassObjectKind(rkind) && !recv.is_string && !recv.is_real) {
    if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
      if (TryExecObjectRngMethodStmt(design, state, ObjectId(h), node, procs[pid.Index()].locals,
                                     now, 0)) {
        return OkStatus();
      }
      // OOP class task / void-method call (static if non-virtual per IEEE §8.20, else dynamic).
      if (node.static_subprogram_id.has_value()) {
        target_sub_id = *node.static_subprogram_id;
        target_this = ObjectId(h);
      } else {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
          target_sub_id = mit->second;
          target_this = ObjectId(h);
        }
      }
    } else if (rkind == ir::HvlKind::kClassObject && h == 0u) {
      ReportNullHandleDeref("calling method", node.method, cur_stmt->loc);
      return std::unexpected(runtime_error.value_or(
          Error::Make(ErrorCode::kRuntime, "null class handle dereference", cur_stmt->loc)));
    }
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
        const uint32_t slot = sub.args[i].local_slot;
        if (slot < sub.locals.size() && slot < callee_locals.size() &&
            sub.args[i].dir != ir::ArgDir::kRef &&
            (sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
             sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
          if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&node.args[i]->node); ar != nullptr) {
            const ArrayId ra = ResolveActiveArray(ar->array);
            if (ra.IsValid() && ra.Index() < design.arrays.size() &&
                ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
              callee_locals[slot] = MarshalFixedArrayToContainer(
                  design, state, *ar, sub.locals[slot], procs[pid.Index()].locals, now, 0u);
              current_this_ = saved_this;
              procs[pid.Index()].current_this = saved_proc_this;
              continue;
            }
          }
        }
        const EvalVal av = EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0,
                                    sub.args[i].width);
        const ir::HvlKind arg_hk = ResolveReceiverHvlKind(design, av, *node.args[i]);
        current_this_ = saved_this;
        procs[pid.Index()].current_this = saved_proc_this;
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          callee_locals[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
        } else if (slot < sub.locals.size() && sub.args[i].dir != ir::ArgDir::kRef &&
                   (sub.locals[slot].hvl_kind == ir::HvlKind::kAssocArray ||
                    sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                    sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
          callee_locals[slot] = CloneContainerIfNeeded(
              sub.locals[slot].hvl_kind, arg_hk, av.logic, sub.locals[slot].queue_capacity,
              detail::FixedArrayBoundsOf(sub.locals[slot]), 0u,
              sub.locals[slot].hvl_elem_four_state);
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

Logic4 Kernel::Impl::CloneEmbeddedStructContainers(const Logic4& bits,
                                                   const std::vector<uint32_t>& offsets,
                                                   const std::vector<ir::HvlKind>& kinds,
                                                   uint32_t depth) {
  if (depth >= 32u || offsets.empty() || kinds.empty()) {
    return bits;
  }
  // Snapshot vectors before allocating containers: `offsets`/`kinds` may alias a heap slot
  // inside `hvl_heap` whose backing storage reallocates during `CloneContainerIfNeeded`.
  const std::vector<uint32_t> offs_snap = offsets;
  const std::vector<ir::HvlKind> kinds_snap = kinds;
  Logic4 out = bits;
  const size_t n = std::min(offs_snap.size(), kinds_snap.size());
  for (size_t i = 0; i < n; ++i) {
    const ir::HvlKind k = kinds_snap[i];
    if (k != ir::HvlKind::kQueue && k != ir::HvlKind::kDynArray && k != ir::HvlKind::kAssocArray) {
      continue;
    }
    if (static_cast<uint64_t>(offs_snap[i]) + 64u > static_cast<uint64_t>(out.Width())) {
      continue;
    }
    const Logic4 hbits = ExtractSlice(out, static_cast<int64_t>(offs_snap[i]), 64u, false);
    const Logic4 cloned = CloneContainerIfNeeded(k, k, hbits, 0u, std::nullopt, depth + 1u);
    out = ApplySliceWrite(out, cloned, static_cast<int64_t>(offs_snap[i]), 64u);
  }
  return out;
}

Logic4 Kernel::Impl::CloneContainerIfNeeded(
    ir::HvlKind dst_hk, ir::HvlKind src_hk, const Logic4& rhs, uint32_t capacity,
    std::optional<std::pair<int64_t, bool>> dst_fixed_bounds, uint32_t depth,
    std::optional<bool> dst_elem_four_state) {
  if (depth >= 32u || (dst_hk != ir::HvlKind::kAssocArray && dst_hk != ir::HvlKind::kQueue &&
                       dst_hk != ir::HvlKind::kDynArray)) {
    return rhs;
  }
  const auto src_h = static_cast<uint32_t>(rhs.ToU64().value_or(0));
  if (src_h == 0u) {
    return rhs;
  }
  const auto is_container = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray || k == ir::HvlKind::kAssocArray;
  };
  const auto clone_elem = [&](const HvlValue& ev, ir::HvlKind ek, uint32_t emax,
                              const std::vector<uint32_t>& eoffs,
                              const std::vector<ir::HvlKind>& ekinds) -> HvlValue {
    if (ev.is_string) {
      return ev;
    }
    if (is_container(ek)) {
      return HvlValue::FromLogic(
          CloneContainerIfNeeded(ek, ek, ev.bits, emax, std::nullopt, depth + 1u));
    }
    if (!ekinds.empty() && !eoffs.empty()) {
      return HvlValue::FromLogic(CloneEmbeddedStructContainers(ev.bits, eoffs, ekinds, depth + 1u));
    }
    return ev;
  };
  const ir::HvlKind eff_src = is_container(src_hk) ? src_hk : dst_hk;
  if (dst_hk == ir::HvlKind::kAssocArray) {
    const auto* src = hvl_heap.GetAssocArray(src_h);
    if (src == nullptr) {
      return rhs;
    }
    const auto snap = *src;
    const bool e4s = dst_elem_four_state.value_or(snap.elem_four_state);
    auto clone_assoc_val = [&](const HvlValue& v) -> HvlValue {
      if (snap.elem_fixed_size > 0u) {
        return HvlValue::FromLogic(CloneContainerIfNeeded(
            ir::HvlKind::kDynArray, ir::HvlKind::kDynArray, v.bits, 0u, std::nullopt, depth + 1u,
            e4s));
      }
      return clone_elem(v, snap.elem_kind, snap.elem_max_bound, snap.elem_handle_offsets,
                        snap.elem_handle_kinds);
    };
    std::map<int64_t, HvlValue> new_int;
    for (const auto& [k, v] : snap.int_map) {
      new_int.emplace(k, clone_assoc_val(v));
    }
    std::map<std::string, HvlValue> new_str;
    for (const auto& [k, v] : snap.str_map) {
      new_str.emplace(k, clone_assoc_val(v));
    }
    std::optional<HvlValue> new_def;
    if (snap.default_value.has_value()) {
      new_def = clone_assoc_val(*snap.default_value);
    }
    const uint32_t dst_h = hvl_heap.AllocAssocArray(
        snap.elem_width, snap.elem_signed, snap.key_is_string, snap.elem_is_handle,
        snap.key_is_handle, snap.elem_handle_offsets, snap.elem_string, snap.elem_max_bound,
        snap.elem_kind, snap.elem_handle_kinds, snap.key_width, snap.key_signed, e4s,
        snap.elem_default_val, snap.elem_fixed_size, snap.elem_fixed_lo,
        snap.elem_fixed_descending, snap.elem_fixed_is_handle);
    if (auto* dst = hvl_heap.GetAssocArray(dst_h); dst != nullptr) {
      dst->int_map = std::move(new_int);
      dst->str_map = std::move(new_str);
      dst->default_value = std::move(new_def);
    }
    return Logic4::FromU64(64u, dst_h, false);
  }
  if (dst_hk == ir::HvlKind::kQueue) {
    const auto clone_seq = [&](const auto* src) {
      const uint32_t ew = src->elem_width;
      const bool es = src->elem_signed;
      const bool e4s = dst_elem_four_state.value_or(src->elem_four_state);
      const bool estr = src->elem_string;
      const bool eh = src->elem_is_handle;
      const uint32_t emax = src->elem_max_bound;
      const ir::HvlKind ek = src->elem_kind;
      const auto eoffs = src->elem_handle_offsets;
      const auto ekinds = src->elem_handle_kinds;
      const size_t orig_sz = src->elems.size();
      const size_t count = capacity ? std::min<size_t>(capacity, orig_sz) : orig_sz;
      std::vector<HvlValue> copied;
      copied.reserve(count);
      for (size_t i = 0; i < count; ++i) {
        copied.push_back(src->elems[i]);
      }
      for (HvlValue& ev : copied) {
        ev = clone_elem(ev, ek, emax, eoffs, ekinds);
      }
      const uint32_t dst_h =
          hvl_heap.AllocQueue(ew, es, estr, capacity, eh, eoffs, emax, ek, ekinds, e4s);
      auto* dst = hvl_heap.GetQueue(dst_h);
      if (dst == nullptr) {
        ReportHeapLimitIfExceeded();
        return Logic4::Zero(64, false);
      }
      for (HvlValue& ev : copied) {
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(ev))) {
          return Logic4::Zero(64, false);
        }
        dst->elems.push_back(std::move(ev));
      }
      if (count != orig_sz) {
        EmitStdout(
            "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      }
      return Logic4::FromU64(64u, dst_h, false);
    };
    if (eff_src == ir::HvlKind::kDynArray) {
      if (const auto* src = hvl_heap.GetDynArray(src_h)) {
        return clone_seq(src);
      }
    } else if (const auto* src = hvl_heap.GetQueue(src_h)) {
      return clone_seq(src);
    }
    return rhs;
  }
  const auto clone_da = [&](const auto* src, int64_t dst_lo, bool dst_desc) {
    const uint32_t ew = src->elem_width;
    const bool es = src->elem_signed;
    const bool e4s = dst_elem_four_state.value_or(src->elem_four_state);
    const bool estr = src->elem_string;
    const bool eh = src->elem_is_handle;
    const uint32_t emax = src->elem_max_bound;
    const ir::HvlKind ek = src->elem_kind;
    const auto eoffs = src->elem_handle_offsets;
    const auto ekinds = src->elem_handle_kinds;
    std::vector<HvlValue> copied(src->elems.begin(), src->elems.end());
    for (HvlValue& ev : copied) {
      ev = clone_elem(ev, ek, emax, eoffs, ekinds);
    }
    const uint32_t dst_h = hvl_heap.AllocDynArray(ew, es, estr, 0u, e4s, dst_lo, dst_desc, eh,
                                                  eoffs, emax, ek, ekinds);
    if (auto* dst = hvl_heap.GetDynArray(dst_h); dst != nullptr) {
      dst->elems = std::move(copied);
    }
    return Logic4::FromU64(64u, dst_h, false);
  };
  if (eff_src == ir::HvlKind::kQueue) {
    if (const auto* src = hvl_heap.GetQueue(src_h)) {
      return clone_da(src, dst_fixed_bounds ? dst_fixed_bounds->first : 0,
                      dst_fixed_bounds ? dst_fixed_bounds->second : false);
    }
  } else if (const auto* src = hvl_heap.GetDynArray(src_h)) {
    return clone_da(src, dst_fixed_bounds ? dst_fixed_bounds->first : src->index_lo,
                    dst_fixed_bounds ? dst_fixed_bounds->second : src->index_descending);
  }
  return rhs;
}

uint32_t Kernel::Impl::EnsureStructQueueHandle(const ir::SimDesign& design, StateBuffer& state,
                                               const ir::HvlMethodCallIrStmt& node,
                                               std::vector<Logic4>& locals, uint64_t now,
                                               ProcessId driver) {
  if (node.receiver == nullptr) {
    return 0u;
  }
  const size_t val_i = (node.method == "insert") ? 1u : 0u;
  uint32_t ew = 32u;
  bool esg = true;
  bool estr = false;
  bool eh = false;
  ir::HvlKind ek = ir::HvlKind::kNone;
  if (val_i < node.args.size() && node.args[val_i] != nullptr) {
    const ir::IrExpr& arg = *node.args[val_i];
    const ExprTypeInfo ti = InferExprTypeInfo(design, arg, locals);
    const ir::HvlKind ak = InferReceiverHvlKind(design, arg);
    estr = (ak == ir::HvlKind::kString) || std::holds_alternative<ir::StringConstExpr>(arg.node);
    eh = (ak != ir::HvlKind::kNone && !estr);
    if (ak == ir::HvlKind::kQueue || ak == ir::HvlKind::kDynArray ||
        ak == ir::HvlKind::kAssocArray) {
      ek = ak;
    }
    if (ti.width > 0u) {
      ew = ti.width;
      esg = ti.is_signed;
    }
  }
  const uint32_t qh = hvl_heap.AllocQueue(ew, esg, estr, 0u, eh, {}, 0u, ek);
  if (qh == 0u) {
    ReportHeapLimitIfExceeded();
    return 0u;
  }
  if (!TryWriteBackSliceHandle(design, state, *node.receiver, qh, locals, now, driver)) {
    return 0u;
  }
  return qh;
}

HvlValue Kernel::Impl::PrepareContainerElemWrite(ir::HvlKind elem_kind, uint32_t elem_max_bound,
                                                 const std::vector<uint32_t>& offs,
                                                 const std::vector<ir::HvlKind>& kinds,
                                                 ir::HvlKind rhs_hk, const Logic4& rhs,
                                                 uint32_t elem_w, bool elem_sg,
                                                 bool resize_scalar) {
  if (elem_kind == ir::HvlKind::kQueue || elem_kind == ir::HvlKind::kDynArray ||
      elem_kind == ir::HvlKind::kAssocArray) {
    return HvlValue::FromLogic(CloneContainerIfNeeded(elem_kind, rhs_hk, rhs, elem_max_bound));
  }
  const Logic4 base = resize_scalar ? ResizeForAssign(rhs, elem_w, elem_sg) : rhs;
  if (!kinds.empty() && !offs.empty()) {
    return HvlValue::FromLogic(CloneEmbeddedStructContainers(base, offs, kinds));
  }
  return HvlValue::FromLogic(base);
}

void Kernel::Impl::CommitHvlContainerIndexWrite(
    ir::HvlKind target_kind, uint32_t h, const EvalVal& kv, const Logic4& rhs,
    const Logic4& slice_rhs, std::optional<std::string_view> rhs_str, ir::HvlKind rhs_hvl_kind,
    std::optional<int64_t> slice_lsb, uint32_t slice_width,
    std::pair<int64_t, int64_t> slice_clip) {
  HvlValue hv = (rhs_str.has_value() && !slice_lsb.has_value())
                    ? HvlValue::FromString(std::string(*rhs_str))
                    : HvlValue::FromLogic(rhs);
  if (target_kind == ir::HvlKind::kQueue) {
    if (auto* q = hvl_heap.GetQueue(h)) {
      const auto pos = kv.logic.ToU64();
      if (!pos || *pos > q->elems.size()) {
        EmitStdout("Warning: invalid queue write index\n");
      } else if (*pos < q->elems.size()) {
        if (slice_lsb.has_value()) {
          const Logic4 cur = q->elems[*pos].bits.Resize(q->elem_width, q->elem_signed);
          q->elems[*pos] = HvlValue::FromLogic(ApplySliceWrite(
              cur, slice_rhs, *slice_lsb, slice_width, slice_clip.first, slice_clip.second));
          return;
        }
        if (!hv.is_string) {
          hv = PrepareContainerElemWrite(q->elem_kind, q->elem_max_bound, q->elem_handle_offsets,
                                         q->elem_handle_kinds, rhs_hvl_kind, rhs, q->elem_width,
                                         q->elem_signed, true);
          q = hvl_heap.GetQueue(h);
          if (q == nullptr || *pos >= q->elems.size())
            return;
        }
        const auto old_size = HvlHeap::EstimateValueBytes(q->elems[*pos]);
        const auto new_size = HvlHeap::EstimateValueBytes(hv);
        if (new_size > old_size && !CheckHeapBudget(new_size - old_size))
          return;
        if (old_size > new_size)
          hvl_heap.ReleaseBytes(old_size - new_size);
        q->elems[*pos] = std::move(hv);
      } else if (q->max_bound && *pos >= q->max_bound) {
        EmitStdout(
            "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      } else if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
        if (!hv.is_string) {
          hv = PrepareContainerElemWrite(q->elem_kind, q->elem_max_bound, q->elem_handle_offsets,
                                         q->elem_handle_kinds, rhs_hvl_kind, rhs, q->elem_width,
                                         q->elem_signed, true);
          q = hvl_heap.GetQueue(h);
          if (q == nullptr)
            return;
        }
        q->elems.push_back(std::move(hv));
      }
    }
  } else if (target_kind == ir::HvlKind::kDynArray || target_kind == ir::HvlKind::kFixedArrayRef) {
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      if (!kv.logic.IsKnown())
        return;
      const auto raw_idx =
          static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
        if (slice_lsb.has_value()) {
          const Logic4 cur = da->elems[*pos].bits.Resize(da->elem_width, da->elem_signed);
          da->elems[*pos] = HvlValue::FromLogic(ApplySliceWrite(
              cur, slice_rhs, *slice_lsb, slice_width, slice_clip.first, slice_clip.second));
        } else {
          if (!hv.is_string) {
            hv = PrepareContainerElemWrite(
                da->elem_kind, da->elem_max_bound, da->elem_handle_offsets, da->elem_handle_kinds,
                rhs_hvl_kind, rhs, da->elem_width, da->elem_signed, false);
            da = hvl_heap.GetDynArray(h);
            if (da == nullptr || *pos >= da->elems.size())
              return;
          }
          da->elems[*pos] = std::move(hv);
        }
      }
    }
  } else if (target_kind == ir::HvlKind::kAssocArray) {
    if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
      if (!slice_lsb.has_value() && !hv.is_string) {
        if (aa->elem_fixed_size > 0u) {
          hv = HvlValue::FromLogic(CloneContainerIfNeeded(
              ir::HvlKind::kDynArray, rhs_hvl_kind, rhs, 0u,
              std::pair{aa->elem_fixed_lo, aa->elem_fixed_descending}, 0u, aa->elem_four_state));
        } else {
          hv = PrepareContainerElemWrite(aa->elem_kind, aa->elem_max_bound, aa->elem_handle_offsets,
                                         aa->elem_handle_kinds, rhs_hvl_kind, rhs, aa->elem_width,
                                         aa->elem_signed, false);
        }
        aa = hvl_heap.GetAssocArray(h);
        if (aa == nullptr)
          return;
      }
      if (aa->key_is_string) {
        const auto it = aa->str_map.find(kv.str);
        if (slice_lsb.has_value()) {
          const Logic4 cur = (it != aa->str_map.end())
                                 ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                 : Logic4::Zero(aa->elem_width, aa->elem_signed);
          hv = HvlValue::FromLogic(ApplySliceWrite(cur, slice_rhs, *slice_lsb, slice_width,
                                                   slice_clip.first, slice_clip.second));
        }
        if (it == aa->str_map.end() &&
            !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + kv.str.size() + 64u))
          return;
        aa->str_map.insert_or_assign(kv.str, std::move(hv));
      } else {
        if (!kv.logic.IsKnown())
          return;
        const int64_t key = aa->NormalizeIntKey(kv.logic);
        const auto it = aa->int_map.find(key);
        if (slice_lsb.has_value()) {
          const Logic4 cur = (it != aa->int_map.end())
                                 ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                 : Logic4::Zero(aa->elem_width, aa->elem_signed);
          hv = HvlValue::FromLogic(ApplySliceWrite(cur, slice_rhs, *slice_lsb, slice_width,
                                                   slice_clip.first, slice_clip.second));
        }
        if (it == aa->int_map.end() && !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + 64u))
          return;
        aa->int_map.insert_or_assign(key, std::move(hv));
      }
    }
  }
}

}  // namespace svpp::sim
