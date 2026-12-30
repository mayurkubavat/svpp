/// @file kernel_expr_inside_container.cpp
/// @brief IEEE 1800-2023 §11.4.13 unpacked array, queue, dyn-array, assoc-array, and dynamic
///        class-field expansion for `inside` and `case (...) inside`.

#include <algorithm>
#include <bit>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

[[nodiscard]] bool IsInsideContainerKind(ir::HvlKind k) noexcept {
  return k == ir::HvlKind::kDynArray || k == ir::HvlKind::kQueue || k == ir::HvlKind::kAssocArray;
}

struct InsideContainerInfo {
  ir::HvlKind kind = ir::HvlKind::kNone;
  std::vector<ir::HvlKind> dim_kinds;
  bool elem_is_string = false;
  bool elem_is_real = false;
};

[[nodiscard]] InsideContainerInfo MakeContainerFromSlot(const ir::LocalSlotMeta& lm) {
  InsideContainerInfo info;
  const ir::HvlKind eff =
      (lm.hvl_kind == ir::HvlKind::kFixedArrayRef) ? ir::HvlKind::kDynArray : lm.hvl_kind;
  if (!IsInsideContainerKind(eff)) {
    return info;
  }
  info.kind = eff;
  info.dim_kinds.push_back(eff);
  if (IsInsideContainerKind(lm.hvl_elem_kind)) {
    info.dim_kinds.push_back(lm.hvl_elem_kind);
  }
  info.elem_is_string = lm.hvl_elem_is_string;
  info.elem_is_real = lm.hvl_elem_is_real;
  return info;
}

[[nodiscard]] InsideContainerInfo MakeContainerFromSignal(const ir::SimSignal& s) {
  InsideContainerInfo info;
  if (!IsInsideContainerKind(s.hvl_kind)) {
    return info;
  }
  info.kind = s.hvl_kind;
  info.dim_kinds.push_back(s.hvl_kind);
  if (IsInsideContainerKind(s.hvl_elem_kind)) {
    info.dim_kinds.push_back(s.hvl_elem_kind);
  }
  info.elem_is_string = s.hvl_elem_is_string;
  info.elem_is_real = s.hvl_elem_is_real;
  return info;
}

[[nodiscard]] InsideContainerInfo MakeContainerFromField(const ir::ClassFieldMeta& fm) {
  InsideContainerInfo info;
  if (!IsInsideContainerKind(fm.hvl_kind)) {
    return info;
  }
  info.kind = fm.hvl_kind;
  for (const ir::ClassFieldDim& d : fm.unpacked_dims) {
    if (IsInsideContainerKind(d.kind)) {
      info.dim_kinds.push_back(d.kind);
    }
  }
  if (info.dim_kinds.empty()) {
    info.dim_kinds.push_back(fm.hvl_kind);
    if (IsInsideContainerKind(fm.hvl_elem_kind)) {
      info.dim_kinds.push_back(fm.hvl_elem_kind);
    }
  }
  info.elem_is_string = fm.hvl_elem_is_string;
  info.elem_is_real = fm.hvl_elem_is_real;
  return info;
}

