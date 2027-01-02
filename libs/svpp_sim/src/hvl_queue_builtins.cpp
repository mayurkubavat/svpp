// =============================================================================
// hvl_queue_builtins.cpp — Queue Builtin Methods & Lazy Writable Allocation
// =============================================================================

/// @file hvl_queue_builtins.cpp
/// @brief Implements IEEE 1800-2023 §7.10 queue builtin methods with unboxed
///        2-state packed fast paths (`EvalQueueBuiltinMethod`,
///        `ExecQueueBuiltinStmt`, `EnforceQueueBound`, `EvalQueueIndex`) and
///        lazy writable container allocation (`EnsureWritableContainerForStmt`,
///        `EnsureWritableContainerForIndexLval`).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

int64_t EvalQueueSignedI64(const Logic4& bits) noexcept {
  return static_cast<int64_t>(bits.Resize(64, bits.IsSigned()).ToU64().value_or(0));
}

}  // namespace

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::EvalQueueBuiltinMethod(
    uint32_t handle, const ir::HvlMethodCallIrExpr& mc) {
  auto* q = hvl_heap.GetQueue(handle);
  const auto elem_hk =
      (q != nullptr && q->elem_string)
          ? std::optional<ir::HvlKind>(ir::HvlKind::kString)
          : ((q != nullptr && q->elem_kind != ir::HvlKind::kNone)
                 ? std::optional<ir::HvlKind>(q->elem_kind)
                 : ((q != nullptr && !q->elem_is_handle)
                        ? std::optional<ir::HvlKind>(ir::HvlKind::kNone)
                        : std::nullopt));
  if (q == nullptr) {
    return EvalVal{.logic = Logic4::Zero(32, true), .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  if (mc.method == "pop_front" || mc.method == "pop_back") {
    if (q->Empty()) {
      return q->elem_string ? EvalVal{.is_string = true,
                                      .logic = Logic4::Zero(1),
                                      .runtime_hvl_kind = ir::HvlKind::kString}
                            : EvalVal{.logic = Logic4::Zero(q->elem_width, q->elem_signed),
                                      .runtime_hvl_kind = elem_hk};
    }
    const bool is_front = (mc.method == "pop_front");
    q->BeforeErase(is_front ? 0u : (q->Size() - 1u));
    if (q->IsPacked()) {
      const uint64_t raw = is_front ? q->PopFrontU64() : q->PopBackU64();
      hvl_heap.ReleaseBytes(q->PackedStrideBytes());
      return EvalVal{.is_string = false,
                     .logic = Logic4::FromU64(q->elem_width, raw, q->elem_signed),
                     .runtime_hvl_kind = elem_hk};
    }
    HvlValue v = is_front ? q->PopFront() : q->PopBack();
    hvl_heap.ReleaseBytes(q->SingleElemBytes(v));
    return EvalVal{.is_string = v.is_string,
                   .logic = std::move(v.bits),
                   .str = std::move(v.str),
                   .runtime_hvl_kind = v.is_string ? ir::HvlKind::kString : elem_hk};
  }
  return std::nullopt;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalQueueIndex(const ir::SimDesign& design,
                                                   const StateBuffer& state, uint32_t handle,
                                                   const ir::IrExpr& expr,
                                                   const std::vector<Logic4>& locals, uint64_t now,
                                                   uint32_t rec_depth, bool allow_preponed) {
  const QueueSlot* q = LookupPreponedQueue(state, handle, allow_preponed);
  const auto previous = queue_last_index;
  queue_last_index = q ? static_cast<int64_t>(q->Size()) - 1 : -1;
  auto result = EvalExpr(design, state, expr, locals, now, rec_depth);
  queue_last_index = previous;
  return result;
}

void Kernel::Impl::EnforceQueueBound(QueueSlot& q) {
  if (!q.max_bound || q.Size() <= q.max_bound) {
    return;
  }
  EmitStdout("Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
  const size_t excess = q.Size() - q.max_bound;
  q.BeforeErase(q.max_bound, excess);
  if (q.IsPacked()) {
    hvl_heap.ReleaseBytes(static_cast<uint64_t>(excess) * q.PackedStrideBytes());
    while (q.Size() > q.max_bound) {
      (void)q.PopBackU64();
    }
    return;
  }
  while (q.Size() > q.max_bound) {
    const HvlValue popped = q.PopBack();
    hvl_heap.ReleaseBytes(q.SingleElemBytes(popped));
  }
}

Status Kernel::Impl::ExecQueueBuiltinStmt(const ir::SimDesign& design, const StateBuffer& state,
                                          uint32_t handle, const ir::HvlMethodCallIrStmt& node,
                                          const std::vector<Logic4>& locals, uint64_t now,
                                          SourceLoc loc, uint32_t rec_depth) {
  auto* q = hvl_heap.GetQueue(handle);
  if (q == nullptr) {
    return OkStatus();
  }
  const bool insert = node.method == "insert";
  if ((insert && node.args.size() >= 2u) ||
      ((node.method == "push_back" || node.method == "push_front") && !node.args.empty())) {
    std::optional<uint64_t> index;
    if (insert) {
      const auto arg =
          EvalQueueIndex(design, state, handle, *node.args[0], locals, now, rec_depth + 1);
      index = arg.logic.ToU64();
    }
    const auto& actual = *node.args[insert ? 1u : 0u];
    const EvalVal v = EvalExpr(design, state, actual, locals, now, rec_depth + 1);
    // Evaluating an argument may have allocated another queue.
    q = hvl_heap.GetQueue(handle);
    if (q == nullptr) {
      return OkStatus();
    }
    if (insert && (!index || *index > q->Size())) {
      EmitStdout("Warning: invalid queue insertion index\n");
      return OkStatus();
    }
    const size_t pos = index.value_or(node.method == "push_front" ? 0u : q->Size());
    if (q->max_bound && pos >= q->max_bound) {
      EmitStdout(
          "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      return OkStatus();
    }
    if (q->IsPacked() && !v.is_string && q->ExpectedPackedKind() == q->GetPackedKind()) {
      if (!CheckHeapBudget(q->PackedStrideBytes(), loc)) {
        return std::unexpected(
            runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "heap limit")));
      }
      const uint64_t raw = PackLogicToU64(v.logic, q->elem_width);
      q->BeforeInsert(pos);
      if (pos == q->Size()) {
        q->PushBackU64(raw);
      } else if (pos == 0u) {
        q->PushFrontU64(raw);
      } else {
        q->InsertU64(pos, raw);
      }
      EnforceQueueBound(*q);
      return OkStatus();
    }
    const bool is_cont_elem =
        (q->elem_kind == ir::HvlKind::kQueue || q->elem_kind == ir::HvlKind::kDynArray ||
         q->elem_kind == ir::HvlKind::kAssocArray);
    HvlValue hv =
        v.is_string
            ? HvlValue::FromString(v.str)
            : (is_cont_elem
                   ? HvlValue::FromLogic(CloneContainerIfNeeded(
                         q->elem_kind, ResolveReceiverHvlKind(design, v, actual), v.logic,
                         q->elem_max_bound, std::nullopt, 0u,
                         q->elem_four_state ? std::optional<bool>(true) : std::nullopt))
                   : PrepareContainerElemWrite(q->elem_kind, q->elem_max_bound,
                                               q->elem_handle_offsets, q->elem_handle_kinds,
                                               ResolveReceiverHvlKind(design, v, actual), v.logic,
                                               q->elem_width, q->elem_signed, true));
    q = hvl_heap.GetQueue(handle);
    if (q == nullptr || !CheckHeapBudget(q->PushDeltaBytes(hv), loc)) {
      return std::unexpected(
          runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "heap limit")));
    }
    q->BeforeInsert(pos);
    if (pos == q->Size()) {
      q->PushBack(std::move(hv));
    } else if (pos == 0u) {
      q->PushFront(std::move(hv));
    } else {
      q->Insert(pos, std::move(hv));
    }
    EnforceQueueBound(*q);
  } else if (node.method == "pop_back" && !q->Empty()) {
    q->BeforeErase(q->Size() - 1u);
    if (q->IsPacked()) {
      (void)q->PopBackU64();
      hvl_heap.ReleaseBytes(q->PackedStrideBytes());
    } else {
      const HvlValue popped = q->PopBack();
      hvl_heap.ReleaseBytes(q->SingleElemBytes(popped));
    }
  } else if (node.method == "pop_front" && !q->Empty()) {
    q->BeforeErase(0);
    if (q->IsPacked()) {
      (void)q->PopFrontU64();
      hvl_heap.ReleaseBytes(q->PackedStrideBytes());
    } else {
      const HvlValue popped = q->PopFront();
      hvl_heap.ReleaseBytes(q->SingleElemBytes(popped));
    }
  } else if (node.method == "delete") {
    if (node.args.empty()) {
      q->BeforeErase(0, q->Size());
      hvl_heap.ReleaseBytes(q->ElemBytes());
      q->Clear();
    } else {
      const auto index =
          EvalQueueIndex(design, state, handle, *node.args[0], locals, now, rec_depth + 1);
      const int64_t idx = EvalQueueSignedI64(index.logic);
      q = hvl_heap.GetQueue(handle);
      if (q != nullptr && index.logic.IsKnown() && idx >= 0 &&
          static_cast<size_t>(idx) < q->Size()) {
        const auto pos = static_cast<size_t>(idx);
        q->BeforeErase(pos);
        hvl_heap.ReleaseBytes(q->IsPacked() ? q->PackedStrideBytes()
                                            : HvlHeap::EstimateValueBytes(q->Get(pos)));
        q->Erase(pos);
      }
    }
  }
  return OkStatus();
}

uint32_t Kernel::Impl::EnsureWritableContainerForStmt(const ir::SimDesign& design,
                                                      StateBuffer& state,
                                                      const ir::HvlMethodCallIrStmt& node,
                                                      ir::HvlKind rkind,
                                                      std::vector<Logic4>& locals, uint64_t now,
                                                      ProcessId pid) {
  if (rkind != ir::HvlKind::kQueue && rkind != ir::HvlKind::kAssocArray) {
    return 0u;
  }
  auto alloc_from_signal = [&](const ir::SimSignal& s) -> uint32_t {
    const bool eih = s.class_id.IsValid() || detail::IsGcTracedHvlKind(s.hvl_elem_kind);
    if (rkind == ir::HvlKind::kQueue) {
      return hvl_heap.AllocQueue(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string,
                                 s.queue_capacity, eih, s.embedded_handle_offsets,
                                 s.elem_queue_capacity, s.hvl_elem_kind, s.embedded_handle_kinds,
                                 s.hvl_elem_four_state);
    }
    return hvl_heap.AllocAssocArray(
        s.hvl_elem_width, s.hvl_elem_signed, s.hvl_key_is_string, eih,
        s.hvl_key_class_id.IsValid(), s.embedded_handle_offsets, s.hvl_elem_is_string,
        s.elem_queue_capacity, s.hvl_elem_kind, s.embedded_handle_kinds, s.hvl_key_width,
        s.hvl_key_signed, s.hvl_elem_four_state, std::nullopt, s.fixed_array_size,
        s.fixed_array_lo, s.fixed_array_descending,
        s.class_id.IsValid() || s.covergroup_id.has_value());
  };
  auto alloc_from_local = [&](const ir::LocalSlotMeta& m) -> uint32_t {
    const bool eih = m.class_id.IsValid() || detail::IsGcTracedHvlKind(m.hvl_elem_kind);
    if (rkind == ir::HvlKind::kQueue) {
      return hvl_heap.AllocQueue(m.hvl_elem_width, m.hvl_elem_signed, m.hvl_elem_is_string,
                                 m.queue_capacity, eih, m.embedded_handle_offsets,
                                 m.elem_queue_capacity, m.hvl_elem_kind, m.embedded_handle_kinds,
                                 m.hvl_elem_four_state);
    }
    return hvl_heap.AllocAssocArray(
        m.hvl_elem_width, m.hvl_elem_signed, m.hvl_key_is_string, eih,
        m.hvl_key_class_id.IsValid(), m.embedded_handle_offsets, m.hvl_elem_is_string,
        m.elem_queue_capacity, m.hvl_elem_kind, m.embedded_handle_kinds, m.hvl_key_width,
        m.hvl_key_signed, m.hvl_elem_four_state, std::nullopt, m.fixed_array_size,
        m.fixed_array_lo, m.fixed_array_descending,
        m.class_id.IsValid() || m.covergroup_id.has_value());
  };
  auto alloc_from_field = [&](const ir::ClassFieldMeta& fm) -> uint32_t {
    const bool eih = fm.class_id.IsValid() || fm.hvl_elem_is_handle ||
                     detail::IsGcTracedHvlKind(fm.hvl_elem_kind);
    if (rkind == ir::HvlKind::kQueue) {
      return hvl_heap.AllocQueue(fm.elem_width, fm.elem_signed, fm.hvl_elem_is_string,
                                 fm.queue_capacity, eih, fm.embedded_handle_offsets,
                                 fm.elem_queue_capacity, fm.hvl_elem_kind, fm.embedded_handle_kinds,
                                 fm.four_state);
    }
    uint32_t fsz = 0u;
    int64_t flo = 0;
    bool fdesc = false;
    if (fm.unpacked_dims.size() >= 2u && fm.unpacked_dims[1].kind == ir::HvlKind::kDynArray) {
      fsz = fm.unpacked_dims[1].fixed_size;
      flo = fm.unpacked_dims[1].fixed_lo;
      fdesc = fm.unpacked_dims[1].fixed_descending;
    }
    const uint32_t kw =
        !fm.unpacked_dims.empty() ? fm.unpacked_dims[0].key_width : fm.hvl_key_width;
    const bool ksg = !fm.unpacked_dims.empty() ? fm.unpacked_dims[0].key_signed : fm.hvl_key_signed;
    const ir::HvlKind ek =
        (fm.unpacked_dims.size() >= 2u) ? fm.unpacked_dims[1].kind : fm.hvl_elem_kind;
    return hvl_heap.AllocAssocArray(
        fm.elem_width, fm.elem_signed, fm.hvl_key_is_string, eih, fm.hvl_key_class_id.IsValid(),
        fm.embedded_handle_offsets, fm.hvl_elem_is_string, fm.elem_queue_capacity, ek,
        fm.embedded_handle_kinds, kw, ksg, fm.four_state, std::nullopt, fsz, flo, fdesc,
        fm.class_id.IsValid() || fm.hvl_elem_is_handle);
  };

  uint32_t new_h = 0u;
  bool fallback_4s = true;
  std::optional<uint32_t> runtime_obj_h;
  if (node.receiver != nullptr) {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.receiver->node); sr != nullptr) {
      const SignalId rs = ResolveActiveSignal(sr->signal);
      if (rs.IsValid() && rs.Index() < design.signals.size()) {
        new_h = alloc_from_signal(design.signals[rs.Index()]);
      }
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&node.receiver->node);
               lr != nullptr) {
      const auto* lmetas =
          (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size())
              ? current_local_metas_
              : ActiveLocalMetasForProc(design, pid);
      if (lmetas != nullptr && lr->slot < lmetas->size()) {
        new_h = alloc_from_local((*lmetas)[lr->slot]);
      }
    } else if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&node.receiver->node);
               of != nullptr && of->obj_expr != nullptr) {
      if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&of->obj_expr->node); sh != nullptr) {
        if (const SignalId sid = LookupScopeSignal(sh->interface_scope, of->field_name);
            sid.IsValid() && sid.Index() < design.signals.size()) {
          new_h = alloc_from_signal(design.signals[sid.Index()]);
        }
      } else {
        auto alloc_from_class = [&](ClassId cid) {
          if (!cid.IsValid() || cid.Index() >= design.classes.size()) {
            return;
          }
          const ir::SimClassDef& cdef = design.classes[cid.Index()];
          if (const auto fit = cdef.field_index.find(of->field_name);
              fit != cdef.field_index.end()) {
            new_h = alloc_from_field(cdef.fields[fit->second]);
          } else if (const auto sfit = cdef.static_fields.find(of->field_name);
                     sfit != cdef.static_fields.end() &&
                     sfit->second.Index() < design.signals.size()) {
            new_h = alloc_from_signal(design.signals[sfit->second.Index()]);
          }
        };
        alloc_from_class(InferReceiverClassId(design, *of->obj_expr));
        if (new_h == 0u) {
          const EvalVal base = EvalExpr(design, state, *of->obj_expr, locals, now, 0u);
          const ir::HvlKind bk = ResolveReceiverHvlKind(design, base, *of->obj_expr);
          if (detail::CanBeClassObjectKind(bk) && !base.is_string && !base.is_real) {
            const auto oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
            runtime_obj_h = oh;
            if (const auto* obj = hvl_heap.GetObject(ObjectId(oh)); obj != nullptr) {
              alloc_from_class(obj->class_id);
            }
          }
        }
      }
    } else if (const auto sl_4s = detail::ResolveSliceExprFourState(node.receiver.get());
               sl_4s.has_value()) {
      fallback_4s = *sl_4s;
    } else if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&node.receiver->node);
               ar != nullptr) {
      const ArrayId ra = ResolveActiveArray(ar->array);
      if (ra.IsValid() && ra.Index() < design.arrays.size()) {
        fallback_4s = design.arrays[ra.Index()].elem_four_state;
      }
    }
  }
  if (new_h == 0u) {
    new_h = (rkind == ir::HvlKind::kQueue)
                ? hvl_heap.AllocQueue(32u, true, false, 0u, false, {}, 0u, ir::HvlKind::kNone, {},
                                      fallback_4s)
                : hvl_heap.AllocAssocArray(32u, true, false);
  }
  if (new_h == 0u) {
    ReportHeapLimitIfExceeded();
    return 0u;
  }
  const Logic4 hbits = Logic4::FromU64(64u, new_h, false);
  if (node.receiver_lval.has_value()) {
    CommitBlockingLvalue(design, state, *node.receiver_lval, hbits, locals, now, pid, std::nullopt,
                         ir::HvlKind::kNone);
    if (const auto* sl = std::get_if<ir::SignalLval>(&node.receiver_lval->target);
        sl != nullptr && !sl->slice.has_value()) {
      return static_cast<uint32_t>(
          ReadEffectiveSignal(state, sl->signal).value_or(hbits).ToU64().value_or(new_h));
    }
    if (const auto* ll = std::get_if<ir::LocalLval>(&node.receiver_lval->target);
        ll != nullptr && !ll->slice.has_value() && ll->slot < locals.size()) {
      if (active_ref_bindings_ != nullptr && ll->slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[ll->slot].has_value()) {
        return static_cast<uint32_t>(
            ReadRefBinding(design, state, *(*active_ref_bindings_)[ll->slot], now, 0)
                .logic.ToU64()
                .value_or(new_h));
      }
      return static_cast<uint32_t>(ReadLocalSlot(ll->slot, locals).ToU64().value_or(new_h));
    }
    if (node.receiver != nullptr) {
      const EvalVal ev = EvalExpr(design, state, *node.receiver, locals, now, 0u);
      return static_cast<uint32_t>(ev.logic.ToU64().value_or(new_h));
    }
  } else if (node.receiver != nullptr) {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.receiver->node); sr != nullptr) {
      CommitSignalWrite(design, state, sr->signal, hbits, pid);
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&node.receiver->node);
               lr != nullptr && lr->slot < locals.size()) {
      if (active_ref_bindings_ != nullptr && lr->slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[lr->slot].has_value()) {
        const RefBinding& rb = *(*active_ref_bindings_)[lr->slot];
        WriteRefBinding(design, state, rb, std::nullopt, hbits, std::nullopt, locals, now, pid,
                        ir::HvlKind::kNone);
        return static_cast<uint32_t>(
            ReadRefBinding(design, state, rb, now, 0).logic.ToU64().value_or(new_h));
      }
      SetLocalSlotAndNotify(lr->slot, locals, hbits);
    } else if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&node.receiver->node);
               of != nullptr && of->obj_expr != nullptr) {
      uint32_t oh = 0u;
      if (runtime_obj_h.has_value()) {
        oh = *runtime_obj_h;
      } else {
        const EvalVal base = EvalExpr(design, state, *of->obj_expr, locals, now, 0u);
        const ir::HvlKind bk = ResolveReceiverHvlKind(design, base, *of->obj_expr);
        if (detail::CanBeClassObjectKind(bk) && !base.is_string && !base.is_real) {
          oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
        }
      }
      if (oh != 0u) {
        if (auto* obj = hvl_heap.GetObject(ObjectId(oh)); obj != nullptr) {
          const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
          if (const auto fit = cdef.field_index.find(of->field_name);
              fit != cdef.field_index.end()) {
            SetObjFieldAndNotify(oh, static_cast<uint32_t>(fit->second),
                                 HvlValue::FromHandle(new_h));
          } else if (const auto sfit = cdef.static_fields.find(of->field_name);
                     sfit != cdef.static_fields.end()) {
            CommitSignalWrite(design, state, sfit->second, hbits, pid);
          }
        }
      }
    }
  }
  return new_h;
}

