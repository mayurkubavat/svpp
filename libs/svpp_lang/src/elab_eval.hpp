#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

#include "svpp/lang/elab.hpp"

namespace svpp::lang::detail {

struct ElabScopeEnv {
  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, ResolvedType> typedefs;
  std::unordered_map<std::string, Logic4> enums;
};

[[nodiscard]] Result<ConstValue> EvalElabConst(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

[[nodiscard]] Result<int64_t> EvalElabConstI64(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Resolves packed struct, packed union, and tagged union bit layouts (§7.2.1, §7.3).
[[nodiscard]] Result<ResolvedType> ResolveStructOrUnionElab(
    const DataType& dt, const std::function<Result<ResolvedType>(const DataType&)>& resolve_field);

/// Computes compile-time bit width for `$bits(type)` constant expressions (§20.6.2).
[[nodiscard]] Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

}  // namespace svpp::lang::detail
