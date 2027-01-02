// =============================================================================
// kernel_array_methods_packed.cpp — Direct Packed Array Reductions (IEEE §7.12)
// =============================================================================

/// @file kernel_array_methods_packed.cpp
/// @brief Evaluates unboxed 2-state packed array reductions (`sum`, `product`,
///        `and`, `or`, `xor`, `min`, `max`) directly on `DynArraySlot` and
///        `QueueSlot` storage without constructing `ElemEntry` or `HvlValue`.

#include <cstdint>
#include <optional>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] std::optional<PackedReduceOp> MapArrayMethodToPackedOp(
    ir::ArrayMethodKind kind) noexcept {
  switch (kind) {
    case ir::ArrayMethodKind::kSum:
      return PackedReduceOp::kSum;
    case ir::ArrayMethodKind::kProduct:
      return PackedReduceOp::kProduct;
    case ir::ArrayMethodKind::kAnd:
      return PackedReduceOp::kAnd;
    case ir::ArrayMethodKind::kOr:
      return PackedReduceOp::kOr;
    case ir::ArrayMethodKind::kXor:
      return PackedReduceOp::kXor;
    case ir::ArrayMethodKind::kMin:
      return PackedReduceOp::kMin;
    case ir::ArrayMethodKind::kMax:
      return PackedReduceOp::kMax;
    default:
      return std::nullopt;
  }
}

[[nodiscard]] uint64_t AdjustPackedWidth(uint64_t raw, uint32_t src_w, bool src_sg,
                                         uint32_t dst_w) noexcept {
  if (src_sg && src_w > 0u && src_w < dst_w && src_w < 64u) {
    const uint64_t sign_bit = uint64_t{1} << (src_w - 1u);
    if ((raw & sign_bit) != 0ULL) {
      raw |= (~0ULL << src_w);
    }
  }
  if (dst_w == 0u) {
    return 0ULL;
  }
  if (dst_w >= 64u) {
    return raw;
  }
  return raw & ((uint64_t{1} << dst_w) - 1ULL);
}

}  // namespace

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::TryEvalPackedArrayMethod(
    const StateBuffer& state, const ir::ArrayMethodIrExpr& am, uint32_t handle, bool allow_prep) {
  if (am.with_expr != nullptr || am.elem_is_string) {
    return std::nullopt;
  }
  const auto op_opt = MapArrayMethodToPackedOp(am.kind);
  if (!op_opt.has_value()) {
    return std::nullopt;
  }
  PackedReductionResult res{};
  uint32_t slot_w = am.elem_width;
  bool slot_sg = am.elem_signed;
  if (am.collection_kind == ir::HvlKind::kDynArray) {
    const auto* da = LookupPreponedDynArray(state, handle, allow_prep);
    if (da != nullptr) {
      if (!da->IsPacked()) {
        return std::nullopt;
      }
      slot_w = da->elem_width;
      slot_sg = da->elem_signed;
      res = da->ReducePacked(*op_opt);
    }
  } else if (am.collection_kind == ir::HvlKind::kQueue) {
    const auto* q = LookupPreponedQueue(state, handle, allow_prep);
    if (q != nullptr) {
      if (!q->IsPacked()) {
        return std::nullopt;
      }
      slot_w = q->elem_width;
      slot_sg = q->elem_signed;
      res = q->ReducePacked(*op_opt);
    }
  } else {
    return std::nullopt;
  }

  if (am.kind == ir::ArrayMethodKind::kMin || am.kind == ir::ArrayMethodKind::kMax) {
    const uint32_t out_h = hvl_heap.AllocQueue(am.elem_width, am.elem_signed, false, 0u, false, {},
                                               0u, ir::HvlKind::kNone, {}, false);
    if (auto* out_q = hvl_heap.GetQueue(out_h); out_q != nullptr && res.has_value) {
      if (out_q->IsPacked()) {
        if (CheckHeapBudget(out_q->PackedStrideBytes())) {
          out_q->PushBackU64(AdjustPackedWidth(res.value, slot_w, slot_sg, out_q->elem_width));
        }
      } else {
        HvlValue hv = HvlValue::FromLogic(Logic4::FromU64(slot_w, res.value, slot_sg));
        if (CheckHeapBudget(out_q->PushDeltaBytes(hv))) {
          out_q->PushBack(std::move(hv));
        }
      }
    }
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(64u, out_h, false),
                   .runtime_hvl_kind = ir::HvlKind::kQueue};
  }

  if (!res.has_value) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(am.elem_width, am.elem_signed),
                   .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  return EvalVal{.is_string = false,
                 .logic = Logic4::FromU64(slot_w, res.value, slot_sg),
                 .runtime_hvl_kind = ir::HvlKind::kNone};
}

}  // namespace svpp::sim
