// =============================================================================
// hvl_packed_internal.hpp — Shared Helpers for Packed QueueSlot & DynArraySlot
// =============================================================================

/// @file hvl_packed_internal.hpp
/// @brief Private template helpers shared between `hvl_packed_container.cpp`
///        (`QueueSlot`) and `hvl_packed_dynarray.cpp` (`DynArraySlot`).

#pragma once

#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>

#include "svpp/sim/hvl_heap.hpp"

namespace svpp::sim::packed_detail {

[[nodiscard]] constexpr uint64_t MaskForWidth(uint32_t width) noexcept {
  if (width == 0u) {
    return 0ULL;
  }
  if (width >= 64u) {
    return ~0ULL;
  }
  return (uint64_t{1} << width) - 1ULL;
}

[[nodiscard]] constexpr int64_t SignExtendU64(uint64_t raw, uint32_t width) noexcept {
  const uint64_t masked = raw & MaskForWidth(width);
  if (width == 0u || width >= 64u) {
    return static_cast<int64_t>(masked);
  }
  const uint64_t sign_bit = uint64_t{1} << (width - 1u);
  if ((masked & sign_bit) != 0ULL) {
    return static_cast<int64_t>(masked | (~0ULL << width));
  }
  return static_cast<int64_t>(masked);
}

[[nodiscard]] constexpr uint64_t WidenPackedElem(uint64_t raw, uint32_t src_w, bool src_sg,
                                                 uint32_t dst_w) noexcept {
  if (src_sg && src_w > 0u && src_w < dst_w && src_w < 64u) {
    return static_cast<uint64_t>(SignExtendU64(raw, src_w)) & MaskForWidth(dst_w);
  }
  return raw & MaskForWidth(dst_w);
}

[[nodiscard]] inline bool BoxedValueLess(const HvlValue& a, const HvlValue& b) {
  if (a.is_string || b.is_string) {
    return a.str < b.str;
  }
  if (a.bits.IsSigned() && b.bits.IsSigned()) {
    const auto ia = static_cast<int64_t>(a.bits.Resize(64u, true).ToU64().value_or(0));
    const auto ib = static_cast<int64_t>(b.bits.Resize(64u, true).ToU64().value_or(0));
    return ia < ib;
  }
  return a.bits.Resize(64u, false).ToU64().value_or(0) <
         b.bits.Resize(64u, false).ToU64().value_or(0);
}

template <typename StorageT>
void EmplaceEmptyKind(StorageT& storage, PackedElemKind kind) {
  switch (kind) {
    case PackedElemKind::kU8:
      storage.template emplace<1>();
      break;
    case PackedElemKind::kU16:
      storage.template emplace<2>();
      break;
    case PackedElemKind::kU32:
      storage.template emplace<3>();
      break;
    case PackedElemKind::kU64:
      storage.template emplace<4>();
      break;
    case PackedElemKind::kBoxed:
      storage.template emplace<0>();
      break;
  }
}

template <typename SlotT, typename StorageT>
void InitSlotStorageImpl(SlotT& slot, StorageT& storage, PackedElemKind& packed_kind) {
  const PackedElemKind target = slot.ExpectedPackedKind();
  if (target == packed_kind) {
    return;
  }
  if (slot.Size() == 0u) {
    packed_kind = target;
    EmplaceEmptyKind(storage, target);
    return;
  }
  std::vector<HvlValue> snap = slot.SnapshotBoxed();
  packed_kind = target;
  EmplaceEmptyKind(storage, target);
  for (HvlValue& hv : snap) {
    slot.PushBack(std::move(hv));
  }
}

template <typename SlotT, typename StorageT>
void EnsureBoxedImpl(const SlotT& slot, StorageT& storage, PackedElemKind& packed_kind) {
  if (packed_kind == PackedElemKind::kBoxed) {
    return;
  }
  using BoxedSeq = std::variant_alternative_t<0, StorageT>;
  const uint32_t w = slot.elem_width;
  const bool sg = slot.elem_signed;
  BoxedSeq boxed;
  if constexpr (requires { boxed.reserve(size_t{0}); }) {
    boxed.reserve(slot.Size());
  }
  std::visit(
      [&](const auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          const size_t n = seq.size();
          for (size_t i = 0u; i < n; ++i) {
            boxed.push_back(
                HvlValue::FromLogic(Logic4::FromU64(w, static_cast<uint64_t>(seq[i]), sg)));
          }
        }
      },
      storage);
  storage.template emplace<0>(std::move(boxed));
  packed_kind = PackedElemKind::kBoxed;
}