[[nodiscard]] InsideContainerInfo InferInsideContainerInfo(const auto& impl,
                                                           const ir::SimDesign& design,
                                                           const ir::IrExpr& expr,
                                                           uint32_t depth = 0u) {
  InsideContainerInfo info;
  if (depth >= 16u) {
    return info;
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node); sr != nullptr) {
    const SignalId rs = impl.ResolveActiveSignal(sr->signal);
    if (rs.IsValid() && rs.Index() < design.signals.size()) {
      return MakeContainerFromSignal(design.signals[rs.Index()]);
    }
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr.node); lr != nullptr) {
    if (impl.current_local_metas_ != nullptr && lr->slot < impl.current_local_metas_->size()) {
      return MakeContainerFromSlot((*impl.current_local_metas_)[lr->slot]);
    }
    return info;
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&expr.node);
      of != nullptr && of->obj_expr != nullptr) {
    const ClassId cid = impl.InferReceiverClassId(design, *of->obj_expr);
    if (cid.IsValid() && cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[cid.Index()];
      if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
        return MakeContainerFromField(cdef.fields[fit->second]);
      }
      if (const auto sfit = cdef.static_fields.find(of->field_name);
          sfit != cdef.static_fields.end() && sfit->second.Index() < design.signals.size()) {
        return MakeContainerFromSignal(design.signals[sfit->second.Index()]);
      }
      if (const auto mit = cdef.vtable.find(of->field_name);
          mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
        const ir::SimSubprogram& sub = design.subprograms[mit->second];
        if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
          return MakeContainerFromSlot(sub.locals[sub.return_slot]);
        }
      }
    }
    return info;
  }
  if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&expr.node);
      fc != nullptr && fc->subprogram_id < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[fc->subprogram_id];
    if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
      return MakeContainerFromSlot(sub.locals[sub.return_slot]);
    }
    return info;
  }
  if (const auto* mc = std::get_if<ir::HvlMethodCallIrExpr>(&expr.node); mc != nullptr) {
    if (mc->method == "__slice" && mc->receiver != nullptr) {
      auto rinfo = InferInsideContainerInfo(impl, design, *mc->receiver, depth + 1u);
      info.kind = ir::HvlKind::kQueue;
      info.dim_kinds = {ir::HvlKind::kQueue};
      for (size_t i = 1u; i < rinfo.dim_kinds.size(); ++i) {
        info.dim_kinds.push_back(rinfo.dim_kinds[i]);
      }
      info.elem_is_string = rinfo.elem_is_string;
      info.elem_is_real = rinfo.elem_is_real;
      return info;
    }
    if (mc->receiver != nullptr) {
      const ClassId cid = impl.InferReceiverClassId(design, *mc->receiver);
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto mit = cdef.vtable.find(mc->method);
            mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
          const ir::SimSubprogram& sub = design.subprograms[mit->second];
          if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
            return MakeContainerFromSlot(sub.locals[sub.return_slot]);
          }
        }
      }
    }
    return info;
  }
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&expr.node);
      rd != nullptr && IsInsideContainerKind(rd->elem_kind)) {
    info.kind = rd->elem_kind;
    info.dim_kinds.push_back(rd->elem_kind);
    info.elem_is_real = rd->elem_is_real;
    if (rd->handle_expr != nullptr) {
      auto base = InferInsideContainerInfo(impl, design, *rd->handle_expr, depth + 1u);
      info.elem_is_string = base.elem_is_string;
      info.elem_is_real = info.elem_is_real || base.elem_is_real;
      for (size_t i = 2u; i < base.dim_kinds.size(); ++i) {
        info.dim_kinds.push_back(base.dim_kinds[i]);
      }
    } else if (rd->handle_sig.IsValid() && rd->handle_sig.Index() < design.signals.size()) {
      const ir::SimSignal& s = design.signals[rd->handle_sig.Index()];
      info.elem_is_string = s.hvl_elem_is_string;
      info.elem_is_real = info.elem_is_real || s.hvl_elem_is_real;
    } else if (rd->local_slot.has_value() && impl.current_local_metas_ != nullptr &&
               *rd->local_slot < impl.current_local_metas_->size()) {
      const ir::LocalSlotMeta& lm = (*impl.current_local_metas_)[*rd->local_slot];
      info.elem_is_string = lm.hvl_elem_is_string;
      info.elem_is_real = info.elem_is_real || lm.hvl_elem_is_real;
    }
    return info;
  }
  if (const auto* cl = ir::GetBoxedIf<ir::CollectionLitIrExpr>(expr.node);
      cl != nullptr && IsInsideContainerKind(cl->kind)) {
    info.kind = cl->kind;
    info.dim_kinds.push_back(cl->kind);
    info.elem_is_string = cl->elem_is_string;
    return info;
  }
  if (const auto* am = std::get_if<ir::ArrayMethodIrExpr>(&expr.node); am != nullptr) {
    if (am->kind != ir::ArrayMethodKind::kSum && am->kind != ir::ArrayMethodKind::kProduct &&
        am->kind != ir::ArrayMethodKind::kAnd && am->kind != ir::ArrayMethodKind::kOr &&
        am->kind != ir::ArrayMethodKind::kXor) {
      const bool returns_index = am->kind == ir::ArrayMethodKind::kFindIndex ||
                                 am->kind == ir::ArrayMethodKind::kFindFirstIndex ||
                                 am->kind == ir::ArrayMethodKind::kFindLastIndex ||
                                 am->kind == ir::ArrayMethodKind::kUniqueIndex;
      info.kind = ir::HvlKind::kQueue;
      info.dim_kinds.push_back(ir::HvlKind::kQueue);
      info.elem_is_string = returns_index ? am->index_is_string : am->elem_is_string;
      if (!returns_index && am->collection_expr != nullptr) {
        info.elem_is_real =
            InferInsideContainerInfo(impl, design, *am->collection_expr, depth + 1u).elem_is_real;
      }
    }
    return info;
  }
  if (const auto* ne = ir::GetBoxedIf<ir::HvlNewIrExpr>(expr.node);
      ne != nullptr && IsInsideContainerKind(ne->kind)) {
    info.kind = ne->kind;
    info.dim_kinds.push_back(ne->kind);
    info.elem_is_string = ne->elem_is_string;
    return info;
  }
  if (const auto* te = std::get_if<ir::TernaryIrExpr>(&expr.node); te != nullptr) {
    if (te->then_expr != nullptr) {
      auto tinfo = InferInsideContainerInfo(impl, design, *te->then_expr, depth + 1u);
      if (IsInsideContainerKind(tinfo.kind)) {
        return tinfo;
      }
    }
    if (te->else_expr != nullptr) {
      return InferInsideContainerInfo(impl, design, *te->else_expr, depth + 1u);
    }
  }
  return info;
}

