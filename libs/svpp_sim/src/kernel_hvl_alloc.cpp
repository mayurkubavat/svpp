// =============================================================================
// kernel_hvl_alloc.cpp — Packed Queue Concat & Dynamic Array `new[N]`
// =============================================================================

/// @file kernel_hvl_alloc.cpp
/// @brief Implements unboxed 2-state packed fast paths and boxed fallbacks for
///        `EvalQueueConcatToHandle` (queue concatenation `{q, x}`) and
///        `EvalHvlNewDynArray` (`new[N]` and `new[N](src)`).

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

[[nodiscard]] bool ExprIsSideEffectFree(const ir::IrExpr* expr, uint32_t depth = 0u) noexcept {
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
          return nd.incdec_lval == nullptr && ExprIsSideEffectFree(nd.operand.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          return ExprIsSideEffectFree(nd.lhs.get(), depth + 1u) &&
                 ExprIsSideEffectFree(nd.rhs.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          return ExprIsSideEffectFree(nd.operand.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return ExprIsSideEffectFree(nd.base.get(), depth + 1u) &&
                 (nd.lsb_expr == nullptr || ExprIsSideEffectFree(nd.lsb_expr.get(), depth + 1u));
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          return ExprIsSideEffectFree(nd.obj_expr.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          return std::ranges::all_of(nd.indices, [depth](const ir::IrExprPtr& e) noexcept {
            return ExprIsSideEffectFree(e.get(), depth + 1u);
          });
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          return (nd.handle_expr == nullptr ||
                  ExprIsSideEffectFree(nd.handle_expr.get(), depth + 1u)) &&
                 ExprIsSideEffectFree(nd.key_expr.get(), depth + 1u);
        } else {
          return false;
        }
      },
      expr->node);
}

[[nodiscard]] bool TailPartsArePure(const std::vector<ir::IrExprPtr>& parts) noexcept {
  for (size_t i = 1u; i < parts.size(); ++i) {
    if (parts[i] != nullptr && !ExprIsSideEffectFree(parts[i].get())) {
      return false;
    }
  }
  return true;
}

}  // namespace

// =============================================================================
// 1. Queue Concatenation (`EvalQueueConcatToHandle`)
// =============================================================================

