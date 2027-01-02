// =============================================================================
// hvl_packed_dynarray.cpp — Compact Packed 2-State DynArraySlot Storage
// =============================================================================

/// @file hvl_packed_dynarray.cpp
/// @brief Implements compact packed 2-state vector storage, bulk copy/append,
///        direct packed reductions, and boxed fallback methods for
///        `svpp::sim::DynArraySlot`.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

#include "hvl_packed_internal.hpp"

namespace svpp::sim {

using namespace packed_detail;

namespace {

void AppendMatchingDynToDyn(DynArraySlot::Storage& dst, const DynArraySlot::Storage& src,
                            size_t count) {
  std::visit(
      [&dst, count](const auto& svec) {
        using ElemT = typename std::decay_t<decltype(svec)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          if (auto* dvec = std::get_if<std::vector<ElemT>>(&dst); dvec != nullptr) {
            const size_t old_n = dvec->size();
            dvec->resize(old_n + count);
            if (count > 0u) {
              std::memcpy(dvec->data() + old_n, svec.data(), count * sizeof(ElemT));
            }
          }
        }
      },
      src);
}

void AppendMatchingQueueToDyn(DynArraySlot::Storage& dst, const QueueSlot::Storage& src,
                              size_t count) {
  std::visit(
      [&dst, count](const auto& sring) {
        using ElemT = typename std::decay_t<decltype(sring)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          if (auto* dvec = std::get_if<std::vector<ElemT>>(&dst); dvec != nullptr) {
            const size_t old_n = dvec->size();
            dvec->resize(old_n + count);
            if (count > 0u) {
              sring.CopyToContiguous(dvec->data() + old_n, count);
            }
          }
        }
      },
      src);
}

void CopyPrefixMatchingDynToDyn(DynArraySlot::Storage& dst, const DynArraySlot::Storage& src,
                                size_t target_size, size_t copy_n, uint64_t fill_masked) {
  std::visit(
      [&dst, target_size, copy_n, fill_masked](const auto& svec) {
        using ElemT = typename std::decay_t<decltype(svec)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          if (auto* dvec = std::get_if<std::vector<ElemT>>(&dst); dvec != nullptr) {
            const ElemT fill = static_cast<ElemT>(fill_masked);
            dvec->resize(target_size, fill);
            if (copy_n > 0u) {
              std::memcpy(dvec->data(), svec.data(), copy_n * sizeof(ElemT));
            }
            if (copy_n < target_size) {
              std::fill_n(dvec->data() + copy_n, target_size - copy_n, fill);
            }
          }
        }
      },
      src);
}

void CopyPrefixMatchingQueueToDyn(DynArraySlot::Storage& dst, const QueueSlot::Storage& src,
                                  size_t target_size, size_t copy_n, uint64_t fill_masked) {
  std::visit(
      [&dst, target_size, copy_n, fill_masked](const auto& sring) {
        using ElemT = typename std::decay_t<decltype(sring)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          if (auto* dvec = std::get_if<std::vector<ElemT>>(&dst); dvec != nullptr) {
            const ElemT fill = static_cast<ElemT>(fill_masked);
            dvec->resize(target_size, fill);
            if (copy_n > 0u) {
              sring.CopyToContiguous(dvec->data(), copy_n);
            }
            if (copy_n < target_size) {
              std::fill_n(dvec->data() + copy_n, target_size - copy_n, fill);
            }
          }
        }
      },
      src);
}

}  // namespace

void DynArraySlot::InitPackedStorage() {
  InitSlotStorageImpl(*this, storage_, packed_kind_);
}

void DynArraySlot::EnsureBoxed() {
  EnsureBoxedImpl(*this, storage_, packed_kind_);
}

uint64_t DynArraySlot::ElemBytes() const noexcept {
  return VariantElemBytes(storage_, packed_kind_);
}

uint64_t DynArraySlot::SingleElemBytes(const HvlValue& val) const noexcept {
  if (packed_kind_ != PackedElemKind::kBoxed && !val.is_string &&
      ExpectedPackedKind() == packed_kind_) {
    return static_cast<uint64_t>(PackedStrideBytes());
  }
  return HvlHeap::EstimateValueBytes(val);
}

