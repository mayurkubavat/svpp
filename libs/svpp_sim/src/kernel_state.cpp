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

void Kernel::Impl::RecordClockingHistory(uint64_t t, const StateBuffer& st) {
  if (!track_clocking_history) {
    return;
  }
  const size_t n = st.SignalCount();
  if (sig_history.size() != n) {
    sig_history.resize(n);
  }
  for (size_t i = 0; i < n; ++i) {
    const auto v = st.ReadEffective(SignalId(static_cast<uint32_t>(i)));
    if (!v.has_value()) {
      continue;
    }
    auto& hist = sig_history[i];
    if (!hist.empty() && hist.back().first == t) {
      hist.back().second = *v;
    } else if (hist.empty() || !EvalCaseEq(hist.back().second, *v, false).IsTrue()) {
      hist.emplace_back(t, *v);
    }
  }
}

void Kernel::Impl::CommitSignalWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                     const Logic4& new_val, ProcessId driver) {
  if (xprop_overlay_ != nullptr) {
    RecordXPropOverlaySigWrite(design, state, sig, new_val, std::nullopt, 0u, false);
    return;
  }
  if (!proc_assigns.empty() && !in_proc_assign_commit_ && proc_assigns.contains(sig.raw)) {
    return;
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  if (!meta.four_state && !new_val.IsKnown()) {
    WarnTwoStateXLoss(design, meta.full_path, sig, std::nullopt, new_val,
                      owner_kernel_ != nullptr ? owner_kernel_->now_ : 0u);
  }
  const bool exact = (new_val.Width() == meta.width && new_val.IsSigned() == meta.is_signed &&
                      (meta.four_state || new_val.IsKnown()));
  Logic4 sized_buf;
  const Logic4* val_ptr = &new_val;
  if (!exact) {
    sized_buf = ResizeForAssign(new_val, meta.width, meta.is_signed);
    if (!meta.four_state) {
      sized_buf = sized_buf.ToTwoState();
    }
    val_ptr = &sized_buf;
  }
  Logic4 prev;
  Logic4 cur;
  const auto changed = state.DepositWithChange(sig, *val_ptr, prev, cur);
  if (!changed.has_value() || !*changed) {
    return;
  }
  OnSignalChanged(sig, prev, cur, driver);
}

void Kernel::Impl::CommitNetDriverWrite(const ir::SimDesign& design, StateBuffer& state,
                                        NetId net_id, DriverId drv_id, const Logic4& slice_val,
                                        ProcessId driver) {
  const ir::SimNet& net = design.nets[net_id.Index()];
  if (drv_id.Index() >= net.drivers.size()) {
    return;
  }
  const ir::NetDriverSlot& slot = net.drivers[drv_id.Index()];
  net_drivers[net_id.Index()][drv_id.Index()] = slice_val.Resize(slot.width, false);

  if (net.resolution_fn.has_value()) {
    const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
    const Logic4 resolved =
        ResolveUserNettype(design, state, net, net_drivers[net_id.Index()], cur_now);
    CommitSignalWrite(design, state, net.signal, resolved, driver);
    return;
  }
  if (net.is_real) {
    // Unresolved real net (`wreal` / `nettype real` without custom resolution fn): single/last
    // driver wins without 4-state bit tri-resolution corrupting IEEE-754 bits.
    CommitSignalWrite(design, state, net.signal, net_drivers[net_id.Index()][drv_id.Index()],
                      driver);
    return;
  }

  // Build full-width driver vectors padded with Z outside each driver's bit slice.
  std::vector<Logic4> full_drivers;
  full_drivers.reserve(net.drivers.size());
  for (size_t i = 0; i < net.drivers.size(); ++i) {
    const ir::NetDriverSlot& ds = net.drivers[i];
    if (ds.bit_lsb == 0u && ds.width == net.width) {
      full_drivers.push_back(net_drivers[net_id.Index()][i]);
    } else {
      Logic4 padded = Logic4::AllZ(net.width, false);
      const Logic4& dv = net_drivers[net_id.Index()][i];
      for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
        padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
      }
      full_drivers.push_back(std::move(padded));
    }
  }
  const Logic4 resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
  CommitSignalWrite(design, state, net.signal, resolved, driver);
}

