// =============================================================================
// svpp/base/state_buffer.hpp — Flat Planar SoA StateBuffer & 128B Write Logs
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `StateBuffer` is the single contiguous memory arena holding every packed
// signal, procedural `force` override, and unpacked array element in a running
// simulation:
//
//   SignalId(i) -> SignalLayout { word_offset, word_count, width, signed }
//                  ├── val_words_[word_offset .. +word_count]
//                  ├── xz_words_[word_offset .. +word_count]
//                  ├── force_mask_[word_offset .. +word_count]
//                  ├── force_val_[word_offset .. +word_count]
//                  └── force_xz_[word_offset .. +word_count]
//
// Effective bit read (branchless per 32-bit word):
//   eff_val = (val & ~force_mask) | (force_val & force_mask)
//   eff_xz  = (xz  & ~force_mask) | (force_xz  & force_mask)
//
// Why this layout powers both Apple Silicon M5 Max and Linux Xeon/EPYC:
//   1. `force`/`release` are orthogonal planes: releasing a forced signal
//      instantly restores the underlying driven value without re-evaluating.
//   2. `PartitionWriteLog` is aligned to 128 bytes (`alignas(128)` — Apple
//      Silicon cache line & x86 dual-line prefetch unit) so parallel Taskflow
//      workers stage writes with zero false sharing, then merge in strict
//      deterministic `PartitionId` order.
//   3. Snapshotting `StateBuffer` for zero-side-effect `what_if` probes is a
//      flat `memcpy` of 5 contiguous vectors.
// =============================================================================

/// @file state_buffer.hpp
/// @brief Flat planar Structure-of-Arrays (SoA) simulation state buffer,
///        orthogonal `force`/`release` planes, 128B-aligned parallel write logs,
///        and layout certificates.

#pragma once

#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"

namespace svpp {

/// @brief Contiguous slice descriptor for one packed signal inside `StateBuffer`.
struct SignalLayout {
  uint64_t word_offset = 0;  ///< Starting 32-bit word offset in planar signal arrays.
  uint32_t word_count = 1;   ///< Number of 32-bit words storing `width` bits.
  uint32_t width = 1;        ///< Bit width of the packed signal (>= 1).
  bool is_signed = false;    ///< True when the signal has signed semantics.
  bool four_state = true;    ///< True for 4-state (`logic`/`reg`), false for 2-state (`bit`/`int`).

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff all fields compare equal.
  bool operator==(const SignalLayout&) const noexcept = default;
};

/// @brief Contiguous slice descriptor for one unpacked array inside `StateBuffer`.
struct ArrayLayout {
  /// @brief Sentinel `word_offset` for lazily-backed arrays before their first non-default write.
  static constexpr uint64_t kUnallocatedOffset = std::numeric_limits<uint64_t>::max();

  uint64_t word_offset = 0;       ///< Starting 32-bit word offset (or `kUnallocatedOffset`).
  uint32_t elem_word_count = 1;   ///< Number of 32-bit words per array element.
  uint32_t elem_width = 1;        ///< Bit width of each unpacked array element.
  uint32_t elem_count = 0;        ///< Total flattened element count of the array.
  bool is_signed = false;         ///< True when array elements have signed semantics.
  bool four_state = true;         ///< True for 4-state elements, false for 2-state elements.
  bool storage_allocated = true;  ///< False until first non-default write allocates backing words.

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff all fields compare equal.
  bool operator==(const ArrayLayout&) const noexcept = default;
};

/// @brief Branch construct kind preserved for deterministic `svpp.evidence/1` attribution.
enum class BranchKind : uint8_t {
  kIf,       ///< Procedural `if`/`else` conditional branch.
  kCase,     ///< Procedural `case`/`casez`/`casex` selector branch.
  kTernary,  ///< Conditional ternary operator `cond ? a : b`.
};

/// @brief Evaluated branch predicate recorded during procedural/dataflow evaluation.
struct StagedBranch {
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the branch construct.
  BranchKind kind = BranchKind::kIf;     ///< Syntactic branch construct kind.
  std::string condition;                 ///< Formatted branch condition expression text.
  std::string evaluated;                 ///< Formatted evaluated predicate value.
  bool taken = false;                    ///< True when this branch arm was taken.
};

/// @brief Single staged signal write emitted by a parallel worker into `PartitionWriteLog`.
struct StagedWrite {
  SignalId signal;                       ///< Target packed signal identifier.
  Logic4 value;                          ///< Driven 4-state value to commit.
  ProcessId process;                     ///< Originating process identifier.
  StmtId stmt;                           ///< Originating statement identifier.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the assignment.
  uint32_t branch_offset = 0;            ///< Starting index into `PartitionWriteLog::branches`.
  uint32_t branch_count = 0;             ///< Number of controlling branch records attached.
};

/// @brief Single staged unpacked-array element write emitted into `PartitionWriteLog`.
struct StagedArrayWrite {
  ArrayId array;            ///< Target unpacked array identifier.
  uint32_t flat_index = 0;  ///< Zero-based flattened element index.
  Logic4 value;             ///< Driven 4-state element value to commit.
};

/// @brief 128-byte cache-line-aligned per-partition scratch buffer for lock-free
///        parallel evaluation (`CpuParallel` via Taskflow).
struct alignas(128) PartitionWriteLog {
  std::vector<StagedWrite> writes;             ///< Staged packed signal writes.
  std::vector<StagedArrayWrite> array_writes;  ///< Staged unpacked array element writes.
  std::vector<StagedBranch> branches;          ///< Staged branch attribution records.

  /// @brief Clears all staged writes, array writes, and branch records while retaining capacity.
  void Clear() noexcept {
    writes.clear();
    array_writes.clear();
    branches.clear();
  }
};

static_assert(alignof(PartitionWriteLog) == 128,
              "PartitionWriteLog must be 128-byte aligned for Apple Silicon M-series P-cores");

class StateBuffer;

/// @brief Machine-checked layout certificate built once at `Kernel` construction verifying
///        that every `SignalId` and `ArrayId` slice has non-overflowing
///        `word_offset + word_count <= total_words` (matching `KernelSafety.layoutCertValid`).
struct DesignLayoutCertificate {
  uint32_t signal_count = 0;        ///< Certified number of packed signals.
  uint32_t array_count = 0;         ///< Certified number of unpacked arrays.
  uint64_t total_signal_words = 0;  ///< Certified length of each planar signal word vector.
  uint64_t total_array_words = 0;   ///< Certified length of each planar array word vector.
  bool valid = false;               ///< True when certificate verification succeeded.

