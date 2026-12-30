// =============================================================================
// kernel_out_lval.cpp — Call-Entry Output/Inout Target Capture & Copy-Out
// =============================================================================

/// @file kernel_out_lval.cpp
/// @brief Snapshots resolved `output`/`inout` lvalue coordinates (array indices,
///        bit-slice offsets/clipping bounds, HVL container handles/keys, and
///        object/VIF handles) at subprogram call entry and commits copy-out
///        values to those captured coordinates on return (IEEE 1800-2023
///        §13.3.1 / §13.5.1).

#include <algorithm>
#include <limits>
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

template <typename Fn>
void VisitLvalNode(const ir::IrLvalue& lv, Fn&& fn) {
  std::visit(
      [&](const auto& raw) {
        if constexpr (requires { *raw; }) {
          if (raw != nullptr) {
            fn(*raw);
          }
        } else {
          fn(raw);
        }
      },
      lv.target);
}

}  // namespace

Kernel::Impl::CapturedOutTarget Kernel::Impl::CaptureOutTarget(const ir::SimDesign& design,
                                                               const StateBuffer& state,
                                                               const ir::IrLvalue& lv,
                                                               const std::vector<Logic4>& locals,
                                                               uint64_t now, uint32_t rec_depth) {
  CapturedOutTarget cap;
  cap.orig = &lv;
  auto eval_bit = [&](const ir::IrExpr& e) {
    return EvalExpr(design, state, e, locals, now, rec_depth).logic;
  };
  VisitLvalNode(lv, [&](const auto& target) {
    using T = std::decay_t<decltype(target)>;
    if constexpr (std::is_same_v<T, ir::SignalLval>) {
      const SignalId rs = ResolveActiveSignal(target.signal);
      cap.kind = CapturedOutTarget::Kind::kSignal;
      cap.sig = rs;
      if (target.slice.has_value()) {
        const uint32_t sw = (rs.Index() < design.signals.size())
                                ? design.signals[rs.Index()].width
                                : state.ReadDriven(rs).value_or(Logic4::Zero(1)).Width();
        cap.has_slice = true;
        cap.slice = ResolveBitSliceChain(*target.slice, sw, eval_bit);
      }
    } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
      const ArrayId ra = ResolveActiveArray(target.array);
      const ir::SimArray& arr = design.arrays[ra.Index()];
      const auto lin =
          EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, rec_depth);
      if (!lin.has_value()) {
        cap.kind = CapturedOutTarget::Kind::kNoop;
        return;
      }
      cap.kind = CapturedOutTarget::Kind::kArray;
      cap.arr = ra;
      cap.linear_idx = *lin;
      if (target.slice.has_value()) {
        cap.has_slice = true;
        cap.slice = ResolveBitSliceChain(*target.slice, arr.elem_width, eval_bit);
      }
    } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
      cap.kind = CapturedOutTarget::Kind::kLocal;
      cap.slot = target.slot;
      if (target.slice.has_value()) {
        uint32_t base_w = target.width;
        if (active_ref_bindings_ != nullptr && target.slot < active_ref_bindings_->size() &&
            (*active_ref_bindings_)[target.slot].has_value()) {
          base_w = ReadRefBinding(design, state, *(*active_ref_bindings_)[target.slot], now,
                                  rec_depth + 1)
                       .logic.Width();
        } else if (target.slot < locals.size()) {
          base_w = ReadLocalSlot(target.slot, locals).Width();
        }
        cap.has_slice = true;
        cap.slice = ResolveBitSliceChain(*target.slice, base_w, eval_bit);
      }
    } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
      cap.kind = CapturedOutTarget::Kind::kConcat;
      cap.parts.reserve(target.parts.size());
      for (const ir::IrLvalue& part : target.parts) {
        cap.parts.push_back(CaptureOutTarget(design, state, part, locals, now, rec_depth));
      }
    } else if constexpr (std::is_same_v<T, ir::HvlIndexLval>) {
      if ((target.local_slot.has_value() && IsConstRefSlot(*target.local_slot)) ||
          IsConstRefExpr(target.handle_expr.get())) {
        cap.kind = CapturedOutTarget::Kind::kNoop;
        return;
      }
      if (target.kind == ir::HvlKind::kFixedArrayRef && target.local_slot.has_value() &&
          active_ref_bindings_ != nullptr && *target.local_slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[*target.local_slot].has_value() &&
          (*active_ref_bindings_)[*target.local_slot]->fixed_array.IsValid()) {
        const ArrayId aid = (*active_ref_bindings_)[*target.local_slot]->fixed_array;
        const ir::SimArray& arr = design.arrays[aid.Index()];
        const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, rec_depth);
        if (!kv.logic.IsKnown()) {
          cap.kind = CapturedOutTarget::Kind::kNoop;
          return;
        }
        const auto idx_i64 =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        const auto norm = arr.NormalizeIndex(0, idx_i64);
        if (!norm.has_value()) {
          cap.kind = CapturedOutTarget::Kind::kNoop;
          return;
        }
        cap.kind = CapturedOutTarget::Kind::kFixedArrayRefElem;
        cap.arr = aid;
        cap.linear_idx = *norm;
        if (target.slice.has_value()) {
          cap.has_slice = true;
          cap.slice = ResolveBitSliceChain(*target.slice, arr.elem_width, eval_bit);
        }
        return;
      }
      if (target.kind == ir::HvlKind::kString) {
        const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, rec_depth);
        if (!kv.logic.IsKnown()) {
          cap.kind = CapturedOutTarget::Kind::kNoop;
          return;
        }
        const auto idx =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        if (idx < 0) {
          cap.kind = CapturedOutTarget::Kind::kNoop;
          return;
        }
        cap.kind = CapturedOutTarget::Kind::kStringChar;
        cap.int_key = idx;
        if (target.handle_expr != nullptr) {
          if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&target.handle_expr->node);
              of != nullptr) {
            const EvalVal base = EvalExpr(design, state, *of->obj_expr, locals, now, rec_depth);
            cap.handle = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          }
        }
        return;
      }
      uint32_t h = 0u;
      std::optional<EvalVal> pre_kv;
      if (target.handle_expr != nullptr) {
        if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&target.handle_expr->node);
            rd != nullptr &&
            (rd->elem_kind == ir::HvlKind::kQueue || rd->elem_kind == ir::HvlKind::kAssocArray)) {
          bool assoc_key_str = false;
          if (rd->elem_kind == ir::HvlKind::kAssocArray) {
            pre_kv = EvalExpr(design, state, *target.key_expr, locals, now, rec_depth);
            if (!pre_kv->is_string && !pre_kv->logic.IsKnown()) {
              cap.kind = CapturedOutTarget::Kind::kNoop;
              return;
            }
            assoc_key_str = pre_kv->is_string;
          }
          const EvalVal hv =
              EvalHvlIndexRead(design, state, *rd, locals, now, rec_depth, true, assoc_key_str);
          h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
        } else {
          const EvalVal hv = EvalExpr(design, state, *target.handle_expr, locals, now, rec_depth);
          h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
        }
      } else if (target.handle_sig.IsValid()) {
        h = static_cast<uint32_t>(ReadEffectiveSignal(state, target.handle_sig)
                                      .value_or(Logic4::Zero(64))
                                      .ToU64()
                                      .value_or(0));
      } else if (target.local_slot.has_value() && active_ref_bindings_ != nullptr &&
                 *target.local_slot < active_ref_bindings_->size() &&
                 (*active_ref_bindings_)[*target.local_slot].has_value()) {
        const EvalVal hv = ReadRefBinding(
            design, state, *(*active_ref_bindings_)[*target.local_slot], now, rec_depth);
        h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
      } else if (target.local_slot.has_value() && *target.local_slot < locals.size()) {
        h = static_cast<uint32_t>(ReadLocalSlot(*target.local_slot, locals).ToU64().value_or(0));
      }
      const EvalVal kv =
          pre_kv.has_value()
              ? std::move(*pre_kv)
              : (target.kind == ir::HvlKind::kQueue
                     ? EvalQueueIndex(design, state, h, *target.key_expr, locals, now, rec_depth)
                     : EvalExpr(design, state, *target.key_expr, locals, now, rec_depth));
      cap.kind = CapturedOutTarget::Kind::kHvlContainerElem;
      cap.handle = h;
      cap.hvl_kind = target.kind;
      if (target.kind == ir::HvlKind::kQueue) {
        const auto pos = kv.logic.ToU64();
        cap.key_valid = pos.has_value();
        cap.u64_pos = pos.value_or(std::numeric_limits<uint64_t>::max());
      } else if (target.kind == ir::HvlKind::kDynArray ||
                 target.kind == ir::HvlKind::kFixedArrayRef) {
        cap.key_valid = kv.logic.IsKnown();
        cap.int_key =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      } else if (target.kind == ir::HvlKind::kAssocArray) {
        const auto* aa = hvl_heap.GetAssocArray(h);
        cap.key_is_str = (aa != nullptr && aa->key_is_string);
        cap.key_valid = cap.key_is_str || kv.logic.IsKnown();
        if (cap.key_is_str)
          cap.str_key = kv.str;
        else
          cap.int_key = aa != nullptr
                            ? aa->NormalizeIntKey(kv.logic)
                            : static_cast<int64_t>(
                                  kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      }
      if (target.slice.has_value()) {
        cap.has_slice = true;
        cap.slice =
            ResolveBitSliceChain(*target.slice, std::numeric_limits<uint32_t>::max(), eval_bit);
      }
    } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
      if (target.clocking_skew > 0u || !target.clocking_name.empty()) {
        cap.kind = CapturedOutTarget::Kind::kFallback;
        return;
      }
      const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, rec_depth);
      const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
      const ir::HvlKind rkind = ResolveReceiverHvlKind(design, base, *target.obj_expr);
      cap.kind = CapturedOutTarget::Kind::kObjField;
      cap.handle = raw_h;
      cap.hvl_kind = rkind;
      if (target.slice.has_value()) {
        uint32_t field_w = std::numeric_limits<uint32_t>::max();
        if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
            rkind == ir::HvlKind::kVirtualInterface) {
          if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
            if (const SignalId sid = LookupScopeSignal(ScopeId(raw_h - 1u), target.field_name);
                sid.IsValid() && sid.Index() < design.signals.size()) {
              field_w = design.signals[sid.Index()].width;
            }
          }
        } else if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
          const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
          if (const auto fit = cdef.field_index.find(target.field_name);
              fit != cdef.field_index.end()) {
            field_w = cdef.fields[fit->second].width;
          }
        }
        cap.has_slice = true;
        cap.slice = ResolveBitSliceChain(*target.slice, field_w, eval_bit);
      }
    } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
      cap.kind = CapturedOutTarget::Kind::kNoop;
    } else {
      cap.kind = CapturedOutTarget::Kind::kFallback;
    }
  });
  return cap;
}

