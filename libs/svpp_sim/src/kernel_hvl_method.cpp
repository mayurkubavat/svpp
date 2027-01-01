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
      return q != nullptr ? q->Size() : 0u;
    }
    if (kind == ir::HvlKind::kDynArray) {
      const auto* da = impl.LookupPreponedDynArray(state, handle, allow_preponed);
      return da != nullptr ? da->Size() : 0u;
    }
  }
  return std::nullopt;
}

constexpr bool IsEnumValueMethodName(std::string_view name) noexcept {
  return name == "first" || name == "last" || name == "next" || name == "prev";
}

constexpr bool IsEnumMethodName(std::string_view name) noexcept {
  return IsEnumValueMethodName(name) || name == "num" || name == "name";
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
  auto read_sig = [&](SignalId sid) -> uint32_t {
    if (!sid.IsValid() || sid.Index() >= design.signals.size() ||
        design.signals[sid.Index()].hvl_kind != want) {
      return 0u;
    }
    const auto v = impl.ReadEffectiveSignal(state, sid);
    return v.has_value() ? static_cast<uint32_t>(v->ToU64().value_or(0)) : 0u;
  };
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
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node); sr != nullptr) {
    return read_sig(sr->signal);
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
          sfit != cdef.static_fields.end()) {
        return read_sig(sfit->second);
      }
    }
  }
  return 0u;
}

template <typename MetaT>
std::optional<ResolvedEnumReceiver> MetaEnum(const MetaT& m) noexcept {
  if (m.hvl_kind == ir::HvlKind::kNone && m.enum_id.has_value()) {
    return ResolvedEnumReceiver{.enum_id = *m.enum_id, .four_state = m.four_state};
  }
  return std::nullopt;
}

std::optional<ResolvedEnumReceiver> SignalEnum(const ir::SimDesign& design, SignalId sid) {
  return (sid.IsValid() && sid.Index() < design.signals.size())
             ? MetaEnum(design.signals[sid.Index()])
             : std::nullopt;
}

std::optional<ResolvedEnumReceiver> SubprogramReturnEnum(const ir::SimDesign& design,
                                                         uint32_t sub_id) {
  if (sub_id >= design.subprograms.size()) {
    return std::nullopt;
  }
  const ir::SimSubprogram& sub = design.subprograms[sub_id];
  return (!sub.returns_void && sub.return_slot < sub.locals.size())
             ? MetaEnum(sub.locals[sub.return_slot])
             : std::nullopt;
}

template <typename ImplT>
std::optional<ResolvedEnumReceiver> ResolveReceiverEnum(
    const ImplT& impl, const ir::SimDesign& design, const StateBuffer& state,
    const ir::IrExpr& recv, const std::vector<Logic4>& locals, uint32_t depth = 0u) {
  if (depth >= 16u) {
    return std::nullopt;
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    return SignalEnum(design, sr->signal);
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    return (impl.current_local_metas_ != nullptr && lr->slot < impl.current_local_metas_->size())
               ? MetaEnum((*impl.current_local_metas_)[lr->slot])
               : std::nullopt;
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
        return MetaEnum(cdef.fields[fit->second]);
      }
      if (const auto sfit = cdef.static_fields.find(of->field_name);
          sfit != cdef.static_fields.end()) {
        return SignalEnum(design, sfit->second);
      }
      if (const auto mit = cdef.vtable.find(of->field_name); mit != cdef.vtable.end()) {
        return SubprogramReturnEnum(design, mit->second);
      }
    }
    const auto eid = impl.InferReceiverEnumId(design, recv);
    return eid.has_value() ? std::optional<ResolvedEnumReceiver>{{*eid, false}} : std::nullopt;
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
    if (rd->handle_sig.IsValid() && rd->handle_sig.Index() < design.signals.size()) {
      if (const ir::SimSignal& s = design.signals[rd->handle_sig.Index()]; s.enum_id.has_value()) {
        return ResolvedEnumReceiver{*s.enum_id, s.hvl_elem_four_state};
      }
    }
    if (rd->local_slot.has_value() && impl.current_local_metas_ != nullptr &&
        *rd->local_slot < impl.current_local_metas_->size()) {
      if (const ir::LocalSlotMeta& lm = (*impl.current_local_metas_)[*rd->local_slot];
          lm.enum_id.has_value()) {
        return ResolvedEnumReceiver{*lm.enum_id, lm.hvl_elem_four_state};
      }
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
    return (te->else_expr != nullptr)
               ? ResolveReceiverEnum(impl, design, state, *te->else_expr, locals, depth + 1u)
               : std::nullopt;
  }
  return std::nullopt;
}

