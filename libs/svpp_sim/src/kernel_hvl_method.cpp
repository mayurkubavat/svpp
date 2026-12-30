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
template <typename ImplT>
std::optional<size_t> CollectionCount(const ImplT& impl, const StateBuffer& state, ir::HvlKind kind,
                                      uint32_t handle, std::string_view method,
                                      bool allow_preponed) {
  if (kind == ir::HvlKind::kAssocArray && (method == "num" || method == "size")) {
    const auto* aa = impl.LookupPreponedAssocArray(state, handle, allow_preponed);
    return aa != nullptr ? (aa->key_is_string ? aa->str_map.size() : aa->int_map.size()) : 0u;
  }
  if (method == "size" || method == "__foreach_size") {
    if (kind == ir::HvlKind::kQueue) {
      const auto* q = impl.LookupPreponedQueue(state, handle, allow_preponed);
      return q != nullptr ? q->elems.size() : 0u;
    }
    if (kind == ir::HvlKind::kDynArray) {
      const auto* da = impl.LookupPreponedDynArray(state, handle, allow_preponed);
      return da != nullptr ? da->elems.size() : 0u;
    }
  }
  return std::nullopt;
}

constexpr bool IsEnumMethodName(std::string_view name) noexcept {
  return name == "first" || name == "last" || name == "next" || name == "prev" || name == "num" ||
         name == "name";
}

constexpr bool IsEnumValueMethodName(std::string_view name) noexcept {
  return name == "first" || name == "last" || name == "next" || name == "prev";
}

struct ResolvedEnumReceiver {
  uint32_t enum_id = 0u;
  bool four_state = false;
};

// Reads a live handle ID for `kClassObject` or `kVirtualInterface` without side effects.
template <typename ImplT>
uint32_t ResolveHvlHandle(const ImplT& impl, const ir::SimDesign& design, const StateBuffer& state,
                          const ir::IrExpr& expr, const std::vector<Logic4>& locals,
                          ir::HvlKind want, uint32_t depth) {
  if (depth >= 16u) {
    return 0u;
  }
  if (want == ir::HvlKind::kClassObject && std::holds_alternative<ir::ThisIrExpr>(expr.node)) {
    return impl.current_this_.IsValid() ? impl.current_this_.raw : 0u;
  }
  if (want == ir::HvlKind::kVirtualInterface) {
    if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&expr.node); sh != nullptr) {
      return sh->interface_scope.IsValid() ? sh->interface_scope.raw + 1u : 0u;
    }
    if (const auto* sa = std::get_if<ir::ScopeArrayIndexIrExpr>(&expr.node); sa != nullptr) {
      for (ScopeId sc : sa->elem_scopes) {
        if (sc.IsValid() && sc.Index() < design.scopes.size()) {
          return sc.raw + 1u;
        }
      }
      return 0u;
    }
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node);
      sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design.signals.size() &&
      design.signals[sr->signal.Index()].hvl_kind == want) {
    const auto v = impl.ReadEffectiveSignal(state, sr->signal);
    return v.has_value() ? static_cast<uint32_t>(v->ToU64().value_or(0)) : 0u;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&expr.node);
      lr != nullptr && impl.current_local_metas_ != nullptr &&
      lr->slot < impl.current_local_metas_->size() &&
      (*impl.current_local_metas_)[lr->slot].hvl_kind == want && lr->slot < locals.size()) {
    return static_cast<uint32_t>(impl.ReadLocalSlot(lr->slot, locals).ToU64().value_or(0));
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&expr.node);
      of != nullptr && of->obj_expr != nullptr) {
    if (want == ir::HvlKind::kVirtualInterface) {
      const uint32_t ph =
          ResolveHvlHandle(impl, design, state, *of->obj_expr, locals, want, depth + 1u);
      if (ph > 0u && (ph - 1u) < design.scopes.size()) {
        const ScopeId cid = impl.LookupScopeChild(ScopeId(ph - 1u), of->field_name);
        return cid.IsValid() ? cid.raw + 1u : 0u;
      }
    }
    const uint32_t oh = ResolveHvlHandle(impl, design, state, *of->obj_expr, locals,
                                         ir::HvlKind::kClassObject, depth + 1u);
    if (const auto* obj = (oh > 0u) ? impl.hvl_heap.GetObject(ObjectId(oh)) : nullptr;
        obj != nullptr && obj->class_id.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
      if (const auto fit = cdef.field_index.find(of->field_name);
          fit != cdef.field_index.end() && fit->second < cdef.fields.size() &&
          cdef.fields[fit->second].hvl_kind == want) {
        return static_cast<uint32_t>(obj->fields[fit->second].bits.ToU64().value_or(0));
      }
      if (const auto sfit = cdef.static_fields.find(of->field_name);
          sfit != cdef.static_fields.end() && sfit->second.IsValid() &&
          sfit->second.Index() < design.signals.size() &&
          design.signals[sfit->second.Index()].hvl_kind == want) {
        const auto v = impl.ReadEffectiveSignal(state, sfit->second);
        return v.has_value() ? static_cast<uint32_t>(v->ToU64().value_or(0)) : 0u;
      }
    }
  }
  return 0u;
}