  /// @brief Checks whether this certificate still matches the live dimensions of @p buf.
  /// @param buf Simulation state buffer to verify against.
  /// @return True iff `valid` is set and all signal/array counts and word vector sizes match.
  [[nodiscard]] bool Covers(const StateBuffer& buf) const noexcept;
};

/// @brief Flat planar SoA simulation state with orthogonal `force`/`release` planes.
class StateBuffer {
 public:
  /// @brief Architectural ceiling on 32-bit words per planar vector (16 GiWords = 64 GiB/plane).
  static constexpr uint64_t kMaxPlanarWords = uint64_t{1} << 34;

  /// @brief Minimum logical array word footprint (`>= 4 KiB`/plane) deferred until first write.
  static constexpr uint64_t kLazyArrayThresholdWords = 1024u;

  /// @brief Constructs an empty `StateBuffer` with zero signals and arrays.
  StateBuffer() = default;

  /// @brief Pre-reserves capacity for packed signal layouts and planar word buffers.
  /// @param signal_count Expected number of packed signals to register.
  /// @param total_words Expected total number of 32-bit words across all packed signals.
  void ReserveSignals(size_t signal_count, size_t total_words);

  /// @brief Pre-reserves capacity for unpacked array layouts and planar element word buffers.
  /// @param array_count Expected number of unpacked arrays to register.
  /// @param total_words Expected total number of 32-bit words across all unpacked arrays.
  void ReserveArrays(size_t array_count, size_t total_words);

  /// @brief Registers a packed signal and allocates its planar words initialized to @p init.
  /// @param width Bit width of the packed signal (0 is normalized to 1).
  /// @param is_signed True for signed packed vectors.
  /// @param four_state True for 4-state (`logic`/`reg`), false for 2-state (`bit`/`int`).
  /// @param init Initial value resized to @p width (and folded to 2-state if `!four_state`).
  /// @return Newly allocated `SignalId`, or `SignalId::Invalid()` on planar capacity overflow.
  [[nodiscard]] SignalId AddSignal(uint32_t width, bool is_signed, bool four_state,
                                   const Logic4& init);

  /// @brief Registers a fixed-size unpacked array and allocates its planar element arena.
  /// @param elem_width Bit width of each element (0 is normalized to 1).
  /// @param elem_count Number of elements in the flattened array.
  /// @param is_signed True for signed element vectors.
  /// @param four_state True for 4-state elements, false for 2-state elements.
  /// @param elem_init Initial value replicated into every element slot.
  /// @return Newly allocated `ArrayId`, or `ArrayId::Invalid()` on planar capacity overflow.
  [[nodiscard]] ArrayId AddArray(uint32_t elem_width, uint32_t elem_count, bool is_signed,
                                 bool four_state, const Logic4& elem_init);

  /// @brief Returns the number of registered packed signals.
  /// @return Total packed signal count.
  [[nodiscard]] size_t SignalCount() const noexcept { return signals_.size(); }

  /// @brief Returns the number of registered unpacked arrays.
  /// @return Total unpacked array count.
  [[nodiscard]] size_t ArrayCount() const noexcept { return arrays_.size(); }

  /// @brief Returns a read-only view of all packed signal layout descriptors.
  /// @return Span of `SignalLayout` entries indexed by `SignalId::Index()`.
  [[nodiscard]] std::span<const SignalLayout> SignalLayouts() const noexcept { return signals_; }

  /// @brief Returns a read-only view of all unpacked array layout descriptors.
  /// @return Span of `ArrayLayout` entries indexed by `ArrayId::Index()`.
  [[nodiscard]] std::span<const ArrayLayout> ArrayLayouts() const noexcept { return arrays_; }

  /// @brief Reads the effective (force-blended) value of @p id.
  /// @param id Packed signal identifier.
  /// @return Effective 4-state value, or `ErrorCode::kSignalNotFound` if @p id is out of range.
  [[nodiscard]] Result<Logic4> ReadEffective(SignalId id) const;

  /// @brief Zero-allocation single-bit effective read (OOB returns `Bit4::kX` per IEEE 1800
  ///        §11.5.1).
  /// @param id Packed signal identifier.
  /// @param bit_idx Zero-based canonical bit index.
  /// @return Effective `Bit4` value, or `Bit4::kX` if @p id or @p bit_idx is out of bounds.
  [[nodiscard]] Bit4 ReadEffectiveBit(SignalId id, int64_t bit_idx) const noexcept;

  /// @brief Reads a clipped bit-slice of a signal directly from planar words (force-aware).
  /// @param id Signal identifier.
  /// @param phys_lsb Canonical 0-based physical LSB of the slice.
  /// @param width Number of bits to extract (must be >= 1).
  /// @param clip_lo Inclusive lower physical bit clamp from outer slice stages (0 for unclipped).
  /// @param clip_hi Exclusive upper physical bit clamp from outer slice stages (`lay.width` for unclipped).
  /// @param result_signed Signedness of the returned `Logic4`.
  /// @param four_state True fills out-of-bounds bits with `X`; false fills with `0`.
  /// @return Extracted 4-state `Logic4` slice, or error if `id` is invalid.
  [[nodiscard]] Result<Logic4> ReadEffectiveClippedSlice(
      SignalId id, int64_t phys_lsb, uint32_t width, int64_t clip_lo, int64_t clip_hi,
      bool result_signed, bool four_state) const;

  /// @brief Reads a bit-slice of a signal directly from planar words (force-aware).
  /// @param id Signal identifier.
  /// @param phys_lsb Canonical 0-based physical LSB of the slice.
  /// @param width Number of bits to extract (must be >= 1).
  /// @param result_signed Signedness of the returned `Logic4`.
  /// @param four_state True fills out-of-bounds bits with `X`; false fills with `0`.
  /// @return Extracted 4-state `Logic4` slice, or error if `id` is invalid.
  [[nodiscard]] Result<Logic4> ReadEffectiveSlice(
      SignalId id, int64_t phys_lsb, uint32_t width,
      bool result_signed, bool four_state) const;