// IEEE 1800-2023 §6.19.5: Shared evaluator for parenthesized (`e.next(N)`) and
// paren-less (`e.next`, `e.name`, ...) enum built-in methods.
template <typename ImplT>
std::optional<typename ImplT::EvalVal> TryEvalEnumMethod(
    ImplT& impl, const ir::SimDesign& design, const StateBuffer& state,
    const ir::IrExpr& recv_expr, const Logic4& recv_logic, std::string_view method,
    const ir::IrExpr* step_expr, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  auto eres = ResolveReceiverEnum(impl, design, state, recv_expr, locals);
  if (!eres.has_value()) {
    if (const auto eid =
            impl.ResolveReceiverEnumId(design, state, recv_expr, locals, now, rec_depth);
        eid.has_value()) {
      eres = ResolvedEnumReceiver{.enum_id = *eid, .four_state = false};
    }
  }
  if (!eres.has_value() || eres->enum_id >= design.enums.size()) {
    return std::nullopt;
  }
  using EvalValT = typename ImplT::EvalVal;
  const ir::SimEnumDef& edef = design.enums[eres->enum_id];
  if (edef.members.empty()) {
    return std::nullopt;
  }
  auto scalar = [](Logic4 v) {
    return EvalValT{.logic = std::move(v), .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  if (method == "first" || method == "last") {
    return scalar(method == "first" ? edef.members.front().second : edef.members.back().second);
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
    return EvalValT{.is_string = true,
                    .logic = Logic4::Zero(1),
                    .str = cur_idx.has_value() ? edef.members[*cur_idx].first : std::string{},
                    .runtime_hvl_kind = ir::HvlKind::kString};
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
      return scalar(eres->four_state ? Logic4::AllX(edef.width, edef.is_signed)
                                     : Logic4::Zero(edef.width, edef.is_signed));
    }
    const uint64_t n = edef.members.size();
    const uint64_t offset = step % n;
    const size_t next_idx = static_cast<size_t>(
        (static_cast<uint64_t>(*cur_idx) + (method == "next" ? offset : (n - offset))) % n);
    return scalar(edef.members[next_idx].second);
  }
  return std::nullopt;
}

template <typename EvalValT>
EvalValT MakeRealEvalVal(double rv, Logic4 bits, ir::HvlKind hk = ir::HvlKind::kNone) {
  return EvalValT{.is_string = false,
                  .is_real = true,
                  .real_val = rv,
                  .logic = std::move(bits),
                  .runtime_hvl_kind = hk};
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
  const auto val_of = [](Logic4 v, ir::HvlKind hk = ir::HvlKind::kNone) {
    return EvalVal{.is_string = false, .logic = std::move(v), .runtime_hvl_kind = hk};
  };
  const auto str_val = [](std::string s) {
    return EvalVal{.is_string = true,
                   .logic = Logic4::Zero(1),
                   .str = std::move(s),
                   .runtime_hvl_kind = ir::HvlKind::kString};
  };
  const EvalVal base = EvalExpr(design, state, *rd.obj_expr, locals, now, rec_depth);
  const auto raw_handle = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  const ir::HvlKind rkind = ResolveReceiverHvlKind(design, base, *rd.obj_expr);

  if (const auto count = CollectionCount(*this, state, rkind, raw_handle, rd.field_name,
                                         !IsAutoLocalExpr(rd.obj_expr.get()))) {
    return val_of(Logic4::FromU64(32, *count, true));
  }

  // IEEE 1800-2023 §6.19.5 / §13.5.5: Paren-less enum method reads (`e.name`, `e.first`,
  // `e.last`, `e.next`, `e.prev`, `e.num`). Must run before `hvl_heap.GetObject(...)` so
  // enum integer values (e.g., `1`, `2`) cannot collide with live heap `ObjectId`s.
  if (rkind == ir::HvlKind::kNone && !base.is_string && IsEnumMethodName(rd.field_name)) {
    if (auto val = TryEvalEnumMethod(*this, design, state, *rd.obj_expr, base.logic, rd.field_name,
                                     nullptr, locals, now, rec_depth)) {
      return std::move(*val);
    }
  }

  // IEEE 1800-2023 §9.7 / §13.5: Paren-less `process::status` & `get_randstate` reads.
  if (rkind == ir::HvlKind::kProcess &&
      (rd.field_name == "get_randstate" || rd.field_name == "status")) {
    const ProcessId tpid = (raw_handle > 0u && (raw_handle - 1u) < procs.size())
                               ? ProcessId(raw_handle - 1u)
                               : ProcessId::Invalid();
    return (rd.field_name == "get_randstate")
               ? str_val(ProcessGetRandstate(tpid))
               : val_of(Logic4::FromI64(32, ProcessStatusCode(tpid), true));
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
            return val_of(std::move(*sampled), smeta.hvl_kind);
          }
        }
        if (smeta.hvl_kind == ir::HvlKind::kString) {
          return str_val(ReadStringSignal(state, sid));
        }
        const StateBuffer& src_buf = (rd.preponed_sample && sva_history_shift_ == 0u &&
                                      preponed_state.SignalCount() == state.SignalCount())
                                         ? preponed_state
                                         : state;
        Logic4 lv = ReadEffectiveSignal(src_buf, sid).value_or(Logic4::AllX(1));
        if (smeta.is_real) {
          const auto rv = std::bit_cast<double>(lv.Resize(64, false).ToU64().value_or(0));
          return MakeRealEvalVal<EvalVal>(rv, std::move(lv), smeta.hvl_kind);
        }
        return val_of(std::move(lv), smeta.hvl_kind);
      }
      if (const ScopeId cid = LookupScopeChild(target_scope, rd.field_name); cid.IsValid()) {
        return val_of(Logic4::FromU64(64, static_cast<uint64_t>(cid.raw) + 1u, false),
                      ir::HvlKind::kVirtualInterface);
      }
      if (auto arr_ev = TryEvalClockingOrVifArrayRead(design, state, target_scope, rd, now);
          arr_ev.has_value()) {
        return std::move(*arr_ev);
      }
    }
    return val_of(Logic4::AllX(1));
  }

  // Class object field read (`this.x` / `obj.x`). Never alias non-class HVL handles.
  if (detail::CanBeClassObjectKind(rkind) && !base.is_string && !base.is_real) {
    if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_handle)); obj != nullptr) {
      if (rd.field_name == "get_randstate") {
        return str_val(ObjectGetRandstate(ObjectId(raw_handle)));
      }
      const auto make_real = [](const Logic4& bits, ir::HvlKind hk) {
        const auto rv = std::bit_cast<double>(bits.Resize(64, false).ToU64().value_or(0));
        return MakeRealEvalVal<EvalVal>(rv, bits, hk);
      };
      const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
      if (const auto fit = cdef.field_index.find(rd.field_name); fit != cdef.field_index.end()) {
        const HvlValue& fv = obj->fields[fit->second];
        const ir::HvlKind fhk = cdef.fields[fit->second].hvl_kind;
        if (cdef.fields[fit->second].is_real) {
          return make_real(fv.bits, fhk);
        }
        return EvalVal{
            .is_string = fv.is_string, .logic = fv.bits, .str = fv.str, .runtime_hvl_kind = fhk};
      }
      if (const auto sfit = cdef.static_fields.find(rd.field_name);
          sfit != cdef.static_fields.end()) {
        const ir::SimSignal& s = design.signals[sfit->second.Index()];
        if (s.hvl_kind == ir::HvlKind::kString) {
          return str_val(ReadStringSignal(state, sfit->second));
        }
        const Logic4 v = ReadEffectiveSignal(state, sfit->second).value_or(Logic4::Zero(s.width));
        return s.is_real ? make_real(v, s.hvl_kind) : val_of(v, s.hvl_kind);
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
  return val_of(Logic4::Zero(32, true));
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
  const auto i32 = [&](uint64_t v) { return scalar(Logic4::FromU64(32, v, true)); };
  const auto handle_val = [](uint32_t new_h, ir::HvlKind k) {
    return EvalVal{
        .is_string = false, .logic = Logic4::FromU64(64, new_h, false), .runtime_hvl_kind = k};
  };
  const EvalVal recv = EvalExpr(design, state, *mc.receiver, locals, now, rec_depth);
  const ir::HvlKind rkind = ResolveReceiverHvlKind(design, recv, *mc.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  // Enum methods (IEEE 1800-2023 §6.19.5: first, last, next, prev, num, name)
  if (rkind == ir::HvlKind::kNone && !recv.is_string && IsEnumMethodName(mc.method)) {
    if (auto val = TryEvalEnumMethod(*this, design, state, *mc.receiver, recv.logic, mc.method,
                                     mc.args.empty() ? nullptr : mc.args[0].get(), locals, now,
                                     rec_depth)) {
      return std::move(*val);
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
      CoverageCollector& cov = *owner_kernel_->coverage_;
      if (mc.method == "get_inst_coverage" || mc.method == "get_coverage") {
        const std::string& cg_name = design.covergroups[cg_slot->covergroup_id].name;
        const double pct = (mc.method == "get_inst_coverage")
                               ? cov.GetInstCoverage(cg_slot->collector_handle)
                               : cov.GetTypeCoverage(cg_name);
        return MakeRealEvalVal<EvalVal>(
            pct, Logic4::FromU64(64, std::bit_cast<uint64_t>(pct), false));
      }
      if (mc.method == "sample") {
        SampleCovergroupInstance(design, state, h, mc.args, locals, now, rec_depth + 1);
      } else if (mc.method == "start") {
        cov.Start(cg_slot->collector_handle);
      } else if (mc.method == "stop") {
        cov.Stop(cg_slot->collector_handle);
      } else if (mc.method == "set_inst_name" && !mc.args.empty()) {
        const EvalVal nv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
        if (auto st = cov.SetInstName(cg_slot->collector_handle, nv.str); !st.has_value()) {
          runtime_error = std::move(st).error();
        }
      }
    }
    return i32(0u);
  }

  // Event `.triggered` (IEEE 1800 §15.5.3)
  if (rkind == ir::HvlKind::kEvent && mc.method == "triggered") {
    const auto* ev = hvl_heap.GetEvent(h);
    return scalar(Bool1(ev != nullptr && ev->last_triggered_time.has_value() &&
                        *ev->last_triggered_time == now));
  }

  // Semaphore `.try_get(n)`
  if (rkind == ir::HvlKind::kSemaphore && mc.method == "try_get") {
    const int64_t n = !mc.args.empty()
                          ? static_cast<int64_t>(
                                EvalExpr(design, state, *mc.args[0], locals, now, rec_depth)
                                    .logic.ToU64()
                                    .value_or(1))
                          : 1;
    if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr && sem->keys >= n) {
      sem->keys -= n;
      return i32(1u);
    }
    return i32(0u);
  }

  // Mailbox `.num()`, `.try_put()`, `.try_get()`, `.try_peek()`
  if (rkind == ir::HvlKind::kMailbox) {
    auto* mb = hvl_heap.GetMailbox(h);
    if (mb == nullptr) {
      return i32(0u);
    }
    if (mc.method == "num") {
      return i32(mb->queue.size());
    }
    if (mc.method == "try_put" && !mc.args.empty()) {
      if (mb->bound != 0u && mb->queue.size() >= mb->bound) {
        return i32(0u);
      }
      const EvalVal item = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth);
      HvlValue hv =
          item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
      if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
        return i32(0u);
      }
      mb->queue.push_back(std::move(hv));
      WakeNextMailboxGetter(*mb);
      return i32(1u);
    }
    if ((mc.method == "try_get" || mc.method == "try_peek") && !mc.arg_lvals.empty()) {
      if (mb->queue.empty()) {
        return i32(0u);
      }
      const HvlValue val = mb->queue.front();
      if (mc.method == "try_get") {
        hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(val));
        mb->queue.pop_front();
        WakeNextMailboxPutter(*mb);
      }
      if (const std::optional<ir::IrLvalue>& dst = mc.arg_lvals[0];
          dst.has_value() && mut_state_for_calls_ != nullptr) {
        std::vector<Logic4> tmp_locs = locals;
        std::vector<Logic4>& target_locs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
        CommitBlockingLvalue(
            design, *mut_state_for_calls_, *dst, val.bits, target_locs, now, current_proc_,
            val.is_string ? std::optional<std::string_view>(val.str) : std::nullopt);
      }
      return i32(1u);
    }
  }

  const bool allow_prep = !IsAutoLocalExpr(mc.receiver.get());
  if (const auto count = CollectionCount(*this, state, rkind, h, mc.method, allow_prep)) {
    return i32(*count);
  }

  // Queue & dynamic-array slicing (`q[a:b]`, `da[a:b]`, IEEE 1800-2023 §7.10.1 / §7.5)
  if (mc.method == "__slice" && mc.args.size() >= 2u &&
      (rkind == ir::HvlKind::kQueue || rkind == ir::HvlKind::kDynArray)) {
    auto to_i64 = [](const Logic4& v) noexcept {
      return static_cast<int64_t>(v.Resize(64, v.IsSigned()).ToU64().value_or(0));
    };
    auto push_checked = [&](auto* dst, const HvlValue& ev) {
      if (!CheckHeapBudget(dst->SingleElemBytes(ev))) {
        return false;
      }
      dst->PushBack(ev);
      return true;
    };
    if (rkind == ir::HvlKind::kDynArray) {
      const auto* da0 = LookupPreponedDynArray(state, h, allow_prep);
      const int64_t prev_last = queue_last_index;
      queue_last_index =
          (da0 != nullptr && !da0->Empty())
              ? (da0->index_descending
                     ? da0->index_lo
                     : (da0->index_lo + static_cast<int64_t>(da0->Size()) - 1))
              : -1;
      const EvalVal lo_v = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
      const EvalVal hi_v = EvalExpr(design, state, *mc.args[1], locals, now, rec_depth + 1);
      queue_last_index = prev_last;
      const auto* da_m = LookupPreponedDynArray(state, h, allow_prep);
      const uint32_t new_h =
          (da_m != nullptr)
              ? hvl_heap.AllocDynArray(da_m->elem_width, da_m->elem_signed, da_m->elem_string, 0u,
                                       da_m->elem_four_state, 0, false, da_m->elem_is_handle,
                                       da_m->elem_handle_offsets, da_m->elem_max_bound,
                                       da_m->elem_kind, da_m->elem_handle_kinds)
              : hvl_heap.AllocDynArray(32u, false, false, 0u, false);
      if (new_h == 0u) {
        ReportHeapLimitIfExceeded();
      }
      const auto* da = LookupPreponedDynArray(state, h, allow_prep);
      auto* dst_da = hvl_heap.GetDynArray(new_h);
      if (da != nullptr && dst_da != nullptr && !da->Empty() && lo_v.logic.IsKnown() &&
          hi_v.logic.IsKnown()) {
        const int64_t bound_lo = da->index_lo;
        const int64_t bound_hi = da->index_lo + static_cast<int64_t>(da->Size()) - 1;
        const int64_t a = to_i64(lo_v.logic);
        const int64_t b = to_i64(hi_v.logic);
        const bool desc = da->index_descending;
        const int64_t start_i = desc ? std::min(bound_hi, a) : std::max(bound_lo, a);
        const int64_t end_i = desc ? std::max(bound_lo, b) : std::min(bound_hi, b);
        const int64_t step = desc ? -1 : 1;
        for (int64_t i = start_i; desc ? (i >= end_i) : (i <= end_i); i += step) {
          if (const auto pos = da->ResolveIndex(i);
              pos.has_value() && !push_checked(dst_da, da->Get(*pos))) {
            break;
          }
        }
      }
      return handle_val(new_h, ir::HvlKind::kDynArray);
    }
    const EvalVal lo_v =
        EvalQueueIndex(design, state, h, *mc.args[0], locals, now, rec_depth + 1, allow_prep);
    const EvalVal hi_v =
        EvalQueueIndex(design, state, h, *mc.args[1], locals, now, rec_depth + 1, allow_prep);
    const auto* q0 = LookupPreponedQueue(state, h, allow_prep);
    const uint32_t new_h =
        (q0 != nullptr)
            ? hvl_heap.AllocQueue(q0->elem_width, q0->elem_signed, q0->elem_string, 0u,
                                  q0->elem_is_handle, q0->elem_handle_offsets, q0->elem_max_bound,
                                  q0->elem_kind, q0->elem_handle_kinds, q0->elem_four_state)
            : hvl_heap.AllocQueue(32u, false, false, 0u);
    if (new_h == 0u) {
      ReportHeapLimitIfExceeded();
    }
    // Re-fetch source queue after AllocQueue (vector growth may reallocate).
    const auto* q = LookupPreponedQueue(state, h, allow_prep);
    auto* dst_q = hvl_heap.GetQueue(new_h);
    if (q != nullptr && dst_q != nullptr && lo_v.logic.IsKnown() && hi_v.logic.IsKnown()) {
      const int64_t lo = std::max<int64_t>(0, to_i64(lo_v.logic));
      const int64_t hi =
          std::min<int64_t>(static_cast<int64_t>(q->Size()) - 1, to_i64(hi_v.logic));
      for (int64_t i = lo; i <= hi; ++i) {
        if (!push_checked(dst_q, q->Get(static_cast<size_t>(i)))) {
          break;
        }
      }
    }
    return handle_val(new_h, ir::HvlKind::kQueue);
  }

  // Queue methods (`pop_front`, `pop_back`, IEEE 1800-2023 §7.10)
  if (rkind == ir::HvlKind::kQueue) {
    if ((mc.method == "pop_front" || mc.method == "pop_back") &&
        IsConstRefExpr(mc.receiver.get())) {
      return i32(0u);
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
      const auto& subs = design.scopes[h - 1u].subprograms;
      if (const auto mit = subs.find(mc.method); mit != subs.end()) {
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
      const auto& vt = design.classes[obj->class_id.Index()].vtable;
      if (mc.static_subprogram_id.has_value()) {
        target_sub_id = *mc.static_subprogram_id;
      } else if (const auto mit = vt.find(mc.method); mit != vt.end()) {
        target_sub_id = mit->second;
      }
      if (target_sub_id.has_value()) {
        target_this = ObjectId(h);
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

  return i32(0u);
}

}  // namespace svpp::sim
