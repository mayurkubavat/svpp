/// @file kernel_hvl_stmt.cpp
/// @brief Procedural HVL method statement execution (events, semaphores, mailboxes, classes,
/// covergroups).

#include <algorithm>
#include <bit>
#include <cstddef>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

struct StructQueueElemMeta {
  uint32_t width = 32u;
  bool is_signed = true, is_string = false, is_handle = false;
  ir::HvlKind elem_kind = ir::HvlKind::kNone;
  std::vector<uint32_t> handle_offsets;
  std::vector<ir::HvlKind> handle_kinds;
};

constexpr bool IsContainerElemKind(ir::HvlKind k) noexcept {
  return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray || k == ir::HvlKind::kAssocArray;
}

const ir::IrExpr* UnwrapCasts(const ir::IrExpr* e) noexcept {
  for (uint32_t n = 0u; n < 16u && e; ++n) {
    const auto* c = std::get_if<ir::CastIrExpr>(&e->node);
    if (!c || !c->operand || c->to_real || c->to_string || c->to_string_id ||
        (c->target_width > 0u && c->target_width < 64u))
      break;
    e = c->operand.get();
  }
  return e;
}

template <typename ImplT>
void CollectExprEmbeddedHandles(const ImplT& impl, const ir::SimDesign& d, const ir::IrExpr& arg,
                                const std::vector<Logic4>& locs, std::vector<uint32_t>& offs,
                                std::vector<ir::HvlKind>& kinds, uint32_t depth = 0u) {
  const ir::IrExpr* cur = (depth < 16u) ? UnwrapCasts(&arg) : nullptr;
  if (!cur)
    return;
  auto set_v = [&](const auto& o, const std::vector<ir::HvlKind>* k) {
    if (!o.empty())
      offs = o,
      kinds = (k && !k->empty()) ? *k : std::vector<ir::HvlKind>(o.size(), ir::HvlKind::kNone);
  };
  auto set_m = [&](const auto& m) {
    if (m.hvl_kind == ir::HvlKind::kNone)
      set_v(m.embedded_handle_offsets, &m.embedded_handle_kinds);
  };
  auto set_sig = [&](SignalId sid) {
    if (sid.IsValid() && sid.Index() < d.signals.size())
      set_m(d.signals[sid.Index()]);
  };
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&cur->node)) {
    set_sig(impl.ResolveActiveSignal(sr->signal));
  } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&cur->node)) {
    if (impl.current_local_metas_ && lr->slot < impl.current_local_metas_->size())
      set_m((*impl.current_local_metas_)[lr->slot]);
  } else if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&cur->node)) {
    const ArrayId ra = impl.ResolveActiveArray(ar->array);
    if (ra.IsValid() && ra.Index() < d.arrays.size() &&
        ar->indices.size() == d.arrays[ra.Index()].dims.size() &&
        d.arrays[ra.Index()].hvl_elem_kind == ir::HvlKind::kNone)
      set_v(d.arrays[ra.Index()].embedded_handle_offsets, nullptr);
  } else if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&cur->node); of && of->obj_expr) {
    if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&of->obj_expr->node))
      set_sig(impl.LookupScopeSignal(sh->interface_scope, of->field_name));
    else if (const ClassId cid = impl.InferReceiverClassId(d, *of->obj_expr);
             cid.IsValid() && cid.Index() < d.classes.size()) {
      const auto& cd = d.classes[cid.Index()];
      if (const auto it = cd.field_index.find(of->field_name); it != cd.field_index.end()) {
        if (!cd.fields[it->second].is_array)
          set_m(cd.fields[it->second]);
      } else if (const auto sit = cd.static_fields.find(of->field_name);
                 sit != cd.static_fields.end())
        set_sig(sit->second);
    }
  } else if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&cur->node)) {
    if (const auto m = impl.ResolveLazyInnerMeta(d, *rd); m.valid && m.elem_handle_offsets)
      set_v(*m.elem_handle_offsets, nullptr);
  } else if (const auto* sl = std::get_if<ir::SliceIrExpr>(&cur->node);
             sl && sl->base && sl->lsb_expr && sl->raw_zero_based) {
    if (const auto* ce = std::get_if<ir::ConstExpr>(&sl->lsb_expr->node);
        ce && ce->value.IsKnown()) {
      const uint64_t lo = ce->value.ToU64().value_or(0u), hi = lo + sl->width;
      std::vector<uint32_t> bo;
      std::vector<ir::HvlKind> bk;
      CollectExprEmbeddedHandles(impl, d, *sl->base, locs, bo, bk, depth + 1u);
      for (size_t i = 0; i < bo.size(); ++i)
        if (bo[i] >= lo && static_cast<uint64_t>(bo[i]) + 64u <= hi)
          offs.push_back(static_cast<uint32_t>(bo[i] - lo)),
              kinds.push_back(i < bk.size() ? bk[i] : ir::HvlKind::kNone);
    }
  } else if (const auto* te = std::get_if<ir::TernaryIrExpr>(&cur->node)) {
    if (te->then_expr)
      CollectExprEmbeddedHandles(impl, d, *te->then_expr, locs, offs, kinds, depth + 1u);
    if (offs.empty() && te->else_expr)
      CollectExprEmbeddedHandles(impl, d, *te->else_expr, locs, offs, kinds, depth + 1u);
  } else if (const auto* cat = std::get_if<ir::ConcatIrExpr>(&cur->node)) {
    uint32_t pos = 0u;
    for (size_t i = cat->parts.size(); i-- > 0u;) {
      if (!cat->parts[i])
        continue;
      const ir::IrExpr* ep = UnwrapCasts(cat->parts[i].get());
      const ir::HvlKind pk = ep ? impl.InferReceiverHvlKind(d, *ep) : ir::HvlKind::kNone;
      const bool p_gc = detail::IsGcTracedHvlKind(pk) ||
                        (ep && std::holds_alternative<ir::NullIrExpr>(ep->node)) ||
                        (std::holds_alternative<ir::CastIrExpr>(cat->parts[i]->node) &&
                         std::get<ir::CastIrExpr>(cat->parts[i]->node).to_string_id);
      const uint32_t ew = p_gc ? 64u : impl.InferExprTypeInfo(d, *cat->parts[i], locs).width;
      if (p_gc && ew == 64u)
        offs.push_back(pos), kinds.push_back(IsContainerElemKind(pk) ? pk : ir::HvlKind::kNone);
      else if (ep) {
        std::vector<uint32_t> so;
        std::vector<ir::HvlKind> sk;
        CollectExprEmbeddedHandles(impl, d, *ep, locs, so, sk, depth + 1u);
        for (size_t j = 0; j < so.size(); ++j)
          offs.push_back(pos + so[j]), kinds.push_back(j < sk.size() ? sk[j] : ir::HvlKind::kNone);
      }
      pos += ew;
    }
  } else {
    std::optional<uint32_t> sub_id;
    if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&cur->node))
      sub_id = fc->subprogram_id;
    else if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(cur->node);
             mc && mc->receiver)
      if (const ClassId cid = impl.InferReceiverClassId(d, *mc->receiver);
          cid.IsValid() && cid.Index() < d.classes.size())
        if (const auto it = d.classes[cid.Index()].vtable.find(mc->method);
            it != d.classes[cid.Index()].vtable.end())
          sub_id = it->second;
    if (sub_id && *sub_id < d.subprograms.size() && !d.subprograms[*sub_id].returns_void &&
        d.subprograms[*sub_id].return_slot < d.subprograms[*sub_id].locals.size())
      set_m(d.subprograms[*sub_id].locals[d.subprograms[*sub_id].return_slot]);
  }
}

