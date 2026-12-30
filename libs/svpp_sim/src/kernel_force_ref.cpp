// =============================================================================
// kernel_force_ref.cpp — IEEE 1800 §13.5.2 Live `ref` & §10.6.1 Proc `assign`
// =============================================================================

/// @file kernel_force_ref.cpp
/// @brief Implements IEEE 1800-2023 §13.5.2 live pass-by-reference `ref`
///        argument binding, transitive chaining, queue-element token tracking,
///        and slice-aware reads/writes (`BuildRefBindings`, `ReadRefBinding`,
///        `WriteRefBinding`), plus §10.6.1 procedural continuous
///        `assign`/`deassign` fanout and `force`/`release` interop.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

// =============================================================================
// 1. IEEE 1800-2023 §13.5.2 Live Pass-by-Reference `ref` Bindings
// =============================================================================

const std::vector<std::optional<Kernel::Impl::RefBinding>>* Kernel::Impl::ActiveRefBindingsForProc(
    ProcessId pid) const {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return nullptr;
  }
  const ProcRuntime& pr = procs[pid.Index()];
  assert(pr.VerifyActiveTaskFrameIdx());
  if (pr.active_task_frame_idx >= 0) {
    const ExecFrame& f = pr.frames[static_cast<size_t>(pr.active_task_frame_idx)];
    return (f.payload != nullptr && !f.payload->ref_bindings.empty()) ? &f.payload->ref_bindings
                                                                      : nullptr;
  }
  return nullptr;
}

namespace {

template <typename EvalValT>
EvalValT MakeRealEvalVal(Logic4 bits, ir::HvlKind hk) noexcept {
  const auto rv = std::bit_cast<double>(bits.Resize(64, false).ToU64().value_or(0));
  return EvalValT{.is_string = false,
                  .is_real = true,
                  .real_val = rv,
                  .logic = std::move(bits),
                  .runtime_hvl_kind = hk};
}

template <typename ImplT>
auto* ResolveRefTaskPayload(ImplT& impl, const typename ImplT::RefBinding& rb) noexcept {
  using PayloadT = std::conditional_t<std::is_const_v<ImplT>, const typename ImplT::TaskCallPayload,
                                      typename ImplT::TaskCallPayload>;
  if (rb.proc_frame_owner.has_value() && impl.current_proc_.IsValid() &&
      impl.current_proc_.Index() < impl.procs.size()) {
    auto& frames = impl.procs[impl.current_proc_.Index()].frames;
    if (*rb.proc_frame_owner < frames.size()) {
      return static_cast<PayloadT*>(frames[*rb.proc_frame_owner].payload.get());
    }
  }
  return static_cast<PayloadT*>(nullptr);
}

template <typename ImplT>
uint32_t ResolveHvlIndexHandle(ImplT& impl, const ir::SimDesign& design, const StateBuffer& state,
                               const ir::HvlIndexLval& idx, const std::vector<Logic4>& locs,
                               uint64_t now, uint32_t rec_depth) {
  if (idx.handle_expr != nullptr) {
    return static_cast<uint32_t>(
        impl.EvalExpr(design, state, *idx.handle_expr, locs, now, rec_depth)
            .logic.ToU64()
            .value_or(0));
  }
  if (idx.handle_sig.IsValid()) {
    return static_cast<uint32_t>(impl.ReadEffectiveSignal(state, idx.handle_sig)
                                     .value_or(Logic4::Zero(64))
                                     .ToU64()
                                     .value_or(0));
  }
  if (idx.local_slot.has_value()) {
    const uint32_t slot = *idx.local_slot;
    if (impl.active_ref_bindings_ != nullptr && slot < impl.active_ref_bindings_->size() &&
        (*impl.active_ref_bindings_)[slot].has_value()) {
      return static_cast<uint32_t>(
          impl.ReadRefBinding(design, state, *(*impl.active_ref_bindings_)[slot], now, rec_depth)
              .logic.ToU64()
              .value_or(0));
    }
    if (slot < locs.size()) {
      return static_cast<uint32_t>(impl.ReadLocalSlot(slot, locs).ToU64().value_or(0));
    }
  }
  return 0u;
}

}  // namespace

std::vector<Logic4>* Kernel::Impl::ResolveRefLocals(const RefBinding& rb) {
  if (rb.sync_proc_owner.IsValid() && rb.sync_proc_owner.Index() < procs.size()) {
    return &procs[rb.sync_proc_owner.Index()].locals;
  }
  if (rb.sync_locals != nullptr) {
    return rb.sync_locals;
  }
  if (auto* tp = ResolveRefTaskPayload(*this, rb); tp != nullptr) {
    return &tp->saved_locals;
  }
  return nullptr;
}