Logic4 Kernel::Impl::EvalQueueConcatToHandle(const ir::SimDesign& design, const StateBuffer& state,
                                             const ir::ConcatIrExpr& cat,
                                             const std::vector<Logic4>& locals, uint64_t now,
                                             uint32_t rec_depth) {
  uint32_t elem_w = 64u;
  bool elem_sg = false, elem_4s = false, elem_str = false, elem_is_handle = false;
  ir::HvlKind elem_kind = ir::HvlKind::kNone;
  std::vector<uint32_t> elem_handle_offsets;
  std::vector<ir::HvlKind> elem_handle_kinds;
  uint32_t elem_max_bound = 0u;

  auto merge_seq_meta = [&](const auto* seq) {
    elem_w = seq->elem_width;
    elem_sg = seq->elem_signed;
    elem_4s = elem_4s || seq->elem_four_state;
    elem_str = seq->elem_string;
    elem_is_handle = elem_is_handle || seq->elem_is_handle;
    if (elem_kind == ir::HvlKind::kNone && seq->elem_kind != ir::HvlKind::kNone) {
      elem_kind = seq->elem_kind;
    }
    if (elem_handle_offsets.empty() && !seq->elem_handle_offsets.empty()) {
      elem_handle_offsets = seq->elem_handle_offsets;
      elem_handle_kinds = seq->elem_handle_kinds;
    }
    if (elem_max_bound == 0u && seq->elem_max_bound != 0u) {
      elem_max_bound = seq->elem_max_bound;
    }
  };

  if (TailPartsArePure(cat.parts)) {
    struct EvalPart {
      EvalVal val;
      ir::HvlKind kind = ir::HvlKind::kNone;
      uint32_t handle = 0u;
    };
    std::vector<EvalPart> parts;
    parts.reserve(cat.parts.size());
    size_t total_elems = 0u;
    bool all_sources_packed = true;
    for (const ir::IrExprPtr& part : cat.parts) {
      if (part == nullptr) {
        continue;
      }
      EvalVal pv = EvalExpr(design, state, *part, locals, now, rec_depth + 1);
      const ir::HvlKind pk = ResolveReceiverHvlKind(design, pv, *part);
      const auto ph = static_cast<uint32_t>(pv.logic.ToU64().value_or(0));
      if (pk == ir::HvlKind::kQueue) {
        if (const auto* sq = hvl_heap.GetQueue(ph); sq != nullptr) {
          merge_seq_meta(sq);
          total_elems += sq->Size();
          if (!sq->IsPacked()) {
            all_sources_packed = false;
          }
        }
      } else if (pk == ir::HvlKind::kDynArray) {
        if (const auto* sda = hvl_heap.GetDynArray(ph); sda != nullptr) {
          merge_seq_meta(sda);
          total_elems += sda->Size();
          if (!sda->IsPacked()) {
            all_sources_packed = false;
          }
        }
      } else {
        if (pk == ir::HvlKind::kClassObject || pk == ir::HvlKind::kEvent ||
            pk == ir::HvlKind::kSemaphore || pk == ir::HvlKind::kMailbox ||
            pk == ir::HvlKind::kAssocArray) {
          elem_is_handle = true;
        }
        if (pv.is_string) {
          elem_str = true;
        } else if (pv.logic.HasUnknown()) {
          elem_4s = true;
        }
        ++total_elems;
      }
      parts.push_back(EvalPart{.val = std::move(pv), .kind = pk, .handle = ph});
    }
    const PackedElemKind target_pk = ComputePackedElemKind(
        elem_w, elem_4s, elem_str, elem_is_handle, elem_kind, !elem_handle_offsets.empty());
    if (all_sources_packed && target_pk != PackedElemKind::kBoxed) {
      const uint64_t total_bytes =
          static_cast<uint64_t>(total_elems) * PackedElemStrideBytes(target_pk);
      if (!CheckHeapBudget(total_bytes)) {
        return Logic4::Zero(64u, false);
      }
      const uint32_t qh =
          hvl_heap.AllocQueue(elem_w, elem_sg, elem_str, 0u, elem_is_handle, elem_handle_offsets,
                              elem_max_bound, elem_kind, elem_handle_kinds, elem_4s);
      auto* dq = hvl_heap.GetQueue(qh);
      if (qh == 0u || dq == nullptr) {
        hvl_heap.ReleaseBytes(total_bytes);
        ReportHeapLimitIfExceeded();
        return Logic4::Zero(64u, false);
      }
      dq->Reserve(total_elems);
      for (const EvalPart& ep : parts) {
        if (ep.kind == ir::HvlKind::kQueue) {
          if (const auto* sq = hvl_heap.GetQueue(ep.handle); sq != nullptr) {
            dq->AppendPackedFrom(*sq);
          }
        } else if (ep.kind == ir::HvlKind::kDynArray) {
          if (const auto* sda = hvl_heap.GetDynArray(ep.handle); sda != nullptr) {
            dq->AppendPackedFrom(*sda);
          }
        } else {
          dq->PushBackU64(PackLogicToU64(ep.val.logic, elem_w));
        }
      }
      return Logic4::FromU64(64u, qh, false);
    }
    // Boxed path using already-evaluated `parts` (avoids re-evaluating `cat.parts`).
    std::deque<HvlValue> out_elems;
    auto append_seq_boxed = [&](const auto* seq) {
      const ir::HvlKind sek = seq->elem_kind;
      const uint32_t smax = seq->elem_max_bound;
      const auto soffs = seq->elem_handle_offsets;
      const auto skinds = seq->elem_handle_kinds;
      const bool clone_el = (sek == ir::HvlKind::kQueue || sek == ir::HvlKind::kDynArray ||
                             sek == ir::HvlKind::kAssocArray || !skinds.empty());
      std::vector<HvlValue> snap = seq->SnapshotBoxed();
      for (HvlValue& ev : snap) {
        if (clone_el && !ev.is_string) {
          if (sek == ir::HvlKind::kQueue || sek == ir::HvlKind::kDynArray ||
              sek == ir::HvlKind::kAssocArray) {
            ev = HvlValue::FromLogic(CloneContainerIfNeeded(sek, sek, ev.bits, smax));
          } else if (!soffs.empty()) {
            ev = HvlValue::FromLogic(CloneEmbeddedStructContainers(ev.bits, soffs, skinds));
          }
        }
        out_elems.push_back(std::move(ev));
      }
    };
    for (const EvalPart& ep : parts) {
      if (ep.kind == ir::HvlKind::kQueue) {
        if (const auto* sq = hvl_heap.GetQueue(ep.handle); sq != nullptr) append_seq_boxed(sq);
      } else if (ep.kind == ir::HvlKind::kDynArray) {
        if (const auto* sda = hvl_heap.GetDynArray(ep.handle); sda != nullptr)
          append_seq_boxed(sda);
      } else {
        const Logic4 el = (ep.kind == ir::HvlKind::kAssocArray)
                              ? CloneContainerIfNeeded(ep.kind, ep.kind, ep.val.logic)
                              : ep.val.logic;
        out_elems.push_back(ep.val.is_string ? HvlValue::FromString(ep.val.str)
                                             : HvlValue::FromLogic(el));
      }
    }
    const uint32_t qh =
        hvl_heap.AllocQueue(elem_w, elem_sg, elem_str, 0u, elem_is_handle, elem_handle_offsets,
                            elem_max_bound, elem_kind, elem_handle_kinds, elem_4s);
    auto* dq = hvl_heap.GetQueue(qh);
    if (qh == 0u || dq == nullptr) {
      ReportHeapLimitIfExceeded();
      return Logic4::Zero(64u, false);
    }
    for (HvlValue& elem : out_elems) {
      if (!CheckHeapBudget(dq->PushDeltaBytes(elem))) return Logic4::Zero(64u, false);
      dq->PushBack(std::move(elem));
    }
    return Logic4::FromU64(64u, qh, false);
  }

  // Side-effecting tail parts: evaluate and snapshot each part in exact left-to-right order.
  std::deque<HvlValue> out_elems;
  for (const ir::IrExprPtr& part : cat.parts) {
    if (part == nullptr) {
      continue;
    }
    const EvalVal pv = EvalExpr(design, state, *part, locals, now, rec_depth + 1);
    const ir::HvlKind pk = ResolveReceiverHvlKind(design, pv, *part);
    const auto ph = static_cast<uint32_t>(pv.logic.ToU64().value_or(0));
    auto append_seq = [&](const auto* seq) {
      merge_seq_meta(seq);
      const ir::HvlKind sek = seq->elem_kind;
      const uint32_t smax = seq->elem_max_bound;
      const auto soffs = seq->elem_handle_offsets;
      const auto skinds = seq->elem_handle_kinds;
      const bool clone_el = (sek == ir::HvlKind::kQueue || sek == ir::HvlKind::kDynArray ||
                             sek == ir::HvlKind::kAssocArray || !skinds.empty());
      std::vector<HvlValue> snap = seq->SnapshotBoxed();
      for (HvlValue& ev : snap) {
        if (clone_el && !ev.is_string) {
          if (sek == ir::HvlKind::kQueue || sek == ir::HvlKind::kDynArray ||
              sek == ir::HvlKind::kAssocArray) {
            ev = HvlValue::FromLogic(CloneContainerIfNeeded(sek, sek, ev.bits, smax));
          } else if (!soffs.empty()) {
            ev = HvlValue::FromLogic(CloneEmbeddedStructContainers(ev.bits, soffs, skinds));
          }
        }
        out_elems.push_back(std::move(ev));
      }
    };
    if (pk == ir::HvlKind::kQueue) {
      if (const auto* sq = hvl_heap.GetQueue(ph); sq != nullptr) append_seq(sq);
    } else if (pk == ir::HvlKind::kDynArray) {
      if (const auto* sda = hvl_heap.GetDynArray(ph); sda != nullptr) append_seq(sda);
    } else {
      if (pk == ir::HvlKind::kClassObject || pk == ir::HvlKind::kEvent ||
          pk == ir::HvlKind::kSemaphore || pk == ir::HvlKind::kMailbox ||
          pk == ir::HvlKind::kAssocArray) {
        elem_is_handle = true;
      }
      if (pv.is_string) elem_str = true;
      else if (pv.logic.HasUnknown()) elem_4s = true;
      const Logic4 el = (pk == ir::HvlKind::kAssocArray)
                            ? CloneContainerIfNeeded(pk, pk, pv.logic)
                            : pv.logic;
      out_elems.push_back(pv.is_string ? HvlValue::FromString(pv.str) : HvlValue::FromLogic(el));
    }
  }
  const uint32_t qh =
      hvl_heap.AllocQueue(elem_w, elem_sg, elem_str, 0u, elem_is_handle, elem_handle_offsets,
                          elem_max_bound, elem_kind, elem_handle_kinds, elem_4s);
  auto* dq = hvl_heap.GetQueue(qh);
  if (qh == 0u || dq == nullptr) {
    ReportHeapLimitIfExceeded();
    return Logic4::Zero(64u, false);
  }
  for (HvlValue& elem : out_elems) {
    if (!CheckHeapBudget(dq->PushDeltaBytes(elem))) return Logic4::Zero(64u, false);
    dq->PushBack(std::move(elem));
  }
  return Logic4::FromU64(64u, qh, false);
}

