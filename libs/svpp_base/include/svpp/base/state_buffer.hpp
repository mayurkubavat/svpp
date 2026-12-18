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

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"

namespace svpp {

/// Contiguous slice descriptor for one packed signal inside `StateBuffer`.
struct SignalLayout {
  uint32_t word_offset = 0;
  uint32_t word_count = 1;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  bool operator==(const SignalLayout&) const noexcept = default;
};

/// Contiguous slice descriptor for one unpacked array inside `StateBuffer`.
struct ArrayLayout {
  uint32_t word_offset = 0;
  uint32_t elem_word_count = 1;
  uint32_t elem_width = 1;
  uint32_t elem_count = 0;
  bool is_signed = false;
  bool four_state = true;
  bool operator==(const ArrayLayout&) const noexcept = default;
};

/// Branch construct kind preserved for deterministic `svpp.evidence/1` attribution.
enum class BranchKind : uint8_t {
  kIf,
  kCase,
  kTernary,
};

/// Evaluated branch predicate recorded during procedural/dataflow evaluation.
struct StagedBranch {
  SourceLoc loc = SourceLoc::Unknown();
  BranchKind kind = BranchKind::kIf;
  std::string condition;
  std::string evaluated;
  bool taken = false;
};

/// Single staged signal write emitted by a parallel worker into `PartitionWriteLog`.
struct StagedWrite {
  SignalId signal;
  Logic4 value;
  ProcessId process;
  StmtId stmt;
  SourceLoc loc = SourceLoc::Unknown();
  uint32_t branch_offset = 0;
  uint32_t branch_count = 0;
};

/// Single staged unpacked-array element write emitted into `PartitionWriteLog`.
struct StagedArrayWrite {
  ArrayId array;
  uint32_t flat_index = 0;
  Logic4 value;
};

/// 128-byte cache-line-aligned per-partition scratch buffer for lock-free
/// parallel evaluation (`CpuParallel` via Taskflow).
struct alignas(128) PartitionWriteLog {
  std::vector<StagedWrite> writes;
  std::vector<StagedArrayWrite> array_writes;
  std::vector<StagedBranch> branches;

  void Clear() noexcept {
    writes.clear();
    array_writes.clear();
    branches.clear();
  }
};

static_assert(alignof(PartitionWriteLog) == 128,
              "PartitionWriteLog must be 128-byte aligned for Apple Silicon M-series P-cores");

class StateBuffer;

/// Machine-checked layout certificate built once at `Kernel` construction verifying
/// that every `SignalId` and `ArrayId` slice has non-overflowing
/// `word_offset + word_count <= total_words` (matching `KernelSafety.layoutCertValid`).
struct DesignLayoutCertificate {
  uint32_t signal_count = 0;
  uint32_t array_count = 0;
  uint32_t total_signal_words = 0;
  uint32_t total_array_words = 0;
  bool valid = false;

  [[nodiscard]] bool Covers(const StateBuffer& buf) const noexcept;
};

/// Flat planar SoA simulation state with orthogonal `force`/`release` planes.
class StateBuffer {
 public:
  StateBuffer() = default;

  /// Registers a packed signal and allocates its planar words (initialized to `init`).
  [[nodiscard]] SignalId AddSignal(uint32_t width, bool is_signed, bool four_state,
                                   const Logic4& init);

  /// Registers a fixed-size unpacked array and allocates its planar element arena.
  [[nodiscard]] ArrayId AddArray(uint32_t elem_width, uint32_t elem_count, bool is_signed,
                                 bool four_state, const Logic4& elem_init);

  [[nodiscard]] size_t SignalCount() const noexcept { return signals_.size(); }
  [[nodiscard]] size_t ArrayCount() const noexcept { return arrays_.size(); }
  [[nodiscard]] std::span<const SignalLayout> SignalLayouts() const noexcept { return signals_; }
  [[nodiscard]] std::span<const ArrayLayout> ArrayLayouts() const noexcept { return arrays_; }

  /// Reads the effective (force-blended) value of `id`.
  [[nodiscard]] Result<Logic4> ReadEffective(SignalId id) const;

  /// Zero-allocation single-bit effective read (OOB returns `Bit4::kX` per IEEE 1800 §11.5.1).
  [[nodiscard]] Bit4 ReadEffectiveBit(SignalId id, int64_t bit_idx) const noexcept;

  /// Reads the underlying unforced driven value of `id`.
  [[nodiscard]] Result<Logic4> ReadDriven(SignalId id) const;

  /// Fast O(words) check: true iff any effective bit of `id` is `X` or `Z`.
  [[nodiscard]] bool HasUnknown(SignalId id) const noexcept;

  /// Returns true if any bit of `id` is currently overridden by procedural `force`.
  [[nodiscard]] bool IsForced(SignalId id) const noexcept;

  /// Count of signals currently having at least one forced bit.
  [[nodiscard]] size_t ForcedSignalCount() const noexcept;

  /// Deposits a driven value into `id`, returning `true` if the effective value changed.
  [[nodiscard]] Result<bool> Deposit(SignalId id, const Logic4& value);

  /// Deposits a driven value into `id`; when the effective value changes, writes the prior and
  /// updated effective values into `prev_eff` and `new_eff` without extra `ReadEffective` calls.
  [[nodiscard]] Result<bool> DepositWithChange(SignalId id, const Logic4& value, Logic4& prev_eff,
                                               Logic4& new_eff);