template <typename SeqVariant>
[[nodiscard]] size_t VariantSize(const SeqVariant& storage) noexcept {
  return std::visit([](const auto& seq) noexcept { return seq.size(); }, storage);
}

template <typename SeqVariant>
[[nodiscard]] uint64_t VariantElemBytes(const SeqVariant& storage,
                                        PackedElemKind packed_kind) noexcept {
  if (packed_kind != PackedElemKind::kBoxed) {
    return static_cast<uint64_t>(VariantSize(storage)) *
           static_cast<uint64_t>(PackedElemStrideBytes(packed_kind));
  }
  uint64_t bytes = 0u;
  for (const HvlValue& hv : std::get<0>(storage)) {
    bytes += HvlHeap::EstimateValueBytes(hv);
  }
  return bytes;
}

[[nodiscard]] constexpr uint64_t UnpackedBoxedElemBytes(uint32_t elem_width) noexcept {
  return sizeof(HvlValue) +
         ((elem_width > 64u) ? (((static_cast<uint64_t>(elem_width) + 63u) / 64u) * 16u) : 0u);
}

template <typename SlotT, typename SeqVariant>
[[nodiscard]] uint64_t VariantPushDeltaBytes(const SlotT& slot, const SeqVariant& storage,
                                             PackedElemKind packed_kind,
                                             const HvlValue& val) noexcept {
  if (packed_kind != PackedElemKind::kBoxed) {
    if (!val.is_string && slot.ExpectedPackedKind() == packed_kind) {
      return static_cast<uint64_t>(PackedElemStrideBytes(packed_kind));
    }
    const uint64_t n = static_cast<uint64_t>(VariantSize(storage));
    const uint64_t old_b = n * static_cast<uint64_t>(PackedElemStrideBytes(packed_kind));
    const uint64_t new_b =
        n * UnpackedBoxedElemBytes(slot.elem_width) + HvlHeap::EstimateValueBytes(val);
    return (new_b > old_b) ? (new_b - old_b) : 0u;
  }
  return HvlHeap::EstimateValueBytes(val);
}

template <typename SlotT, typename SeqVariant>
[[nodiscard]] std::pair<uint64_t, uint64_t> VariantSetBytesTransition(
    const SlotT& slot, const SeqVariant& storage, PackedElemKind packed_kind, size_t idx,
    const HvlValue& val) noexcept {
  if (packed_kind != PackedElemKind::kBoxed) {
    if (!val.is_string && slot.ExpectedPackedKind() == packed_kind) {
      const uint64_t stride = static_cast<uint64_t>(PackedElemStrideBytes(packed_kind));
      return {stride, stride};
    }
    const uint64_t n = static_cast<uint64_t>(VariantSize(storage));
    const uint64_t old_b = n * static_cast<uint64_t>(PackedElemStrideBytes(packed_kind));
    const uint64_t new_b =
        ((n > 0u) ? (n - 1u) * UnpackedBoxedElemBytes(slot.elem_width) : 0u) +
        HvlHeap::EstimateValueBytes(val);
    return {old_b, new_b};
  }
  return {HvlHeap::EstimateValueBytes(std::get<0>(storage)[idx]),
          HvlHeap::EstimateValueBytes(val)};
}

template <typename SeqVariant>
[[nodiscard]] HvlValue VariantGet(const SeqVariant& storage, size_t idx, uint32_t elem_width,
                                  bool elem_signed) {
  return std::visit(
      [idx, elem_width, elem_signed](const auto& seq) -> HvlValue {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          return seq[idx];
        } else {
          return HvlValue::FromLogic(
              Logic4::FromU64(elem_width, static_cast<uint64_t>(seq[idx]), elem_signed));
        }
      },
      storage);
}

