#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>

#include "svpp/lang/elab.hpp"

namespace svpp::lang::detail {

struct ElabScopeEnv {
  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, ResolvedType> typedefs;
  std::unordered_map<std::string, Logic4> enums;
};

struct ConstTypeInfo {
  uint32_t width = 32;
  bool is_signed = true;
};

[[nodiscard]] bool IsUnsizedFillRaw(std::string_view raw, Bit4& out_bit) noexcept;
[[nodiscard]] Logic4 FillConstBits(uint32_t width, Bit4 bit, bool is_signed = false);
[[nodiscard]] Logic4 Bit1Const(Bit4 b);
[[nodiscard]] ConstTypeInfo InferConstType(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);
[[nodiscard]] Logic4 EvalConstUnaryLogic(UnaryOp op, const Logic4& v);
[[nodiscard]] Logic4 EvalConstBinaryLogic(BinaryOp op, const Logic4& a, const Logic4& b);

[[nodiscard]] Result<ConstValue> EvalElabConst(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    std::optional<uint32_t> ctx_width = std::nullopt,
    std::optional<bool> ctx_signed = std::nullopt);

/// Evaluates a `ParamDecl` initializer with IEEE §6.20.2 / §11.6 target type context.
[[nodiscard]] Result<ConstValue> EvalTypedParamElab(
    const ParamDecl& param, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::function<Result<ResolvedType>(const DataType&)>& resolve_type);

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
