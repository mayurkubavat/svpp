#pragma once

#include <cstdint>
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

}  // namespace svpp::lang::detail
