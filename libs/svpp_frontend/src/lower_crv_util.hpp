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

[[nodiscard]] std::optional<ResolvedCrvFieldChain> ResolveCrvFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes);

[[nodiscard]] ir::ConstraintExprPtr MakeConstraintDollarBound(const ir::ConstraintExpr& target,
                                                              bool is_high, SourceLoc loc);

[[nodiscard]] bool ExprUsesIterVar(
    const lang::Expr& expr,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars) noexcept;

}  // namespace svpp::frontend::detail