void Kernel::Impl::OnSignalChanged(SignalId sig, const Logic4& old_val, const Logic4& new_val,
                                   ProcessId driver) {
  if (sig.Index() < lp_prev_state.size()) {
    lp_prev_state[sig.Index()] = new_val;
  }
  if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
    owner_kernel_->hook_->OnValueChange(owner_kernel_->now_, current_delta, sig, new_val, driver);
  }
  if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
    owner_kernel_->code_cov_->RecordSignalChange(sig, old_val, new_val);
  }
  if (vcd.IsOpen() && owner_kernel_ != nullptr) {
    vcd.RecordChange(owner_kernel_->now_, sig, new_val);
  }

  // Wake static fanout (continuous assigns, gates, always_comb).
  // IEEE 1800-2023 §9.2.2.2: an `always_comb` process does not self-trigger on its own
  // intermediate blocking writes within the same activation.
  for (ProcessId pid : static_fanout[sig.Index()]) {
    if (pid == driver) {
      continue;
    }
    EnqueueActive(pid);
  }

  // Record sampled-value clock edge for procedural `$past`/`$rose`/`$fell`/`$stable`/`$changed`.
  RecordSampledClockEdge(sig, old_val, new_val);

  // Evaluate true asynchronous `disable iff` & `accept_on`/`reject_on` aborts immediately!
  if (owner_kernel_ != nullptr) {
    CheckAsyncSvaAbortsForSignal(owner_kernel_->design_, owner_kernel_->state_, sig,
                                 owner_kernel_->now_);
  }

  // Schedule concurrent SVA monitors triggered by this clock edge (evaluated in Observed region).
  if (sig.Index() < sva_by_clock.size() && !sva_by_clock[sig.Index()].empty() &&
      owner_kernel_ != nullptr) {
    const Bit4 old_lsb = old_val.Bit(0);
    const Bit4 new_lsb = new_val.Bit(0);
    for (uint32_t aid : sva_by_clock[sig.Index()]) {
      if (MatchesEdge(owner_kernel_->design_.assertions[aid].clock_edge, old_lsb, new_lsb)) {
        if (std::ranges::find(pending_sva_ticks, aid) == pending_sva_ticks.end()) {
          pending_sva_ticks.push_back(aid);
        }
      }
    }
  }

  // Schedule event-triggered `covergroup @(event)` instances (sampled in Observed region).
  if (!event_cov_triggers.empty() && owner_kernel_ != nullptr) {
    const Bit4 old_lsb = old_val.Bit(0);
    const Bit4 new_lsb = new_val.Bit(0);
    for (const EventCovTrigger& trig : event_cov_triggers) {
      if (trig.cg_id >= owner_kernel_->design_.covergroups.size()) {
        continue;
      }
      const ir::SimCovergroup& scg = owner_kernel_->design_.covergroups[trig.cg_id];
      for (const ir::Sensitivity& sens : scg.event_sensitivity) {
        if (sens.signal == sig && MatchesEdge(sens.edge, old_lsb, new_lsb)) {
          if (std::ranges::find(pending_cov_samples, trig.cg_handle) == pending_cov_samples.end()) {
            pending_cov_samples.push_back(trig.cg_handle);
          }
          break;
        }
      }
    }
  }

  // Sample clocking block inputs & advance intra-cycle drives BEFORE waking dynamic waiters.
  if (owner_kernel_ != nullptr) {
    OnClockingEventsForSignal(owner_kernel_->design_, owner_kernel_->state_, sig, old_val, new_val,
                              owner_kernel_->now_);
    ReevalProcAssignsOnDepChange(owner_kernel_->design_, owner_kernel_->state_, sig,
                                 owner_kernel_->now_);
    ReevalDynamicForcesOnDepChange(owner_kernel_->design_, owner_kernel_->state_, sig,
                                   owner_kernel_->now_);
  }

  // Wake dynamic event waiters (`@(posedge clk)`, `@(negedge rst)`, `@(*)`).
  if (!dynamic_waiters[sig.Index()].empty()) {
    const Bit4 old_lsb = old_val.Bit(0);
    const Bit4 new_lsb = new_val.Bit(0);
    std::vector<DynamicWaiter> remaining;
    for (const DynamicWaiter& w : dynamic_waiters[sig.Index()]) {
      const bool iff_ok = w.iff_expr == nullptr || owner_kernel_ == nullptr ||
                          EvalEventIffGuard(owner_kernel_->design_, owner_kernel_->state_,
                                            w.iff_expr, owner_kernel_->now_);
      if (MatchesEdge(w.edge, old_lsb, new_lsb) && iff_ok) {
        const bool is_ambig = IsAmbiguousEdge(w.edge, old_lsb, new_lsb);
        if (procs[w.proc.Index()].waiting_event) {
          procs[w.proc.Index()].waiting_event = false;
          if (is_ambig) {
            procs[w.proc.Index()].pending_ambiguous_edge = true;
          } else {
            procs[w.proc.Index()].pending_definite_edge = true;
          }
          if (owner_kernel_ != nullptr &&
              procs[w.proc.Index()].last_deferred_assert_time == owner_kernel_->now_ &&
              w.proc.Index() < owner_kernel_->design_.processes.size()) {
            const auto pk = owner_kernel_->design_.processes[w.proc.Index()].kind;
            if (pk == ir::SimProcessKind::kAlways || pk == ir::SimProcessKind::kAlwaysComb ||
                pk == ir::SimProcessKind::kAlwaysFf || pk == ir::SimProcessKind::kAlwaysLatch) {
              FlushDeferredAssertionsForProcess(w.proc);
            }
          }
          EnqueueActive(w.proc);
        }
      } else if (procs[w.proc.Index()].waiting_event) {
        remaining.push_back(w);
      }
    }
    dynamic_waiters[sig.Index()] = std::move(remaining);
  }

  // Check interactive watchpoints (after fanout/waiters are queued so resume is deterministic).
  if (owner_kernel_ != nullptr && debugger.HasActiveBreakpoints() && !pending_stop.has_value()) {
    if (auto hit = debugger.CheckWatchHit(sig, new_val, owner_kernel_->now_, current_delta,
                                          &owner_kernel_->state_);
        hit.has_value()) {
      pending_stop = std::move(*hit);
    }
  }
}

void Kernel::Impl::EnqueueActive(ProcessId pid) {
  ProcRuntime& pr = procs[pid.Index()];
  if (!pr.queued_active && !pr.finished && !pr.suspended && !pr.killed) {
    pr.queued_active = true;
    if (pr.is_reactive) {
      reactive_queue.push_back(pid);
    } else {
      active_queue.push_back(pid);
    }
  }
}

void Kernel::Impl::CommitArrayWrite(StateBuffer& state, ArrayId arr, uint32_t linear_idx,
                                    const Logic4& val, std::optional<int64_t> slice_lsb,
                                    uint32_t slice_width) {
  if (xprop_overlay_ != nullptr && owner_kernel_ != nullptr) {
    RecordXPropOverlayArrWrite(owner_kernel_->design_, state, arr, linear_idx, val, slice_lsb,
                               slice_width, false);
    return;
  }
  if (owner_kernel_ != nullptr && arr.Index() < owner_kernel_->design_.arrays.size() &&
      !owner_kernel_->design_.arrays[arr.Index()].elem_four_state && !val.IsKnown()) {
    WarnTwoStateXLoss(owner_kernel_->design_, owner_kernel_->design_.arrays[arr.Index()].full_path,
                      std::nullopt, arr, val, owner_kernel_->now_);
  }
  const auto old_val = state.ReadArrayElem(arr, linear_idx);
  if (!old_val.has_value()) {
    return;
  }
  const Logic4 updated =
      slice_lsb.has_value() ? ApplySliceWrite(*old_val, val, *slice_lsb, slice_width) : val;
  const auto wr = state.WriteArrayElem(arr, linear_idx, updated);
  if (!wr.has_value()) {
    return;
  }
  const auto after_val = state.ReadArrayElem(arr, linear_idx);
  if (after_val.has_value() && *after_val != *old_val) {
    if (vcd.IsOpen() && owner_kernel_ != nullptr) {
      vcd.RecordArrayChange(owner_kernel_->now_, arr, linear_idx, *after_val);
    }
    if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
      owner_kernel_->hook_->OnArrayValueChange(owner_kernel_->now_, current_delta, arr, linear_idx,
                                               *after_val, ProcessId::Invalid());
    }
    if (arr.Index() < array_fanout.size()) {
      for (ProcessId pid : array_fanout[arr.Index()]) {
        EnqueueActive(pid);
      }
    }
  }
}