std::optional<ResolvedEnumReceiver> SignalEnum(const ir::SimDesign& design, SignalId sid) {
  if (!sid.IsValid() || sid.Index() >= design.signals.size()) {
    return std::nullopt;
  }
  const ir::SimSignal& s = design.signals[sid.Index()];
  if (s.hvl_kind == ir::HvlKind::kNone && s.enum_id.has_value()) {
    return ResolvedEnumReceiver{.enum_id = *s.enum_id, .four_state = s.four_state};
  }
  return std::nullopt;
}

std::optional<ResolvedEnumReceiver> SubprogramReturnEnum(const ir::SimDesign& design,
                                                         uint32_t sub_id) {
  if (sub_id >= design.subprograms.size()) {
    return std::nullopt;
  }
  const ir::SimSubprogram& sub = design.subprograms[sub_id];
  if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
    const ir::LocalSlotMeta& rm = sub.locals[sub.return_slot];
    if (rm.hvl_kind == ir::HvlKind::kNone && rm.enum_id.has_value()) {
      return ResolvedEnumReceiver{.enum_id = *rm.enum_id, .four_state = rm.four_state};
    }
  }
  return std::nullopt;
}

template <typename ImplT>
std::optional<ResolvedEnumReceiver> ResolveReceiverEnum(
    const ImplT& impl, const ir::SimDesign& design, const StateBuffer& state,
    const ir::IrExpr& recv, const std::vector<Logic4>& locals, uint32_t depth = 0u) {
  if (depth >= 16u) {
    return std::nullopt;
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    if (!sr->signal.IsValid() || sr->signal.Index() >= design.signals.size() ||
        design.signals[sr->signal.Index()].hvl_kind != ir::HvlKind::kNone) {
      return std::nullopt;
    }
    if (const auto eid = impl.InferReceiverEnumId(design, recv); eid.has_value()) {
      return ResolvedEnumReceiver{*eid, design.signals[sr->signal.Index()].four_state};
    }
    return std::nullopt;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (impl.current_local_metas_ == nullptr || lr->slot >= impl.current_local_metas_->size() ||
        (*impl.current_local_metas_)[lr->slot].hvl_kind != ir::HvlKind::kNone) {
      return std::nullopt;
    }
    if (const auto eid = impl.InferReceiverEnumId(design, recv); eid.has_value()) {
      return ResolvedEnumReceiver{*eid, (*impl.current_local_metas_)[lr->slot].four_state};
    }
    return std::nullopt;
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node);
      of != nullptr && of->obj_expr != nullptr) {
    if (IsEnumValueMethodName(of->field_name)) {
      if (const auto base =
              ResolveReceiverEnum(impl, design, state, *of->obj_expr, locals, depth + 1u)) {
        return base;
      }
    }
    if (const uint32_t vh = ResolveHvlHandle(impl, design, state, *of->obj_expr, locals,
                                             ir::HvlKind::kVirtualInterface, depth);
        vh > 0u && (vh - 1u) < design.scopes.size()) {
      const ScopeId sc(vh - 1u);
      SignalId sid = SignalId::Invalid();
      if (!of->clocking_name.empty()) {
        if (const auto cb = impl.LookupScopeClocking(sc, of->clocking_name);
            cb.has_value() && *cb < design.clockings.size()) {
          const auto& sigs = design.clockings[*cb].signals;
          if (const auto it = sigs.find(of->field_name); it != sigs.end()) {
            sid = it->second;
          }
        }
      } else {
        sid = impl.LookupScopeSignal(sc, of->field_name);
      }
      return SignalEnum(design, sid);
    }
    if (const ClassId cid = impl.InferReceiverClassId(design, *of->obj_expr);
        cid.IsValid() && cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[cid.Index()];
      if (const auto fit = cdef.field_index.find(of->field_name);
          fit != cdef.field_index.end() && fit->second < cdef.fields.size()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kNone && fm.enum_id.has_value()) {
          return ResolvedEnumReceiver{*fm.enum_id, fm.four_state};
        }
        return std::nullopt;
      }
      if (const auto sfit = cdef.static_fields.find(of->field_name);
          sfit != cdef.static_fields.end()) {
        return SignalEnum(design, sfit->second);
      }
      if (const auto mit = cdef.vtable.find(of->field_name); mit != cdef.vtable.end()) {
        return SubprogramReturnEnum(design, mit->second);
      }
    }
    if (const auto eid = impl.InferReceiverEnumId(design, recv); eid.has_value()) {
      return ResolvedEnumReceiver{*eid, false};
    }
    return std::nullopt;
  }
  if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(recv.node);
      mc != nullptr && mc->receiver != nullptr) {
    if (IsEnumValueMethodName(mc->method)) {
      if (const auto base =
              ResolveReceiverEnum(impl, design, state, *mc->receiver, locals, depth + 1u)) {
        return base;
      }
    }
    if (const uint32_t vh = ResolveHvlHandle(impl, design, state, *mc->receiver, locals,
                                             ir::HvlKind::kVirtualInterface, depth);
        vh > 0u && (vh - 1u) < design.scopes.size()) {
      const auto& subs = design.scopes[vh - 1u].subprograms;
      if (const auto mit = subs.find(mc->method); mit != subs.end()) {
        return SubprogramReturnEnum(design, mit->second);
      }
    }
    if (const ClassId cid = impl.InferReceiverClassId(design, *mc->receiver);
        cid.IsValid() && cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[cid.Index()];
      if (const auto mit = cdef.vtable.find(mc->method); mit != cdef.vtable.end()) {
        return SubprogramReturnEnum(design, mit->second);
      }
    }
    return std::nullopt;
  }
  if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&recv.node); fc != nullptr) {
    return SubprogramReturnEnum(design, fc->subprogram_id);
  }
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&recv.node);
      rd != nullptr && rd->elem_kind == ir::HvlKind::kNone) {
    if (rd->handle_sig.IsValid() && rd->handle_sig.Index() < design.signals.size() &&
        design.signals[rd->handle_sig.Index()].enum_id.has_value()) {
      const ir::SimSignal& s = design.signals[rd->handle_sig.Index()];
      return ResolvedEnumReceiver{*s.enum_id, s.hvl_elem_four_state};
    }
    if (rd->local_slot.has_value() && impl.current_local_metas_ != nullptr &&
        *rd->local_slot < impl.current_local_metas_->size() &&
        (*impl.current_local_metas_)[*rd->local_slot].enum_id.has_value()) {
      const ir::LocalSlotMeta& lm = (*impl.current_local_metas_)[*rd->local_slot];
      return ResolvedEnumReceiver{*lm.enum_id, lm.hvl_elem_four_state};
    }
    return std::nullopt;
  }
  if (const auto* te = std::get_if<ir::TernaryIrExpr>(&recv.node); te != nullptr) {
    if (te->then_expr != nullptr) {
      if (const auto r =
              ResolveReceiverEnum(impl, design, state, *te->then_expr, locals, depth + 1u)) {
        return r;
      }
    }
    if (te->else_expr != nullptr) {
      return ResolveReceiverEnum(impl, design, state, *te->else_expr, locals, depth + 1u);
    }
  }
  return std::nullopt;
}