std::vector<std::optional<Kernel::Impl::CapturedOutTarget>> Kernel::Impl::CaptureOutTargets(
    const ir::SimSubprogram& sub, const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
    const ir::SimDesign& design, const StateBuffer& state, const std::vector<Logic4>& locals,
    uint64_t now, uint32_t rec_depth) {
  bool any_out = false;
  for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
    if ((sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
        arg_lvals[i].has_value()) {
      any_out = true;
      break;
    }
  }
  if (!any_out) {
    return {};
  }
  std::vector<std::optional<CapturedOutTarget>> caps(std::min(sub.args.size(), arg_lvals.size()));
  for (size_t i = 0; i < caps.size(); ++i) {
    if ((sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
        arg_lvals[i].has_value()) {
      caps[i] = CaptureOutTarget(design, state, *arg_lvals[i], locals, now, rec_depth);
    }
  }
  return caps;
}

void Kernel::Impl::CommitCapturedOutTarget(const ir::SimDesign& design, StateBuffer* mut_state,
                                           const StateBuffer& state, const CapturedOutTarget& cap,
                                           const Logic4& rhs, std::vector<Logic4>& locals,
                                           uint64_t now, ProcessId driver,
                                           std::optional<std::string_view> rhs_str,
                                           ir::HvlKind rhs_hvl_kind) {
  if (cap.kind == CapturedOutTarget::Kind::kNoop || cap.orig == nullptr) {
    return;
  }
  const ir::IrLvalue& lv = *cap.orig;
  auto make_slice_rhs = [&]() -> Logic4 {
    return (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
               ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
               : rhs;
  };
  switch (cap.kind) {
    case CapturedOutTarget::Kind::kNoop:
      return;
    case CapturedOutTarget::Kind::kFallback:
      if (mut_state != nullptr) {
        CommitBlockingLvalue(design, *mut_state, lv, rhs, locals, now, driver, rhs_str,
                             rhs_hvl_kind);
      }
      return;
    case CapturedOutTarget::Kind::kConcat: {
      const Logic4 sized = rhs.Resize(lv.width, false);
      uint32_t cursor = lv.width;
      for (const CapturedOutTarget& part : cap.parts) {
        if (part.orig == nullptr) {
          continue;
        }
        cursor -= part.orig->width;
        const Logic4 slice = ExtractSlice(sized, cursor, part.orig->width, part.orig->is_signed);
        CommitCapturedOutTarget(design, mut_state, state, part, slice, locals, now, driver,
                                std::nullopt, ir::HvlKind::kNone);
      }
      return;
    }
    case CapturedOutTarget::Kind::kSignal: {
      if (mut_state == nullptr) {
        return;
      }
      const auto* target = std::get_if<ir::SignalLval>(&lv.target);
      if (target == nullptr) {
        return;
      }
      const SignalId rs = cap.sig;
      if (rhs_str.has_value() && rs.Index() < design.signals.size() &&
          design.signals[rs.Index()].hvl_kind == ir::HvlKind::kString) {
        if (rs.Index() >= string_signals.size()) {
          string_signals.resize(design.signals.size());
        }
        string_signals[rs.Index()] = std::string(*rhs_str);
        return;
      }
      if (!cap.has_slice) {
        const bool valid_sig = rs.Index() < design.signals.size();
        const ir::HvlKind shk =
            valid_sig ? design.signals[rs.Index()].hvl_kind : ir::HvlKind::kNone;
        const auto s_bounds =
            valid_sig ? FixedArrayBoundsOf(design.signals[rs.Index()]) : std::nullopt;
        const Logic4 val_to_write = CloneContainerIfNeeded(
            shk, rhs_hvl_kind, rhs,
            shk == ir::HvlKind::kQueue ? design.signals[rs.Index()].queue_capacity : 0u, s_bounds);
        if (target->clocking != nullptr) {
          EnqueueClockingSignalWrite(design, mut_state, rs, *target->clocking, val_to_write,
                                     std::nullopt, 0u, now, driver, 0u, /*is_nba=*/false);
        } else {
          CommitSignalWrite(design, *mut_state, rs, val_to_write, driver);
        }
        return;
      }
      const auto cur = mut_state->ReadDriven(rs);
      if (!cur.has_value()) {
        return;
      }
      const ResolvedBitSlice& r = cap.slice;
      if (r.unknown) {
        if (IsXPropEnabled(driver)) {
          const auto tw = static_cast<int64_t>(cur->Width());
          ApplyXPropUnknownSliceWrite(
              design, *mut_state, rs, r.unknown_idx, make_slice_rhs(), r.width, false, driver,
              static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
              static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
        }
        return;
      }
      const Logic4 slice_rhs = make_slice_rhs();
      const auto cl =
          ClipSliceWrite(r.lsb, r.width, r.clip_lo,
                         std::min<int64_t>(r.clip_hi, static_cast<int64_t>(cur->Width())));
      if (!cl.has_value()) {
        return;
      }
      if (xprop_overlay_ != nullptr || target->clocking != nullptr) {
        const Logic4 clipped_rhs = (cl->src_bit_offset > 0u || cl->write_width < r.width)
                                       ? ExtractSlice(slice_rhs.Resize(r.width, false),
                                                      cl->src_bit_offset, cl->write_width, false)
                                       : slice_rhs;
        if (xprop_overlay_ != nullptr) {
          RecordXPropOverlaySigWrite(design, *mut_state, rs, clipped_rhs,
                                     static_cast<int64_t>(cl->dst_bit_offset), cl->write_width,
                                     false);
        } else {
          EnqueueClockingSignalWrite(design, mut_state, rs, *target->clocking, clipped_rhs,
                                     static_cast<int64_t>(cl->dst_bit_offset), cl->write_width, now,
                                     driver, 0u, /*is_nba=*/false);
        }
        return;
      }
      const Logic4 updated = ApplySliceWrite(*cur, slice_rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
      CommitSignalWrite(design, *mut_state, rs, updated, driver);
      return;
    }
    case CapturedOutTarget::Kind::kArray:
    case CapturedOutTarget::Kind::kFixedArrayRefElem: {
      if (mut_state == nullptr) {
        return;
      }
      if (!cap.has_slice) {
        CommitArrayWrite(*mut_state, cap.arr, cap.linear_idx, rhs);
        return;
      }
      const ResolvedBitSlice& r = cap.slice;
      if (r.unknown) {
        return;
      }
      const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
      if (!cl.has_value()) {
        return;
      }
      Logic4 write_rhs = make_slice_rhs();
      if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
        write_rhs = ExtractSlice(write_rhs.Resize(r.width, false), cl->src_bit_offset,
                                 cl->write_width, false);
      }
      CommitArrayWrite(*mut_state, cap.arr, cap.linear_idx, write_rhs,
                       static_cast<int64_t>(cl->dst_bit_offset), cl->write_width);
      return;
    }
    case CapturedOutTarget::Kind::kLocal: {
      const auto* target = std::get_if<ir::LocalLval>(&lv.target);
      if (target == nullptr) {
        return;
      }
      if (active_ref_bindings_ != nullptr && cap.slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[cap.slot].has_value()) {
        if (mut_state == nullptr) {
          return;
        }
        if (!cap.has_slice) {
          WriteRefBinding(design, *mut_state, *(*active_ref_bindings_)[cap.slot], std::nullopt, rhs,
                          rhs_str, locals, now, driver, rhs_hvl_kind);
          return;
        }
        const ResolvedBitSlice& r = cap.slice;
        if (r.unknown) {
          return;
        }
        const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
        if (!cl.has_value()) {
          return;
        }
        Logic4 write_rhs = make_slice_rhs();
        if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
          write_rhs = ExtractSlice(write_rhs.Resize(r.width, false), cl->src_bit_offset,
                                   cl->write_width, false);
        }
        ir::OptionalBox<ir::BitSliceTarget> const_slice(
            ir::BitSliceTarget{.lsb = cl->dst_bit_offset, .width = cl->write_width});
        WriteRefBinding(design, *mut_state, *(*active_ref_bindings_)[cap.slot], const_slice,
                        write_rhs, std::nullopt, locals, now, driver, ir::HvlKind::kNone);
        return;
      }
      if (cap.slot >= locals.size()) {
        return;
      }
      if (!cap.has_slice) {
        if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
          const uint64_t sid = InternLocalString(*rhs_str);
          WriteLocalLval(*target, Logic4::FromU64(64, sid, false), locals, design, state, now, 0);
        } else {
          ir::HvlKind lhk = lv.hvl_kind;
          const bool has_meta =
              current_local_metas_ != nullptr && cap.slot < current_local_metas_->size();
          if (lhk == ir::HvlKind::kNone && has_meta) {
            lhk = (*current_local_metas_)[cap.slot].hvl_kind;
          }
          const auto capacity = has_meta ? (*current_local_metas_)[cap.slot].queue_capacity : 0u;
          const auto l_bounds =
              has_meta ? FixedArrayBoundsOf((*current_local_metas_)[cap.slot]) : std::nullopt;
          WriteLocalLval(*target,
                         CloneContainerIfNeeded(lhk, rhs_hvl_kind, rhs, capacity, l_bounds), locals,
                         design, state, now, 0);
        }
        return;
      }
      const ResolvedBitSlice& r = cap.slice;
      const Logic4 cur = ReadLocalSlot(cap.slot, locals);
      if (r.unknown) {
        if (IsXPropEnabled(current_proc_)) {
          const auto tw = static_cast<int64_t>(cur.Width());
          ApplyXPropUnknownLocalSliceWrite(
              *target, r.unknown_idx, rhs, r.width, locals,
              static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
              static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
        }
        return;
      }
      const auto cl =
          ClipSliceWrite(r.lsb, r.width, r.clip_lo,
                         std::min<int64_t>(r.clip_hi, static_cast<int64_t>(cur.Width())));
      if (!cl.has_value()) {
        return;
      }
      Logic4 updated = ApplySliceWrite(cur, make_slice_rhs(), r.lsb, r.width, r.clip_lo, r.clip_hi);
      if (!target->four_state) {
        if (!updated.IsKnown()) {
          WarnTwoStateXLoss(design, "local variable", std::nullopt, std::nullopt, updated, now);
        }
        updated = updated.ToTwoState();
      }
      if (xprop_overlay_ != nullptr) {
        locals[cap.slot] = std::move(updated);
        RecordXPropOverlayLocalWrite(cap.slot, target->width,
                                     static_cast<int64_t>(cl->dst_bit_offset), cl->write_width);
        return;
      }
      Logic4& dst = MutLocalSlot(cap.slot, locals);
      dst = updated;
      if (&dst != &locals[cap.slot]) {
        locals[cap.slot] = std::move(updated);
      }
      return;
    }
    case CapturedOutTarget::Kind::kStringChar: {
      const auto* target = ir::GetBoxedIf<ir::HvlIndexLval>(lv.target);
      if (target == nullptr) {
        return;
      }
      const unsigned char ch = (rhs_str.has_value() && !rhs_str->empty())
                                   ? static_cast<unsigned char>((*rhs_str)[0])
                                   : static_cast<unsigned char>(rhs.ToU64().value_or(0) & 0xFFu);
      if (ch == 0u || cap.int_key < 0) {
        return;
      }
      const auto pos = static_cast<size_t>(cap.int_key);
      if (target->local_slot.has_value()) {
        const uint32_t slot = *target->local_slot;
        if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
            (*active_ref_bindings_)[slot].has_value()) {
          if (mut_state == nullptr) {
            return;
          }
          const EvalVal cur_v =
              ReadRefBinding(design, state, *(*active_ref_bindings_)[slot], now, 0);
          std::string s = cur_v.str;
          if (pos < s.size()) {
            s[pos] = static_cast<char>(ch);
            WriteRefBinding(design, *mut_state, *(*active_ref_bindings_)[slot], std::nullopt,
                            Logic4::Zero(1), s, locals, now, driver);
          }
        } else if (slot < locals.size()) {
          std::string s = LookupLocalString(ReadLocalSlot(slot, locals).ToU64().value_or(0));
          if (pos < s.size()) {
            s[pos] = static_cast<char>(ch);
            Logic4 nv = Logic4::FromU64(64, InternLocalString(s), false);
            Logic4& dst = MutLocalSlot(slot, locals);
            dst = nv;
            if (&dst != &locals[slot]) {
              locals[slot] = std::move(nv);
            }
          }
        }
      } else if (target->handle_sig.IsValid()) {
        if (mut_state == nullptr)
          return;
        if (target->handle_sig.Index() < string_signals.size() &&
            pos < string_signals[target->handle_sig.Index()].size())
          string_signals[target->handle_sig.Index()][pos] = static_cast<char>(ch);
      } else if (target->handle_expr != nullptr) {
        if (mut_state == nullptr)
          return;
        if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&target->handle_expr->node); of) {
          if (auto* obj = hvl_heap.GetObject(ObjectId(cap.handle)); obj) {
            const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
            if (const auto fit = cdef.field_index.find(of->field_name);
                fit != cdef.field_index.end() && pos < obj->fields[fit->second].str.size())
              obj->fields[fit->second].str[pos] = static_cast<char>(ch);
          }
        }
      }
      return;
    }
    case CapturedOutTarget::Kind::kHvlContainerElem: {
      if (mut_state == nullptr) {
        return;
      }
      if (cap.has_slice && cap.slice.unknown) {
        return;
      }
      const Logic4 slice_rhs = make_slice_rhs();
      HvlValue hv = (rhs_str.has_value() && !cap.has_slice)
                        ? HvlValue::FromString(std::string(*rhs_str))
                        : HvlValue::FromLogic(rhs);
      if (cap.hvl_kind == ir::HvlKind::kQueue) {
        if (auto* q = hvl_heap.GetQueue(cap.handle); q != nullptr) {
          if (!cap.key_valid || cap.u64_pos > q->elems.size()) {
            EmitStdout("Warning: invalid queue write index\n");
          } else if (cap.u64_pos < q->elems.size()) {
            if (cap.has_slice) {
              const Logic4 cur = q->elems[cap.u64_pos].bits.Resize(q->elem_width, q->elem_signed);
              q->elems[cap.u64_pos] = HvlValue::FromLogic(
                  ApplySliceWrite(cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
                                  cap.slice.clip_hi));
              return;
            }
            if (!hv.is_string) {
              hv.bits = ResizeForAssign(rhs, q->elem_width, q->elem_signed);
            }
            const auto old_size = HvlHeap::EstimateValueBytes(q->elems[cap.u64_pos]);
            const auto new_size = HvlHeap::EstimateValueBytes(hv);
            if (new_size > old_size && !CheckHeapBudget(new_size - old_size)) {
              return;
            }
            if (old_size > new_size) {
              hvl_heap.ReleaseBytes(old_size - new_size);
            }
            q->elems[cap.u64_pos] = std::move(hv);
          } else if (q->max_bound && cap.u64_pos >= q->max_bound) {
            EmitStdout(
                "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
          } else if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
            if (!hv.is_string) {
              hv.bits = ResizeForAssign(rhs, q->elem_width, q->elem_signed);
            }
            q->elems.push_back(std::move(hv));
          }
        }
      } else if (cap.hvl_kind == ir::HvlKind::kDynArray ||
                 cap.hvl_kind == ir::HvlKind::kFixedArrayRef) {
        if (auto* da = hvl_heap.GetDynArray(cap.handle); da != nullptr && cap.key_valid) {
          if (const auto pos = da->ResolveIndex(cap.int_key); pos.has_value()) {
            if (cap.has_slice) {
              const Logic4 cur = da->elems[*pos].bits.Resize(da->elem_width, da->elem_signed);
              da->elems[*pos] = HvlValue::FromLogic(
                  ApplySliceWrite(cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
                                  cap.slice.clip_hi));
            } else {
              da->elems[*pos] = std::move(hv);
            }
          }
        }
      } else if (cap.hvl_kind == ir::HvlKind::kAssocArray) {
        if (auto* aa = hvl_heap.GetAssocArray(cap.handle); aa != nullptr && cap.key_valid) {
          auto write_aa = [&](auto& map, const auto& key, size_t extra_bytes) {
            const auto it = map.find(key);
            if (cap.has_slice) {
              const Logic4 cur = (it != map.end())
                                     ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                     : Logic4::Zero(aa->elem_width, aa->elem_signed);
              hv = HvlValue::FromLogic(ApplySliceWrite(cur, slice_rhs, cap.slice.lsb,
                                                       cap.slice.width, cap.slice.clip_lo,
                                                       cap.slice.clip_hi));
            }
            if (it == map.end() && !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + extra_bytes))
              return;
            map.insert_or_assign(key, std::move(hv));
          };
          if (aa->key_is_string)
            write_aa(aa->str_map, cap.str_key, cap.str_key.size() + 64u);
          else
            write_aa(aa->int_map, cap.int_key, 64u);
        }
      }
      return;
    }
    case CapturedOutTarget::Kind::kObjField: {
      if (mut_state == nullptr) {
        return;
      }
      const auto* target = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
      if (target == nullptr) {
        return;
      }
      if (std::holds_alternative<ir::ScopeHandleIrExpr>(target->obj_expr->node) ||
          cap.hvl_kind == ir::HvlKind::kVirtualInterface) {
        if (cap.handle > 0u && (cap.handle - 1u) < design.scopes.size()) {
          if (const SignalId sid = LookupScopeSignal(ScopeId(cap.handle - 1u), target->field_name);
              sid.IsValid()) {
            if (cap.has_slice) {
              if (cap.slice.unknown) {
                return;
              }
              if (const auto cur = mut_state->ReadDriven(sid); cur.has_value()) {
                CommitSignalWrite(
                    design, *mut_state, sid,
                    ApplySliceWrite(*cur, make_slice_rhs(), cap.slice.lsb, cap.slice.width,
                                    cap.slice.clip_lo, cap.slice.clip_hi),
                    driver);
              }
            } else {
              const ir::SimSignal& ssig = design.signals[sid.Index()];
              if (rhs_str.has_value() && ssig.hvl_kind == ir::HvlKind::kString) {
                if (sid.Index() >= string_signals.size()) {
                  string_signals.resize(sid.Index() + 1u);
                }
                string_signals[sid.Index()] = std::string(*rhs_str);
              } else {
                const Logic4 val =
                    CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs, ssig.queue_capacity,
                                           FixedArrayBoundsOf(ssig));
                CommitSignalWrite(design, *mut_state, sid, val, driver);
              }
            }
          }
        }
      } else if (auto* obj = hvl_heap.GetObject(ObjectId(cap.handle)); obj != nullptr) {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto fit = cdef.field_index.find(target->field_name);
            fit != cdef.field_index.end()) {
          const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
          const ir::HvlKind fhk = (fm.hvl_kind == ir::HvlKind::kNone && fm.is_array)
                                      ? ir::HvlKind::kDynArray
                                      : fm.hvl_kind;
          if (cap.has_slice) {
            if (cap.slice.unknown) {
              return;
            }
            const Logic4 cur = obj->fields[fit->second].bits.Resize(fm.width, fm.is_signed);
            Logic4 updated = ApplySliceWrite(cur, make_slice_rhs(), cap.slice.lsb, cap.slice.width,
                                             cap.slice.clip_lo, cap.slice.clip_hi);
            if (!fm.four_state) {
              updated = updated.ToTwoState();
            }
            obj->fields[fit->second] = HvlValue::FromLogic(updated);
          } else {
            const Logic4 fval =
                rhs_str.has_value()
                    ? rhs
                    : (fhk == ir::HvlKind::kNone
                           ? (fm.four_state ? rhs.Resize(fm.width, fm.is_signed)
                                            : rhs.Resize(fm.width, fm.is_signed).ToTwoState())
                           : CloneContainerIfNeeded(fhk, rhs_hvl_kind, rhs, fm.queue_capacity,
                                                    FixedArrayBoundsOf(fm)));
            if (auto* obj2 = hvl_heap.GetObject(ObjectId(cap.handle)); obj2 != nullptr) {
              obj2->fields[fit->second] = rhs_str.has_value()
                                              ? HvlValue::FromString(std::string(*rhs_str))
                                              : HvlValue::FromLogic(fval);
            }
          }
        } else if (const auto sfit = cdef.static_fields.find(target->field_name);
                   sfit != cdef.static_fields.end()) {
          const SignalId ssid = sfit->second;
          if (rhs_str.has_value() &&
              design.signals[ssid.Index()].hvl_kind == ir::HvlKind::kString) {
            if (ssid.Index() >= string_signals.size()) {
              string_signals.resize(ssid.Index() + 1u);
            }
            string_signals[ssid.Index()] = std::string(*rhs_str);
          } else {
            const ir::SimSignal& ssig = design.signals[ssid.Index()];
            CommitSignalWrite(design, *mut_state, ssid,
                              CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs,
                                                     ssig.queue_capacity, FixedArrayBoundsOf(ssig)),
                              driver);
          }
        }
      } else if (cap.handle == 0u && cap.hvl_kind == ir::HvlKind::kClassObject) {
        ReportNullHandleDeref("writing member", target->field_name, target->obj_expr->loc);
      }
      return;
    }
  }
}

