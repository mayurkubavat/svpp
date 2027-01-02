// =============================================================================
// kernel_hvl_lit_marshal.cpp — Packed Collection Literals, Marshaling & Copy-Out
// =============================================================================

/// @file kernel_hvl_lit_marshal.cpp
/// @brief Implements unboxed 2-state packed fast paths and boxed fallbacks for
///        `EvalCollectionLit` (`'{...}` / `{a, b}`), `MarshalFixedArrayToContainer`,
///        and `CommitCapturedContainerElemOut`.

#include <algorithm>
#include <cstdint>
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

namespace {

[[nodiscard]] ir::HvlKind InnerSeqKind(const ir::LocalSlotMeta& slot_meta,
                                       bool is_first_inner) noexcept {
  if (is_first_inner && (slot_meta.hvl_elem_kind == ir::HvlKind::kQueue ||
                         slot_meta.hvl_elem_kind == ir::HvlKind::kDynArray)) {
    return slot_meta.hvl_elem_kind;
  }
  return ir::HvlKind::kDynArray;
}

[[nodiscard]] bool ExprIsPureLitPart(const ir::IrExpr* expr, uint32_t depth = 0u) noexcept {
  if (expr == nullptr || depth >= 16u) {
    return false;
  }
  return std::visit(
      [depth](const auto& nd) -> bool {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr> || std::is_same_v<T, ir::StringConstExpr> ||
                      std::is_same_v<T, ir::SignalReadExpr> ||
                      std::is_same_v<T, ir::LocalReadExpr> || std::is_same_v<T, ir::ThisIrExpr> ||
                      std::is_same_v<T, ir::NullIrExpr> || std::is_same_v<T, ir::DollarIrExpr> ||
                      std::is_same_v<T, ir::ScopeHandleIrExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          return nd.incdec_lval == nullptr && ExprIsPureLitPart(nd.operand.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          return ExprIsPureLitPart(nd.lhs.get(), depth + 1u) &&
                 ExprIsPureLitPart(nd.rhs.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          return ExprIsPureLitPart(nd.operand.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return ExprIsPureLitPart(nd.base.get(), depth + 1u) &&
                 (nd.lsb_expr == nullptr || ExprIsPureLitPart(nd.lsb_expr.get(), depth + 1u));
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          return ExprIsPureLitPart(nd.obj_expr.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          return std::ranges::all_of(nd.indices, [depth](const ir::IrExprPtr& e) noexcept {
            return ExprIsPureLitPart(e.get(), depth + 1u);
          });
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          return (nd.handle_expr == nullptr ||
                  ExprIsPureLitPart(nd.handle_expr.get(), depth + 1u)) &&
                 ExprIsPureLitPart(nd.key_expr.get(), depth + 1u);
        } else {
          return false;
        }
      },
      expr->node);
}

[[nodiscard]] bool AllPartsArePure(const std::vector<ir::IrExprPtr>& parts) noexcept {
  return std::ranges::all_of(parts, [](const ir::IrExprPtr& p) noexcept {
    return p == nullptr || ExprIsPureLitPart(p.get());
  });
}

}  // namespace

// =============================================================================
// 1. Collection Literals & Unpacked Concatenation (`EvalCollectionLit`)
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalCollectionLit(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::CollectionLitIrExpr& clit,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  bool elem_is_handle = clit.elem_is_handle || detail::IsGcTracedHvlKind(clit.elem_kind);
  ir::HvlKind elem_kind = clit.elem_kind;
  std::vector<uint32_t> elem_offs = clit.elem_handle_offsets;
  std::vector<ir::HvlKind> elem_kinds = clit.elem_handle_kinds;

  const PackedElemKind lit_pkind = ComputePackedElemKind(
      clit.elem_width, clit.elem_four_state, clit.elem_is_string, elem_is_handle, elem_kind,
      !elem_offs.empty());
  const bool is_seq_target =
      (clit.kind == ir::HvlKind::kDynArray || clit.kind == ir::HvlKind::kQueue);

  // Fast path A: non-concat packed 2-state literal (`'{1, 2, 3}`).
  if (is_seq_target && !clit.is_concat && lit_pkind != PackedElemKind::kBoxed) {
    std::vector<uint64_t> raw_vals;
    raw_vals.reserve(clit.elems.size());
    bool saw_string = false;
    std::vector<HvlValue> spill_vals;
    for (const ir::IrExprPtr& e : clit.elems) {
      const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1, clit.elem_width);
      if (ev.is_string) {
        if (!saw_string) {
          saw_string = true;
          spill_vals.reserve(clit.elems.size());
          for (uint64_t rv : raw_vals) {
            spill_vals.push_back(
                HvlValue::FromLogic(Logic4::FromU64(clit.elem_width, rv, clit.elem_signed)));
          }
        }
        spill_vals.push_back(HvlValue::FromString(ev.str));
      } else if (saw_string) {
        spill_vals.push_back(
            HvlValue::FromLogic(ResizeForAssign(ev.logic, clit.elem_width, clit.elem_signed)));
      } else {
        raw_vals.push_back(PackLogicToU64(ev.logic, clit.elem_width));
      }
    }
    if (!saw_string) {
      const uint64_t need_bytes =
          static_cast<uint64_t>(raw_vals.size()) * PackedElemStrideBytes(lit_pkind);
      if (!CheckHeapBudget(need_bytes)) {
        return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
      }
      uint32_t h = 0u;
      if (clit.kind == ir::HvlKind::kDynArray) {
        h = hvl_heap.AllocDynArray(clit.elem_width, clit.elem_signed, false, 0u, false);
        if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
          da->Reserve(raw_vals.size());
          for (uint64_t rv : raw_vals) {
            da->PushBackU64(rv);
          }
        } else {
          hvl_heap.ReleaseBytes(need_bytes);
          ReportHeapLimitIfExceeded();
        }
      } else {
        h = hvl_heap.AllocQueue(clit.elem_width, clit.elem_signed, false, 0u);
        if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
          q->Reserve(raw_vals.size());
          for (uint64_t rv : raw_vals) {
            q->PushBackU64(rv);
          }
        } else {
          hvl_heap.ReleaseBytes(need_bytes);
          ReportHeapLimitIfExceeded();
        }
      }
      return EvalVal{.is_string = false,
                     .is_fresh_temp_container = (clit.kind == ir::HvlKind::kDynArray && h != 0u),
                     .logic = Logic4::FromU64(64u, h, false),
                     .runtime_hvl_kind = clit.kind};
    }
    uint32_t h = 0u;
    if (clit.kind == ir::HvlKind::kDynArray) {
      h = hvl_heap.AllocDynArray(clit.elem_width, clit.elem_signed, true, 0u, false);
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        da->AssignFromBoxed(std::move(spill_vals));
        if (!CheckHeapBudget(da->ElemBytes())) {
          da->Clear();
          return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
        }
      } else {
        ReportHeapLimitIfExceeded();
      }
    } else {
      h = hvl_heap.AllocQueue(clit.elem_width, clit.elem_signed, true, 0u);
      if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        q->AssignFromBoxed(std::move(spill_vals));
        if (!CheckHeapBudget(q->ElemBytes())) {
          q->Clear();
          return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
        }
      } else {
        ReportHeapLimitIfExceeded();
      }
    }
    return EvalVal{.is_string = false,
                   .is_fresh_temp_container = (clit.kind == ir::HvlKind::kDynArray && h != 0u),
                   .logic = Logic4::FromU64(64u, h, false),
                   .runtime_hvl_kind = clit.kind};
  }

  // Fast path B: pure unpacked concat `{q, x}` / `{da1, da2}` into packed 2-state target.
  if (is_seq_target && clit.is_concat && lit_pkind != PackedElemKind::kBoxed &&
      AllPartsArePure(clit.elems)) {
    struct ConcatPiece {
      enum class Kind : uint8_t { kScalar, kQueue, kDynArray, kSimArray };
      Kind kind = Kind::kScalar;
      uint64_t scalar = 0u;
      uint32_t handle = 0u;
      ArrayId arr = ArrayId::Invalid();
    };
    std::vector<ConcatPiece> pieces;
    pieces.reserve(clit.elems.size());
    size_t total_count = 0u;
    bool all_packable = true;
    for (const ir::IrExprPtr& e : clit.elems) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e->node);
          ar != nullptr && ar->indices.empty()) {
        const ArrayId ra = ResolveActiveArray(ar->array);
        const auto& arr = design.arrays[ra.Index()];
        if (detail::IsGcTracedHvlKind(arr.hvl_elem_kind) || !arr.embedded_handle_offsets.empty()) {
          all_packable = false;
          break;
        }
        pieces.push_back(ConcatPiece{.kind = ConcatPiece::Kind::kSimArray, .arr = ra});
        total_count += arr.total_elems;
        continue;
      }
      const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1, clit.elem_width);
      const auto kind = ResolveReceiverHvlKind(design, ev, *e);
      if (kind == ir::HvlKind::kQueue) {
        const auto handle = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (const auto* q = hvl_heap.GetQueue(handle); q != nullptr) {
          if (!q->IsPacked() || q->elem_is_handle || q->elem_kind != ir::HvlKind::kNone ||
              !q->elem_handle_offsets.empty()) {
            all_packable = false;
            break;
          }
          pieces.push_back(ConcatPiece{.kind = ConcatPiece::Kind::kQueue, .handle = handle});
          total_count += q->Size();
        }
      } else if (kind == ir::HvlKind::kDynArray) {
        const auto handle = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (const auto* da = hvl_heap.GetDynArray(handle); da != nullptr) {
          if (!da->IsPacked() || da->elem_is_handle || da->elem_kind != ir::HvlKind::kNone ||
              !da->elem_handle_offsets.empty()) {
            all_packable = false;
            break;
          }
          pieces.push_back(ConcatPiece{.kind = ConcatPiece::Kind::kDynArray, .handle = handle});
          total_count += da->Size();
        }
      } else if (ev.is_string) {
        all_packable = false;
        break;
      } else {
        pieces.push_back(ConcatPiece{.kind = ConcatPiece::Kind::kScalar,
                                     .scalar = PackLogicToU64(ev.logic, clit.elem_width)});
        ++total_count;
      }
    }
    if (all_packable) {
      const uint64_t need_bytes =
          static_cast<uint64_t>(total_count) * PackedElemStrideBytes(lit_pkind);
      if (!CheckHeapBudget(need_bytes)) {
        return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
      }
      auto fill_target = [&](auto* dst) {
        dst->Reserve(total_count);
        for (const ConcatPiece& pc : pieces) {
          if (pc.kind == ConcatPiece::Kind::kQueue) {
            if (const auto* sq = hvl_heap.GetQueue(pc.handle); sq != nullptr) {
              dst->AppendPackedFrom(*sq);
            }
          } else if (pc.kind == ConcatPiece::Kind::kDynArray) {
            if (const auto* sda = hvl_heap.GetDynArray(pc.handle); sda != nullptr) {
              dst->AppendPackedFrom(*sda);
            }
          } else if (pc.kind == ConcatPiece::Kind::kSimArray) {
            const auto& arr = design.arrays[pc.arr.Index()];
            for (uint32_t i = 0u; i < arr.total_elems; ++i) {
              const Logic4 av = ReadArrayElemWithOverlay(state, pc.arr, i).value_or(arr.elem_init);
              dst->PushBackU64(PackLogicToU64(av, clit.elem_width));
            }
          } else {
            dst->PushBackU64(pc.scalar);
          }
        }
      };
      uint32_t h = 0u;
      if (clit.kind == ir::HvlKind::kDynArray) {
        h = hvl_heap.AllocDynArray(clit.elem_width, clit.elem_signed, false, 0u, false);
        if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
          fill_target(da);
        } else {
          hvl_heap.ReleaseBytes(need_bytes);
          ReportHeapLimitIfExceeded();
        }
      } else {
        h = hvl_heap.AllocQueue(clit.elem_width, clit.elem_signed, false, 0u);
        if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
          fill_target(q);
        } else {
          hvl_heap.ReleaseBytes(need_bytes);
          ReportHeapLimitIfExceeded();
        }
      }
      return EvalVal{.is_string = false,
                     .is_fresh_temp_container = (clit.kind == ir::HvlKind::kDynArray && h != 0u),
                     .logic = Logic4::FromU64(64u, h, false),
                     .runtime_hvl_kind = clit.kind};
    }
  }

  // General boxed / associative / nested-container path.
  std::vector<HvlValue> vals;
  vals.reserve(clit.elems.size());
  const auto append_logic = [&](const Logic4& bits) {
    vals.push_back(HvlValue::FromLogic(ResizeForAssign(bits, clit.elem_width, clit.elem_signed)));
  };
  const auto append_seq_vals = [&](const auto& seq) {
    for (size_t i = 0u; i < seq.Size(); ++i) {
      const HvlValue value = seq.Get(i);
      if (value.is_string) {
        vals.push_back(value);
      } else {
        append_logic(value.bits);
      }
    }
  };
  for (const ir::IrExprPtr& e : clit.elems) {
    if (clit.is_concat) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e->node);
          ar != nullptr && ar->indices.empty()) {
        const ArrayId ra = ResolveActiveArray(ar->array);
        const auto& arr = design.arrays[ra.Index()];
        if (detail::IsGcTracedHvlKind(arr.hvl_elem_kind)) elem_is_handle = true;
        if (elem_kind == ir::HvlKind::kNone && arr.hvl_elem_kind != ir::HvlKind::kNone) {
          elem_kind = arr.hvl_elem_kind;
        }
        if (elem_offs.empty() && !arr.embedded_handle_offsets.empty()) {
          elem_offs = arr.embedded_handle_offsets;
        }
        for (uint32_t i = 0; i < arr.total_elems; ++i) {
          append_logic(ReadArrayElemWithOverlay(state, ra, i).value_or(arr.elem_init));
        }
        continue;
      }
      const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1, clit.elem_width);
      const auto kind = ResolveReceiverHvlKind(design, ev, *e);
      if (kind == ir::HvlKind::kQueue || kind == ir::HvlKind::kDynArray) {
        const auto handle = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (kind == ir::HvlKind::kQueue) {
          if (const auto* q = hvl_heap.GetQueue(handle)) {
            elem_is_handle = elem_is_handle || q->elem_is_handle;
            if (elem_kind == ir::HvlKind::kNone && q->elem_kind != ir::HvlKind::kNone) {
              elem_kind = q->elem_kind;
            }
            if (elem_offs.empty() && !q->elem_handle_offsets.empty()) {
              elem_offs = q->elem_handle_offsets;
              elem_kinds = q->elem_handle_kinds;
            }
            append_seq_vals(*q);
          }
        } else if (const auto* da = hvl_heap.GetDynArray(handle)) {
          elem_is_handle = elem_is_handle || da->elem_is_handle;
          if (elem_kind == ir::HvlKind::kNone && da->elem_kind != ir::HvlKind::kNone) {
            elem_kind = da->elem_kind;
          }
          if (elem_offs.empty() && !da->elem_handle_offsets.empty()) {
            elem_offs = da->elem_handle_offsets;
            elem_kinds = da->elem_handle_kinds;
          }
          append_seq_vals(*da);
        }
        continue;
      }
      if (clit.elem_is_string || ev.is_string) {
        vals.push_back(HvlValue::FromString(ev.str));
      } else {
        append_logic(ev.logic);
      }
      continue;
    }
    const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1, clit.elem_width);
    if (clit.elem_is_string || ev.is_string) {
      vals.push_back(HvlValue::FromString(ev.str));
    } else if (clit.elem_kind == ir::HvlKind::kQueue || clit.elem_kind == ir::HvlKind::kDynArray ||
               clit.elem_kind == ir::HvlKind::kAssocArray) {
      vals.push_back(HvlValue::FromLogic(CloneContainerIfNeeded(
          clit.elem_kind, ResolveReceiverHvlKind(design, ev, *e), ev.logic, 0u, std::nullopt, 0u,
          clit.elem_four_state ? std::optional<bool>(true) : std::nullopt)));
    } else if (!clit.elem_handle_kinds.empty()) {
      vals.push_back(PrepareContainerElemWrite(clit.elem_kind, 0u, clit.elem_handle_offsets,
                                               clit.elem_handle_kinds,
                                               ResolveReceiverHvlKind(design, ev, *e), ev.logic,
                                               clit.elem_width, clit.elem_signed, true));
    } else {
      append_logic(ev.logic);
    }
  }
  uint32_t h = 0u;
  if (clit.kind == ir::HvlKind::kAssocArray) {
    h = hvl_heap.AllocAssocArray(clit.elem_width, clit.elem_signed, clit.key_is_string,
                                 elem_is_handle, false, std::move(elem_offs), clit.elem_is_string,
                                 0u, elem_kind, std::move(elem_kinds), clit.key_width,
                                 clit.key_signed, clit.elem_four_state);
    if (auto* aa = hvl_heap.GetAssocArray(h)) {
      if (clit.key_is_string) {
        for (size_t i = 0; i < vals.size() && i < clit.assoc_str_keys.size(); ++i) {
          if (const auto& key = clit.assoc_str_keys[i]; key.has_value()) {
            aa->str_map.insert_or_assign(*key, std::move(vals[i]));
          } else {
            aa->default_value = std::move(vals[i]);
          }
        }
      } else {
        for (size_t i = 0; i < vals.size() && i < clit.assoc_keys.size(); ++i) {
          if (const auto key = clit.assoc_keys[i]; key.has_value()) {
            const int64_t norm_k = aa->NormalizeIntKey(Logic4::FromI64(64u, *key, true));
            aa->int_map.insert_or_assign(norm_k, std::move(vals[i]));
          } else {
            aa->default_value = std::move(vals[i]);
          }
        }
      }
    }
  } else if (clit.kind == ir::HvlKind::kDynArray) {
    h = hvl_heap.AllocDynArray(clit.elem_width, clit.elem_signed, clit.elem_is_string, 0u,
                               clit.elem_four_state, 0, false, elem_is_handle, std::move(elem_offs),
                               0u, elem_kind, std::move(elem_kinds));
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      da->AssignFromBoxed(std::move(vals));
      if (!CheckHeapBudget(da->ElemBytes())) {
        da->Clear();
        return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
      }
    }
  } else {
    h = hvl_heap.AllocQueue(clit.elem_width, clit.elem_signed, clit.elem_is_string, 0u,
                            elem_is_handle, std::move(elem_offs), 0u, elem_kind,
                            std::move(elem_kinds), clit.elem_four_state);
    if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
      q->AssignFromBoxed(std::move(vals));
      if (!CheckHeapBudget(q->ElemBytes())) {
        q->Clear();
        return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
      }
    }
  }
  return EvalVal{.is_string = false,
                 .is_fresh_temp_container = (clit.kind == ir::HvlKind::kDynArray && h != 0u),
                 .logic = Logic4::FromU64(64u, h, false),
                 .runtime_hvl_kind = clit.kind};
}