// IEEE 1800-2023 §6.19.5: Shared evaluator for parenthesized (`e.next(N)`) and
// paren-less (`e.next`, `e.name`, ...) enum built-in methods.
template <typename ImplT>
std::optional<typename ImplT::EvalVal> EvalEnumMethod(
    ImplT& impl, const ir::SimDesign& design, const StateBuffer& state,
    ResolvedEnumReceiver enum_recv, const Logic4& recv_logic, std::string_view method,
    const ir::IrExpr* step_expr, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  using EvalValT = typename ImplT::EvalVal;
  if (enum_recv.enum_id >= design.enums.size()) {
    return std::nullopt;
  }
  const ir::SimEnumDef& edef = design.enums[enum_recv.enum_id];
  if (edef.members.empty()) {
    return std::nullopt;
  }
  auto scalar = [](Logic4 v) {
    return EvalValT{.logic = std::move(v), .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  if (method == "first") {
    return scalar(edef.members.front().second);
  }
  if (method == "last") {
    return scalar(edef.members.back().second);
  }
  if (method == "num") {
    return scalar(Logic4::FromU64(32, edef.members.size(), true));
  }
  const Logic4 cur = recv_logic.Resize(edef.width, edef.is_signed);
  std::optional<size_t> cur_idx;
  for (size_t i = 0; i < edef.members.size(); ++i) {
    if (EvalCaseEq(cur, edef.members[i].second, false).IsTrue()) {
      cur_idx = i;
      break;
    }
  }
  if (method == "name") {
    return EvalValT{
        .is_string = true,
        .logic = Logic4::Zero(1),
        .str = cur_idx.has_value() ? edef.members[*cur_idx].first : std::string{},
        .runtime_hvl_kind = ir::HvlKind::kString,
    };
  }
  if (method == "next" || method == "prev") {
    uint64_t step = 1u;
    if (step_expr != nullptr) {
      const EvalValT sv = impl.EvalExpr(design, state, *step_expr, locals, now, rec_depth + 1u);
      step = sv.logic.ToTwoState().Resize(32, false).ToU64().value_or(0u);
    }
    if (!cur_idx.has_value()) {
      // IEEE 1800-2023 §6.19.5.4 / §6.19.5.5: Out-of-set receiver returns the
      // default initial value for the enumeration ('x for 4-state, 0 for 2-state).
      return scalar(enum_recv.four_state ? Logic4::AllX(edef.width, edef.is_signed)
                                         : Logic4::Zero(edef.width, edef.is_signed));
    }
    const uint64_t n = edef.members.size();
    const uint64_t offset = step % n;
    const size_t next_idx =
        (method == "next")
            ? static_cast<size_t>((static_cast<uint64_t>(*cur_idx) + offset) % n)
            : static_cast<size_t>((static_cast<uint64_t>(*cur_idx) + n - offset) % n);
    return scalar(edef.members[next_idx].second);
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
  const ir::HvlKind rkind = ResolveReceiverHvlKind(design, base, *rd.obj_expr);

  if (const auto count = CollectionCount(*this, state, rkind, raw_handle, rd.field_name,
                                         !IsAutoLocalExpr(rd.obj_expr.get()))) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(32, *count, true),
                   .runtime_hvl_kind = ir::HvlKind::kNone};
  }

  // IEEE 1800-2023 §6.19.5 / §13.5.5: Paren-less enum method reads (`e.name`, `e.first`,
  // `e.last`, `e.next`, `e.prev`, `e.num`). Must run before `hvl_heap.GetObject(...)` so
  // enum integer values (e.g., `1`, `2`) cannot collide with live heap `ObjectId`s.
  if (rkind == ir::HvlKind::kNone && !base.is_string && IsEnumMethodName(rd.field_name)) {
    auto eres = ResolveReceiverEnum(*this, design, state, *rd.obj_expr, locals);
    if (!eres.has_value()) {
      if (const auto eid =
              ResolveReceiverEnumId(design, state, *rd.obj_expr, locals, now, rec_depth);
          eid.has_value()) {
        eres = ResolvedEnumReceiver{.enum_id = *eid, .four_state = false};
      }
    }
    if (eres.has_value()) {
      if (auto val = EvalEnumMethod(*this, design, state, *eres, base.logic, rd.field_name, nullptr,
                                    locals, now, rec_depth)) {
        return std::move(*val);
      }
    }
  }

  // IEEE 1800-2023 §9.7 / §13.5: Paren-less `process::status` & `get_randstate` reads.
  if (rkind == ir::HvlKind::kProcess && rd.field_name == "get_randstate") {
    const ProcessId tpid = (raw_handle > 0u && (raw_handle - 1u) < procs.size())
                               ? ProcessId(raw_handle - 1u)
                               : ProcessId::Invalid();
    return EvalVal{.is_string = true,
                   .logic = Logic4::Zero(1),
                   .str = ProcessGetRandstate(tpid),
                   .runtime_hvl_kind = ir::HvlKind::kString};
  }
  if (rkind == ir::HvlKind::kProcess && rd.field_name == "status") {
    const ProcessId tpid = (raw_handle > 0u && (raw_handle - 1u) < procs.size())
                               ? ProcessId(raw_handle - 1u)
                               : ProcessId::Invalid();
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromI64(32, ProcessStatusCode(tpid), true),
                   .runtime_hvl_kind = ir::HvlKind::kNone};
  }

  // Virtual interface or clocking block (`ScopeHandleIrExpr` or `kVirtualInterface`).
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(rd.obj_expr->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (raw_handle > 0u && (raw_handle - 1u) < design.scopes.size()) {
      const ScopeId target_scope(raw_handle - 1u);
      if (const SignalId sid = LookupScopeSignal(target_scope, rd.field_name); sid.IsValid()) {
        const ir::SimSignal& smeta = design.signals[sid.Index()];
        if (rd.input_skew > 0 && sva_history_shift_ == 0u && sva_read_overlay_ == nullptr) {
          if (auto sampled = LookupClockingHistory(sid, now, rd.input_skew); sampled.has_value()) {
            return EvalVal{.is_string = false,
                           .logic = std::move(*sampled),
                           .runtime_hvl_kind = smeta.hvl_kind};
          }
        }
        if (smeta.hvl_kind == ir::HvlKind::kString) {
          return EvalVal{.is_string = true,
                         .logic = Logic4::Zero(1),
                         .str = ReadStringSignal(state, sid),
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
      if (const ScopeId cid = LookupScopeChild(target_scope, rd.field_name); cid.IsValid()) {
        return EvalVal{.is_string = false,
                       .logic = Logic4::FromU64(64, static_cast<uint64_t>(cid.raw) + 1u, false),
                       .runtime_hvl_kind = ir::HvlKind::kVirtualInterface};
      }
    }
    return EvalVal{
        .is_string = false, .logic = Logic4::AllX(1), .runtime_hvl_kind = ir::HvlKind::kNone};
  }

  // Class object field read (`this.x` / `obj.x`). Never alias non-class HVL handles.
  if (detail::CanBeClassObjectKind(rkind) && !base.is_string && !base.is_real) {
    if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_handle)); obj != nullptr) {
      if (rd.field_name == "get_randstate") {
        return EvalVal{.is_string = true,
                       .logic = Logic4::Zero(1),
                       .str = ObjectGetRandstate(ObjectId(raw_handle)),
                       .runtime_hvl_kind = ir::HvlKind::kString};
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
          return EvalVal{.is_string = true,
                         .logic = Logic4::Zero(1),
                         .str = ReadStringSignal(state, sfit->second),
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
        return EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, nullptr,
                                      ObjectId(raw_handle));
      }
    } else if (rkind == ir::HvlKind::kClassObject && raw_handle == 0u) {
      ReportNullHandleDeref("reading member", rd.field_name, rd.obj_expr->loc);
    }
  }
  return EvalVal{
      .is_string = false, .logic = Logic4::Zero(32, true), .runtime_hvl_kind = ir::HvlKind::kNone};
}

