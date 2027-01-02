// =============================================================================
// kernel_state_lval.cpp — Blocking & Non-Blocking Lvalue Assignment Execution
// =============================================================================

/// @file kernel_state_lval.cpp
/// @brief Implements IEEE 1800-2023 blocking (`CommitBlockingLvalue`) and
///        non-blocking (`ScheduleNbaLvalue`) lvalue commit dispatch across
///        signals, slices, unpacked arrays, locals, concatenations, HVL
///        containers, object/VIF fields, and streaming targets.

#include <limits>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {
template <typename Fn>
void VisitLvalTarget(const ir::IrLvalue& lv, Fn&& fn) {
  std::visit(
      [&](const auto& raw) {
        if constexpr (requires { *raw; }) {
          if (raw != nullptr)
            fn(*raw);
        } else {
          fn(raw);
        }
      },
      lv.target);
}
template <typename ImplT>
bool EnsureOrPromoteSliceContainer(ImplT& impl, const ir::SimDesign& d, StateBuffer& st,
                                   const ir::IrLvalue& lv, const ir::HvlIndexLval& tgt, uint32_t& h,
                                   bool kv_str, std::optional<int64_t> sl_lsb,
                                   std::optional<std::string_view> rhs_str, ir::HvlKind rhs_hk,
                                   std::vector<Logic4>& locs, uint64_t now, ProcessId drv) {
  auto is_c = [](ir::HvlKind k) {
    return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray || k == ir::HvlKind::kAssocArray;
  };
  const bool slc =
      tgt.handle_expr && (std::holds_alternative<ir::SliceIrExpr>(tgt.handle_expr->node) ||
                          std::holds_alternative<ir::TernaryIrExpr>(tgt.handle_expr->node));
  if ((h && !slc) || !tgt.handle_expr ||
      (tgt.kind != ir::HvlKind::kAssocArray && tgt.kind != ir::HvlKind::kQueue))
    return true;
  const bool has_sl = tgt.slice.has_value();
  const ir::HvlKind eff =
      (lv.hvl_kind != ir::HvlKind::kNone) ? lv.hvl_kind : (!has_sl ? rhs_hk : ir::HvlKind::kNone);
  const bool estr = !has_sl && (eff == ir::HvlKind::kString || rhs_str.has_value());
  const bool eh = !has_sl && detail::IsGcTracedHvlKind(eff) && !estr;
  const ir::HvlKind ek = (!has_sl && is_c(eff)) ? eff : ir::HvlKind::kNone;
  const bool is_h = eh || (!has_sl && eff != ir::HvlKind::kNone);
  const uint32_t ew =
      is_h ? 64u
           : (has_sl && sl_lsb && *sl_lsb >= 0
                  ? std::max<uint32_t>(lv.width, static_cast<uint32_t>(*sl_lsb) + tgt.slice->width)
                  : (lv.width ? lv.width : 32u));
  if (!h) {
    const bool e4s =
        lv.four_state || detail::ResolveSliceExprFourState(tgt.handle_expr.get()).value_or(false);
    const uint32_t nh = (tgt.kind == ir::HvlKind::kAssocArray)
                            ? impl.hvl_heap.AllocAssocArray(ew, !is_h && lv.is_signed, kv_str, eh,
                                                            false, {}, estr, 0u, ek, {}, 0u, true,
                                                            e4s)
                            : impl.hvl_heap.AllocQueue(ew, !is_h && lv.is_signed, estr, 0u, eh, {},
                                                       0u, ek, {}, e4s);
    if (!nh) return impl.ReportHeapLimitIfExceeded(), false;
    if (!impl.TryWriteBackSliceHandle(d, st, *tgt.handle_expr, nh, locs, now, drv)) return true;
    h = nh;
  }
  auto promote = [&](auto* slot) {
    if (!slot) return;
    if (eh) {
      if (!slot->elem_is_handle && slot->elem_width < 64u)
        slot->elem_width = 64u, slot->elem_signed = false;
      slot->elem_is_handle = true;
      if (slot->elem_kind == ir::HvlKind::kNone && ek != ir::HvlKind::kNone)
        slot->elem_kind = ek;
    }
    auto add_off = [&](uint32_t o, ir::HvlKind k) {
      if (std::ranges::find(slot->elem_handle_offsets, o) != slot->elem_handle_offsets.end())
        return;
      slot->elem_handle_offsets.push_back(o);
      if (!slot->elem_handle_kinds.empty() || k != ir::HvlKind::kNone)
        slot->elem_handle_kinds.resize(slot->elem_handle_offsets.size() - 1u, ir::HvlKind::kNone),
            slot->elem_handle_kinds.push_back(k);
    };
    if (has_sl && sl_lsb && *sl_lsb >= 0 && tgt.slice->width == 64u) {
      const ir::HvlKind sk = (lv.hvl_kind != ir::HvlKind::kNone) ? lv.hvl_kind : rhs_hk;
      if (detail::IsGcTracedHvlKind(sk) || rhs_str.has_value())
        add_off(static_cast<uint32_t>(*sl_lsb), is_c(sk) ? sk : ir::HvlKind::kNone);
      if (ew > slot->elem_width)
        slot->elem_width = ew;
    } else if (!has_sl && !eh && !estr && eff == ir::HvlKind::kNone &&
               slot->elem_handle_offsets.empty() && !slot->elem_is_handle) {
      if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&tgt.handle_expr->node))
        if (const auto m = impl.ResolveLazyInnerMeta(d, *rd); m.valid && m.elem_handle_offsets)
          for (uint32_t o : *m.elem_handle_offsets)
            add_off(o, ir::HvlKind::kNone);
      if (slot->elem_handle_offsets.empty()) {
        bool plain = false, ok = true;
        std::vector<uint32_t> uo;
        std::vector<ir::HvlKind> uk;
        auto scan = [&](const auto& m) {
          if (m.hvl_kind != ir::HvlKind::kNone || m.width != ew)
            return;
          if (m.embedded_handle_offsets.empty()) {
            plain = true;
            return;
          }
          for (uint32_t o : m.embedded_handle_offsets)
            add_off(o, ir::HvlKind::kNone);
          if (!m.embedded_handle_kinds.empty() &&
              (uo.empty() || (uo == m.embedded_handle_offsets && uk == m.embedded_handle_kinds)))
            uo = m.embedded_handle_offsets, uk = m.embedded_handle_kinds;
          else
            ok = false;
        };
        for (const auto& s : d.signals) scan(s);
        for (const auto& a : d.arrays)
          if (a.hvl_elem_kind == ir::HvlKind::kNone && a.elem_width == ew) {
            if (a.embedded_handle_offsets.empty()) plain = true;
            else {
              ok = false;
              for (uint32_t o : a.embedded_handle_offsets) add_off(o, ir::HvlKind::kNone);
            }
          }
        for (const auto& p : d.processes) for (const auto& m : d.ProcessLocals(p)) scan(m);
        for (const auto& sp : d.subprograms) for (const auto& m : sp.locals) scan(m);
        for (const auto& cd : d.classes) for (const auto& f : cd.fields) if (!f.is_array) scan(f);
        std::ranges::sort(slot->elem_handle_offsets);
        if (!plain && ok && !uk.empty() && uo == slot->elem_handle_offsets)
          slot->elem_handle_kinds = std::move(uk);
      }
    }
  };
  if (tgt.kind == ir::HvlKind::kAssocArray) {
    promote(impl.hvl_heap.GetAssocArray(h));
  } else if (auto* q = impl.hvl_heap.GetQueue(h)) {
    promote(q);
    if (q->IsPacked() && q->ExpectedPackedKind() != q->GetPackedKind()) {
      const uint64_t old_b = q->ElemBytes();
      q->InitPackedStorage();
      if (!impl.hvl_heap.AdjustSlotBytes(old_b, q->ElemBytes()))
        return impl.ReportHeapLimitIfExceeded(), false;
    }
  }
  return true;
}