const std::vector<ir::LocalSlotMeta>* Kernel::Impl::ResolveRefLocalMetas(
    const ir::SimDesign& design, const RefBinding& rb) const noexcept {
  if (rb.caller_local_metas != nullptr) {
    return rb.caller_local_metas;
  }
  if (const auto* tp = ResolveRefTaskPayload(*this, rb); tp != nullptr) {
    const ProcRuntime& pr = procs[current_proc_.Index()];
    if (tp->prev_task_frame_idx >= 0 &&
        static_cast<size_t>(tp->prev_task_frame_idx) < pr.frames.size()) {
      const uint32_t sid = pr.frames[static_cast<size_t>(tp->prev_task_frame_idx)].subprogram_id;
      if (sid < design.subprograms.size()) {
        return &design.subprograms[sid].locals;
      }
    }
    if (pr.origin_subprogram_id.has_value() &&
        *pr.origin_subprogram_id < design.subprograms.size()) {
      return &design.subprograms[*pr.origin_subprogram_id].locals;
    }
    if (current_proc_.Index() < design.processes.size()) {
      return &design.ProcessLocals(design.processes[current_proc_.Index()]);
    }
  }
  return nullptr;
}

const std::vector<std::optional<Kernel::Impl::RefBinding>>* Kernel::Impl::ResolveRefBindings(
    const RefBinding& rb) const noexcept {
  if (!rb.proc_frame_owner.has_value()) {
    return rb.sync_ref_bindings;
  }
  if (const auto* tp = ResolveRefTaskPayload(*this, rb); tp != nullptr) {
    const auto& frames = procs[current_proc_.Index()].frames;
    if (tp->prev_task_frame_idx >= 0 &&
        static_cast<size_t>(tp->prev_task_frame_idx) < frames.size()) {
      const TaskCallPayload* pp =
          frames[static_cast<size_t>(tp->prev_task_frame_idx)].payload.get();
      return (pp != nullptr && !pp->ref_bindings.empty()) ? &pp->ref_bindings : nullptr;
    }
  }
  return nullptr;
}

ObjectId Kernel::Impl::ResolveRefThis(const RefBinding& rb) const noexcept {
  if (const auto* tp = ResolveRefTaskPayload(*this, rb); tp != nullptr) {
    return tp->saved_this;
  }
  return rb.caller_this;
}