void Kernel::Impl::ScheduleClockingSkewWrite(const ir::SimDesign& design, StateBuffer& state,
                                             SignalId sig, Logic4 val, uint64_t delay, uint64_t now,
                                             ProcessId driver) {
  time_wheel[now + delay].ext_callbacks.emplace_back(
      [this, &design, &state, sig, v = std::move(val), driver]() {
        CommitSignalWrite(design, state, sig, v, driver);
      });
}

ir::HvlKind Kernel::Impl::ResolveLvalHvlKind(const ir::SimDesign& design,
                                             const ir::IrLvalue& lv) const noexcept {
  if (lv.hvl_kind != ir::HvlKind::kNone) {
    return lv.hvl_kind;
  }
  if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target);
      sl != nullptr && sl->signal.Index() < design.signals.size()) {
    return design.signals[sl->signal.Index()].hvl_kind;
  }
  if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target);
      ll != nullptr && current_local_metas_ != nullptr && ll->slot < current_local_metas_->size()) {
    return (*current_local_metas_)[ll->slot].hvl_kind;
  }
  if (const auto* of = std::get_if<ir::ObjFieldLval>(&lv.target); of != nullptr) {
    if (std::holds_alternative<ir::ThisIrExpr>(of->obj_expr->node) && current_this_.IsValid()) {
      if (const auto* obj = hvl_heap.GetObject(current_this_);
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].hvl_kind;
        }
      }
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&of->obj_expr->node);
        lr != nullptr && current_local_metas_ != nullptr &&
        lr->slot < current_local_metas_->size()) {
      const ClassId cid = (*current_local_metas_)[lr->slot].class_id;
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].hvl_kind;
        }
      }
    }
    for (const ir::SimClassDef& cdef : design.classes) {
      if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
        if (cdef.fields[fit->second].hvl_kind != ir::HvlKind::kNone) {
          return cdef.fields[fit->second].hvl_kind;
        }
      }
    }
  }
  return ir::HvlKind::kNone;
}

Logic4 Kernel::Impl::EvalQueueConcatToHandle(const ir::SimDesign& design, const StateBuffer& state,
                                             const ir::ConcatIrExpr& cat,
                                             const std::vector<Logic4>& locals, uint64_t now,
                                             uint32_t rec_depth) {
  std::deque<HvlValue> out_elems;
  uint32_t elem_w = 64u;
  bool elem_sg = false;
  bool elem_str = false;
  for (const ir::IrExprPtr& part : cat.parts) {
    if (part == nullptr) {
      continue;
    }
    const EvalVal pv = EvalExpr(design, state, *part, locals, now, rec_depth + 1);
    const ir::HvlKind pk = InferReceiverHvlKind(design, *part);
    const auto ph = static_cast<uint32_t>(pv.logic.ToU64().value_or(0));
    if (pk == ir::HvlKind::kQueue) {
      if (const auto* sq = hvl_heap.GetQueue(ph); sq != nullptr) {
        elem_w = sq->elem_width;
        elem_sg = sq->elem_signed;
        elem_str = sq->elem_string;
        out_elems.insert(out_elems.end(), sq->elems.begin(), sq->elems.end());
      }
    } else if (pk == ir::HvlKind::kDynArray) {
      if (const auto* sda = hvl_heap.GetDynArray(ph); sda != nullptr) {
        elem_w = sda->elem_width;
        elem_sg = sda->elem_signed;
        elem_str = sda->elem_string;
        out_elems.insert(out_elems.end(), sda->elems.begin(), sda->elems.end());
      }
    } else {
      out_elems.push_back(pv.is_string ? HvlValue::FromString(pv.str)
                                       : HvlValue::FromLogic(pv.logic));
    }
  }
  const uint32_t qh = hvl_heap.AllocQueue(elem_w, elem_sg, elem_str, 0u);
  if (auto* dq = hvl_heap.GetQueue(qh); dq != nullptr) {
    dq->elems = std::move(out_elems);
  }
  return Logic4::FromU64(64u, qh, false);
}

