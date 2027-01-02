// =============================================================================
// libs/svpp_sim/src/kernel_array_methods.cpp — IEEE 1800-2023 §7.12 Array
//                                              Locator, Ordering & Reductions
// =============================================================================

/// @file kernel_array_methods.cpp
/// @brief IEEE 1800-2023 §7.12 array locator, ordering, and reduction method evaluation.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

uint64_t NextXorshift64(uint64_t& state) noexcept {
  uint64_t x = (state != 0u) ? state : 0x9E3779B97F4A7C15ULL;
  x ^= x >> 12u;
  x ^= x << 25u;
  x ^= x >> 27u;
  state = x;
  return x * 0x2545F4914F6CDD1DULL;
}

bool KeyLessThan(const HvlValue& a, const HvlValue& b) {
  if (a.is_string || b.is_string) {
    return a.str < b.str;
  }
  const bool as_signed = a.bits.IsSigned() && b.bits.IsSigned();
  const auto cmp = CompareLogic4(a.bits, b.bits, as_signed);
  return cmp.has_value() && *cmp < 0;
}

bool KeyEquals(const HvlValue& a, const HvlValue& b) {
  if (a.is_string || b.is_string) {
    return a.str == b.str;
  }
  return EvalCaseEq(a.bits, b.bits, false).IsTrue();
}

}  // namespace

