// =============================================================================
// kernel_hvl_index.cpp — HVL Container, String & Fixed-Array-Ref Indexed Reads
// =============================================================================

/// @file kernel_hvl_index.cpp
/// @brief Implements indexed element reads (`Kernel::Impl::EvalHvlIndexRead`)
///        across SystemVerilog strings (§6.16), fixed-array `ref` bindings,
///        queues (§7.10), dynamic arrays (§7.5), and associative arrays (§7.8),
///        including lazy inner container and assoc-of-fixed-array allocation.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlIndexRead(const ir::SimDesign& design,
                                                     const StateBuffer& state,
                                                     const ir::HvlIndexReadIrExpr& rd,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth,
                                                     bool create_queue, bool create_assoc_key_str,
                                                     bool force_elem_is_handle) {
  if (rd.kind == ir::HvlKind::kString) {
    std::string sv;
    if (rd.handle_expr != nullptr) {
      sv = EvalExpr(design, state, *rd.handle_expr, locals, now, rec_depth + 1).str;
    } else if (rd.handle_sig.IsValid()) {
      sv = ReadStringSignal(state, rd.handle_sig);
    } else if (rd.local_slot.has_value()) {
      const uint32_t slot = *rd.local_slot;
      if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size()) {
        if (const auto& rb_opt = (*active_ref_bindings_)[slot]; rb_opt.has_value()) {
          sv = ReadRefBinding(design, state, *rb_opt, now, rec_depth + 1).str;
        } else if (slot < locals.size()) {
          sv = LookupLocalString(ReadLocalSlot(slot, locals).ToU64().value_or(0));
        }
      } else if (slot < locals.size()) {
        sv = LookupLocalString(ReadLocalSlot(slot, locals).ToU64().value_or(0));
      }
    }
    const EvalVal kv = EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);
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
  const auto make_real = [](const Logic4& bits) {
    const auto rv = std::bit_cast<double>(bits.Resize(64, false).ToU64().value_or(0));
    return EvalVal{.is_string = false, .is_real = true, .real_val = rv, .logic = bits};
  };
  if (rd.kind == ir::HvlKind::kFixedArrayRef || rd.kind == ir::HvlKind::kDynArray) {
    if (auto fixed_ev = TryEvalFixedArrayRefRead(design, state, rd, locals, now, rec_depth);
        fixed_ev.has_value()) {
      return std::move(*fixed_ev);
    }
  }
  uint32_t h = 0u;
  std::optional<ir::HvlKind> handle_hk;
  std::optional<EvalVal> pre_kv;
  if (rd.handle_expr != nullptr) {
    const auto* prd =
        create_queue ? std::get_if<ir::HvlIndexReadIrExpr>(&rd.handle_expr->node) : nullptr;
    if (prd != nullptr &&
        (prd->elem_kind == ir::HvlKind::kQueue || prd->elem_kind == ir::HvlKind::kAssocArray ||
         prd->elem_kind == ir::HvlKind::kDynArray)) {
      bool pkey_str = false;
      if (prd->elem_kind == ir::HvlKind::kAssocArray) {
        pre_kv = EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);
        pkey_str = pre_kv->is_string;
      }
      const EvalVal hv =
          EvalHvlIndexRead(design, state, *prd, locals, now, rec_depth + 1, true, pkey_str, true);
      h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
      handle_hk = hv.runtime_hvl_kind;
    } else {
      const EvalVal hv = EvalExpr(design, state, *rd.handle_expr, locals, now, rec_depth + 1);
      h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
      handle_hk = hv.runtime_hvl_kind;
    }
  } else if (rd.handle_sig.IsValid()) {
    const SignalId rs = ResolveActiveSignal(rd.handle_sig);
    h = static_cast<uint32_t>(
        ReadEffectiveSignal(state, rs).value_or(Logic4::Zero(64)).ToU64().value_or(0));
    if (rs.Index() < design.signals.size()) {
      handle_hk = design.signals[rs.Index()].hvl_kind;
    }
  } else if (rd.local_slot.has_value()) {
    const uint32_t slot = *rd.local_slot;
    if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[slot].has_value()) {
      const std::optional<RefBinding>& rb_opt = (*active_ref_bindings_)[slot];
      if (rb_opt.has_value()) {
        const EvalVal hv = ReadRefBinding(design, state, *rb_opt, now, rec_depth + 1);
        h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
        handle_hk = hv.runtime_hvl_kind;
      }
    } else if (slot < locals.size()) {
      h = static_cast<uint32_t>(ReadLocalSlot(slot, locals).ToU64().value_or(0));
    }
  }
  const ir::HvlKind eff_kind =
      (rd.kind == ir::HvlKind::kFixedArrayRef && handle_hk.has_value() &&
       (*handle_hk == ir::HvlKind::kQueue || *handle_hk == ir::HvlKind::kAssocArray))
          ? *handle_hk
          : rd.kind;
  const bool is_auto_local = rd.local_slot.has_value() ? !IsStaticRefSlot(*rd.local_slot)
                                                       : IsAutoLocalExpr(rd.handle_expr.get());
  const bool allow_prep = !create_queue && !is_auto_local;
  const EvalVal kv =
      pre_kv.has_value()
          ? std::move(*pre_kv)
          : (eff_kind == ir::HvlKind::kQueue
                 ? EvalQueueIndex(design, state, h, *rd.key_expr, locals, now, rec_depth,
                                  allow_prep)
                 : EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth));

  // An X/Z index must not alias an already populated queue at index zero.
  if (rd.elem_kind == ir::HvlKind::kQueue && !kv.logic.IsKnown() &&
      (eff_kind == ir::HvlKind::kDynArray || eff_kind == ir::HvlKind::kQueue)) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64)};
  }
  const LazyInnerMeta meta =
      (create_queue || h == 0u) ? ResolveLazyInnerMeta(design, rd) : LazyInnerMeta{};
  const bool is_mid =
      meta.is_intermediate ||
      (!meta.has_dim_meta && force_elem_is_handle && meta.elem_fixed_size == 0u);
  const bool create_fixed_dyn =
      (rd.elem_kind == ir::HvlKind::kDynArray || rd.elem_kind == ir::HvlKind::kFixedArrayRef) &&
      meta.dim_fixed_size > 0u;
  const auto create = [&](const auto& outer, bool elem_string, auto store) {
    const uint32_t ew = is_mid ? 64u : (meta.valid ? meta.elem_width : outer.elem_width);
    const bool esg = !is_mid && (meta.valid ? meta.elem_signed : outer.elem_signed);
    const bool e4s = !is_mid && (meta.valid ? meta.elem_four_state : outer.elem_four_state);
    const bool estr = !is_mid && (meta.valid ? meta.elem_is_string : elem_string);
    const bool eh = is_mid || (meta.valid ? meta.elem_is_handle
                                          : (meta.elem_is_handle || outer.elem_is_handle));
    const std::vector<uint32_t> offs =
        is_mid ? std::vector<uint32_t>{}
               : (meta.valid ? (meta.elem_handle_offsets != nullptr ? *meta.elem_handle_offsets
                                                                    : std::vector<uint32_t>{})
                             : outer.elem_handle_offsets);
    const uint32_t mb = is_mid ? 0u : (meta.valid ? meta.elem_max_bound : outer.elem_max_bound);
    const std::vector<ir::HvlKind> kinds =
        is_mid ? std::vector<ir::HvlKind>{} : outer.elem_handle_kinds;
    const bool efh = meta.elem_fixed_size > 0u && (meta.is_intermediate || meta.elem_is_handle);
    const bool key_str = meta.has_dim_meta ? meta.dim_key_is_string : create_assoc_key_str;
    const bool key_h = meta.has_dim_meta && meta.dim_key_is_handle;
    const uint32_t kw = meta.has_dim_meta ? meta.dim_key_width : 0u;
    const bool ksg = meta.has_dim_meta ? meta.dim_key_signed : true;
    const ir::HvlKind inner_ek = meta.has_dim_meta ? meta.dim_elem_kind : ir::HvlKind::kNone;
    const uint32_t inner_qcap = meta.has_dim_meta ? meta.dim_elem_queue_capacity : 0u;
    const uint32_t q_cap = meta.has_dim_meta ? meta.dim_queue_capacity : mb;
    const uint32_t qh =
        create_fixed_dyn
            ? hvl_heap.AllocDynArray(ew, esg, estr, meta.dim_fixed_size, e4s, meta.dim_fixed_lo,
                                     meta.dim_fixed_descending, eh, offs, inner_qcap, inner_ek,
                                     kinds)
            : (rd.elem_kind == ir::HvlKind::kAssocArray)
                  ? hvl_heap.AllocAssocArray(ew, esg, key_str, eh, key_h, offs, estr,
                                             meta.has_dim_meta ? inner_qcap : mb, inner_ek, kinds,
                                             kw, ksg, e4s, std::nullopt, meta.elem_fixed_size,
                                             meta.elem_fixed_lo, meta.elem_fixed_descending, efh)
                  : hvl_heap.AllocQueue(ew, esg, estr, q_cap, eh, offs, inner_qcap, inner_ek, kinds,
                                        e4s);
    if (qh == 0u) {
      ReportHeapLimitIfExceeded();
    } else {
      store(HvlValue::FromHandle(qh));
    }
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(64, qh, false),
                   .runtime_hvl_kind = rd.elem_kind};
  };

  const bool can_lazy_create =
      create_queue &&
      (rd.elem_kind == ir::HvlKind::kQueue || rd.elem_kind == ir::HvlKind::kAssocArray ||
       create_fixed_dyn);
  const std::optional<ir::HvlKind> rhk =
      (rd.elem_kind != ir::HvlKind::kNone) ? std::optional<ir::HvlKind>(rd.elem_kind)
                                           : std::nullopt;
  const bool rhk_is_non_string = rhk.has_value() && *rhk != ir::HvlKind::kString;
  const auto default_val = [&](uint32_t w, bool sg, bool four_s, bool is_str,
                               bool force_handle = false,
                               const std::optional<Logic4>& elem_def = std::nullopt) -> EvalVal {
    if (force_handle || rhk_is_non_string) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false), .runtime_hvl_kind = rhk};
    }
    if (is_str || rhk == ir::HvlKind::kString) {
      return EvalVal{.is_string = true,
                     .logic = Logic4::Zero(1),
                     .runtime_hvl_kind = ir::HvlKind::kString};
    }
    if (rd.elem_is_real) {
      return EvalVal{.is_real = true,
                     .real_val = 0.0,
                     .logic = Logic4::Zero(64, false),
                     .runtime_hvl_kind = ir::HvlKind::kNone};
    }
    if (elem_def.has_value()) {
      return EvalVal{
          .is_string = false, .logic = *elem_def, .runtime_hvl_kind = ir::HvlKind::kNone};
    }
    return EvalVal{.is_string = false,
                   .logic = four_s ? Logic4::AllX(w, sg) : Logic4::Zero(w, sg),
                   .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  const auto null_elem = [&]() {
    return meta.valid ? default_val(meta.elem_width, meta.elem_signed, meta.elem_four_state,
                                    meta.elem_is_string)
                      : default_val(32u, true, false, false);
  };
  const auto make_elem = [&](const HvlValue& e) -> EvalVal {
    if (rd.elem_is_real) {
      return make_real(e.bits);
    }
    const bool is_s = (e.is_string || rhk == ir::HvlKind::kString) && !rhk_is_non_string;
    return EvalVal{.is_string = is_s,
                   .logic = e.bits,
                   .str = rhk_is_non_string ? std::string{} : e.str,
                   .runtime_hvl_kind = is_s ? std::optional<ir::HvlKind>(ir::HvlKind::kString)
                                            : rhk};
  };
  if (eff_kind == ir::HvlKind::kQueue) {
    if (const QueueSlot* q = LookupPreponedQueue(state, h, allow_prep); q != nullptr) {
      const size_t pos = kv.logic.ToU64().value_or(q->Size());
      if (pos < q->Size()) {
        if (q->IsPacked() && !can_lazy_create && !rhk_is_non_string && rhk != ir::HvlKind::kString) {
          const Logic4 bits = Logic4::FromU64(q->elem_width, q->GetU64(pos), q->elem_signed);
          return rd.elem_is_real ? make_real(bits)
                                 : EvalVal{.is_string = false,
                                           .logic = bits,
                                           .runtime_hvl_kind = rhk};
        }
        const HvlValue e = q->Get(pos);
        if (can_lazy_create && e.AsHandle() == 0u) {
          return create(*q, q->elem_string, [&](HvlValue value) {
            if (auto* mut_q = hvl_heap.GetQueue(h); mut_q != nullptr && pos < mut_q->Size()) {
              mut_q->Set(pos, std::move(value));
            }
          });
        }
        return make_elem(e);
      }
      return default_val(q->elem_width, q->elem_signed, q->elem_four_state, q->elem_string,
                         q->elem_is_handle);
    }
    return null_elem();
  }
  if (eff_kind == ir::HvlKind::kDynArray || eff_kind == ir::HvlKind::kFixedArrayRef) {
    if (const DynArraySlot* da = LookupPreponedDynArray(state, h, allow_prep); da != nullptr) {
      if (kv.logic.IsKnown()) {
        const auto raw_idx =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
          if (da->IsPacked() && !can_lazy_create && !rhk_is_non_string &&
              rhk != ir::HvlKind::kString) {
            const Logic4 bits = Logic4::FromU64(da->elem_width, da->GetU64(*pos), da->elem_signed);
            return rd.elem_is_real ? make_real(bits)
                                   : EvalVal{.is_string = false,
                                             .logic = bits,
                                             .runtime_hvl_kind = rhk};
          }
          const HvlValue e = da->Get(*pos);
          if (can_lazy_create && e.AsHandle() == 0u) {
            return create(*da, da->elem_string, [&](HvlValue value) {
              if (auto* da2 = hvl_heap.GetDynArray(h); da2 != nullptr && *pos < da2->Size()) {
                da2->Set(*pos, std::move(value));
              }
            });
          }
          return make_elem(e);
        }
      }
      return default_val(da->elem_width, da->elem_signed, da->elem_four_state, da->elem_string,
                         da->elem_is_handle);
    }
    return null_elem();
  }
  if (eff_kind == ir::HvlKind::kAssocArray) {
    if (const AssocArraySlot* aa = LookupPreponedAssocArray(state, h, allow_prep); aa != nullptr) {
      const auto read_key = [&](const auto& entries, const auto& key) -> EvalVal {
        const auto it = entries.find(key);
        const HvlValue* value = it != entries.end() ? &it->second
                                : aa->default_value ? &*aa->default_value
                                                    : nullptr;
        if (aa->elem_fixed_size > 0u && (value == nullptr || value->AsHandle() == 0u)) {
          const uint32_t dh = hvl_heap.AllocAssocElemFixedArray(h);
          if (dh == 0u) {
            ReportHeapLimitIfExceeded();
          } else if (create_queue) {
            const auto key_copy = key;
            if (auto* aa2 = hvl_heap.GetAssocArray(h); aa2 != nullptr) {
              if constexpr (std::is_same_v<std::decay_t<decltype(key_copy)>, std::string>) {
                aa2->str_map.insert_or_assign(key_copy, HvlValue::FromHandle(dh));
              } else {
                aa2->int_map.insert_or_assign(key_copy, HvlValue::FromHandle(dh));
              }
            }
          }
          return EvalVal{.is_string = false,
                         .logic = Logic4::FromU64(64, dh, false),
                         .runtime_hvl_kind = ir::HvlKind::kDynArray};
        }
        if (can_lazy_create && (value == nullptr || value->AsHandle() == 0u)) {
          const auto key_copy = key;
          return create(*aa, aa->elem_string, [&](HvlValue handle) {
            if (auto* aa2 = hvl_heap.GetAssocArray(h); aa2 != nullptr) {
              if constexpr (std::is_same_v<std::decay_t<decltype(key_copy)>, std::string>) {
                aa2->str_map.insert_or_assign(key_copy, std::move(handle));
              } else {
                aa2->int_map.insert_or_assign(key_copy, std::move(handle));
              }
            }
          });
        }
        if (value != nullptr) {
          return make_elem(*value);
        }
        return default_val(aa->elem_width, aa->elem_signed, aa->elem_four_state, aa->elem_string,
                           aa->elem_is_handle, aa->elem_default_val);
      };
      if (aa->key_is_string) {
        return read_key(aa->str_map, kv.str);
      }
      if (!kv.logic.IsKnown()) {
        if (aa->default_value && !can_lazy_create) {
          return make_elem(*aa->default_value);
        }
        return default_val(aa->elem_width, aa->elem_signed, aa->elem_four_state, aa->elem_string,
                           can_lazy_create || aa->elem_fixed_size > 0u || aa->elem_is_handle,
                           aa->elem_default_val);
      }
      return read_key(aa->int_map, aa->NormalizeIntKey(kv.logic));
    }
    return null_elem();
  }
  return null_elem();
}

