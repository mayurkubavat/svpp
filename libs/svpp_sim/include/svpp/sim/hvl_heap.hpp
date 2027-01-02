// =============================================================================
// svpp/sim/hvl_heap.hpp — Copyable Value-Semantic HVL Runtime Heap (`HvlHeap`)
// =============================================================================

/// @file hvl_heap.hpp
/// @brief Value-semantic runtime arena (`svpp::sim::HvlHeap`) and slot types
///        for dynamic SystemVerilog HVL constructs (IEEE 1800-2023 §6.16,
///        §7.5-§7.10, §8, §15, §25).
///
/// Manages dense, handle-indexed arenas for named `event`s, `semaphore`s,
/// `mailbox`es, queues (`T[$]`), dynamic arrays (`T[]`), associative arrays
/// (`T[K]`), OOP `class` instances, covergroup instances, and shared lexical
/// `fork..join` local-variable cells. Because every handle is stored in flat
/// value-semantic vectors with zero raw pointers, cloning `HvlHeap` for
/// `KernelSnapshot` rollback is a deterministic value copy.

#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/types.hpp"

namespace svpp::sim {

/// @brief Uniform runtime value cell stored in HVL collections and class object fields.
struct HvlValue {
  Logic4 bits = Logic4::Zero(32, true);  ///< 4-state bit-vector or handle payload.
  std::string str;                       ///< String payload when `is_string` is true.
  bool is_string = false;                ///< True when this cell stores a SystemVerilog `string`.

  /// @brief Creates an `HvlValue` wrapping a 4-state `Logic4` value.
  /// @param v 4-state logic value to store.
  /// @return Constructed `HvlValue`.
  [[nodiscard]] static HvlValue FromLogic(Logic4 v) {
    return HvlValue{.bits = std::move(v), .str = {}, .is_string = false};
  }

  /// @brief Creates an `HvlValue` wrapping a SystemVerilog `string`.
  /// @param s String value to store.
  /// @return Constructed `HvlValue` with `is_string == true`.
  [[nodiscard]] static HvlValue FromString(std::string s) {
    return HvlValue{.bits = Logic4::Zero(1), .str = std::move(s), .is_string = true};
  }

  /// @brief Creates an `HvlValue` encoding an opaque 1-based HVL handle.
  /// @param handle 32-bit handle value (`0` represents `null`).
  /// @return Constructed `HvlValue` storing @p handle in a 64-bit unsigned `Logic4`.
  [[nodiscard]] static HvlValue FromHandle(uint32_t handle) {
    return HvlValue{.bits = Logic4::FromU64(64, handle, false), .str = {}, .is_string = false};
  }

  /// @brief Decodes this cell's bit payload as a 32-bit HVL handle (`0` if invalid/X).
  /// @return Decoded 32-bit handle.
  [[nodiscard]] uint32_t AsHandle() const noexcept {
    return static_cast<uint32_t>(bits.ToU64().value_or(0));
  }
};

/// @brief Runtime state for a SystemVerilog named `event` handle (IEEE 1800 §15.5).
struct EventSlot {
  std::optional<uint64_t> last_triggered_time;  ///< Timestamp of the most recent `->` trigger.
  std::vector<ProcessId>
      waiters;  ///< Processes currently blocked on `@(ev)` or `wait(ev.triggered)`.
};

/// @brief Runtime state for a SystemVerilog `semaphore` handle (IEEE 1800 §15.3).
struct SemaphoreSlot {
  int64_t keys = 0;  ///< Available semaphore key count.

  /// @brief FIFO queue entry for a process blocked in `semaphore::get()`.
  struct Waiter {
    ProcessId proc = ProcessId::Invalid();  ///< Blocked process identifier.
    int64_t requested = 1;                  ///< Number of keys requested by `proc`.
  };

  std::deque<Waiter> waiters;  ///< FIFO queue of processes waiting for keys.
};

/// @brief Runtime state for a SystemVerilog `mailbox` handle (IEEE 1800 §15.4).
struct MailboxSlot {
  uint32_t bound = 0;          ///< Maximum entry count; `0` means unbounded (IEEE 1800 §15.4.1).
  std::deque<HvlValue> queue;  ///< Buffered mailbox message entries.
  std::deque<ProcessId> get_waiters;  ///< FIFO queue of processes blocked in `get()` / `peek()`.
  std::deque<ProcessId> put_waiters;  ///< FIFO queue of processes blocked in `put()`.
};

/// @brief Element storage layout selector for `DynArraySlot` and `QueueSlot`.
enum class PackedElemKind : uint8_t {
  kBoxed = 0,  ///< Boxed `HvlValue` elements (4-state, wide >64b, strings, handles, nested).
  kU8 = 1,     ///< Packed 1-byte 2-state elements (`width` in `[1, 8]`).
  kU16 = 2,    ///< Packed 2-byte 2-state elements (`width` in `[9, 16]`).
  kU32 = 4,    ///< Packed 4-byte 2-state elements (`width` in `[17, 32]`).
  kU64 = 8,    ///< Packed 8-byte 2-state elements (`width` in `[33, 64]`).
};

/// @brief Computes the compact packed storage kind for a dynamic array or queue element type.
/// @param width Element bit-width.
/// @param four_state True when elements require 4-state (`X`/`Z`) storage.
/// @param is_string True when elements are SystemVerilog strings.
/// @param is_handle True when elements store HVL object/container handles.
/// @param elem_kind Inner container kind for nested containers (`ir::HvlKind::kNone` for scalars).
/// @param has_handle_offsets True when packed struct elements embed handle subfields.
/// @return Selected `PackedElemKind` (`kU8`/`kU16`/`kU32`/`kU64` when eligible, else `kBoxed`).
[[nodiscard]] constexpr PackedElemKind ComputePackedElemKind(uint32_t width, bool four_state,
                                                             bool is_string, bool is_handle,
                                                             ir::HvlKind elem_kind,
                                                             bool has_handle_offsets) noexcept {
  if (four_state || is_string || is_handle || elem_kind != ir::HvlKind::kNone ||
      has_handle_offsets || width == 0u || width > 64u) {
    return PackedElemKind::kBoxed;
  }
  if (width <= 8u) {
    return PackedElemKind::kU8;
  }
  if (width <= 16u) {
    return PackedElemKind::kU16;
  }
  if (width <= 32u) {
    return PackedElemKind::kU32;
  }
  return PackedElemKind::kU64;
}

/// @brief Returns the per-element byte stride for a `PackedElemKind` (`sizeof(HvlValue)` if boxed).
/// @param kind Storage kind enumerator.
/// @return Element size in bytes (`1`, `2`, `4`, `8`, or `sizeof(HvlValue)`).
[[nodiscard]] constexpr size_t PackedElemStrideBytes(PackedElemKind kind) noexcept {
  switch (kind) {
    case PackedElemKind::kU8:
      return 1u;
    case PackedElemKind::kU16:
      return 2u;
    case PackedElemKind::kU32:
      return 4u;
    case PackedElemKind::kU64:
      return 8u;
    case PackedElemKind::kBoxed:
      return sizeof(HvlValue);
  }
  return sizeof(HvlValue);
}

/// @brief Extracts and masks the 2-state low 64 bits of @p bits for a packed element of
///        @p elem_width bits (IEEE 1800-2023 §6.11 X/Z-to-0 coercion and sign extension).
/// @param bits Source 4-state `Logic4` value.
/// @param elem_width Target packed element bit-width in `[1, 64]`.
/// @return Masked 2-state 64-bit payload.
[[nodiscard]] inline uint64_t PackLogicToU64(const Logic4& bits, uint32_t elem_width) noexcept {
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
  if (elem_width == 0u) {
    return 0ULL;
  }
  if (elem_width >= 64u) {
    return lo;
  }
  return lo & ((uint64_t{1} << elem_width) - 1ULL);
}

/// @brief Direct reduction operation kind for packed 2-state containers (IEEE 1800-2023 §7.12).
enum class PackedReduceOp : uint8_t {
  kSum = 0,  ///< Arithmetic sum (`sum`).
  kProduct,  ///< Arithmetic product (`product`).
  kAnd,      ///< Bitwise AND (`and`).
  kOr,       ///< Bitwise OR (`or`).
  kXor,      ///< Bitwise XOR (`xor`).
  kMin,      ///< Minimum element (`min`).
  kMax,      ///< Maximum element (`max`).
};

/// @brief Output of a direct unboxed reduction on a packed `DynArraySlot` or `QueueSlot`.
struct PackedReductionResult {
  uint64_t value = 0;      ///< Masked 2-state reduced result (valid when `has_value` is true).
  bool has_value = false;  ///< False when the container is empty.
};

/// @brief Compact power-of-two circular ring buffer for trivially copyable packed queue elements.
///
/// Uses a 32-byte header with zero heap allocation when empty and grows in powers of two starting
/// from 8–32 bytes instead of `std::deque`'s 4 KiB block granularity.
/// @tparam T Trivially copyable unsigned integer element type (`uint8_t`, `uint16_t`,
///           `uint32_t`, or `uint64_t`).
template <typename T>
class PackedRingBuf {
  static_assert(std::is_trivially_copyable_v<T>,
                "PackedRingBuf requires a trivially copyable element type");

 public:
  /// @brief Element value type stored in the ring buffer.
  using value_type = T;

  /// @brief Minimum non-empty capacity in elements (power of two).
  static constexpr size_t kMinCap = (sizeof(T) <= 2u) ? 8u : 4u;

  /// @brief Constructs an empty ring buffer with zero heap allocation.
  constexpr PackedRingBuf() noexcept = default;

  /// @brief Deep-copies elements from @p other into a fresh linearized buffer when non-empty.
  /// @param other Source ring buffer to copy.
  PackedRingBuf(const PackedRingBuf& other) {
    if (other.size_ == 0u) {
      return;
    }
    const size_t new_cap = std::bit_ceil(std::max(other.size_, kMinCap));
    data_ = std::make_unique<T[]>(new_cap);
    other.CopyToContiguous(data_.get(), other.size_);
    head_ = 0u;
    size_ = other.size_;
    cap_ = new_cap;
  }