template <typename ImplT, typename EvalValT>
[[nodiscard]] bool MatchInsideContainer(const HvlHeap& heap, const EvalValT& lhs,
                                        const InsideContainerInfo& info, uint32_t handle,
                                        size_t depth, bool& saw_unknown) {
  if (handle == 0u || depth >= 16u || depth >= info.dim_kinds.size()) {
    return false;
  }
  const ir::HvlKind cur_kind = info.dim_kinds[depth];
  const bool has_inner =
      (depth + 1u < info.dim_kinds.size()) && IsInsideContainerKind(info.dim_kinds[depth + 1u]);

  const auto check_elem = [&](const HvlValue& el, bool slot_elem_string) -> bool {
    if (has_inner) {
      return MatchInsideContainer<ImplT>(heap, lhs, info, el.AsHandle(), depth + 1u, saw_unknown);
    }
    EvalValT ev;
    if (el.is_string || slot_elem_string || info.elem_is_string) {
      ev.is_string = true;
      ev.logic = Logic4::Zero(1);
      ev.str = el.str;
    } else if (info.elem_is_real) {
      const double rv = std::bit_cast<double>(el.bits.Resize(64, false).ToU64().value_or(0));
      ev.is_real = true;
      ev.real_val = rv;
      ev.logic = el.bits;
    } else {
      ev.logic = el.bits;
    }
    const Logic4 eq = ImplT::MatchInsideScalar(lhs, ev);
    if (eq.IsTrue()) {
      return true;
    }
    if (eq.HasUnknown()) {
      saw_unknown = true;
    }
    return false;
  };

  if (cur_kind == ir::HvlKind::kDynArray) {
    if (const auto* da = heap.GetDynArray(handle); da != nullptr) {
      for (const HvlValue& el : da->elems) {
        if (check_elem(el, da->elem_string)) {
          return true;
        }
      }
    }
    return false;
  }
  if (cur_kind == ir::HvlKind::kQueue) {
    if (const auto* q = heap.GetQueue(handle); q != nullptr) {
      for (const HvlValue& el : q->elems) {
        if (check_elem(el, q->elem_string)) {
          return true;
        }
      }
    }
    return false;
  }
  if (cur_kind == ir::HvlKind::kAssocArray) {
    // IEEE 1800-2023 §11.4.13: associative array expansion iterates element values (not keys).
    if (const auto* aa = heap.GetAssocArray(handle); aa != nullptr) {
      if (aa->key_is_string) {
        for (const auto& [k, v] : aa->str_map) {
          (void)k;
          if (check_elem(v, aa->elem_string)) {
            return true;
          }
        }
      } else {
        for (const auto& [k, v] : aa->int_map) {
          (void)k;
          if (check_elem(v, aa->elem_string)) {
            return true;
          }
        }
      }
    }
    return false;
  }
  return false;
}