std::vector<std::optional<Kernel::Impl::RefBinding>> Kernel::Impl::BuildRefBindings(
    const ir::SimSubprogram& sub, const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
    std::vector<Logic4>* sync_caller_locals, std::optional<size_t> proc_frame_owner,
    const ir::SimDesign& design, const StateBuffer& state, uint64_t now) {
  std::vector<std::optional<RefBinding>> bindings;
  bool any_ref = false;
  for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
    if (sub.args[i].dir == ir::ArgDir::kRef && arg_lvals[i].has_value()) {
      any_ref = true;
      break;
    }
  }
  if (!any_ref) {
    return bindings;
  }
  bindings.resize(sub.locals.size());
  for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
    const std::optional<ir::IrLvalue>& opt_lv = arg_lvals[i];
    if (sub.args[i].dir != ir::ArgDir::kRef || !opt_lv.has_value()) {
      continue;
    }
    const uint32_t slot = sub.args[i].local_slot;
    if (slot >= bindings.size()) {
      continue;
    }
    const ir::IrLvalue& lv = *opt_lv;
    const bool arg_const = sub.args[i].is_const;
    // Transitive `ref` chaining: if caller's arg is itself a `ref` slot, forward the root binding.
    if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target);
        ll != nullptr && !ll->slice.has_value() && active_ref_bindings_ != nullptr &&
        ll->slot < active_ref_bindings_->size() && (*active_ref_bindings_)[ll->slot].has_value()) {
      RefBinding forwarded = *(*active_ref_bindings_)[ll->slot];
      forwarded.is_const = forwarded.is_const || arg_const;
      bindings[slot] = std::move(forwarded);
      continue;
    }
    if (const auto* ar = std::get_if<ir::ArrayRefLval>(&lv.target); ar != nullptr) {
      bindings[slot] = RefBinding{.fixed_array = ar->array, .is_const = arg_const};
      continue;
    }
    // Queue element `ref` captures a stable element token so later push/pop shifts stay bound.
    if (const auto* idx = ir::GetBoxedIf<ir::HvlIndexLval>(lv.target);
        idx && idx->kind == ir::HvlKind::kQueue && !idx->slice.has_value()) {
      const auto* caller = sync_caller_locals ? sync_caller_locals : caller_locals_for_calls_;
      static const std::vector<Logic4> empty;
      const auto& locs = caller ? *caller : empty;
      const bool elem_const = arg_const ||
                              (idx->local_slot.has_value() && IsConstRefSlot(*idx->local_slot)) ||
                              IsConstRefExpr(idx->handle_expr.get());
      const uint32_t h = ResolveHvlIndexHandle(*this, design, state, *idx, locs, now, 0);
      const auto pos = EvalQueueIndex(design, state, h, *idx->key_expr, locs, now, 0).logic.ToU64();
      if (auto* q = hvl_heap.GetQueue(h); q && pos && *pos < q->elems.size()) {
        bindings[slot] = RefBinding{.lval = &lv,
                                    .caller_local_metas = current_local_metas_,
                                    .caller_this = current_this_,
                                    .queue_handle = h,
                                    .queue_token = q->Bind(*pos),
                                    .is_const = elem_const};
      }
      continue;
    }
    const bool caller_is_proc = !proc_frame_owner.has_value() && sync_caller_locals != nullptr &&
                                current_proc_.IsValid() && current_proc_.Index() < procs.size() &&
                                sync_caller_locals == &procs[current_proc_.Index()].locals;
    bindings[slot] = RefBinding{
        .lval = &lv,
        .sync_locals = caller_is_proc ? nullptr : sync_caller_locals,
        .sync_shared_cells = (!caller_is_proc && sync_caller_locals != nullptr &&
                              sync_caller_locals == current_locals_base_)
                                 ? current_shared_cells_
                                 : nullptr,
        .sync_ref_bindings = proc_frame_owner.has_value() ? nullptr : active_ref_bindings_,
        .caller_local_metas = current_local_metas_,
        .proc_frame_owner = proc_frame_owner,
        .sync_proc_owner = caller_is_proc ? current_proc_ : ProcessId::Invalid(),
        .caller_this = current_this_,
        .is_const = arg_const,
    };
  }
  return bindings;
}

