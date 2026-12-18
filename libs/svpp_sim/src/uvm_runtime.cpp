#include "svpp/sim/uvm_runtime.hpp"

#include "kernel_internal.hpp"

namespace svpp::sim {

bool EvalTestPlusargs(const std::vector<std::string>& plusargs, std::string_view prefix) noexcept {
  return MatchTestPlusarg(plusargs, prefix);
}

std::optional<ParsedPlusargValue> EvalValuePlusargs(const std::vector<std::string>& plusargs,
                                                    std::string_view fmt_str, uint32_t target_width,
                                                    bool target_signed) {
  return MatchValuePlusarg(plusargs, fmt_str, target_width, target_signed);
}

void Kernel::Impl::ExecSyncHvlMethodStmt(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::HvlMethodCallIrStmt& node,
                                         std::vector<Logic4>& locals, uint64_t now,
                                         uint32_t rec_depth) {
  const EvalVal recv = EvalExpr(design, state, *node.receiver, locals, now, rec_depth + 1);
  const ir::HvlKind rkind = InferReceiverHvlKind(design, *node.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  if (rkind == ir::HvlKind::kProcess) {
    if (h > 0u && (h - 1u) < procs.size()) {
      const ProcessId target_pid(h - 1u);
      if (node.method == "kill") {
        KillProcess(target_pid);
      } else if (node.method == "suspend") {
        if (!procs[target_pid.Index()].finished && !procs[target_pid.Index()].killed) {
          procs[target_pid.Index()].suspended = true;
          if (target_pid == current_proc_) {
            procs[target_pid.Index()].resume_pending = true;
          }
        }
      } else if (node.method == "resume") {
        ProcRuntime& target = procs[target_pid.Index()];
        if (target.suspended && !target.finished && !target.killed) {
          target.suspended = false;
          const bool should_run =
              target.resume_pending ||
              (!target.waiting_event && !target.waiting_delay && !target.waiting_fork);
          target.resume_pending = false;
          if (should_run) {
            EnqueueActive(target_pid);
          }
        }
      } else if (node.method == "srandom" && !node.args.empty()) {
        const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        const auto seed =
            static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
        ProcessSrandom(target_pid, seed);
      } else if (node.method == "set_randstate" && !node.args.empty()) {
        const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        ProcessSetRandstate(target_pid, sv.str);
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kCovergroup) {
    const auto* cg_slot = hvl_heap.GetCovergroup(h);
    if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
      if (node.method == "sample") {
        SampleCovergroupInstance(design, state, h, node.args, locals, now, rec_depth + 1);
      } else if (node.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
      } else if (node.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
      } else if (node.method == "set_inst_name" && !node.args.empty()) {
        const EvalVal nv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        if (auto st = owner_kernel_->coverage_->SetInstName(cg_slot->collector_handle, nv.str);
            !st.has_value()) {
          runtime_error = std::move(st).error();
          stop_requested = true;
        }
      }
    }
    return;
  }

  if (recv.is_string || rkind == ir::HvlKind::kString) {
    if (mut_state_for_calls_ != nullptr &&
        ExecStringBuiltinStmt(design, *mut_state_for_calls_, recv, node, locals, now, current_proc_,
                              rec_depth)) {
      return;
    }
  }

  if (rkind == ir::HvlKind::kQueue) {
    if (auto st = ExecQueueBuiltinStmt(design, state, h, node, locals, now, SourceLoc::Unknown(),
                                       rec_depth);
        !st.has_value()) {
      runtime_error = st.error();
      stop_requested = true;
    }
    return;
  }

  if (rkind == ir::HvlKind::kDynArray) {
    if (node.method == "delete") {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (const HvlValue& e : da->elems) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(e));
        }
        da->elems.clear();
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kAssocArray) {
    if (mut_state_for_calls_ != nullptr) {
      ExecAssocArrayBuiltinStmt(design, *mut_state_for_calls_, h, node, locals, now, current_proc_,
                                rec_depth);
    }
    return;
  }

  if (rkind == ir::HvlKind::kMailbox) {
    if ((node.method == "try_put" || node.method == "put") && !node.args.empty()) {
      if (auto* mb = hvl_heap.GetMailbox(h);
          mb != nullptr && (mb->bound == 0u || mb->queue.size() < mb->bound)) {
        const EvalVal item = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        HvlValue hv =
            item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
        if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
          mb->queue.push_back(std::move(hv));
          WakeNextMailboxGetter(*mb);
        }
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kSemaphore) {
    if (node.method == "put") {
      if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr) {
        int64_t n = 1;
        if (!node.args.empty()) {
          n = static_cast<int64_t>(
              EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                  .logic.Resize(64, true)
                  .ToU64()
                  .value_or(1));
        }
        sem->keys += n;
        DrainSemaphoreWaiters(*sem);
      }
    }
    return;
  }

  // Synchronous OOP class void-method dispatch (`ap.write(tx)`, `child.build_phase(phase)`, etc.)!
  if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
    if (TryExecObjectRngMethodStmt(design, state, ObjectId(h), node, locals, now, rec_depth)) {
      return;
    }
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
      ir::FuncCallIrExpr call;
      call.subprogram_id = mit->second;
      for (const ir::IrExprPtr& a : node.args) {
        const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
        call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = av.is_string ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                                 : ir::IrExprVariant(
                                       ir::ConstExpr{.value = av.logic, .is_real = av.is_real}),
            .loc = a->loc,
        }));
      }
      const ObjectId saved = current_this_;
      std::vector<Logic4>* saved_caller_locs = caller_locals_for_calls_;
      current_this_ = ObjectId(h);
      caller_locals_for_calls_ = &locals;
      (void)EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1,
                                   &node.arg_lvals);
      caller_locals_for_calls_ = saved_caller_locs;
      current_this_ = saved;
    }
  }
}

}  // namespace svpp::sim
