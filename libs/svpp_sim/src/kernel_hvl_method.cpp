// =============================================================================
// kernel_hvl_method.cpp — HVL Member Field Reads & Expression Method Dispatch
// =============================================================================

/// @file kernel_hvl_method.cpp
/// @brief Evaluates HVL member/property reads (`EvalObjFieldRead`) and
///        expression-level method calls (`EvalHvlMethodExpr`) across OOP
///        classes, virtual interfaces, enums, strings, processes, covergroups,
///        events, semaphores, mailboxes, queues, and associative arrays.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

// IEEE 1800-2023 §§7.5.2, 7.9.1, 7.10.2.1 and A.8.2. A call without
// parentheses reaches the kernel as a member read. Resolve both spellings
// by receiver kind since collection and class handles share numeric IDs.
std::optional<size_t> CollectionCount(HvlHeap& heap, ir::HvlKind kind, uint32_t handle,
                                      std::string_view method) {
  if (kind == ir::HvlKind::kAssocArray && (method == "num" || method == "size")) {
    const auto* aa = heap.GetAssocArray(handle);
    if (aa == nullptr) {
      return 0u;
    }
    return aa->key_is_string ? aa->str_map.size() : aa->int_map.size();
  }
  if (method == "size" || method == "__foreach_size") {
    if (kind == ir::HvlKind::kQueue) {
      const auto* q = heap.GetQueue(handle);
      return q != nullptr ? q->elems.size() : 0u;
    }
    if (kind == ir::HvlKind::kDynArray) {
      const auto* da = heap.GetDynArray(handle);
      return da != nullptr ? da->elems.size() : 0u;
    }
  }
  return std::nullopt;
}

}  // namespace