// =============================================================================
// 2. Fixed SimArray Marshaling (`MarshalFixedArrayToContainer`)
// =============================================================================

Logic4 Kernel::Impl::MarshalFixedArrayToContainer(const ir::SimDesign& design,
                                                  const StateBuffer& state,
                                                  const ir::ArrayReadExpr& ar,
                                                  const ir::LocalSlotMeta& slot_meta,
                                                  const std::vector<Logic4>& caller_locals,
                                                  uint64_t now, uint32_t rec_depth) {
  const ArrayId ra = ResolveActiveArray(ar.array);
  const ir::SimArray& arr = design.arrays[ra.Index()];
  const auto prefix =
      EvalArrayPrefixLinear(design, state, arr, ar.indices, caller_locals, now, rec_depth);
  if (!prefix.has_value()) {
    return AllocInitialLocalValue(slot_meta);
  }
  const size_t start_dim = ar.indices.size();
  const bool use_formal =
      (slot_meta.hvl_elem_width > 0u && arr.hvl_elem_kind == ir::HvlKind::kNone);
  const uint32_t elem_w = use_formal ? slot_meta.hvl_elem_width : arr.elem_width;
  const bool elem_sg = use_formal ? slot_meta.hvl_elem_signed : arr.elem_signed;
  const bool elem_4s = use_formal ? slot_meta.hvl_elem_four_state : arr.elem_four_state;

  const auto build_dim = [&](auto&& rec, size_t d, uint32_t lin_prefix) -> uint32_t {
    const bool is_outer = (d == start_dim);
    const bool is_leaf = (d + 1u == arr.dims.size());
    const ir::HvlKind ck =
        is_outer ? slot_meta.hvl_kind : InnerSeqKind(slot_meta, d == start_dim + 1u);
    uint32_t count = arr.dims[d].count;
    if (is_outer && ck == ir::HvlKind::kQueue && slot_meta.queue_capacity > 0u &&
        count > slot_meta.queue_capacity) {
      count = slot_meta.queue_capacity;
      EmitStdout(
          "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
    }
    const bool is_h = !is_leaf || detail::IsGcTracedHvlKind(arr.hvl_elem_kind);
    const ir::HvlKind ek = is_leaf ? arr.hvl_elem_kind : InnerSeqKind(slot_meta, is_outer);
    const std::vector<uint32_t> offs =
        is_leaf ? arr.embedded_handle_offsets : std::vector<uint32_t>{};
    const std::vector<ir::HvlKind> ekinds =
        is_leaf ? slot_meta.embedded_handle_kinds : std::vector<ir::HvlKind>{};
    const uint32_t elem_cap = is_outer ? slot_meta.elem_queue_capacity : 0u;
    const PackedElemKind pk = ComputePackedElemKind(is_leaf ? elem_w : 64u, is_leaf && elem_4s,
                                                    false, is_h, ek, !offs.empty());

    // Unboxed 2-state packed leaf fast path: zero `HvlValue` allocation.
    if (is_leaf && pk != PackedElemKind::kBoxed) {
      const uint64_t need_bytes = static_cast<uint64_t>(count) * PackedElemStrideBytes(pk);
      if (!CheckHeapBudget(need_bytes)) {
        return 0u;
      }
      if (ck == ir::HvlKind::kQueue) {
        const uint32_t h = hvl_heap.AllocQueue(elem_w, elem_sg, false,
                                               is_outer ? slot_meta.queue_capacity : 0u, false, {},
                                               elem_cap, ir::HvlKind::kNone, {}, false);
        if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
          q->Reserve(count);
          for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t lin = lin_prefix * arr.dims[d].count + i;
            const std::optional<Logic4> ov =
                (xprop_overlay_ != nullptr) ? ReadXPropOverlayArr(ra, lin) : std::nullopt;
            const Logic4 v = ov.has_value()
                                 ? *ov
                                 : ReadArrayElemWithOverlay(state, ra, lin).value_or(arr.elem_init);
            q->PushBackU64(PackLogicToU64(v, elem_w));
          }
          return h;
        }
      } else {
        const auto bounds = is_outer ? detail::FixedArrayBoundsOf(slot_meta) : std::nullopt;
        const uint32_t h = hvl_heap.AllocDynArray(
            elem_w, elem_sg, false, 0u, false, bounds ? bounds->first : 0,
            bounds ? bounds->second : false, false, {}, elem_cap, ir::HvlKind::kNone, {});
        if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
          da->ResizeZero(count);
          for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t lin = lin_prefix * arr.dims[d].count + i;
            const std::optional<Logic4> ov =
                (xprop_overlay_ != nullptr) ? ReadXPropOverlayArr(ra, lin) : std::nullopt;
            const Logic4 v = ov.has_value()
                                 ? *ov
                                 : ReadArrayElemWithOverlay(state, ra, lin).value_or(arr.elem_init);
            da->SetU64(i, PackLogicToU64(v, elem_w));
          }
          return h;
        }
      }
      hvl_heap.ReleaseBytes(need_bytes);
      ReportHeapLimitIfExceeded();
      return 0u;
    }

    // Boxed / multi-dim fallback.
    std::vector<HvlValue> vals;
    vals.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t lin = lin_prefix * arr.dims[d].count + i;
      if (is_leaf) {
        const std::optional<Logic4> ov =
            (xprop_overlay_ != nullptr) ? ReadXPropOverlayArr(ra, lin) : std::nullopt;
        Logic4 v =
            ov.has_value() ? *ov : ReadArrayElemWithOverlay(state, ra, lin).value_or(arr.elem_init);
        Logic4 resized = std::move(v).ResizeForAssign(elem_w, elem_sg);
        if (!elem_4s && !resized.IsKnown()) {
          resized = resized.ToTwoState();
        }
        vals.push_back(HvlValue::FromLogic(std::move(resized)));
      } else {
        vals.push_back(HvlValue::FromHandle(rec(rec, d + 1u, lin)));
      }
    }
    if (ck == ir::HvlKind::kQueue) {
      const uint32_t h = hvl_heap.AllocQueue(is_leaf ? elem_w : 64u, is_leaf ? elem_sg : false,
                                             false, is_outer ? slot_meta.queue_capacity : 0u, is_h,
                                             offs, elem_cap, ek, ekinds, is_leaf && elem_4s);
      if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        q->AssignFromBoxed(std::move(vals));
        if (!CheckHeapBudget(q->ElemBytes())) {
          q->Clear();
          return 0u;
        }
        return h;
      }
    } else {
      const auto bounds = is_outer ? detail::FixedArrayBoundsOf(slot_meta) : std::nullopt;
      const uint32_t h =
          hvl_heap.AllocDynArray(is_leaf ? elem_w : 64u, is_leaf ? elem_sg : false, false, 0u,
                                 is_leaf && elem_4s, bounds ? bounds->first : 0,
                                 bounds ? bounds->second : false, is_h, offs, elem_cap, ek, ekinds);
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        da->AssignFromBoxed(std::move(vals));
        if (!CheckHeapBudget(da->ElemBytes())) {
          da->Clear();
          return 0u;
        }
        return h;
      }
    }
    ReportHeapLimitIfExceeded();
    return 0u;
  };
  return Logic4::FromU64(64u, build_dim(build_dim, start_dim, *prefix), false);
}