  /// @brief Unchecked 1..64-bit planar effective slice read (force-aware, in-bounds `[phys_lsb, phys_lsb + width)`).
  /// @param id Valid signal identifier.
  /// @param phys_lsb Valid 0-based physical LSB.
  /// @param width Slice width in `[1, 64]`, with `phys_lsb + width <= signal_width`.
  /// @return `(val, xz)` 64-bit masks masked to `width` bits.
  [[nodiscard]] std::pair<uint64_t, uint64_t> ReadEffectiveSlice64Unchecked(
      SignalId id, uint32_t phys_lsb, uint32_t width) const noexcept;

  /// @brief Reads the underlying unforced driven value of @p id.
  /// @param id Packed signal identifier.
  /// @return Underlying driven 4-state value, or `ErrorCode::kSignalNotFound`.
  [[nodiscard]] Result<Logic4> ReadDriven(SignalId id) const;

  /// @brief Fast O(words) check returning true iff any effective bit of @p id is `X` or `Z`.
  /// @param id Packed signal identifier.
  /// @return True if any effective bit has its `xz` plane bit set.
  [[nodiscard]] bool HasUnknown(SignalId id) const noexcept;

  /// @brief Returns true if any bit of @p id is currently overridden by procedural `force`.
  /// @param id Packed signal identifier.
  /// @return True when any word of @p id has a non-zero `force_mask_`.
  [[nodiscard]] bool IsForced(SignalId id) const noexcept;

  /// @brief Returns the number of signals currently having at least one forced bit.
  /// @return Count of forced signals.
  [[nodiscard]] size_t ForcedSignalCount() const noexcept;

  /// @brief Deposits a driven value into @p id, returning true if the effective value changed.
  /// @param id Target packed signal identifier.
  /// @param value Driven value to store.
  /// @return True if the force-blended effective value changed, or an error on invalid @p id.
  [[nodiscard]] Result<bool> Deposit(SignalId id, const Logic4& value);

  /// @brief Deposits a driven value into @p id and captures prior/updated effective values on
  ///        change without extra `ReadEffective` calls.
  /// @param id Target packed signal identifier.
  /// @param value Driven value to store.
  /// @param prev_eff Output receiving the previous effective value when the call returns true.
  /// @param new_eff Output receiving the updated effective value when the call returns true.
  /// @return True if the effective value changed, or an error on invalid @p id.
  [[nodiscard]] Result<bool> DepositWithChange(SignalId id, const Logic4& value, Logic4& prev_eff,
                                               Logic4& new_eff);

  /// @brief Deposits a driven bit-slice into `[slice_lsb, slice_lsb + slice_width)` of @p id
  ///        in place with zero temporary heap allocation, capturing prior/updated full effective
  ///        values only when the force-blended effective value changes.
  /// @param id Target packed signal identifier.
  /// @param slice_lsb Zero-based least-significant bit offset within @p id.
  /// @param slice_width Number of bits in the slice to update.
  /// @param slice_val Driven slice value (bit 0 maps to @p slice_lsb).
  /// @param prev_eff Output receiving the previous effective value when the call returns true.
  /// @param new_eff Output receiving the updated effective value when the call returns true.
  /// @return True if the force-blended effective value changed, or an error on invalid @p id.
  [[nodiscard]] Result<bool> DepositSliceWithChange(SignalId id, uint32_t slice_lsb,
                                                    uint32_t slice_width, const Logic4& slice_val,
                                                    Logic4& prev_eff, Logic4& new_eff);

  /// @brief Applies a procedural `force` override on @p id.
  /// @param id Target packed signal identifier.
  /// @param value Forced value to apply across all bits of @p id.
  /// @return True if the effective value changed, or an error on invalid @p id.
  [[nodiscard]] Result<bool> Force(SignalId id, const Logic4& value);

  /// @brief Applies a procedural `force` override on bit slice `[lsb, lsb + width)` of @p id.
  /// @param id Target packed signal identifier.
  /// @param lsb Zero-based least-significant bit offset within @p id.
  /// @param width Number of bits in the slice to force.
  /// @param value Forced slice value.
  /// @return True if the effective value changed, or an error on invalid @p id.
  [[nodiscard]] Result<bool> ForceSlice(SignalId id, uint32_t lsb, uint32_t width,
                                        const Logic4& value);

  /// @brief Releases any procedural `force` on @p id, returning true if effective value changed.
  ///
  /// When @p hold_forced_value is true (IEEE 1800-2023 §10.6.2 variable `release` without an
  /// active procedural `assign`), the forced bits are committed into the underlying driven value
  /// before clearing the force mask so the variable holds its forced value until the next
  /// assignment.
  ///
  /// @param id Target packed signal identifier.
  /// @param hold_forced_value Whether to commit forced bits into the driven plane on release.
  /// @return True if the effective value changed, or an error on invalid @p id.
  [[nodiscard]] Result<bool> Release(SignalId id, bool hold_forced_value = false);

  /// @brief Releases procedural `force` on bit slice `[lsb, lsb + width)` of @p id.
  /// @param id Target packed signal identifier.
  /// @param lsb Zero-based least-significant bit offset within @p id.
  /// @param width Number of bits in the slice to release.
  /// @param hold_forced_value Whether to commit forced slice bits into the driven plane.
  /// @return True if the effective value changed, or an error on invalid @p id.
  [[nodiscard]] Result<bool> ReleaseSlice(SignalId id, uint32_t lsb, uint32_t width,
                                          bool hold_forced_value = false);

  /// @brief Reads effective (force-blended) unpacked array element @p flat_index (out-of-bounds
  ///        returns X/0 per IEEE 1800 §7.4.6).
  /// @param id Unpacked array identifier.
  /// @param flat_index Zero-based flattened element index.
  /// @return Effective element value, or `ErrorCode::kSignalNotFound` on invalid @p id.
  [[nodiscard]] Result<Logic4> ReadArrayElem(ArrayId id, uint32_t flat_index) const;