Kernel::Impl::EvalVal Kernel::Impl::ReadRefBinding(const ir::SimDesign& design,
                                                   const StateBuffer& state, const RefBinding& rb,
                                                   uint64_t now, uint32_t rec_depth) {
  if (rb.queue_token) {
    if (auto* q = hvl_heap.GetQueue(rb.queue_handle)) {
      if (const auto* value = q->Resolve(rb.queue_token)) {
        const ir::HvlKind elem_hk =
            value->is_string ? ir::HvlKind::kString
                             : (rb.lval != nullptr ? rb.lval->hvl_kind : ir::HvlKind::kNone);
        if (rb.lval != nullptr && rb.lval->is_real) {
          return MakeRealEvalVal<EvalVal>(value->bits, elem_hk);
        }
        return EvalVal{.is_string = value->is_string,
                       .logic = value->bits,
                       .str = value->str,
                       .runtime_hvl_kind = elem_hk};
      }
    }
    if (rb.lval == nullptr) {
      return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
    }
    if (rb.lval->hvl_kind == ir::HvlKind::kString) {
      return EvalVal{
          .is_string = true, .logic = Logic4::Zero(1), .runtime_hvl_kind = ir::HvlKind::kString};
    }
    if (rb.lval->is_real) {
      return MakeRealEvalVal<EvalVal>(Logic4::Zero(64, false), rb.lval->hvl_kind);
    }
    return EvalVal{.is_string = false,
                   .logic = rb.lval->four_state ? Logic4::AllX(rb.lval->width, rb.lval->is_signed)
                                                : Logic4::Zero(rb.lval->width, rb.lval->is_signed),
                   .runtime_hvl_kind = rb.lval->hvl_kind};
  }
  if (rb.fixed_array.IsValid()) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64u, rb.fixed_array.raw, false)};
  }
  if (rb.lval == nullptr) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }
  std::vector<Logic4>* ref_locs = ResolveRefLocals(rb);
  static const std::vector<Logic4> kEmptyLocals;
  const std::vector<Logic4>& locs = (ref_locs != nullptr) ? *ref_locs : kEmptyLocals;
  const ScopedRefContext ctx_guard(*this, ResolveRefBindings(rb), ResolveRefLocalMetas(design, rb),
                                   ref_locs, ResolveRefSharedCellsLive(rb), ResolveRefThis(rb));
  auto apply_bit_slice = [&](const ir::OptionalBox<ir::BitSliceTarget>& slice_opt,
                             EvalVal val) -> EvalVal {
    if (!slice_opt.has_value()) {
      return val;
    }
    const ResolvedBitSlice r =
        ResolveBitSliceChain(*slice_opt, val.logic.Width(), [&](const ir::IrExpr& e) {
          return EvalExpr(design, state, e, locs, now, rec_depth + 1).logic;
        });
    val.logic = r.unknown ? Logic4::AllX(r.width, rb.lval->is_signed)
                          : ExtractClippedSlice(val.logic, r.lsb, r.width, r.clip_lo, r.clip_hi,
                                                rb.lval->is_signed);
    val.is_string = false;
    val.is_real = false;
    val.runtime_hvl_kind = rb.lval->hvl_kind;
    return val;
  };
  auto read_signal_val = [&](SignalId sid, const ir::OptionalBox<ir::BitSliceTarget>& sl,
                             bool zero_default) -> EvalVal {
    const ir::SimSignal& meta = design.signals[sid.Index()];
    if (!sl.has_value() && meta.hvl_kind == ir::HvlKind::kString) {
      const std::string& sv =
          (sid.Index() < string_signals.size()) ? string_signals[sid.Index()] : std::string{};
      return EvalVal{.is_string = true,
                     .logic = Logic4::Zero(1),
                     .str = sv,
                     .runtime_hvl_kind = ir::HvlKind::kString};
    }
    Logic4 v = ReadEffectiveSignal(state, sid)
                   .value_or(zero_default ? Logic4::Zero(meta.width) : Logic4::AllX(meta.width));
    if (!sl.has_value() && meta.is_real) {
      return MakeRealEvalVal<EvalVal>(std::move(v), meta.hvl_kind);
    }
    return apply_bit_slice(
        sl, EvalVal{.is_string = false, .logic = std::move(v), .runtime_hvl_kind = meta.hvl_kind});
  };
  return std::visit(
      [&](const auto& t) -> EvalVal {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          return read_signal_val(ResolveActiveSignal(t.signal), t.slice, false);
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (active_ref_bindings_ != nullptr && t.slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[t.slot].has_value()) {
            return apply_bit_slice(
                t.slice, ReadRefBinding(design, state, *(*active_ref_bindings_)[t.slot], now,
                                        rec_depth + 1));
          }
          if (t.slot < locs.size()) {
            const Logic4& slot_val = ReadLocalSlot(t.slot, locs);
            const ir::LocalSlotMeta* lm =
                (current_local_metas_ != nullptr && t.slot < current_local_metas_->size())
                    ? &(*current_local_metas_)[t.slot]
                    : nullptr;
            const ir::HvlKind slot_hk = (lm != nullptr && lm->hvl_kind != ir::HvlKind::kNone)
                                            ? lm->hvl_kind
                                            : rb.lval->hvl_kind;
            const bool slot_is_real = (lm != nullptr) ? lm->is_real : rb.lval->is_real;
            if (!t.slice.has_value() && slot_hk == ir::HvlKind::kString) {
              return EvalVal{.is_string = true,
                             .logic = Logic4::Zero(1),
                             .str = LookupLocalString(slot_val.ToU64().value_or(0)),
                             .runtime_hvl_kind = ir::HvlKind::kString};
            }
            if (!t.slice.has_value() && slot_is_real) {
              return MakeRealEvalVal<EvalVal>(slot_val, slot_hk);
            }
            return apply_bit_slice(
                t.slice,
                EvalVal{.is_string = false, .logic = slot_val, .runtime_hvl_kind = slot_hk});
          }
          return EvalVal{.is_string = false, .logic = Logic4::AllX(t.width, t.is_signed)};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (t == nullptr) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
          }
          const ArrayId ra = ResolveActiveArray(t->array);
          const ir::SimArray& arr = design.arrays[ra.Index()];
          const auto lin =
              EvalArrayLinearIndex(design, state, arr, t->indices, locs, now, rec_depth + 1);
          if (!lin.has_value()) {
            return EvalVal{.is_string = false,
                           .logic = Logic4::AllX(arr.elem_width, arr.elem_signed),
                           .runtime_hvl_kind = arr.hvl_elem_kind};
          }
          Logic4 v =
              ReadArrayElemWithOverlay(state, ra, *lin).value_or(Logic4::AllX(arr.elem_width));
          if (!t->slice.has_value() && rb.lval->is_real) {
            return MakeRealEvalVal<EvalVal>(std::move(v), arr.hvl_elem_kind);
          }
          return apply_bit_slice(t->slice, EvalVal{.is_string = false,
                                                   .logic = std::move(v),
                                                   .runtime_hvl_kind = arr.hvl_elem_kind});
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>) {
          if (t == nullptr || t->obj_expr == nullptr) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
          }
          const EvalVal base = EvalExpr(design, state, *t->obj_expr, locs, now, rec_depth + 1);
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          const ir::HvlKind rkind = ResolveReceiverHvlKind(design, base, *t->obj_expr);
          if (std::holds_alternative<ir::ScopeHandleIrExpr>(t->obj_expr->node) ||
              rkind == ir::HvlKind::kVirtualInterface) {
            if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
              const ScopeId target_scope(raw_h - 1u);
              SignalId sid = SignalId::Invalid();
              if (!t->clocking_name.empty()) {
                if (const auto cb = LookupScopeClocking(target_scope, t->clocking_name);
                    cb.has_value() && *cb < design.clockings.size()) {
                  const auto& sigs = design.clockings[*cb].signals;
                  if (const auto it = sigs.find(t->field_name); it != sigs.end()) {
                    sid = it->second;
                  }
                }
              } else {
                sid = LookupScopeSignal(target_scope, t->field_name);
              }
              if (sid.IsValid()) {
                return read_signal_val(sid, t->slice, false);
              }
              if (const ScopeId cid = LookupScopeChild(target_scope, t->field_name);
                  cid.IsValid()) {
                return EvalVal{
                    .is_string = false,
                    .logic = Logic4::FromU64(64, static_cast<uint64_t>(cid.raw) + 1u, false),
                    .runtime_hvl_kind = ir::HvlKind::kVirtualInterface};
              }
            }
            return EvalVal{.is_string = false,
                           .logic = Logic4::AllX(rb.lval->width, rb.lval->is_signed),
                           .runtime_hvl_kind = ir::HvlKind::kNone};
          }
          if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
            const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
            if (const auto fit = cdef.field_index.find(t->field_name);
                fit != cdef.field_index.end()) {
              const HvlValue& fv = obj->fields[fit->second];
              const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
              const ir::HvlKind fhk = (fm.hvl_kind == ir::HvlKind::kNone && fm.is_array)
                                          ? ir::HvlKind::kDynArray
                                          : fm.hvl_kind;
              if (!t->slice.has_value() && fm.is_real) {
                return MakeRealEvalVal<EvalVal>(fv.bits, fhk);
              }
              return apply_bit_slice(t->slice, EvalVal{.is_string = fv.is_string,
                                                       .logic = fv.bits,
                                                       .str = fv.str,
                                                       .runtime_hvl_kind = fhk});
            }
            if (const auto sfit = cdef.static_fields.find(t->field_name);
                sfit != cdef.static_fields.end() && sfit->second.Index() < design.signals.size()) {
              return read_signal_val(sfit->second, t->slice, true);
            }
          } else if (rkind == ir::HvlKind::kClassObject && raw_h == 0u) {
            ReportNullHandleDeref("reading member", t->field_name, t->obj_expr->loc);
          }
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>) {
          if (t == nullptr || t->key_expr == nullptr) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
          }
          if (t->kind == ir::HvlKind::kString) {
            std::string sv;
            if (t->handle_expr != nullptr) {
              sv = EvalExpr(design, state, *t->handle_expr, locs, now, rec_depth + 1).str;
            } else if (t->handle_sig.IsValid() && t->handle_sig.Index() < string_signals.size()) {
              sv = string_signals[t->handle_sig.Index()];
            } else if (t->local_slot.has_value()) {
              const uint32_t slot = *t->local_slot;
              if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
                  (*active_ref_bindings_)[slot].has_value()) {
                sv = ReadRefBinding(design, state, *(*active_ref_bindings_)[slot], now,
                                    rec_depth + 1)
                         .str;
              } else if (slot < locs.size()) {
                sv = LookupLocalString(ReadLocalSlot(slot, locs).ToU64().value_or(0));
              }
            }
            const EvalVal kv = EvalExpr(design, state, *t->key_expr, locs, now, rec_depth + 1);
            if (!kv.logic.IsKnown()) {
              return EvalVal{.is_string = false, .logic = Logic4::Zero(8u, false)};
            }
            const auto idx =
                static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
            const uint8_t ch = (idx >= 0 && static_cast<size_t>(idx) < sv.size())
                                   ? static_cast<uint8_t>(sv[static_cast<size_t>(idx)])
                                   : 0u;
            return EvalVal{.is_string = false, .logic = Logic4::FromU64(8u, ch, false)};
          }
          if (t->kind == ir::HvlKind::kFixedArrayRef && t->local_slot.has_value() &&
              active_ref_bindings_ != nullptr && *t->local_slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[*t->local_slot].has_value() &&
              (*active_ref_bindings_)[*t->local_slot]->fixed_array.IsValid()) {
            const ArrayId aid = (*active_ref_bindings_)[*t->local_slot]->fixed_array;
            const ir::SimArray& arr = design.arrays[aid.Index()];
            const EvalVal kv = EvalExpr(design, state, *t->key_expr, locs, now, rec_depth + 1);
            if (!kv.logic.IsKnown()) {
              return EvalVal{.is_string = false,
                             .logic = arr.elem_four_state
                                          ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                          : Logic4::Zero(arr.elem_width, arr.elem_signed),
                             .runtime_hvl_kind = arr.hvl_elem_kind};
            }
            const auto idx_i64 =
                static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
            if (const auto norm = arr.NormalizeIndex(0, idx_i64); norm.has_value()) {
              Logic4 v = ReadArrayElemWithOverlay(state, aid, *norm)
                             .value_or(Logic4::AllX(arr.elem_width));
              const bool fixed_real = t->elem_is_real || rb.lval->is_real ||
                                      (current_local_metas_ != nullptr &&
                                       *t->local_slot < current_local_metas_->size() &&
                                       (*current_local_metas_)[*t->local_slot].hvl_elem_is_real);
              if (!t->slice.has_value() && fixed_real) {
                return MakeRealEvalVal<EvalVal>(std::move(v), arr.hvl_elem_kind);
              }
              return apply_bit_slice(t->slice, EvalVal{.is_string = false,
                                                       .logic = std::move(v),
                                                       .runtime_hvl_kind = arr.hvl_elem_kind});
            }
            return EvalVal{.is_string = false,
                           .logic = Logic4::Zero(arr.elem_width, arr.elem_signed),
                           .runtime_hvl_kind = arr.hvl_elem_kind};
          }
          const uint32_t h =
              ResolveHvlIndexHandle(*this, design, state, *t, locs, now, rec_depth + 1);
          const EvalVal kv =
              (t->kind == ir::HvlKind::kQueue)
                  ? EvalQueueIndex(design, state, h, *t->key_expr, locs, now, rec_depth + 1)
                  : EvalExpr(design, state, *t->key_expr, locs, now, rec_depth + 1);
          bool elem_real = t->elem_is_real || rb.lval->is_real;
          if (!elem_real && t->local_slot.has_value() && current_local_metas_ != nullptr &&
              *t->local_slot < current_local_metas_->size()) {
            elem_real = (*current_local_metas_)[*t->local_slot].hvl_elem_is_real;
          } else if (!elem_real && t->handle_sig.IsValid() &&
                     t->handle_sig.Index() < design.signals.size()) {
            elem_real = design.signals[t->handle_sig.Index()].hvl_elem_is_real;
          }
          auto format_elem = [&](const HvlValue& e) -> EvalVal {
            const ir::HvlKind ehk = e.is_string ? ir::HvlKind::kString : rb.lval->hvl_kind;
            if (!t->slice.has_value() && elem_real) {
              return MakeRealEvalVal<EvalVal>(e.bits, ehk);
            }
            return apply_bit_slice(t->slice, EvalVal{.is_string = e.is_string,
                                                     .logic = e.bits,
                                                     .str = e.str,
                                                     .runtime_hvl_kind = ehk});
          };
          if (t->kind == ir::HvlKind::kQueue) {
            if (const auto* q = hvl_heap.GetQueue(h); q != nullptr && !q->elems.empty()) {
              const size_t pos = kv.logic.ToU64().value_or(q->elems.size());
              if (pos < q->elems.size()) {
                return format_elem(q->elems[pos]);
              }
            }
          } else if (t->kind == ir::HvlKind::kDynArray || t->kind == ir::HvlKind::kFixedArrayRef) {
            if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
              if (kv.logic.IsKnown()) {
                const auto raw_idx = static_cast<int64_t>(
                    kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
                if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
                  return format_elem(da->elems[*pos]);
                }
              }
              return EvalVal{
                  .is_string = (rb.lval->hvl_kind == ir::HvlKind::kString) || da->elem_string,
                  .logic = Logic4::Zero(da->elem_width, da->elem_signed),
                  .runtime_hvl_kind = rb.lval->hvl_kind};
            }
          } else if (t->kind == ir::HvlKind::kAssocArray) {
            if (const auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
              const HvlValue* found = nullptr;
              if (aa->key_is_string) {
                const auto it = aa->str_map.find(kv.str);
                found = (it != aa->str_map.end())
                            ? &it->second
                            : (aa->default_value ? &*aa->default_value : nullptr);
              } else if (kv.logic.IsKnown()) {
                const auto it = aa->int_map.find(aa->NormalizeIntKey(kv.logic));
                found = (it != aa->int_map.end())
                            ? &it->second
                            : (aa->default_value ? &*aa->default_value : nullptr);
              } else if (aa->default_value) {
                found = &*aa->default_value;
              }
              if (found != nullptr) {
                return format_elem(*found);
              }
              return EvalVal{.is_string = aa->elem_string,
                             .logic = aa->elem_four_state
                                          ? Logic4::AllX(aa->elem_width, aa->elem_signed)
                                          : Logic4::Zero(aa->elem_width, aa->elem_signed),
                             .runtime_hvl_kind = rb.lval->hvl_kind};
            }
          }
          return EvalVal{.is_string = false,
                         .logic = Logic4::Zero(rb.lval->width, rb.lval->is_signed)};
        } else {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
      },
      rb.lval->target);
}

