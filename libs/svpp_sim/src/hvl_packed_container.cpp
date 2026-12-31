// =============================================================================
// hvl_packed_container.cpp — Compact Packed 2-State DynArray & Queue Storage
// =============================================================================

/// @file hvl_packed_container.cpp
/// @brief Implements compact packed 2-state storage (`uint8_t`/`uint16_t`/
///        `uint32_t`/`uint64_t`) and boxed fallback methods for
///        `svpp::sim::DynArraySlot` and `svpp::sim::QueueSlot`.

#include "svpp/sim/hvl_heap.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <type_traits>
#include <utility>

namespace svpp::sim {

namespace {

[[nodiscard]] constexpr uint64_t MaskForWidth(uint32_t width) noexcept {
  if (width == 0u) {
    return 0ULL;
  }
  if (width >= 64u) {
    return ~0ULL;
  }
  return (uint64_t{1} << width) - 1ULL;
}

[[nodiscard]] uint64_t PackLogicToU64(const Logic4& bits, uint32_t elem_width) noexcept {
  const auto vw = bits.ValWords();
  const auto xw = bits.XzWords();
  uint64_t lo = vw.empty() ? 0ULL : static_cast<uint64_t>(vw[0] & ~xw[0]);
  if (vw.size() > 1u) {
    lo |= static_cast<uint64_t>(vw[1] & ~xw[1]) << 32u;
  }
  const uint32_t sw = bits.Width();
  if (sw > 0u && sw < elem_width && sw < 64u && bits.IsSigned() &&
      ((lo >> (sw - 1u)) & 1ULL) != 0ULL) {
    lo |= (~0ULL << sw);
  }
  return lo & MaskForWidth(elem_width);
}

[[nodiscard]] int64_t SignExtendU64(uint64_t raw, uint32_t width) noexcept {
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

[[nodiscard]] bool BoxedValueLess(const HvlValue& a, const HvlValue& b) {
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

template <template <typename...> class Seq>
void EmplaceEmptyKind(std::variant<Seq<HvlValue>, Seq<uint8_t>, Seq<uint16_t>, Seq<uint32_t>,
                                   Seq<uint64_t>>& storage,
                      PackedElemKind kind) {
  switch (kind) {
    case PackedElemKind::kU8:
      storage.template emplace<Seq<uint8_t>>();
      break;
    case PackedElemKind::kU16:
      storage.template emplace<Seq<uint16_t>>();
      break;
    case PackedElemKind::kU32:
      storage.template emplace<Seq<uint32_t>>();
      break;
    case PackedElemKind::kU64:
      storage.template emplace<Seq<uint64_t>>();
      break;
    case PackedElemKind::kBoxed:
      storage.template emplace<Seq<HvlValue>>();
      break;
  }
}

template <typename SlotT, template <typename...> class Seq>
void InitSlotStorageImpl(SlotT& slot,
                         std::variant<Seq<HvlValue>, Seq<uint8_t>, Seq<uint16_t>, Seq<uint32_t>,
                                      Seq<uint64_t>>& storage,
                         PackedElemKind& packed_kind) {
  const PackedElemKind target = slot.ExpectedPackedKind();
  if (target == packed_kind) {
    return;
  }
  if (slot.Size() == 0u) {
    packed_kind = target;
    EmplaceEmptyKind<Seq>(storage, target);
    return;
  }
  std::vector<HvlValue> snap = slot.SnapshotBoxed();
  packed_kind = target;
  EmplaceEmptyKind<Seq>(storage, target);
  for (HvlValue& hv : snap) {
    slot.PushBack(std::move(hv));
  }
}

template <typename SlotT, template <typename...> class Seq>
void EnsureBoxedImpl(const SlotT& slot,
                     std::variant<Seq<HvlValue>, Seq<uint8_t>, Seq<uint16_t>, Seq<uint32_t>,
                                  Seq<uint64_t>>& storage,
                     PackedElemKind& packed_kind) {
  if (packed_kind == PackedElemKind::kBoxed) {
    return;
  }
  const uint32_t w = slot.elem_width;
  const bool sg = slot.elem_signed;
  Seq<HvlValue> boxed;
  if constexpr (std::is_same_v<Seq<HvlValue>, std::vector<HvlValue>>) {
    boxed.reserve(slot.Size());
  }
  std::visit(
      [&](const auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          for (ElemT raw : seq) {
            boxed.push_back(
                HvlValue::FromLogic(Logic4::FromU64(w, static_cast<uint64_t>(raw), sg)));
          }
        }
      },
      storage);
  storage.template emplace<Seq<HvlValue>>(std::move(boxed));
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

template <typename SlotT, typename SeqVariant, typename ValT>
void VariantPushFrontValue(SlotT& slot, SeqVariant& storage, PackedElemKind packed_kind,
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

template <typename SlotT, typename SeqVariant, typename ValT>
void VariantInsertValue(SlotT& slot, SeqVariant& storage, PackedElemKind packed_kind, size_t idx,
                        ValT&& val) {
  if (packed_kind != PackedElemKind::kBoxed) {
    if (val.is_string || slot.ExpectedPackedKind() != packed_kind) {
      slot.EnsureBoxed();
    } else {
      const uint64_t raw = PackLogicToU64(val.bits, slot.elem_width);
      std::visit(
          [idx, raw](auto& seq) {
            using ElemT = typename std::decay_t<decltype(seq)>::value_type;
            if constexpr (!std::is_same_v<ElemT, HvlValue>) {
              seq.insert(seq.begin() + static_cast<std::ptrdiff_t>(idx), static_cast<ElemT>(raw));
            }
          },
          storage);
      return;
    }
  }
  auto& boxed = std::get<0>(storage);
  boxed.insert(boxed.begin() + static_cast<std::ptrdiff_t>(idx), std::forward<ValT>(val));
}

template <typename SeqVariant>
void VariantSort(SeqVariant& storage, uint32_t elem_width, bool elem_signed, bool descending) {
  std::visit(
      [elem_width, elem_signed, descending](auto& seq) {
        using ElemT = typename std::decay_t<decltype(seq)>::value_type;
        if constexpr (std::is_same_v<ElemT, HvlValue>) {
          std::stable_sort(seq.begin(), seq.end(), [descending](const HvlValue& a,
                                                                const HvlValue& b) {
            return descending ? BoxedValueLess(b, a) : BoxedValueLess(a, b);
          });
        } else if (elem_signed) {
          std::stable_sort(seq.begin(), seq.end(), [elem_width, descending](ElemT a, ElemT b) {
            const int64_t sa = SignExtendU64(static_cast<uint64_t>(a), elem_width);
            const int64_t sb = SignExtendU64(static_cast<uint64_t>(b), elem_width);
            return descending ? (sb < sa) : (sa < sb);
          });
        } else if (descending) {
          std::stable_sort(seq.begin(), seq.end(), [](ElemT a, ElemT b) { return b < a; });
        } else {
          std::stable_sort(seq.begin(), seq.end());
        }
      },
      storage);
}

template <typename DstStorage, typename SrcStorage>
void CopyMatchingPacked(DstStorage& dst, const SrcStorage& src, size_t count) {
  std::visit(
      [&dst, count](const auto& sseq) {
        using ElemT = typename std::decay_t<decltype(sseq)>::value_type;
        if constexpr (!std::is_same_v<ElemT, HvlValue>) {
          using TargetSeq =
              std::conditional_t<std::is_same_v<DstStorage, DynArraySlot::Storage>,
                                 std::vector<ElemT>, std::deque<ElemT>>;
          if (auto* dseq = std::get_if<TargetSeq>(&dst); dseq != nullptr) {
            dseq->assign(sseq.begin(), sseq.begin() + static_cast<std::ptrdiff_t>(count));
          }
        }
      },
      src);
}

}  // namespace

// =============================================================================
// QueueSlot
// =============================================================================

void QueueSlot::InitPackedStorage() {
  InitSlotStorageImpl<QueueSlot, std::deque>(*this, storage_, packed_kind_);
}

void QueueSlot::EnsureBoxed() {
  EnsureBoxedImpl<QueueSlot, std::deque>(*this, storage_, packed_kind_);
}

uint64_t QueueSlot::ElemBytes() const noexcept {
  return VariantElemBytes(storage_, packed_kind_);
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

void QueueSlot::PushFront(const HvlValue& val) {
  VariantPushFrontValue(*this, storage_, packed_kind_, val);
}

void QueueSlot::PushFront(HvlValue&& val) {
  VariantPushFrontValue(*this, storage_, packed_kind_, std::move(val));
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

void QueueSlot::Insert(size_t idx, const HvlValue& val) {
  VariantInsertValue(*this, storage_, packed_kind_, idx, val);
}

void QueueSlot::Insert(size_t idx, HvlValue&& val) {
  VariantInsertValue(*this, storage_, packed_kind_, idx, std::move(val));
}

void QueueSlot::Erase(size_t idx) {
  std::visit(
      [idx](auto& seq) { seq.erase(seq.begin() + static_cast<std::ptrdiff_t>(idx)); }, storage_);
}

void QueueSlot::Clear() noexcept {
  std::visit([](auto& seq) noexcept { seq.clear(); }, storage_);
}

void QueueSlot::Reverse() noexcept {
  std::visit([](auto& seq) noexcept { std::reverse(seq.begin(), seq.end()); }, storage_);
}

void QueueSlot::SortInPlace(bool descending) {
  VariantSort(storage_, elem_width, elem_signed, descending);
}

void QueueSlot::CopyStorageFrom(const QueueSlot& src, size_t max_count) {
  const size_t n = std::min(src.Size(), max_count);
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    CopyMatchingPacked(storage_, src.storage_, n);
    return;
  }
  Clear();
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
}

void QueueSlot::CopyStorageFrom(const DynArraySlot& src, size_t max_count) {
  const size_t n = std::min(src.Size(), max_count);
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    CopyMatchingPacked(storage_, src.storage_, n);
    return;
  }
  Clear();
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
}

void QueueSlot::AssignFromBoxed(std::vector<HvlValue>&& vals) {
  Clear();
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

// =============================================================================
// DynArraySlot
// =============================================================================

void DynArraySlot::InitPackedStorage() {
  InitSlotStorageImpl<DynArraySlot, std::vector>(*this, storage_, packed_kind_);
}

void DynArraySlot::EnsureBoxed() {
  EnsureBoxedImpl<DynArraySlot, std::vector>(*this, storage_, packed_kind_);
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
      const uint64_t raw = PackLogicToU64(fill.bits, elem_width);
      std::visit(
          [n, raw](auto& vec) {
            using ElemT = typename std::decay_t<decltype(vec)>::value_type;
            if constexpr (!std::is_same_v<ElemT, HvlValue>) {
              vec.resize(n, static_cast<ElemT>(raw));
            }
          },
          storage_);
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

void DynArraySlot::PushBack(const HvlValue& val) {
  VariantPushBackValue(*this, storage_, packed_kind_, val);
}

void DynArraySlot::PushBack(HvlValue&& val) {
  VariantPushBackValue(*this, storage_, packed_kind_, std::move(val));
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

void DynArraySlot::CopyStorageFrom(const DynArraySlot& src) {
  const size_t n = src.Size();
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    CopyMatchingPacked(storage_, src.storage_, n);
    return;
  }
  Clear();
  Reserve(n);
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
}

void DynArraySlot::CopyStorageFrom(const QueueSlot& src, size_t max_count) {
  const size_t n = std::min(src.Size(), max_count);
  if (packed_kind_ != PackedElemKind::kBoxed && packed_kind_ == src.packed_kind_ &&
      elem_width == src.elem_width) {
    CopyMatchingPacked(storage_, src.storage_, n);
    return;
  }
  Clear();
  Reserve(n);
  for (size_t i = 0u; i < n; ++i) {
    PushBack(src.Get(i));
  }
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

}  // namespace svpp::sim