  /// @brief Reads the underlying unforced driven value of unpacked array element @p flat_index.
  /// @param id Unpacked array identifier.
  /// @param flat_index Zero-based flattened element index.
  /// @return Underlying driven element value, or `ErrorCode::kSignalNotFound` on invalid @p id.
  [[nodiscard]] Result<Logic4> ReadArrayElemDriven(ArrayId id, uint32_t flat_index) const;

  /// @brief Returns true if unpacked array element `(id, flat_index)` is actively forced.
  /// @param id Unpacked array identifier.
  /// @param flat_index Zero-based flattened element index.
  /// @return True when an active force override exists for this element.
  [[nodiscard]] bool IsArrayElemForced(ArrayId id, uint32_t flat_index) const noexcept;

  /// @brief Writes unpacked array element @p flat_index (out-of-bounds write is a safe no-op).
  /// @param id Unpacked array identifier.
  /// @param flat_index Zero-based flattened element index.
  /// @param value Element value to store in the driven plane.
  /// @return True if the effective element value changed, or `ErrorCode::kSignalNotFound`.
  [[nodiscard]] Result<bool> WriteArrayElem(ArrayId id, uint32_t flat_index, const Logic4& value);

  /// @brief Applies a force override on unpacked array element `(id, flat_index)`.
  /// @param id Unpacked array identifier.
  /// @param flat_index Zero-based flattened element index.
  /// @param value Forced element value.
  /// @return True if the effective element value changed, or `ErrorCode::kSignalNotFound`.
  [[nodiscard]] Result<bool> ForceArrayElem(ArrayId id, uint32_t flat_index, const Logic4& value);

  /// @brief Releases any active force override on unpacked array element `(id, flat_index)`.
  /// @param id Unpacked array identifier.
  /// @param flat_index Zero-based flattened element index.
  /// @param hold_forced_value Whether to commit the forced value into the driven plane on release.
  /// @return True if the effective element value changed, or `ErrorCode::kSignalNotFound`.
  [[nodiscard]] Result<bool> ReleaseArrayElem(ArrayId id, uint32_t flat_index,
                                              bool hold_forced_value = false);

  /// @brief Returns raw read-only access to the planar signal value words.
  /// @return Span over `val_words_`.
  [[nodiscard]] std::span<const uint32_t> ValWords() const noexcept { return val_words_; }

  /// @brief Returns raw read-only access to the planar signal X/Z mask words.
  /// @return Span over `xz_words_`.
  [[nodiscard]] std::span<const uint32_t> XzWords() const noexcept { return xz_words_; }

  /// @brief Returns raw read-only access to the planar signal force mask words.
  /// @return Span over `force_mask_`.
  [[nodiscard]] std::span<const uint32_t> ForceMaskWords() const noexcept { return force_mask_; }

  /// @brief Returns raw read-only access to the planar unpacked-array value words.
  /// @return Span over `array_val_words_`.
  [[nodiscard]] std::span<const uint32_t> ArrayValWords() const noexcept {
    return array_val_words_;
  }

  /// @brief Returns raw read-only access to the planar unpacked-array X/Z mask words.
  /// @return Span over `array_xz_words_`.
  [[nodiscard]] std::span<const uint32_t> ArrayXzWords() const noexcept { return array_xz_words_; }

  /// @brief Returns the total logical unpacked-array word count (including unallocated lazy
  /// arrays).
  /// @return Logical word count across all registered arrays.
  [[nodiscard]] uint64_t LogicalArrayWordCount() const noexcept { return logical_array_words_; }

  /// @brief Builds and verifies a `DesignLayoutCertificate` once after design elaboration.
  /// @return Verified `DesignLayoutCertificate`, or `ErrorCode::kInternal` if invariants fail.
  [[nodiscard]] Result<DesignLayoutCertificate> BuildLayoutCertificate() const;

  /// @brief O(1) check returning true iff any signal word currently has a non-zero `force_mask_`.
  /// @return True when at least one signal word is actively forced.
  [[nodiscard]] bool HasAnyActiveForce() const noexcept { return active_force_words_ != 0u; }

  /// @brief Direct unchecked signal layout lookup (caller holds a valid `DesignLayoutCertificate`).
  /// @param id Certified valid signal identifier.
  /// @return Reference to the signal's `SignalLayout`.
  [[nodiscard]] const SignalLayout& LayoutUnchecked(SignalId id) const noexcept {
    return signals_[id.Index()];
  }

  /// @brief Unpacked 64-bit planar `(val, xz)` word pair for narrow (`<= 64`-bit) 4-state signals.
  struct WordPair64 {
    uint64_t val = 0;  ///< Value bit plane (`0`/`1` when known; `0`=X, `1`=Z when `xz` bit is 1).
    uint64_t xz = 0;   ///< Unknown/high-Z mask plane (`1` marks `X` or `Z` bits).
  };

  /// @brief Check-free single-word effective `(val, xz)` read for certified `word_count == 1`
  ///        signals.
  /// @param id Certified single-word signal identifier.
  /// @return Pair of effective `(val, xz)` 32-bit words.
  [[nodiscard]] std::pair<uint32_t, uint32_t> ReadEffectiveWordUnchecked(
      SignalId id) const noexcept {
    const size_t idx = static_cast<size_t>(signals_[id.Index()].word_offset);
    if (!IsSignalForcedFast(id)) {
      return {val_words_[idx], xz_words_[idx]};
    }
    const uint32_t fm = force_mask_[idx];
    const uint32_t v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    return {v, x};
  }