  /// @brief Deep-copy assignment operator.
  /// @param other Source ring buffer to copy.
  /// @return Reference to `*this`.
  PackedRingBuf& operator=(const PackedRingBuf& other) {
    if (this == &other) {
      return *this;
    }
    if (other.size_ == 0u) {
      data_.reset();
      head_ = 0u;
      size_ = 0u;
      cap_ = 0u;
      return *this;
    }
    if (cap_ < other.size_) {
      const size_t new_cap = std::bit_ceil(std::max(other.size_, kMinCap));
      data_ = std::make_unique<T[]>(new_cap);
      cap_ = new_cap;
    }
    other.CopyToContiguous(data_.get(), other.size_);
    head_ = 0u;
    size_ = other.size_;
    return *this;
  }

  /// @brief Move constructor transferring buffer ownership in O(1).
  /// @param other Source ring buffer left empty.
  PackedRingBuf(PackedRingBuf&& other) noexcept
      : data_(std::move(other.data_)),
        head_(std::exchange(other.head_, 0u)),
        size_(std::exchange(other.size_, 0u)),
        cap_(std::exchange(other.cap_, 0u)) {}

  /// @brief Move assignment operator transferring buffer ownership in O(1).
  /// @param other Source ring buffer left empty.
  /// @return Reference to `*this`.
  PackedRingBuf& operator=(PackedRingBuf&& other) noexcept {
    if (this != &other) {
      data_ = std::move(other.data_);
      head_ = std::exchange(other.head_, 0u);
      size_ = std::exchange(other.size_, 0u);
      cap_ = std::exchange(other.cap_, 0u);
    }
    return *this;
  }

  /// @brief Destructor releasing any allocated ring storage.
  ~PackedRingBuf() = default;

  /// @brief Returns the number of elements currently stored.
  /// @return Element count.
  [[nodiscard]] size_t size() const noexcept { return size_; }

  /// @brief Returns true when zero elements are stored.
  /// @return True iff `size() == 0`.
  [[nodiscard]] bool empty() const noexcept { return size_ == 0u; }

  /// @brief Returns the currently allocated slot capacity in elements.
  /// @return Allocated power-of-two capacity (`0` when unallocated).
  [[nodiscard]] size_t capacity() const noexcept { return cap_; }

  /// @brief Returns the currently allocated heap storage size in bytes.
  /// @return Allocated payload size (`capacity() * sizeof(T)`).
  [[nodiscard]] size_t capacity_bytes() const noexcept { return cap_ * sizeof(T); }

  /// @brief Returns a mutable reference to element @p i (`i < size()`).
  /// @param i Zero-based logical element index.
  /// @return Mutable reference to element @p i.
  [[nodiscard]] T& operator[](size_t i) noexcept { return data_[(head_ + i) & (cap_ - 1u)]; }

  /// @brief Returns a const reference to element @p i (`i < size()`).
  /// @param i Zero-based logical element index.
  /// @return Const reference to element @p i.
  [[nodiscard]] const T& operator[](size_t i) const noexcept {
    return data_[(head_ + i) & (cap_ - 1u)];
  }

  /// @brief Returns a mutable reference to the front element (`!empty()`).
  /// @return Mutable reference to the front element.
  [[nodiscard]] T& front() noexcept { return data_[head_]; }

  /// @brief Returns a const reference to the front element (`!empty()`).
  /// @return Const reference to the front element.
  [[nodiscard]] const T& front() const noexcept { return data_[head_]; }

  /// @brief Returns a mutable reference to the back element (`!empty()`).
  /// @return Mutable reference to the back element.
  [[nodiscard]] T& back() noexcept { return data_[(head_ + size_ - 1u) & (cap_ - 1u)]; }

  /// @brief Returns a const reference to the back element (`!empty()`).
  /// @return Const reference to the back element.
  [[nodiscard]] const T& back() const noexcept { return data_[(head_ + size_ - 1u) & (cap_ - 1u)]; }

  /// @brief Appends @p val to the back of the ring buffer.
  /// @param val Element value to append.
  void push_back(T val) {
    if (size_ == cap_) {
      GrowTo(size_ + 1u);
    }
    data_[(head_ + size_) & (cap_ - 1u)] = val;
    ++size_;
  }

  /// @brief Prepends @p val to the front of the ring buffer.
  /// @param val Element value to prepend.
  void push_front(T val) {
    if (size_ == cap_) {
      GrowTo(size_ + 1u);
    }
    head_ = (head_ - 1u) & (cap_ - 1u);
    data_[head_] = val;
    ++size_;
  }

  /// @brief Removes the front element if non-empty.
  void pop_front() noexcept {
    if (size_ == 0u) {
      return;
    }
    head_ = (head_ + 1u) & (cap_ - 1u);
    --size_;
    if (size_ == 0u) {
      head_ = 0u;
    }
  }

  /// @brief Removes the back element if non-empty.
  void pop_back() noexcept {
    if (size_ == 0u) {
      return;
    }
    --size_;
    if (size_ == 0u) {
      head_ = 0u;
    }
  }

  /// @brief Inserts @p val at logical index @p idx (`idx <= size()`).
  /// @param idx Zero-based insertion position.
  /// @param val Element value to insert.
  void insert(size_t idx, T val) {
    if (idx == 0u) {
      push_front(val);
      return;
    }
    if (idx >= size_) {
      push_back(val);
      return;
    }
    if (size_ == cap_) {
      GrowTo(size_ + 1u);
    }
    if (idx < size_ - idx) {
      head_ = (head_ - 1u) & (cap_ - 1u);
      ++size_;
      for (size_t i = 0u; i < idx; ++i) {
        (*this)[i] = (*this)[i + 1u];
      }
      (*this)[idx] = val;
    } else {
      ++size_;
      for (size_t i = size_ - 1u; i > idx; --i) {
        (*this)[i] = (*this)[i - 1u];
      }
      (*this)[idx] = val;
    }
  }

  /// @brief Erases the element at logical index @p idx (`idx < size()`).
  /// @param idx Zero-based index to erase.
  void erase(size_t idx) noexcept {
    if (idx >= size_) {
      return;
    }
    if (idx == 0u) {
      pop_front();
      return;
    }
    if (idx + 1u == size_) {
      pop_back();
      return;
    }
    if (idx < size_ - 1u - idx) {
      for (size_t i = idx; i > 0u; --i) {
        (*this)[i] = (*this)[i - 1u];
      }
      head_ = (head_ + 1u) & (cap_ - 1u);
      --size_;
    } else {
      for (size_t i = idx; i + 1u < size_; ++i) {
        (*this)[i] = (*this)[i + 1u];
      }
      --size_;
    }
  }

  /// @brief Removes all elements while retaining any allocated backing storage.
  void clear() noexcept {
    head_ = 0u;
    size_ = 0u;
  }

  /// @brief Ensures capacity for at least @p min_cap elements.
  /// @param min_cap Minimum required element capacity.
  void reserve(size_t min_cap) {
    if (min_cap > cap_) {
      GrowTo(min_cap);
    }
  }

  /// @brief Resizes the ring buffer to @p n elements, filling new slots with @p fill.
  /// @param n Target element count.
  /// @param fill Fill value for appended slots when growing.
  void resize(size_t n, T fill = T{}) {
    if (n <= size_) {
      size_ = n;
      if (size_ == 0u) {
        head_ = 0u;
      }
      return;
    }
    if (n > cap_) {
      GrowTo(n);
    }
    const size_t mask = cap_ - 1u;
    while (size_ < n) {
      data_[(head_ + size_) & mask] = fill;
      ++size_;
    }
  }

  /// @brief Replaces contents with @p count elements copied from contiguous array @p src.
  /// @param src Pointer to source elements (may be null when `count == 0`).
  /// @param count Number of elements to copy.
  void assign(const T* src, size_t count) {
    clear();
    AppendFromSpan(src, count);
  }

  /// @brief Copies up to @p count elements in logical order into contiguous buffer @p dst.
  /// @param dst Destination array with space for at least `std::min(count, size())` elements.
  /// @param count Maximum number of elements to copy.
  void CopyToContiguous(T* dst, size_t count) const noexcept {
    const size_t n = std::min(count, size_);
    if (n == 0u) {
      return;
    }
    const size_t first = std::min(n, cap_ - head_);
    std::memcpy(dst, data_.get() + head_, first * sizeof(T));
    if (n > first) {
      std::memcpy(dst + first, data_.get(), (n - first) * sizeof(T));
    }
  }

  /// @brief Appends @p count elements from contiguous buffer @p src using up to two `memcpy`s.
  /// @param src Pointer to source elements (must not alias this ring's tail).
  /// @param count Number of elements to append.
  void AppendFromSpan(const T* src, size_t count) {
    if (count == 0u) {
      return;
    }
    if (size_ + count > cap_) {
      GrowTo(size_ + count);
    }
    const size_t mask = cap_ - 1u;
    const size_t tail = (head_ + size_) & mask;
    const size_t first = std::min(count, cap_ - tail);
    std::memcpy(data_.get() + tail, src, first * sizeof(T));
    if (count > first) {
      std::memcpy(data_.get(), src + first, (count - first) * sizeof(T));
    }
    size_ += count;
  }

  /// @brief Appends up to @p max_count elements from another `PackedRingBuf` (safe for self-append).
  /// @param src Source ring buffer.
  /// @param max_count Maximum number of elements to append.
  void AppendFromRing(const PackedRingBuf& src,
                      size_t max_count = std::numeric_limits<size_t>::max()) {
    const size_t n = std::min(src.size_, max_count);
    if (n == 0u) {
      return;
    }
    if (size_ + n > cap_) {
      GrowTo(size_ + n);
    }
    const size_t s_first = std::min(n, src.cap_ - src.head_);
    AppendFromSpan(src.data_.get() + src.head_, s_first);
    if (n > s_first) {
      AppendFromSpan(src.data_.get(), n - s_first);
    }
  }

  /// @brief Reverses logical element order in place.
  void Reverse() noexcept {
    for (size_t i = 0u; i < size_ / 2u; ++i) {
      std::swap((*this)[i], (*this)[size_ - 1u - i]);
    }
  }

  /// @brief Reorders wrapped elements so they occupy `[0, size())` contiguously from index 0.
  void Linearize() {
    if (size_ == 0u) {
      head_ = 0u;
      return;
    }
    if (head_ == 0u) {
      return;
    }
    if (head_ + size_ <= cap_) {
      std::memmove(data_.get(), data_.get() + head_, size_ * sizeof(T));
      head_ = 0u;
      return;
    }
    auto next = std::make_unique<T[]>(cap_);
    CopyToContiguous(next.get(), size_);
    data_ = std::move(next);
    head_ = 0u;
  }