// =============================================================================
// 2. Expression-Level HVL & OOP Method Dispatch
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlMethodExpr(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::HvlMethodCallIrExpr& mc,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  const auto scalar = [](Logic4 v) {
    return EvalVal{.logic = std::move(v), .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  const EvalVal recv = EvalExpr(design, state, *mc.receiver, locals, now, rec_depth);
  const ir::HvlKind rkind = ResolveReceiverHvlKind(design, recv, *mc.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  // Enum methods (IEEE 1800-2023 §6.19.5: first, last, next, prev, num, name)
  if (rkind == ir::HvlKind::kNone && !recv.is_string && IsEnumMethodName(mc.method)) {
    auto eres = ResolveReceiverEnum(*this, design, state, *mc.receiver, locals);
    if (!eres.has_value()) {
      if (const auto eid =
              ResolveReceiverEnumId(design, state, *mc.receiver, locals, now, rec_depth);
          eid.has_value()) {
        eres = ResolvedEnumReceiver{.enum_id = *eid, .four_state = false};
      }
    }
    if (eres.has_value()) {
      const ir::IrExpr* step_expr = mc.args.empty() ? nullptr : mc.args[0].get();
      if (auto val = EvalEnumMethod(*this, design, state, *eres, recv.logic, mc.method, step_expr,
                                    locals, now, rec_depth)) {
        return std::move(*val);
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
                       .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(pct), false),
                       .runtime_hvl_kind = ir::HvlKind::kNone};
      }
      if (mc.method == "get_coverage") {
        const double pct = owner_kernel_->coverage_->GetTypeCoverage(scg.name);
        return EvalVal{.is_string = false,
                       .is_real = true,
                       .real_val = pct,
                       .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(pct), false),
                       .runtime_hvl_kind = ir::HvlKind::kNone};
      }
      if (mc.method == "sample") {
        SampleCovergroupInstance(design, state, h, mc.args, locals, now, rec_depth + 1);
        return scalar(Logic4::Zero(32, true));
      }
      if (mc.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
        return scalar(Logic4::Zero(32, true));
      }
      if (mc.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
        return scalar(Logic4::Zero(32, true));
      }
      if (mc.method == "set_inst_name" && !mc.args.empty()) {
        const EvalVal nv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
        if (auto st = owner_kernel_->coverage_->SetInstName(cg_slot->collector_handle, nv.str);
            !st.has_value()) {
          runtime_error = std::move(st).error();
        }
        return scalar(Logic4::Zero(32, true));
      }
    }
    return scalar(Logic4::Zero(32, true));
  }

  // Event `.triggered` (IEEE 1800 §15.5.3)
  if (rkind == ir::HvlKind::kEvent && mc.method == "triggered") {
    const auto* ev = hvl_heap.GetEvent(h);
    const bool trig =
        (ev != nullptr && ev->last_triggered_time.has_value() && *ev->last_triggered_time == now);
    return scalar(Bool1(trig));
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
      return scalar(Logic4::FromU64(32, 1, true));
    }
    return scalar(Logic4::Zero(32, true));
  }

  // Mailbox `.num()`, `.try_put()`, `.try_get()`, `.try_peek()`
  if (rkind == ir::HvlKind::kMailbox) {
    auto* mb = hvl_heap.GetMailbox(h);
    if (mb == nullptr) {
      return scalar(Logic4::Zero(32, true));
    }
    if (mc.method == "num") {
      return scalar(Logic4::FromU64(32, mb->queue.size(), true));
    }
    if (mc.method == "try_put" && !mc.args.empty()) {
      if (mb->bound == 0u || mb->queue.size() < mb->bound) {
        const EvalVal item = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth);
        HvlValue hv =
            item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
          return scalar(Logic4::Zero(32, true));
        }
        mb->queue.push_back(std::move(hv));
        WakeNextMailboxGetter(*mb);
        return scalar(Logic4::FromU64(32, 1, true));
      }
      return scalar(Logic4::Zero(32, true));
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
        return scalar(Logic4::FromU64(32, 1, true));
      }
      return scalar(Logic4::Zero(32, true));
    }
  }

  const bool allow_prep = !IsAutoLocalExpr(mc.receiver.get());
  if (const auto count = CollectionCount(*this, state, rkind, h, mc.method, allow_prep)) {
    return scalar(Logic4::FromU64(32, *count, true));
  }

  // Queue & dynamic-array slicing (`q[a:b]`, `da[a:b]`, IEEE 1800-2023 §7.10.1 / §7.5)
  if (mc.method == "__slice" && mc.args.size() >= 2u &&
      (rkind == ir::HvlKind::kQueue || rkind == ir::HvlKind::kDynArray)) {
    if (rkind == ir::HvlKind::kDynArray) {
      const auto* da0 = LookupPreponedDynArray(state, h, allow_prep);
      const int64_t prev_last = queue_last_index;
      queue_last_index =
          (da0 != nullptr && !da0->elems.empty())
              ? (da0->index_descending
                     ? da0->index_lo
                     : (da0->index_lo + static_cast<int64_t>(da0->elems.size()) - 1))
              : -1;
      const EvalVal lo_v = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
      const EvalVal hi_v = EvalExpr(design, state, *mc.args[1], locals, now, rec_depth + 1);
      queue_last_index = prev_last;
      uint32_t ew = 32u;
      bool es = false;
      bool e4s = false;
      bool estr = false;
      bool eis_h = false;
      uint32_t emax = 0u;
      ir::HvlKind ekind = ir::HvlKind::kNone;
      std::vector<uint32_t> eoffs;
      std::vector<ir::HvlKind> ekinds;
      if (const auto* da_m = LookupPreponedDynArray(state, h, allow_prep); da_m != nullptr) {
        ew = da_m->elem_width;
        es = da_m->elem_signed;
        e4s = da_m->elem_four_state;
        estr = da_m->elem_string;
        eis_h = da_m->elem_is_handle;
        emax = da_m->elem_max_bound;
        ekind = da_m->elem_kind;
        eoffs = da_m->elem_handle_offsets;
        ekinds = da_m->elem_handle_kinds;
      }
      const uint32_t new_h =
          hvl_heap.AllocDynArray(ew, es, estr, 0u, e4s, 0, false, eis_h, std::move(eoffs), emax,
                                 ekind, std::move(ekinds));
      if (new_h == 0u) {
        ReportHeapLimitIfExceeded();
      }
      const auto* da = LookupPreponedDynArray(state, h, allow_prep);
      auto* dst_da = hvl_heap.GetDynArray(new_h);
      if (da != nullptr && dst_da != nullptr && !da->elems.empty() && lo_v.logic.IsKnown() &&
          hi_v.logic.IsKnown()) {
        const auto n = static_cast<int64_t>(da->elems.size());
        const int64_t bound_lo = da->index_lo;
        const int64_t bound_hi = da->index_lo + n - 1;
        const int64_t a = static_cast<int64_t>(
            lo_v.logic.Resize(64, lo_v.logic.IsSigned()).ToU64().value_or(0));
        const int64_t b = static_cast<int64_t>(
            hi_v.logic.Resize(64, hi_v.logic.IsSigned()).ToU64().value_or(0));
        if (da->index_descending) {
          const int64_t start_i = std::min<int64_t>(bound_hi, a);
          const int64_t end_i = std::max<int64_t>(bound_lo, b);
          for (int64_t i = start_i; i >= end_i; --i) {
            if (const auto pos = da->ResolveIndex(i); pos.has_value()) {
              if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(da->elems[*pos]))) {
                break;
              }
              dst_da->elems.push_back(da->elems[*pos]);
            }
          }
        } else {
          const int64_t start_i = std::max<int64_t>(bound_lo, a);
          const int64_t end_i = std::min<int64_t>(bound_hi, b);
          for (int64_t i = start_i; i <= end_i; ++i) {
            if (const auto pos = da->ResolveIndex(i); pos.has_value()) {
              if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(da->elems[*pos]))) {
                break;
              }
              dst_da->elems.push_back(da->elems[*pos]);
            }
          }
        }
      }
      return EvalVal{.is_string = false,
                     .logic = Logic4::FromU64(64, new_h, false),
                     .runtime_hvl_kind = ir::HvlKind::kDynArray};
    }
    const EvalVal lo_v =
        EvalQueueIndex(design, state, h, *mc.args[0], locals, now, rec_depth + 1, allow_prep);
    const EvalVal hi_v =
        EvalQueueIndex(design, state, h, *mc.args[1], locals, now, rec_depth + 1, allow_prep);
    uint32_t ew = 32u;
    bool es = false;
    bool e4s = false;
    bool estr = false;
    bool eis_h = false;
    uint32_t emax = 0u;
    ir::HvlKind ekind = ir::HvlKind::kNone;
    std::vector<uint32_t> eoffs;
    std::vector<ir::HvlKind> ekinds;
    if (const auto* q0 = LookupPreponedQueue(state, h, allow_prep); q0 != nullptr) {
      ew = q0->elem_width;
      es = q0->elem_signed;
      e4s = q0->elem_four_state;
      estr = q0->elem_string;
      eis_h = q0->elem_is_handle;
      emax = q0->elem_max_bound;
      ekind = q0->elem_kind;
      eoffs = q0->elem_handle_offsets;
      ekinds = q0->elem_handle_kinds;
    }
    const uint32_t new_h = hvl_heap.AllocQueue(ew, es, estr, 0u, eis_h, std::move(eoffs), emax,
                                               ekind, std::move(ekinds), e4s);
    if (new_h == 0u) {
      ReportHeapLimitIfExceeded();
    }
    // Re-fetch source queue after AllocQueue (vector growth may reallocate).
    const auto* q = LookupPreponedQueue(state, h, allow_prep);
    auto* dst_q = hvl_heap.GetQueue(new_h);
    if (q != nullptr && dst_q != nullptr && lo_v.logic.IsKnown() && hi_v.logic.IsKnown()) {
      const auto n = static_cast<int64_t>(q->elems.size());
      const int64_t lo = std::max<int64_t>(
          0, static_cast<int64_t>(
                 lo_v.logic.Resize(64, lo_v.logic.IsSigned()).ToU64().value_or(0)));
      const int64_t hi = std::min<int64_t>(
          n - 1, static_cast<int64_t>(
                     hi_v.logic.Resize(64, hi_v.logic.IsSigned()).ToU64().value_or(0)));
      for (int64_t i = lo; i <= hi; ++i) {
        const HvlValue& ev = q->elems[static_cast<size_t>(i)];
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(ev))) {
          break;
        }
        dst_q->elems.push_back(ev);
      }
    }
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(64, new_h, false),
                   .runtime_hvl_kind = ir::HvlKind::kQueue};
  }

  // Queue methods (`pop_front`, `pop_back`, IEEE 1800-2023 §7.10)
  if (rkind == ir::HvlKind::kQueue) {
    if ((mc.method == "pop_front" || mc.method == "pop_back") &&
        IsConstRefExpr(mc.receiver.get())) {
      return scalar(Logic4::Zero(32, true));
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
  } else if (detail::CanBeClassObjectKind(rkind) && !recv.is_string && !recv.is_real) {
    if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
      if (auto rng_res =
              TryEvalObjectRngMethodExpr(design, state, ObjectId(h), mc, locals, now, rec_depth);
          rng_res.has_value()) {
        return std::move(*rng_res);
      }
      // OOP Class method call (static if non-virtual per IEEE §8.20, else dynamic via vtable).
      if (mc.static_subprogram_id.has_value()) {
        target_sub_id = *mc.static_subprogram_id;
        target_this = ObjectId(h);
      } else {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto mit = cdef.vtable.find(mc.method); mit != cdef.vtable.end()) {
          target_sub_id = mit->second;
          target_this = ObjectId(h);
        }
      }
    } else if (rkind == ir::HvlKind::kClassObject && h == 0u) {
      ReportNullHandleDeref("calling method", mc.method, mc.receiver->loc);
    }
  }

  if (target_sub_id.has_value() && *target_sub_id < design.subprograms.size()) {
    ir::FuncCallIrExpr call =
        BuildEvaluatedMethodCall(design, state, *target_sub_id, target_this, mc.args,
                                 mc.default_arg_mask, locals, now, rec_depth);
    if (ShouldHaltExecution()) {
      return scalar(Logic4::AllX(32));
    }
    return EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, &mc.arg_lvals,
                                  target_this, {}, /*args_pre_marshaled=*/true);
  }

  return scalar(Logic4::Zero(32, true));
}