// =============================================================================
// 1. Object, Virtual Interface & Process Member Field Reads
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalObjFieldRead(const ir::SimDesign& design,
                                                     const StateBuffer& state,
                                                     const ir::ObjFieldReadIrExpr& rd,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth) {
  const EvalVal base = EvalExpr(design, state, *rd.obj_expr, locals, now, rec_depth);
  const auto raw_handle = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  const ir::HvlKind rkind =
      base.runtime_hvl_kind.value_or(InferReceiverHvlKind(design, *rd.obj_expr));

  if (const auto count = CollectionCount(hvl_heap, rkind, raw_handle, rd.field_name)) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, *count, true)};
  }

  // IEEE 1800-2023 §9.7 / §13.5: Paren-less `process::status` & `get_randstate` reads.
  if (rkind == ir::HvlKind::kProcess && rd.field_name == "get_randstate") {
    const ProcessId tpid = (raw_handle > 0u && (raw_handle - 1u) < procs.size())
                               ? ProcessId(raw_handle - 1u)
                               : ProcessId::Invalid();
    return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = ProcessGetRandstate(tpid)};
  }
  if (rkind == ir::HvlKind::kProcess && rd.field_name == "status") {
    int64_t st_code = 0;  // FINISHED
    if (raw_handle > 0u && (raw_handle - 1u) < procs.size()) {
      const ProcRuntime& target = procs[raw_handle - 1u];
      if (target.IsKilled()) {
        st_code = 4;  // KILLED
      } else if (target.IsFinished()) {
        st_code = 0;  // FINISHED
      } else if (target.suspended) {
        st_code = 3;  // SUSPENDED
      } else if (target.lifecycle == ProcLifecycle::kRunning ||
                 ProcessId(raw_handle - 1u) == current_proc_) {
        st_code = 1;  // RUNNING
      } else {
        st_code = 2;  // WAITING
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, st_code, true)};
  }

  // Virtual interface or clocking block (`ScopeHandleIrExpr` or `kVirtualInterface`).
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(rd.obj_expr->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (raw_handle > 0u && (raw_handle - 1u) < design.scopes.size()) {
      const ir::SimScope& sc = design.scopes[raw_handle - 1u];
      for (SignalId sid : sc.signals) {
        if (design.signals[sid.Index()].name == rd.field_name) {
          const ir::SimSignal& smeta = design.signals[sid.Index()];
          if (rd.input_skew > 0 && sva_history_shift_ == 0u && sva_read_overlay_ == nullptr) {
            if (auto sampled = LookupClockingHistory(sid, now, rd.input_skew);
                sampled.has_value()) {
              return EvalVal{.is_string = false,
                             .logic = std::move(*sampled),
                             .runtime_hvl_kind = smeta.hvl_kind};
            }
          }
          if (smeta.hvl_kind == ir::HvlKind::kString) {
            const std::string& sv =
                (sid.Index() < string_signals.size()) ? string_signals[sid.Index()] : std::string{};
            return EvalVal{.is_string = true,
                           .logic = Logic4::Zero(1),
                           .str = sv,
                           .runtime_hvl_kind = ir::HvlKind::kString};
          }
          const StateBuffer& src_buf = (rd.preponed_sample && sva_history_shift_ == 0u &&
                                        preponed_state.SignalCount() == state.SignalCount())
                                           ? preponed_state
                                           : state;
          return EvalVal{
              .is_string = false,
              .logic = ReadEffectiveSignal(src_buf, sid).value_or(Logic4::AllX(1)),
              .runtime_hvl_kind = smeta.hvl_kind,
          };
        }
      }
      if (auto child_h = ResolveScopeChildHandle(design, sc, rd.field_name); child_h.has_value()) {
        return EvalVal{.is_string = false,
                       .logic = std::move(*child_h),
                       .runtime_hvl_kind = ir::HvlKind::kVirtualInterface};
      }
    }
    return EvalVal{
        .is_string = false, .logic = Logic4::AllX(1), .runtime_hvl_kind = ir::HvlKind::kNone};
  }

  // Class object field read (`this.x` / `obj.x`).
  if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_handle)); obj != nullptr) {
    if (rd.field_name == "get_randstate") {
      return EvalVal{.is_string = true,
                     .logic = Logic4::Zero(1),
                     .str = ObjectGetRandstate(ObjectId(raw_handle))};
    }
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto fit = cdef.field_index.find(rd.field_name); fit != cdef.field_index.end()) {
      const HvlValue& fv = obj->fields[fit->second];
      const ir::HvlKind fhk = cdef.fields[fit->second].hvl_kind;
      if (cdef.fields[fit->second].is_real) {
        const auto rv = std::bit_cast<double>(fv.bits.Resize(64, false).ToU64().value_or(0));
        return EvalVal{.is_string = false,
                       .is_real = true,
                       .real_val = rv,
                       .logic = fv.bits,
                       .runtime_hvl_kind = fhk};
      }
      return EvalVal{
          .is_string = fv.is_string, .logic = fv.bits, .str = fv.str, .runtime_hvl_kind = fhk};
    }
    if (const auto sfit = cdef.static_fields.find(rd.field_name);
        sfit != cdef.static_fields.end()) {
      const ir::SimSignal& s = design.signals[sfit->second.Index()];
      if (s.hvl_kind == ir::HvlKind::kString) {
        const std::string& sv = (sfit->second.Index() < string_signals.size())
                                    ? string_signals[sfit->second.Index()]
                                    : std::string{};
        return EvalVal{.is_string = true,
                       .logic = Logic4::Zero(1),
                       .str = sv,
                       .runtime_hvl_kind = ir::HvlKind::kString};
      }
      const Logic4 v = ReadEffectiveSignal(state, sfit->second).value_or(Logic4::Zero(s.width));
      if (s.is_real) {
        const auto rv = std::bit_cast<double>(v.Resize(64, false).ToU64().value_or(0));
        return EvalVal{.is_string = false,
                       .is_real = true,
                       .real_val = rv,
                       .logic = v,
                       .runtime_hvl_kind = s.hvl_kind};
      }
      return EvalVal{.is_string = false, .logic = v, .runtime_hvl_kind = s.hvl_kind};
    }
    // IEEE 1800-2023 §13.5.5: Paren-less zero-argument class method call (`obj.size`,
    // `op.get_op_type`) dispatches dynamically when no field of that name exists.
    if (const auto mit = cdef.vtable.find(rd.field_name);
        mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
      ir::FuncCallIrExpr call;
      call.subprogram_id = mit->second;
      const ObjectId saved = current_this_;
      current_this_ = ObjectId(raw_handle);
      const EvalVal res = EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1);
      current_this_ = saved;
      return res;
    }
  } else if (rkind == ir::HvlKind::kClassObject && raw_handle == 0u) {
    ReportNullHandleDeref("reading member", rd.field_name, rd.obj_expr->loc);
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

// =============================================================================
// 2. Expression-Level HVL & OOP Method Dispatch
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlMethodExpr(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::HvlMethodCallIrExpr& mc,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  const EvalVal recv = EvalExpr(design, state, *mc.receiver, locals, now, rec_depth);
  const ir::HvlKind rkind =
      recv.runtime_hvl_kind.value_or(InferReceiverHvlKind(design, *mc.receiver));
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  // Enum methods (IEEE 1800-2023 §6.19.5: first, last, next, prev, num, name)
  if (const auto eid = InferReceiverEnumId(design, *mc.receiver);
      eid.has_value() && *eid < design.enums.size()) {
    const ir::SimEnumDef& edef = design.enums[*eid];
    if (!edef.members.empty()) {
      if (mc.method == "first") {
        return EvalVal{.is_string = false, .logic = edef.members.front().second};
      }
      if (mc.method == "last") {
        return EvalVal{.is_string = false, .logic = edef.members.back().second};
      }
      if (mc.method == "num") {
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, edef.members.size(), true)};
      }
      const Logic4 cur = recv.logic.Resize(edef.width, edef.is_signed);
      std::optional<size_t> cur_idx;
      for (size_t i = 0; i < edef.members.size(); ++i) {
        if (EvalCaseEq(cur, edef.members[i].second, false).IsTrue()) {
          cur_idx = i;
          break;
        }
      }
      if (mc.method == "name") {
        return EvalVal{
            .is_string = true,
            .logic = Logic4::Zero(1),
            .str = cur_idx.has_value() ? edef.members[*cur_idx].first : std::string{},
        };
      }
      if (mc.method == "next" || mc.method == "prev") {
        int64_t step = 1;
        if (!mc.args.empty()) {
          const EvalVal sv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
          step = static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(1));
        }
        if (!cur_idx.has_value()) {
          return EvalVal{.is_string = false, .logic = edef.members.front().second};
        }
        const auto n = static_cast<int64_t>(edef.members.size());
        const int64_t delta = (mc.method == "next") ? step : -step;
        int64_t next_idx = (static_cast<int64_t>(*cur_idx) + delta) % n;
        if (next_idx < 0) {
          next_idx += n;
        }
        return EvalVal{.is_string = false,
                       .logic = edef.members[static_cast<size_t>(next_idx)].second};
      }
    }
  }

  // `process` methods (`status`, `get_randstate`, `srandom`, `set_randstate`, IEEE §9.7)
  if (rkind == ir::HvlKind::kProcess) {
    if (auto res = EvalProcessMethodExpr(design, state, h, mc, locals, now, rec_depth);
        res.has_value()) {
      return std::move(*res);
    }
  }

  // String methods (IEEE 1800-2023 §6.16)
  if (recv.is_string || rkind == ir::HvlKind::kString) {
    if (auto res = EvalStringBuiltinMethod(design, state, recv, mc, locals, now, rec_depth);
        res.has_value()) {
      return std::move(*res);
    }
  }

  // Covergroup methods (`get_inst_coverage`, `get_coverage`, `sample`, `start`, `stop`, IEEE §19.8)
  if (rkind == ir::HvlKind::kCovergroup) {
    const auto* cg_slot = hvl_heap.GetCovergroup(h);
    if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr &&
        cg_slot->covergroup_id < design.covergroups.size()) {
      const ir::SimCovergroup& scg = design.covergroups[cg_slot->covergroup_id];
      if (mc.method == "get_inst_coverage") {
        const double pct = owner_kernel_->coverage_->GetInstCoverage(cg_slot->collector_handle);
        return EvalVal{.is_string = false,
                       .is_real = true,
                       .real_val = pct,
                       .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(pct), false)};
      }
      if (mc.method == "get_coverage") {
        const double pct = owner_kernel_->coverage_->GetTypeCoverage(scg.name);
        return EvalVal{.is_string = false,
                       .is_real = true,
                       .real_val = pct,
                       .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(pct), false)};
      }
      if (mc.method == "sample") {
        SampleCovergroupInstance(design, state, h, mc.args, locals, now, rec_depth + 1);
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (mc.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (mc.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (mc.method == "set_inst_name" && !mc.args.empty()) {
        const EvalVal nv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
        if (auto st = owner_kernel_->coverage_->SetInstName(cg_slot->collector_handle, nv.str);
            !st.has_value()) {
          runtime_error = std::move(st).error();
        }
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // Event `.triggered` (IEEE 1800 §15.5.3)
  if (rkind == ir::HvlKind::kEvent && mc.method == "triggered") {
    const auto* ev = hvl_heap.GetEvent(h);
    const bool trig =
        (ev != nullptr && ev->last_triggered_time.has_value() && *ev->last_triggered_time == now);
    return EvalVal{.is_string = false, .logic = Bool1(trig)};
  }

  // Semaphore `.try_get(n)`
  if (rkind == ir::HvlKind::kSemaphore && mc.method == "try_get") {
    int64_t n = 1;
    if (!mc.args.empty()) {
      n = static_cast<int64_t>(
          EvalExpr(design, state, *mc.args[0], locals, now, rec_depth).logic.ToU64().value_or(1));
    }
    if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr && sem->keys >= n) {
      sem->keys -= n;
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // Mailbox `.num()`, `.try_put()`, `.try_get()`, `.try_peek()`
  if (rkind == ir::HvlKind::kMailbox) {
    auto* mb = hvl_heap.GetMailbox(h);
    if (mb == nullptr) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (mc.method == "num") {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, mb->queue.size(), true)};
    }
    if (mc.method == "try_put" && !mc.args.empty()) {
      if (mb->bound == 0u || mb->queue.size() < mb->bound) {
        const EvalVal item = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth);
        HvlValue hv =
            item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
        mb->queue.push_back(std::move(hv));
        WakeNextMailboxGetter(*mb);
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if ((mc.method == "try_get" || mc.method == "try_peek") && !mc.arg_lvals.empty()) {
      if (!mb->queue.empty()) {
        const HvlValue val = mb->queue.front();
        if (mc.method == "try_get") {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(val));
          mb->queue.pop_front();
          WakeNextMailboxPutter(*mb);
        }
        const std::optional<ir::IrLvalue>& dst = mc.arg_lvals[0];
        if (dst.has_value() && mut_state_for_calls_ != nullptr) {
          std::vector<Logic4> tmp_locs = locals;
          std::vector<Logic4>& target_locs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
          CommitBlockingLvalue(
              design, *mut_state_for_calls_, *dst, val.bits, target_locs, now, current_proc_,
              val.is_string ? std::optional<std::string_view>(val.str) : std::nullopt);
        }
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  if (const auto count = CollectionCount(hvl_heap, rkind, h, mc.method)) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, *count, true)};
  }

  // Queue methods (`pop_front`, `pop_back`, `__slice`, IEEE 1800-2023 §7.10)
  if (rkind == ir::HvlKind::kQueue) {
    if (mc.method == "__slice" && mc.args.size() >= 2u) {
      const EvalVal lo_v =
          EvalQueueIndex(design, state, h, *mc.args[0], locals, now, rec_depth + 1);
      const EvalVal hi_v =
          EvalQueueIndex(design, state, h, *mc.args[1], locals, now, rec_depth + 1);
      uint32_t ew = 32u;
      bool es = false;
      bool estr = false;
      if (const auto* q0 = hvl_heap.GetQueue(h); q0 != nullptr) {
        ew = q0->elem_width;
        es = q0->elem_signed;
        estr = q0->elem_string;
      }
      const uint32_t new_h = hvl_heap.AllocQueue(ew, es, estr);
      // Re-fetch source queue after AllocQueue (vector growth may reallocate).
      const auto* q = hvl_heap.GetQueue(h);
      auto* dst_q = hvl_heap.GetQueue(new_h);
      if (q && dst_q && lo_v.logic.IsKnown() && hi_v.logic.IsKnown()) {
        const auto n = static_cast<int64_t>(q->elems.size());
        const int64_t lo = std::max<int64_t>(
            0, static_cast<int64_t>(lo_v.logic.Resize(64, true).ToU64().value_or(0)));
        const int64_t hi = std::min<int64_t>(
            n - 1, static_cast<int64_t>(hi_v.logic.Resize(64, true).ToU64().value_or(0)));
        for (int64_t i = lo; i <= hi; ++i) {
          dst_q->elems.push_back(q->elems[static_cast<size_t>(i)]);
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, new_h, false)};
    }
    if (auto res = EvalQueueBuiltinMethod(h, mc); res.has_value()) {
      return std::move(*res);
    }
  }

  // Associative array methods (`exists`, `first`, `last`, `next`, `prev`, §7.9)
  if (rkind == ir::HvlKind::kAssocArray) {
    if (auto res = EvalAssocArrayBuiltinMethod(design, state, h, mc, locals, now, rec_depth);
        res.has_value()) {
      return std::move(*res);
    }
  }

  std::optional<uint32_t> target_sub_id;
  ObjectId target_this = ObjectId::Invalid();

  // IEEE 1800-2023 §25.9: Virtual interface function call (`vif.get_count(...)`).
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(mc.receiver->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (h > 0u && (h - 1u) < design.scopes.size()) {
      const ir::SimScope& sc = design.scopes[h - 1u];
      if (const auto mit = sc.subprograms.find(mc.method); mit != sc.subprograms.end()) {
        target_sub_id = mit->second;
      }
    }
  } else if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
    if (auto rng_res =
            TryEvalObjectRngMethodExpr(design, state, ObjectId(h), mc, locals, now, rec_depth);
        rng_res.has_value()) {
      return std::move(*rng_res);
    }
    // OOP Class virtual method call (`obj.compute(...)`).
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto mit = cdef.vtable.find(mc.method); mit != cdef.vtable.end()) {
      target_sub_id = mit->second;
      target_this = ObjectId(h);
    }
  } else if (rkind == ir::HvlKind::kClassObject && h == 0u) {
    ReportNullHandleDeref("calling method", mc.method, mc.receiver->loc);
  }

  if (target_sub_id.has_value() && *target_sub_id < design.subprograms.size()) {
    ir::FuncCallIrExpr call;
    call.subprogram_id = *target_sub_id;
    for (const ir::IrExprPtr& a : mc.args) {
      const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = av.is_string
                      ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                      : ir::IrExprVariant(ir::ConstExpr{.value = av.logic, .is_real = av.is_real}),
          .loc = a->loc,
      }));
    }
    const ObjectId saved = current_this_;
    current_this_ = target_this;
    const EvalVal res =
        EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, &mc.arg_lvals);
    current_this_ = saved;
    return res;
  }

  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

}  // namespace svpp::sim