template <typename ImplT>
StructQueueElemMeta InferStructQueueElemMeta(const ImplT& impl, const ir::SimDesign& d,
                                             const ir::HvlMethodCallIrStmt& node,
                                             const std::vector<Logic4>& locs) {
  StructQueueElemMeta out;
  const size_t vi = (node.method == "insert") ? 1u : 0u;
  if (vi >= node.args.size() || !node.args[vi])
    return out;
  const ir::IrExpr& arg = *node.args[vi];
  const ir::IrExpr* ea = UnwrapCasts(&arg);
  const auto ti = impl.InferExprTypeInfo(d, arg, locs);
  const ir::HvlKind ak = ea ? impl.InferReceiverHvlKind(d, *ea) : ir::HvlKind::kNone;
  out.is_string =
      (ak == ir::HvlKind::kString) || (ea && std::holds_alternative<ir::StringConstExpr>(ea->node));
  out.is_handle = (detail::IsGcTracedHvlKind(ak) && !out.is_string) ||
                  (ea && std::holds_alternative<ir::NullIrExpr>(ea->node));
  if (IsContainerElemKind(ak))
    out.elem_kind = ak;
  if (out.is_handle || ak != ir::HvlKind::kNone)
    out.width = 64u, out.is_signed = false;
  else if (ti.width > 0u)
    out.width = ti.width, out.is_signed = ti.is_signed;
  if (!out.is_handle && !out.is_string && ak == ir::HvlKind::kNone)
    CollectExprEmbeddedHandles(impl, d, arg, locs, out.handle_offsets, out.handle_kinds);
  return out;
}