template <typename ImplT, typename EvalValT>
[[nodiscard]] bool MatchFixedSimArraySlice(ImplT& impl, const ir::SimDesign& design,
                                           const StateBuffer& state, const EvalValT& lhs,
                                           ArrayId aid,
                                           const std::vector<ir::IrExprPtr>& prefix_idx,
                                           const std::vector<Logic4>& locals, uint64_t now,
                                           uint32_t rec_depth, bool& saw_unknown) {
  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) {
    return false;
  }
  const ir::SimArray& arr = design.arrays[aid.Index()];
  uint32_t stride = arr.total_elems;
  uint32_t start = 0u;
  for (size_t d = 0; d < prefix_idx.size() && d < arr.dims.size(); ++d) {
    const uint32_t dcnt = std::max<uint32_t>(1u, arr.dims[d].count);
    stride /= dcnt;
    const EvalValT iv = impl.EvalExpr(design, state, *prefix_idx[d], locals, now, rec_depth + 1);
    if (!iv.logic.IsKnown()) {
      saw_unknown = true;
      return false;
    }
    const auto idx =
        static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
    const auto norm = arr.NormalizeIndex(d, idx);
    if (!norm.has_value()) {
      return false;
    }
    start += (*norm) * stride;
  }
  const uint32_t end = std::min<uint32_t>(start + stride, arr.total_elems);
  for (uint32_t lin = start; lin < end; ++lin) {
    Logic4 v = arr.elem_init;
    if (impl.xprop_overlay_ != nullptr) {
      if (const auto ov = impl.ReadXPropOverlayArr(aid, lin); ov.has_value()) {
        v = *ov;
      } else if (const auto rv = impl.ReadArrayElemWithOverlay(state, aid, lin); rv.has_value()) {
        v = *rv;
      }
    } else if (const auto rv = impl.ReadArrayElemWithOverlay(state, aid, lin); rv.has_value()) {
      v = *rv;
    }
    if (IsInsideContainerKind(arr.hvl_elem_kind)) {
      InsideContainerInfo sub_info;
      sub_info.kind = arr.hvl_elem_kind;
      sub_info.dim_kinds.push_back(arr.hvl_elem_kind);
      const auto sub_h = static_cast<uint32_t>(v.ToU64().value_or(0u));
      if (MatchInsideContainer<ImplT>(impl.hvl_heap, lhs, sub_info, sub_h, 0u, saw_unknown)) {
        return true;
      }
    } else {
      EvalValT ev;
      ev.logic = std::move(v);
      const Logic4 eq = ImplT::MatchInsideScalar(lhs, ev);
      if (eq.IsTrue()) {
        return true;
      }
      if (eq.HasUnknown()) {
        saw_unknown = true;
      }
    }
  }
  return false;
}