Logic4 Kernel::Impl::CloneContainerIfNeeded(ir::HvlKind dst_hk, ir::HvlKind src_hk,
                                            const Logic4& rhs, uint32_t capacity) {
  if (dst_hk != ir::HvlKind::kAssocArray && dst_hk != ir::HvlKind::kQueue &&
      dst_hk != ir::HvlKind::kDynArray) {
    return rhs;
  }
  const auto src_h = static_cast<uint32_t>(rhs.ToU64().value_or(0));
  if (src_h == 0u) {
    return rhs;
  }
  const ir::HvlKind eff_src = (src_hk == ir::HvlKind::kAssocArray ||
                               src_hk == ir::HvlKind::kQueue || src_hk == ir::HvlKind::kDynArray)
                                  ? src_hk
                                  : dst_hk;
  if (dst_hk == ir::HvlKind::kAssocArray) {
    if (const auto* src = hvl_heap.GetAssocArray(src_h); src != nullptr) {
      const uint32_t dst_h =
          hvl_heap.AllocAssocArray(src->elem_width, src->elem_signed, src->key_is_string,
                                   src->elem_is_handle, src->key_is_handle);
      const auto* src2 = hvl_heap.GetAssocArray(src_h);
      auto* dst = hvl_heap.GetAssocArray(dst_h);
      if (src2 != nullptr && dst != nullptr) {
        dst->int_map = src2->int_map;
        dst->str_map = src2->str_map;
        dst->default_value = src2->default_value;
      }
      return Logic4::FromU64(64u, dst_h, false);
    }
  } else if (dst_hk == ir::HvlKind::kQueue) {
    // Allocate only the retained prefix. Charging or releasing discarded
    // elements would change the memory available to unrelated heap objects.
    const auto clone = [&](const auto* src, auto get_source) {
      const uint32_t dst_h = hvl_heap.AllocQueue(src->elem_width, src->elem_signed,
                                                 src->elem_string, capacity, src->elem_is_handle);
      auto* dst = hvl_heap.GetQueue(dst_h);
      if (!dst) {
        ReportHeapLimitIfExceeded();
        return Logic4::Zero(64, false);
      }
      // AllocQueue may have moved the source queue.
      const auto& elems = get_source()->elems;
      const size_t count = capacity ? std::min<size_t>(capacity, elems.size()) : elems.size();
      for (size_t i = 0; i < count; ++i) {
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(elems[i]))) {
          return Logic4::Zero(64, false);
        }
        dst->elems.push_back(elems[i]);
      }
      if (count != elems.size()) {
        stdout_buf +=
            "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n";
      }
      return Logic4::FromU64(64u, dst_h, false);
    };
    if (eff_src == ir::HvlKind::kDynArray) {
      if (const auto* src = hvl_heap.GetDynArray(src_h)) {
        return clone(src, [&] { return hvl_heap.GetDynArray(src_h); });
      }
    } else if (const auto* src = hvl_heap.GetQueue(src_h)) {
      return clone(src, [&] { return hvl_heap.GetQueue(src_h); });
    }
  } else if (dst_hk == ir::HvlKind::kDynArray) {
    if (eff_src == ir::HvlKind::kQueue) {
      if (const auto* src = hvl_heap.GetQueue(src_h); src != nullptr) {
        const uint32_t dst_h =
            hvl_heap.AllocDynArray(src->elem_width, src->elem_signed, src->elem_string, 0u, false,
                                   0, false, src->elem_is_handle);
        const auto* src2 = hvl_heap.GetQueue(src_h);
        auto* dst = hvl_heap.GetDynArray(dst_h);
        if (src2 != nullptr && dst != nullptr) {
          dst->elems.assign(src2->elems.begin(), src2->elems.end());
        }
        return Logic4::FromU64(64u, dst_h, false);
      }
    } else if (const auto* src = hvl_heap.GetDynArray(src_h); src != nullptr) {
      const uint32_t dst_h =
          hvl_heap.AllocDynArray(src->elem_width, src->elem_signed, src->elem_string, 0u, false,
                                 src->index_lo, src->index_descending, src->elem_is_handle);
      const auto* src2 = hvl_heap.GetDynArray(src_h);
      auto* dst = hvl_heap.GetDynArray(dst_h);
      if (src2 != nullptr && dst != nullptr) {
        dst->elems = src2->elems;
      }
      return Logic4::FromU64(64u, dst_h, false);
    }
  }
  return rhs;
}