template <typename ImplT>
void PromoteStructQueueElemMeta(ImplT& impl, const ir::SimDesign& d, uint32_t qh,
                                const ir::HvlMethodCallIrStmt& node,
                                const std::vector<Logic4>& locs) {
  auto* q = impl.hvl_heap.GetQueue(qh);
  if (!q)
    return;
  const StructQueueElemMeta m = InferStructQueueElemMeta(impl, d, node, locs);
  if (m.is_handle) {
    if (!q->elem_is_handle && q->elem_width < 64u)
      q->elem_width = 64u, q->elem_signed = false;
    q->elem_is_handle = true;
    if (q->elem_kind == ir::HvlKind::kNone && m.elem_kind != ir::HvlKind::kNone)
      q->elem_kind = m.elem_kind;
  }
  for (size_t i = 0; i < m.handle_offsets.size(); ++i)
    if (std::ranges::find(q->elem_handle_offsets, m.handle_offsets[i]) ==
        q->elem_handle_offsets.end()) {
      q->elem_handle_offsets.push_back(m.handle_offsets[i]);
      const ir::HvlKind k = (i < m.handle_kinds.size()) ? m.handle_kinds[i] : ir::HvlKind::kNone;
      if (!q->elem_handle_kinds.empty() || k != ir::HvlKind::kNone)
        q->elem_handle_kinds.resize(q->elem_handle_offsets.size() - 1u, ir::HvlKind::kNone),
            q->elem_handle_kinds.push_back(k);
    }
  if (!m.handle_offsets.empty() && q->Empty() && m.width > q->elem_width)
    q->elem_width = m.width, q->elem_signed = m.is_signed;
  if (q->IsPacked() && q->ExpectedPackedKind() != q->GetPackedKind()) {
    const uint64_t old_b = q->ElemBytes();
    q->InitPackedStorage();
    if (!impl.hvl_heap.AdjustSlotBytes(old_b, q->ElemBytes()))
      impl.ReportHeapLimitIfExceeded();
  }
}

}  // namespace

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
          hvl_heap.PopSemaphoreWaiter(h);
        }
        if (sem->keys >= n && sem->waiters.empty()) {
          sem->keys -= n;
        } else {
          hvl_heap.AddSemaphoreWaiter(h, pid, n);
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
          hvl_heap.AddMailboxPutWaiter(h, pid);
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
          hvl_heap.AddMailboxGetWaiter(h, pid);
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
    const bool is_push_op =
        (node.method == "push_back" || node.method == "push_front" || node.method == "insert");
    if (qh == 0u && node.receiver != nullptr && is_push_op) {
      if (std::holds_alternative<ir::SliceIrExpr>(node.receiver->node) ||
          std::holds_alternative<ir::TernaryIrExpr>(node.receiver->node)) {
        qh = EnsureStructQueueHandle(design, state, node, procs[pid.Index()].locals, now, pid);
      }
      if (qh == 0u) {
        qh = EnsureWritableContainerForStmt(design, state, node, rkind, procs[pid.Index()].locals,
                                            now, pid);
      }
    } else if (qh != 0u && is_push_op) {
      PromoteStructQueueElemMeta(*this, design, qh, node, procs[pid.Index()].locals);
      if (runtime_error.has_value()) {
        return std::unexpected(*runtime_error);
      }
    }
    return ExecQueueBuiltinStmt(design, state, qh, node, procs[pid.Index()].locals, now,
                                cur_stmt->loc, 0);
  }

  if (rkind == ir::HvlKind::kDynArray) {
    if (node.method == "delete" && !IsConstRefExpr(node.receiver.get())) {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        hvl_heap.ReleaseBytes(da->ElemBytes());
        da->Clear();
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
    InitCalleeLocals(sub, callee_locals, node.args);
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
        const uint32_t arg_ctx_w =
            (slot < sub.locals.size() && sub.locals[slot].hvl_kind != ir::HvlKind::kNone)
                ? 64u
                : sub.args[i].width;
        const EvalVal av =
            EvalExpr(design, state, *node.args[i], procs[pid.Index()].locals, now, 0, arg_ctx_w);
        const ir::HvlKind arg_hk = ResolveReceiverHvlKind(design, av, *node.args[i]);
        current_this_ = saved_this;
        procs[pid.Index()].current_this = saved_proc_this;
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          callee_locals[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
        } else if (slot < sub.locals.size() && sub.args[i].dir != ir::ArgDir::kRef &&
                   (sub.locals[slot].hvl_kind == ir::HvlKind::kAssocArray ||
                    sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                    sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
          const bool allow_elide = !CanLaterArgsOrOutTargetsMutate(node.args, &node.arg_lvals, i);
          callee_locals[slot] = CloneInputArgIfNeeded(*target_sub_id, i, sub.locals[slot], arg_hk,
                                                      av.logic, av.is_fresh_temp_container,
                                                      allow_elide);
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

  auto ret_lp = [&](bool ok) {
    apply_immediate_lp();
    return EvalVal{.is_string = false, .logic = Bool1(ok)};
  };
  if (sub.dpi_c_name == "sclp_dpi_supply_on")
    return ret_lp(lp.SupplyOn(arg0, arg1_real));
  if (sub.dpi_c_name == "sclp_dpi_supply_off")
    return ret_lp(lp.SupplyOff(arg0));
  if (sub.dpi_c_name == "sclp_dpi_supply_partial_on")
    return ret_lp(lp.SupplyPartialOn(arg0, arg1_real));
  if (sub.dpi_c_name == "sclp_dpi_supply_undetermined")
    return ret_lp(lp.SupplyUndetermined(arg0));
  if (sub.dpi_c_name == "sclp_dpi_supply_exists")
    return EvalVal{.is_string = false, .logic = Bool1(lp.SupplyExists(arg0))};
  if (sub.dpi_c_name == "sclp_dpi_get_supply_state")
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, lp.GetSupplyState(arg0), true)};
  if (sub.dpi_c_name == "sclp_dpi_get_supply_voltage") {
    const double v = lp.GetSupplyVoltage(arg0);
    return EvalVal{.is_string = false,
                   .is_real = true,
                   .real_val = v,
                   .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(v), false)};
  }
  if (sub.dpi_c_name == "sclp_dpi_get_domain_simstate")
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromI64(32, lp.GetDomainSimstateInt(arg0), true)};
  if (sub.dpi_c_name == "sclp_dpi_bind_checker")
    return EvalVal{.is_string = false,
                   .logic = Bool1(lp.BindRuntimeChecker(arg0, arg1_str, arg2_str))};
  return std::nullopt;
}