void Kernel::Impl::WriteRefBinding(const ir::SimDesign& design, StateBuffer& state,
                                   const RefBinding& rb,
                                   const ir::OptionalBox<ir::BitSliceTarget>& slice,
                                   const Logic4& rhs, std::optional<std::string_view> rhs_str,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   ProcessId driver, ir::HvlKind rhs_hvl_kind) {
  if (rb.lval == nullptr || rb.is_const) {
    return;
  }
  Logic4 final_val = rhs;
  if (slice.has_value()) {
    const EvalVal cur = ReadRefBinding(design, state, rb, now, 0);
    const ResolvedBitSlice r = ResolveBitSliceChain(
        *slice, cur.logic.Width(),
        [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
    if (r.unknown) {
      const XPropMode mode = ActiveXPropMode(driver);
      if (mode == XPropMode::kOff || r.width == 0u) {
        return;
      }
      const auto tw = static_cast<int64_t>(cur.logic.Width());
      const auto eff_lo = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw));
      const auto eff_hi = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw));
      if (eff_lo >= eff_hi) {
        return;
      }
      const Logic4 sized_rhs = rhs.Resize(r.width, false);
      Logic4 updated = cur.logic;
      bool any_hit = false;
      const int64_t min_abs = static_cast<int64_t>(eff_lo) - static_cast<int64_t>(r.width) + 1;
      const int64_t max_abs = static_cast<int64_t>(eff_hi) - 1;
      for (int64_t abs_lsb = min_abs; abs_lsb <= max_abs; ++abs_lsb) {
        if (!MatchesKnownBits(r.unknown_idx, SubI64Wrap(abs_lsb, r.lsb))) {
          continue;
        }
        for (uint32_t b = 0; b < r.width; ++b) {
          const int64_t dst = abs_lsb + static_cast<int64_t>(b);
          if (dst >= static_cast<int64_t>(eff_lo) && dst < static_cast<int64_t>(eff_hi)) {
            any_hit = true;
            const auto db = static_cast<uint32_t>(dst);
            updated.SetBit(db, (mode == XPropMode::kXMerge)
                                   ? Bit4::kX
                                   : MergeTMergeBit(updated.Bit(db), sized_rhs.Bit(b)));
          }
        }
      }
      if (!any_hit) {
        return;
      }
      ++xprop_merges;
      final_val = std::move(updated);
    } else {
      const auto cl =
          ClipSliceWrite(r.lsb, r.width, r.clip_lo,
                         std::min<int64_t>(r.clip_hi, static_cast<int64_t>(cur.logic.Width())));
      if (!cl.has_value()) {
        return;
      }
      final_val = ApplySliceWrite(cur.logic, rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
    }
  }
  if (rb.queue_token) {
    if (auto* q = hvl_heap.GetQueue(rb.queue_handle)) {
      if (auto* value = q->Resolve(rb.queue_token)) {
        *value =
            rhs_str
                ? HvlValue::FromString(std::string(*rhs_str))
                : HvlValue::FromLogic(ResizeForAssign(final_val, q->elem_width, q->elem_signed));
      }
    }
    return;
  }
  std::vector<Logic4> dummy_locs;
  std::vector<Logic4>* ref_locs = ResolveRefLocals(rb);
  std::vector<uint32_t>* ref_shared = ResolveRefSharedCellsLive(rb);
  const std::vector<ir::LocalSlotMeta>* ref_metas = ResolveRefLocalMetas(design, rb);
  const auto* ref_parent_refs = ResolveRefBindings(rb);
  const ObjectId ref_this = ResolveRefThis(rb);
  std::vector<Logic4>& target_locs = (ref_locs != nullptr) ? *ref_locs : dummy_locs;
  const ScopedRefContext ctx_guard(*this, ref_parent_refs, ref_metas, ref_locs, ref_shared,
                                   ref_this);
  CommitBlockingLvalue(design, state, *rb.lval, final_val, target_locs, now, driver, rhs_str,
                       rhs_hvl_kind);
}