template <typename SeqVariant>
[[nodiscard]] uint64_t VariantGetU64(const SeqVariant& storage, size_t idx) noexcept {
  return std::visit(
      [idx](const auto& seq) noexcept -> uint64_t {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          return seq[idx].is_string ? 0ULL : seq[idx].bits.ToU64().value_or(0ULL);
        } else {
          return static_cast<uint64_t>(seq[idx]);
        }
      },
      storage);
}

template <typename SeqVariant>
void VariantSetU64(SeqVariant& storage, size_t idx, uint64_t val, uint32_t elem_width,
                   bool elem_signed) noexcept {
  const uint64_t masked = val & MaskForWidth(elem_width);
  std::visit(
      [idx, masked, elem_width, elem_signed](auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          seq[idx] = HvlValue::FromLogic(Logic4::FromU64(elem_width, masked, elem_signed));
        } else {
          seq[idx] = static_cast<ElemT>(masked);
        }
      },
      storage);
}

template <typename SeqVariant>
void VariantPushBackU64(SeqVariant& storage, uint64_t val, uint32_t elem_width, bool elem_signed) {
  const uint64_t masked = val & MaskForWidth(elem_width);
  std::visit(
      [masked, elem_width, elem_signed](auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          seq.push_back(HvlValue::FromLogic(Logic4::FromU64(elem_width, masked, elem_signed)));
        } else {
          seq.push_back(static_cast<ElemT>(masked));
        }
      },
      storage);
}

template <typename SlotT, typename SeqVariant, typename ValT>
void VariantSetValue(SlotT& slot, SeqVariant& storage, PackedElemKind packed_kind, size_t idx,
                     ValT&& val) {
  if (packed_kind != PackedElemKind::kBoxed) {
    if (val.is_string || slot.ExpectedPackedKind() != packed_kind) {
      slot.EnsureBoxed();
    } else {
      VariantSetU64(storage, idx, PackLogicToU64(val.bits, slot.elem_width), slot.elem_width,
                    slot.elem_signed);
      return;
    }
  }
  std::get<0>(storage)[idx] = std::forward<ValT>(val);
}

template <typename SlotT, typename SeqVariant, typename ValT>
void VariantPushBackValue(SlotT& slot, SeqVariant& storage, PackedElemKind packed_kind,
                          ValT&& val) {
  if (packed_kind != PackedElemKind::kBoxed) {
    if (val.is_string || slot.ExpectedPackedKind() != packed_kind) {
      slot.EnsureBoxed();
    } else {
      const uint64_t raw = PackLogicToU64(val.bits, slot.elem_width);
      std::visit(
          [raw](auto& seq) {
            using ElemT = typename std::decay_t<decltype(seq)>::value_type;
            if constexpr (!std::is_same_v<ElemT, HvlValue>) {
              seq.push_back(static_cast<ElemT>(raw));
            }
          },
          storage);
      return;
    }
  }
  std::get<0>(storage).push_back(std::forward<ValT>(val));
}

template <typename SeqVariant>
void VariantSort(SeqVariant& storage, uint32_t elem_width, bool elem_signed, bool descending) {
  std::visit(
      [elem_width, elem_signed, descending](auto& seq) {
        using SeqT = std::decay_t<decltype(seq)>;
        using ElemT = typename SeqT::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          std::stable_sort(seq.begin(), seq.end(), [descending](const HvlValue& a,
                                                                const HvlValue& b) {
            return descending ? BoxedValueLess(b, a) : BoxedValueLess(a, b);
          });
        } else {
          if (seq.size() <= 1u) {
            return;
          }
          ElemT* begin_ptr = nullptr;
          if constexpr (requires { seq.Linearize(); }) {
            seq.Linearize();
            begin_ptr = seq.LinearData();
          } else {
            begin_ptr = seq.data();
          }
          ElemT* end_ptr = begin_ptr + seq.size();
          if (elem_signed) {
            std::stable_sort(begin_ptr, end_ptr, [elem_width, descending](ElemT a, ElemT b) {
              const int64_t sa = SignExtendU64(static_cast<uint64_t>(a), elem_width);
              const int64_t sb = SignExtendU64(static_cast<uint64_t>(b), elem_width);
              return descending ? (sb < sa) : (sa < sb);
            });
          } else if (descending) {
            std::stable_sort(begin_ptr, end_ptr, [](ElemT a, ElemT b) { return b < a; });
          } else {
            std::stable_sort(begin_ptr, end_ptr);
          }
        }
      },
      storage);
}

