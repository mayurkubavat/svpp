// =============================================================================
// hvl_packed_container.cpp — Compact Packed Ring-Buffer QueueSlot Storage
// =============================================================================

/// @file hvl_packed_container.cpp
/// @brief Implements compact power-of-two `PackedRingBuf<T>` storage and boxed
///        fallback methods for `svpp::sim::QueueSlot`.

#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>

#include "hvl_packed_internal.hpp"

namespace svpp::sim {

using namespace packed_detail;

namespace {

template <typename ValT>
void QueuePushFrontValue(QueueSlot& slot, QueueSlot::Storage& storage, PackedElemKind packed_kind,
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
              seq.push_front(static_cast<ElemT>(raw));
            }
          },
          storage);
      return;
    }
  }
  std::get<0>(storage).push_front(std::forward<ValT>(val));
}

template <typename ValT>
void QueueInsertValue(QueueSlot& slot, QueueSlot::Storage& storage, PackedElemKind packed_kind,
                      size_t idx, ValT&& val) {
  if (packed_kind != PackedElemKind::kBoxed) {
    if (val.is_string || slot.ExpectedPackedKind() != packed_kind) {
      slot.EnsureBoxed();
    } else {
      const uint64_t raw = PackLogicToU64(val.bits, slot.elem_width);
      std::visit(
          [idx, raw](auto& seq) {
            using ElemT = typename std::decay_t<decltype(seq)>::value_type;
            if constexpr (!std::is_same_v<ElemT, HvlValue>) {
              seq.insert(idx, static_cast<ElemT>(raw));
            }
          },
          storage);
      return;
    }
  }
  auto& boxed = std::get<0>(storage);
  boxed.insert(boxed.begin() + static_cast<std::ptrdiff_t>(idx), std::forward<ValT>(val));
}

void AppendMatchingQueueToQueue(QueueSlot::Storage& dst, const QueueSlot::Storage& src,
                                size_t count) {
  std::visit(
      [&dst, count](const auto& sring) {
        using ElemT = typename std::decay_t<decltype(sring)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          if (auto* dring = std::get_if<PackedRingBuf<ElemT>>(&dst); dring != nullptr) {
            dring->AppendFromRing(sring, count);
          }
        }
      },
      src);
}

void AppendMatchingDynToQueue(QueueSlot::Storage& dst, const DynArraySlot::Storage& src,
                              size_t count) {
  std::visit(
      [&dst, count](const auto& svec) {
        using ElemT = typename std::decay_t<decltype(svec)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          if (auto* dring = std::get_if<PackedRingBuf<ElemT>>(&dst); dring != nullptr) {
            dring->AppendFromSpan(svec.data(), count);
          }
        }
      },
      src);
}

}  // namespace

void QueueSlot::InitPackedStorage() {
  InitSlotStorageImpl(*this, storage_, packed_kind_);
}

void QueueSlot::EnsureBoxed() {
  EnsureBoxedImpl(*this, storage_, packed_kind_);
}

uint64_t QueueSlot::ElemBytes() const noexcept {
  return VariantElemBytes(storage_, packed_kind_);
}

uint64_t QueueSlot::CapacityBytes() const noexcept {
  if (packed_kind_ == PackedElemKind::kBoxed) {
    return ElemBytes();
  }
  return std::visit(
      [](const auto& seq) noexcept -> uint64_t {
        if constexpr (requires { seq.capacity_bytes(); }) {
          return static_cast<uint64_t>(seq.capacity_bytes());
        } else {
          return 0u;
        }
      },
      storage_);
}

void QueueSlot::Reserve(size_t n) {
  if (packed_kind_ == PackedElemKind::kBoxed) {
    return;
  }
  std::visit(
      [n](auto& seq) {
        if constexpr (requires { seq.reserve(n); }) {
          seq.reserve(n);
        }
      },
      storage_);
}

uint64_t QueueSlot::SingleElemBytes(const HvlValue& val) const noexcept {
  if (packed_kind_ != PackedElemKind::kBoxed && !val.is_string &&
      ExpectedPackedKind() == packed_kind_) {
    return static_cast<uint64_t>(PackedStrideBytes());
  }
  return HvlHeap::EstimateValueBytes(val);
}

uint64_t QueueSlot::PushDeltaBytes(const HvlValue& val) const noexcept {
  return VariantPushDeltaBytes(*this, storage_, packed_kind_, val);
}

std::pair<uint64_t, uint64_t> QueueSlot::SetBytesTransition(size_t idx,
                                                            const HvlValue& val) const noexcept {
  return VariantSetBytesTransition(*this, storage_, packed_kind_, idx, val);
}

size_t QueueSlot::Size() const noexcept {
  return VariantSize(storage_);
}

HvlValue QueueSlot::Get(size_t idx) const {
  return VariantGet(storage_, idx, elem_width, elem_signed);
}

