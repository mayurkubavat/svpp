#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

#include "svpp/lang/elab.hpp"

namespace svpp::lang::detail {

struct ElabScopeEnv {
  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  std::unordered_map<std::string, ResolvedType> param_types;
  std::unordered_map<std::string, ResolvedType> typedefs;
  std::unordered_map<std::string, Logic4> enums;
  std::unordered_map<std::string, const SubprogramDecl*> functions;
};

[[nodiscard]] Result<ConstValue> EvalElabConst(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

[[nodiscard]] Result<int64_t> EvalElabConstI64(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Evaluates IEEE 1800-2023 §13.4.3 constant function calls during elaboration.
[[nodiscard]] Result<ConstValue> EvalElabConstFuncCall(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    uint32_t depth = 0);

/// Evaluates constant assignment patterns (`'{...}`) against an optional resolved type.
[[nodiscard]] Result<ConstValue> EvalElabAssignPattern(
    const AssignPatternExpr& pat, const ResolvedType* target_type, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc);

/// Evaluates an unpacked array `parameter`/`localparam` initializer into element constants.
[[nodiscard]] Result<std::vector<ConstValue>> EvalElabArrayParam(
    const ParamDecl& p, const ResolvedType& elem_rt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Evaluates complex constant expressions (concat, replicate, index, slice, assign pattern).
[[nodiscard]] Result<ConstValue> EvalElabComplexExpr(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Evaluates and binds a `ParamDecl` (scalar, packed struct/array pattern, or unpacked array).
[[nodiscard]] Status BindParamDeclElab(
    const ParamDecl& p, ElabScopeEnv& env, GenerateContext* gen_ctx,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::function<Result<ResolvedType>(const DataType&)>& resolve_type);

/// Resolves packed struct, packed union, and tagged union bit layouts (§7.2.1, §7.3).
[[nodiscard]] Result<ResolvedType> ResolveStructOrUnionElab(
    const DataType& dt, const std::function<Result<ResolvedType>(const DataType&)>& resolve_field);

/// Computes compile-time bit width for `$bits(type)` constant expressions (§20.6.2).
[[nodiscard]] Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

}  // namespace svpp::lang::detail