  /// @brief Check-free single-word 2-state force-blended value read for certified
  ///        `word_count == 1 && !four_state` signals.
  /// @param id Certified single-word 2-state signal identifier.
  /// @return Force-blended 32-bit value word.
  [[nodiscard]] uint32_t ReadTwoStateEffectiveWordUnchecked(SignalId id) const noexcept {
    const size_t idx = static_cast<size_t>(signals_[id.Index()].word_offset);
    if (!IsSignalForcedFast(id)) {
      return val_words_[idx];
    }
    const uint32_t fm = force_mask_[idx];
    return (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
  }

  /// @brief Blends a newly written single-word 2-state value with any active `force` bits on
  ///        @p id for check-free intra-block blocking overlays.
  /// @param id Certified single-word 2-state signal identifier.
  /// @param val Driven 32-bit value word (masked to signal width).
  /// @return Force-blended effective 32-bit value word.
  [[nodiscard]] uint32_t BlendForcedWordUnchecked(SignalId id, uint32_t val) const noexcept {
    if (!IsSignalForcedFast(id)) {
      return val;
    }
    const size_t idx = static_cast<size_t>(signals_[id.Index()].word_offset);
    const uint32_t fm = force_mask_[idx];
    return (val & ~fm) | (force_val_[idx] & fm);
  }

  /// @brief Check-free single-word 2-state unforced read (caller verified `!HasAnyActiveForce()`
  ///        and `word_count == 1 && !four_state`).
  /// @param id Certified single-word 2-state signal identifier.
  /// @return Driven 32-bit value word.
  [[nodiscard]] uint32_t ReadTwoStateUnforcedWordUnchecked(SignalId id) const noexcept {
    return val_words_[static_cast<size_t>(signals_[id.Index()].word_offset)];
  }

  /// @brief Check-free narrow (`<= 64`-bit) unforced planar `(val, xz)` read for certified
  ///        signals (`word_count <= 2`).
  /// @param id Certified narrow (`width <= 64`) signal identifier.
  /// @return Unforced 64-bit `(val, xz)` plane pair.
  [[nodiscard]] WordPair64 ReadUnforcedU64Unchecked(SignalId id) const noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    const size_t off = static_cast<size_t>(lay.word_offset);
    uint64_t v = static_cast<uint64_t>(val_words_[off]);
    uint64_t x = static_cast<uint64_t>(xz_words_[off]);
    if (lay.word_count == 2u) {
      v |= static_cast<uint64_t>(val_words_[off + 1u]) << 32u;
      x |= static_cast<uint64_t>(xz_words_[off + 1u]) << 32u;
    }
    return {.val = v, .xz = x};
  }

  /// @brief Check-free narrow (`<= 64`-bit) force-blended planar `(val, xz)` read for certified
  ///        signals (`word_count <= 2`).
  /// @param id Certified narrow (`width <= 64`) signal identifier.
  /// @return Effective (force-blended) 64-bit `(val, xz)` plane pair.
  [[nodiscard]] WordPair64 ReadEffectiveU64Unchecked(SignalId id) const noexcept {
    if (!IsSignalForcedFast(id)) {
      return ReadUnforcedU64Unchecked(id);
    }
    const SignalLayout& lay = signals_[id.Index()];
    const size_t off = static_cast<size_t>(lay.word_offset);
    const uint32_t fm0 = force_mask_[off];
    uint64_t v = static_cast<uint64_t>((val_words_[off] & ~fm0) | (force_val_[off] & fm0));
    uint64_t x = static_cast<uint64_t>((xz_words_[off] & ~fm0) | (force_xz_[off] & fm0));
    if (lay.word_count == 2u) {
      const uint32_t fm1 = force_mask_[off + 1u];
      const uint32_t v1 = (val_words_[off + 1u] & ~fm1) | (force_val_[off + 1u] & fm1);
      const uint32_t x1 = (xz_words_[off + 1u] & ~fm1) | (force_xz_[off + 1u] & fm1);
      v |= static_cast<uint64_t>(v1) << 32u;
      x |= static_cast<uint64_t>(x1) << 32u;
    }
    return {.val = v, .xz = x};
  }

  /// @brief Check-free narrow (`<= 64`-bit) predicate returning true iff any bit of @p id is
  ///        currently overridden by procedural or external `force`.
  /// @param id Certified narrow (`width <= 64`) signal identifier.
  /// @return True when any word of @p id has a non-zero `force_mask_`.
  [[nodiscard]] bool IsForcedUnchecked(SignalId id) const noexcept {
    if (!IsSignalForcedFast(id)) {
      return false;
    }
    if (IsForceBitmapValid()) [[likely]] {
      return true;
    }
    const SignalLayout& lay = signals_[id.Index()];
    const size_t off = static_cast<size_t>(lay.word_offset);
    return force_mask_[off] != 0u || (lay.word_count == 2u && force_mask_[off + 1u] != 0u);
  }

  /// @brief Blends a newly written narrow (`<= 64`-bit) 4-state value with any active `force` bits
  ///        on @p id for check-free intra-block blocking overlays.
  /// @param id Certified narrow (`width <= 64`) signal identifier.
  /// @param val Driven 64-bit value plane (masked to signal width).
  /// @param xz Driven 64-bit unknown/high-Z plane (masked to signal width).
  /// @return Force-blended effective 64-bit `(val, xz)` plane pair.
  [[nodiscard]] WordPair64 BlendForcedU64Unchecked(SignalId id, uint64_t val,
                                                   uint64_t xz) const noexcept {
    if (!IsForcedUnchecked(id)) {
      return {.val = val, .xz = xz};
    }
    const SignalLayout& lay = signals_[id.Index()];
    const size_t off = static_cast<size_t>(lay.word_offset);
    const uint32_t fm0 = force_mask_[off];
    const uint32_t v0 = (static_cast<uint32_t>(val) & ~fm0) | (force_val_[off] & fm0);
    const uint32_t x0 = (static_cast<uint32_t>(xz) & ~fm0) | (force_xz_[off] & fm0);
    uint64_t out_v = static_cast<uint64_t>(v0);
    uint64_t out_x = static_cast<uint64_t>(x0);
    if (lay.word_count == 2u) {
      const uint32_t fm1 = force_mask_[off + 1u];
      const uint32_t v1 = (static_cast<uint32_t>(val >> 32u) & ~fm1) | (force_val_[off + 1u] & fm1);
      const uint32_t x1 = (static_cast<uint32_t>(xz >> 32u) & ~fm1) | (force_xz_[off + 1u] & fm1);
      out_v |= static_cast<uint64_t>(v1) << 32u;
      out_x |= static_cast<uint64_t>(x1) << 32u;
    }
    return {.val = out_v, .xz = out_x};
  }