void Kernel::Impl::CommitBlockingLvalue(const ir::SimDesign& design, StateBuffer& state,
                                        const ir::IrLvalue& lv, const Logic4& rhs,
                                        std::vector<Logic4>& locals, uint64_t now, ProcessId driver,
                                        std::optional<std::string_view> rhs_str,
                                        ir::HvlKind rhs_hvl_kind) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (rhs_str.has_value() && target.signal.Index() < design.signals.size() &&
              design.signals[target.signal.Index()].hvl_kind == ir::HvlKind::kString) {
            if (target.signal.Index() >= string_signals.size()) {
              string_signals.resize(design.signals.size());
            }
            string_signals[target.signal.Index()] = std::string(*rhs_str);
            return;
          }
          if (!target.slice.has_value()) {
            const ir::HvlKind shk = (target.signal.Index() < design.signals.size())
                                        ? design.signals[target.signal.Index()].hvl_kind
                                        : ir::HvlKind::kNone;
            const Logic4 val_to_write = CloneContainerIfNeeded(
                shk, rhs_hvl_kind, rhs,
                shk == ir::HvlKind::kQueue ? design.signals[target.signal.Index()].queue_capacity
                                           : 0u);
            if (target.clocking_skew > 0) {
              ScheduleClockingSkewWrite(design, state, target.signal, val_to_write,
                                        target.clocking_skew, now, driver);
            } else {
              CommitSignalWrite(design, state, target.signal, val_to_write, driver);
            }
          } else {
            const auto cur = state.ReadDriven(target.signal);
            if (!cur.has_value())
              return;
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
              if (!iv.logic.IsKnown()) {
                if (IsXPropEnabled(driver)) {
                  const Logic4 slice_rhs =
                      (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
                          ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
                          : rhs;
                  ApplyXPropUnknownSliceWrite(design, state, target.signal, iv.logic, slice_rhs,
                                              target.slice->width, false, driver);
                }
                return;
              }
              lsb = static_cast<int64_t>(
                  iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
            }
            const Logic4 slice_rhs = (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
                                         ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
                                         : rhs;
            if (xprop_overlay_ != nullptr) {
              RecordXPropOverlaySigWrite(design, state, target.signal, slice_rhs, lsb,
                                         target.slice->width, false);
              return;
            }
            const Logic4 updated = ApplySliceWrite(*cur, slice_rhs, lsb, target.slice->width);
            CommitSignalWrite(design, state, target.signal, updated, driver);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          const ir::SimArray& arr = design.arrays[target.array.Index()];
          const auto lin = EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
          if (!lin.has_value()) {
            if (IsXPropEnabled(driver)) {
              std::optional<int64_t> slice_lsb;
              uint32_t slice_w = 0;
              std::optional<Logic4> unk_slice;
              if (target.slice.has_value()) {
                int64_t lsb = target.slice->const_lsb;
                if (target.slice->lsb_expr != nullptr) {
                  const EvalVal iv =
                      EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                  if (!iv.logic.IsKnown()) {
                    unk_slice = iv.logic;
                  } else {
                    lsb = static_cast<int64_t>(
                        iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
                    slice_lsb = lsb;
                  }
                } else {
                  slice_lsb = lsb;
                }
                slice_w = target.slice->width;
              }
              const Logic4 slice_rhs = (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
                                           ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
                                           : rhs;
              ApplyXPropUnknownArrayWrite(design, state, target, slice_rhs, slice_lsb, slice_w,
                                          unk_slice, locals, now, false, driver);
            }
            return;  // IEEE 1800 §7.4.6: OOB / X-index array writes are ignored!
          }
          if (!target.slice.has_value()) {
            CommitArrayWrite(state, target.array, *lin, rhs);
          } else {
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
              if (!iv.logic.IsKnown()) {
                if (IsXPropEnabled(driver)) {
                  const Logic4 slice_rhs =
                      (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
                          ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
                          : rhs;
                  ApplyXPropUnknownArrayWrite(design, state, target, slice_rhs, std::nullopt,
                                              target.slice->width, iv.logic, locals, now, false,
                                              driver);
                }
                return;
              }
              lsb = static_cast<int64_t>(
                  iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
            }
            const Logic4 slice_rhs = (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
                                         ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
                                         : rhs;
            CommitArrayWrite(state, target.array, *lin, slice_rhs, lsb, target.slice->width);
          }
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (active_ref_bindings_ != nullptr && target.slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[target.slot].has_value()) {
            WriteRefBinding(design, state, *(*active_ref_bindings_)[target.slot], target.slice, rhs,
                            rhs_str, locals, now, driver);
            return;
          }
          if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
            const uint64_t sid = InternLocalString(*rhs_str);
            WriteLocalLval(target, Logic4::FromU64(64, sid, false), locals, design, state, now, 0);
          } else {
            ir::HvlKind lhk = lv.hvl_kind;
            if (lhk == ir::HvlKind::kNone && current_local_metas_ != nullptr &&
                target.slot < current_local_metas_->size()) {
              lhk = (*current_local_metas_)[target.slot].hvl_kind;
            }
            const auto capacity = current_local_metas_ && target.slot < current_local_metas_->size()
                                      ? (*current_local_metas_)[target.slot].queue_capacity
                                      : 0u;
            WriteLocalLval(target, CloneContainerIfNeeded(lhk, rhs_hvl_kind, rhs, capacity), locals,
                           design, state, now, 0);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          const Logic4 sized = rhs.Resize(lv.width, false);
          uint32_t cursor = lv.width;
          for (const ir::IrLvalue& part : target.parts) {
            cursor -= part.width;
            const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
            CommitBlockingLvalue(design, state, part, slice, locals, now, driver);
          }
        } else if constexpr (std::is_same_v<T, ir::HvlIndexLval>) {
          if (target.kind == ir::HvlKind::kFixedArrayRef && target.local_slot.has_value() &&
              active_ref_bindings_ != nullptr &&
              *target.local_slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[*target.local_slot].has_value() &&
              (*active_ref_bindings_)[*target.local_slot]->fixed_array.IsValid()) {
            const ArrayId aid = (*active_ref_bindings_)[*target.local_slot]->fixed_array;
            const ir::SimArray& arr = design.arrays[aid.Index()];
            const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
            if (kv.logic.IsKnown()) {
              const auto idx_i64 = static_cast<int64_t>(
                  kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
              if (const auto norm = arr.NormalizeIndex(0, idx_i64); norm.has_value()) {
                CommitArrayWrite(state, aid, *norm, rhs);
              }
            }
            return;
          }
          if (target.kind == ir::HvlKind::kString) {
            // IEEE 1800-2023 §6.16: string character write `s[i] = byte_val` (zero or OOB ignored).
            const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
            if (!kv.logic.IsKnown()) {
              return;
            }
            const auto idx =
                static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
            const unsigned char ch =
                (rhs_str.has_value() && !rhs_str->empty())
                    ? static_cast<unsigned char>((*rhs_str)[0])
                    : static_cast<unsigned char>(rhs.ToU64().value_or(0) & 0xFFu);
            if (idx < 0 || ch == 0u) {
              return;
            }
            const auto pos = static_cast<size_t>(idx);
            if (target.local_slot.has_value()) {
              const uint32_t slot = *target.local_slot;
              if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
                  (*active_ref_bindings_)[slot].has_value()) {
                const EvalVal cur_v =
                    ReadRefBinding(design, state, *(*active_ref_bindings_)[slot], now, 0);
                std::string s = cur_v.str;
                if (pos < s.size()) {
                  s[pos] = static_cast<char>(ch);
                  WriteRefBinding(design, state, *(*active_ref_bindings_)[slot], std::nullopt,
                                  Logic4::Zero(1), s, locals, now, driver);
                }
              } else if (slot < locals.size()) {
                std::string s = LookupLocalString(locals[slot].ToU64().value_or(0));
                if (pos < s.size()) {
                  s[pos] = static_cast<char>(ch);
                  locals[slot] = Logic4::FromU64(64, InternLocalString(s), false);
                }
              }
            } else if (target.handle_sig.IsValid()) {
              if (target.handle_sig.Index() < string_signals.size() &&
                  pos < string_signals[target.handle_sig.Index()].size()) {
                string_signals[target.handle_sig.Index()][pos] = static_cast<char>(ch);
              }
            } else if (target.handle_expr != nullptr) {
              if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&target.handle_expr->node);
                  of != nullptr) {
                const EvalVal base = EvalExpr(design, state, *of->obj_expr, locals, now, 0);
                const auto oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
                if (auto* obj = hvl_heap.GetObject(ObjectId(oh)); obj != nullptr) {
                  const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
                  if (const auto fit = cdef.field_index.find(of->field_name);
                      fit != cdef.field_index.end() && pos < obj->fields[fit->second].str.size()) {
                    obj->fields[fit->second].str[pos] = static_cast<char>(ch);
                  }
                }
              }
            }
            return;
          }
          uint32_t h = 0u;
          if (target.handle_expr != nullptr) {
            const EvalVal hv = EvalExpr(design, state, *target.handle_expr, locals, now, 0);
            h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
          } else if (target.handle_sig.IsValid()) {
            h = static_cast<uint32_t>(state.ReadEffective(target.handle_sig)
                                          .value_or(Logic4::Zero(64))
                                          .ToU64()
                                          .value_or(0));
          } else if (target.local_slot.has_value() && active_ref_bindings_ != nullptr &&
                     *target.local_slot < active_ref_bindings_->size() &&
                     (*active_ref_bindings_)[*target.local_slot].has_value()) {
            const EvalVal hv =
                ReadRefBinding(design, state, *(*active_ref_bindings_)[*target.local_slot], now, 0);
            h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
          } else if (target.local_slot.has_value() && *target.local_slot < locals.size()) {
            h = static_cast<uint32_t>(locals[*target.local_slot].ToU64().value_or(0));
          }
          const EvalVal kv =
              target.kind == ir::HvlKind::kQueue
                  ? EvalQueueIndex(design, state, h, *target.key_expr, locals, now, 0)
                  : EvalExpr(design, state, *target.key_expr, locals, now, 0);
          std::optional<int64_t> slice_lsb;
          Logic4 slice_rhs = rhs;
          if (target.slice.has_value()) {
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
              if (!iv.logic.IsKnown()) {
                return;
              }
              lsb = static_cast<int64_t>(
                  iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
            }
            slice_lsb = lsb;
            if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
              slice_rhs = Logic4::FromU64(64, InternLocalString(*rhs_str), false);
            }
          }
          HvlValue hv = (rhs_str.has_value() && !target.slice.has_value())
                            ? HvlValue::FromString(std::string(*rhs_str))
                            : HvlValue::FromLogic(rhs);
          if (target.kind == ir::HvlKind::kQueue) {
            if (auto* q = hvl_heap.GetQueue(h)) {
              const auto pos = kv.logic.ToU64();
              if (!pos || *pos > q->elems.size()) {
                stdout_buf += "Warning: invalid queue write index\n";
              } else if (*pos < q->elems.size()) {
                if (slice_lsb.has_value()) {
                  const Logic4 cur = q->elems[*pos].bits.Resize(q->elem_width, q->elem_signed);
                  q->elems[*pos] = HvlValue::FromLogic(
                      ApplySliceWrite(cur, slice_rhs, *slice_lsb, target.slice->width));
                  return;
                }
                if (!hv.is_string) {
                  hv.bits = ResizeForAssign(rhs, q->elem_width, q->elem_signed);
                }
                const auto old_size = HvlHeap::EstimateValueBytes(q->elems[*pos]);
                const auto new_size = HvlHeap::EstimateValueBytes(hv);
                if (new_size > old_size && !CheckHeapBudget(new_size - old_size)) {
                  return;
                }
                if (old_size > new_size) {
                  hvl_heap.ReleaseBytes(old_size - new_size);
                }
                q->elems[*pos] = std::move(hv);
              } else if (q->max_bound && *pos >= q->max_bound) {
                stdout_buf +=
                    "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 "
                    "§7.10.5)\n";
              } else if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
                if (!hv.is_string) {
                  hv.bits = ResizeForAssign(rhs, q->elem_width, q->elem_signed);
                }
                q->elems.push_back(std::move(hv));
              }
            }
          } else if (target.kind == ir::HvlKind::kDynArray) {
            if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
              const auto raw_idx = static_cast<int64_t>(
                  kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
              if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
                if (slice_lsb.has_value()) {
                  const Logic4 cur = da->elems[*pos].bits.Resize(da->elem_width, da->elem_signed);
                  da->elems[*pos] = HvlValue::FromLogic(
                      ApplySliceWrite(cur, slice_rhs, *slice_lsb, target.slice->width));
                } else {
                  da->elems[*pos] = hv;
                }
              }
            }
          } else if (target.kind == ir::HvlKind::kAssocArray) {
            if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
              if (aa->key_is_string) {
                const auto it = aa->str_map.find(kv.str);
                if (slice_lsb.has_value()) {
                  const Logic4 cur = (it != aa->str_map.end())
                                         ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                         : Logic4::Zero(aa->elem_width, aa->elem_signed);
                  hv = HvlValue::FromLogic(
                      ApplySliceWrite(cur, slice_rhs, *slice_lsb, target.slice->width));
                }
                if (it == aa->str_map.end() &&
                    !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + kv.str.size() + 64u)) {
                  return;
                }
                aa->str_map.insert_or_assign(kv.str, hv);
              } else {
                const auto key = static_cast<int64_t>(
                    kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
                const auto it = aa->int_map.find(key);
                if (slice_lsb.has_value()) {
                  const Logic4 cur = (it != aa->int_map.end())
                                         ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                         : Logic4::Zero(aa->elem_width, aa->elem_signed);
                  hv = HvlValue::FromLogic(
                      ApplySliceWrite(cur, slice_rhs, *slice_lsb, target.slice->width));
                }
                if (it == aa->int_map.end() &&
                    !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + 64u)) {
                  return;
                }
                aa->int_map.insert_or_assign(key, hv);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
          if (CommitClockingObjFieldWrite(design, state, target, rhs, locals, now, driver,
                                          /*is_nba=*/false)) {
            return;
          }
          const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          const ir::HvlKind rkind = InferReceiverHvlKind(design, *target.obj_expr);
          if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
              rkind == ir::HvlKind::kVirtualInterface) {
            if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
              const ir::SimScope& sc = design.scopes[raw_h - 1u];
              for (SignalId sid : sc.signals) {
                if (design.signals[sid.Index()].name == target.field_name) {
                  if (target.slice.has_value()) {
                    const auto cur = state.ReadDriven(sid);
                    if (!cur.has_value()) {
                      break;
                    }
                    int64_t lsb = target.slice->const_lsb;
                    if (target.slice->lsb_expr != nullptr) {
                      const EvalVal iv =
                          EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                      if (!iv.logic.IsKnown()) {
                        break;
                      }
                      lsb = static_cast<int64_t>(
                          iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
                    }
                    const Logic4 updated = ApplySliceWrite(*cur, rhs, lsb, target.slice->width);
                    CommitSignalWrite(design, state, sid, updated, driver);
                  } else if (target.clocking_skew > 0) {
                    ScheduleClockingSkewWrite(design, state, sid, rhs, target.clocking_skew, now,
                                              driver);
                  } else {
                    CommitSignalWrite(design, state, sid, rhs, driver);
                  }
                  break;
                }
              }
            }
          } else if (auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
            const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
            if (const auto fit = cdef.field_index.find(target.field_name);
                fit != cdef.field_index.end()) {
              const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
              const ir::HvlKind fhk = fm.hvl_kind;
              if (target.slice.has_value()) {
                int64_t lsb = target.slice->const_lsb;
                if (target.slice->lsb_expr != nullptr) {
                  const EvalVal iv =
                      EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                  if (!iv.logic.IsKnown()) {
                    return;
                  }
                  lsb = static_cast<int64_t>(
                      iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
                }
                const Logic4 slice_rhs =
                    (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
                        ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
                        : rhs;
                if (auto* obj2 = hvl_heap.GetObject(ObjectId(raw_h)); obj2 != nullptr) {
                  const Logic4 cur = obj2->fields[fit->second].bits.Resize(fm.width, fm.is_signed);
                  Logic4 updated = ApplySliceWrite(cur, slice_rhs, lsb, target.slice->width);
                  if (!fm.four_state) {
                    updated = updated.ToTwoState();
                  }
                  obj2->fields[fit->second] = HvlValue::FromLogic(updated);
                }
              } else {
                const Logic4 fval =
                    rhs_str.has_value()
                        ? rhs
                        : (fhk == ir::HvlKind::kNone
                               ? (fm.four_state ? rhs.Resize(fm.width, fm.is_signed)
                                                : rhs.Resize(fm.width, fm.is_signed).ToTwoState())
                               : CloneContainerIfNeeded(fhk, rhs_hvl_kind, rhs, fm.queue_capacity));
                // Re-fetch obj after CloneContainerIfNeeded (safe: only touches container arenas).
                if (auto* obj2 = hvl_heap.GetObject(ObjectId(raw_h)); obj2 != nullptr) {
                  obj2->fields[fit->second] = rhs_str.has_value()
                                                  ? HvlValue::FromString(std::string(*rhs_str))
                                                  : HvlValue::FromLogic(fval);
                }
              }
            } else if (const auto sfit = cdef.static_fields.find(target.field_name);
                       sfit != cdef.static_fields.end()) {
              const SignalId ssid = sfit->second;
              if (rhs_str.has_value() &&
                  design.signals[ssid.Index()].hvl_kind == ir::HvlKind::kString) {
                if (ssid.Index() >= string_signals.size()) {
                  string_signals.resize(ssid.Index() + 1u);
                }
                string_signals[ssid.Index()] = std::string(*rhs_str);
              } else {
                const ir::HvlKind shk = design.signals[ssid.Index()].hvl_kind;
                CommitSignalWrite(
                    design, state, ssid,
                    CloneContainerIfNeeded(shk, rhs_hvl_kind, rhs,
                                           design.signals[ssid.Index()].queue_capacity),
                    driver);
              }
            }
          } else if (raw_h == 0u &&
                     InferReceiverHvlKind(design, *target.obj_expr) == ir::HvlKind::kClassObject) {
            ReportNullHandleDeref("writing member", target.field_name, target.obj_expr->loc);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamLval>) {
          CommitStreamLval(design, state, target, rhs, locals, now, driver);
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          // Non-writable whole-array reference marker (only used as `ref` arg binding).
        }
      },
      lv.target);
}

void Kernel::Impl::ScheduleNbaLvalue(const ir::SimDesign& design, const StateBuffer& state,
                                     const ir::IrLvalue& lv, const Logic4& rhs,
                                     const std::vector<Logic4>& locals, uint64_t now,
                                     ProcessId driver) {
  const bool is_reactive_driver =
      driver.IsValid() && driver.Index() < procs.size() && procs[driver.Index()].is_reactive;
  auto& sig_q = is_reactive_driver ? re_nba_signal_queue : nba_signal_queue;
  auto& arr_q = is_reactive_driver ? re_nba_array_queue : nba_array_queue;
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          if (target.slice.has_value()) {
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
              if (!iv.logic.IsKnown()) {
                if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
                  ApplyXPropUnknownSliceWrite(design, *mut_state_for_calls_, target.signal,
                                              iv.logic, rhs, target.slice->width, true, driver);
                }
                return;
              }
              lsb = static_cast<int64_t>(
                  iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
            }
            slice_lsb = lsb;
            slice_w = target.slice->width;
          }
          if (xprop_overlay_ != nullptr) {
            RecordXPropOverlaySigWrite(design, state, target.signal, rhs, slice_lsb, slice_w, true);
            return;
          }
          if (target.clocking_skew > 0 && mut_state_for_calls_ != nullptr) {
            ScheduleClockingSkewWrite(design, *mut_state_for_calls_, target.signal, rhs,
                                      target.clocking_skew, now, driver);
            return;
          }
          sig_q.push_back(NbaSignalWrite{
              .sig = target.signal,
              .slice_lsb = slice_lsb,
              .slice_width = slice_w,
              .value = rhs,
              .driver = driver,
          });
        } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
          if (mut_state_for_calls_ != nullptr &&
              CommitClockingObjFieldWrite(design, *mut_state_for_calls_, target, rhs, locals, now,
                                          driver, /*is_nba=*/true)) {
            return;
          }
          const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          const ir::HvlKind rkind = InferReceiverHvlKind(design, *target.obj_expr);
          if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
              rkind == ir::HvlKind::kVirtualInterface) {
            if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
              const ir::SimScope& sc = design.scopes[raw_h - 1u];
              for (SignalId sid : sc.signals) {
                if (design.signals[sid.Index()].name == target.field_name) {
                  if (target.clocking_skew > 0 && mut_state_for_calls_ != nullptr) {
                    ScheduleClockingSkewWrite(design, *mut_state_for_calls_, sid, rhs,
                                              target.clocking_skew, now, driver);
                  } else {
                    std::optional<int64_t> slice_lsb;
                    uint32_t slice_w = 0;
                    if (target.slice.has_value()) {
                      int64_t lsb = target.slice->const_lsb;
                      if (target.slice->lsb_expr != nullptr) {
                        const EvalVal iv =
                            EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                        if (!iv.logic.IsKnown()) {
                          break;
                        }
                        lsb = static_cast<int64_t>(
                            iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
                      }
                      slice_lsb = lsb;
                      slice_w = target.slice->width;
                    }
                    sig_q.push_back(NbaSignalWrite{
                        .sig = sid,
                        .slice_lsb = slice_lsb,
                        .slice_width = slice_w,
                        .value = rhs,
                        .driver = driver,
                    });
                  }
                  break;
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          const ir::SimArray& arr = design.arrays[target.array.Index()];
          const auto lin = EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
          if (!lin.has_value()) {
            if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
              std::optional<int64_t> slice_lsb;
              uint32_t slice_w = 0;
              std::optional<Logic4> unk_slice;
              if (target.slice.has_value()) {
                int64_t lsb = target.slice->const_lsb;
                if (target.slice->lsb_expr != nullptr) {
                  const EvalVal iv =
                      EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
                  if (!iv.logic.IsKnown()) {
                    unk_slice = iv.logic;
                  } else {
                    lsb = static_cast<int64_t>(
                        iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
                    slice_lsb = lsb;
                  }
                } else {
                  slice_lsb = lsb;
                }
                slice_w = target.slice->width;
              }
              ApplyXPropUnknownArrayWrite(design, *mut_state_for_calls_, target, rhs, slice_lsb,
                                          slice_w, unk_slice, locals, now, true, driver);
            }
            return;
          }
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          if (target.slice.has_value()) {
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const EvalVal iv = EvalExpr(design, state, *target.slice->lsb_expr, locals, now, 0);
              if (!iv.logic.IsKnown()) {
                if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
                  ApplyXPropUnknownArrayWrite(design, *mut_state_for_calls_, target, rhs,
                                              std::nullopt, target.slice->width, iv.logic, locals,
                                              now, true, driver);
                }
                return;
              }
              lsb = static_cast<int64_t>(
                  iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
            }
            slice_lsb = lsb;
            slice_w = target.slice->width;
          }
          if (xprop_overlay_ != nullptr) {
            RecordXPropOverlayArrWrite(design, state, target.array, *lin, rhs, slice_lsb, slice_w,
                                       true);
            return;
          }
          arr_q.push_back(NbaArrayWrite{
              .arr = target.array,
              .linear_idx = *lin,
              .slice_lsb = slice_lsb,
              .slice_width = slice_w,
              .value = rhs,
          });
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          const Logic4 sized = rhs.Resize(lv.width, false);
          uint32_t cursor = lv.width;
          for (const ir::IrLvalue& part : target.parts) {
            cursor -= part.width;
            const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
            ScheduleNbaLvalue(design, state, part, slice, locals, now, driver);
          }
        }
      },
      lv.target);
}

