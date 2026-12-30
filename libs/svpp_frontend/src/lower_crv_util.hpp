/**
 * @file lower_crv_util.hpp
 * @brief Shared internal CRV lowering helpers for dollar bounds, iterator checks, and field chains.
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lower_context.hpp"

namespace svpp::frontend::detail {

struct ResolvedCrvFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};

struct OuterArrayCapture {
  ir::HvlKind kind = ir::HvlKind::kNone;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  uint32_t fixed_size = 0;
  int64_t fixed_lo = 0;
  bool fixed_descending = false;
  std::string hint;
  std::optional<lang::Expr> stripped_expr;
};

[[nodiscard]] std::optional<ResolvedCrvFieldChain> ResolveCrvFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes);

[[nodiscard]] bool HasThisRootExpr(const lang::Expr& expr) noexcept;

[[nodiscard]] std::optional<std::string> FormatStdRandTargetKey(const lang::Expr& expr);

[[nodiscard]] bool MatchesStdRandTarget(
    const lang::Expr& expr, const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields);

[[nodiscard]] ir::ConstraintExprPtr NormalizeFixedArrayIdx(uint32_t fixed_size, int64_t fixed_lo,
                                                           bool fixed_desc,
                                                           ir::ConstraintExprPtr ie, SourceLoc loc);

[[nodiscard]] ir::ConstraintExprPtr MakeConstraintDollarBound(const ir::ConstraintExpr& target,
                                                              bool is_high, SourceLoc loc);

[[nodiscard]] bool ExprUsesIterVar(
    const lang::Expr& expr,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars) noexcept;

}  // namespace svpp::frontend::detail