  /// @brief Check-free single-word deposit returning true iff the effective `(val, xz)` word
  ///        changed.
  /// @param id Certified single-word signal identifier.
  /// @param val New value bits (masked to signal width).
  /// @param xz New X/Z mask bits (masked to signal width, cleared for 2-state signals).
  /// @return True if the force-blended effective word changed.
  [[nodiscard]] bool DepositWordUnchecked(SignalId id, uint32_t val, uint32_t xz) noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    const uint32_t mask = TopWordMask(lay.width);
    const uint32_t masked_v = val & mask;
    const uint32_t masked_x = lay.four_state ? (xz & mask) : 0u;
    const size_t idx = static_cast<size_t>(lay.word_offset);
    const uint32_t prev_v = val_words_[idx];
    const uint32_t prev_x = xz_words_[idx];
    val_words_[idx] = masked_v;
    xz_words_[idx] = masked_x;
    const bool driven_changed = (prev_v != masked_v || prev_x != masked_x);
    if (dirty_tracking_enabled_ && driven_changed) {
      MarkSignalDirty(id);
    }
    if (!IsSignalForcedFast(id)) {
      return driven_changed;
    }
    const uint32_t fm = force_mask_[idx];
    const uint32_t old_eff_v = (prev_v & ~fm) | (force_val_[idx] & fm);
    const uint32_t old_eff_x = (prev_x & ~fm) | (force_xz_[idx] & fm);
    const uint32_t new_eff_v = (masked_v & ~fm) | (force_val_[idx] & fm);
    const uint32_t new_eff_x = (masked_x & ~fm) | (force_xz_[idx] & fm);
    return old_eff_v != new_eff_v || old_eff_x != new_eff_x;
  }