  /// @brief Returns a pointer to the backing buffer (contiguous over `[0, size())` after
  ///        `Linearize()`).
  /// @return Backing buffer pointer, or `nullptr` if unallocated.
  [[nodiscard]] T* LinearData() noexcept { return data_.get(); }

  /// @brief Invokes @p fn on each contiguous element segment (at most two segments) in order.
  /// @tparam Fn Callable accepting `(const T* ptr, size_t len)`.
  /// @param fn Visitor callable.
  template <typename Fn>
  void ForEachSegment(Fn&& fn) const {
    if (size_ == 0u) {
      return;
    }
    const size_t first = std::min(size_, cap_ - head_);
    fn(data_.get() + head_, first);
    if (size_ > first) {
      fn(data_.get(), size_ - first);
    }
  }

  /// @brief Element-wise equality comparison between two ring buffers.
  /// @param other Right-hand ring buffer.
  /// @return True iff sizes and all logical elements match.
  [[nodiscard]] bool operator==(const PackedRingBuf& other) const noexcept {
    if (size_ != other.size_) {
      return false;
    }
    for (size_t i = 0u; i < size_; ++i) {
      if ((*this)[i] != other[i]) {
        return false;
      }
    }
    return true;
  }

 private:
  void GrowTo(size_t min_cap) {
    const size_t target = std::bit_ceil(std::max(min_cap, kMinCap));
    const size_t new_cap = (cap_ == 0u) ? target : std::max(cap_ * 2u, target);
    auto next = std::make_unique<T[]>(new_cap);
    if (size_ > 0u) {
      CopyToContiguous(next.get(), size_);
    }
    data_ = std::move(next);
    head_ = 0u;
    cap_ = new_cap;
  }

  std::unique_ptr<T[]> data_;
  size_t head_ = 0;
  size_t size_ = 0;
  size_t cap_ = 0;
};

static_assert(sizeof(PackedRingBuf<uint8_t>) <= 32u, "PackedRingBuf header must stay <= 32 B");

struct DynArraySlot;

/// @brief Runtime state for a SystemVerilog queue (`T[$]`, IEEE 1800 §7.10).
struct QueueSlot {
  /// @brief Variant backing store holding boxed `HvlValue` or compact packed ring buffers.
  using Storage =
      std::variant<std::deque<HvlValue>, PackedRingBuf<uint8_t>, PackedRingBuf<uint16_t>,
                   PackedRingBuf<uint32_t>, PackedRingBuf<uint64_t>>;

  uint32_t elem_width = 32;     ///< Element bit-width for integral elements.
  bool elem_signed = true;      ///< Signedness for integral elements.
  bool elem_four_state = false; ///< True when integral elements default-initialize to X.
  bool elem_string = false;     ///< True when elements are SystemVerilog strings.
  bool elem_is_handle = false;  ///< True when elements store HVL object/container handles.
  uint32_t max_bound = 0;       ///< Maximum queue length (`0` means unbounded).
  uint32_t elem_max_bound = 0;  ///< Inner queue bound plus one for nested queues (`0` = unbounded).
  ir::HvlKind elem_kind = ir::HvlKind::kNone;  ///< Inner container kind for nested containers.
  std::vector<uint32_t>
      elem_handle_offsets;  ///< Bit offsets of handle subfields inside packed struct elements.
  std::vector<ir::HvlKind>
      elem_handle_kinds;  ///< Container kinds parallel to `elem_handle_offsets`.

  /// @brief Tracked `ref` argument handle that follows a queue element across shifts (IEEE 1800
  /// §7.10.3).
  ///
  /// The identity token is immutable while mutable values remain in each heap snapshot,
  /// including the last value of an element removed during a call.
  struct Reference {
    std::weak_ptr<const uint8_t>
        token;                    ///< Weak identity token shared with the caller's `ref` binding.
    std::optional<size_t> index;  ///< Live element index, or `std::nullopt` once detached.
    HvlValue detached;  ///< Preserved element value after erasure while `token` stays live.
  };

  std::vector<Reference>
      references;  ///< Active element `ref` bindings tracked across shifts/erases.

  /// @brief Selects packed or boxed storage matching this slot's current element metadata.
  void InitPackedStorage();

  /// @brief Converts packed element storage in-place to boxed `std::deque<HvlValue>`.
  void EnsureBoxed();

  /// @brief Returns the active storage kind (`kBoxed`, `kU8`, `kU16`, `kU32`, or `kU64`).
  /// @return Active `PackedElemKind`.
  [[nodiscard]] PackedElemKind GetPackedKind() const noexcept { return packed_kind_; }

  /// @brief Computes the storage kind implied by this slot's current metadata fields.
  /// @return Expected `PackedElemKind`.
  [[nodiscard]] PackedElemKind ExpectedPackedKind() const noexcept {
    return ComputePackedElemKind(elem_width, elem_four_state, elem_string, elem_is_handle,
                                 elem_kind, !elem_handle_offsets.empty());
  }

  /// @brief Returns true when elements are stored in compact 2-state packed form.
  /// @return True if `GetPackedKind() != PackedElemKind::kBoxed`.
  [[nodiscard]] bool IsPacked() const noexcept { return packed_kind_ != PackedElemKind::kBoxed; }

  /// @brief Returns the per-element stride in bytes (`1`, `2`, `4`, `8`, or `sizeof(HvlValue)`).
  /// @return Element stride in bytes.
  [[nodiscard]] size_t PackedStrideBytes() const noexcept {
    return PackedElemStrideBytes(packed_kind_);
  }

  /// @brief Returns the total estimated heap bytes occupied by stored queue elements.
  /// @return Estimated element storage size in bytes.
  [[nodiscard]] uint64_t ElemBytes() const noexcept;

  /// @brief Returns the allocated backing buffer capacity in bytes for packed storage (or
  ///        `ElemBytes()` when boxed).
  /// @return Allocated capacity in bytes.
  [[nodiscard]] uint64_t CapacityBytes() const noexcept;

  /// @brief Reserves ring-buffer capacity for at least @p n elements when packed (no-op if boxed).
  /// @param n Minimum element capacity to reserve.
  void Reserve(size_t n);

  /// @brief Estimates the heap byte footprint of storing @p val in this queue.
  /// @param val Element value to measure.
  /// @return Packed stride when packed, or `HvlHeap::EstimateValueBytes(val)` when boxed.
  [[nodiscard]] uint64_t SingleElemBytes(const HvlValue& val) const noexcept;

  /// @brief Computes the exact heap byte delta required to push or insert @p val, including any
  ///        packed-to-boxed demotion of existing elements.
  /// @param val Element value to be inserted or pushed.
  /// @return Net additional heap bytes required.
  [[nodiscard]] uint64_t PushDeltaBytes(const HvlValue& val) const noexcept;

  /// @brief Computes `{old_bytes, new_bytes}` for overwriting element @p idx with @p val,
  ///        including any packed-to-boxed demotion of existing elements.
  /// @param idx Zero-based index of the element being overwritten (`idx < Size()`).
  /// @param val Replacement element value.
  /// @return Pair `{old_bytes, new_bytes}` for `HvlHeap::AdjustSlotBytes`.
  [[nodiscard]] std::pair<uint64_t, uint64_t> SetBytesTransition(
      size_t idx, const HvlValue& val) const noexcept;

  /// @brief Returns the number of elements currently stored in the queue.
  /// @return Element count.
  [[nodiscard]] size_t Size() const noexcept;

  /// @brief Returns true when the queue contains zero elements.
  /// @return True if `Size() == 0`.
  [[nodiscard]] bool Empty() const noexcept { return Size() == 0u; }

  /// @brief Reads the element at zero-based index @p idx as an `HvlValue`.
  /// @param idx Zero-based element index (`idx < Size()`).
  /// @return Unpacked or boxed `HvlValue`.
  [[nodiscard]] HvlValue Get(size_t idx) const;

  /// @brief Reads the 2-state 64-bit representation of the element at @p idx.
  /// @param idx Zero-based element index (`idx < Size()`).
  /// @return Zero-extended low 64 bits (`0` if boxed and unknown/string).
  [[nodiscard]] uint64_t GetU64(size_t idx) const noexcept;

  /// @brief Decodes the element at @p idx as a 32-bit HVL handle (`0` when packed or null).
  /// @param idx Zero-based element index (`idx < Size()`).
  /// @return Decoded 32-bit handle.
  [[nodiscard]] uint32_t GetHandle(size_t idx) const noexcept;

  /// @brief Overwrites the element at @p idx with @p val (coercing X/Z to 0 when packed).
  /// @param idx Zero-based element index (`idx < Size()`).
  /// @param val Element value to store.
  void Set(size_t idx, const HvlValue& val);

  /// @brief Overwrites the element at @p idx with moved @p val (coercing X/Z to 0 when packed).
  /// @param idx Zero-based element index (`idx < Size()`).
  /// @param val Element value to move-store.
  void Set(size_t idx, HvlValue&& val);

  /// @brief Overwrites the element at @p idx with masked 2-state integer @p val.
  /// @param idx Zero-based element index (`idx < Size()`).
  /// @param val 2-state integer value masked to `elem_width` bits.
  void SetU64(size_t idx, uint64_t val) noexcept;

  /// @brief Appends @p val to the back of the queue.
  /// @param val Element value to append.
  void PushBack(const HvlValue& val);

  /// @brief Appends moved @p val to the back of the queue.
  /// @param val Element value to move-append.
  void PushBack(HvlValue&& val);

  /// @brief Appends masked 2-state integer @p val to the back without boxing `HvlValue`.
  /// @param val 2-state integer value masked to `elem_width` bits.
  void PushBackU64(uint64_t val);

  /// @brief Prepends @p val to the front of the queue.
  /// @param val Element value to prepend.
  void PushFront(const HvlValue& val);

  /// @brief Prepends moved @p val to the front of the queue.
  /// @param val Element value to move-prepend.
  void PushFront(HvlValue&& val);

  /// @brief Prepends masked 2-state integer @p val to the front without boxing `HvlValue`.
  /// @param val 2-state integer value masked to `elem_width` bits.
  void PushFrontU64(uint64_t val);

  /// @brief Removes and returns the back element of a non-empty queue.
  /// @return Removed back element value.
  [[nodiscard]] HvlValue PopBack();

  /// @brief Removes and returns the front element of a non-empty queue.
  /// @return Removed front element value.
  [[nodiscard]] HvlValue PopFront();

