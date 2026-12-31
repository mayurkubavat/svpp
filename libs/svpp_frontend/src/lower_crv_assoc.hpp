// =============================================================================
// lower_crv_assoc.hpp — Private CRV Associative-Array & N-D Packed Helpers
// =============================================================================

/// @file lower_crv_assoc.hpp
/// @brief Internal CRV lowering helpers for associative-array field detection
///        and generalized N-dimensional packed-array indexing/slicing
///        (IEEE 1800-2023 §7.4.1, §7.8, §18.4–§18.5).

#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include "lower_context.hpp"

namespace svpp::frontend::detail {

/// @brief Returns true if class field `fm` is an array-like CRV container
///        (fixed unpacked array, dynamic array, queue, or associative array).
[[nodiscard]] inline bool IsCrvArrayLikeField(const ir::ClassFieldMeta& fm) noexcept {
  return fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
         fm.hvl_kind == ir::HvlKind::kDynArray || fm.hvl_kind == ir::HvlKind::kAssocArray;
}

/// @brief Returns true if `name` is an IEEE 1800 §20.7 array query system function.
[[nodiscard]] inline bool IsCrvArrayQueryFuncName(std::string_view name) noexcept {
  return name == "$size" || name == "$left" || name == "$right" || name == "$high" ||
         name == "$low" || name == "$dimensions" || name == "$unpacked_dimensions" ||
         name == "$increment";
}

/// @brief Infers `(width, is_signed)` for a captured outer IR expression.
[[nodiscard]] std::pair<uint32_t, bool> InferCapturedIrExprWS(const ir::IrExpr& e,
                                                              const ir::SimDesign& design,
                                                              const LocalFrameBuilder* fb,
                                                              ClassId cur_cls, uint32_t fallback_w);

/// @brief Returns the bit width of one element along the outermost packed
///        dimension of `rt` (`1` for plain 1-D packed bit vectors).
[[nodiscard]] uint32_t CrvPackedOuterElemWidth(const lang::ResolvedType& rt) noexcept;

/// @brief Peels the outermost packed dimension from an N-dimensional packed
///        type `outer_rt` (`N >= 2`, or a 1-D packed array of multi-bit
///        elements such as packed structs), returning the inner packed type.
[[nodiscard]] std::optional<lang::ResolvedType> PeelCrvPackedDim(
    const lang::ResolvedType& outer_rt);

/// @brief Maps a constant SystemVerilog index `sv_idx` on the outermost packed
///        dimension of `vt` to physical `(msb, lsb)` bit positions.
[[nodiscard]] std::optional<std::pair<uint32_t, uint32_t>> MapCrvPackedBitIndex(
    const lang::ResolvedType& vt, int64_t sv_idx) noexcept;

/// @brief Maps a constant part-select (`[lv:rv]`, `[lv +: rv]`, `[lv -: rv]`)
///        on the outermost packed dimension of `vt` to physical `(msb, lsb)`.
[[nodiscard]] std::optional<std::pair<uint32_t, uint32_t>> MapCrvPackedSliceBounds(
    const lang::ResolvedType& vt, lang::SliceKind kind, int64_t lv, int64_t rv) noexcept;

/// @brief Builds the dynamic bit-shift expression and slice width for a
///        non-constant index or indexed part-select on the outermost packed
///        dimension of `vt`.
[[nodiscard]] std::optional<std::pair<ir::ConstraintExprPtr, uint32_t>> BuildCrvDynamicShift(
    const lang::ResolvedType& vt, ir::ConstraintExprPtr idx_e,
    std::optional<std::pair<lang::SliceKind, uint32_t>> slice_spec, SourceLoc loc);

}  // namespace svpp::frontend::detail