template <typename ImplT>
void DispatchXPropUnknownArrayWrite(ImplT& impl, const ir::SimDesign& design, StateBuffer& state,
                                    const ir::ArrayLval& target, const ir::SimArray& arr,
                                    Logic4 write_val, const std::vector<Logic4>& locals,
                                    uint64_t now, bool is_nba, ProcessId driver) {
  std::optional<int64_t> slice_lsb;
  uint32_t slice_w = 0, clip_lo = 0u, clip_hi = arr.elem_width;
  std::optional<Logic4> unk_slice;
  int64_t slice_base = 0;
  if (target.slice.has_value()) {
    const ResolvedBitSlice r = ResolveBitSliceChain(
        *target.slice, arr.elem_width,
        [&](const ir::IrExpr& e) { return impl.EvalExpr(design, state, e, locals, now, 0).logic; });
    const auto ew = static_cast<int64_t>(arr.elem_width);
    clip_lo = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, ew));
    clip_hi = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, ew));
    if (clip_lo >= clip_hi)
      return;
    if (r.unknown) {
      unk_slice = r.unknown_idx, slice_w = r.width, slice_base = r.lsb;
    } else {
      const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
      if (!cl.has_value())
        return;
      if (cl->src_bit_offset > 0u || cl->write_width < r.width)
        write_val = ExtractSlice(write_val.Resize(r.width, false), cl->src_bit_offset,
                                 cl->write_width, false);
      slice_lsb = static_cast<int64_t>(cl->dst_bit_offset), slice_w = cl->write_width;
    }
  }
  impl.ApplyXPropUnknownArrayWrite(design, state, target, write_val, slice_lsb, slice_w, unk_slice,
                                   locals, now, is_nba, driver, clip_lo, clip_hi, slice_base);
}

}  // namespace