Kernel::Impl::EvalVal Kernel::Impl::EvalArrayMethodExpr(const ir::SimDesign& design,
                                                        const StateBuffer& state,
                                                        const ir::ArrayMethodIrExpr& am,
                                                        const std::vector<Logic4>& locals,
                                                        uint64_t now, uint32_t rec_depth) {
  struct ElemEntry {
    int64_t sv_index = 0;
    std::string str_key;
    HvlValue val;
  };
  std::vector<ElemEntry> items;
  bool src_elem_is_handle = false;
  bool src_elem_four_state = false;
  uint32_t src_elem_max_bound = 0u;
  ir::HvlKind src_elem_kind = ir::HvlKind::kNone;
  std::vector<uint32_t> src_elem_handle_offsets;
  std::vector<ir::HvlKind> src_elem_handle_kinds;

  ArrayId resolved_fixed = am.fixed_array;
  if (!resolved_fixed.IsValid() && am.collection_kind == ir::HvlKind::kFixedArrayRef &&
      am.collection_expr != nullptr) {
    const EvalVal cv = EvalExpr(design, state, *am.collection_expr, locals, now, rec_depth + 1);
    const auto raw = static_cast<uint32_t>(cv.logic.ToU64().value_or(0xFFFF'FFFFu));
    if (raw < design.arrays.size()) {
      resolved_fixed = ArrayId(raw);
    }
  }

  if (resolved_fixed.IsValid()) {
    const ir::SimArray& arr = design.arrays[resolved_fixed.Index()];
    src_elem_is_handle = detail::IsGcTracedHvlKind(arr.hvl_elem_kind);
    src_elem_four_state = !src_elem_is_handle && arr.elem_four_state;
    src_elem_kind = arr.hvl_elem_kind;
    src_elem_handle_offsets = arr.embedded_handle_offsets;
    const int64_t left = arr.dims.empty() ? 0 : arr.dims[0].left;
    const int64_t step = (!arr.dims.empty() && arr.dims[0].left > arr.dims[0].right) ? -1 : 1;
    items.reserve(arr.total_elems);
    for (uint32_t i = 0; i < arr.total_elems; ++i) {
      const Logic4 v = ReadArrayElemWithOverlay(state, resolved_fixed, i)
                           .value_or(Logic4::Zero(arr.elem_width, arr.elem_signed));
      items.push_back(ElemEntry{.sv_index = left + static_cast<int64_t>(i) * step,
                                .val = HvlValue::FromLogic(v)});
    }
  } else if (am.collection_expr != nullptr) {
    const EvalVal cv = EvalExpr(design, state, *am.collection_expr, locals, now, rec_depth + 1);
    const auto h = static_cast<uint32_t>(cv.logic.ToU64().value_or(0));
    const bool allow_prep = !IsAutoLocalExpr(am.collection_expr.get());
    if (auto packed_res = TryEvalPackedArrayMethod(state, am, h, allow_prep);
        packed_res.has_value()) {
      return std::move(*packed_res);
    }
    if (am.collection_kind == ir::HvlKind::kDynArray) {
      if (const auto* da = LookupPreponedDynArray(state, h, allow_prep); da != nullptr) {
        src_elem_is_handle = da->elem_is_handle;
        src_elem_four_state = da->elem_four_state;
        src_elem_max_bound = da->elem_max_bound;
        src_elem_kind = da->elem_kind;
        src_elem_handle_offsets = da->elem_handle_offsets;
        src_elem_handle_kinds = da->elem_handle_kinds;
        const size_t n = da->Size();
        items.reserve(n);
        for (size_t i = 0; i < n; ++i) {
          items.push_back(ElemEntry{.sv_index = static_cast<int64_t>(i), .val = da->Get(i)});
        }
      }
    } else if (am.collection_kind == ir::HvlKind::kAssocArray) {
      if (const auto* aa = LookupPreponedAssocArray(state, h, allow_prep); aa != nullptr) {
        src_elem_is_handle = aa->elem_is_handle;
        src_elem_four_state = aa->elem_four_state;
        src_elem_max_bound = aa->elem_max_bound;
        src_elem_kind = aa->elem_kind;
        src_elem_handle_offsets = aa->elem_handle_offsets;
        src_elem_handle_kinds = aa->elem_handle_kinds;
        if (aa->key_is_string) {
          items.reserve(aa->str_map.size());
          for (const auto& [k, v] : aa->str_map) {
            items.push_back(ElemEntry{.sv_index = 0, .str_key = k, .val = v});
          }
        } else {
          items.reserve(aa->int_map.size());
          for (const auto& [k, v] : aa->int_map) {
            items.push_back(ElemEntry{.sv_index = k, .val = v});
          }
        }
      }
    } else {
      if (const auto* q = LookupPreponedQueue(state, h, allow_prep); q != nullptr) {
        src_elem_is_handle = q->elem_is_handle;
        src_elem_four_state = q->elem_four_state;
        src_elem_max_bound = q->elem_max_bound;
        src_elem_kind = q->elem_kind;
        src_elem_handle_offsets = q->elem_handle_offsets;
        src_elem_handle_kinds = q->elem_handle_kinds;
        const size_t n = q->Size();
        items.reserve(n);
        for (size_t i = 0; i < n; ++i) {
          items.push_back(ElemEntry{.sv_index = static_cast<int64_t>(i), .val = q->Get(i)});
        }
      }
    }
  }

  const bool sync_outer = (caller_locals_for_calls_ == &locals);
  const bool outer_is_proc = sync_outer && current_proc_.IsValid() &&
                             current_proc_.Index() < procs.size() &&
                             caller_locals_for_calls_ == &procs[current_proc_.Index()].locals;
  std::vector<Logic4>* outer_non_proc =
      (sync_outer && !outer_is_proc) ? caller_locals_for_calls_ : nullptr;
  auto current_outer = [&]() -> std::vector<Logic4>* {
    if (!sync_outer) {
      return nullptr;
    }
    if (outer_is_proc) {
      return (current_proc_.IsValid() && current_proc_.Index() < procs.size())
                 ? &procs[current_proc_.Index()].locals
                 : nullptr;
    }
    return outer_non_proc;
  };
  std::vector<Logic4> eval_locals = locals;
  const size_t needed = std::max(am.item_slot, am.index_slot) + 1u;
  if (am.with_expr != nullptr && eval_locals.size() < needed) {
    eval_locals.resize(needed, Logic4::Zero(32, true));
  }

  auto eval_with = [&](const ElemEntry& e) -> EvalVal {
    if (am.with_expr == nullptr) {
      return EvalVal{.is_string = e.val.is_string, .logic = e.val.bits, .str = e.val.str};
    }
    if (auto* outer = current_outer(); outer != nullptr) {
      const size_t sync_n = std::min(outer->size(), eval_locals.size());
      for (size_t k = 0u; k < sync_n; ++k) {
        if (k != am.item_slot && k != am.index_slot) {
          eval_locals[k] = (*outer)[k];
        }
      }
    }
    eval_locals[am.item_slot] =
        e.val.is_string ? Logic4::FromU64(64u, InternLocalString(e.val.str), false) : e.val.bits;
    eval_locals[am.index_slot] = am.index_is_string
                                     ? Logic4::FromU64(64u, InternLocalString(e.str_key), false)
                                     : Logic4::FromI64(32u, e.sv_index, true);
    std::vector<Logic4>* saved_caller = caller_locals_for_calls_;
    caller_locals_for_calls_ = &eval_locals;
    EvalVal res = EvalExpr(design, state, *am.with_expr, eval_locals, now, rec_depth + 1);
    std::vector<Logic4>* live_outer = current_outer();
    caller_locals_for_calls_ = outer_is_proc ? live_outer : saved_caller;
    if (live_outer != nullptr) {
      const size_t sync_n = std::min(live_outer->size(), eval_locals.size());
      for (size_t k = 0u; k < sync_n; ++k) {
        if (k != am.item_slot && k != am.index_slot) {
          (*live_outer)[k] = eval_locals[k];
        }
      }
    }
    return res;
  };

  // Reductions (`sum`, `product`, `and`, `or`, `xor`).
  if (am.kind == ir::ArrayMethodKind::kSum || am.kind == ir::ArrayMethodKind::kProduct ||
      am.kind == ir::ArrayMethodKind::kAnd || am.kind == ir::ArrayMethodKind::kOr ||
      am.kind == ir::ArrayMethodKind::kXor) {
    if (items.empty()) {
      uint32_t rw = am.elem_width;
      bool rs = am.elem_signed;
      if (am.with_expr != nullptr) {
        const ExprTypeInfo wt = InferExprTypeInfo(design, *am.with_expr, eval_locals);
        if (wt.width > 0u) {
          rw = wt.width;
          rs = wt.is_signed;
        }
      }
      return EvalVal{.is_string = false,
                     .logic = Logic4::Zero(rw, rs),
                     .runtime_hvl_kind = ir::HvlKind::kNone};
    }
    Logic4 acc = eval_with(items[0]).logic;
    for (size_t i = 1; i < items.size(); ++i) {
      const Logic4 v = eval_with(items[i]).logic;
      if (am.kind == ir::ArrayMethodKind::kSum) {
        acc = EvalBinary(ir::IrBinaryOp::kAdd, acc, v);
      } else if (am.kind == ir::ArrayMethodKind::kProduct) {
        acc = EvalBinary(ir::IrBinaryOp::kMul, acc, v);
      } else if (am.kind == ir::ArrayMethodKind::kAnd) {
        acc = EvalBinary(ir::IrBinaryOp::kBitAnd, acc, v);
      } else if (am.kind == ir::ArrayMethodKind::kOr) {
        acc = EvalBinary(ir::IrBinaryOp::kBitOr, acc, v);
      } else {
        acc = EvalBinary(ir::IrBinaryOp::kBitXor, acc, v);
      }
    }
    return EvalVal{
        .is_string = false, .logic = std::move(acc), .runtime_hvl_kind = ir::HvlKind::kNone};
  }

  // Locators returning a queue handle (`find*`, `unique*`, `min`, `max`).
  const bool returns_index = (am.kind == ir::ArrayMethodKind::kFindIndex ||
                              am.kind == ir::ArrayMethodKind::kFindFirstIndex ||
                              am.kind == ir::ArrayMethodKind::kFindLastIndex ||
                              am.kind == ir::ArrayMethodKind::kUniqueIndex);
  const uint32_t out_h =
      returns_index
          ? (am.index_is_string ? hvl_heap.AllocQueue(64u, false, true)
                                : hvl_heap.AllocQueue(32u, true, false))
          : hvl_heap.AllocQueue(am.elem_width, am.elem_signed, am.elem_is_string, 0u,
                                src_elem_is_handle, std::move(src_elem_handle_offsets),
                                src_elem_max_bound, src_elem_kind,
                                std::move(src_elem_handle_kinds), src_elem_four_state);
  if (hvl_heap.GetQueue(out_h) == nullptr) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(64u, false),
                   .runtime_hvl_kind = ir::HvlKind::kQueue};
  }

  auto push_entry = [&](const ElemEntry& e) {
    // Re-fetch queue after eval_with(), which may allocate queues and grow the arena.
    auto* out_q = hvl_heap.GetQueue(out_h);
    if (out_q == nullptr) {
      return;
    }
    HvlValue val = returns_index
                       ? (am.index_is_string
                              ? HvlValue::FromString(e.str_key)
                              : HvlValue::FromLogic(Logic4::FromI64(32u, e.sv_index, true)))
                       : e.val;
    if (!CheckHeapBudget(out_q->PushDeltaBytes(val))) {
      return;
    }
    out_q->PushBack(std::move(val));
  };

  if (am.kind == ir::ArrayMethodKind::kFind || am.kind == ir::ArrayMethodKind::kFindIndex) {
    for (const ElemEntry& e : items) {
      if (eval_with(e).logic.IsTrue()) {
        push_entry(e);
      }
    }
  } else if (am.kind == ir::ArrayMethodKind::kFindFirst ||
             am.kind == ir::ArrayMethodKind::kFindFirstIndex) {
    for (const ElemEntry& e : items) {
      if (eval_with(e).logic.IsTrue()) {
        push_entry(e);
        break;
      }
    }
  } else if (am.kind == ir::ArrayMethodKind::kFindLast ||
             am.kind == ir::ArrayMethodKind::kFindLastIndex) {
    for (const ElemEntry& e : std::views::reverse(items)) {
      if (eval_with(e).logic.IsTrue()) {
        push_entry(e);
        break;
      }
    }
  } else if (am.kind == ir::ArrayMethodKind::kUnique ||
             am.kind == ir::ArrayMethodKind::kUniqueIndex) {
    std::vector<HvlValue> seen;
    for (const ElemEntry& e : items) {
      const EvalVal kv = eval_with(e);
      HvlValue key = kv.is_string ? HvlValue::FromString(kv.str) : HvlValue::FromLogic(kv.logic);
      const bool dup =
          std::ranges::any_of(seen, [&](const HvlValue& s) { return KeyEquals(s, key); });
      if (!dup) {
        seen.push_back(std::move(key));
        push_entry(e);
      }
    }
  } else if (am.kind == ir::ArrayMethodKind::kMin || am.kind == ir::ArrayMethodKind::kMax) {
    if (!items.empty()) {
      size_t best_idx = 0;
      EvalVal best_kv = eval_with(items[0]);
      HvlValue best_key = best_kv.is_string ? HvlValue::FromString(best_kv.str)
                                            : HvlValue::FromLogic(best_kv.logic);
      for (size_t i = 1; i < items.size(); ++i) {
        const EvalVal kv = eval_with(items[i]);
        HvlValue cur_key =
            kv.is_string ? HvlValue::FromString(kv.str) : HvlValue::FromLogic(kv.logic);
        const bool better = (am.kind == ir::ArrayMethodKind::kMin) ? KeyLessThan(cur_key, best_key)
                                                                   : KeyLessThan(best_key, cur_key);
        if (better) {
          best_idx = i;
          best_key = std::move(cur_key);
        }
      }
      push_entry(items[best_idx]);
    }
  }

  return EvalVal{.is_string = false,
                 .logic = Logic4::FromU64(64u, out_h, false),
                 .runtime_hvl_kind = ir::HvlKind::kQueue};
}