// =============================================================================
// 2. IEEE 1800-2023 §10.6.1 Procedural Continuous `assign` / `deassign`
// =============================================================================

void Kernel::Impl::ApplyProcAssign(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                   const ir::IrExpr* rhs, const std::vector<SignalId>& rhs_reads,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size() || rhs == nullptr) {
    return;
  }
  ApplyProcDeassign(sig);
  if (proc_assign_fanout.size() < design.signals.size()) {
    proc_assign_fanout.resize(design.signals.size());
  }
  proc_assigns.insert_or_assign(
      sig.raw, ProcAssignEntry{.rhs = rhs, .locals_snapshot = locals, .rhs_reads = rhs_reads});
  for (SignalId dep : rhs_reads) {
    if (dep.IsValid() && dep.Index() < proc_assign_fanout.size()) {
      auto& fans = proc_assign_fanout[dep.Index()];
      if (std::ranges::find(fans, sig) == fans.end()) {
        fans.push_back(sig);
      }
      SetSignalHookFlag(dep, kHookDynamicWaiterOrAssignForce);
    }
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  const EvalVal v = EvalExpr(design, state, *rhs, locals, now, 0, meta.width);
  in_proc_assign_commit_ = true;
  CommitSignalWrite(design, state, sig, v.logic, driver);
  in_proc_assign_commit_ = false;
}