void Kernel::Impl::CommitBlockingLvalue(const ir::SimDesign& design, StateBuffer& state,
                                        const ir::IrLvalue& lv, const Logic4& rhs,
                                        std::vector<Logic4>& locals, uint64_t now, ProcessId driver,
                                        std::optional<std::string_view> rhs_str,
                                        ir::HvlKind rhs_hvl_kind, bool rhs_is_fresh_temp) {
  auto make_slice_rhs = [&]() -> Logic4 {
    if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
      return Logic4::FromU64(64, InternLocalString(*rhs_str), false);
    return CloneContainerIfNeeded(lv.hvl_kind, rhs_hvl_kind, rhs);
  };
  VisitLvalTarget(lv, [&](const auto& target) {
    using T = std::decay_t<decltype(target)>;
    if constexpr (std::is_same_v<T, ir::SignalLval>) {
      const SignalId rs = ResolveActiveSignal(target.signal);
      if (rhs_str.has_value() && rs.Index() < design.signals.size() &&
          design.signals[rs.Index()].hvl_kind == ir::HvlKind::kString) {
        if (rs.Index() >= string_signals.size()) string_signals.resize(design.signals.size());
        string_signals[rs.Index()] = std::string(*rhs_str);
        return;
      }
      if (!target.slice.has_value()) {
        const ir::SimSignal* ssig =
            (rs.Index() < design.signals.size()) ? &design.signals[rs.Index()] : nullptr;
        const ir::HvlKind shk = (ssig != nullptr) ? ssig->hvl_kind : ir::HvlKind::kNone;
        const auto s_bounds = (ssig != nullptr) ? FixedArrayBoundsOf(*ssig) : std::nullopt;
        const std::optional<bool> s_four_state =
            (ssig != nullptr) ? std::optional<bool>(ssig->hvl_elem_four_state) : std::nullopt;
        Logic4 val_to_write = CloneContainerIfNeeded(
            shk, rhs_hvl_kind, rhs, shk == ir::HvlKind::kQueue ? ssig->queue_capacity : 0u,
            s_bounds, 0u, s_four_state, SignalUnpackedDims(design, rs), rhs_is_fresh_temp);
        if (ssig != nullptr && shk == ir::HvlKind::kNone && !ssig->embedded_handle_kinds.empty())
          val_to_write = CloneEmbeddedStructContainers(val_to_write, ssig->embedded_handle_offsets,
                                                       ssig->embedded_handle_kinds);
        if (target.clocking != nullptr)
          EnqueueClockingSignalWrite(design, &state, rs, *target.clocking, val_to_write,
                                     std::nullopt, 0u, now, driver, 0u, /*is_nba=*/false);
        else
          CommitSignalWrite(design, state, rs, val_to_write, driver);
      } else {
        const auto cur = state.ReadDriven(rs);
        if (!cur.has_value()) return;
        const ResolvedBitSlice r = ResolveBitSliceChain(
            *target.slice, cur->Width(),
            [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
        if (r.unknown) {
          if (IsXPropEnabled(driver)) {
            const auto tw = static_cast<int64_t>(cur->Width());
            ApplyXPropUnknownSliceWrite(
                design, state, rs, r.unknown_idx, make_slice_rhs(), r.width, false, driver,
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
          }
          return;
        }
        const Logic4 slice_rhs = make_slice_rhs();
        const auto cl = ClipSliceWrite(
            r.lsb, r.width, r.clip_lo,
            std::min<int64_t>(r.clip_hi, static_cast<int64_t>(cur->Width())));
        if (!cl.has_value()) return;
        if (xprop_overlay_ != nullptr || target.clocking != nullptr) {
          const Logic4 clipped_rhs = (cl->src_bit_offset > 0u || cl->write_width < r.width)
                                         ? ExtractSlice(slice_rhs.Resize(r.width, false),
                                                        cl->src_bit_offset, cl->write_width, false)
                                         : slice_rhs;
          if (xprop_overlay_ != nullptr)
            RecordXPropOverlaySigWrite(design, state, rs, clipped_rhs,
                                       static_cast<int64_t>(cl->dst_bit_offset), cl->write_width,
                                       false);
          else
            EnqueueClockingSignalWrite(design, &state, rs, *target.clocking, clipped_rhs,
                                       static_cast<int64_t>(cl->dst_bit_offset), cl->write_width,
                                       now, driver, 0u, /*is_nba=*/false);
          return;
        }
        CommitSignalWrite(design, state, rs,
                          ApplySliceWrite(*cur, slice_rhs, r.lsb, r.width, r.clip_lo, r.clip_hi),
                          driver);
      }
    } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
      const ArrayId ra = ResolveActiveArray(target.array);
      const ir::SimArray& arr = design.arrays[ra.Index()];
      if (!target.slice.has_value() && target.indices.size() < arr.dims.size())
        return (void)WriteContainerToSimArray(design, state, ra, target.indices, rhs, rhs_hvl_kind,
                                              locals, now, 0u);
      const auto lin = EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
      if (!lin.has_value()) {
        if (IsXPropEnabled(driver))
          DispatchXPropUnknownArrayWrite(*this, design, state, target, arr, make_slice_rhs(),
                                         locals, now, false, driver);
        return;  // IEEE 1800 §7.4.6: OOB / X-index array writes are ignored!
      }
      if (!target.slice.has_value()) {
        CommitArrayWrite(state, ra, *lin, rhs);
      } else {
        const ResolvedBitSlice r = ResolveBitSliceChain(
            *target.slice, arr.elem_width,
            [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
        if (r.unknown) {
          if (IsXPropEnabled(driver)) {
            const auto ew = static_cast<int64_t>(arr.elem_width);
            ApplyXPropUnknownArrayWrite(
                design, state, target, make_slice_rhs(), std::nullopt, r.width, r.unknown_idx,
                locals, now, false, driver,
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, ew)),
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, ew)), r.lsb);
          }
          return;
        }
        const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
        if (!cl.has_value()) return;
        Logic4 write_rhs = make_slice_rhs();
        if (cl->src_bit_offset > 0u || cl->write_width < r.width)
          write_rhs = ExtractSlice(write_rhs.Resize(r.width, false), cl->src_bit_offset,
                                   cl->write_width, false);
        CommitArrayWrite(state, ra, *lin, write_rhs, static_cast<int64_t>(cl->dst_bit_offset),
                         cl->write_width);
      }
    } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
      if (active_ref_bindings_ != nullptr && target.slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[target.slot].has_value()) {
        WriteRefBinding(design, state, *(*active_ref_bindings_)[target.slot], target.slice, rhs,
                        rhs_str, locals, now, driver, rhs_hvl_kind);
        return;
      }
      if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
        const uint64_t sid = InternLocalString(*rhs_str);
        WriteLocalLval(target, Logic4::FromU64(64, sid, false), locals, design, state, now, 0);
      } else {
        const ir::LocalSlotMeta* lm =
            (current_local_metas_ != nullptr && target.slot < current_local_metas_->size())
                ? &(*current_local_metas_)[target.slot]
                : nullptr;
        const ir::HvlKind lhk =
            (lv.hvl_kind != ir::HvlKind::kNone || lm == nullptr) ? lv.hvl_kind : lm->hvl_kind;
        const auto capacity = (lm != nullptr) ? lm->queue_capacity : 0u;
        const auto l_bounds = (lm != nullptr) ? FixedArrayBoundsOf(*lm) : std::nullopt;
        const std::optional<bool> l_four_state =
            (lm != nullptr) ? std::optional<bool>(lm->hvl_elem_four_state) : std::nullopt;
        const std::span<const ir::ClassFieldDim> l_dims =
            lm ? std::span<const ir::ClassFieldDim>(lm->unpacked_dims) : std::span<const ir::ClassFieldDim>{};
        Logic4 lval = target.slice.has_value()
                          ? CloneContainerIfNeeded(lv.hvl_kind, rhs_hvl_kind, rhs)
                          : CloneContainerIfNeeded(lhk, rhs_hvl_kind, rhs, capacity, l_bounds, 0u,
                                                   l_four_state, l_dims, rhs_is_fresh_temp);
        if (!target.slice.has_value() && lhk == ir::HvlKind::kNone && lm != nullptr &&
            !lm->embedded_handle_kinds.empty()) {
          lval = CloneEmbeddedStructContainers(lval, lm->embedded_handle_offsets,
                                               lm->embedded_handle_kinds);
        }
        WriteLocalLval(target, lval, locals, design, state, now, 0);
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
      if ((target.local_slot.has_value() && IsConstRefSlot(*target.local_slot)) ||
          IsConstRefExpr(target.handle_expr.get())) {
        return;
      }
      if (CommitOrScheduleVifArrayIndexWrite(design, &state, state, target, rhs, locals, now,
                                             driver, /*is_nba=*/false, 0u, rhs_hvl_kind)) {
        return;
      }
      if (target.kind == ir::HvlKind::kFixedArrayRef && target.local_slot.has_value() &&
          active_ref_bindings_ != nullptr && *target.local_slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[*target.local_slot].has_value() &&
          (*active_ref_bindings_)[*target.local_slot]->fixed_array.IsValid()) {
        const ArrayId aid = (*active_ref_bindings_)[*target.local_slot]->fixed_array;
        const ir::SimArray& arr = design.arrays[aid.Index()];
        const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
        if (kv.logic.IsKnown()) {
          const auto idx_i64 =
              static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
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
        const unsigned char ch = (rhs_str.has_value() && !rhs_str->empty())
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
            std::string s = LookupLocalString(ReadLocalSlot(slot, locals).ToU64().value_or(0));
            if (pos < s.size()) {
              s[pos] = static_cast<char>(ch);
              SetLocalSlotAndNotify(slot, locals, Logic4::FromU64(64, InternLocalString(s), false));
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
            const ir::HvlKind bk = ResolveReceiverHvlKind(design, base, *of->obj_expr);
            const auto oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
            if (detail::CanBeClassObjectKind(bk) && !base.is_string && !base.is_real) {
              if (auto* obj = hvl_heap.GetObject(ObjectId(oh)); obj != nullptr) {
                const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
                if (const auto fit = cdef.field_index.find(of->field_name);
                    fit != cdef.field_index.end() && pos < obj->fields[fit->second].str.size()) {
                  obj->fields[fit->second].str[pos] = static_cast<char>(ch);
                  NotifyObjFieldChanged(oh, static_cast<uint32_t>(fit->second));
                }
              }
            }
          }
        }
        return;
      }
      uint32_t h = 0u;
      std::optional<EvalVal> pre_kv;
      if (target.handle_expr != nullptr) {
        if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&target.handle_expr->node);
            rd != nullptr &&
            (rd->elem_kind == ir::HvlKind::kQueue || rd->elem_kind == ir::HvlKind::kAssocArray ||
             rd->elem_kind == ir::HvlKind::kDynArray)) {
          bool assoc_key_str = false;
          if (rd->elem_kind == ir::HvlKind::kAssocArray) {
            pre_kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
            if (!pre_kv->is_string && !pre_kv->logic.IsKnown()) {
              return;
            }
            assoc_key_str = pre_kv->is_string;
          }
          const bool force_eh =
              detail::IsContainerHvlKind(lv.hvl_kind) && lv.hvl_kind != ir::HvlKind::kString;
          const EvalVal hv =
              EvalHvlIndexRead(design, state, *rd, locals, now, 0, true, assoc_key_str, force_eh);
          h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
        } else {
          const EvalVal hv = EvalExpr(design, state, *target.handle_expr, locals, now, 0);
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
        const EvalVal hv =
            ReadRefBinding(design, state, *(*active_ref_bindings_)[*target.local_slot], now, 0);
        h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
      } else if (target.local_slot.has_value() && *target.local_slot < locals.size()) {
        h = static_cast<uint32_t>(locals[*target.local_slot].ToU64().value_or(0));
      }
      const EvalVal kv =
          pre_kv.has_value()
              ? std::move(*pre_kv)
              : (target.kind == ir::HvlKind::kQueue
                     ? EvalQueueIndex(design, state, h, *target.key_expr, locals, now, 0)
                     : EvalExpr(design, state, *target.key_expr, locals, now, 0));
      if (h == 0u && (target.kind == ir::HvlKind::kQueue || target.kind == ir::HvlKind::kAssocArray))
        h = EnsureWritableContainerForIndexLval(
            design, state, target, locals, now, driver, kv.is_string,
            target.slice.has_value() || lv.four_state,
            (!target.slice.has_value() && lv.width > 0u) ? lv.width : 32u, lv.is_signed);
      std::optional<int64_t> slice_lsb;
      std::pair<int64_t, int64_t> slice_clip{0, -1};
      Logic4 slice_rhs = rhs;
      if (target.slice.has_value()) {
        const ResolvedBitSlice r = ResolveBitSliceChain(
            *target.slice, std::numeric_limits<uint32_t>::max(),
            [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
        if (r.unknown) return;
        slice_clip = {r.clip_lo, r.clip_hi}, slice_lsb = r.lsb;
        if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
          slice_rhs = Logic4::FromU64(64, InternLocalString(*rhs_str), false);
        }
      }
      if (!EnsureOrPromoteSliceContainer(*this, design, state, lv, target, h, kv.is_string,
                                         slice_lsb, rhs_str, rhs_hvl_kind, locals, now, driver)) {
        return;
      }
      CommitHvlContainerIndexWrite(target.kind, h, kv, rhs, slice_rhs, rhs_str, rhs_hvl_kind,
                                   slice_lsb, target.slice.has_value() ? target.slice->width : 0u,
                                   slice_clip);
    } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
      if (CommitClockingObjFieldWrite(design, state, target, rhs, locals, now, driver,
                                      /*is_nba=*/false, rhs_str, 0u, rhs_hvl_kind)) {
        return;
      }
      const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
      const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
      const ir::HvlKind rkind = ResolveReceiverHvlKind(design, base, *target.obj_expr);
      if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
          rkind == ir::HvlKind::kVirtualInterface) {
        if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
          if (const SignalId sid = LookupScopeSignal(ScopeId(raw_h - 1u), target.field_name);
              sid.IsValid()) {
            if (target.slice.has_value()) {
              std::optional<ClockingSlice> slice;
              Logic4 write_val = rhs;
              if (ResolveClockingSliceWrite(design, state, sid, target.slice, rhs, locals, now,
                                            slice, write_val)) {
                if (target.clocking_skew > 0u) {
                  ScheduleClockingSkewWrite(design, state, sid, std::move(write_val),
                                            target.clocking_skew, now, driver, slice);
                } else if (const auto cur = state.ReadDriven(sid); cur.has_value()) {
                  CommitSignalWrite(design, state, sid,
                                    ApplySliceWrite(*cur, write_val, slice->lsb, slice->width),
                                    driver);
                }
              }
            } else {
              const ir::SimSignal& ssig = design.signals[sid.Index()];
              if (rhs_str.has_value() && ssig.hvl_kind == ir::HvlKind::kString) {
                if (sid.Index() >= string_signals.size()) {
                  string_signals.resize(sid.Index() + 1u);
                }
                string_signals[sid.Index()] = std::string(*rhs_str);
              } else {
                Logic4 val_to_write = CloneContainerIfNeeded(
                    ssig.hvl_kind, rhs_hvl_kind, rhs, ssig.queue_capacity, FixedArrayBoundsOf(ssig),
                    0u, ssig.hvl_elem_four_state, SignalUnpackedDims(design, sid), rhs_is_fresh_temp);
                if (ssig.hvl_kind == ir::HvlKind::kNone && !ssig.embedded_handle_kinds.empty()) {
                  val_to_write = CloneEmbeddedStructContainers(
                      val_to_write, ssig.embedded_handle_offsets, ssig.embedded_handle_kinds);
                }
                if (target.clocking_skew > 0) {
                  ScheduleClockingSkewWrite(design, state, sid, val_to_write, target.clocking_skew,
                                            now, driver);
                } else {
                  CommitSignalWrite(design, state, sid, val_to_write, driver);
                }
              }
            }
          }
        }
      } else if (detail::CanBeClassObjectKind(rkind) && !base.is_string && !base.is_real) {
        if (auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
          const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
          if (const auto fit = cdef.field_index.find(target.field_name);
              fit != cdef.field_index.end()) {
            const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
            const ir::HvlKind fhk = (fm.hvl_kind == ir::HvlKind::kNone && fm.is_array)
                                        ? ir::HvlKind::kDynArray
                                        : fm.hvl_kind;
            if (target.slice.has_value()) {
              const ResolvedBitSlice r =
                  ResolveBitSliceChain(*target.slice, fm.width, [&](const ir::IrExpr& e) {
                    return EvalExpr(design, state, e, locals, now, 0).logic;
                  });
              if (r.unknown) {
                return;
              }
              const Logic4 slice_rhs = make_slice_rhs();
              if (auto* obj2 = hvl_heap.GetObject(ObjectId(raw_h)); obj2 != nullptr) {
                const Logic4 cur = obj2->fields[fit->second].bits.Resize(fm.width, fm.is_signed);
                Logic4 updated =
                    ApplySliceWrite(cur, slice_rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
                if (!fm.four_state) updated = updated.ToTwoState();
                SetObjFieldAndNotify(raw_h, static_cast<uint32_t>(fit->second),
                                     HvlValue::FromLogic(std::move(updated)));
              }
            } else {
              Logic4 fval =
                  rhs_str.has_value()
                      ? rhs
                      : (fhk == ir::HvlKind::kNone
                             ? (fm.four_state ? rhs.Resize(fm.width, fm.is_signed)
                                              : rhs.Resize(fm.width, fm.is_signed).ToTwoState())
                             : CloneContainerIfNeeded(fhk, rhs_hvl_kind, rhs, fm.queue_capacity,
                                                      FixedArrayBoundsOf(fm), 0u, fm.four_state,
                                                      fm.unpacked_dims, rhs_is_fresh_temp));
              if (!rhs_str.has_value() && fhk == ir::HvlKind::kNone &&
                  !fm.embedded_handle_kinds.empty())
                fval = CloneEmbeddedStructContainers(fval, fm.embedded_handle_offsets,
                                                     fm.embedded_handle_kinds);
              SetObjFieldAndNotify(raw_h, static_cast<uint32_t>(fit->second),
                                   rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                                       : HvlValue::FromLogic(std::move(fval)));
            }
          } else if (const auto sfit = cdef.static_fields.find(target.field_name);
                     sfit != cdef.static_fields.end()) {
            const SignalId ssid = sfit->second;
            if (rhs_str.has_value() &&
                design.signals[ssid.Index()].hvl_kind == ir::HvlKind::kString) {
              if (ssid.Index() >= string_signals.size())
                string_signals.resize(ssid.Index() + 1u);
              string_signals[ssid.Index()] = std::string(*rhs_str);
            } else {
              const ir::SimSignal& ssig = design.signals[ssid.Index()];
              CommitSignalWrite(
                  design, state, ssid,
                  CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs, ssig.queue_capacity,
                                         FixedArrayBoundsOf(ssig), 0u, ssig.hvl_elem_four_state,
                                         SignalUnpackedDims(design, ssid), rhs_is_fresh_temp),
                  driver);
            }
          }
        } else if (raw_h == 0u && rkind == ir::HvlKind::kClassObject) {
          ReportNullHandleDeref("writing member", target.field_name, target.obj_expr->loc);
        }
      }
    } else if constexpr (std::is_same_v<T, ir::StreamLval>) {
      CommitStreamLval(design, state, target, rhs, locals, now, driver);
    }
  });
}