void Kernel::Impl::ExecArrayMethodStmt(const ir::SimDesign& design, StateBuffer& state,
                                       const ir::ArrayMethodIrStmt& am, std::vector<Logic4>& locals,
                                       uint64_t now, uint32_t rec_depth) {
  if (IsConstRefExpr(am.collection_expr.get())) {
    return;
  }
  std::vector<HvlValue> elems;
  uint32_t handle = 0u;
  int64_t fixed_left = 0;
  int64_t fixed_step = 1;

  ArrayId resolved_fixed = am.fixed_array;
  if (!resolved_fixed.IsValid() && am.collection_kind == ir::HvlKind::kFixedArrayRef &&
      am.collection_expr != nullptr) {
    const EvalVal cv = EvalExpr(design, state, *am.collection_expr, locals, now, rec_depth + 1);
    const auto raw = static_cast<uint32_t>(cv.logic.ToU64().value_or(0xFFFF'FFFFu));
    if (raw < design.arrays.size()) {
      resolved_fixed = ArrayId(raw);
    }
  }

  if (resolved_fixed.IsValid()) {
    const ir::SimArray& arr = design.arrays[resolved_fixed.Index()];
    fixed_left = arr.dims.empty() ? 0 : arr.dims[0].left;
    fixed_step = (!arr.dims.empty() && arr.dims[0].left > arr.dims[0].right) ? -1 : 1;
    elems.reserve(arr.total_elems);
    for (uint32_t i = 0; i < arr.total_elems; ++i) {
      elems.push_back(
          HvlValue::FromLogic(ReadArrayElemWithOverlay(state, resolved_fixed, i)
                                  .value_or(Logic4::Zero(arr.elem_width, arr.elem_signed))));
    }
  } else if (am.collection_expr != nullptr) {
    const EvalVal cv = EvalExpr(design, state, *am.collection_expr, locals, now, rec_depth + 1);
    handle = static_cast<uint32_t>(cv.logic.ToU64().value_or(0));
    const bool direct_op =
        am.with_expr == nullptr &&
        (am.kind == ir::ArrayMethodKind::kReverse || am.kind == ir::ArrayMethodKind::kSort ||
         am.kind == ir::ArrayMethodKind::kRsort);
    if (am.collection_kind == ir::HvlKind::kDynArray) {
      if (auto* da = hvl_heap.GetDynArray(handle); da != nullptr) {
        if (direct_op && da->IsPacked()) {
          if (da->Size() > 1u) {
            if (am.kind == ir::ArrayMethodKind::kReverse) {
              da->Reverse();
            } else {
              da->SortInPlace(am.kind == ir::ArrayMethodKind::kRsort);
            }
          }
          return;
        }
        elems = da->SnapshotBoxed();
      }
    } else if (am.collection_kind == ir::HvlKind::kQueue) {
      if (auto* q = hvl_heap.GetQueue(handle); q != nullptr) {
        if (direct_op && q->IsPacked()) {
          if (q->Size() > 1u) {
            if (am.kind == ir::ArrayMethodKind::kReverse) {
              q->Reverse();
            } else {
              q->SortInPlace(am.kind == ir::ArrayMethodKind::kRsort);
            }
          }
          return;
        }
        elems = q->SnapshotBoxed();
      }
    }
  }

  if (elems.size() <= 1u) {
    return;
  }

  if (am.kind == ir::ArrayMethodKind::kReverse) {
    std::ranges::reverse(elems);
  } else if (am.kind == ir::ArrayMethodKind::kShuffle) {
    uint64_t& rng = ActivePrngState(current_proc_);
    for (size_t i = elems.size() - 1u; i > 0u; --i) {
      const auto j = static_cast<size_t>(NextXorshift64(rng) % (i + 1u));
      std::swap(elems[i], elems[j]);
    }
  } else if (am.kind == ir::ArrayMethodKind::kSort || am.kind == ir::ArrayMethodKind::kRsort) {
    const size_t needed = std::max(am.item_slot, am.index_slot) + 1u;
    if (am.with_expr != nullptr && locals.size() < needed) {
      locals.resize(needed, Logic4::Zero(32, true));
    }
    const Logic4 saved_item = (am.with_expr != nullptr) ? locals[am.item_slot] : Logic4::Zero(1);
    const Logic4 saved_idx = (am.with_expr != nullptr) ? locals[am.index_slot] : Logic4::Zero(1);
    struct KeyedElem {
      HvlValue elem;
      HvlValue key;
    };
    std::vector<KeyedElem> keyed;
    keyed.reserve(elems.size());
    for (size_t i = 0; i < elems.size(); ++i) {
      HvlValue key = elems[i];
      if (am.with_expr != nullptr) {
        locals[am.item_slot] = elems[i].is_string
                                   ? Logic4::FromU64(64u, InternLocalString(elems[i].str), false)
                                   : elems[i].bits;
        locals[am.index_slot] =
            Logic4::FromI64(32u, fixed_left + static_cast<int64_t>(i) * fixed_step, true);
        const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &locals);
        const EvalVal kv = EvalExpr(design, state, *am.with_expr, locals, now, rec_depth + 1);
        key = kv.is_string ? HvlValue::FromString(kv.str) : HvlValue::FromLogic(kv.logic);
      }
      keyed.push_back(KeyedElem{.elem = std::move(elems[i]), .key = std::move(key)});
    }
    if (am.with_expr != nullptr) {
      locals[am.item_slot] = saved_item;
      locals[am.index_slot] = saved_idx;
    }
    const bool desc = (am.kind == ir::ArrayMethodKind::kRsort);
    std::ranges::stable_sort(keyed, [desc](const KeyedElem& a, const KeyedElem& b) {
      return desc ? KeyLessThan(b.key, a.key) : KeyLessThan(a.key, b.key);
    });
    for (size_t i = 0; i < keyed.size(); ++i) {
      elems[i] = std::move(keyed[i].elem);
    }
  }

  // Write reordered elements back in-place.
  if (resolved_fixed.IsValid()) {
    for (uint32_t i = 0; i < static_cast<uint32_t>(elems.size()); ++i) {
      CommitArrayWrite(state, resolved_fixed, i, elems[i].bits);
    }
  } else if (am.collection_kind == ir::HvlKind::kDynArray) {
    if (auto* da = hvl_heap.GetDynArray(handle); da != nullptr) {
      const uint64_t old_b = da->ElemBytes();
      da->AssignFromBoxed(std::move(elems));
      if (!hvl_heap.AdjustSlotBytes(old_b, da->ElemBytes())) {
        ReportHeapLimitIfExceeded();
      }
    }
  } else if (am.collection_kind == ir::HvlKind::kQueue) {
    if (auto* q = hvl_heap.GetQueue(handle); q != nullptr) {
      const uint64_t old_b = q->ElemBytes();
      q->AssignFromBoxed(std::move(elems));
      if (!hvl_heap.AdjustSlotBytes(old_b, q->ElemBytes())) {
        ReportHeapLimitIfExceeded();
      }
    }
  }
}

std::optional<uint32_t> Kernel::Impl::EvalArrayPrefixLinear(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimArray& arr,
    const std::vector<ir::IrExprPtr>& idx_exprs, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  uint32_t linear = 0u;
  for (size_t d = 0u; d < idx_exprs.size(); ++d) {
    if (idx_exprs[d] == nullptr || d >= arr.dims.size()) {
      return std::nullopt;
    }
    const EvalVal iv = EvalExpr(design, state, *idx_exprs[d], locals, now, rec_depth);
    if (!iv.logic.IsKnown()) {
      return std::nullopt;
    }
    const auto idx_i64 =
        static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
    const auto norm = arr.NormalizeIndex(d, idx_i64);
    if (!norm.has_value()) {
      return std::nullopt;
    }
    linear = linear * arr.dims[d].count + *norm;
  }
  return linear;
}

Kernel::Impl::EvalVal Kernel::Impl::MaterializeSimArrayAsDynArray(
    const ir::SimDesign& design, const StateBuffer& state, const ir::ArrayReadExpr& ar,
    const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth) {
  const auto null_da = []() {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(64u, false),
                   .runtime_hvl_kind = ir::HvlKind::kDynArray};
  };
  const ArrayId ra = ResolveActiveArray(ar.array);
  if (!ra.IsValid() || ra.Index() >= design.arrays.size()) {
    return null_da();
  }
  const ir::SimArray& arr = design.arrays[ra.Index()];
  const size_t ndims = arr.dims.size();
  if (ndims == 0u || ar.indices.size() >= ndims) {
    return null_da();
  }
  const auto prefix =
      EvalArrayPrefixLinear(design, state, arr, ar.indices, locals, now, rec_depth);
  if (!prefix.has_value()) {
    return null_da();
  }
  const size_t start_dim = ar.indices.size();
  const bool is_live_state = (owner_kernel_ != nullptr && &state == &owner_kernel_->state_);
  const bool is_preponed_state = (&state == &preponed_state);
  const bool can_cache = (sva_read_overlay_ == nullptr) && (xprop_overlay_ == nullptr) &&
                         (sva_history_shift_ == 0u) && (is_live_state || is_preponed_state);
  const uint64_t slice_key = MakeSimArraySliceKey(static_cast<uint32_t>(start_dim), *prefix);
  if (can_cache) {
    auto& cache = is_preponed_state ? sim_array_aux_view_handles_ : sim_array_view_handles_;
    if (ra.Index() < cache.size()) {
      if (const auto it = cache[ra.Index()].find(slice_key);
          it != cache[ra.Index()].end() && it->second != 0u &&
          hvl_heap.IsDynArrayAlive(it->second)) {
        return EvalVal{.is_string = false,
                       .logic = Logic4::FromU64(64u, it->second, false),
                       .runtime_hvl_kind = ir::HvlKind::kDynArray};
      }
    }
  }
  const bool leaf_is_handle = detail::IsGcTracedHvlKind(arr.hvl_elem_kind);
  const auto build_slice = [&](auto&& self, size_t d, uint32_t lin_prefix) -> uint32_t {
    const bool is_leaf = (d + 1u == ndims);
    const ir::ArrayDimInfo& dim = arr.dims[d];
    const int64_t lo = std::min(dim.left, dim.right);
    const bool desc = (dim.left > dim.right);
    const uint32_t ew = is_leaf ? arr.elem_width : 64u;
    const bool esg = is_leaf ? arr.elem_signed : false;
    const bool e4s = is_leaf && !leaf_is_handle && arr.elem_four_state;
    const bool eh = !is_leaf || leaf_is_handle;
    const ir::HvlKind ek = is_leaf ? arr.hvl_elem_kind : ir::HvlKind::kDynArray;
    const std::vector<uint32_t> offs =
        is_leaf ? arr.embedded_handle_offsets : std::vector<uint32_t>{};
    const uint32_t h = hvl_heap.AllocDynArray(ew, esg, false, dim.count, e4s, lo, desc, eh, offs,
                                              0u, ek, {});
    if (h == 0u) {
      ReportHeapLimitIfExceeded();
      return 0u;
    }
    if (is_leaf) {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (uint32_t i = 0u; i < dim.count && i < da->Size(); ++i) {
          const uint32_t lin = lin_prefix * dim.count + i;
          const std::optional<Logic4> ov =
              (xprop_overlay_ != nullptr) ? ReadXPropOverlayArr(ra, lin) : std::nullopt;
          const Logic4 v = ov.has_value()
                               ? *ov
                               : ReadArrayElemWithOverlay(state, ra, lin).value_or(arr.elem_init);
          da->Set(i, HvlValue::FromLogic(v));
        }
      }
    } else {
      for (uint32_t i = 0u; i < dim.count; ++i) {
        const uint32_t ch = self(self, d + 1u, lin_prefix * dim.count + i);
        if (ch == 0u) {
          return 0u;
        }
        if (auto* da = hvl_heap.GetDynArray(h); da != nullptr && i < da->Size()) {
          da->Set(i, HvlValue::FromHandle(ch));
        }
      }
    }
    return h;
  };
  const uint32_t sub_h = build_slice(build_slice, start_dim, *prefix);
  if (sub_h == 0u) {
    return null_da();
  }
  if (can_cache) {
    auto& cache = is_preponed_state ? sim_array_aux_view_handles_ : sim_array_view_handles_;
    if (cache.size() <= ra.Index()) {
      cache.resize(ra.Index() + 1u);
    }
    cache[ra.Index()][slice_key] = sub_h;
  }
  return EvalVal{.is_string = false,
                 .logic = Logic4::FromU64(64u, sub_h, false),
                 .runtime_hvl_kind = ir::HvlKind::kDynArray};
}