uint64_t QueueSlot::GetU64(size_t idx) const noexcept {
  return VariantGetU64(storage_, idx);
}

uint32_t QueueSlot::GetHandle(size_t idx) const noexcept {
  return (packed_kind_ == PackedElemKind::kBoxed) ? std::get<0>(storage_)[idx].AsHandle() : 0u;
}

void QueueSlot::Set(size_t idx, const HvlValue& val) {
  VariantSetValue(*this, storage_, packed_kind_, idx, val);
}

void QueueSlot::Set(size_t idx, HvlValue&& val) {
  VariantSetValue(*this, storage_, packed_kind_, idx, std::move(val));
}

void QueueSlot::SetU64(size_t idx, uint64_t val) noexcept {
  VariantSetU64(storage_, idx, val, elem_width, elem_signed);
}

void QueueSlot::PushBack(const HvlValue& val) {
  VariantPushBackValue(*this, storage_, packed_kind_, val);
}

void QueueSlot::PushBack(HvlValue&& val) {
  VariantPushBackValue(*this, storage_, packed_kind_, std::move(val));
}

void QueueSlot::PushBackU64(uint64_t val) {
  VariantPushBackU64(storage_, val, elem_width, elem_signed);
}

void QueueSlot::PushFront(const HvlValue& val) {
  QueuePushFrontValue(*this, storage_, packed_kind_, val);
}

void QueueSlot::PushFront(HvlValue&& val) {
  QueuePushFrontValue(*this, storage_, packed_kind_, std::move(val));
}

void QueueSlot::PushFrontU64(uint64_t val) {
  const uint64_t masked = val & MaskForWidth(elem_width);
  std::visit(
      [masked, w = elem_width, sg = elem_signed](auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          seq.push_front(HvlValue::FromLogic(Logic4::FromU64(w, masked, sg)));
        } else {
          seq.push_front(static_cast<ElemT>(masked));
        }
      },
      storage_);
}

HvlValue QueueSlot::PopBack() {
  const uint32_t w = elem_width;
  const bool sg = elem_signed;
  return std::visit(
      [w, sg](auto& seq) -> HvlValue {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          HvlValue out = std::move(seq.back());
          seq.pop_back();
          return out;
        } else {
          const ElemT raw = seq.back();
          seq.pop_back();
          return HvlValue::FromLogic(Logic4::FromU64(w, static_cast<uint64_t>(raw), sg));
        }
      },
      storage_);
}

HvlValue QueueSlot::PopFront() {
  const uint32_t w = elem_width;
  const bool sg = elem_signed;
  return std::visit(
      [w, sg](auto& seq) -> HvlValue {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          HvlValue out = std::move(seq.front());
          seq.pop_front();
          return out;
        } else {
          const ElemT raw = seq.front();
          seq.pop_front();
          return HvlValue::FromLogic(Logic4::FromU64(w, static_cast<uint64_t>(raw), sg));
        }
      },
      storage_);
}

uint64_t QueueSlot::PopBackU64() noexcept {
  return std::visit(
      [](auto& seq) noexcept -> uint64_t {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          const uint64_t out = seq.back().is_string ? 0ULL : seq.back().bits.ToU64().value_or(0ULL);
          seq.pop_back();
          return out;
        } else {
          const ElemT raw = seq.back();
          seq.pop_back();
          return static_cast<uint64_t>(raw);
        }
      },
      storage_);
}

uint64_t QueueSlot::PopFrontU64() noexcept {
  return std::visit(
      [](auto& seq) noexcept -> uint64_t {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          const uint64_t out =
              seq.front().is_string ? 0ULL : seq.front().bits.ToU64().value_or(0ULL);
          seq.pop_front();
          return out;
        } else {
          const ElemT raw = seq.front();
          seq.pop_front();
          return static_cast<uint64_t>(raw);
        }
      },
      storage_);
}

void QueueSlot::Insert(size_t idx, const HvlValue& val) {
  QueueInsertValue(*this, storage_, packed_kind_, idx, val);
}

void QueueSlot::Insert(size_t idx, HvlValue&& val) {
  QueueInsertValue(*this, storage_, packed_kind_, idx, std::move(val));
}

void QueueSlot::InsertU64(size_t idx, uint64_t val) {
  const uint64_t masked = val & MaskForWidth(elem_width);
  std::visit(
      [idx, masked, w = elem_width, sg = elem_signed](auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          seq.insert(seq.begin() + static_cast<std::ptrdiff_t>(idx),
                     HvlValue::FromLogic(Logic4::FromU64(w, masked, sg)));
        } else {
          seq.insert(idx, static_cast<ElemT>(masked));
        }
      },
      storage_);
}

void QueueSlot::Erase(size_t idx) {
  std::visit(
      [idx](auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          seq.erase(seq.begin() + static_cast<std::ptrdiff_t>(idx));
        } else {
          seq.erase(idx);
        }
      },
      storage_);
}