void Kernel::Impl::ScheduleNbaLvalue(const ir::SimDesign& design, const StateBuffer& state,
                                     const ir::IrLvalue& lv, const Logic4& rhs,
                                     const std::vector<Logic4>& locals, uint64_t now,
                                     ProcessId driver, uint64_t delay_ticks,
                                     ir::HvlKind rhs_hvl_kind, bool rhs_is_fresh_temp) {
  const bool is_reactive_driver =
      driver.IsValid() && driver.Index() < procs.size() && procs[driver.Index()].is_reactive;
  auto* sig_q_ptr = is_reactive_driver ? &re_nba_signal_queue : &nba_signal_queue;
  auto* arr_q_ptr = is_reactive_driver ? &re_nba_array_queue : &nba_array_queue;
  if (delay_ticks > 0u) {
    const uint64_t target_time = (delay_ticks > std::numeric_limits<uint64_t>::max() - now)
                                     ? std::numeric_limits<uint64_t>::max()
                                     : (now + delay_ticks);
    TimeSlotExtras& ex = time_wheel[target_time].EnsureExtras();
    sig_q_ptr = is_reactive_driver ? &ex.delayed_re_nba_signals : &ex.delayed_nba_signals;
    arr_q_ptr = is_reactive_driver ? &ex.delayed_re_nba_arrays : &ex.delayed_nba_arrays;
  }
  auto& sig_q = *sig_q_ptr;
  auto& arr_q = *arr_q_ptr;
  auto clip_resolved_nba = [&](const ResolvedBitSlice& r, std::optional<int64_t>& out_lsb,
                               uint32_t& out_w, Logic4& out_val) -> bool {
    const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
    if (!cl.has_value()) return false;
    if (cl->src_bit_offset > 0u || cl->write_width < r.width)
      out_val =
          ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset, cl->write_width, false);
    out_lsb = static_cast<int64_t>(cl->dst_bit_offset), out_w = cl->write_width;
    return true;
  };
  VisitLvalTarget(lv, [&](const auto& target) {
    using T = std::decay_t<decltype(target)>;
    if constexpr (std::is_same_v<T, ir::SignalLval>) {
      const SignalId rs = ResolveActiveSignal(target.signal);
      std::optional<int64_t> slice_lsb;
      uint32_t slice_w = 0;
      Logic4 write_val = rhs;
      if (!target.slice.has_value() && rs.Index() < design.signals.size()) {
        const ir::SimSignal& ssig = design.signals[rs.Index()];
        write_val = CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs, ssig.queue_capacity,
                                           FixedArrayBoundsOf(ssig), 0u, ssig.hvl_elem_four_state,
                                           SignalUnpackedDims(design, rs), rhs_is_fresh_temp);
      } else if (target.slice.has_value()) {
        const uint32_t sig_w = design.signals[rs.Index()].width;
        const ResolvedBitSlice r = ResolveBitSliceChain(
            *target.slice, sig_w,
            [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
        if (r.unknown) {
          if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
            const auto tw = static_cast<int64_t>(sig_w);
            ApplyXPropUnknownSliceWrite(
                design, *mut_state_for_calls_, rs, r.unknown_idx, rhs, r.width, true, driver,
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
          }
          return;
        }
        if (!clip_resolved_nba(r, slice_lsb, slice_w, write_val)) {
          return;
        }
      }
      if (xprop_overlay_ != nullptr) {
        RecordXPropOverlaySigWrite(design, state, rs, write_val, slice_lsb, slice_w, true);
      } else if (target.clocking != nullptr) {
        EnqueueClockingSignalWrite(design, mut_state_for_calls_, rs, *target.clocking,
                                   std::move(write_val), slice_lsb, slice_w, now, driver,
                                   delay_ticks, /*is_nba=*/true);
      } else {
        sig_q.push_back(NbaSignalWrite{.sig = rs,
                                       .slice_lsb = slice_lsb,
                                       .slice_width = slice_w,
                                       .value = std::move(write_val),
                                       .driver = driver});
      }
    } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
      if (mut_state_for_calls_ != nullptr &&
          CommitClockingObjFieldWrite(design, *mut_state_for_calls_, target, rhs, locals, now,
                                      driver, /*is_nba=*/true, std::nullopt, delay_ticks,
                                      rhs_hvl_kind)) {
        return;
      }
      const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
      const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
      const ir::HvlKind rkind = ResolveReceiverHvlKind(design, base, *target.obj_expr);
      if ((std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
           rkind == ir::HvlKind::kVirtualInterface) &&
          raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
        if (const SignalId sid = LookupScopeSignal(ScopeId(raw_h - 1u), target.field_name);
            sid.IsValid()) {
          const ir::SimSignal& ssig = design.signals[sid.Index()];
          std::optional<ClockingSlice> slice;
          Logic4 write_val =
              target.slice.has_value()
                  ? rhs
                  : CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs, ssig.queue_capacity,
                                           FixedArrayBoundsOf(ssig), 0u, ssig.hvl_elem_four_state,
                                           SignalUnpackedDims(design, sid), rhs_is_fresh_temp);
          if (target.slice.has_value() &&
              !ResolveClockingSliceWrite(design, state, sid, target.slice, rhs, locals, now, slice,
                                         write_val))
            return;
          if (target.clocking_skew > 0 && mut_state_for_calls_ != nullptr) {
            const uint64_t td =
                (delay_ticks > std::numeric_limits<uint64_t>::max() - target.clocking_skew)
                    ? std::numeric_limits<uint64_t>::max()
                    : (delay_ticks + target.clocking_skew);
            ScheduleClockingSkewWrite(design, *mut_state_for_calls_, sid, std::move(write_val), td,
                                      now, driver, slice);
          } else {
            sig_q.push_back(NbaSignalWrite{
                .sig = sid,
                .slice_lsb = slice ? std::optional<int64_t>(slice->lsb) : std::nullopt,
                .slice_width = slice ? slice->width : 0u,
                .value = std::move(write_val),
                .driver = driver});
          }
        }
      }
    } else if constexpr (std::is_same_v<T, ir::HvlIndexLval>) {
      (void)CommitOrScheduleVifArrayIndexWrite(design, mut_state_for_calls_, state, target, rhs,
                                               locals, now, driver, /*is_nba=*/true, delay_ticks,
                                               rhs_hvl_kind);
    } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
      const ArrayId ra = ResolveActiveArray(target.array);
      const ir::SimArray& arr = design.arrays[ra.Index()];
      if (!target.slice.has_value() && target.indices.size() < arr.dims.size())
        return ScheduleNbaContainerToSimArray(design, state, ra, target.indices, rhs, rhs_hvl_kind,
                                              locals, now, arr_q);
      const auto lin = EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
      if (!lin.has_value()) {
        if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr)
          DispatchXPropUnknownArrayWrite(*this, design, *mut_state_for_calls_, target, arr, rhs,
                                         locals, now, true, driver);
        return;
      }
      std::optional<int64_t> slice_lsb;
      uint32_t slice_w = 0;
      Logic4 write_val = rhs;
      if (target.slice.has_value()) {
        const ResolvedBitSlice r = ResolveBitSliceChain(
            *target.slice, arr.elem_width,
            [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
        if (r.unknown) {
          if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
            const auto ew = static_cast<int64_t>(arr.elem_width);
            ApplyXPropUnknownArrayWrite(
                design, *mut_state_for_calls_, target, rhs, std::nullopt, r.width, r.unknown_idx,
                locals, now, true, driver,
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, ew)),
                static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, ew)), r.lsb);
          }
          return;
        }
        if (!clip_resolved_nba(r, slice_lsb, slice_w, write_val))
          return;
      }
      if (xprop_overlay_ != nullptr)
        RecordXPropOverlayArrWrite(design, state, ra, *lin, write_val, slice_lsb, slice_w, true);
      else
        arr_q.push_back(NbaArrayWrite{ra, *lin, slice_lsb, slice_w, std::move(write_val)});
    } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
      const Logic4 sized = rhs.Resize(lv.width, false);
      uint32_t cursor = lv.width;
      for (const ir::IrLvalue& part : target.parts) {
        cursor -= part.width;
        ScheduleNbaLvalue(design, state, part,
                          ExtractSlice(sized, cursor, part.width, part.is_signed), locals, now,
                          driver, delay_ticks);
      }
    }
  });
}

}  // namespace svpp::sim