template <typename ImplT, typename EvalValT>
[[nodiscard]] std::optional<bool> TryMatchDynamicObjFieldItem(
    ImplT& impl, const ir::SimDesign& design, const StateBuffer& state, const EvalValT& lhs,
    const ir::ObjFieldReadIrExpr& of, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth, bool& saw_unknown) {
  if (of.obj_expr == nullptr || !of.clocking_name.empty() ||
      impl.InferReceiverClassId(design, *of.obj_expr).IsValid()) {
    return std::nullopt;
  }
  const ir::HvlKind static_rkind = impl.InferReceiverHvlKind(design, *of.obj_expr);
  if (static_rkind != ir::HvlKind::kNone && static_rkind != ir::HvlKind::kClassObject &&
      static_rkind != ir::HvlKind::kVirtualInterface) {
    return std::nullopt;
  }
  const auto match_val = [&](const EvalValT& pv) -> bool {
    const Logic4 eq = ImplT::MatchInsideScalar(lhs, pv);
    if (eq.HasUnknown()) {
      saw_unknown = true;
    }
    return eq.IsTrue();
  };
  const EvalValT base = impl.EvalExpr(design, state, *of.obj_expr, locals, now, rec_depth + 1);
  const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0u));
  const ir::HvlKind rkind = base.runtime_hvl_kind.value_or(static_rkind);

  // Virtual interface / scope member (`vif.q`, `get_vif().tag`, `ifs[i].q`).
  if (rkind == ir::HvlKind::kVirtualInterface) {
    if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
      const ScopeId target_scope(raw_h - 1u);
      if (const SignalId sid = impl.LookupScopeSignal(target_scope, of.field_name); sid.IsValid()) {
        const ir::SimSignal& s = design.signals[sid.Index()];
        const InsideContainerInfo sinfo = MakeContainerFromSignal(s);
        const Logic4 v = impl.ReadEffectiveSignal(state, sid).value_or(Logic4::Zero(s.width));
        if (IsInsideContainerKind(sinfo.kind)) {
          return MatchInsideContainer<ImplT>(impl.hvl_heap, lhs, sinfo,
                                             static_cast<uint32_t>(v.ToU64().value_or(0u)), 0u,
                                             saw_unknown);
        }
        EvalValT pv;
        if (s.hvl_kind == ir::HvlKind::kString) {
          pv.is_string = true;
          pv.str = (sid.Index() < impl.string_signals.size()) ? impl.string_signals[sid.Index()]
                                                              : std::string{};
        } else if (s.is_real) {
          pv.is_real = true;
          pv.real_val = std::bit_cast<double>(v.Resize(64, false).ToU64().value_or(0));
          pv.logic = v;
        } else {
          pv.logic = v;
        }
        return match_val(pv);
      }
      if (const ScopeId cid = impl.LookupScopeChild(target_scope, of.field_name); cid.IsValid()) {
        return match_val(EvalValT{
            .is_string = false,
            .logic = Logic4::FromU64(64, static_cast<uint64_t>(cid.raw) + 1u, false),
        });
      }
    }
    return match_val(EvalValT{.is_string = false, .logic = Logic4::AllX(1)});
  }

  // Non-class runtime receiver (e.g. `vif.q.size`, `vif.s.len`, `proc.status`).
  // Never return `std::nullopt` after evaluating `base` to preserve single-evaluation semantics.
  if (rkind != ir::HvlKind::kNone && rkind != ir::HvlKind::kClassObject) {
    if (rkind == ir::HvlKind::kAssocArray && (of.field_name == "num" || of.field_name == "size")) {
      const auto* aa = impl.hvl_heap.GetAssocArray(raw_h);
      const size_t n =
          (aa == nullptr) ? 0u : (aa->key_is_string ? aa->str_map.size() : aa->int_map.size());
      return match_val(EvalValT{.is_string = false, .logic = Logic4::FromU64(32, n, true)});
    }
    if (of.field_name == "size" || of.field_name == "__foreach_size") {
      if (rkind == ir::HvlKind::kQueue) {
        const auto* q = impl.hvl_heap.GetQueue(raw_h);
        return match_val(EvalValT{.is_string = false,
                                  .logic = Logic4::FromU64(32, q ? q->elems.size() : 0u, true)});
      }
      if (rkind == ir::HvlKind::kDynArray) {
        const auto* da = impl.hvl_heap.GetDynArray(raw_h);
        return match_val(EvalValT{.is_string = false,
                                  .logic = Logic4::FromU64(32, da ? da->elems.size() : 0u, true)});
      }
    }
    if (rkind == ir::HvlKind::kString && of.field_name == "len") {
      return match_val(
          EvalValT{.is_string = false, .logic = Logic4::FromU64(32, base.str.size(), true)});
    }
    if (rkind == ir::HvlKind::kProcess && of.field_name == "get_randstate") {
      const ProcessId tpid = (raw_h > 0u && (raw_h - 1u) < impl.procs.size())
                                 ? ProcessId(raw_h - 1u)
                                 : ProcessId::Invalid();
      return match_val(EvalValT{
          .is_string = true, .logic = Logic4::Zero(1), .str = impl.ProcessGetRandstate(tpid)});
    }
    if (rkind == ir::HvlKind::kProcess && of.field_name == "status") {
      int64_t st_code = 0;  // FINISHED
      if (raw_h > 0u && (raw_h - 1u) < impl.procs.size()) {
        const auto& target = impl.procs[raw_h - 1u];
        if (target.IsKilled()) {
          st_code = 4;
        } else if (target.IsFinished()) {
          st_code = 0;
        } else if (target.suspended) {
          st_code = 3;
        } else if (target.lifecycle == ImplT::ProcLifecycle::kRunning ||
                   ProcessId(raw_h - 1u) == impl.current_proc_) {
          st_code = 1;
        } else {
          st_code = 2;
        }
      }
      return match_val(EvalValT{.is_string = false, .logic = Logic4::FromI64(32, st_code, true)});
    }
    return match_val(EvalValT{.is_string = false, .logic = Logic4::Zero(32, true)});
  }

  const auto* obj = impl.hvl_heap.GetObject(ObjectId(raw_h));
  if (obj == nullptr || obj->class_id.Index() >= design.classes.size()) {
    if (raw_h == 0u) {
      impl.ReportNullHandleDeref("reading member", of.field_name, of.obj_expr->loc);
    }
    return match_val(EvalValT{.is_string = false, .logic = Logic4::Zero(32, true)});
  }
  if (of.field_name == "get_randstate") {
    return match_val(EvalValT{.is_string = true,
                              .logic = Logic4::Zero(1),
                              .str = impl.ObjectGetRandstate(ObjectId(raw_h))});
  }
  const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
  if (const auto fit = cdef.field_index.find(of.field_name); fit != cdef.field_index.end()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    const HvlValue& fv = obj->fields[fit->second];
    const InsideContainerInfo finfo = MakeContainerFromField(fm);
    if (IsInsideContainerKind(finfo.kind)) {
      return MatchInsideContainer<ImplT>(impl.hvl_heap, lhs, finfo, fv.AsHandle(), 0u, saw_unknown);
    }
    EvalValT pv;
    if (fm.is_real) {
      pv.is_real = true;
      pv.real_val = std::bit_cast<double>(fv.bits.Resize(64, false).ToU64().value_or(0));
      pv.logic = fv.bits;
    } else {
      pv.is_string = fv.is_string;
      pv.logic = fv.bits;
      pv.str = fv.str;
    }
    return match_val(pv);
  }
  if (const auto sfit = cdef.static_fields.find(of.field_name);
      sfit != cdef.static_fields.end() && sfit->second.Index() < design.signals.size()) {
    const ir::SimSignal& s = design.signals[sfit->second.Index()];
    const InsideContainerInfo sinfo = MakeContainerFromSignal(s);
    const Logic4 v = impl.ReadEffectiveSignal(state, sfit->second).value_or(Logic4::Zero(s.width));
    if (IsInsideContainerKind(sinfo.kind)) {
      return MatchInsideContainer<ImplT>(impl.hvl_heap, lhs, sinfo,
                                         static_cast<uint32_t>(v.ToU64().value_or(0u)), 0u,
                                         saw_unknown);
    }
    EvalValT pv;
    if (s.hvl_kind == ir::HvlKind::kString) {
      pv.is_string = true;
      pv.str = (sfit->second.Index() < impl.string_signals.size())
                   ? impl.string_signals[sfit->second.Index()]
                   : std::string{};
    } else if (s.is_real) {
      pv.is_real = true;
      pv.real_val = std::bit_cast<double>(v.Resize(64, false).ToU64().value_or(0));
      pv.logic = v;
    } else {
      pv.logic = v;
    }
    return match_val(pv);
  }
  if (const auto mit = cdef.vtable.find(of.field_name);
      mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[mit->second];
    ir::FuncCallIrExpr call;
    call.subprogram_id = mit->second;
    const EvalValT res = impl.EvalPureOrMutatingFunc(design, state, call, locals, now,
                                                     rec_depth + 1, nullptr, ObjectId(raw_h));
    if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
      const InsideContainerInfo rinfo = MakeContainerFromSlot(sub.locals[sub.return_slot]);
      if (IsInsideContainerKind(rinfo.kind)) {
        return MatchInsideContainer<ImplT>(impl.hvl_heap, lhs, rinfo,
                                           static_cast<uint32_t>(res.logic.ToU64().value_or(0u)),
                                           0u, saw_unknown);
      }
    }
    return match_val(res);
  }
  return match_val(EvalValT{.is_string = false, .logic = Logic4::Zero(32, true)});
}

}  // namespace