  /// @brief Removes and returns the back element of a non-empty queue as an unboxed `uint64_t`.
  /// @return Zero-extended masked 2-state back element value.
  [[nodiscard]] uint64_t PopBackU64() noexcept;

  /// @brief Removes and returns the front element of a non-empty queue as an unboxed `uint64_t`.
  /// @return Zero-extended masked 2-state front element value.
  [[nodiscard]] uint64_t PopFrontU64() noexcept;

  /// @brief Inserts @p val at zero-based position @p idx (`idx <= Size()`).
  /// @param idx Zero-based insertion position.
  /// @param val Element value to insert.
  void Insert(size_t idx, const HvlValue& val);

  /// @brief Inserts moved @p val at zero-based position @p idx (`idx <= Size()`).
  /// @param idx Zero-based insertion position.
  /// @param val Element value to move-insert.
  void Insert(size_t idx, HvlValue&& val);

  /// @brief Inserts masked 2-state integer @p val at @p idx without boxing `HvlValue`.
  /// @param idx Zero-based insertion position (`idx <= Size()`).
  /// @param val 2-state integer value masked to `elem_width` bits.
  void InsertU64(size_t idx, uint64_t val);

  /// @brief Appends up to @p max_count elements from @p src queue using bulk packed copy when
  ///        compatible (safe for self-append).
  /// @param src Source queue slot.
  /// @param max_count Maximum number of elements to append.
  void AppendPackedFrom(const QueueSlot& src,
                        size_t max_count = std::numeric_limits<size_t>::max());

  /// @brief Appends up to @p max_count elements from @p src dynamic array using bulk packed copy
  ///        when compatible.
  /// @param src Source dynamic array slot.
  /// @param max_count Maximum number of elements to append.
  void AppendPackedFrom(const DynArraySlot& src,
                        size_t max_count = std::numeric_limits<size_t>::max());

  /// @brief Runs a direct unboxed reduction (`sum`, `product`, `and`, `or`, `xor`, `min`, `max`)
  ///        over packed storage.
  /// @param op Reduction operation selector.
  /// @return Reduced value and non-empty flag.
  [[nodiscard]] PackedReductionResult ReducePacked(PackedReduceOp op) const noexcept;

  /// @brief Erases the element at zero-based position @p idx (`idx < Size()`).
  /// @param idx Zero-based index to erase.
  void Erase(size_t idx);

  /// @brief Removes all elements from the queue while preserving its storage kind.
  void Clear() noexcept;

  /// @brief Reverses element order in place without boxing packed elements.
  void Reverse() noexcept;

  /// @brief Sorts elements in place in ascending or descending order without boxing packed data.
  /// @param descending True for descending (`rsort`), false for ascending (`sort`).
  void SortInPlace(bool descending);

  /// @brief Copies up to @p max_count elements from @p src queue, using direct copy when packed.
  /// @param src Source queue slot.
  /// @param max_count Maximum number of elements to copy.
  void CopyStorageFrom(const QueueSlot& src,
                       size_t max_count = std::numeric_limits<size_t>::max());

  /// @brief Copies up to @p max_count elements from @p src dynamic array into this queue.
  /// @param src Source dynamic array slot.
  /// @param max_count Maximum number of elements to copy.
  void CopyStorageFrom(const DynArraySlot& src,
                       size_t max_count = std::numeric_limits<size_t>::max());

  /// @brief Replaces contents from a vector of boxed `HvlValue`s, packing when eligible.
  /// @param vals Source values to assign.
  void AssignFromBoxed(std::vector<HvlValue>&& vals);

  /// @brief Returns a boxed `std::vector<HvlValue>` snapshot of all elements.
  /// @return Vector containing unpacked/copied element values.
  [[nodiscard]] std::vector<HvlValue> SnapshotBoxed() const;

  /// @brief Demotes to boxed storage if needed and returns mutable access to the boxed deque.
  /// @return Mutable reference to `std::deque<HvlValue>`.
  [[nodiscard]] std::deque<HvlValue>& BoxedElems();

  /// @brief Returns read-only pointer to the boxed deque if currently boxed, else `nullptr`.
  /// @return Const pointer to `std::deque<HvlValue>` or `nullptr` when packed.
  [[nodiscard]] const std::deque<HvlValue>* TryBoxedElems() const noexcept {
    return std::get_if<std::deque<HvlValue>>(&storage_);
  }

  /// @brief Creates a `ref` identity token bound to the element currently at @p index.
  /// @param index Zero-based element index in the queue.
  /// @return Shared identity token used to read or write via `ReadRef()` / `WriteRef()`.
  std::shared_ptr<const uint8_t> Bind(size_t index);

  /// @brief Reads the live or detached `HvlValue` associated with a previously bound `ref` token.
  /// @param token Identity token returned by `Bind()`.
  /// @return Resolved `HvlValue`, or `std::nullopt` if @p token is unknown.
  [[nodiscard]] std::optional<HvlValue> ReadRef(
      const std::shared_ptr<const uint8_t>& token) const;

  /// @brief Writes @p value to the live or detached element associated with a bound `ref` token.
  /// @param token Identity token returned by `Bind()`.
  /// @param value New value to store.
  /// @return True if @p token was found and updated; false otherwise.
  bool WriteRef(const std::shared_ptr<const uint8_t>& token, const HvlValue& value);

  /// @brief Updates tracked `ref` bindings immediately prior to erasing @p count elements at @p
  /// index.
  /// @param index Starting zero-based index of the erasure.
  /// @param count Number of contiguous elements being erased.
  void BeforeErase(size_t index, size_t count = 1);

  /// @brief Updates tracked `ref` bindings immediately prior to inserting an element at @p index.
  /// @param index Zero-based insertion index.
  void BeforeInsert(size_t index);

 private:
  friend struct DynArraySlot;
  PackedElemKind packed_kind_ = PackedElemKind::kBoxed;
  Storage storage_{std::in_place_index<0>};
};

/// @brief Runtime state for a SystemVerilog dynamic or unpacked array (`T[]`, IEEE 1800 §7.5).
struct DynArraySlot {
  /// @brief Variant backing store holding boxed `HvlValue` or packed 2-state integers.
  using Storage = std::variant<std::vector<HvlValue>, std::vector<uint8_t>, std::vector<uint16_t>,
                               std::vector<uint32_t>, std::vector<uint64_t>>;

  uint32_t elem_width = 32;     ///< Element bit-width for integral elements.
  bool elem_signed = true;      ///< Signedness for integral elements.
  bool elem_four_state = false; ///< True when integral elements default-initialize to X.
  bool elem_string = false;     ///< True when elements are SystemVerilog strings.
  bool elem_is_handle = false;  ///< True when elements store HVL handles.
  uint32_t elem_max_bound = 0;  ///< Inner queue bound plus one for nested queues (`0` = unbounded).
  int64_t index_lo = 0;         ///< Lowest declared index bound.
  bool index_descending = false;               ///< True for descending index ranges (`[hi:lo]`).
  ir::HvlKind elem_kind = ir::HvlKind::kNone;  ///< Inner container kind for nested containers.
  std::vector<uint32_t>
      elem_handle_offsets;  ///< Bit offsets of handle subfields inside packed elements.
  std::vector<ir::HvlKind>
      elem_handle_kinds;  ///< Container kinds parallel to `elem_handle_offsets`.

  /// @brief Selects packed or boxed storage matching this slot's current element metadata.
  void InitPackedStorage();

  /// @brief Converts packed element storage in-place to boxed `std::vector<HvlValue>`.
  void EnsureBoxed();

  /// @brief Returns the active storage kind (`kBoxed`, `kU8`, `kU16`, `kU32`, or `kU64`).
  /// @return Active `PackedElemKind`.
  [[nodiscard]] PackedElemKind GetPackedKind() const noexcept { return packed_kind_; }

  /// @brief Computes the storage kind implied by this slot's current metadata fields.
  /// @return Expected `PackedElemKind`.
  [[nodiscard]] PackedElemKind ExpectedPackedKind() const noexcept {
    return ComputePackedElemKind(elem_width, elem_four_state, elem_string, elem_is_handle,
                                 elem_kind, !elem_handle_offsets.empty());
  }

  /// @brief Returns true when elements are stored in compact 2-state packed form.
  /// @return True if `GetPackedKind() != PackedElemKind::kBoxed`.
  [[nodiscard]] bool IsPacked() const noexcept { return packed_kind_ != PackedElemKind::kBoxed; }

  /// @brief Returns the per-element stride in bytes (`1`, `2`, `4`, `8`, or `sizeof(HvlValue)`).
  /// @return Element stride in bytes.
  [[nodiscard]] size_t PackedStrideBytes() const noexcept {
    return PackedElemStrideBytes(packed_kind_);
  }

  /// @brief Returns the total estimated heap bytes occupied by stored array elements.
  /// @return Estimated element storage size in bytes.
  [[nodiscard]] uint64_t ElemBytes() const noexcept;

  /// @brief Estimates the heap byte footprint of storing @p val in this dynamic array.
  /// @param val Element value to measure.
  /// @return Packed stride when packed, or `HvlHeap::EstimateValueBytes(val)` when boxed.
  [[nodiscard]] uint64_t SingleElemBytes(const HvlValue& val) const noexcept;

  /// @brief Computes `{old_bytes, new_bytes}` for overwriting element @p idx with @p val,
  ///        including any packed-to-boxed demotion of existing elements.
  /// @param idx Zero-based element offset (`idx < Size()`).
  /// @param val Replacement element value.
  /// @return Pair `{old_bytes, new_bytes}` for `HvlHeap::AdjustSlotBytes`.
  [[nodiscard]] std::pair<uint64_t, uint64_t> SetBytesTransition(
      size_t idx, const HvlValue& val) const noexcept;

  /// @brief Returns the number of elements currently stored in the array.
  /// @return Element count.
  [[nodiscard]] size_t Size() const noexcept;

  /// @brief Returns true when the array contains zero elements.
  /// @return True if `Size() == 0`.
  [[nodiscard]] bool Empty() const noexcept { return Size() == 0u; }

  /// @brief Reads the element at zero-based offset @p idx as an `HvlValue`.
  /// @param idx Zero-based element offset (`idx < Size()`).
  /// @return Unpacked or boxed `HvlValue`.
  [[nodiscard]] HvlValue Get(size_t idx) const;

  /// @brief Reads the 2-state 64-bit representation of the element at @p idx.
  /// @param idx Zero-based element offset (`idx < Size()`).
  /// @return Zero-extended low 64 bits (`0` if boxed and unknown/string).
  [[nodiscard]] uint64_t GetU64(size_t idx) const noexcept;