std::pair<uint64_t, uint64_t> DynArraySlot::SetBytesTransition(size_t idx,
                                                               const HvlValue& val) const noexcept {
  return VariantSetBytesTransition(*this, storage_, packed_kind_, idx, val);
}

size_t DynArraySlot::Size() const noexcept {
  return VariantSize(storage_);
}

HvlValue DynArraySlot::Get(size_t idx) const {
  return VariantGet(storage_, idx, elem_width, elem_signed);
}

uint64_t DynArraySlot::GetU64(size_t idx) const noexcept {
  return VariantGetU64(storage_, idx);
}

uint32_t DynArraySlot::GetHandle(size_t idx) const noexcept {
  return (packed_kind_ == PackedElemKind::kBoxed) ? std::get<0>(storage_)[idx].AsHandle() : 0u;
}

void DynArraySlot::Set(size_t idx, const HvlValue& val) {
  VariantSetValue(*this, storage_, packed_kind_, idx, val);
}

void DynArraySlot::Set(size_t idx, HvlValue&& val) {
  VariantSetValue(*this, storage_, packed_kind_, idx, std::move(val));
}

void DynArraySlot::SetU64(size_t idx, uint64_t val) noexcept {
  VariantSetU64(storage_, idx, val, elem_width, elem_signed);
}

void DynArraySlot::Reserve(size_t n) {
  std::visit([n](auto& vec) { vec.reserve(n); }, storage_);
}

void DynArraySlot::Resize(size_t n, const HvlValue& fill) {
  if (packed_kind_ != PackedElemKind::kBoxed) {
    if (fill.is_string || ExpectedPackedKind() != packed_kind_) {
      EnsureBoxed();
    } else {
      ResizePackedU64(n, PackLogicToU64(fill.bits, elem_width));
      return;
    }
  }
  std::get<0>(storage_).resize(n, fill);
}

void DynArraySlot::ResizeZero(size_t n) {
  if (packed_kind_ != PackedElemKind::kBoxed) {
    std::visit(
        [n](auto& vec) {
          using ElemT = typename std::decay_t<decltype(vec)>::value_type;
          if constexpr (!std::is_same_v<ElemT, HvlValue>) {
            vec.resize(n, ElemT{0});
          }
        },
        storage_);
    return;
  }
  std::get<0>(storage_).resize(n, HvlValue::FromLogic(Logic4::Zero(elem_width, elem_signed)));
}

void DynArraySlot::ResizePackedU64(size_t n, uint64_t fill_u64) {
  const uint64_t masked = fill_u64 & MaskForWidth(elem_width);
  if (packed_kind_ != PackedElemKind::kBoxed) {
    std::visit(
        [n, masked](auto& vec) {
          using ElemT = typename std::decay_t<decltype(vec)>::value_type;
          if constexpr (!std::is_same_v<ElemT, HvlValue>) {
            vec.resize(n, static_cast<ElemT>(masked));
          }
        },
        storage_);
    return;
  }
  std::get<0>(storage_).resize(n, HvlValue::FromLogic(Logic4::FromU64(elem_width, masked, elem_signed)));
}

void DynArraySlot::PushBack(const HvlValue& val) {
  VariantPushBackValue(*this, storage_, packed_kind_, val);
}

void DynArraySlot::PushBack(HvlValue&& val) {
  VariantPushBackValue(*this, storage_, packed_kind_, std::move(val));
}

void DynArraySlot::PushBackU64(uint64_t val) {
  VariantPushBackU64(storage_, val, elem_width, elem_signed);
}

void DynArraySlot::Clear() noexcept {
  std::visit([](auto& vec) noexcept { vec.clear(); }, storage_);
}

void DynArraySlot::Reverse() noexcept {
  std::visit([](auto& vec) noexcept { std::reverse(vec.begin(), vec.end()); }, storage_);
}

void DynArraySlot::SortInPlace(bool descending) {
  VariantSort(storage_, elem_width, elem_signed, descending);
}