uint32_t Kernel::Impl::EnsureWritableContainerForIndexLval(const ir::SimDesign& design,
                                                           StateBuffer& state,
                                                           const ir::HvlIndexLval& target,
                                                           std::vector<Logic4>& locals,
                                                           uint64_t now, ProcessId driver,
                                                           bool assoc_key_is_string,
                                                           bool fallback_four_state,
                                                           uint32_t fallback_width,
                                                           bool fallback_signed) {
  if (target.kind != ir::HvlKind::kQueue && target.kind != ir::HvlKind::kAssocArray) {
    return 0u;
  }
  auto alloc_sig = [&](SignalId raw_sid) -> uint32_t {
    const SignalId sid = ResolveActiveSignal(raw_sid);
    if (!sid.IsValid() || sid.Index() >= design.signals.size()) {
      return 0u;
    }
    const ir::SimSignal& s = design.signals[sid.Index()];
    const bool eih = s.class_id.IsValid() || detail::IsGcTracedHvlKind(s.hvl_elem_kind);
    const uint32_t nh =
        (target.kind == ir::HvlKind::kQueue)
            ? hvl_heap.AllocQueue(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string,
                                  s.queue_capacity, eih, s.embedded_handle_offsets,
                                  s.elem_queue_capacity, s.hvl_elem_kind, s.embedded_handle_kinds,
                                  s.hvl_elem_four_state)
            : hvl_heap.AllocAssocArray(
                  s.hvl_elem_width, s.hvl_elem_signed, s.hvl_key_is_string || assoc_key_is_string,
                  eih, s.hvl_key_class_id.IsValid(), s.embedded_handle_offsets,
                  s.hvl_elem_is_string, s.elem_queue_capacity, s.hvl_elem_kind,
                  s.embedded_handle_kinds, s.hvl_key_width, s.hvl_key_signed, s.hvl_elem_four_state,
                  std::nullopt, s.fixed_array_size, s.fixed_array_lo, s.fixed_array_descending,
                  s.class_id.IsValid() || s.covergroup_id.has_value());
    if (nh != 0u) {
      CommitSignalWrite(design, state, sid, Logic4::FromU64(64u, nh, false), driver);
    } else {
      ReportHeapLimitIfExceeded();
    }
    return nh;
  };
  if (target.handle_sig.IsValid()) {
    return alloc_sig(target.handle_sig);
  }
  if (target.local_slot.has_value() && *target.local_slot < locals.size()) {
    const uint32_t slot = *target.local_slot;
    uint32_t nh = 0u;
    const auto* lmetas =
        (current_local_metas_ != nullptr && slot < current_local_metas_->size())
            ? current_local_metas_
            : ActiveLocalMetasForProc(design, driver);
    if (lmetas != nullptr && slot < lmetas->size()) {
      const ir::LocalSlotMeta& m = (*lmetas)[slot];
      const bool eih = m.class_id.IsValid() || detail::IsGcTracedHvlKind(m.hvl_elem_kind);
      nh = (target.kind == ir::HvlKind::kQueue)
               ? hvl_heap.AllocQueue(m.hvl_elem_width, m.hvl_elem_signed, m.hvl_elem_is_string,
                                     m.queue_capacity, eih, m.embedded_handle_offsets,
                                     m.elem_queue_capacity, m.hvl_elem_kind,
                                     m.embedded_handle_kinds, m.hvl_elem_four_state)
               : hvl_heap.AllocAssocArray(
                     m.hvl_elem_width, m.hvl_elem_signed,
                     m.hvl_key_is_string || assoc_key_is_string, eih, m.hvl_key_class_id.IsValid(),
                     m.embedded_handle_offsets, m.hvl_elem_is_string, m.elem_queue_capacity,
                     m.hvl_elem_kind, m.embedded_handle_kinds, m.hvl_key_width, m.hvl_key_signed,
                     m.hvl_elem_four_state, std::nullopt, m.fixed_array_size, m.fixed_array_lo,
                     m.fixed_array_descending, m.class_id.IsValid() || m.covergroup_id.has_value());
    } else {
      nh = (target.kind == ir::HvlKind::kQueue)
               ? hvl_heap.AllocQueue(fallback_width, fallback_signed, false, 0u, false, {}, 0u,
                                     ir::HvlKind::kNone, {}, fallback_four_state)
               : hvl_heap.AllocAssocArray(fallback_width, fallback_signed, assoc_key_is_string);
    }
    if (nh == 0u) {
      ReportHeapLimitIfExceeded();
      return 0u;
    }
    const Logic4 hbits = Logic4::FromU64(64u, nh, false);
    if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[slot].has_value()) {
      const RefBinding& rb = *(*active_ref_bindings_)[slot];
      WriteRefBinding(design, state, rb, std::nullopt, hbits, std::nullopt, locals, now, driver,
                      ir::HvlKind::kNone);
      return static_cast<uint32_t>(
          ReadRefBinding(design, state, rb, now, 0).logic.ToU64().value_or(nh));
    }
    SetLocalSlotAndNotify(slot, locals, hbits);
    return nh;
  }
  if (target.handle_expr != nullptr) {
    if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&target.handle_expr->node);
        of != nullptr && of->obj_expr != nullptr) {
      if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&of->obj_expr->node); sh != nullptr) {
        if (const SignalId sid = LookupScopeSignal(sh->interface_scope, of->field_name);
            sid.IsValid()) {
          return alloc_sig(sid);
        }
      }
      const EvalVal base = EvalExpr(design, state, *of->obj_expr, locals, now, 0u);
      const ir::HvlKind bk = ResolveReceiverHvlKind(design, base, *of->obj_expr);
      if (detail::CanBeClassObjectKind(bk) && !base.is_string && !base.is_real) {
        const auto oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
        if (auto* obj = hvl_heap.GetObject(ObjectId(oh)); obj != nullptr) {
          const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
          if (const auto fit = cdef.field_index.find(of->field_name);
              fit != cdef.field_index.end()) {
            const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
            const bool eih = fm.class_id.IsValid() || fm.hvl_elem_is_handle ||
                             detail::IsGcTracedHvlKind(fm.hvl_elem_kind);
            uint32_t fsz = 0u;
            int64_t flo = 0;
            bool fdesc = false;
            if (fm.unpacked_dims.size() >= 2u &&
                fm.unpacked_dims[1].kind == ir::HvlKind::kDynArray) {
              fsz = fm.unpacked_dims[1].fixed_size;
              flo = fm.unpacked_dims[1].fixed_lo;
              fdesc = fm.unpacked_dims[1].fixed_descending;
            }
            const uint32_t kw =
                !fm.unpacked_dims.empty() ? fm.unpacked_dims[0].key_width : fm.hvl_key_width;
            const bool ksg =
                !fm.unpacked_dims.empty() ? fm.unpacked_dims[0].key_signed : fm.hvl_key_signed;
            const ir::HvlKind ek =
                (fm.unpacked_dims.size() >= 2u) ? fm.unpacked_dims[1].kind : fm.hvl_elem_kind;
            const uint32_t nh =
                (target.kind == ir::HvlKind::kQueue)
                    ? hvl_heap.AllocQueue(fm.elem_width, fm.elem_signed, fm.hvl_elem_is_string,
                                          fm.queue_capacity, eih, fm.embedded_handle_offsets,
                                          fm.elem_queue_capacity, fm.hvl_elem_kind,
                                          fm.embedded_handle_kinds, fm.four_state)
                    : hvl_heap.AllocAssocArray(
                          fm.elem_width, fm.elem_signed,
                          fm.hvl_key_is_string || assoc_key_is_string, eih,
                          fm.hvl_key_class_id.IsValid(), fm.embedded_handle_offsets,
                          fm.hvl_elem_is_string, fm.elem_queue_capacity, ek,
                          fm.embedded_handle_kinds, kw, ksg, fm.four_state, std::nullopt, fsz, flo,
                          fdesc, fm.class_id.IsValid() || fm.hvl_elem_is_handle);
            if (nh != 0u) {
              SetObjFieldAndNotify(oh, static_cast<uint32_t>(fit->second),
                                   HvlValue::FromHandle(nh));
            } else {
              ReportHeapLimitIfExceeded();
            }
            return nh;
          }
          if (const auto sfit = cdef.static_fields.find(of->field_name);
              sfit != cdef.static_fields.end() && sfit->second.Index() < design.signals.size()) {
            return alloc_sig(sfit->second);
          }
        }
      }
    } else if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&target.handle_expr->node);
               ar != nullptr) {
      const ArrayId ra = ResolveActiveArray(ar->array);
      if (ra.IsValid() && ra.Index() < design.arrays.size()) {
        const ir::SimArray& arr = design.arrays[ra.Index()];
        if (const auto lin = EvalArrayLinearIndex(design, state, arr, ar->indices, locals, now, 0u);
            lin.has_value()) {
          const bool arr_4s = fallback_four_state || arr.elem_four_state;
          const uint32_t nh =
              (target.kind == ir::HvlKind::kQueue)
                  ? hvl_heap.AllocQueue(fallback_width, fallback_signed, false, 0u, false, {}, 0u,
                                        ir::HvlKind::kNone, {}, arr_4s)
                  : hvl_heap.AllocAssocArray(fallback_width, fallback_signed, assoc_key_is_string);
          if (nh != 0u) {
            CommitArrayWrite(state, ra, *lin, Logic4::FromU64(64u, nh, false));
          } else {
            ReportHeapLimitIfExceeded();
          }
          return nh;
        }
      }
    }
  }
  return 0u;
}

}  // namespace svpp::sim