  /// Applies a procedural `force` override on `id`, returning `true` if effective value changed.
  [[nodiscard]] Result<bool> Force(SignalId id, const Logic4& value);

  /// Applies a procedural `force` override on bit slice `[lsb, lsb + width)` of `id`.
  [[nodiscard]] Result<bool> ForceSlice(SignalId id, uint32_t lsb, uint32_t width,
                                        const Logic4& value);

  /// Releases any procedural `force` on `id`, returning `true` if effective value changed.
  /// When `hold_forced_value` is true (IEEE 1800-2023 §10.6.2 variable `release` without an active
  /// procedural `assign`), the forced bits are committed into the underlying driven value before
  /// clearing the force mask so the variable holds its forced value until the next assignment.
  [[nodiscard]] Result<bool> Release(SignalId id, bool hold_forced_value = false);

  /// Releases procedural `force` on bit slice `[lsb, lsb + width)` of `id`.
  [[nodiscard]] Result<bool> ReleaseSlice(SignalId id, uint32_t lsb, uint32_t width,
                                          bool hold_forced_value = false);

  /// Reads unpacked array element `flat_index` (out-of-bounds returns X/0 per IEEE 1800 §7.4.6).
  [[nodiscard]] Result<Logic4> ReadArrayElem(ArrayId id, uint32_t flat_index) const;

  /// Writes unpacked array element `flat_index` (out-of-bounds write is a safe no-op).
  [[nodiscard]] Result<bool> WriteArrayElem(ArrayId id, uint32_t flat_index, const Logic4& value);

  /// Raw read-only access to planar arenas (zero-copy seam for `svpp_sc`, `svpp_dpi`, `metal-cpp`).
  [[nodiscard]] std::span<const uint32_t> ValWords() const noexcept { return val_words_; }
  [[nodiscard]] std::span<const uint32_t> XzWords() const noexcept { return xz_words_; }
  [[nodiscard]] std::span<const uint32_t> ForceMaskWords() const noexcept { return force_mask_; }

  /// Builds and verifies a `DesignLayoutCertificate` once after design elaboration.
  [[nodiscard]] Result<DesignLayoutCertificate> BuildLayoutCertificate() const;

  /// O(1) check: true iff any signal word currently has a non-zero `force_mask_`.
  [[nodiscard]] bool HasAnyActiveForce() const noexcept { return active_force_words_ != 0u; }

  /// Direct unchecked signal layout lookup (caller holds a valid `DesignLayoutCertificate`).
  [[nodiscard]] const SignalLayout& LayoutUnchecked(SignalId id) const noexcept {
    return signals_[id.Index()];
  }

  /// Check-free single-word effective `(val, xz)` read for certified `word_count == 1` signals.
  [[nodiscard]] std::pair<uint32_t, uint32_t> ReadEffectiveWordUnchecked(
      SignalId id) const noexcept {
    const uint32_t idx = signals_[id.Index()].word_offset;
    const uint32_t fm = force_mask_[idx];
    const uint32_t v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    return {v, x};
  }

  /// Check-free single-word 2-state unforced read (caller verified `!HasAnyActiveForce()` and
  /// `word_count == 1 && !four_state`).
  [[nodiscard]] uint32_t ReadTwoStateUnforcedWordUnchecked(SignalId id) const noexcept {
    return val_words_[signals_[id.Index()].word_offset];
  }

  /// Check-free single-word deposit returning true iff the effective `(val, xz)` word changed.
  [[nodiscard]] bool DepositWordUnchecked(SignalId id, uint32_t val, uint32_t xz) noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    const uint32_t mask = TopWordMask(lay.width);
    const uint32_t masked_v = val & mask;
    const uint32_t masked_x = lay.four_state ? (xz & mask) : 0u;
    const uint32_t idx = lay.word_offset;
    const uint32_t fm = force_mask_[idx];
    const uint32_t old_eff_v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t old_eff_x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    val_words_[idx] = masked_v;
    xz_words_[idx] = masked_x;
    const uint32_t new_eff_v = (masked_v & ~fm) | (force_val_[idx] & fm);
    const uint32_t new_eff_x = (masked_x & ~fm) | (force_xz_[idx] & fm);
    return old_eff_v != new_eff_v || old_eff_x != new_eff_x;
  }

  /// Check-free single-word 2-state unforced deposit returning true iff `val` changed.
  [[nodiscard]] bool DepositTwoStateUnforcedWordUnchecked(SignalId id, uint32_t val) noexcept {
    const SignalLayout& lay = signals_[id.Index()];
    const uint32_t masked_v = val & TopWordMask(lay.width);
    const uint32_t idx = lay.word_offset;
    const uint32_t prev_v = val_words_[idx];
    const uint32_t prev_x = xz_words_[idx];
    val_words_[idx] = masked_v;
    xz_words_[idx] = 0u;
    return prev_v != masked_v || prev_x != 0u;
  }

  bool operator==(const StateBuffer& rhs) const noexcept = default;

 private:
  std::vector<SignalLayout> signals_;
  std::vector<uint32_t> val_words_;
  std::vector<uint32_t> xz_words_;
  std::vector<uint32_t> force_mask_;
  std::vector<uint32_t> force_val_;
  std::vector<uint32_t> force_xz_;
  uint32_t active_force_words_ = 0;

  std::vector<ArrayLayout> arrays_;
  std::vector<uint32_t> array_val_words_;
  std::vector<uint32_t> array_xz_words_;
};

}  // namespace svpp