void Kernel::Impl::WriteContainerHandleToSimArray(const ir::SimDesign& design, StateBuffer& state,
                                                  ArrayId ra, size_t start_dim,
                                                  uint32_t prefix_linear, const Logic4& src_handle,
                                                  ir::HvlKind src_hvl_kind) {
  if (!ra.IsValid() || ra.Index() >= design.arrays.size()) {
    return;
  }
  const ir::SimArray& arr = design.arrays[ra.Index()];
  if (start_dim >= arr.dims.size()) {
    return;
  }
  const bool leaf_is_container =
      (arr.hvl_elem_kind == ir::HvlKind::kQueue || arr.hvl_elem_kind == ir::HvlKind::kDynArray ||
       arr.hvl_elem_kind == ir::HvlKind::kAssocArray);
  const auto write_dim = [&](auto&& rec, size_t d, uint32_t lin_prefix, uint32_t h,
                             ir::HvlKind ck) -> void {
    if (h == 0u) {
      return;
    }
    const QueueSlot* q = (ck == ir::HvlKind::kQueue) ? hvl_heap.GetQueue(h) : nullptr;
    const DynArraySlot* da = (q == nullptr) ? hvl_heap.GetDynArray(h) : nullptr;
    if (q == nullptr && da == nullptr && ck != ir::HvlKind::kQueue) {
      q = hvl_heap.GetQueue(h);
    }
    const size_t src_n = (q != nullptr) ? q->Size() : (da != nullptr ? da->Size() : 0u);
    const uint32_t count = static_cast<uint32_t>(std::min<size_t>(arr.dims[d].count, src_n));
    const bool is_leaf = (d + 1u == arr.dims.size());
    const ir::HvlKind raw_ek =
        (q != nullptr) ? q->elem_kind : (da != nullptr ? da->elem_kind : ir::HvlKind::kNone);
    const ir::HvlKind child_ck =
        (raw_ek == ir::HvlKind::kQueue || raw_ek == ir::HvlKind::kDynArray)
            ? raw_ek
            : ir::HvlKind::kDynArray;
    const std::vector<uint32_t> src_offs =
        (q != nullptr) ? q->elem_handle_offsets
                       : (da != nullptr ? da->elem_handle_offsets : std::vector<uint32_t>{});
    const std::vector<ir::HvlKind> src_kinds =
        (q != nullptr) ? q->elem_handle_kinds
                       : (da != nullptr ? da->elem_handle_kinds : std::vector<ir::HvlKind>{});
    // Snapshot elements before any `CloneContainerIfNeeded` that may grow `hvl_heap`.
    std::vector<HvlValue> snap;
    snap.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
      snap.push_back((q != nullptr) ? q->Get(i) : da->Get(i));
    }
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t lin = lin_prefix * arr.dims[d].count + i;
      if (is_leaf) {
        Logic4 val;
        if (arr.hvl_elem_kind == ir::HvlKind::kString && snap[i].is_string) {
          val = Logic4::FromU64(64u, InternLocalString(snap[i].str), false);
        } else if (leaf_is_container) {
          val = CloneContainerIfNeeded(arr.hvl_elem_kind, raw_ek, snap[i].bits);
        } else {
          val = ResizeForAssign(snap[i].bits, arr.elem_width, arr.elem_signed);
          if (!arr.elem_four_state) {
            val = val.ToTwoState();
          }
          if (arr.hvl_elem_kind == ir::HvlKind::kNone && !src_kinds.empty() && !src_offs.empty()) {
            val = CloneEmbeddedStructContainers(val, src_offs, src_kinds);
          }
        }
        CommitArrayWrite(state, ra, lin, val);
      } else {
        rec(rec, d + 1u, lin, snap[i].AsHandle(), child_ck);
      }
    }
  };
  write_dim(write_dim, start_dim, prefix_linear,
            static_cast<uint32_t>(src_handle.ToU64().value_or(0)), src_hvl_kind);
}