// =============================================================================
// 2. Dynamic Array Allocation (`EvalHvlNewDynArray`)
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlNewDynArray(const ir::SimDesign& design,
                                                       const StateBuffer& state,
                                                       const ir::HvlNewIrExpr& ne,
                                                       const std::vector<Logic4>& locals,
                                                       uint64_t now, uint32_t rec_depth) {
  const auto mk_handle = [&](uint64_t h) {
    return EvalVal{.is_fresh_temp_container = (h != 0u),
                   .logic = Logic4::FromU64(64, h, false),
                   .runtime_hvl_kind = ne.kind};
  };
  uint32_t sz = 0;
  if (ne.size_or_bound != nullptr) {
    const EvalVal sv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
    sz = static_cast<uint32_t>(sv.logic.ToU64().value_or(0));
  }
  uint32_t elem_w = ne.elem_width;
  bool elem_sg = ne.elem_signed, elem_str = ne.elem_is_string, elem_is_h = ne.elem_is_handle;
  bool elem_4s = ne.elem_four_state;
  ir::HvlKind elem_k = ne.elem_kind;
  uint32_t elem_max_b = ne.elem_max_bound;
  std::vector<uint32_t> elem_hoffs = ne.elem_handle_offsets;
  std::vector<ir::HvlKind> elem_hkinds = ne.elem_handle_kinds;

  uint32_t src_h = 0u;
  ir::HvlKind src_kind = ir::HvlKind::kNone;
  if (!ne.args.empty() && ne.args[0] != nullptr) {
    const EvalVal src_v = EvalExpr(design, state, *ne.args[0], locals, now, rec_depth + 1);
    src_h = static_cast<uint32_t>(src_v.logic.ToU64().value_or(0));
    auto copy_meta = [&](const auto* s) {
      if (elem_w == 0u) {
        elem_w = s->elem_width;
        elem_sg = s->elem_signed;
        elem_4s = s->elem_four_state;
        elem_str = s->elem_string;
        elem_is_h = s->elem_is_handle;
      }
      if (elem_k == ir::HvlKind::kNone) elem_k = s->elem_kind;
      if (elem_hoffs.empty()) {
        elem_hoffs = s->elem_handle_offsets;
        elem_hkinds = s->elem_handle_kinds;
      }
      if (elem_max_b == 0u) elem_max_b = s->elem_max_bound;
    };
    if (const auto* src_da = hvl_heap.GetDynArray(src_h); src_da != nullptr) {
      src_kind = ir::HvlKind::kDynArray;
      copy_meta(src_da);
    } else if (const auto* src_q = hvl_heap.GetQueue(src_h); src_q != nullptr) {
      src_kind = ir::HvlKind::kQueue;
      copy_meta(src_q);
    }
  }

  const PackedElemKind pkind =
      ComputePackedElemKind(elem_w, elem_4s, elem_str, elem_is_h, elem_k, !elem_hoffs.empty());
  const uint64_t elem_bytes = static_cast<uint64_t>(sz) * PackedElemStrideBytes(pkind);
  if (!CheckHeapBudget(elem_bytes)) return mk_handle(0u);
  const uint32_t h = hvl_heap.AllocDynArray(elem_w, elem_sg, elem_str, 0u, elem_4s, 0, false,
                                            elem_is_h, elem_hoffs, elem_max_b, elem_k, elem_hkinds);
  if (h == 0u) {
    hvl_heap.ReleaseBytes(elem_bytes);
    ReportHeapLimitIfExceeded();
    return mk_handle(0u);
  }

  const bool cont_k = (elem_k == ir::HvlKind::kQueue || elem_k == ir::HvlKind::kDynArray ||
                       elem_k == ir::HvlKind::kAssocArray);
  const bool clone_el = cont_k || !elem_hkinds.empty();
  auto* da = hvl_heap.GetDynArray(h);
  if (da == nullptr) {
    return mk_handle(h);
  }

  // Packed 2-state fast path: zero `HvlValue` boxing and bulk `memcpy` for `new[N](src)`.
  if (da->IsPacked() && !clone_el) {
    const uint64_t fill_u64 =
        ne.elem_default_val.has_value() ? PackLogicToU64(*ne.elem_default_val, elem_w) : 0ULL;
    if (src_kind == ir::HvlKind::kDynArray) {
      if (const auto* src_da = hvl_heap.GetDynArray(src_h); src_da != nullptr) {
        da->CopyPackedPrefixFrom(*src_da, sz, fill_u64);
      } else if (fill_u64 == 0ULL) {
        da->ResizeZero(sz);
      } else {
        da->ResizePackedU64(sz, fill_u64);
      }
    } else if (src_kind == ir::HvlKind::kQueue) {
      if (const auto* src_q = hvl_heap.GetQueue(src_h); src_q != nullptr) {
        da->CopyPackedPrefixFrom(*src_q, sz, fill_u64);
      } else if (fill_u64 == 0ULL) {
        da->ResizeZero(sz);
      } else {
        da->ResizePackedU64(sz, fill_u64);
      }
    } else if (fill_u64 == 0ULL) {
      da->ResizeZero(sz);
    } else {
      da->ResizePackedU64(sz, fill_u64);
    }
    if (!hvl_heap.AdjustSlotBytes(elem_bytes, da->ElemBytes())) {
      ReportHeapLimitIfExceeded();
      da->Clear();
      hvl_heap.ReleaseBytes(elem_bytes);
      return mk_handle(0u);
    }
    return mk_handle(h);
  }

  // Boxed fallback path (4-state, >64-bit, strings, handles, nested containers).
  std::vector<HvlValue> init_elems;
  if (src_kind == ir::HvlKind::kDynArray) {
    if (const auto* src_da = hvl_heap.GetDynArray(src_h); src_da != nullptr) {
      init_elems = src_da->SnapshotBoxed();
    }
  } else if (src_kind == ir::HvlKind::kQueue) {
    if (const auto* src_q = hvl_heap.GetQueue(src_h); src_q != nullptr) {
      init_elems = src_q->SnapshotBoxed();
    }
  }
  const size_t copy_n = std::min<size_t>(sz, init_elems.size());
  for (size_t ci = 0; clone_el && ci < copy_n; ++ci) {
    if (!init_elems[ci].is_string) {
      init_elems[ci] =
          cont_k ? HvlValue::FromLogic(CloneContainerIfNeeded(
                       elem_k, elem_k, init_elems[ci].bits, elem_max_b, std::nullopt, 0u,
                       elem_4s ? std::optional<bool>(true) : std::nullopt))
                 : PrepareContainerElemWrite(elem_k, elem_max_b, elem_hoffs, elem_hkinds, elem_k,
                                             init_elems[ci].bits, elem_w, elem_sg, false);
    }
  }
  da = hvl_heap.GetDynArray(h);
  if (da != nullptr) {
    const HvlValue def_fill =
        elem_is_h ? HvlValue::FromHandle(0)
                  : (elem_str ? HvlValue::FromString({})
                              : HvlValue::FromLogic(ne.elem_default_val.value_or(
                                    elem_4s ? Logic4::AllX(elem_w, elem_sg)
                                            : Logic4::Zero(elem_w, elem_sg))));
    da->Resize(sz, def_fill);
    for (size_t ci = 0; ci < copy_n; ++ci) {
      if (!clone_el && !elem_str && !elem_is_h && !init_elems[ci].is_string) {
        Logic4 v = std::move(init_elems[ci].bits).ResizeForAssign(elem_w, elem_sg);
        if (!elem_4s && !v.IsKnown()) {
          v = v.ToTwoState();
        }
        da->Set(ci, HvlValue::FromLogic(std::move(v)));
      } else {
        da->Set(ci, std::move(init_elems[ci]));
      }
    }
    if (elem_k == ir::HvlKind::kEvent) {
      for (size_t ei = copy_n; ei < sz; ++ei) {
        const uint32_t eh = hvl_heap.AllocEvent();
        if (eh == 0u) {
          ReportHeapLimitIfExceeded();
          if (auto* da2 = hvl_heap.GetDynArray(h); da2 != nullptr) {
            da2->Clear();
          }
          hvl_heap.ReleaseBytes(elem_bytes);
          return mk_handle(0u);
        }
        if (auto* da2 = hvl_heap.GetDynArray(h); da2 != nullptr && ei < da2->Size()) {
          da2->Set(ei, HvlValue::FromHandle(eh));
        }
      }
    }
    da = hvl_heap.GetDynArray(h);
    if (da != nullptr && !hvl_heap.AdjustSlotBytes(elem_bytes, da->ElemBytes())) {
      ReportHeapLimitIfExceeded();
      da->Clear();
      hvl_heap.ReleaseBytes(elem_bytes);
      return mk_handle(0u);
    }
  }
  return mk_handle(h);
}

}  // namespace svpp::sim