void Kernel::Impl::CommitCapturedOutArgs(const ir::SimDesign& design, StateBuffer* mut_state,
                                         const StateBuffer& state, const ir::SimSubprogram& sub,
                                         const std::vector<std::optional<CapturedOutTarget>>& caps,
                                         const std::vector<Logic4>& callee_locals,
                                         std::vector<Logic4>& caller_locals, uint64_t now,
                                         ProcessId driver) {
  for (size_t i = 0; i < sub.args.size() && i < caps.size(); ++i) {
    if ((sub.args[i].dir != ir::ArgDir::kOutput && sub.args[i].dir != ir::ArgDir::kInout) ||
        !caps[i].has_value())
      continue;
    const uint32_t slot = sub.args[i].local_slot;
    if (slot >= callee_locals.size())
      continue;
    const ir::HvlKind slot_hk =
        (slot < sub.locals.size()) ? sub.locals[slot].hvl_kind : ir::HvlKind::kNone;
    std::optional<std::string> str_opt;
    if (slot_hk == ir::HvlKind::kString)
      str_opt = LookupLocalString(callee_locals[slot].ToU64().value_or(0));
    CommitCapturedOutTarget(
        design, mut_state, state, *caps[i], callee_locals[slot], caller_locals, now, driver,
        str_opt.has_value() ? std::optional<std::string_view>(*str_opt) : std::nullopt, slot_hk);
  }
}

}  // namespace svpp::sim