  /// @brief Check-free single-word 2-state unforced deposit returning true iff `val` changed.
  /// @param id Certified single-word 2-state signal identifier.
  /// @param val New 2-state value bits (masked to signal width).
  /// @return True if the stored word changed.
  [[nodiscard]] bool DepositTwoStateUnforcedWordUnchecked(SignalId id, uint32_t val) noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    const uint32_t masked_v = val & TopWordMask(lay.width);
    const size_t idx = static_cast<size_t>(lay.word_offset);
    const uint32_t prev_v = val_words_[idx];
    const uint32_t prev_x = xz_words_[idx];
    val_words_[idx] = masked_v;
    xz_words_[idx] = 0u;
    const bool changed = (prev_v != masked_v || prev_x != 0u);
    if (dirty_tracking_enabled_ && changed) {
      MarkSignalDirty(id);
    }
    return changed;
  }

  /// @brief Check-free narrow (`<= 64`-bit) full-width or partial-slice 4-state deposit returning
  ///        true iff the force-blended effective value changed, capturing prior/updated effective
  ///        64-bit `(val, xz)` planes only when changed.
  /// @param id Certified narrow (`width <= 64`) packed signal identifier.
  /// @param val Driven value plane bits (aligned at bit 0 for partial slices).
  /// @param xz Driven X/Z mask plane bits (aligned at bit 0 for partial slices; cleared for
  ///        2-state signals).
  /// @param slice_lsb Zero-based bit offset of partial slice (`0` when full-width).
  /// @param slice_width Partial slice width (`0` selects full-width deposit).
  /// @param prev_eff Output receiving the previous effective `(val, xz)` planes when changed.
  /// @param new_eff Output receiving the updated effective `(val, xz)` planes when changed.
  /// @return True iff the force-blended effective value of @p id changed.
  [[nodiscard]] bool DepositNarrow64WithChange(SignalId id, uint64_t val, uint64_t xz,
                                               uint8_t slice_lsb, uint8_t slice_width,
                                               WordPair64& prev_eff,
                                               WordPair64& new_eff) noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    const uint64_t full_mask =
        (lay.width >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << lay.width) - 1u);
    const size_t off = static_cast<size_t>(lay.word_offset);
    uint64_t old_v = static_cast<uint64_t>(val_words_[off]);
    uint64_t old_x = static_cast<uint64_t>(xz_words_[off]);
    if (lay.word_count == 2u) {
      old_v |= static_cast<uint64_t>(val_words_[off + 1u]) << 32u;
      old_x |= static_cast<uint64_t>(xz_words_[off + 1u]) << 32u;
    }

    uint64_t new_v = 0u;
    uint64_t new_x = 0u;
    if (slice_width == 0u) {
      new_v = val & full_mask;
      new_x = xz & full_mask;
      if (!lay.four_state) {
        new_v &= ~new_x;
        new_x = 0u;
      }
    } else {
      if (slice_lsb >= 64u) {
        return false;
      }
      const uint64_t sm =
          (slice_width >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << slice_width) - 1u);
      const uint64_t shifted_mask = (sm << slice_lsb) & full_mask;
      uint64_t sv = val & sm;
      uint64_t sx = xz & sm;
      if (!lay.four_state) {
        sv &= ~sx;
        sx = 0u;
      }
      new_v = (old_v & ~shifted_mask) | ((sv << slice_lsb) & shifted_mask);
      new_x = (old_x & ~shifted_mask) | ((sx << slice_lsb) & shifted_mask);
    }

    const bool driven_changed = (old_v != new_v || old_x != new_x);
    if (!driven_changed) {
      return false;
    }
    val_words_[off] = static_cast<uint32_t>(new_v);
    xz_words_[off] = static_cast<uint32_t>(new_x);
    if (lay.word_count == 2u) {
      val_words_[off + 1u] = static_cast<uint32_t>(new_v >> 32u);
      xz_words_[off + 1u] = static_cast<uint32_t>(new_x >> 32u);
    }
    if (dirty_tracking_enabled_) {
      MarkSignalDirty(id);
    }
    if (!IsSignalForcedFast(id)) {
      prev_eff = {.val = old_v, .xz = old_x};
      new_eff = {.val = new_v, .xz = new_x};
      return true;
    }
    uint64_t fm = static_cast<uint64_t>(force_mask_[off]);
    uint64_t fv = static_cast<uint64_t>(force_val_[off]);
    uint64_t fx = static_cast<uint64_t>(force_xz_[off]);
    if (lay.word_count == 2u) {
      fm |= static_cast<uint64_t>(force_mask_[off + 1u]) << 32u;
      fv |= static_cast<uint64_t>(force_val_[off + 1u]) << 32u;
      fx |= static_cast<uint64_t>(force_xz_[off + 1u]) << 32u;
    }
    prev_eff = {.val = (old_v & ~fm) | (fv & fm), .xz = (old_x & ~fm) | (fx & fm)};
    new_eff = {.val = (new_v & ~fm) | (fv & fm), .xz = (new_x & ~fm) | (fx & fm)};
    return prev_eff.val != new_eff.val || prev_eff.xz != new_eff.xz;
  }

  /// @brief Check-free narrow (`<= 64`-bit) predicate returning true iff a full-width candidate
  ///        `(val, xz)` pair is bit-for-bit identical to the stored driven planes of @p id
  ///        (returns false if a 2-state target receives unknown bits).
  /// @param id Certified narrow (`width <= 64`) packed signal identifier.
  /// @param val Candidate driven value plane bits.
  /// @param xz Candidate driven X/Z mask plane bits.
  /// @return True iff `(val, xz)` matches the stored driven planes exactly.
  [[nodiscard]] bool DrivenEqualsNarrow64Unchecked(SignalId id, uint64_t val,
                                                   uint64_t xz) const noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    const uint64_t full_mask =
        (lay.width >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << lay.width) - 1u);
    const uint64_t nx = xz & full_mask;
    if (!lay.four_state && nx != 0u) {
      return false;
    }
    const size_t off = static_cast<size_t>(lay.word_offset);
    uint64_t sv = static_cast<uint64_t>(val_words_[off]);
    uint64_t sx = static_cast<uint64_t>(xz_words_[off]);
    if (lay.word_count == 2u) {
      sv |= static_cast<uint64_t>(val_words_[off + 1u]) << 32u;
      sx |= static_cast<uint64_t>(xz_words_[off + 1u]) << 32u;
    }
    return sv == (val & full_mask) && sx == (lay.four_state ? nx : 0u);
  }

  /// @brief Check-free O(words) predicate returning true iff @p val is bit-for-bit identical to
  ///        the stored driven `(val_words_, xz_words_)` of @p id (returns false if width differs or
  ///        if a 2-state target receives unknown bits so callers preserve truncation/X warnings).
  /// @param id Packed signal identifier (must be valid).
  /// @param val Candidate 4-state value to compare against stored driven bits.
  /// @return True iff @p val matches the stored driven bits exactly.
  [[nodiscard]] bool DrivenEqualsUnchecked(SignalId id, const Logic4& val) const noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    if (val.Width() != lay.width) [[unlikely]] {
      return false;
    }
    const size_t off = static_cast<size_t>(lay.word_offset);
    const uint32_t mask = TopWordMask(lay.width);
    if (lay.word_count == 1u) [[likely]] {
      if (val_words_[off] != (val.ValWords()[0] & mask)) {
        return false;
      }
      const uint32_t nx = val.XzWords()[0] & mask;
      if (!lay.four_state && nx != 0u) {
        return false;
      }
      return xz_words_[off] == (lay.four_state ? nx : 0u);
    }
    const auto vws = val.ValWords();
    const auto xws = val.XzWords();
    const uint32_t last = lay.word_count - 1u;
    for (uint32_t i = 0u; i < lay.word_count; ++i) {
      const uint32_t wm = (i == last) ? mask : UINT32_MAX;
      const uint32_t nx = xws[i] & wm;
      if (!lay.four_state && nx != 0u) {
        return false;
      }
      if (val_words_[off + i] != (vws[i] & wm) ||
          xz_words_[off + i] != (lay.four_state ? nx : 0u)) {
        return false;
      }
    }
    return true;
  }

  /// @brief Enables or disables incremental dirty-signal and dirty-array tracking.
  /// @param enable True to allocate dirty bitsets and record subsequent mutations; false to
  ///        disable and clear tracking buffers.
  void EnableDirtyTracking(bool enable);

  /// @brief Clears all accumulated dirty signal and array element records while keeping tracking
  ///        enabled if active.
  void ResetDirtyTracking() const noexcept;

  /// @brief Returns true if incremental dirty tracking is currently enabled on this buffer.
  /// @return True when dirty tracking is active.
  [[nodiscard]] bool HasDirtyTracking() const noexcept { return dirty_tracking_enabled_; }

  /// @brief Marks packed signal @p id as modified since the last incremental sync.
  /// @param id Modified signal identifier.
  void MarkSignalDirty(SignalId id) noexcept;

  /// @brief Marks unpacked array element `(id, flat_index)` as modified since the last sync.
  /// @param id Modified unpacked array identifier.
  /// @param flat_index Flattened element index within @p id.
  void MarkArrayElemDirty(ArrayId id, uint32_t flat_index) noexcept;

  /// @brief Returns the number of dirty packed signals recorded since the last sync (or total
  ///        signal count if the dirty high-water threshold overflowed).
  /// @return Count of dirty packed signals pending sync.
  [[nodiscard]] size_t DirtySignalCount() const noexcept {
    return dirty_sigs_overflow_ ? signals_.size() : dirty_sigs_.size();
  }

  /// @brief Copies only packed signal value and force planes from @p src, reusing existing
  ///        vector capacity and skipping unpacked array planes and immutable signal metadata
  ///        whenever the signal layouts already match.
  /// @param src Source `StateBuffer` whose packed signal planes are copied.
  void CopySignalPlanesFrom(const StateBuffer& src);

  /// @brief Copies packed signal and unpacked array value/force planes from @p src, reusing
  ///        existing vector capacity whenever layouts already match.
  /// @param src Source `StateBuffer` whose signal and array planes are copied.
  void CopyAllPlanesFrom(const StateBuffer& src);

  /// @brief Incrementally synchronizes only dirty packed signals from @p src when dirty tracking
  ///        is active and layouts match, falling back to a full plane copy otherwise, then clears
  ///        @p src's dirty signal tracking state.
  /// @param src Source `StateBuffer` whose modified packed signal planes are synchronized.
  /// @return Number of packed signals synchronized (full signal count on fallback).
  size_t SyncSignalPlanesFrom(const StateBuffer& src);

  /// @brief Incrementally synchronizes dirty packed signals and (optionally) dirty unpacked array
  ///        elements from @p src, falling back to full plane copies on layout mismatch, disabled
  ///        tracking, or dirty high-water overflow, then clears @p src's dirty tracking state.
  /// @param src Source `StateBuffer` whose modified planes are synchronized.
  /// @param include_arrays True to synchronize unpacked array planes in addition to signal planes.
  /// @return Number of packed signals synchronized (full signal count on fallback).
  size_t SyncAllPlanesFrom(const StateBuffer& src, bool include_arrays);

  /// @brief Disables dirty tracking and clears buffers (used when selective Preponed sync bypasses
  ///        full-design dirty tracking).
  void SuspendDirtyTracking() const noexcept {
    dirty_tracking_enabled_ = false;
    dirty_sigs_overflow_ = false;
    dirty_arrays_overflow_ = false;
    dirty_sigs_.clear();
    dirty_array_elems_.clear();
    dirty_sig_bits_.clear();
  }

  /// @brief Synchronizes only the packed signals listed in @p sigs from @p src, returning the
  ///        number of watched signals whose value or force state changed (or full signal count on
  ///        layout mismatch fallback).
  /// @param src Source `StateBuffer` to read current signal planes from.
  /// @param sigs Watched packed signal identifiers to synchronize.
  /// @return Number of watched signals updated (or full signal count on fallback).
  size_t SyncSelectedSignalPlanesFrom(const StateBuffer& src, std::span<const SignalId> sigs);

  /// @brief Copies unpacked array metadata from @p src and materializes/copies backing planes ONLY
  ///        for the arrays listed in @p arrs (leaving unwatched arrays lazy/unallocated).
  /// @param src Source `StateBuffer` to copy array metadata and watched planes from.
  /// @param arrs Watched unpacked array identifiers to materialize and copy.
  void CopySelectedArraysFrom(const StateBuffer& src, std::span<const ArrayId> arrs);

  /// @brief Synchronizes backing planes ONLY for the unpacked arrays listed in @p arrs from @p src.
  /// @param src Source `StateBuffer` to synchronize watched array planes from.
  /// @param arrs Watched unpacked array identifiers to synchronize.
  void SyncSelectedArraysFrom(const StateBuffer& src, std::span<const ArrayId> arrs);

  /// @brief Semantic equality comparison across all logical planar arenas and layouts
  ///        (ignoring transient dirty-tracking bookkeeping and lazy vs materialized storage).
  /// @param rhs Other `StateBuffer` to compare against.
  /// @return True iff both buffers have identical layouts and logical planar state.
  bool operator==(const StateBuffer& rhs) const noexcept;

 private:
  void EnsureForcePlanesAllocated();
  void EnsureForcePlanesAndBitmapAllocated();
  void RebuildForceBitmapFromPlanes();
  void InvalidateForceBitmap() noexcept {
    signal_forced_valid_ = false;
    forced_signal_count_ = 0u;
  }
  void UpdateSignalForceBit(SignalId id, bool forced) noexcept {
    const size_t sidx = id.Index();
    const size_t w = sidx >> 6u;
    if (w >= signal_forced_bits_.size()) {
      return;
    }
    const uint64_t mask = 1ULL << (sidx & 63u);
    const bool was_forced = (signal_forced_bits_[w] & mask) != 0ULL;
    if (forced && !was_forced) {
      signal_forced_bits_[w] |= mask;
      ++forced_signal_count_;
    } else if (!forced && was_forced) {
      signal_forced_bits_[w] &= ~mask;
      --forced_signal_count_;
    }
  }
  [[nodiscard]] bool IsForceBitmapValid() const noexcept {
    return signal_forced_valid_ && signal_forced_sig_count_ == signals_.size() &&
           signal_forced_word_count_ == val_words_.size();
  }
  [[nodiscard]] bool IsSignalForcedBit(size_t sig_idx) const noexcept {
    const size_t w = sig_idx >> 6u;
    return w < signal_forced_bits_.size() &&
           ((signal_forced_bits_[w] >> (sig_idx & 63u)) & 1ULL) != 0ULL;
  }
  [[nodiscard]] bool IsSignalForcedFast(SignalId id) const noexcept {
    if (active_force_words_ == 0u || force_mask_.empty()) {
      return false;
    }
    if (IsForceBitmapValid()) [[likely]] {
      return IsSignalForcedBit(id.Index());
    }
    return true;
  }
  [[nodiscard]] Status EnsureArrayAllocated(size_t array_idx);
  [[nodiscard]] static constexpr uint64_t MakeArrayForceKey(ArrayId id,
                                                            uint32_t flat_index) noexcept {
    return (static_cast<uint64_t>(id.raw) << 32u) | static_cast<uint64_t>(flat_index);
  }
  [[nodiscard]] static uint64_t HashArrayLayoutEntry(size_t idx, const ArrayLayout& lay,
                                                     const Logic4& init_val) noexcept;

  std::vector<SignalLayout> signals_;
  std::vector<uint32_t> val_words_;
  std::vector<uint32_t> xz_words_;
  std::vector<uint32_t> force_mask_;
  std::vector<uint32_t> force_val_;
  std::vector<uint32_t> force_xz_;
  uint64_t active_force_words_ = 0;
  std::vector<uint64_t> signal_forced_bits_;
  size_t forced_signal_count_ = 0;
  size_t signal_forced_sig_count_ = 0;
  size_t signal_forced_word_count_ = 0;
  bool signal_forced_valid_ = true;

  std::vector<ArrayLayout> arrays_;
  std::vector<Logic4> array_init_vals_;
  std::vector<uint32_t> array_val_words_;
  std::vector<uint32_t> array_xz_words_;
  std::unordered_map<uint64_t, Logic4> array_forces_;
  uint64_t logical_array_words_ = 0;
  uint64_t array_layout_sig_ = 0;

  mutable bool dirty_tracking_enabled_ = false;
  mutable bool dirty_sigs_overflow_ = false;
  mutable bool dirty_arrays_overflow_ = false;
  mutable std::vector<uint64_t> dirty_sig_bits_;
  mutable std::vector<uint32_t> dirty_sigs_;
  mutable std::vector<std::pair<uint32_t, uint32_t>> dirty_array_elems_;
};

}  // namespace svpp
