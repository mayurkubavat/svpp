/**
 * @file lower_pattern.hpp
 * @brief Shared packed-struct bit-range normalization helpers for lvalue, expression, and pattern
 * lowering.
 */
#pragma once

#include <fmt/format.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

// Storage for a fixed member starts at its lowest numeric index.
inline int32_t FieldIndexBase(const lang::ResolvedStructField& field) {
  if (field.unpacked_dims.empty()) {
    return 0;
  }
  const auto& dim = field.unpacked_dims.front();
  return std::min(dim.left, dim.right);
}

ir::IrExprPtr NormalizeFieldIndex(const lang::ResolvedStructField& field, ir::IrExprPtr index,
                                  SourceLoc loc);

// IEEE 1800-2023 §§5.10, 10.9. Each brace level describes exactly one
// dimension or one struct. Validate counts before expanding a replication.
template <typename EvalCount>
Result<std::vector<const lang::Expr*>> BindPositionalPattern(const lang::AssignPatternExpr& pat,
                                                             size_t expected,
                                                             std::string_view target, SourceLoc loc,
                                                             EvalCount eval_count) {
  std::vector<const lang::Expr*> values;
  for (const auto& item : pat.items) {
    if (item.key.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "assignment pattern mixes positional and keyed items", loc));
    }
    if (item.value == nullptr) {
      continue;
    }
    const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
    // The SDK anchors a pattern repetition at its count. A packed
    // replication inside its own braces is a single integral element.
    if (rep && rep->count && item.value->span.start_offset == rep->count->span.start_offset) {
      SVPP_ASSIGN_OR_RETURN(const int64_t count, eval_count(*rep->count));
      if (pat.items.size() != 1u || count <= 0 || rep->elements.empty() ||
          expected % rep->elements.size() != 0u ||
          expected / rep->elements.size() != static_cast<size_t>(count)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("assignment pattern replication must fill exactly {} {} entries", expected,
                        target),
            item.value->loc));
      }
      values.reserve(expected);
      for (int64_t i = 0; i < count; ++i) {
        for (const auto& elem : rep->elements) {
          values.push_back(elem.get());
        }
      }
    } else {
      values.push_back(item.value.get());
    }
  }
  if (values.size() != expected) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("assignment pattern for {} requires {} entries, found {}", target,
                                expected, values.size()),
                    loc));
  }
  return values;
}

}  // namespace svpp::frontend::detail
