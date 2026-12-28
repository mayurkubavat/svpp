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

std::vector<Logic4>* Kernel::Impl::ResolveRefLocals(const RefBinding& rb) {
  if (rb.sync_locals != nullptr) {
    return rb.sync_locals;
  }
  if (rb.proc_frame_owner.has_value() && current_proc_.IsValid() &&
      current_proc_.Index() < procs.size()) {
    auto& frames = procs[current_proc_.Index()].frames;
    if (*rb.proc_frame_owner < frames.size() && frames[*rb.proc_frame_owner].payload != nullptr) {
      return &frames[*rb.proc_frame_owner].payload->saved_locals;
    }
  }
  return nullptr;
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
    // Transitive `ref` chaining: if caller's arg is itself a `ref` slot, forward the root binding.
    if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target);
        ll != nullptr && !ll->slice.has_value() && active_ref_bindings_ != nullptr &&
        ll->slot < active_ref_bindings_->size() && (*active_ref_bindings_)[ll->slot].has_value()) {
      bindings[slot] = (*active_ref_bindings_)[ll->slot];
      continue;
    }
    if (const auto* ar = std::get_if<ir::ArrayRefLval>(&lv.target); ar != nullptr) {
      bindings[slot] = RefBinding{.fixed_array = ar->array};
      continue;
    }
    // Queue element `ref` captures a stable element token so later push/pop shifts stay bound.
    if (const auto* idx = ir::GetBoxedIf<ir::HvlIndexLval>(lv.target);
        idx && idx->kind == ir::HvlKind::kQueue) {
      const auto* caller = sync_caller_locals ? sync_caller_locals : caller_locals_for_calls_;
      static const std::vector<Logic4> empty;
      const auto& locs = caller ? *caller : empty;
      Logic4 handle = Logic4::Zero(64);
      if (idx->handle_expr) {
        handle = EvalExpr(design, state, *idx->handle_expr, locs, now, 0).logic;
      } else if (idx->handle_sig.IsValid()) {
        handle = ReadEffectiveSignal(state, idx->handle_sig).value_or(Logic4::Zero(64));
      } else if (idx->local_slot && *idx->local_slot < locs.size()) {
        const auto local = *idx->local_slot;
        if (active_ref_bindings_ && local < active_ref_bindings_->size()) {
          if (const auto& rb = (*active_ref_bindings_)[local]; rb.has_value()) {
            handle = ReadRefBinding(design, state, *rb, now, 0).logic;
          } else {
            handle = ReadLocalSlot(local, locs);
          }
        } else {
          handle = ReadLocalSlot(local, locs);
        }
      }
      const auto h = static_cast<uint32_t>(handle.ToU64().value_or(0));
      const auto pos = EvalQueueIndex(design, state, h, *idx->key_expr, locs, now, 0).logic.ToU64();
      if (auto* q = hvl_heap.GetQueue(h); q && pos && *pos < q->elems.size()) {
        bindings[slot] = RefBinding{.lval = &lv, .queue_handle = h, .queue_token = q->Bind(*pos)};
      }
      continue;
    }
    bindings[slot] = RefBinding{
        .lval = &lv,
        .sync_locals = sync_caller_locals,
        .sync_shared_cells =
            (sync_caller_locals != nullptr && sync_caller_locals == current_locals_base_)
                ? current_shared_cells_
                : nullptr,
        .proc_frame_owner = proc_frame_owner,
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
        return EvalVal{.is_string = value->is_string, .logic = value->bits, .str = value->str};
      }
    }
  }
  if (rb.fixed_array.IsValid()) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64u, rb.fixed_array.raw, false)};
  }
  if (rb.lval == nullptr) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }
  const std::vector<Logic4>* ref_locs = ResolveRefLocals(rb);
  std::vector<uint32_t>* ref_shared = ResolveRefSharedCells(rb);
  static const std::vector<Logic4> kEmptyLocals;
  const std::vector<Logic4>& locs = (ref_locs != nullptr) ? *ref_locs : kEmptyLocals;
  // Temporarily switch to the referent's local frame so index/slice expressions resolve there.
  const auto* saved_refs = active_ref_bindings_;
  const std::vector<Logic4>* saved_base = current_locals_base_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  active_ref_bindings_ = nullptr;
  current_locals_base_ = ref_locs;
  current_shared_cells_ = ref_shared;
  EvalVal res = std::visit(
      [&](const auto& t) -> EvalVal {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          const ir::SimSignal& meta = design.signals[t.signal.Index()];
          if (meta.hvl_kind == ir::HvlKind::kString) {
            const std::string& sv = (t.signal.Index() < string_signals.size())
                                        ? string_signals[t.signal.Index()]
                                        : std::string{};
            return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = sv};
          }
          Logic4 v = ReadEffectiveSignal(state, t.signal).value_or(Logic4::AllX(meta.width));
          if (t.slice.has_value()) {
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*t.slice, v.Width(), [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, locs, now, rec_depth + 1).logic;
                });
            v = r.unknown ? Logic4::AllX(r.width, rb.lval->is_signed)
                          : ExtractClippedSlice(v, r.lsb, r.width, r.clip_lo, r.clip_hi,
                                                rb.lval->is_signed);
          }
          return EvalVal{.is_string = false, .logic = std::move(v)};
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (t.slot < locs.size()) {
            const Logic4& slot_val = ReadLocalSlot(t.slot, locs);
            if (rb.lval->hvl_kind == ir::HvlKind::kString) {
              return EvalVal{.is_string = true,
                             .logic = Logic4::Zero(1),
                             .str = LookupLocalString(slot_val.ToU64().value_or(0))};
            }
            Logic4 v = slot_val;
            if (t.slice.has_value()) {
              const ResolvedBitSlice r =
                  ResolveBitSliceChain(*t.slice, v.Width(), [&](const ir::IrExpr& e) {
                    return EvalExpr(design, state, e, locs, now, rec_depth + 1).logic;
                  });
              v = r.unknown ? Logic4::AllX(r.width, rb.lval->is_signed)
                            : ExtractClippedSlice(v, r.lsb, r.width, r.clip_lo, r.clip_hi,
                                                  rb.lval->is_signed);
            }
            return EvalVal{.is_string = false, .logic = std::move(v)};
          }
          return EvalVal{.is_string = false, .logic = Logic4::AllX(t.width, t.is_signed)};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (t == nullptr) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
          }
          const ir::SimArray& arr = design.arrays[t->array.Index()];
          const auto lin =
              EvalArrayLinearIndex(design, state, arr, t->indices, locs, now, rec_depth + 1);
          if (!lin.has_value()) {
            return EvalVal{.is_string = false,
                           .logic = Logic4::AllX(arr.elem_width, arr.elem_signed)};
          }
          Logic4 v = ReadArrayElemWithOverlay(state, t->array, *lin)
                         .value_or(Logic4::AllX(arr.elem_width));
          if (t->slice.has_value()) {
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*t->slice, v.Width(), [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, locs, now, rec_depth + 1).logic;
                });
            v = r.unknown ? Logic4::AllX(r.width, rb.lval->is_signed)
                          : ExtractClippedSlice(v, r.lsb, r.width, r.clip_lo, r.clip_hi,
                                                rb.lval->is_signed);
          }
          return EvalVal{.is_string = false, .logic = std::move(v)};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>) {
          if (t == nullptr) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
          }
          ir::ObjFieldReadIrExpr rd{.obj_expr = nullptr, .field_name = t->field_name};
          const EvalVal base = EvalExpr(design, state, *t->obj_expr, locs, now, rec_depth + 1);
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
            const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
            if (const auto fit = cdef.field_index.find(t->field_name);
                fit != cdef.field_index.end()) {
              const HvlValue& fv = obj->fields[fit->second];
              return EvalVal{.is_string = fv.is_string, .logic = fv.bits, .str = fv.str};
            }
          }
          (void)rd;
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        } else {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
      },
      rb.lval->target);
  current_shared_cells_ = saved_shared;
  current_locals_base_ = saved_base;
  active_ref_bindings_ = saved_refs;
  return res;
}

void Kernel::Impl::WriteRefBinding(const ir::SimDesign& design, StateBuffer& state,
                                   const RefBinding& rb,
                                   const ir::OptionalBox<ir::BitSliceTarget>& slice,
                                   const Logic4& rhs, std::optional<std::string_view> rhs_str,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   ProcessId driver, ir::HvlKind rhs_hvl_kind) {
  if (rb.lval == nullptr) {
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
  std::vector<uint32_t>* ref_shared = ResolveRefSharedCells(rb);
  std::vector<Logic4>& target_locs = (ref_locs != nullptr) ? *ref_locs : dummy_locs;
  const auto* saved_refs = active_ref_bindings_;
  const std::vector<Logic4>* saved_base = current_locals_base_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  active_ref_bindings_ = nullptr;
  current_locals_base_ = ref_locs;
  current_shared_cells_ = ref_shared;
  CommitBlockingLvalue(design, state, *rb.lval, final_val, target_locs, now, driver, rhs_str,
                       rhs_hvl_kind);
  current_shared_cells_ = saved_shared;
  current_locals_base_ = saved_base;
  active_ref_bindings_ = saved_refs;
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