uint32_t Kernel::Impl::EnsureStructQueueHandle(const ir::SimDesign& design, StateBuffer& state,
                                               const ir::HvlMethodCallIrStmt& node,
                                               std::vector<Logic4>& locals, uint64_t now,
                                               ProcessId driver) {
  if (node.receiver == nullptr)
    return 0u;
  const StructQueueElemMeta meta = InferStructQueueElemMeta(*this, design, node, locals);
  const bool elem_four_state =
      (!meta.is_string && !meta.is_handle && meta.elem_kind == ir::HvlKind::kNone &&
       meta.handle_offsets.empty())
          ? detail::ResolveSliceExprFourState(node.receiver.get()).value_or(false)
          : false;
  const uint32_t qh = hvl_heap.AllocQueue(meta.width, meta.is_signed, meta.is_string, 0u,
                                          meta.is_handle, meta.handle_offsets, 0u, meta.elem_kind,
                                          meta.handle_kinds, elem_four_state);
  if (qh == 0u)
    return ReportHeapLimitIfExceeded(), 0u;
  return TryWriteBackSliceHandle(design, state, *node.receiver, qh, locals, now, driver) ? qh : 0u;
}

namespace {

[[nodiscard]] bool ExprCanMutateExternalContainers(const ir::IrExpr* ex) noexcept {
  if (ex == nullptr) return false;
  auto any_e = [](const std::vector<ir::IrExprPtr>& es) noexcept {
    return std::ranges::any_of(
        es, [](const auto& e) noexcept { return ExprCanMutateExternalContainers(e.get()); });
  };
  return std::visit(
      [&](const auto& nd) -> bool {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr> || std::is_same_v<T, ir::StringConstExpr> ||
                      std::is_same_v<T, ir::SignalReadExpr> ||
                      std::is_same_v<T, ir::LocalReadExpr> || std::is_same_v<T, ir::ThisIrExpr> ||
                      std::is_same_v<T, ir::NullIrExpr> || std::is_same_v<T, ir::DollarIrExpr> ||
                      std::is_same_v<T, ir::ScopeHandleIrExpr> ||
                      std::is_same_v<T, ir::CovTypeQueryIrExpr>)
          return false;
        else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr> ||
                           std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>> ||
                           std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>> ||
                           std::is_same_v<T, ir::AssignmentIrExpr> ||
                           std::is_same_v<T, std::unique_ptr<ir::RandomizeIrExpr>> ||
                           std::is_same_v<T, ir::ArrayMethodIrExpr> ||
                           std::is_same_v<T, ir::SysFuncIrExpr>)
          return true;
        else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>)
          return nd.incdec_lval != nullptr || ExprCanMutateExternalContainers(nd.operand.get());
        else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>)
          return ExprCanMutateExternalContainers(nd.lhs.get()) ||
                 ExprCanMutateExternalContainers(nd.rhs.get());
        else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>)
          return ExprCanMutateExternalContainers(nd.cond.get()) ||
                 ExprCanMutateExternalContainers(nd.then_expr.get()) ||
                 ExprCanMutateExternalContainers(nd.else_expr.get());
        else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>)
          return any_e(nd.indices);
        else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>)
          return any_e(nd.parts);
        else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>)
          return ExprCanMutateExternalContainers(nd.dyn_count.get()) || any_e(nd.parts);
        else if constexpr (std::is_same_v<T, ir::SliceIrExpr>)
          return ExprCanMutateExternalContainers(nd.base.get()) ||
                 ExprCanMutateExternalContainers(nd.lsb_expr.get());
        else if constexpr (std::is_same_v<T, ir::CastIrExpr>)
          return ExprCanMutateExternalContainers(nd.operand.get());
        else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>)
          return ExprCanMutateExternalContainers(nd.handle_expr.get()) ||
                 ExprCanMutateExternalContainers(nd.key_expr.get());
        else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr> ||
                           std::is_same_v<T, ir::CrvModeIrExpr>)
          return ExprCanMutateExternalContainers(nd.obj_expr.get());
        else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>)
          return ExprCanMutateExternalContainers(nd.index_expr.get());
        else if constexpr (std::is_same_v<T, ir::StreamIrExpr>)
          return ExprCanMutateExternalContainers(nd.slice_size_expr.get()) ||
                 std::ranges::any_of(nd.items, [](const auto& it) noexcept {
                   return ExprCanMutateExternalContainers(it.expr.get());
                 });
        else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>)
          return nd != nullptr && any_e(nd->elems);
        else if constexpr (std::is_same_v<T, ir::InsideIrExpr>)
          return ExprCanMutateExternalContainers(nd.value.get()) ||
                 std::ranges::any_of(nd.ranges, [](const auto& r) noexcept {
                   return ExprCanMutateExternalContainers(r.low.get()) ||
                          ExprCanMutateExternalContainers(r.high.get());
                 });
        else
          static_assert(!std::is_same_v<T, T>, "Unhandled IrExpr");
      },
      ex->node);
}