  /// @brief Decodes the element at @p idx as a 32-bit HVL handle (`0` when packed or null).
  /// @param idx Zero-based element offset (`idx < Size()`).
  /// @return Decoded 32-bit handle.
  [[nodiscard]] uint32_t GetHandle(size_t idx) const noexcept;

  /// @brief Overwrites the element at @p idx with @p val (coercing X/Z to 0 when packed).
  /// @param idx Zero-based element offset (`idx < Size()`).
  /// @param val Element value to store.
  void Set(size_t idx, const HvlValue& val);

  /// @brief Overwrites the element at @p idx with moved @p val (coercing X/Z to 0 when packed).
  /// @param idx Zero-based element offset (`idx < Size()`).
  /// @param val Element value to move-store.
  void Set(size_t idx, HvlValue&& val);

  /// @brief Overwrites the element at @p idx with masked 2-state integer @p val.
  /// @param idx Zero-based element offset (`idx < Size()`).
  /// @param val 2-state integer value masked to `elem_width` bits.
  void SetU64(size_t idx, uint64_t val) noexcept;

  /// @brief Reserves storage capacity for at least @p n elements.
  /// @param n Desired minimum element capacity.
  void Reserve(size_t n);

  /// @brief Resizes the array to @p n elements, filling new entries with @p fill.
  /// @param n Target element count.
  /// @param fill Fill value for newly added elements.
  void Resize(size_t n, const HvlValue& fill);

  /// @brief Resizes the array to @p n elements, zero-initializing new entries directly.
  /// @param n Target element count.
  void ResizeZero(size_t n);

  /// @brief Resizes the array to @p n elements, filling new entries with masked 2-state @p fill_u64.
  /// @param n Target element count.
  /// @param fill_u64 2-state fill value masked to `elem_width` bits.
  void ResizePackedU64(size_t n, uint64_t fill_u64);

  /// @brief Appends @p val to the end of the array.
  /// @param val Element value to append.
  void PushBack(const HvlValue& val);

  /// @brief Appends moved @p val to the end of the array.
  /// @param val Element value to move-append.
  void PushBack(HvlValue&& val);

  /// @brief Appends masked 2-state integer @p val without boxing `HvlValue`.
  /// @param val 2-state integer value masked to `elem_width` bits.
  void PushBackU64(uint64_t val);

  /// @brief Appends up to @p max_count elements from @p src dynamic array using bulk packed copy
  ///        when compatible (safe for self-append).
  /// @param src Source dynamic array slot.
  /// @param max_count Maximum number of elements to append.
  void AppendPackedFrom(const DynArraySlot& src,
                        size_t max_count = std::numeric_limits<size_t>::max());

  /// @brief Appends up to @p max_count elements from @p src queue using bulk packed copy when
  ///        compatible.
  /// @param src Source queue slot.
  /// @param max_count Maximum number of elements to append.
  void AppendPackedFrom(const QueueSlot& src,
                        size_t max_count = std::numeric_limits<size_t>::max());

  /// @brief Resizes to @p target_size, bulk-copies `min(target_size, src.Size())` packed elements
  ///        from @p src, and fills any remaining tail slots with masked @p fill_u64.
  /// @param src Source dynamic array slot.
  /// @param target_size Final element count of this dynamic array.
  /// @param fill_u64 Masked 2-state fill value for indices beyond `src.Size()`.
  void CopyPackedPrefixFrom(const DynArraySlot& src, size_t target_size, uint64_t fill_u64);

  /// @brief Resizes to @p target_size, bulk-copies `min(target_size, src.Size())` packed elements
  ///        from @p src queue, and fills any remaining tail slots with masked @p fill_u64.
  /// @param src Source queue slot.
  /// @param target_size Final element count of this dynamic array.
  /// @param fill_u64 Masked 2-state fill value for indices beyond `src.Size()`.
  void CopyPackedPrefixFrom(const QueueSlot& src, size_t target_size, uint64_t fill_u64);

  /// @brief Runs a direct unboxed reduction (`sum`, `product`, `and`, `or`, `xor`, `min`, `max`)
  ///        over packed storage.
  /// @param op Reduction operation selector.
  /// @return Reduced value and non-empty flag.
  [[nodiscard]] PackedReductionResult ReducePacked(PackedReduceOp op) const noexcept;

  /// @brief Removes all elements from the array while preserving its storage kind.
  void Clear() noexcept;

  /// @brief Reverses element order in place without boxing packed elements.
  void Reverse() noexcept;

  /// @brief Sorts elements in place in ascending or descending order without boxing packed data.
  /// @param descending True for descending (`rsort`), false for ascending (`sort`).
  void SortInPlace(bool descending);

  /// @brief Copies all elements from @p src dynamic array, using direct vector copy when packed.
  /// @param src Source dynamic array slot.
  void CopyStorageFrom(const DynArraySlot& src);

  /// @brief Copies up to @p max_count elements from @p src queue into this dynamic array.
  /// @param src Source queue slot.
  /// @param max_count Maximum number of elements to copy.
  void CopyStorageFrom(const QueueSlot& src,
                       size_t max_count = std::numeric_limits<size_t>::max());

  /// @brief Replaces contents from a vector of boxed `HvlValue`s, packing when eligible.
  /// @param vals Source values to assign.
  void AssignFromBoxed(std::vector<HvlValue>&& vals);

  /// @brief Returns a boxed `std::vector<HvlValue>` snapshot of all elements.
  /// @return Vector containing unpacked/copied element values.
  [[nodiscard]] std::vector<HvlValue> SnapshotBoxed() const;

  /// @brief Demotes to boxed storage if needed and returns mutable access to the boxed vector.
  /// @return Mutable reference to `std::vector<HvlValue>`.
  [[nodiscard]] std::vector<HvlValue>& BoxedElems();

  /// @brief Returns read-only pointer to the boxed vector if currently boxed, else `nullptr`.
  /// @return Const pointer to `std::vector<HvlValue>` or `nullptr` when packed.
  [[nodiscard]] const std::vector<HvlValue>* TryBoxedElems() const noexcept {
    return std::get_if<std::vector<HvlValue>>(&storage_);
  }

  /// @brief Translates a SystemVerilog array index @p raw_idx into a zero-based offset.
  /// @param raw_idx Declared-range index value.
  /// @return Zero-based offset into element storage, or `std::nullopt` if out of bounds.
  [[nodiscard]] std::optional<size_t> ResolveIndex(int64_t raw_idx) const noexcept {
    const auto n = static_cast<int64_t>(Size());
    if (n <= 0) {
      return std::nullopt;
    }
    const int64_t off = index_descending ? (index_lo + n - 1 - raw_idx) : (raw_idx - index_lo);
    if (off < 0 || off >= n) {
      return std::nullopt;
    }
    return static_cast<size_t>(off);
  }

 private:
  friend struct QueueSlot;
  PackedElemKind packed_kind_ = PackedElemKind::kBoxed;
  Storage storage_{std::in_place_index<0>};
};

/// @brief Runtime state for a SystemVerilog associative array (`T[K]`, IEEE 1800 §7.8).
struct AssocArraySlot {
  uint32_t elem_width = 32;      ///< Element bit-width for integral elements.
  bool elem_signed = true;       ///< Signedness for integral elements.
  bool key_is_string = false;    ///< True when keys are SystemVerilog strings.
  uint32_t key_width = 0;        ///< Integral key bit-width (`0` = wildcard/unconstrained `[*]`).
  bool key_signed = true;        ///< True when integral keys are signed.
  bool elem_four_state = false;  ///< True when integral elements default-initialize to `X`.
  bool elem_string = false;      ///< True when values are SystemVerilog strings.
  bool elem_is_handle = false;   ///< True when values store HVL handles.
  bool key_is_handle = false;    ///< True when keys store HVL handles.
  bool elem_fixed_is_handle = false;  ///< True when inner fixed-array elements are HVL handles.
  uint32_t elem_max_bound = 0;  ///< Inner queue bound plus one for nested queues (`0` = unbounded).
  uint32_t elem_fixed_size = 0;       ///< Inner fixed-array element count (`0` = scalar/non-fixed).
  int64_t elem_fixed_lo = 0;          ///< Inner fixed-array lowest declared index bound.
  bool elem_fixed_descending = false; ///< True when inner fixed-array range is descending.
  ir::HvlKind elem_kind = ir::HvlKind::kNone;  ///< Inner container kind for nested containers.
  std::vector<uint32_t>
      elem_handle_offsets;  ///< Bit offsets of handle subfields inside packed elements.
  std::vector<ir::HvlKind>
      elem_handle_kinds;                    ///< Container kinds parallel to `elem_handle_offsets`.
  std::map<std::string, HvlValue> str_map;  ///< Ordered map used when `key_is_string` is true.
  std::map<int64_t, HvlValue> int_map;      ///< Ordered map used for integral/handle keys.
  std::optional<HvlValue> default_value;    ///< Optional default value assigned via `default:` key.
  std::optional<Logic4> elem_default_val;   ///< Optional field-wise default value for missing keys.

  /// @brief Normalizes a known integral key to this array's declared `(key_width, key_signed)`.
  /// @param bits Known 4-state integral key value.
  /// @return Normalized 64-bit integer key for `int_map` lookup and ordering.
  [[nodiscard]] int64_t NormalizeIntKey(const Logic4& bits) const noexcept {
    if (key_width == 0u) {
      return static_cast<int64_t>(bits.Resize(64u, bits.IsSigned()).ToU64().value_or(0));
    }
    const Logic4 narrowed = bits.Resize(key_width, bits.IsSigned()).Resize(key_width, key_signed);
    return static_cast<int64_t>(narrowed.Resize(64u, key_signed).ToU64().value_or(0));
  }