HvlValue Kernel::Impl::PrepareContainerElemWrite(ir::HvlKind elem_kind, uint32_t elem_max_bound,
                                                 const std::vector<uint32_t>& offs,
                                                 const std::vector<ir::HvlKind>& kinds,
                                                 ir::HvlKind rhs_hk, const Logic4& rhs,
                                                 uint32_t elem_w, bool elem_sg,
                                                 bool resize_scalar) {
  if (elem_kind == ir::HvlKind::kQueue || elem_kind == ir::HvlKind::kDynArray ||
      elem_kind == ir::HvlKind::kAssocArray) {
    return HvlValue::FromLogic(CloneContainerIfNeeded(elem_kind, rhs_hk, rhs, elem_max_bound));
  }
  const Logic4 base = resize_scalar ? rhs.ResizeForAssign(elem_w, elem_sg) : rhs;
  if (!kinds.empty() && !offs.empty()) {
    return HvlValue::FromLogic(CloneEmbeddedStructContainers(base, offs, kinds));
  }
  return HvlValue::FromLogic(base);
}

void Kernel::Impl::CommitHvlContainerIndexWrite(
    ir::HvlKind target_kind, uint32_t h, const EvalVal& kv, const Logic4& rhs,
    const Logic4& slice_rhs, std::optional<std::string_view> rhs_str, ir::HvlKind rhs_hvl_kind,
    std::optional<int64_t> slice_lsb, uint32_t slice_width,
    std::pair<int64_t, int64_t> slice_clip) {
  const auto prep_elem = [&](const auto& c, bool resize_scalar) -> HvlValue {
    if (c.elem_kind == ir::HvlKind::kQueue || c.elem_kind == ir::HvlKind::kDynArray ||
        c.elem_kind == ir::HvlKind::kAssocArray) {
      return HvlValue::FromLogic(CloneContainerIfNeeded(
          c.elem_kind, rhs_hvl_kind, rhs, c.elem_max_bound, std::nullopt, 0u,
          c.elem_four_state ? std::optional<bool>(true) : std::nullopt));
    }
    return PrepareContainerElemWrite(c.elem_kind, c.elem_max_bound, c.elem_handle_offsets,
                                     c.elem_handle_kinds, rhs_hvl_kind, rhs, c.elem_width,
                                     c.elem_signed, resize_scalar);
  };
  const auto check_set = [&](const auto& c, size_t idx, const HvlValue& val) -> bool {
    const auto [old_b, new_b] = c.SetBytesTransition(idx, val);
    if (new_b > old_b && !CheckHeapBudget(new_b - old_b))
      return false;
    if (old_b > new_b)
      hvl_heap.ReleaseBytes(old_b - new_b);
    return true;
  };
  if (target_kind == ir::HvlKind::kQueue) {
    if (auto* q = hvl_heap.GetQueue(h)) {
      const auto pos = kv.logic.ToU64();
      if (!pos || *pos > q->Size()) {
        EmitStdout("Warning: invalid queue write index\n");
      } else if (*pos < q->Size()) {
        if (q->IsPacked() && (!rhs_str.has_value() || slice_lsb.has_value()) &&
            q->ExpectedPackedKind() == q->GetPackedKind()) {
          if (!slice_lsb.has_value()) {
            q->SetU64(*pos, PackLogicToU64(rhs, q->elem_width));
          } else {
            const Logic4 cur = Logic4::FromU64(q->elem_width, q->GetU64(*pos), q->elem_signed);
            const Logic4 updated = ApplySliceWrite(cur, slice_rhs, *slice_lsb, slice_width,
                                                   slice_clip.first, slice_clip.second);
            q->SetU64(*pos, PackLogicToU64(updated, q->elem_width));
          }
          return;
        }
        if (slice_lsb.has_value()) {
          const Logic4 cur = q->Get(*pos).bits.Resize(q->elem_width, q->elem_signed);
          HvlValue new_v = HvlValue::FromLogic(ApplySliceWrite(
              cur, slice_rhs, *slice_lsb, slice_width, slice_clip.first, slice_clip.second));
          if (check_set(*q, *pos, new_v))
            q->Set(*pos, std::move(new_v));
          return;
        }
        HvlValue hv = rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                          : prep_elem(*q, true);
        q = hvl_heap.GetQueue(h);
        if (q == nullptr || *pos >= q->Size())
          return;
        if (!check_set(*q, *pos, hv))
          return;
        q->Set(*pos, std::move(hv));
      } else if (q->max_bound && *pos >= q->max_bound) {
        EmitStdout(
            "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      } else {
        if (q->IsPacked() && (!rhs_str.has_value() || slice_lsb.has_value()) &&
            q->ExpectedPackedKind() == q->GetPackedKind()) {
          if (CheckHeapBudget(q->PackedStrideBytes())) {
            const Logic4 init_v =
                slice_lsb.has_value()
                    ? ApplySliceWrite(Logic4::Zero(q->elem_width, q->elem_signed), slice_rhs,
                                      *slice_lsb, slice_width, slice_clip.first, slice_clip.second)
                    : rhs;
            q->PushBackU64(PackLogicToU64(init_v, q->elem_width));
          }
          return;
        }
        HvlValue hv =
            slice_lsb.has_value()
                ? HvlValue::FromLogic(ApplySliceWrite(
                      q->elem_four_state ? Logic4::AllX(q->elem_width, q->elem_signed)
                                         : Logic4::Zero(q->elem_width, q->elem_signed),
                      slice_rhs, *slice_lsb, slice_width, slice_clip.first, slice_clip.second))
                : (rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                       : prep_elem(*q, true));
        q = hvl_heap.GetQueue(h);
        if (q == nullptr)
          return;
        if (CheckHeapBudget(q->PushDeltaBytes(hv))) {
          q->PushBack(std::move(hv));
        }
      }
    }
  } else if (target_kind == ir::HvlKind::kDynArray || target_kind == ir::HvlKind::kFixedArrayRef) {
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      if (!kv.logic.IsKnown())
        return;
      const auto raw_idx =
          static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
        if (da->IsPacked() && (!rhs_str.has_value() || slice_lsb.has_value()) &&
            da->ExpectedPackedKind() == da->GetPackedKind()) {
          if (!slice_lsb.has_value()) {
            da->SetU64(*pos, PackLogicToU64(rhs, da->elem_width));
          } else {
            const Logic4 cur = Logic4::FromU64(da->elem_width, da->GetU64(*pos), da->elem_signed);
            const Logic4 updated = ApplySliceWrite(cur, slice_rhs, *slice_lsb, slice_width,
                                                   slice_clip.first, slice_clip.second);
            da->SetU64(*pos, PackLogicToU64(updated, da->elem_width));
          }
          return;
        }
        if (slice_lsb.has_value()) {
          const Logic4 cur = da->Get(*pos).bits.Resize(da->elem_width, da->elem_signed);
          HvlValue new_v = HvlValue::FromLogic(ApplySliceWrite(
              cur, slice_rhs, *slice_lsb, slice_width, slice_clip.first, slice_clip.second));
          if (check_set(*da, *pos, new_v))
            da->Set(*pos, std::move(new_v));
        } else {
          HvlValue hv = rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                            : prep_elem(*da, false);
          da = hvl_heap.GetDynArray(h);
          if (da == nullptr || *pos >= da->Size())
            return;
          if (check_set(*da, *pos, hv))
            da->Set(*pos, std::move(hv));
        }
      }
    }
  } else if (target_kind == ir::HvlKind::kAssocArray) {
    if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
      HvlValue hv = (rhs_str.has_value() && !slice_lsb.has_value())
                        ? HvlValue::FromString(std::string(*rhs_str))
                        : HvlValue::FromLogic(rhs);
      if (!slice_lsb.has_value() && !hv.is_string) {
        if (aa->elem_fixed_size > 0u) {
          hv = HvlValue::FromLogic(CloneContainerIfNeeded(
              ir::HvlKind::kDynArray, rhs_hvl_kind, rhs, 0u,
              std::pair{aa->elem_fixed_lo, aa->elem_fixed_descending}, 0u, aa->elem_four_state));
        } else {
          hv = prep_elem(*aa, false);
        }
        aa = hvl_heap.GetAssocArray(h);
        if (aa == nullptr)
          return;
      }
      if (aa->key_is_string) {
        const auto it = aa->str_map.find(kv.str);
        if (slice_lsb.has_value()) {
          const Logic4 cur = (it != aa->str_map.end())
                                 ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                 : Logic4::Zero(aa->elem_width, aa->elem_signed);
          hv = HvlValue::FromLogic(ApplySliceWrite(cur, slice_rhs, *slice_lsb, slice_width,
                                                   slice_clip.first, slice_clip.second));
        }
        if (it == aa->str_map.end() &&
            !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + kv.str.size() + 64u))
          return;
        aa->str_map.insert_or_assign(kv.str, std::move(hv));
      } else {
        if (!kv.logic.IsKnown())
          return;
        const int64_t key = aa->NormalizeIntKey(kv.logic);
        const auto it = aa->int_map.find(key);
        if (slice_lsb.has_value()) {
          const Logic4 cur = (it != aa->int_map.end())
                                 ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                 : Logic4::Zero(aa->elem_width, aa->elem_signed);
          hv = HvlValue::FromLogic(ApplySliceWrite(cur, slice_rhs, *slice_lsb, slice_width,
                                                   slice_clip.first, slice_clip.second));
        }
        if (it == aa->int_map.end() && !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + 64u))
          return;
        aa->int_map.insert_or_assign(key, std::move(hv));
      }
    }
  }
}