void DynArraySlot::AppendPackedFrom(const DynArraySlot& src, size_t max_count) {
  const size_t n = std::min(src.Size(), max_count);
  if (n == 0u) {
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    AppendMatchingDynToDyn(storage_, src.storage_, n);
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && src.IsPacked()) {
    Reserve(Size() + n);
    for (size_t i = 0u; i < n; ++i) {
      PushBackU64(WidenPackedElem(src.GetU64(i), src.elem_width, src.elem_signed, elem_width));
    }
    return;
  }
  Reserve(Size() + n);
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
}

void DynArraySlot::AppendPackedFrom(const QueueSlot& src, size_t max_count) {
  const size_t n = std::min(src.Size(), max_count);
  if (n == 0u) {
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    AppendMatchingQueueToDyn(storage_, src.storage_, n);
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && src.IsPacked()) {
    Reserve(Size() + n);
    for (size_t i = 0u; i < n; ++i) {
      PushBackU64(WidenPackedElem(src.GetU64(i), src.elem_width, src.elem_signed, elem_width));
    }
    return;
  }
  Reserve(Size() + n);
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
}

void DynArraySlot::CopyPackedPrefixFrom(const DynArraySlot& src, size_t target_size,
                                        uint64_t fill_u64) {
  const uint64_t masked_fill = fill_u64 & MaskForWidth(elem_width);
  const size_t copy_n = std::min(target_size, src.Size());
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width && this != &src) {
    CopyPrefixMatchingDynToDyn(storage_, src.storage_, target_size, copy_n, masked_fill);
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && src.IsPacked() && this != &src) {
    ResizePackedU64(target_size, masked_fill);
    for (size_t i = 0u; i < copy_n; ++i) {
      SetU64(i, WidenPackedElem(src.GetU64(i), src.elem_width, src.elem_signed, elem_width));
    }
    return;
  }
  if (this == &src) {
    ResizePackedU64(target_size, masked_fill);
    return;
  }
  ResizePackedU64(target_size, masked_fill);
  for (size_t i = 0u; i < copy_n; ++i) {
    Set(i, src.Get(i));
  }
}

void DynArraySlot::CopyPackedPrefixFrom(const QueueSlot& src, size_t target_size,
                                        uint64_t fill_u64) {
  const uint64_t masked_fill = fill_u64 & MaskForWidth(elem_width);
  const size_t copy_n = std::min(target_size, src.Size());
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    CopyPrefixMatchingQueueToDyn(storage_, src.storage_, target_size, copy_n, masked_fill);
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && src.IsPacked()) {
    ResizePackedU64(target_size, masked_fill);
    for (size_t i = 0u; i < copy_n; ++i) {
      SetU64(i, WidenPackedElem(src.GetU64(i), src.elem_width, src.elem_signed, elem_width));
    }
    return;
  }
  ResizePackedU64(target_size, masked_fill);
  for (size_t i = 0u; i < copy_n; ++i) {
    Set(i, src.Get(i));
  }
}

void DynArraySlot::CopyStorageFrom(const DynArraySlot& src) {
  if (this == &src) {
    return;
  }
  Clear();
  AppendPackedFrom(src);
}

void DynArraySlot::CopyStorageFrom(const QueueSlot& src, size_t max_count) {
  Clear();
  AppendPackedFrom(src, max_count);
}

void DynArraySlot::AssignFromBoxed(std::vector<HvlValue>&& vals) {
  if (packed_kind_ == PackedElemKind::kBoxed) {
    std::get<0>(storage_) = std::move(vals);
    return;
  }
  Clear();
  Reserve(vals.size());
  for (HvlValue& hv : vals) {
    PushBack(std::move(hv));
  }
}

std::vector<HvlValue> DynArraySlot::SnapshotBoxed() const {
  if (packed_kind_ == PackedElemKind::kBoxed) {
    return std::get<0>(storage_);
  }
  std::vector<HvlValue> out;
  const size_t n = Size();
  out.reserve(n);
  for (size_t i = 0u; i < n; ++i) {
    out.push_back(Get(i));
  }
  return out;
}

std::vector<HvlValue>& DynArraySlot::BoxedElems() {
  EnsureBoxed();
  return std::get<0>(storage_);
}

PackedReductionResult DynArraySlot::ReducePacked(PackedReduceOp op) const noexcept {
  return VariantReducePacked(storage_, op, elem_width, elem_signed);
}

}  // namespace svpp::sim