void Kernel::Impl::ApplyProcDeassign(SignalId sig) {
  const auto it = proc_assigns.find(sig.raw);
  if (it == proc_assigns.end()) {
    return;
  }
  for (SignalId dep : it->second.rhs_reads) {
    if (dep.IsValid() && dep.Index() < proc_assign_fanout.size()) {
      auto& fans = proc_assign_fanout[dep.Index()];
      std::erase(fans, sig);
    }
  }
  proc_assigns.erase(it);
}

void Kernel::Impl::ReevalProcAssignsOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                                SignalId dep_sig, uint64_t now) {
  if (!dep_sig.IsValid() || dep_sig.Index() >= proc_assign_fanout.size() ||
      proc_assign_fanout[dep_sig.Index()].empty()) {
    return;
  }
  // Snapshot fanout list since re-evaluation can trigger nested assign/deassign mutations.
  const std::vector<SignalId> targets = proc_assign_fanout[dep_sig.Index()];
  for (SignalId target : targets) {
    const auto it = proc_assigns.find(target.raw);
    if (it == proc_assigns.end() || it->second.rhs == nullptr) {
      continue;
    }
    const ir::SimSignal& meta = design.signals[target.Index()];
    std::vector<Logic4> scratch_locals = it->second.locals_snapshot;
    const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &scratch_locals);
    const EvalVal v = EvalExpr(design, state, *it->second.rhs, scratch_locals, now, 0, meta.width);
    in_proc_assign_commit_ = true;
    CommitSignalWrite(design, state, target, v.logic, ProcessId::Invalid());
    in_proc_assign_commit_ = false;
  }
}

void Kernel::Impl::ReapplyProcAssignOnRelease(const ir::SimDesign& design, StateBuffer& state,
                                              SignalId sig, uint64_t now) {
  const auto it = proc_assigns.find(sig.raw);
  if (it == proc_assigns.end() || it->second.rhs == nullptr) {
    return;
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  std::vector<Logic4> scratch_locals = it->second.locals_snapshot;
  const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &scratch_locals);
  const EvalVal v = EvalExpr(design, state, *it->second.rhs, scratch_locals, now, 0, meta.width);
  Logic4 sized = ResizeForAssign(v.logic, meta.width, meta.is_signed);
  if (!meta.four_state) {
    sized = sized.ToTwoState();
  }
  const auto dep = state.Deposit(sig, sized);
  (void)dep;
}

}  // namespace svpp::sim