void Kernel::Impl::NotifyForkChildFinished(ProcessId child_id) {
  const ProcessId parent_id = procs[child_id.Index()].parent_proc;
  if (!parent_id.IsValid() || parent_id.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& parent = procs[parent_id.Index()];
  if (!parent.waiting_fork || parent.finished) {
    return;
  }
  const uint32_t group = parent.waiting_fork_group;
  if (parent.wait_any_mode) {
    if (group == 0u || procs[child_id.Index()].fork_group_id == group) {
      parent.waiting_fork = false;
      if (parent.suspended) {
        parent.resume_pending = true;
      } else {
        EnqueueActive(parent_id);
      }
    }
    return;
  }
  bool any_running = false;
  for (const ProcRuntime& c : procs) {
    if (c.parent_proc == parent_id && !c.finished && (group == 0u || c.fork_group_id == group)) {
      any_running = true;
      break;
    }
  }
  if (!any_running) {
    parent.waiting_fork = false;
    if (parent.suspended) {
      parent.resume_pending = true;
    } else {
      EnqueueActive(parent_id);
    }
  }
}

void Kernel::Impl::NotifyProcessFinished(ProcessId pid) {
  if (pid.Index() < procs.size()) {
    std::vector<ProcessId> waiters = std::move(procs[pid.Index()].await_waiters);
    procs[pid.Index()].await_waiters.clear();
    for (ProcessId w : waiters) {
      if (w.Index() < procs.size() && !procs[w.Index()].finished && !procs[w.Index()].killed) {
        if (procs[w.Index()].suspended) {
          procs[w.Index()].resume_pending = true;
        } else {
          EnqueueActive(w);
        }
      }
    }
  }
  NotifyForkChildFinished(pid);
  if (owner_kernel_ != nullptr) {
    CheckProgramAutoExit(owner_kernel_->design_, pid);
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