// =============================================================================
// 3. Captured Container Element Copy-Out (`CommitCapturedContainerElemOut`)
// =============================================================================

void Kernel::Impl::CommitCapturedContainerElemOut(const CapturedOutTarget& cap, const Logic4& rhs,
                                                  const Logic4& slice_rhs,
                                                  std::optional<std::string_view> rhs_str,
                                                  ir::HvlKind rhs_hvl_kind) {
  if (cap.has_slice && cap.slice.unknown) {
    return;
  }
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
    if (new_b > old_b && !CheckHeapBudget(new_b - old_b)) return false;
    if (old_b > new_b) hvl_heap.ReleaseBytes(old_b - new_b);
    return true;
  };
  if (cap.hvl_kind == ir::HvlKind::kQueue) {
    if (auto* q = hvl_heap.GetQueue(cap.handle); q != nullptr) {
      if (!cap.key_valid || cap.u64_pos > q->Size()) {
        EmitStdout("Warning: invalid queue write index\n");
      } else if (cap.u64_pos < q->Size()) {
        if (q->IsPacked() && (!rhs_str.has_value() || cap.has_slice) &&
            q->ExpectedPackedKind() == q->GetPackedKind()) {
          if (!cap.has_slice) {
            q->SetU64(cap.u64_pos, PackLogicToU64(rhs, q->elem_width));
          } else {
            const Logic4 cur =
                Logic4::FromU64(q->elem_width, q->GetU64(cap.u64_pos), q->elem_signed);
            const Logic4 updated = detail::ApplySliceWrite(
                cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
                cap.slice.clip_hi);
            q->SetU64(cap.u64_pos, PackLogicToU64(updated, q->elem_width));
          }
          return;
        }
        if (cap.has_slice) {
          const Logic4 cur = q->Get(cap.u64_pos).bits.Resize(q->elem_width, q->elem_signed);
          HvlValue new_v = HvlValue::FromLogic(detail::ApplySliceWrite(
              cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
              cap.slice.clip_hi));
          if (check_set(*q, cap.u64_pos, new_v)) q->Set(cap.u64_pos, std::move(new_v));
          return;
        }
        HvlValue hv = rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                          : prep_elem(*q, true);
        q = hvl_heap.GetQueue(cap.handle);
        if (q == nullptr || cap.u64_pos >= q->Size()) return;
        if (!check_set(*q, cap.u64_pos, hv)) return;
        q->Set(cap.u64_pos, std::move(hv));
      } else if (q->max_bound && cap.u64_pos >= q->max_bound) {
        EmitStdout(
            "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      } else {
        if (q->IsPacked() && !rhs_str.has_value() &&
            q->ExpectedPackedKind() == q->GetPackedKind()) {
          if (CheckHeapBudget(q->PackedStrideBytes())) {
            q->PushBackU64(PackLogicToU64(rhs, q->elem_width));
          }
          return;
        }
        HvlValue hv = rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                          : prep_elem(*q, true);
        q = hvl_heap.GetQueue(cap.handle);
        if (q == nullptr) return;
        if (CheckHeapBudget(q->PushDeltaBytes(hv))) q->PushBack(std::move(hv));
      }
    }
  } else if (cap.hvl_kind == ir::HvlKind::kDynArray ||
             cap.hvl_kind == ir::HvlKind::kFixedArrayRef) {
    if (auto* da = hvl_heap.GetDynArray(cap.handle); da != nullptr && cap.key_valid) {
      if (const auto pos = da->ResolveIndex(cap.int_key); pos.has_value()) {
        if (da->IsPacked() && (!rhs_str.has_value() || cap.has_slice) &&
            da->ExpectedPackedKind() == da->GetPackedKind()) {
          if (!cap.has_slice) {
            da->SetU64(*pos, PackLogicToU64(rhs, da->elem_width));
          } else {
            const Logic4 cur = Logic4::FromU64(da->elem_width, da->GetU64(*pos), da->elem_signed);
            const Logic4 updated = detail::ApplySliceWrite(
                cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
                cap.slice.clip_hi);
            da->SetU64(*pos, PackLogicToU64(updated, da->elem_width));
          }
          return;
        }
        if (cap.has_slice) {
          const Logic4 cur = da->Get(*pos).bits.Resize(da->elem_width, da->elem_signed);
          HvlValue new_v = HvlValue::FromLogic(detail::ApplySliceWrite(
              cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
              cap.slice.clip_hi));
          if (check_set(*da, *pos, new_v)) da->Set(*pos, std::move(new_v));
        } else {
          HvlValue hv = rhs_str.has_value() ? HvlValue::FromString(std::string(*rhs_str))
                                            : prep_elem(*da, false);
          da = hvl_heap.GetDynArray(cap.handle);
          if (da == nullptr || *pos >= da->Size()) return;
          if (check_set(*da, *pos, hv)) da->Set(*pos, std::move(hv));
        }
      }
    }
  } else if (cap.hvl_kind == ir::HvlKind::kAssocArray) {
    if (auto* aa = hvl_heap.GetAssocArray(cap.handle); aa != nullptr && cap.key_valid) {
      HvlValue hv = (rhs_str.has_value() && !cap.has_slice)
                        ? HvlValue::FromString(std::string(*rhs_str))
                        : HvlValue::FromLogic(rhs);
      if (!cap.has_slice && !hv.is_string) {
        if (aa->elem_fixed_size > 0u) {
          hv = HvlValue::FromLogic(CloneContainerIfNeeded(
              ir::HvlKind::kDynArray, rhs_hvl_kind, rhs, 0u,
              std::pair{aa->elem_fixed_lo, aa->elem_fixed_descending}, 0u, aa->elem_four_state));
        } else {
          hv = prep_elem(*aa, false);
        }
        aa = hvl_heap.GetAssocArray(cap.handle);
        if (aa == nullptr) {
          return;
        }
      }
      auto write_aa = [&](auto& map, const auto& key, size_t extra_bytes) {
        const auto it = map.find(key);
        if (cap.has_slice) {
          const Logic4 cur = (it != map.end())
                                 ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                 : Logic4::Zero(aa->elem_width, aa->elem_signed);
          hv = HvlValue::FromLogic(detail::ApplySliceWrite(
              cur, slice_rhs, cap.slice.lsb, cap.slice.width, cap.slice.clip_lo,
              cap.slice.clip_hi));
        }
        if (it == map.end() && !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + extra_bytes)) {
          return;
        }
        map.insert_or_assign(key, std::move(hv));
      };
      if (aa->key_is_string) {
        write_aa(aa->str_map, cap.str_key, cap.str_key.size() + 64u);
      } else {
        write_aa(aa->int_map, cap.int_key, 64u);
      }
    }
  }
}

}  // namespace svpp::sim
