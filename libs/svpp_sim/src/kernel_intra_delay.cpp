// =============================================================================
// kernel_intra_delay.cpp — Procedural Assignments & Blocking Intra-Delay (= #d)
// =============================================================================

/// @file kernel_intra_delay.cpp
/// @brief Implements `Kernel::Impl::ExecAssignStmt` and IEEE 1800-2023 §9.4.5
///        blocking intra-assignment delay (`lhs = #d rhs;`) target capture,
///        process suspension, and post-delay commit.

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

/// Extracts `width` bits MSB-first starting at `cursor` from `bits` (zero-pads on right if short).
Logic4 ExtractStreamChunkBits(const Logic4& bits, uint32_t& cursor, uint32_t width,
                              bool is_signed) {
  Logic4 out = Logic4::Zero(width, is_signed);
  for (uint32_t i = 0; i < width; ++i) {
    if (cursor == 0u) {
      break;
    }
    --cursor;
    out.SetBit(width - 1u - i, bits.Bit(cursor));
  }
  return out;
}

[[nodiscard]] bool IsSimpleReceiverExpr(const ir::IrExpr* expr) noexcept {
  if (expr == nullptr) {
    return false;
  }
  return std::holds_alternative<ir::SignalReadExpr>(expr->node) ||
         std::holds_alternative<ir::LocalReadExpr>(expr->node) ||
         std::holds_alternative<ir::ThisIrExpr>(expr->node);
}

}  // namespace

Kernel::Impl::CapturedOutTarget Kernel::Impl::CaptureBlockingIntraDelayTarget(
    const ir::SimDesign& design, StateBuffer& state, const ir::IrLvalue& lhs, ProcessId pid,
    uint64_t now) {
  // Pre-allocate an unallocated queue/assoc-array backing slot before `CaptureOutTarget`
  // so `key_expr` and `handle_expr` are each evaluated at most once (e.g. `aa[idx++] = #5 v`).
  if (const auto* hlv = ir::GetBoxedIf<ir::HvlIndexLval>(lhs.target);
      hlv != nullptr &&
      (hlv->kind == ir::HvlKind::kQueue || hlv->kind == ir::HvlKind::kAssocArray)) {
    std::vector<Logic4>& locs = procs[pid.Index()].locals;
    if (hlv->handle_sig.IsValid()) {
      const uint32_t h = static_cast<uint32_t>(ReadEffectiveSignal(state, hlv->handle_sig)
                                                   .value_or(Logic4::Zero(64))
                                                   .ToU64()
                                                   .value_or(0));
      if (h == 0u) {
        const bool key_is_str = hlv->handle_sig.Index() < design.signals.size() &&
                                design.signals[hlv->handle_sig.Index()].hvl_key_is_string;
        (void)EnsureWritableContainerForIndexLval(design, state, *hlv, locs, now, pid, key_is_str);
      }
    } else if (hlv->local_slot.has_value()) {
      const uint32_t slot = *hlv->local_slot;
      uint32_t h = 0u;
      if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[slot].has_value()) {
        h = static_cast<uint32_t>(
            ReadRefBinding(design, state, *(*active_ref_bindings_)[slot], now, 0)
                .logic.ToU64()
                .value_or(0));
      } else if (slot < locs.size()) {
        h = static_cast<uint32_t>(ReadLocalSlot(slot, locs).ToU64().value_or(0));
      }
      if (h == 0u) {
        const bool key_is_str = current_local_metas_ != nullptr &&
                                slot < current_local_metas_->size() &&
                                (*current_local_metas_)[slot].hvl_key_is_string;
        (void)EnsureWritableContainerForIndexLval(design, state, *hlv, locs, now, pid, key_is_str);
      }
    } else if (hlv->handle_expr != nullptr) {
      if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&hlv->handle_expr->node);
          of != nullptr && IsSimpleReceiverExpr(of->obj_expr.get())) {
        const EvalVal cur = EvalExpr(design, state, *hlv->handle_expr, locs, now, 0);
        if (cur.logic.ToU64().value_or(0) == 0u) {
          (void)EnsureWritableContainerForIndexLval(design, state, *hlv, locs, now, pid, false);
        }
      }
    }
  }

  CapturedOutTarget cap = CaptureOutTarget(design, state, lhs, procs[pid.Index()].locals, now, 0);
  if (cap.kind == CapturedOutTarget::Kind::kHvlContainerElem && cap.handle == 0u) {
    if (const auto* hlv = ir::GetBoxedIf<ir::HvlIndexLval>(lhs.target);
        hlv != nullptr &&
        (hlv->kind == ir::HvlKind::kQueue || hlv->kind == ir::HvlKind::kAssocArray)) {
      const uint32_t h = EnsureWritableContainerForIndexLval(
          design, state, *hlv, procs[pid.Index()].locals, now, pid, cap.key_is_str);
      if (h != 0u) {
        cap.handle = h;
        if (hlv->kind == ir::HvlKind::kAssocArray && !cap.key_is_str) {
          if (const auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr && !aa->key_is_string) {
            cap.int_key = aa->NormalizeIntKey(Logic4::FromI64(64u, cap.int_key, true));
          }
        }
      }
    }
  }
  return cap;
}