bool Kernel::Impl::WriteContainerToSimArray(const ir::SimDesign& design, StateBuffer& state,
                                            ArrayId ra, const std::vector<ir::IrExprPtr>& indices,
                                            const Logic4& src_handle, ir::HvlKind src_hvl_kind,
                                            const std::vector<Logic4>& locals, uint64_t now,
                                            uint32_t rec_depth) {
  if (!ra.IsValid() || ra.Index() >= design.arrays.size()) {
    return false;
  }
  const ir::SimArray& arr = design.arrays[ra.Index()];
  if (indices.size() >= arr.dims.size()) {
    return false;
  }
  const auto prefix = EvalArrayPrefixLinear(design, state, arr, indices, locals, now, rec_depth);
  if (!prefix.has_value()) {
    return true;
  }
  WriteContainerHandleToSimArray(design, state, ra, indices.size(), *prefix, src_handle,
                                 src_hvl_kind);
  return true;
}

void Kernel::Impl::ScheduleNbaContainerToSimArray(const ir::SimDesign& design,
                                                  const StateBuffer& state, ArrayId ra,
                                                  const std::vector<ir::IrExprPtr>& indices,
                                                  const Logic4& src_handle,
                                                  ir::HvlKind src_hvl_kind,
                                                  const std::vector<Logic4>& locals, uint64_t now,
                                                  std::vector<NbaArrayWrite>& arr_q) {
  if (!ra.IsValid() || ra.Index() >= design.arrays.size()) {
    return;
  }
  const ir::SimArray& arr = design.arrays[ra.Index()];
  if (indices.size() >= arr.dims.size()) {
    return;
  }
  const auto prefix = EvalArrayPrefixLinear(design, state, arr, indices, locals, now, 0u);
  if (!prefix.has_value()) {
    return;
  }
  const bool leaf_is_container =
      (arr.hvl_elem_kind == ir::HvlKind::kQueue || arr.hvl_elem_kind == ir::HvlKind::kDynArray ||
       arr.hvl_elem_kind == ir::HvlKind::kAssocArray);
  const auto sched_dim = [&](auto&& rec, size_t d, uint32_t lin_prefix, uint32_t h,
                             ir::HvlKind ck) -> void {
    if (h == 0u) {
      return;
    }
    const QueueSlot* q = (ck == ir::HvlKind::kQueue) ? hvl_heap.GetQueue(h) : nullptr;
    const DynArraySlot* da = (q == nullptr) ? hvl_heap.GetDynArray(h) : nullptr;
    if (q == nullptr && da == nullptr && ck != ir::HvlKind::kQueue) {
      q = hvl_heap.GetQueue(h);
    }
    const size_t src_n = (q != nullptr) ? q->Size() : (da != nullptr ? da->Size() : 0u);
    const uint32_t count = static_cast<uint32_t>(std::min<size_t>(arr.dims[d].count, src_n));
    const bool is_leaf = (d + 1u == arr.dims.size());
    const ir::HvlKind raw_ek =
        (q != nullptr) ? q->elem_kind : (da != nullptr ? da->elem_kind : ir::HvlKind::kNone);
    const ir::HvlKind child_ck =
        (raw_ek == ir::HvlKind::kQueue || raw_ek == ir::HvlKind::kDynArray)
            ? raw_ek
            : ir::HvlKind::kDynArray;
    const std::vector<uint32_t> src_offs =
        (q != nullptr) ? q->elem_handle_offsets
                       : (da != nullptr ? da->elem_handle_offsets : std::vector<uint32_t>{});
    const std::vector<ir::HvlKind> src_kinds =
        (q != nullptr) ? q->elem_handle_kinds
                       : (da != nullptr ? da->elem_handle_kinds : std::vector<ir::HvlKind>{});
    std::vector<HvlValue> snap;
    snap.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
      snap.push_back((q != nullptr) ? q->Get(i) : da->Get(i));
    }
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t lin = lin_prefix * arr.dims[d].count + i;
      if (is_leaf) {
        Logic4 val;
        if (arr.hvl_elem_kind == ir::HvlKind::kString && snap[i].is_string) {
          val = Logic4::FromU64(64u, InternLocalString(snap[i].str), false);
        } else if (leaf_is_container) {
          val = CloneContainerIfNeeded(arr.hvl_elem_kind, raw_ek, snap[i].bits);
        } else {
          val = ResizeForAssign(snap[i].bits, arr.elem_width, arr.elem_signed);
          if (!arr.elem_four_state) {
            val = val.ToTwoState();
          }
          if (arr.hvl_elem_kind == ir::HvlKind::kNone && !src_kinds.empty() && !src_offs.empty()) {
            val = CloneEmbeddedStructContainers(val, src_offs, src_kinds);
          }
        }
        if (xprop_overlay_ != nullptr) {
          RecordXPropOverlayArrWrite(design, state, ra, lin, val, std::nullopt, 0u, true);
        } else {
          arr_q.push_back(NbaArrayWrite{.arr = ra, .linear_idx = lin, .value = std::move(val)});
        }
      } else {
        rec(rec, d + 1u, lin, snap[i].AsHandle(), child_ck);
      }
    }
  };
  sched_dim(sched_dim, indices.size(), *prefix,
            static_cast<uint32_t>(src_handle.ToU64().value_or(0)), src_hvl_kind);
}

}  // namespace svpp::sim