  /// @brief Resolves `first`/`last`/`next`/`prev` iterator position on `int_map` respecting
  ///        signed vs unsigned 64-bit ordering.
  /// @param method One of `"first"`, `"last"`, `"next"`, `"prev"`.
  /// @param cur_key Normalized current key for `"next"` / `"prev"`.
  /// @return Matching key, or `std::nullopt` if none.
  [[nodiscard]] std::optional<int64_t> StepIntKey(std::string_view method,
                                                  int64_t cur_key = 0) const noexcept;
};

/// @brief Runtime state for an instantiated SystemVerilog OOP class object (IEEE 1800 §8).
struct ClassObjectSlot {
  ClassId class_id = ClassId::Invalid();                  ///< Elaborated class type identifier.
  std::vector<HvlValue> fields;                           ///< Dense per-field runtime values.
  std::unordered_map<std::string, bool> field_rand_mode;  ///< Per-field `rand_mode()` overrides.
  std::unordered_map<std::string, bool>
      constraint_mode;              ///< Per-constraint `constraint_mode()` overrides.
  uint64_t rng_state = 0;           ///< Per-object RNG state (IEEE 1800-2023 §18.14).
  bool rng_initialized = false;     ///< True once seeded from the creating thread's RNG.
  bool rand_mode_disabled = false;  ///< True when object-level `rand_mode(0)` is active.
};

/// @brief Runtime binding for an instantiated SystemVerilog `covergroup` handle (IEEE 1800 §19).
struct CovergroupInstSlot {
  uint32_t covergroup_id = 0;                ///< Elaborated covergroup IR identifier.
  uint32_t collector_handle = 0;             ///< 1-based instance handle in `CoverageCollector`.
  ObjectId owner_obj = ObjectId::Invalid();  ///< Owning class object (for embedded covergroups).
  std::string inst_name;                     ///< Covergroup instance name.
};

/// @brief Diagnostic counters for automatic mark-and-sweep HVL heap garbage collection.
struct HvlGcStats {
  uint64_t collections = 0;              ///< Total number of GC cycles executed.
  uint64_t live_objects = 0;             ///< Current count of live OOP class objects.
  uint64_t reclaimed_objects = 0;        ///< Cumulative class objects reclaimed by GC.
  uint64_t peak_live_objects = 0;        ///< High-water mark of simultaneously live class objects.
  uint64_t total_allocated_objects = 0;  ///< Cumulative class objects allocated.
  uint64_t live_containers = 0;  ///< Current count of live queues, dyn arrays, and assoc arrays.
  uint64_t reclaimed_containers = 0;  ///< Cumulative containers reclaimed by GC.
  uint64_t peak_live_containers = 0;  ///< High-water mark of simultaneously live containers.
  uint64_t reclaimed_strings = 0;     ///< Cumulative string buffers reclaimed by GC.
  uint64_t peak_estimated_bytes = 0;  ///< High-water mark of estimated dynamic heap usage in bytes.
};

/// @brief Value-semantic arena holding all dynamic HVL runtime state (copyable for
/// `KernelSnapshot`).
class HvlHeap {
 public:
  /// @brief Constructs an empty HVL heap initialized with index-0 null sentinel slots.
  HvlHeap();

  /// @brief Allocates a new named `event` slot (`0` = null/invalid).
  /// @return 1-based event handle.
  [[nodiscard]] uint32_t AllocEvent();

  /// @brief Looks up a mutable `EventSlot` by 1-based handle.
  /// @param handle 1-based event handle.
  /// @return Pointer to the `EventSlot`, or `nullptr` if invalid.
  [[nodiscard]] EventSlot* GetEvent(uint32_t handle) noexcept;

  /// @brief Looks up a read-only `EventSlot` by 1-based handle.
  /// @param handle 1-based event handle.
  /// @return Const pointer to the `EventSlot`, or `nullptr` if invalid.
  [[nodiscard]] const EventSlot* GetEvent(uint32_t handle) const noexcept;

  /// @brief Allocates a new `semaphore` initialized with @p initial_keys.
  /// @param initial_keys Starting key count.
  /// @return 1-based semaphore handle.
  [[nodiscard]] uint32_t AllocSemaphore(int64_t initial_keys);

  /// @brief Looks up a mutable `SemaphoreSlot` by 1-based handle.
  /// @param handle 1-based semaphore handle.
  /// @return Pointer to the `SemaphoreSlot`, or `nullptr` if invalid.
  [[nodiscard]] SemaphoreSlot* GetSemaphore(uint32_t handle) noexcept;

  /// @brief Looks up a read-only `SemaphoreSlot` by 1-based handle.
  /// @param handle 1-based semaphore handle.
  /// @return Const pointer to the `SemaphoreSlot`, or `nullptr` if invalid.
  [[nodiscard]] const SemaphoreSlot* GetSemaphore(uint32_t handle) const noexcept;

  /// @brief Allocates a new `mailbox` with optional capacity @p bound (`0` = unbounded).
  /// @param bound Maximum entry count (`0` for unbounded).
  /// @return 1-based mailbox handle.
  [[nodiscard]] uint32_t AllocMailbox(uint32_t bound = 0);

  /// @brief Looks up a mutable `MailboxSlot` by 1-based handle.
  /// @param handle 1-based mailbox handle.
  /// @return Pointer to the `MailboxSlot`, or `nullptr` if invalid.
  [[nodiscard]] MailboxSlot* GetMailbox(uint32_t handle) noexcept;

  /// @brief Looks up a read-only `MailboxSlot` by 1-based handle.
  /// @param handle 1-based mailbox handle.
  /// @return Const pointer to the `MailboxSlot`, or `nullptr` if invalid.
  [[nodiscard]] const MailboxSlot* GetMailbox(uint32_t handle) const noexcept;

  /// @brief Allocates a new SystemVerilog queue (`T[$]`).
  /// @param elem_width Element bit-width.
  /// @param elem_signed True if integral elements are signed.
  /// @param elem_string True if elements are SystemVerilog strings.
  /// @param max_bound Maximum queue length (`0` = unbounded).
  /// @param elem_is_handle True if elements store HVL handles.
  /// @param elem_handle_offsets Bit offsets of handle subfields inside packed struct elements.
  /// @param elem_max_bound Inner queue bound plus one for nested queues (`0` = unbounded).
  /// @param elem_kind Inner container kind when queue elements are containers.
  /// @param elem_handle_kinds Container kinds parallel to `elem_handle_offsets`.
  /// @param elem_four_state True if integral elements default-initialize to `X` rather than `0`.
  /// @return 1-based queue handle.
  [[nodiscard]] uint32_t AllocQueue(uint32_t elem_width, bool elem_signed, bool elem_string = false,
                                    uint32_t max_bound = 0, bool elem_is_handle = false,
                                    std::vector<uint32_t> elem_handle_offsets = {},
                                    uint32_t elem_max_bound = 0,
                                    ir::HvlKind elem_kind = ir::HvlKind::kNone,
                                    std::vector<ir::HvlKind> elem_handle_kinds = {},
                                    bool elem_four_state = false);

  /// @brief Looks up a mutable `QueueSlot` by 1-based handle.
  /// @param handle 1-based queue handle.
  /// @return Pointer to the `QueueSlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] QueueSlot* GetQueue(uint32_t handle) noexcept;

  /// @brief Looks up a read-only `QueueSlot` by 1-based handle.
  /// @param handle 1-based queue handle.
  /// @return Const pointer to the `QueueSlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] const QueueSlot* GetQueue(uint32_t handle) const noexcept;

  /// @brief Allocates a new SystemVerilog dynamic or fixed unpacked array (`T[]`).
  /// @param elem_width Element bit-width.
  /// @param elem_signed True if integral elements are signed.
  /// @param elem_string True if elements are SystemVerilog strings.
  /// @param fixed_size Initial element count (`0` for an empty dynamic array).
  /// @param elem_four_state True if integral elements default-initialize to `X` rather than `0`.
  /// @param index_lo Lowest declared index bound.
  /// @param index_descending True for descending declared index order.
  /// @param elem_is_handle True if elements store HVL handles.
  /// @param elem_handle_offsets Bit offsets of handle subfields inside packed struct elements.
  /// @param elem_max_bound Inner queue bound plus one for nested queues (`0` = unbounded).
  /// @param elem_kind Inner container kind when dynamic array elements are containers.
  /// @param elem_handle_kinds Container kinds parallel to `elem_handle_offsets`.
  /// @return 1-based dynamic array handle.
  [[nodiscard]] uint32_t AllocDynArray(uint32_t elem_width, bool elem_signed,
                                       bool elem_string = false, uint32_t fixed_size = 0,
                                       bool elem_four_state = false, int64_t index_lo = 0,
                                       bool index_descending = false, bool elem_is_handle = false,
                                       std::vector<uint32_t> elem_handle_offsets = {},
                                       uint32_t elem_max_bound = 0,
                                       ir::HvlKind elem_kind = ir::HvlKind::kNone,
                                       std::vector<ir::HvlKind> elem_handle_kinds = {});

  /// @brief Looks up a mutable `DynArraySlot` by 1-based handle.
  /// @param handle 1-based dynamic array handle.
  /// @return Pointer to the `DynArraySlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] DynArraySlot* GetDynArray(uint32_t handle) noexcept;

  /// @brief Looks up a read-only `DynArraySlot` by 1-based handle.
  /// @param handle 1-based dynamic array handle.
  /// @return Const pointer to the `DynArraySlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] const DynArraySlot* GetDynArray(uint32_t handle) const noexcept;

  /// @brief Allocates a new SystemVerilog associative array (`T[K]`).
  /// @param elem_width Element bit-width.
  /// @param elem_signed True if integral elements are signed.
  /// @param key_is_string True if keys are SystemVerilog strings.
  /// @param elem_is_handle True if values store HVL handles.
  /// @param key_is_handle True if keys store HVL handles.
  /// @param elem_handle_offsets Bit offsets of handle subfields inside packed struct elements.
  /// @param elem_string True if values are SystemVerilog strings.
  /// @param elem_max_bound Inner queue bound plus one for nested queues (`0` = unbounded).
  /// @param elem_kind Inner container kind when values are containers.
  /// @param elem_handle_kinds Container kinds parallel to `elem_handle_offsets`.
  /// @param key_width Integral key bit-width (`0` = wildcard/unconstrained `[*]`).
  /// @param key_signed True when integral keys are signed.
  /// @param elem_four_state True when integral elements default-initialize to `X`.
  /// @param elem_default_val Optional field-wise default value for missing keys.
  /// @param elem_fixed_size Fixed inner array length for assoc-of-fixed-array entries (`0` = none).
  /// @param elem_fixed_lo Lower index bound of the fixed inner array.
  /// @param elem_fixed_descending True if the fixed inner array range is descending (`[hi:lo]`).
  /// @param elem_fixed_is_handle True if elements of the fixed inner array store HVL handles.
  /// @return 1-based associative array handle.
  [[nodiscard]] uint32_t AllocAssocArray(uint32_t elem_width, bool elem_signed, bool key_is_string,
                                         bool elem_is_handle = false, bool key_is_handle = false,
                                         std::vector<uint32_t> elem_handle_offsets = {},
                                         bool elem_string = false, uint32_t elem_max_bound = 0,
                                         ir::HvlKind elem_kind = ir::HvlKind::kNone,
                                         std::vector<ir::HvlKind> elem_handle_kinds = {},
                                         uint32_t key_width = 0, bool key_signed = true,
                                         bool elem_four_state = false,
                                         std::optional<Logic4> elem_default_val = std::nullopt,
                                         uint32_t elem_fixed_size = 0, int64_t elem_fixed_lo = 0,
                                         bool elem_fixed_descending = false,
                                         bool elem_fixed_is_handle = false);