bool Kernel::Impl::IsUnpackedInsidePattern(const ir::SimDesign& design,
                                           const ir::IrExpr& expr) const {
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&expr.node); ar != nullptr) {
    const ArrayId ra = ResolveActiveArray(ar->array);
    if (ra.IsValid() && ra.Index() < design.arrays.size() &&
        ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
      return true;
    }
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr.node); lr != nullptr) {
    if (active_ref_bindings_ != nullptr && lr->slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[lr->slot].has_value() &&
        (*active_ref_bindings_)[lr->slot]->fixed_array.IsValid()) {
      return true;
    }
  }
  return IsInsideContainerKind(InferInsideContainerInfo(*this, design, expr).kind);
}

std::optional<bool> Kernel::Impl::TryMatchInsideUnpackedItem(
    const ir::SimDesign& design, const StateBuffer& state, const EvalVal& lhs,
    const ir::IrExpr& item_expr, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth, bool& saw_unknown) {
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&item_expr.node); ar != nullptr) {
    const ArrayId ra = ResolveActiveArray(ar->array);
    if (ra.IsValid() && ra.Index() < design.arrays.size() &&
        ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
      return MatchFixedSimArraySlice(*this, design, state, lhs, ra, ar->indices, locals, now,
                                     rec_depth, saw_unknown);
    }
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&item_expr.node);
      lr != nullptr && active_ref_bindings_ != nullptr && lr->slot < active_ref_bindings_->size() &&
      (*active_ref_bindings_)[lr->slot].has_value() &&
      (*active_ref_bindings_)[lr->slot]->fixed_array.IsValid()) {
    static const std::vector<ir::IrExprPtr> kEmptyIdx;
    return MatchFixedSimArraySlice(*this, design, state, lhs,
                                   (*active_ref_bindings_)[lr->slot]->fixed_array, kEmptyIdx,
                                   locals, now, rec_depth, saw_unknown);
  }
  const InsideContainerInfo cinfo = InferInsideContainerInfo(*this, design, item_expr);
  if (IsInsideContainerKind(cinfo.kind)) {
    const EvalVal cval = EvalExpr(design, state, item_expr, locals, now, rec_depth + 1);
    const auto handle = static_cast<uint32_t>(cval.logic.ToU64().value_or(0u));
    return MatchInsideContainer<Kernel::Impl>(hvl_heap, lhs, cinfo, handle, 0u, saw_unknown);
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&item_expr.node); of != nullptr) {
    return TryMatchDynamicObjFieldItem(*this, design, state, lhs, *of, locals, now, rec_depth,
                                       saw_unknown);
  }
  return std::nullopt;
}

}  // namespace svpp::sim
