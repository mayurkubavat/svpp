/**
 * @file lower_sva_internal.hpp
 * @brief Internal AST cloning and substitution helper shared between SVA sequence and property
 * lowering.
 */
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

/// Clones an SVA expression tree while substituting formal sequence/property arguments and
/// binding sequence-event automatic arguments when invoked from `LowerSequenceEvent`.
struct SvaExprClone {
  const LocalFrameBuilder* event_caller = nullptr;
  LocalFrameBuilder* event_frame = nullptr;
  const lang::Expr* automatic_arg = nullptr;

  lang::ExprPtr CloneAndSubstExpr(const lang::Expr& expr,
                                  const std::unordered_map<std::string, const lang::Expr*>& subst,
                                  uint32_t depth = 0);
};

/// Clones an SVA expression tree with formal-argument substitution using default options.
lang::ExprPtr CloneAndSubstExpr(const lang::Expr& expr,
                                const std::unordered_map<std::string, const lang::Expr*>& subst,
                                uint32_t depth = 0);

}  // namespace svpp::frontend::detail