template <typename ElemT>
void ReducePackedSpan(const ElemT* data, size_t len, PackedReduceOp op, uint32_t elem_width,
                      bool elem_signed, uint64_t& acc, bool& initialized) noexcept {
  if (len == 0u) {
    return;
  }
  const uint64_t mask = MaskForWidth(elem_width);
  size_t start = 0u;
  if (!initialized) {
    acc = static_cast<uint64_t>(data[0]) & mask;
    initialized = true;
    start = 1u;
  }
  switch (op) {
    case PackedReduceOp::kSum: {
      uint64_t s = acc;
      for (size_t i = start; i < len; ++i) {
        s += static_cast<uint64_t>(data[i]);
      }
      acc = s & mask;
      break;
    }
    case PackedReduceOp::kProduct: {
      uint64_t p = acc;
      for (size_t i = start; i < len; ++i) {
        p *= static_cast<uint64_t>(data[i]);
      }
      acc = p & mask;
      break;
    }
    case PackedReduceOp::kAnd: {
      uint64_t a = acc;
      for (size_t i = start; i < len; ++i) {
        a &= static_cast<uint64_t>(data[i]);
      }
      acc = a & mask;
      break;
    }
    case PackedReduceOp::kOr: {
      uint64_t o = acc;
      for (size_t i = start; i < len; ++i) {
        o |= static_cast<uint64_t>(data[i]);
      }
      acc = o & mask;
      break;
    }
    case PackedReduceOp::kXor: {
      uint64_t x = acc;
      for (size_t i = start; i < len; ++i) {
        x ^= static_cast<uint64_t>(data[i]);
      }
      acc = x & mask;
      break;
    }
    case PackedReduceOp::kMin: {
      if (elem_signed) {
        int64_t best_s = SignExtendU64(acc, elem_width);
        for (size_t i = start; i < len; ++i) {
          const uint64_t raw = static_cast<uint64_t>(data[i]);
          const int64_t sv = SignExtendU64(raw, elem_width);
          if (sv < best_s) {
            best_s = sv;
            acc = raw & mask;
          }
        }
      } else {
        uint64_t best = acc;
        for (size_t i = start; i < len; ++i) {
          const uint64_t raw = static_cast<uint64_t>(data[i]) & mask;
          if (raw < best) {
            best = raw;
          }
        }
        acc = best;
      }
      break;
    }
    case PackedReduceOp::kMax: {
      if (elem_signed) {
        int64_t best_s = SignExtendU64(acc, elem_width);
        for (size_t i = start; i < len; ++i) {
          const uint64_t raw = static_cast<uint64_t>(data[i]);
          const int64_t sv = SignExtendU64(raw, elem_width);
          if (sv > best_s) {
            best_s = sv;
            acc = raw & mask;
          }
        }
      } else {
        uint64_t best = acc;
        for (size_t i = start; i < len; ++i) {
          const uint64_t raw = static_cast<uint64_t>(data[i]) & mask;
          if (raw > best) {
            best = raw;
          }
        }
        acc = best;
      }
      break;
    }
  }
}

template <typename SeqVariant>
[[nodiscard]] PackedReductionResult VariantReducePacked(const SeqVariant& storage,
                                                        PackedReduceOp op, uint32_t elem_width,
                                                        bool elem_signed) noexcept {
  uint64_t acc = 0ULL;
  bool initialized = false;
  std::visit(
      [&](const auto& seq) noexcept {
        using SeqT = std::decay_t<decltype(seq)>;
        using ElemT = typename SeqT::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          if constexpr (requires { seq.ForEachSegment([](const ElemT*, size_t) {}); }) {
            seq.ForEachSegment([&](const ElemT* ptr, size_t len) noexcept {
              ReducePackedSpan(ptr, len, op, elem_width, elem_signed, acc, initialized);
            });
          } else {
            ReducePackedSpan(seq.data(), seq.size(), op, elem_width, elem_signed, acc, initialized);
          }
        }
      },
      storage);
  return PackedReductionResult{.value = acc, .has_value = initialized};
}

}  // namespace svpp::sim::packed_detail