  /// @brief Lazily allocates a fixed-size inner `DynArraySlot` for an assoc-of-fixed-array entry.
  /// @param assoc_handle 1-based associative array handle whose `elem_fixed_size > 0`.
  /// @return 1-based dynamic array handle, or `0` on failure / non-fixed assoc array.
  [[nodiscard]] uint32_t AllocAssocElemFixedArray(uint32_t assoc_handle);

  /// @brief Looks up a mutable `AssocArraySlot` by 1-based handle.
  /// @param handle 1-based associative array handle.
  /// @return Pointer to the `AssocArraySlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] AssocArraySlot* GetAssocArray(uint32_t handle) noexcept;

  /// @brief Looks up a read-only `AssocArraySlot` by 1-based handle.
  /// @param handle 1-based associative array handle.
  /// @return Const pointer to the `AssocArraySlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] const AssocArraySlot* GetAssocArray(uint32_t handle) const noexcept;

  /// @brief Allocates a new OOP class object (`Obj o = new(...)`) with @p field_count fields.
  /// @param class_id Elaborated class type identifier.
  /// @param field_count Number of member fields to reserve.
  /// @return 1-based `ObjectId` (`ObjectId::Invalid()` on allocation failure).
  [[nodiscard]] ObjectId AllocObject(ClassId class_id, size_t field_count);

  /// @brief Looks up a mutable `ClassObjectSlot` by `ObjectId`.
  /// @param id 1-based class object identifier.
  /// @return Pointer to the `ClassObjectSlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] ClassObjectSlot* GetObject(ObjectId id) noexcept;

  /// @brief Looks up a read-only `ClassObjectSlot` by `ObjectId`.
  /// @param id 1-based class object identifier.
  /// @return Const pointer to the `ClassObjectSlot`, or `nullptr` if invalid or reclaimed.
  [[nodiscard]] const ClassObjectSlot* GetObject(ObjectId id) const noexcept;

  /// @brief Returns the number of currently live OOP class objects.
  /// @return Count of live class objects.
  [[nodiscard]] size_t ObjectCount() const noexcept { return gc_stats_.live_objects; }

  /// @brief Returns the total allocated class-object slot capacity (excluding slot 0).
  /// @return Number of addressable object slots in the arena.
  [[nodiscard]] size_t ObjectSlotCapacity() const noexcept {
    return objects_.size() > 1u ? (objects_.size() - 1u) : 0u;
  }

  /// @brief Allocates a runtime covergroup instance handle (`0` == `null`).
  /// @param covergroup_id Elaborated covergroup IR identifier.
  /// @param collector_handle 1-based instance handle in `CoverageCollector`.
  /// @param owner_obj Owning class object (invalid for non-embedded covergroups).
  /// @param inst_name Instance name assigned to the covergroup.
  /// @return 1-based covergroup handle.
  [[nodiscard]] uint32_t AllocCovergroup(uint32_t covergroup_id, uint32_t collector_handle,
                                         ObjectId owner_obj, std::string inst_name);

  /// @brief Looks up a mutable `CovergroupInstSlot` by 1-based handle.
  /// @param handle 1-based covergroup handle.
  /// @return Pointer to the `CovergroupInstSlot`, or `nullptr` if invalid.
  [[nodiscard]] CovergroupInstSlot* GetCovergroup(uint32_t handle) noexcept;

  /// @brief Looks up a read-only `CovergroupInstSlot` by 1-based handle.
  /// @param handle 1-based covergroup handle.
  /// @return Const pointer to the `CovergroupInstSlot`, or `nullptr` if invalid.
  [[nodiscard]] const CovergroupInstSlot* GetCovergroup(uint32_t handle) const noexcept;

  /// @brief Allocates a shared local-variable cell for `fork..join*` lexical sharing (IEEE §9.3.2).
  /// @param initial Initial 4-state value stored in the cell.
  /// @return 1-based local-cell handle.
  [[nodiscard]] uint32_t AllocLocalCell(Logic4 initial);

  /// @brief Looks up a mutable shared local-variable cell by 1-based handle.
  /// @param handle 1-based local-cell handle.
  /// @return Pointer to the `Logic4` cell, or `nullptr` if invalid.
  [[nodiscard]] Logic4* GetLocalCell(uint32_t handle) noexcept;

  /// @brief Looks up a read-only shared local-variable cell by 1-based handle.
  /// @param handle 1-based local-cell handle.
  /// @return Const pointer to the `Logic4` cell, or `nullptr` if invalid.
  [[nodiscard]] const Logic4* GetLocalCell(uint32_t handle) const noexcept;

  /// @brief Provides direct mutable access to semaphore slots (e.g., for draining waiters after
  ///        `CancelWaiter`).
  /// @return Mutable reference to the semaphore slot arena.
  [[nodiscard]] std::vector<SemaphoreSlot>& Semaphores() noexcept { return semaphores_; }

  /// @brief Returns read-only access to the named event arena.
  /// @return Const reference to the event slot vector.
  [[nodiscard]] const std::vector<EventSlot>& Events() const noexcept { return events_; }

  /// @brief Returns read-only access to the semaphore arena.
  /// @return Const reference to the semaphore slot vector.
  [[nodiscard]] const std::vector<SemaphoreSlot>& Semaphores() const noexcept {
    return semaphores_;
  }

  /// @brief Returns read-only access to the mailbox arena.
  /// @return Const reference to the mailbox slot vector.
  [[nodiscard]] const std::vector<MailboxSlot>& Mailboxes() const noexcept { return mailboxes_; }

  /// @brief Returns read-only access to the queue arena.
  /// @return Const reference to the queue slot vector.
  [[nodiscard]] const std::vector<QueueSlot>& Queues() const noexcept { return queues_; }

  /// @brief Returns read-only access to the dynamic array arena.
  /// @return Const reference to the dynamic array slot vector.
  [[nodiscard]] const std::vector<DynArraySlot>& DynArrays() const noexcept { return dyn_arrays_; }

  /// @brief Returns read-only access to the associative array arena.
  /// @return Const reference to the associative array slot vector.
  [[nodiscard]] const std::vector<AssocArraySlot>& AssocArrays() const noexcept {
    return assoc_arrays_;
  }

  /// @brief Returns read-only access to the class object arena.
  /// @return Const reference to the class object slot vector.
  [[nodiscard]] const std::vector<ClassObjectSlot>& Objects() const noexcept { return objects_; }

  /// @brief Returns read-only access to the covergroup instance arena.
  /// @return Const reference to the covergroup instance slot vector.
  [[nodiscard]] const std::vector<CovergroupInstSlot>& Covergroups() const noexcept {
    return covergroups_;
  }

  /// @brief Returns read-only access to the shared local-variable cell arena.
  /// @return Const reference to the local-cell vector.
  [[nodiscard]] const std::vector<Logic4>& LocalCells() const noexcept { return local_cells_; }

  /// @brief Checks whether class object slot @p id is currently alive.
  /// @param id 1-based object slot index.
  /// @return True if @p id refers to a live object.
  [[nodiscard]] bool IsObjectAlive(uint32_t id) const noexcept {
    return id > 0u && id < object_alive_.size() && object_alive_[id] != 0u;
  }

  /// @brief Checks whether queue slot @p id is currently alive.
  /// @param id 1-based queue slot index.
  /// @return True if @p id refers to a live queue.
  [[nodiscard]] bool IsQueueAlive(uint32_t id) const noexcept {
    return id > 0u && id < queue_alive_.size() && queue_alive_[id] != 0u;
  }

  /// @brief Checks whether dynamic array slot @p id is currently alive.
  /// @param id 1-based dynamic array slot index.
  /// @return True if @p id refers to a live dynamic array.
  [[nodiscard]] bool IsDynArrayAlive(uint32_t id) const noexcept {
    return id > 0u && id < dyn_array_alive_.size() && dyn_array_alive_[id] != 0u;
  }

  /// @brief Checks whether associative array slot @p id is currently alive.
  /// @param id 1-based associative array slot index.
  /// @return True if @p id refers to a live associative array.
  [[nodiscard]] bool IsAssocArrayAlive(uint32_t id) const noexcept {
    return id > 0u && id < assoc_array_alive_.size() && assoc_array_alive_[id] != 0u;
  }

  /// @brief Mutable event arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the event slot vector.
  [[nodiscard]] std::vector<EventSlot>& MutableEvents() noexcept { return events_; }

  /// @brief Mutable mailbox arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the mailbox slot vector.
  [[nodiscard]] std::vector<MailboxSlot>& MutableMailboxes() noexcept { return mailboxes_; }

  /// @brief Mutable queue arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the queue slot vector.
  [[nodiscard]] std::vector<QueueSlot>& MutableQueues() noexcept { return queues_; }

  /// @brief Mutable dynamic array arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the dynamic array slot vector.
  [[nodiscard]] std::vector<DynArraySlot>& MutableDynArrays() noexcept { return dyn_arrays_; }

  /// @brief Mutable associative array arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the associative array slot vector.
  [[nodiscard]] std::vector<AssocArraySlot>& MutableAssocArrays() noexcept { return assoc_arrays_; }

  /// @brief Mutable class object arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the class object slot vector.
  [[nodiscard]] std::vector<ClassObjectSlot>& MutableObjects() noexcept { return objects_; }

  /// @brief Mutable covergroup arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the covergroup instance slot vector.
  [[nodiscard]] std::vector<CovergroupInstSlot>& MutableCovergroups() noexcept {
    return covergroups_;
  }

  /// @brief Mutable shared local-cell arena accessor for binary checkpoint restoration.
  /// @return Mutable reference to the local-cell vector.
  [[nodiscard]] std::vector<Logic4>& MutableLocalCells() noexcept { return local_cells_; }