[[nodiscard]] bool SliceChainCanMutate(const ir::BitSliceTarget* leaf) noexcept {
  for (const auto* cur = leaf; cur != nullptr; cur = cur->parent.get())
    if (ExprCanMutateExternalContainers(cur->lsb_expr.get())) return true;
  return false;
}

[[nodiscard]] bool LvalExprsCanMutate(const ir::IrLvalue& lv) noexcept {
  return std::visit(
      [](const auto& nd) -> bool {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::SignalLval> || std::is_same_v<T, ir::LocalLval>)
          return SliceChainCanMutate(nd.slice.get());
        else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>)
          return nd != nullptr &&
                 (SliceChainCanMutate(nd->slice.get()) ||
                  std::ranges::any_of(nd->indices, [](const auto& e) noexcept {
                    return ExprCanMutateExternalContainers(e.get());
                  }));
        else if constexpr (std::is_same_v<T, ir::ConcatLval>)
          return std::ranges::any_of(
              nd.parts, [](const auto& p) noexcept { return LvalExprsCanMutate(p); });
        else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>)
          return nd != nullptr &&
                 (ExprCanMutateExternalContainers(nd->handle_expr.get()) ||
                  ExprCanMutateExternalContainers(nd->key_expr.get()) ||
                  SliceChainCanMutate(nd->slice.get()));
        else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>)
          return nd != nullptr && (ExprCanMutateExternalContainers(nd->obj_expr.get()) ||
                                   SliceChainCanMutate(nd->slice.get()));
        else if constexpr (std::is_same_v<T, ir::ArrayRefLval>)
          return false;
        else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>)
          return nd != nullptr &&
                 (ExprCanMutateExternalContainers(nd->slice_size_expr.get()) ||
                  std::ranges::any_of(nd->items, [](const auto& it) noexcept {
                    return it.lval != nullptr && LvalExprsCanMutate(*it.lval);
                  }));
        else
          static_assert(!std::is_same_v<T, T>, "Unhandled IrLvalue");
      },
      lv.target);
}

}  // namespace

bool Kernel::Impl::CanLaterArgsOrOutTargetsMutate(
    std::span<const ir::IrExprPtr> args, const std::vector<std::optional<ir::IrLvalue>>* arg_lvals,
    size_t arg_idx, bool has_non_input_param) noexcept {
  for (size_t j = arg_idx + 1u; j < args.size(); ++j)
    if (ExprCanMutateExternalContainers(args[j].get())) return true;
  if (arg_lvals != nullptr) {
    for (const auto& opt_lv : *arg_lvals)
      if (opt_lv.has_value() && LvalExprsCanMutate(*opt_lv)) return true;
  } else if (has_non_input_param) {
    return true;
  }
  return false;
}

}  // namespace svpp::sim