void Kernel::Impl::ExecSyncHvlMethodStmt(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::HvlMethodCallIrStmt& node,
                                         std::vector<Logic4>& locals, uint64_t now,
                                         uint32_t rec_depth) {
  const EvalVal recv = IsConstRefExpr(node.receiver.get())
                           ? EvalExpr(design, state, *node.receiver, locals, now, rec_depth + 1)
                           : EvalHvlStmtReceiver(design, state, node, locals, now, rec_depth + 1);
  const ir::HvlKind rkind = ResolveReceiverHvlKind(design, recv, *node.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  if (rkind == ir::HvlKind::kProcess) {
    if (h > 0u && (h - 1u) < procs.size()) {
      const ProcessId target_pid(h - 1u);
      if (node.method == "kill") {
        KillProcess(target_pid);
      } else if (node.method == "suspend") {
        SuspendProcess(target_pid, target_pid == current_proc_);
      } else if (node.method == "resume") {
        ResumeProcess(target_pid);
      } else if (node.method == "srandom" && !node.args.empty()) {
        const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        const auto seed =
            static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
        ProcessSrandom(target_pid, seed);
      } else if (node.method == "set_randstate" && !node.args.empty()) {
        const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        ProcessSetRandstate(target_pid, sv.str);
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kCovergroup) {
    const auto* cg_slot = hvl_heap.GetCovergroup(h);
    if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
      if (node.method == "sample") {
        SampleCovergroupInstance(design, state, h, node.args, locals, now, rec_depth + 1);
      } else if (node.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
      } else if (node.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
      } else if (node.method == "set_inst_name" && !node.args.empty()) {
        const EvalVal nv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        if (auto st = owner_kernel_->coverage_->SetInstName(cg_slot->collector_handle, nv.str);
            !st.has_value()) {
          runtime_error = std::move(st).error();
        }
      }
    }
    return;
  }

  if (recv.is_string || rkind == ir::HvlKind::kString) {
    if (mut_state_for_calls_ != nullptr &&
        ExecStringBuiltinStmt(design, *mut_state_for_calls_, recv, node, locals, now, current_proc_,
                              rec_depth)) {
      return;
    }
  }

  if (rkind == ir::HvlKind::kQueue) {
    if (IsConstRefExpr(node.receiver.get())) {
      return;
    }
    uint32_t qh = h;
    if (qh == 0u && mut_state_for_calls_ != nullptr && node.receiver != nullptr &&
        (node.method == "push_back" || node.method == "push_front" || node.method == "insert")) {
      if (std::holds_alternative<ir::SliceIrExpr>(node.receiver->node) ||
          std::holds_alternative<ir::TernaryIrExpr>(node.receiver->node)) {
        qh = EnsureStructQueueHandle(design, *mut_state_for_calls_, node, locals, now,
                                     current_proc_);
      }
      if (qh == 0u) {
        qh = EnsureWritableContainerForStmt(design, *mut_state_for_calls_, node, rkind, locals, now,
                                            current_proc_);
      }
    }
    if (auto st = ExecQueueBuiltinStmt(design, state, qh, node, locals, now, SourceLoc::Unknown(),
                                       rec_depth);
        !st.has_value()) {
      runtime_error = st.error();
    }
    return;
  }

  if (rkind == ir::HvlKind::kDynArray) {
    if (node.method == "delete" && !IsConstRefExpr(node.receiver.get())) {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        hvl_heap.ReleaseBytes(da->ElemBytes());
        da->Clear();
      }
    }
    return;
  }
  if (rkind == ir::HvlKind::kAssocArray) {
    if (mut_state_for_calls_ != nullptr &&
        !(node.method == "delete" && IsConstRefExpr(node.receiver.get()))) {
      ExecAssocArrayBuiltinStmt(design, *mut_state_for_calls_, h, node, locals, now, current_proc_,
                                rec_depth);
    }
    return;
  }
  if (rkind == ir::HvlKind::kMailbox) {
    if ((node.method == "try_put" || node.method == "put") && !node.args.empty()) {
      if (auto* mb = hvl_heap.GetMailbox(h);
          mb != nullptr && (mb->bound == 0u || mb->queue.size() < mb->bound)) {
        const EvalVal item = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        HvlValue hv =
            item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
        if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
          mb->queue.push_back(std::move(hv));
          WakeNextMailboxGetter(*mb);
        }
      }
    }
    return;
  }
  if (rkind == ir::HvlKind::kSemaphore) {
    if (node.method == "put") {
      if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr) {
        int64_t n = 1;
        if (!node.args.empty()) {
          n = static_cast<int64_t>(EvalExpr(design, state, *node.args[0], locals, now,
                                            rec_depth + 1)
                                       .logic.Resize(64, true)
                                       .ToU64()
                                       .value_or(1));
        }
        sem->keys += n;
        DrainSemaphoreWaiters(*sem);
      }
    }
    return;
  }

  std::optional<uint32_t> target_sub_id;
  ObjectId target_this = ObjectId::Invalid();

  // IEEE 1800-2023 §25.9: Virtual interface void-function call (`vif.reset()`,
  // `parent_vif.sub_if.bump()`). Check before `hvl_heap.GetObject` to avoid ID collision.
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(node.receiver->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (h > 0u && (h - 1u) < design.scopes.size()) {
      const ir::SimScope& sc = design.scopes[h - 1u];
      if (const auto mit = sc.subprograms.find(node.method); mit != sc.subprograms.end()) {
        target_sub_id = mit->second;
      }
    }
  } else if (detail::CanBeClassObjectKind(rkind) && !recv.is_string && !recv.is_real) {
    if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
      if (TryExecObjectRngMethodStmt(design, state, ObjectId(h), node, locals, now, rec_depth)) {
        return;
      }
      // Synchronous OOP class void-method dispatch (static if non-virtual per §8.20, else dynamic).
      if (node.static_subprogram_id.has_value()) {
        target_sub_id = *node.static_subprogram_id;
        target_this = ObjectId(h);
      } else {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
          target_sub_id = mit->second;
          target_this = ObjectId(h);
        }
      }
    }
  }

  if (target_sub_id.has_value() && *target_sub_id < design.subprograms.size()) {
    detail::SmallPreEvalArgs pre_args;
    if (!node.args.empty()) {
      detail::MarshalSubprogramArgsToPreEval(*this, design, state, *target_sub_id, target_this,
                                             node.args, node.default_arg_mask, locals, now,
                                             rec_depth, &node.arg_lvals, pre_args);
      if (ShouldHaltExecution()) {
        return;
      }
    }
    ir::FuncCallIrExpr call;
    call.subprogram_id = *target_sub_id;
    std::span<detail::PreEvaluatedArg> pre_span = pre_args.Span();
    if (design.subprograms[*target_sub_id].is_dpi_import && !pre_args.Empty()) {
      detail::MaterializeDpiIrArgs(node.args, pre_args, call);
      pre_span = {};
    }
    const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &locals);
    (void)EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, &node.arg_lvals,
                                 target_this, {}, /*args_pre_marshaled=*/true, pre_span);
  }
}

Kernel::Impl::MarshaledSubprogramCall Kernel::Impl::BuildMarshaledSubprogramCall(
    const ir::SimDesign& design, const StateBuffer& state, uint32_t sub_id,
    const std::vector<ir::IrExprPtr>& raw_args, const std::vector<Logic4>& caller_locals,
    uint64_t now, uint32_t rec_depth) {
  MarshaledSubprogramCall out;
  out.subprogram_id = sub_id;
  if (sub_id >= design.subprograms.size() || raw_args.empty()) {
    return out;
  }
  detail::MarshalSubprogramArgsToPreEval(*this, design, state, sub_id, ObjectId::Invalid(),
                                         raw_args, 0u, caller_locals, now, rec_depth, nullptr,
                                         out.pre_eval_args);
  return out;
}

}  // namespace svpp::sim