void QueueSlot::Clear() noexcept {
  std::visit([](auto& seq) noexcept { seq.clear(); }, storage_);
}

void QueueSlot::Reverse() noexcept {
  std::visit(
      [](auto& seq) noexcept {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          std::reverse(seq.begin(), seq.end());
        } else {
          seq.Reverse();
        }
      },
      storage_);
}

void QueueSlot::SortInPlace(bool descending) {
  VariantSort(storage_, elem_width, elem_signed, descending);
}

void QueueSlot::AppendPackedFrom(const QueueSlot& src, size_t max_count) {
  const size_t n = std::min(src.Size(), max_count);
  if (n == 0u) {
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    AppendMatchingQueueToQueue(storage_, src.storage_, n);
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && src.IsPacked()) {
    Reserve(Size() + n);
    for (size_t i = 0u; i < n; ++i) {
      PushBackU64(WidenPackedElem(src.GetU64(i), src.elem_width, src.elem_signed, elem_width));
    }
    return;
  }
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
}

void QueueSlot::AppendPackedFrom(const DynArraySlot& src, size_t max_count) {
  const size_t n = std::min(src.Size(), max_count);
  if (n == 0u) {
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    AppendMatchingDynToQueue(storage_, src.storage_, n);
    return;
  }
  if (packed_kind_ != PackedElemKind::kBoxed && src.IsPacked()) {
    Reserve(Size() + n);
    for (size_t i = 0u; i < n; ++i) {
      PushBackU64(WidenPackedElem(src.GetU64(i), src.elem_width, src.elem_signed, elem_width));
    }
    return;
  }
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
}

void QueueSlot::CopyStorageFrom(const QueueSlot& src, size_t max_count) {
  if (this == &src) {
    while (Size() > max_count) {
      if (IsPacked()) {
        (void)PopBackU64();
      } else {
        (void)PopBack();
      }
    }
    return;
  }
  Clear();
  AppendPackedFrom(src, max_count);
}

void QueueSlot::CopyStorageFrom(const DynArraySlot& src, size_t max_count) {
  Clear();
  AppendPackedFrom(src, max_count);
}

void QueueSlot::AssignFromBoxed(std::vector<HvlValue>&& vals) {
  Clear();
  if (packed_kind_ != PackedElemKind::kBoxed) {
    Reserve(vals.size());
  }
  for (HvlValue& hv : vals) {
    PushBack(std::move(hv));
  }
}

std::vector<HvlValue> QueueSlot::SnapshotBoxed() const {
  std::vector<HvlValue> out;
  const size_t n = Size();
  out.reserve(n);
  for (size_t i = 0u; i < n; ++i) {
    out.push_back(Get(i));
  }
  return out;
}

std::deque<HvlValue>& QueueSlot::BoxedElems() {
  EnsureBoxed();
  return std::get<0>(storage_);
}

PackedReductionResult QueueSlot::ReducePacked(PackedReduceOp op) const noexcept {
  return VariantReducePacked(storage_, op, elem_width, elem_signed);
}

std::shared_ptr<const uint8_t> QueueSlot::Bind(size_t index) {
  std::erase_if(references, [](const Reference& ref) { return ref.token.expired(); });
  for (const auto& ref : references) {
    if (ref.index == index) {
      return ref.token.lock();
    }
  }
  auto token = std::make_shared<const uint8_t>(uint8_t{0});
  references.push_back(Reference{.token = token, .index = index});
  return token;
}

std::optional<HvlValue> QueueSlot::ReadRef(const std::shared_ptr<const uint8_t>& token) const {
  for (const auto& ref : references) {
    if (ref.token.lock() == token) {
      return (ref.index && *ref.index < Size()) ? Get(*ref.index) : ref.detached;
    }
  }
  return std::nullopt;
}

bool QueueSlot::WriteRef(const std::shared_ptr<const uint8_t>& token, const HvlValue& value) {
  for (auto& ref : references) {
    if (ref.token.lock() == token) {
      if (ref.index && *ref.index < Size()) {
        Set(*ref.index, value);
      } else {
        ref.detached = value;
      }
      return true;
    }
  }
  return false;
}

void QueueSlot::BeforeErase(size_t index, size_t count) {
  for (auto& ref : references) {
    if (!ref.index || *ref.index < index || ref.token.expired()) {
      continue;
    }
    if (*ref.index < index + count) {
      ref.detached = Get(*ref.index);
      ref.index.reset();
    } else {
      *ref.index -= count;
    }
  }
}

void QueueSlot::BeforeInsert(size_t index) {
  for (auto& ref : references) {
    if (ref.index && *ref.index >= index) {
      ++*ref.index;
    }
  }
}

}  // namespace svpp::sim