  /// @brief Mutable object-liveness bitmap accessor for binary checkpoint restoration.
  /// @return Mutable reference to the object liveness vector.
  [[nodiscard]] std::vector<uint8_t>& MutableObjectAlive() noexcept { return object_alive_; }

  /// @brief Mutable queue-liveness bitmap accessor for binary checkpoint restoration.
  /// @return Mutable reference to the queue liveness vector.
  [[nodiscard]] std::vector<uint8_t>& MutableQueueAlive() noexcept { return queue_alive_; }

  /// @brief Mutable dynamic-array-liveness bitmap accessor for binary checkpoint restoration.
  /// @return Mutable reference to the dynamic array liveness vector.
  [[nodiscard]] std::vector<uint8_t>& MutableDynArrayAlive() noexcept { return dyn_array_alive_; }

  /// @brief Mutable associative-array-liveness bitmap accessor for binary checkpoint restoration.
  /// @return Mutable reference to the associative array liveness vector.
  [[nodiscard]] std::vector<uint8_t>& MutableAssocArrayAlive() noexcept {
    return assoc_array_alive_;
  }

  /// @brief Rebuilds LIFO slot free lists, live counts, and estimated memory usage after
  ///        checkpoint restoration.
  void RebuildFreeListsAndStats() noexcept;

  /// @brief Returns the number of heap allocations performed since the previous GC pass.
  /// @return Allocation count since last garbage collection.
  [[nodiscard]] uint64_t AllocsSinceGc() const noexcept { return allocs_since_gc_; }

  /// @brief Resets the allocation counter used to schedule automatic GC passes.
  void ResetAllocsSinceGc() noexcept { allocs_since_gc_ = 0; }

  /// @brief Returns accumulated mark-and-sweep GC statistics.
  /// @return Const reference to `HvlGcStats`.
  [[nodiscard]] const HvlGcStats& GcStats() const noexcept { return gc_stats_; }

  /// @brief Adds @p count reclaimed string buffers to `GcStats()`.
  /// @param count Number of reclaimed string entries to record.
  void RecordReclaimedStrings(uint64_t count) noexcept { gc_stats_.reclaimed_strings += count; }

  /// @brief Sweeps all unmarked class objects and containers into reusable LIFO free lists.
  /// @param marked_objects Per-slot mark bitmap for `objects_` (non-zero = reachable).
  /// @param marked_queues Per-slot mark bitmap for `queues_` (non-zero = reachable).
  /// @param marked_dyn_arrays Per-slot mark bitmap for `dyn_arrays_` (non-zero = reachable).
  /// @param marked_assoc_arrays Per-slot mark bitmap for `assoc_arrays_` (non-zero = reachable).
  void SweepUnmarked(const std::vector<uint8_t>& marked_objects,
                     const std::vector<uint8_t>& marked_queues,
                     const std::vector<uint8_t>& marked_dyn_arrays,
                     const std::vector<uint8_t>& marked_assoc_arrays) noexcept;

  /// @brief Removes @p pid from all pending semaphore, mailbox, and event wait queues in O(k)
  ///        using the per-process reverse waiter index (used by `disable fork` / `kill()`).
  /// @param pid Process identifier to cancel from wait queues.
  void CancelWaiter(ProcessId pid) noexcept;

  /// @brief Removes @p pid from all pending IPC wait queues and appends any affected 1-based
  ///        semaphore handles into @p out_semaphores (if non-null).
  /// @param pid Process identifier to cancel from wait queues.
  /// @param out_semaphores Optional output vector receiving affected semaphore handles.
  void CancelWaiterCollectingSemaphores(ProcessId pid,
                                        std::vector<uint32_t>* out_semaphores) noexcept;

  /// @brief Registers @p pid as waiting on named event @p handle and updates the reverse index.
  /// @param handle 1-based event handle.
  /// @param pid Waiting process identifier.
  void AddEventWaiter(uint32_t handle, ProcessId pid);

  /// @brief Drains and returns all waiters currently queued on named event @p handle.
  /// @param handle 1-based event handle.
  /// @return Vector of previously waiting process identifiers.
  [[nodiscard]] std::vector<ProcessId> TakeEventWaiters(uint32_t handle);

  /// @brief Appends @p pid to semaphore @p handle's FIFO wait queue (deduplicated) and updates
  ///        the reverse waiter index.
  /// @param handle 1-based semaphore handle.
  /// @param pid Waiting process identifier.
  /// @param requested Number of keys requested by @p pid.
  void AddSemaphoreWaiter(uint32_t handle, ProcessId pid, int64_t requested);

  /// @brief Pops the front waiter from semaphore @p handle and removes its reverse-index entry.
  /// @param handle 1-based semaphore handle.
  void PopSemaphoreWaiter(uint32_t handle) noexcept;

  /// @brief Appends @p pid to mailbox @p handle's `get()`/`peek()` wait queue (deduplicated).
  /// @param handle 1-based mailbox handle.
  /// @param pid Waiting process identifier.
  void AddMailboxGetWaiter(uint32_t handle, ProcessId pid);

  /// @brief Appends @p pid to mailbox @p handle's `put()` wait queue (deduplicated).
  /// @param handle 1-based mailbox handle.
  /// @param pid Waiting process identifier.
  void AddMailboxPutWaiter(uint32_t handle, ProcessId pid);

  /// @brief Pops the front waiter from mailbox @p handle's `get()` wait queue.
  /// @param handle 1-based mailbox handle.
  void PopMailboxGetWaiter(uint32_t handle) noexcept;

  /// @brief Pops the front waiter from mailbox @p handle's `put()` wait queue.
  /// @param handle 1-based mailbox handle.
  void PopMailboxPutWaiter(uint32_t handle) noexcept;

  /// @brief Rebuilds the per-process reverse IPC waiter index from all event, semaphore, and
  ///        mailbox wait queues (called automatically on checkpoint restore).
  void RebuildWaiterIndex() noexcept;

  /// @brief Configures the dynamic HVL memory cap in bytes (`0` = unlimited).
  /// @param max_bytes Maximum allowed estimated heap bytes.
  void SetMemoryCapBytes(uint64_t max_bytes) noexcept { max_bytes_ = max_bytes; }

  /// @brief Returns the configured dynamic HVL memory cap in bytes (`0` = unlimited).
  /// @return Configured memory cap in bytes.
  [[nodiscard]] uint64_t MemoryCapBytes() const noexcept { return max_bytes_; }

  /// @brief Returns the current estimated dynamic heap usage in bytes.
  /// @return Estimated allocated heap size in bytes.
  [[nodiscard]] uint64_t EstimatedBytes() const noexcept { return estimated_bytes_; }

  /// @brief Returns true if an allocation previously exceeded `MemoryCapBytes()`.
  /// @return True when the memory limit flag is latched.
  [[nodiscard]] bool IsMemoryLimitExceeded() const noexcept { return memory_limit_exceeded_; }

  /// @brief Attempts to charge @p delta_bytes against the memory cap.
  /// @param delta_bytes Number of newly allocated bytes to account for.
  /// @return True if within cap; false if the cap would be exceeded (latches limit flag).
  [[nodiscard]] bool TryAccountBytes(uint64_t delta_bytes) noexcept;

  /// @brief Releases @p delta_bytes from the estimated heap usage counter.
  /// @param delta_bytes Number of freed bytes to subtract.
  void ReleaseBytes(uint64_t delta_bytes) noexcept;

  /// @brief Adjusts the estimated heap byte counter when a container slot's element storage
  ///        footprint changes from @p old_bytes to @p new_bytes.
  /// @param old_bytes Element storage byte count before mutation or repacking.
  /// @param new_bytes Element storage byte count after mutation or repacking.
  /// @return True if within cap (or shrinking/unchanged); false if the cap would be exceeded.
  [[nodiscard]] bool AdjustSlotBytes(uint64_t old_bytes, uint64_t new_bytes) noexcept;

  /// @brief Clears the latched `IsMemoryLimitExceeded()` flag.
  void ClearMemoryLimitExceeded() noexcept { memory_limit_exceeded_ = false; }

  /// @brief Estimates the heap byte footprint of a single `HvlValue`.
  /// @param val Runtime HVL value to measure.
  /// @return Estimated byte size of @p val.
  [[nodiscard]] static uint64_t EstimateValueBytes(const HvlValue& val) noexcept;

 private:
  enum class IpcWaitKind : uint8_t {
    kEvent,
    kSemaphore,
    kMailboxGet,
    kMailboxPut,
  };
  struct WaiterRef {
    IpcWaitKind kind = IpcWaitKind::kEvent;
    uint32_t handle = 0;
    bool operator==(const WaiterRef&) const noexcept = default;
  };
  void RegisterWaiterRef(ProcessId pid, WaiterRef ref);
  void UnregisterWaiterRef(ProcessId pid, WaiterRef ref) noexcept;

  // Index 0 in every vector is a dummy sentinel so valid handles are always >= 1 (`0 == null`).
  std::vector<EventSlot> events_;
  std::vector<SemaphoreSlot> semaphores_;
  std::vector<MailboxSlot> mailboxes_;
  std::vector<QueueSlot> queues_;
  std::vector<DynArraySlot> dyn_arrays_;
  std::vector<AssocArraySlot> assoc_arrays_;
  std::vector<ClassObjectSlot> objects_;
  std::vector<CovergroupInstSlot> covergroups_;
  std::vector<Logic4> local_cells_;

  // Reverse index from `ProcessId::raw` -> active IPC wait queues for O(k) `CancelWaiter`.
  std::unordered_map<uint32_t, std::vector<WaiterRef>> waiter_index_;

  // GC occupancy flags & LIFO free lists for bounded-RSS slot reuse.
  std::vector<uint8_t> object_alive_;
  std::vector<uint32_t> free_objects_;
  std::vector<uint8_t> queue_alive_;
  std::vector<uint32_t> free_queues_;
  std::vector<uint8_t> dyn_array_alive_;
  std::vector<uint32_t> free_dyn_arrays_;
  std::vector<uint8_t> assoc_array_alive_;
  std::vector<uint32_t> free_assoc_arrays_;
  HvlGcStats gc_stats_{};
  uint64_t allocs_since_gc_ = 0;

  uint64_t max_bytes_ = 0;  ///< `0` means unlimited.
  uint64_t estimated_bytes_ = 0;
  bool memory_limit_exceeded_ = false;
};

}  // namespace svpp::sim
