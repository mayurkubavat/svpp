// =============================================================================
// kernel_crv_rand_fields.hpp — Private CRV Array Snapshot, Writeback & Assoc Key Rewriting
// =============================================================================

/// @file kernel_crv_rand_fields.hpp
/// @brief Internal helpers shared between `kernel_crv_cov.cpp` and
///        `kernel_crv_cov_rand.cpp` for class-field array/queue/associative-array
///        snapshotting, deterministic sorted-key writeback, and sparse integer-key
///        associative-array constraint rewriting (IEEE 1800-2023 §7.8, §18.4–§18.5).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

/// Maps a CRV array field key (e.g., `"aa"` or `"sub.aa"`) to its sorted
/// runtime integer keys whenever those keys differ from dense `0..N-1`.
using AssocKeyMap = std::unordered_map<std::string, std::vector<int64_t>>;

/// @brief Returns true if `fm` is an array-like CRV container (fixed unpacked
///        array, dynamic array, queue, or associative array).
[[nodiscard]] inline bool IsCrvArrayLikeField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
         fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kAssocArray;
}

/// @brief Returns true if `fm` is a container of class-object handles.
[[nodiscard]] inline bool IsCrvObjArrayField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.class_id.IsValid() && IsCrvArrayLikeField(fm);
}

/// @brief Computes flattened element count for fixed multi-dim unpacked fields.
[[nodiscard]] uint32_t ComputeCrvFlatFixedSize(const ir::ClassFieldMeta& fm) noexcept;

/// @brief Snapshots an associative array handle into deterministic sorted-key
///        element order, optionally recording sparse integer keys into
///        `sparse_assoc_keys`.
[[nodiscard]] std::vector<Logic4> SnapshotAssocArrayValues(
    const HvlHeap& heap, uint32_t dh, uint32_t elem_width, bool elem_signed,
    const std::string& field_key, AssocKeyMap* sparse_assoc_keys);

/// @brief Records sorted integer keys for an associative-array handle into
///        `sparse_assoc_keys` if the array has non-empty sparse integer keys.
void RecordAssocHandleSparseKeys(const HvlHeap& heap, uint32_t dh, const std::string& field_key,
                                 AssocKeyMap& sparse_assoc_keys);

/// @brief Writes solved element values back to an associative array handle in
///        deterministic sorted-key order (never creating or erasing keys).
void WriteAssocArrayValues(HvlHeap& heap, uint32_t dh, uint32_t elem_width, bool elem_signed,
                           const std::vector<Logic4>& vals);

/// @brief Snapshots a class field array/queue/associative-array into dense
///        element order (recording sparse integer keys when applicable).
[[nodiscard]] std::vector<Logic4> SnapshotCrvArrayField(const HvlHeap& heap, uint32_t dh,
                                                        const ir::ClassFieldMeta& fm,
                                                        const std::string& field_key,
                                                        AssocKeyMap* sparse_assoc_keys);

/// @brief Writes solved array/queue/associative-array values back to a class
///        object field.
void WriteCrvArrayField(HvlHeap& heap, ObjectId target_oid, size_t field_idx,
                        const ir::ClassFieldMeta& fm, const std::vector<Logic4>& vals);

/// @brief Rewrites a constraint block to map sparse integer associative-array
///        keys and `foreach (aa[k])` iterators onto dense `0..N-1` solver slots.
[[nodiscard]] ir::ConstraintBlockIR RewriteSparseAssocConstraintBlock(
    const ir::ConstraintBlockIR& blk, const AssocKeyMap& sparse_assoc_keys);

}  // namespace svpp::sim::detail
