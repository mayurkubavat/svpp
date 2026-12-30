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
#include <optional>
#include <string>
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
  if (rd.kind == ir::HvlKind::kFixedArrayRef && rd.local_slot.has_value() &&
      active_ref_bindings_ != nullptr && *rd.local_slot < active_ref_bindings_->size()) {
    const std::optional<RefBinding>& rb_opt = (*active_ref_bindings_)[*rd.local_slot];
    if (rb_opt.has_value() && rb_opt->fixed_array.IsValid()) {
      const ArrayId aid = rb_opt->fixed_array;
      const ir::SimArray& arr = design.arrays[aid.Index()];
      const EvalVal kv = EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);
      Logic4 val = (!kv.logic.IsKnown() && arr.elem_four_state && !rd.elem_is_real)
                       ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                       : Logic4::Zero(arr.elem_width, arr.elem_signed);
      if (kv.logic.IsKnown()) {
        const auto idx_i64 =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        if (const auto norm = arr.NormalizeIndex(0, idx_i64); norm.has_value()) {
          val = ReadArrayElemWithOverlay(state, aid, *norm).value_or(Logic4::AllX(arr.elem_width));
        }
      }
      return rd.elem_is_real ? make_real(val)
                             : EvalVal{.is_string = false, .logic = std::move(val)};
    }
  }
  uint32_t h = 0u;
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
    } else {
      const EvalVal hv = EvalExpr(design, state, *rd.handle_expr, locals, now, rec_depth + 1);
      h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
    }
  } else if (rd.handle_sig.IsValid()) {
    h = static_cast<uint32_t>(
        ReadEffectiveSignal(state, rd.handle_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
  } else if (rd.local_slot.has_value()) {
    const uint32_t slot = *rd.local_slot;
    if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[slot].has_value()) {
      const std::optional<RefBinding>& rb_opt = (*active_ref_bindings_)[slot];
      if (rb_opt.has_value()) {
        const EvalVal hv = ReadRefBinding(design, state, *rb_opt, now, rec_depth + 1);
        h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
      }
    } else if (slot < locals.size()) {
      h = static_cast<uint32_t>(ReadLocalSlot(slot, locals).ToU64().value_or(0));
    }
  }
  const bool is_auto_local = rd.local_slot.has_value() ? !IsStaticRefSlot(*rd.local_slot)
                                                       : IsAutoLocalExpr(rd.handle_expr.get());
  const bool allow_prep = !create_queue && !is_auto_local;
  const EvalVal kv =
      pre_kv.has_value()
          ? std::move(*pre_kv)
          : (rd.kind == ir::HvlKind::kQueue
                 ? EvalQueueIndex(design, state, h, *rd.key_expr, locals, now, rec_depth,
                                  allow_prep)
                 : EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth));

  // An X/Z index must not alias an already populated queue at index zero.
  if (rd.elem_kind == ir::HvlKind::kQueue && !kv.logic.IsKnown() &&
      (rd.kind == ir::HvlKind::kDynArray || rd.kind == ir::HvlKind::kQueue)) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64)};
  }
  const LazyInnerMeta meta =
      (create_queue || h == 0u) ? ResolveLazyInnerMeta(design, rd) : LazyInnerMeta{};
  const bool is_mid = meta.is_intermediate || force_elem_is_handle;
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
    const uint32_t qh =
        (rd.elem_kind == ir::HvlKind::kAssocArray)
            ? hvl_heap.AllocAssocArray(ew, esg, create_assoc_key_str, eh, false, offs, estr, mb,
                                       ir::HvlKind::kNone, kinds, 0u, true, e4s, std::nullopt,
                                       meta.elem_fixed_size, meta.elem_fixed_lo,
                                       meta.elem_fixed_descending)
            : hvl_heap.AllocQueue(ew, esg, estr, mb, eh, offs, 0u, ir::HvlKind::kNone, kinds, e4s);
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
      (rd.elem_kind == ir::HvlKind::kQueue || rd.elem_kind == ir::HvlKind::kAssocArray);
  const std::optional<ir::HvlKind> rhk =
      (rd.elem_kind != ir::HvlKind::kNone) ? std::optional<ir::HvlKind>(rd.elem_kind)
                                           : std::nullopt;
  const auto default_val = [&](uint32_t w, bool sg, bool four_s, bool is_str,
                               bool force_handle = false,
                               const std::optional<Logic4>& elem_def = std::nullopt) -> EvalVal {
    if (force_handle || rhk.has_value()) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false), .runtime_hvl_kind = rhk};
    }
    if (is_str) {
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
    const bool is_s = e.is_string && !rhk.has_value();
    return EvalVal{.is_string = is_s,
                   .logic = e.bits,
                   .str = rhk.has_value() ? std::string{} : e.str,
                   .runtime_hvl_kind = is_s ? std::optional<ir::HvlKind>(ir::HvlKind::kString)
                                            : rhk};
  };
  if (rd.kind == ir::HvlKind::kQueue) {
    if (const QueueSlot* q = LookupPreponedQueue(state, h, allow_prep); q != nullptr) {
      const size_t pos = kv.logic.ToU64().value_or(q->elems.size());
      if (pos < q->elems.size()) {
        const HvlValue& e = q->elems[pos];
        if (can_lazy_create && e.AsHandle() == 0u) {
          return create(*q, q->elem_string, [&](HvlValue value) {
            if (auto* mut_q = hvl_heap.GetQueue(h); mut_q != nullptr && pos < mut_q->elems.size()) {
              mut_q->elems[pos] = std::move(value);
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
  if (rd.kind == ir::HvlKind::kDynArray || rd.kind == ir::HvlKind::kFixedArrayRef) {
    if (const DynArraySlot* da = LookupPreponedDynArray(state, h, allow_prep); da != nullptr) {
      if (kv.logic.IsKnown()) {
        const auto raw_idx =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
          const HvlValue& e = da->elems[*pos];
          if (can_lazy_create && e.AsHandle() == 0u) {
            return create(*da, da->elem_string, [&](HvlValue value) {
              if (auto* da2 = hvl_heap.GetDynArray(h); da2 != nullptr && *pos < da2->elems.size()) {
                da2->elems[*pos] = std::move(value);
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
  if (rd.kind == ir::HvlKind::kAssocArray) {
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

}  // namespace svpp::sim