void Kernel::Impl::SuspendBlockingIntraDelay(ProcessId pid, const ir::IrStmt* cur_stmt,
                                             std::unique_ptr<PendingBlockingIntraDelay> pend,
                                             uint64_t delay_ticks, uint64_t now, bool& suspended) {
  ExecFrame frame;
  frame.kind = ExecFrame::Kind::kBlockingIntraDelay;
  frame.stmt = cur_stmt;
  frame.EnsurePayload().blocking_intra_delay = std::move(pend);
  procs[pid.Index()].frames.push_back(std::move(frame));
  RegisterGcHvlProc(pid);

  if (delay_ticks == 0u) {
    BlockProcess(pid, ProcWaitKind::kInactiveZero);
    if (procs[pid.Index()].is_reactive) {
      re_inactive_queue.push_back(pid);
    } else {
      inactive_queue.push_back(pid);
    }
  } else {
    BlockProcess(pid, ProcWaitKind::kDelay);
    const uint64_t wake_t = (delay_ticks > std::numeric_limits<uint64_t>::max() - now)
                                ? std::numeric_limits<uint64_t>::max()
                                : (now + delay_ticks);
    procs[pid.Index()].waiting_delay_time = wake_t;
    time_wheel[wake_t].wake_procs.push_back(pid);
  }
  suspended = true;
}

void Kernel::Impl::FinishBlockingIntraDelayFrame(const ir::SimDesign& design, StateBuffer& state,
                                                 ProcessId pid, uint64_t now) {
  ProcRuntime& pr = procs[pid.Index()];
  ExecFrame frame = std::move(pr.frames.back());
  pr.PopFrame();
  if (frame.payload == nullptr || frame.payload->blocking_intra_delay == nullptr) {
    return;
  }
  PendingBlockingIntraDelay& pend = *frame.payload->blocking_intra_delay;
  if (pend.kind == PendingBlockingIntraDelay::Kind::kWholeArray) {
    for (uint32_t i = 0u; i < pend.array_snap.size(); ++i) {
      CommitArrayWrite(state, pend.whole_arr, i, pend.array_snap[i]);
    }
    return;
  }
  CommitCapturedOutTarget(
      design, &state, state, pend.target, pend.rhs_val, procs[pid.Index()].locals, now, pid,
      pend.rhs_is_string ? std::optional<std::string_view>(pend.rhs_str) : std::nullopt,
      pend.rhs_hvl_kind);
}