Kernel::Impl::MarshaledSubprogramCall Kernel::Impl::BuildMarshaledSubprogramCall(
    const ir::SimDesign& design, const StateBuffer& state, uint32_t sub_id,
    const std::vector<ir::IrExprPtr>& raw_args, const std::vector<Logic4>& caller_locals,
    uint64_t now, uint32_t rec_depth) {
  MarshaledSubprogramCall out;
  out.call.subprogram_id = sub_id;
  if (sub_id >= design.subprograms.size()) {
    return out;
  }
  const ir::SimSubprogram& sub = design.subprograms[sub_id];
  out.call.args.reserve(raw_args.size());
  out.arg_hvl_kinds.reserve(raw_args.size());
  for (size_t i = 0u; i < raw_args.size(); ++i) {
    const ir::IrExprPtr& a = raw_args[i];
    if (a == nullptr) {
      out.call.args.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32u, true)},
                     .loc = SourceLoc::Unknown()}));
      out.arg_hvl_kinds.push_back(ir::HvlKind::kNone);
      continue;
    }
    const ir::SubprogramArgMeta* am = (i < sub.args.size()) ? &sub.args[i] : nullptr;
    const ir::LocalSlotMeta* lm = (am != nullptr && am->local_slot < sub.locals.size())
                                      ? &sub.locals[am->local_slot]
                                      : nullptr;
    if (am != nullptr && !NeedsArgumentValue(am->dir, *a)) {
      out.call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(am->width, am->is_signed)}, .loc = a->loc}));
      out.arg_hvl_kinds.push_back(ir::HvlKind::kNone);
      continue;
    }
    const bool is_non_ref_seq =
        (am != nullptr && am->dir != ir::ArgDir::kRef && lm != nullptr &&
         (lm->hvl_kind == ir::HvlKind::kQueue || lm->hvl_kind == ir::HvlKind::kDynArray));
    if (is_non_ref_seq) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&a->node); ar != nullptr) {
        const ArrayId ra = ResolveActiveArray(ar->array);
        if (ra.IsValid() && ra.Index() < design.arrays.size() &&
            ar->indices.size() < design.arrays[ra.Index()].dims.size()) {
          Logic4 h = MarshalFixedArrayToContainer(design, state, *ar, *lm, caller_locals, now,
                                                  rec_depth + 1u);
          out.call.args.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = std::move(h)}, .loc = a->loc}));
          out.arg_hvl_kinds.push_back(lm->hvl_kind);
          if (ShouldHaltExecution()) {
            break;
          }
          continue;
        }
      }
    }
    const std::optional<uint32_t> ctx_w =
        (am != nullptr) ? std::optional<uint32_t>(am->width) : std::nullopt;
    const EvalVal av = EvalExpr(design, state, *a, caller_locals, now, rec_depth + 1u, ctx_w);
    if (ShouldHaltExecution()) {
      break;
    }
    const ir::HvlKind actual_hk = ResolveReceiverHvlKind(design, av, *a);
    if (av.is_string) {
      out.call.args.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = av.str}, .loc = a->loc}));
      out.arg_hvl_kinds.push_back(ir::HvlKind::kString);
    } else if (am != nullptr && am->dir != ir::ArgDir::kRef && lm != nullptr &&
               (lm->hvl_kind == ir::HvlKind::kAssocArray || lm->hvl_kind == ir::HvlKind::kQueue ||
                lm->hvl_kind == ir::HvlKind::kDynArray)) {
      Logic4 converted =
          CloneContainerIfNeeded(lm->hvl_kind, actual_hk, av.logic, lm->queue_capacity,
                                 detail::FixedArrayBoundsOf(*lm), 0u, lm->hvl_elem_four_state);
      out.call.args.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = std::move(converted)}, .loc = a->loc}));
      out.arg_hvl_kinds.push_back(lm->hvl_kind);
      if (ShouldHaltExecution()) {
        break;
      }
    } else {
      out.call.args.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = av.logic, .is_real = av.is_real},
                     .loc = a->loc}));
      out.arg_hvl_kinds.push_back(actual_hk);
    }
  }
  return out;
}
}  // namespace svpp::sim
