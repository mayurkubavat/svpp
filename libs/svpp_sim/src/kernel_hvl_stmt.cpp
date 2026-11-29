#include <algorithm>
#include <cstddef>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Status Kernel::Impl::ExecHvlMethodStmt(const ir::SimDesign& design, StateBuffer& state,
                                       ProcessId pid, const ir::IrStmt* cur_stmt,
                                       const ir::HvlMethodCallIrStmt& node, uint64_t now,
                                       bool& suspended) {
  const EvalVal recv = EvalExpr(design, state, *node.receiver, procs[pid.Index()].locals, now, 0);
  const ir::HvlKind rkind = InferReceiverHvlKind(design, *node.receiver);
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
          if (!mb->get_waiters.empty()) {
            const ProcessId w = mb->get_waiters.front();
            mb->get_waiters.pop_front();
            EnqueueActive(w);
          }
        } else if (node.method == "put") {
          mb->put_waiters.push_back(pid);
          procs[pid.Index()].frames.push_back(
              ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = cur_stmt});
          suspended = true;
        }
      } else if ((node.method == "get" || node.method == "peek") && !node.arg_lvals.empty()) {
        if (!mb->queue.empty()) {
          const HvlValue val = mb->queue.front();
          if (node.method == "get") {
            hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(val));
            mb->queue.pop_front();
            if (!mb->put_waiters.empty()) {
              const ProcessId w = mb->put_waiters.front();
              mb->put_waiters.pop_front();
              EnqueueActive(w);
            }
          }
          if (const std::optional<ir::IrLvalue>& dst = node.arg_lvals[0]; dst.has_value()) {
            CommitBlockingLvalue(
                design, state, *dst, val.bits, procs[pid.Index()].locals, now, pid,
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
    return OkStatus();
  }

  if (rkind == ir::HvlKind::kQueue) {
    auto* q = hvl_heap.GetQueue(h);
    if (q != nullptr) {
      if (node.method == "push_back" && !node.args.empty()) {
        const EvalVal v = EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
        HvlValue hv = v.is_string ? HvlValue::FromString(v.str) : HvlValue::FromLogic(v.logic);
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv), cur_stmt->loc)) {
          return std::unexpected(
              runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "heap limit")));
        }
        q->elems.push_back(std::move(hv));
      } else if (node.method == "push_front" && !node.args.empty()) {
        const EvalVal v = EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
        HvlValue hv = v.is_string ? HvlValue::FromString(v.str) : HvlValue::FromLogic(v.logic);
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv), cur_stmt->loc)) {
          return std::unexpected(
              runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "heap limit")));
        }
        q->elems.push_front(std::move(hv));
      } else if (node.method == "pop_back" && !q->elems.empty()) {
        hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(q->elems.back()));
        q->elems.pop_back();
      } else if (node.method == "pop_front" && !q->elems.empty()) {
        hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(q->elems.front()));
        q->elems.pop_front();
      } else if (node.method == "insert" && node.args.size() >= 2) {
        const auto idx = static_cast<size_t>(
            EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0)
                .logic.ToU64()
                .value_or(0));
        const EvalVal v = EvalExpr(design, state, *node.args[1], procs[pid.Index()].locals, now, 0);
        HvlValue hv = v.is_string ? HvlValue::FromString(v.str) : HvlValue::FromLogic(v.logic);
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv), cur_stmt->loc)) {
          return std::unexpected(
              runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "heap limit")));
        }
        const size_t pos = std::min(idx, q->elems.size());
        q->elems.insert(q->elems.begin() + static_cast<std::ptrdiff_t>(pos), std::move(hv));
      } else if (node.method == "delete") {
        if (node.args.empty()) {
          for (const HvlValue& e : q->elems) {
            hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(e));
          }
          q->elems.clear();
        } else {
          const auto idx = static_cast<size_t>(
              EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0)
                  .logic.ToU64()
                  .value_or(0));
          if (idx < q->elems.size()) {
            hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(q->elems[idx]));
            q->elems.erase(q->elems.begin() + static_cast<std::ptrdiff_t>(idx));
          }
        }
      }
    }
    return OkStatus();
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
    return OkStatus();
  }

  if (rkind == ir::HvlKind::kAssocArray) {
    if (node.method == "delete") {
      if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
        if (node.args.empty()) {
          for (const auto& [k, v] : aa->str_map) {
            hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(v) + k.size() + 64u);
          }
          for (const auto& [k, v] : aa->int_map) {
            (void)k;
            hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(v) + 64u);
          }
          aa->int_map.clear();
          aa->str_map.clear();
        } else {
          const EvalVal kv =
              EvalExpr(design, state, *node.args[0], procs[pid.Index()].locals, now, 0);
          if (aa->key_is_string) {
            if (const auto it = aa->str_map.find(kv.str); it != aa->str_map.end()) {
              hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(it->second) + it->first.size() +
                                    64u);
              aa->str_map.erase(it);
            }
          } else {
            const auto key =
                static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
            if (const auto it = aa->int_map.find(key); it != aa->int_map.end()) {
              hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(it->second) + 64u);
              aa->int_map.erase(it);
            }
          }
        }
      }
    }
    return OkStatus();
  }

  if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
    // OOP class virtual task / void-method call!
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
      const ir::SimSubprogram& sub = design.subprograms[mit->second];
      if (!CheckRecursionDepth(sub.full_path, cur_stmt->loc)) {
        return std::unexpected(
            runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "recursion limit")));
      }
      std::vector<Logic4> callee_locals;
      callee_locals.reserve(sub.locals.size());
      for (const ir::LocalSlotMeta& m : sub.locals) {
        if (m.hvl_kind == ir::HvlKind::kString && !m.init_str.empty()) {
          callee_locals.push_back(Logic4::FromU64(64, InternLocalString(m.init_str), false));
        } else {
          callee_locals.push_back(m.init_val);
        }
      }
      for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
        if (sub.args[i].dir != ir::ArgDir::kOutput) {
          const EvalVal av = EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now,
                                      0, sub.args[i].width);
          const uint32_t slot = sub.args[i].local_slot;
          if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
            callee_locals[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
          } else {
            callee_locals[slot] = av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
          }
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
  return OkStatus();
}

}  // namespace svpp::sim