void Kernel::Impl::ExecAssignStmt(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                  const ir::IrStmt* cur_stmt, const ir::AssignIrStmt& node,
                                  uint64_t now, bool& suspended) {
  if (const auto* slv = ir::GetBoxedIf<ir::StreamLval>(node.lhs.target); slv != nullptr) {
    const Logic4 sb =
        EvalStreamSourceBits(design, state, *node.rhs, procs[pid.Index()].locals, now, 0);
    if (!node.non_blocking && node.IntraDelay() != nullptr) {
      if (ShouldHaltExecution()) {
        return;
      }
      CapturedOutTarget cap = CaptureBlockingIntraDelayTarget(design, state, node.lhs, pid, now);
      if (ShouldHaltExecution()) {
        return;
      }
      const EvalVal dv =
          EvalExpr(design, state, *node.IntraDelay(), procs[pid.Index()].locals, now, 0);
      if (ShouldHaltExecution()) {
        return;
      }
      auto pend = std::make_unique<PendingBlockingIntraDelay>();
      pend->kind = PendingBlockingIntraDelay::Kind::kLval;
      pend->target = std::move(cap);
      pend->rhs_val = sb;
      SuspendBlockingIntraDelay(pid, cur_stmt, std::move(pend),
                                ScaleDelayToTicks(design, dv, false), now, suspended);
      return;
    }
    CommitStreamLval(design, state, *slv, sb, procs[pid.Index()].locals, now, pid);
    return;
  }

  if (const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(node.lhs.target);
      alv != nullptr && alv->indices.empty() && !alv->slice.has_value() &&
      node.IntraCycleDelay() == nullptr &&
      std::holds_alternative<ir::ArrayReadExpr>(node.rhs->node) &&
      std::get<ir::ArrayReadExpr>(node.rhs->node).indices.empty()) {
    const ArrayId dst_aid = ResolveActiveArray(alv->array);
    const ArrayId src_aid = ResolveActiveArray(std::get<ir::ArrayReadExpr>(node.rhs->node).array);
    if (dst_aid.IsValid() && src_aid.IsValid() && dst_aid.Index() < design.arrays.size() &&
        src_aid.Index() < design.arrays.size()) {
      const ir::SimArray& dst_arr = design.arrays[dst_aid.Index()];
      const uint32_t n = std::min(dst_arr.total_elems, design.arrays[src_aid.Index()].total_elems);
      std::vector<Logic4> snap;
      snap.reserve(n);
      for (uint32_t i = 0u; i < n; ++i) {
        const std::optional<Logic4> ov =
            (xprop_overlay_ != nullptr) ? ReadXPropOverlayArr(src_aid, i) : std::nullopt;
        const Logic4 v = ov.has_value()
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
          const EvalVal dv = EvalExpr(design, state, *idelay, procs[pid.Index()].locals, now, 0);
          delay_ticks = ScaleDelayToTicks(design, dv, false);
        }
        const bool is_re =
            pid.IsValid() && pid.Index() < procs.size() && procs[pid.Index()].is_reactive;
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
            RecordXPropOverlayArrWrite(design, state, dst_aid, i, snap[i], std::nullopt, 0u, true);
          } else {
            arr_q->push_back(
                NbaArrayWrite{.arr = dst_aid, .linear_idx = i, .value = std::move(snap[i])});
          }
        }
      } else if (const ir::IrExpr* idelay = node.IntraDelay(); idelay != nullptr) {
        const EvalVal dv = EvalExpr(design, state, *idelay, procs[pid.Index()].locals, now, 0);
        if (ShouldHaltExecution()) {
          return;
        }
        auto pend = std::make_unique<PendingBlockingIntraDelay>();
        pend->kind = PendingBlockingIntraDelay::Kind::kWholeArray;
        pend->whole_arr = dst_aid;
        pend->array_snap = std::move(snap);
        SuspendBlockingIntraDelay(pid, cur_stmt, std::move(pend),
                                  ScaleDelayToTicks(design, dv, false), now, suspended);
      } else {
        for (uint32_t i = 0u; i < n; ++i) {
          CommitArrayWrite(state, dst_aid, i, snap[i]);
        }
      }
    }
    return;
  }

  if (const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(node.lhs.target);
      alv != nullptr && !alv->slice.has_value() &&
      !std::holds_alternative<ir::StreamIrExpr>(node.rhs->node)) {
    const ArrayId dst_aid = ResolveActiveArray(alv->array);
    if (dst_aid.IsValid() && dst_aid.Index() < design.arrays.size() &&
        alv->indices.size() < design.arrays[dst_aid.Index()].dims.size()) {
      Logic4 rhs_handle;
      ir::HvlKind rhs_hk = ir::HvlKind::kNone;
      bool rhs_fresh_temp = false;
      if (std::holds_alternative<ir::ConcatIrExpr>(node.rhs->node)) {
        rhs_handle = EvalQueueConcatToHandle(design, state,
                                             std::get<ir::ConcatIrExpr>(node.rhs->node),
                                             procs[pid.Index()].locals, now, 0);
        rhs_hk = ir::HvlKind::kQueue;
        rhs_fresh_temp = true;
      } else {
        EvalVal rhs = EvalExpr(design, state, *node.rhs, procs[pid.Index()].locals, now, 0);
        rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
        rhs_handle = std::move(rhs.logic);
        rhs_fresh_temp = rhs.is_fresh_temp_container;
      }
      if (ShouldHaltExecution()) {
        return;
      }
      auto clone_snap_handle = [&]() -> std::pair<Logic4, ir::HvlKind> {
        ir::HvlKind snap_hk = rhs_hk;
        if (snap_hk != ir::HvlKind::kQueue && snap_hk != ir::HvlKind::kDynArray) {
          const auto raw_h = static_cast<uint32_t>(rhs_handle.ToU64().value_or(0));
          snap_hk = (raw_h != 0u && hvl_heap.GetDynArray(raw_h) == nullptr &&
                     hvl_heap.GetQueue(raw_h) != nullptr)
                        ? ir::HvlKind::kQueue
                        : ir::HvlKind::kDynArray;
        }
        return {CloneContainerIfNeeded(snap_hk, snap_hk, rhs_handle), snap_hk};
      };
      if (node.IntraCycleDelay() != nullptr) {
        const EvalVal cv =
            EvalExpr(design, state, *node.IntraCycleDelay(), procs[pid.Index()].locals, now, 0);
        if (ShouldHaltExecution()) {
          return;
        }
        const uint64_t cycles = cv.logic.ToU64().value_or(0);
        SignalId clk_sig = ResolveCanonicalSignalAlias(design, node.intra->cycle_clk);
        ir::IrEdge clk_edge = node.intra->cycle_edge;
        if (!clk_sig.IsValid() && !design.clockings.empty()) {
          clk_sig = ResolveCanonicalSignalAlias(design, design.clockings[0].clock_sig);
          clk_edge = design.clockings[0].clock_edge;
        }
        if (node.non_blocking) {
          std::vector<NbaArrayWrite> writes;
          ScheduleNbaContainerToSimArray(design, state, dst_aid, alv->indices, rhs_handle, rhs_hk,
                                         procs[pid.Index()].locals, now, writes);
          const bool is_re =
              pid.IsValid() && pid.Index() < procs.size() && procs[pid.Index()].is_reactive;
          if (cycles == 0u || !clk_sig.IsValid()) {
            auto& dst_q = is_re ? re_nba_array_queue : nba_array_queue;
            for (auto& w : writes) dst_q.push_back(std::move(w));
          } else {
            EnqueuePendingCycleArrayDriveRaw(clk_sig, clk_edge, nullptr, cycles, 0u, is_re,
                                             std::move(writes));
          }
        } else {
          CapturedOutTarget cap =
              CaptureBlockingIntraDelayTarget(design, state, node.lhs, pid, now);
          if (ShouldHaltExecution()) {
            return;
          }
          auto [rhs_snap, snap_hk] = clone_snap_handle();
          if (cycles == 0u || !clk_sig.IsValid()) {
            CommitCapturedOutTarget(design, &state, state, cap, rhs_snap,
                                    procs[pid.Index()].locals, now, pid, std::nullopt, snap_hk);
          } else {
            auto pend = std::make_unique<PendingBlockingIntraDelay>();
            pend->kind = PendingBlockingIntraDelay::Kind::kLval;
            pend->target = std::move(cap);
            pend->rhs_val = std::move(rhs_snap);
            pend->rhs_hvl_kind = snap_hk;
            ExecFrame delay_commit;
            delay_commit.kind = ExecFrame::Kind::kBlockingIntraDelay;
            delay_commit.stmt = cur_stmt;
            delay_commit.EnsurePayload().blocking_intra_delay = std::move(pend);
            procs[pid.Index()].frames.push_back(std::move(delay_commit));
            RegisterGcHvlProc(pid);
            procs[pid.Index()].frames.push_back(ExecFrame{
                .kind = ExecFrame::Kind::kCycleDelay,
                .stmt = cur_stmt,
                .remaining = static_cast<int64_t>(cycles),
                .cycle_clk = clk_sig,
                .cycle_edge = clk_edge,
            });
          }
        }
      } else if (node.non_blocking) {
        uint64_t nba_delay_ticks = 0u;
        if (const ir::IrExpr* idelay = node.IntraDelay(); idelay != nullptr) {
          const EvalVal dv = EvalExpr(design, state, *idelay, procs[pid.Index()].locals, now, 0);
          nba_delay_ticks = ScaleDelayToTicks(design, dv, false);
        }
        ScheduleNbaLvalue(design, state, node.lhs, rhs_handle, procs[pid.Index()].locals, now, pid,
                          nba_delay_ticks, rhs_hk, rhs_fresh_temp);
      } else if (node.IntraDelay() != nullptr) {
        CapturedOutTarget cap = CaptureBlockingIntraDelayTarget(design, state, node.lhs, pid, now);
        if (ShouldHaltExecution()) {
          return;
        }
        auto [rhs_snap, snap_hk] = clone_snap_handle();
        const EvalVal dv =
            EvalExpr(design, state, *node.IntraDelay(), procs[pid.Index()].locals, now, 0);
        if (ShouldHaltExecution()) {
          return;
        }
        auto pend = std::make_unique<PendingBlockingIntraDelay>();
        pend->kind = PendingBlockingIntraDelay::Kind::kLval;
        pend->target = std::move(cap);
        pend->rhs_val = std::move(rhs_snap);
        pend->rhs_hvl_kind = snap_hk;
        SuspendBlockingIntraDelay(pid, cur_stmt, std::move(pend),
                                  ScaleDelayToTicks(design, dv, false), now, suspended);
      } else {
        (void)WriteContainerToSimArray(design, state, dst_aid, alv->indices, rhs_handle, rhs_hk,
                                       procs[pid.Index()].locals, now, 0u);
      }
      return;
    }
  }

  if (ResolveLvalHvlKind(design, node.lhs) == ir::HvlKind::kQueue &&
      std::holds_alternative<ir::ConcatIrExpr>(node.rhs->node)) {
    const auto& cat = std::get<ir::ConcatIrExpr>(node.rhs->node);
    const Logic4 qh =
        EvalQueueConcatToHandle(design, state, cat, procs[pid.Index()].locals, now, 0);
    if (!node.non_blocking && node.IntraDelay() != nullptr) {
      if (ShouldHaltExecution()) {
        return;
      }
      CapturedOutTarget cap = CaptureBlockingIntraDelayTarget(design, state, node.lhs, pid, now);
      if (ShouldHaltExecution()) {
        return;
      }
      const EvalVal dv =
          EvalExpr(design, state, *node.IntraDelay(), procs[pid.Index()].locals, now, 0);
      if (ShouldHaltExecution()) {
        return;
      }
      auto pend = std::make_unique<PendingBlockingIntraDelay>();
      pend->kind = PendingBlockingIntraDelay::Kind::kLval;
      pend->target = std::move(cap);
      pend->rhs_val = qh;
      pend->rhs_hvl_kind = ir::HvlKind::kQueue;
      SuspendBlockingIntraDelay(pid, cur_stmt, std::move(pend),
                                ScaleDelayToTicks(design, dv, false), now, suspended);
      return;
    }
    CommitBlockingLvalue(design, state, node.lhs, qh, procs[pid.Index()].locals, now, pid,
                         std::nullopt, ir::HvlKind::kQueue);
    return;
  }

  EvalVal rhs =
      EvalExpr(design, state, *node.rhs, procs[pid.Index()].locals, now, 0, node.lhs.width);
  CoerceAssignRhs(design, node.lhs, rhs);
  const bool is_stream_rhs = std::holds_alternative<ir::StreamIrExpr>(node.rhs->node);
  const ir::HvlKind lhs_hk = ResolveLvalHvlKind(design, node.lhs);
  if (is_stream_rhs && !rhs.is_string && lhs_hk == ir::HvlKind::kString) {
    rhs.str = detail::UnpackBitsToString(rhs.logic);
    rhs.is_string = true;
  }
  if (!node.non_blocking && node.IntraCycleDelay() == nullptr && node.IntraDelay() != nullptr) {
    if (ShouldHaltExecution()) {
      return;
    }
    CapturedOutTarget cap = CaptureBlockingIntraDelayTarget(design, state, node.lhs, pid, now);
    if (ShouldHaltExecution()) {
      return;
    }
    ir::HvlKind eff_rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
    Logic4 rhs_snap = std::move(rhs.logic);
    if (is_stream_rhs && (lhs_hk == ir::HvlKind::kQueue || lhs_hk == ir::HvlKind::kDynArray)) {
      uint32_t ew = 32u;
      bool esigned = true;
      bool e4s = rhs_snap.HasUnknown();
      if (const auto* sl = std::get_if<ir::SignalLval>(&node.lhs.target); sl != nullptr) {
        const SignalId rs = ResolveActiveSignal(sl->signal);
        ew = design.signals[rs.Index()].hvl_elem_width;
        esigned = design.signals[rs.Index()].hvl_elem_signed;
        e4s = design.signals[rs.Index()].hvl_elem_four_state;
      } else if (const auto* ll = std::get_if<ir::LocalLval>(&node.lhs.target);
                 ll != nullptr && current_local_metas_ != nullptr &&
                 ll->slot < current_local_metas_->size()) {
        ew = (*current_local_metas_)[ll->slot].hvl_elem_width;
        esigned = (*current_local_metas_)[ll->slot].hvl_elem_signed;
        e4s = (*current_local_metas_)[ll->slot].hvl_elem_four_state;
      } else if (cap.kind == CapturedOutTarget::Kind::kObjField) {
        if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(node.lhs.target); ofl != nullptr) {
          if (const auto* obj = hvl_heap.GetObject(ObjectId(cap.handle)); obj != nullptr) {
            const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
            if (const auto fit = cdef.field_index.find(ofl->field_name);
                fit != cdef.field_index.end()) {
              ew = cdef.fields[fit->second].elem_width;
              esigned = cdef.fields[fit->second].elem_signed;
              e4s = cdef.fields[fit->second].four_state;
            }
          }
        }
      }
      ew = std::max<uint32_t>(1u, ew);
      const uint32_t count = rhs_snap.Width() / ew;
      uint32_t cursor = rhs_snap.Width();
      uint32_t handle = 0u;
      if (lhs_hk == ir::HvlKind::kQueue) {
        handle =
            hvl_heap.AllocQueue(ew, esigned, false, 0u, false, {}, 0u, ir::HvlKind::kNone, {}, e4s);
        if (auto* q = hvl_heap.GetQueue(handle); q != nullptr) {
          for (uint32_t k = 0u; k < count; ++k) {
            q->PushBack(HvlValue::FromLogic(ExtractStreamChunkBits(rhs_snap, cursor, ew, esigned)));
          }
          if (!CheckHeapBudget(q->ElemBytes())) {
            q->Clear();
            return;
          }
        }
      } else {
        handle = hvl_heap.AllocDynArray(ew, esigned, false, 0u, e4s);
        if (auto* da = hvl_heap.GetDynArray(handle); da != nullptr) {
          da->Reserve(count);
          for (uint32_t k = 0u; k < count; ++k) {
            da->PushBack(
                HvlValue::FromLogic(ExtractStreamChunkBits(rhs_snap, cursor, ew, esigned)));
          }
          if (!CheckHeapBudget(da->ElemBytes())) {
            da->Clear();
            return;
          }
        }
      }
      rhs_snap = Logic4::FromU64(64u, handle, false);
      eff_rhs_hk = lhs_hk;
    } else if (is_stream_rhs && lhs_hk != ir::HvlKind::kString) {
      if (node.lhs.width > rhs_snap.Width()) {
        rhs_snap =
            rhs_snap.Resize(node.lhs.width, false).Shl(node.lhs.width - rhs_snap.Width());
      }
    } else if (!rhs.is_string &&
               (eff_rhs_hk == ir::HvlKind::kQueue || eff_rhs_hk == ir::HvlKind::kDynArray ||
                eff_rhs_hk == ir::HvlKind::kAssocArray)) {
      rhs_snap = CloneContainerIfNeeded(eff_rhs_hk, eff_rhs_hk, rhs_snap);
    }
    const EvalVal dv =
        EvalExpr(design, state, *node.IntraDelay(), procs[pid.Index()].locals, now, 0);
    if (ShouldHaltExecution()) {
      return;
    }
    auto pend = std::make_unique<PendingBlockingIntraDelay>();
    pend->kind = PendingBlockingIntraDelay::Kind::kLval;
    pend->target = std::move(cap);
    pend->rhs_val = std::move(rhs_snap);
    pend->rhs_str = std::move(rhs.str);
    pend->rhs_is_string = rhs.is_string;
    pend->is_stream_rhs = false;
    pend->rhs_hvl_kind = eff_rhs_hk;
    SuspendBlockingIntraDelay(pid, cur_stmt, std::move(pend), ScaleDelayToTicks(design, dv, false),
                              now, suspended);
    return;
  }

  if (is_stream_rhs && lhs_hk != ir::HvlKind::kString &&
      TryAssignStreamToCollection(design, state, node.lhs, rhs.logic, procs[pid.Index()].locals,
                                  now)) {
    return;
  }
  if (is_stream_rhs && lhs_hk != ir::HvlKind::kString && node.lhs.width > rhs.logic.Width()) {
    rhs.logic = rhs.logic.Resize(node.lhs.width, false).Shl(node.lhs.width - rhs.logic.Width());
  }
  if (node.IntraCycleDelay() != nullptr) {
    ScheduleIntraCycleDrive(design, state, node, rhs.logic, procs[pid.Index()].locals, now, pid);
  } else if (node.non_blocking) {
    uint64_t nba_delay_ticks = 0u;
    if (const ir::IrExpr* idelay = node.IntraDelay(); idelay != nullptr) {
      const EvalVal dv = EvalExpr(design, state, *idelay, procs[pid.Index()].locals, now, 0);
      nba_delay_ticks = ScaleDelayToTicks(design, dv, false);
    }
    const ir::HvlKind rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
    ScheduleNbaLvalue(design, state, node.lhs, rhs.logic, procs[pid.Index()].locals, now, pid,
                      nba_delay_ticks, rhs_hk, rhs.is_fresh_temp_container);
  } else {
    const ir::HvlKind rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
    CommitBlockingLvalue(design, state, node.lhs, rhs.logic, procs[pid.Index()].locals, now, pid,
                         rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt,
                         rhs_hk, rhs.is_fresh_temp_container);
  }
}

}  // namespace svpp::sim
