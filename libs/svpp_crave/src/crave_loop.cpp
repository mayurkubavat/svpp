// =============================================================================
// crave_loop.cpp — Overflow-Safe Constant Folding & `CLoopFoldExpr` Unrolling
// =============================================================================
//
// Architectural invariants:
//   * `TryEvalConstI64` checks signed overflow for add/sub/mul/neg/shift and
//     guards division/modulo against `divisor == 0` and `INT64_MIN / -1` using
//     pure ISO C++23 arithmetic (no compiler extensions), returning
//     `std::nullopt` on any overflow or undefined operation.
//   * `LowerLoopFoldExpr` unrolls runtime-bounded pure-function `for` loops
//     with exact `(iter_width, iter_signed)` wrap-around and `(cond_op,
//     cond_signed, cmp_width)` comparisons, rejecting `step == 0` and loops
//     exceeding `max_iters`, and restoring `iter_env`/`expr_env` via RAII.
// =============================================================================

/// @file crave_loop.cpp
/// @brief Overflow-safe CRV constant folding and runtime-bounded `CLoopFoldExpr` lowering.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Checked signed 64-bit addition returning `std::nullopt` on overflow.
[[nodiscard]] std::optional<int64_t> CheckedAddI64(int64_t a, int64_t b) noexcept {
  if ((b > 0 && a > std::numeric_limits<int64_t>::max() - b) ||
      (b < 0 && a < std::numeric_limits<int64_t>::min() - b)) {
    return std::nullopt;
  }
  return a + b;
}

/// @brief Checked signed 64-bit subtraction returning `std::nullopt` on overflow.
[[nodiscard]] std::optional<int64_t> CheckedSubI64(int64_t a, int64_t b) noexcept {
  if ((b < 0 && a > std::numeric_limits<int64_t>::max() + b) ||
      (b > 0 && a < std::numeric_limits<int64_t>::min() + b)) {
    return std::nullopt;
  }
  return a - b;
}

/// @brief Checked signed 64-bit multiplication returning `std::nullopt` on overflow.
[[nodiscard]] std::optional<int64_t> CheckedMulI64(int64_t a, int64_t b) noexcept {
  if (a == 0 || b == 0) {
    return int64_t{0};
  }
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  if (a == -1) {
    return (b == kMin) ? std::nullopt : std::optional<int64_t>(-b);
  }
  if (b == -1) {
    return (a == kMin) ? std::nullopt : std::optional<int64_t>(-a);
  }
  if (a > 0) {
    if (b > 0) {
      if (a > kMax / b) {
        return std::nullopt;
      }
    } else if (b < kMin / a) {
      return std::nullopt;
    }
  } else {
    if (b > 0) {
      if (a < kMin / b) {
        return std::nullopt;
      }
    } else if (a < kMax / b) {
      return std::nullopt;
    }
  }
  return a * b;
}

/// @brief Checked signed 64-bit left shift returning `std::nullopt` on negative/oversized/overflow.
[[nodiscard]] std::optional<int64_t> CheckedShlI64(int64_t a, int64_t shift) noexcept {
  if (shift < 0 || shift >= 64) {
    return std::nullopt;
  }
  if (a == 0 || shift == 0) {
    return a;
  }
  if (shift == 63) {
    return (a == -1) ? std::optional<int64_t>(std::numeric_limits<int64_t>::min()) : std::nullopt;
  }
  return CheckedMulI64(a, static_cast<int64_t>(uint64_t{1} << static_cast<unsigned>(shift)));
}

/// @brief Wraps raw 64-bit bits to `(w, is_signed)` with exact two's-complement sign extension.
[[nodiscard]] int64_t WrapBitsI64(uint64_t raw, uint32_t w, bool is_signed) noexcept {
  const uint32_t eff_w = std::clamp(w, 1u, 64u);
  uint64_t masked = raw & MaskForWidth(eff_w);
  if (is_signed && eff_w < 64u && (masked & (uint64_t{1} << (eff_w - 1u))) != 0u) {
    masked |= ~MaskForWidth(eff_w);
  }
  return static_cast<int64_t>(masked);
}

/// @brief Infers bit width (clamped to `[1, 64]`) of a constant-foldable `ConstraintExpr`.
[[nodiscard]] uint32_t InferConstWidth(
    const ir::ConstraintExpr& expr,
    const std::unordered_map<std::string, Logic4>& state_values) noexcept {
  return std::visit(
      [&](const auto& node) -> uint32_t {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return std::clamp(node.value.Width(), 1u, 64u);
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto it = state_values.find(node.name); it != state_values.end()) {
            return std::clamp(it->second.Width(), 1u, 64u);
          }
          return std::clamp(node.width, 1u, 64u);
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          return 32u;
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return (node.msb >= node.lsb) ? std::clamp(node.msb - node.lsb + 1u, 1u, 64u) : 1u;
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return node.target_width > 0u
                     ? std::clamp(node.target_width, 1u, 64u)
                     : (node.operand ? InferConstWidth(*node.operand, state_values) : 32u);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          return (node.op <= ir::CUnaryOp::kBitNot && node.operand)
                     ? InferConstWidth(*node.operand, state_values)
                     : 1u;
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.op >= ir::CBinaryOp::kLogAnd && node.op <= ir::CBinaryOp::kGe) {
            return 1u;
          }
          if (node.op >= ir::CBinaryOp::kShl) {
            return node.lhs ? InferConstWidth(*node.lhs, state_values) : 32u;
          }
          return std::max(node.lhs ? InferConstWidth(*node.lhs, state_values) : 1u,
                          node.rhs ? InferConstWidth(*node.rhs, state_values) : 1u);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return std::max(node.then_expr ? InferConstWidth(*node.then_expr, state_values) : 1u,
                          node.else_expr ? InferConstWidth(*node.else_expr, state_values) : 1u);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (node.kind == ir::CSysFunc::kSigned || node.kind == ir::CSysFunc::kUnsigned) {
            return node.arg ? InferConstWidth(*node.arg, state_values) : 32u;
          }
          return 32u;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          return std::clamp(node.result_width, 1u, 64u);
        } else {
          return 32u;
        }
      },
      expr.node);
}

/// @brief Infers signedness of a constant-foldable `ConstraintExpr`.
[[nodiscard]] bool InferConstSigned(
    const ir::ConstraintExpr& expr,
    const std::unordered_map<std::string, Logic4>& state_values) noexcept {
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return node.value.IsSigned();
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto it = state_values.find(node.name); it != state_values.end()) {
            return it->second.IsSigned();
          }
          return node.is_signed;
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return false;
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return node.target_signed.value_or(
              node.operand ? InferConstSigned(*node.operand, state_values) : false);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          return node.op <= ir::CUnaryOp::kBitNot && node.operand &&
                 InferConstSigned(*node.operand, state_values);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.op >= ir::CBinaryOp::kLogAnd && node.op <= ir::CBinaryOp::kGe) {
            return false;
          }
          if (node.op >= ir::CBinaryOp::kShl) {
            return node.lhs && InferConstSigned(*node.lhs, state_values);
          }
          return node.lhs && node.rhs && InferConstSigned(*node.lhs, state_values) &&
                 InferConstSigned(*node.rhs, state_values);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return node.then_expr && node.else_expr &&
                 InferConstSigned(*node.then_expr, state_values) &&
                 InferConstSigned(*node.else_expr, state_values);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          return node.kind == ir::CSysFunc::kSigned || node.kind == ir::CSysFunc::kClog2 ||
                 node.kind == ir::CSysFunc::kCountOnes;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          return node.result_signed;
        } else {
          return false;
        }
      },
      expr.node);
}

/// @brief Evaluates a canonical loop termination comparison under `(cond_op, cond_signed, cmp_w)`.
/// In unsigned mode (`!cond_signed`), zero-extends `cur` from `iter_w` and `lim` from `lim_w`
/// before masking to `cmp_w` per IEEE 1800-2023 §11.8.2.
[[nodiscard]] bool EvalLoopCond(int64_t cur, uint32_t iter_w, int64_t lim, uint32_t lim_w,
                                ir::CBinaryOp op, bool cond_signed, uint32_t cmp_w) noexcept {
  const uint32_t cw = std::clamp(cmp_w, 1u, 64u);
  if (cond_signed) {
    const int64_t a = WrapBitsI64(static_cast<uint64_t>(cur), cw, true);
    const int64_t b = WrapBitsI64(static_cast<uint64_t>(lim), cw, true);
    switch (op) {
      case ir::CBinaryOp::kLt:
        return a < b;
      case ir::CBinaryOp::kLe:
        return a <= b;
      case ir::CBinaryOp::kGt:
        return a > b;
      case ir::CBinaryOp::kGe:
        return a >= b;
      case ir::CBinaryOp::kNeq:
        return a != b;
      default:
        return false;
    }
  }
  const uint64_t mask = MaskForWidth(cw);
  const uint64_t a =
      (static_cast<uint64_t>(cur) & MaskForWidth(std::clamp(iter_w, 1u, 64u))) & mask;
  const uint64_t b = (static_cast<uint64_t>(lim) & MaskForWidth(std::clamp(lim_w, 1u, 64u))) & mask;
  switch (op) {
    case ir::CBinaryOp::kLt:
      return a < b;
    case ir::CBinaryOp::kLe:
      return a <= b;
    case ir::CBinaryOp::kGt:
      return a > b;
    case ir::CBinaryOp::kGe:
      return a >= b;
    case ir::CBinaryOp::kNeq:
      return a != b;
    default:
      return false;
  }
}

}  // namespace

std::optional<int64_t> TryEvalConstI64(
    const ir::ConstraintExpr& expr, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars) {
  return std::visit(
      [&](const auto& node) -> std::optional<int64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return static_cast<int64_t>(
              node.value.Resize(64, node.value.IsSigned()).ToU64().value_or(0));
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = iter_env.find(node.name); iit != iter_env.end()) {
            return WrapBitsI64(static_cast<uint64_t>(iit->second), node.width, node.is_signed);
          }
          if (active_vars != nullptr) {
            if (const auto vit = active_vars->find(node.name);
                vit != active_vars->end() && vit->second.is_rand) {
              return std::nullopt;
            }
          }
          if (const auto sit = state_values.find(node.name); sit != state_values.end()) {
            return static_cast<int64_t>(
                sit->second.Resize(64, sit->second.IsSigned()).ToU64().value_or(0));
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (const auto it = array_sizes.find(node.array_name); it != array_sizes.end()) {
            if (it->second > static_cast<size_t>(std::numeric_limits<int64_t>::max())) {
              return std::nullopt;
            }
            return static_cast<int64_t>(it->second);
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          if (!node.operand) {
            return std::nullopt;
          }
          const auto v =
              TryEvalConstI64(*node.operand, state_values, iter_env, array_sizes, active_vars);
          if (!v.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case ir::CUnaryOp::kPlus:
              return v;
            case ir::CUnaryOp::kMinus:
              if (*v == std::numeric_limits<int64_t>::min()) {
                return std::nullopt;
              }
              return -*v;
            case ir::CUnaryOp::kBitNot: {
              const uint32_t ow = InferConstWidth(*node.operand, state_values);
              const bool os = InferConstSigned(*node.operand, state_values);
              return WrapBitsI64(~static_cast<uint64_t>(*v), ow, os);
            }
            case ir::CUnaryOp::kLogNot:
            case ir::CUnaryOp::kRedNor:
              return (*v == 0) ? 1 : 0;
            case ir::CUnaryOp::kRedOr:
              return (*v != 0) ? 1 : 0;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (!node.lhs || !node.rhs) {
            return std::nullopt;
          }
          const auto lv =
              TryEvalConstI64(*node.lhs, state_values, iter_env, array_sizes, active_vars);
          const auto rv =
              TryEvalConstI64(*node.rhs, state_values, iter_env, array_sizes, active_vars);
          if (!lv.has_value() || !rv.has_value()) {
            return std::nullopt;
          }
          const uint64_t lu = static_cast<uint64_t>(*lv);
          const uint64_t ru = static_cast<uint64_t>(*rv);
          const uint32_t lw = InferConstWidth(*node.lhs, state_values);
          const uint32_t rw = InferConstWidth(*node.rhs, state_values);
          const uint32_t bin_w = std::max(lw, rw);
          const uint64_t lu_u = (lu & MaskForWidth(lw)) & MaskForWidth(bin_w);
          const uint64_t ru_u = (ru & MaskForWidth(rw)) & MaskForWidth(bin_w);
          const bool lhs_signed = InferConstSigned(*node.lhs, state_values);
          const bool both_signed = lhs_signed && InferConstSigned(*node.rhs, state_values);
          switch (node.op) {
            case ir::CBinaryOp::kAdd:
              return CheckedAddI64(*lv, *rv);
            case ir::CBinaryOp::kSub:
              return CheckedSubI64(*lv, *rv);
            case ir::CBinaryOp::kMul:
              return CheckedMulI64(*lv, *rv);
            case ir::CBinaryOp::kDiv:
            case ir::CBinaryOp::kMod: {
              if (both_signed) {
                if (*rv == 0 || (*lv == std::numeric_limits<int64_t>::min() && *rv == -1)) {
                  return std::nullopt;
                }
                return (node.op == ir::CBinaryOp::kDiv) ? (*lv / *rv) : (*lv % *rv);
              }
              if (ru_u == 0u) {
                return std::nullopt;
              }
              const uint64_t q = (node.op == ir::CBinaryOp::kDiv) ? (lu_u / ru_u) : (lu_u % ru_u);
              return static_cast<int64_t>(q & MaskForWidth(bin_w));
            }
            case ir::CBinaryOp::kBitAnd:
              return WrapBitsI64(both_signed ? (lu & ru) : (lu_u & ru_u), bin_w, both_signed);
            case ir::CBinaryOp::kBitOr:
              return WrapBitsI64(both_signed ? (lu | ru) : (lu_u | ru_u), bin_w, both_signed);
            case ir::CBinaryOp::kBitXor:
              return WrapBitsI64(both_signed ? (lu ^ ru) : (lu_u ^ ru_u), bin_w, both_signed);
            case ir::CBinaryOp::kBitXnor:
              return WrapBitsI64(both_signed ? ~(lu ^ ru) : ~(lu_u ^ ru_u), bin_w, both_signed);
            case ir::CBinaryOp::kLogAnd:
              return (*lv != 0 && *rv != 0) ? 1 : 0;
            case ir::CBinaryOp::kLogOr:
              return (*lv != 0 || *rv != 0) ? 1 : 0;
            case ir::CBinaryOp::kImplies:
              return (*lv == 0 || *rv != 0) ? 1 : 0;
            case ir::CBinaryOp::kIff:
              return ((*lv != 0) == (*rv != 0)) ? 1 : 0;
            case ir::CBinaryOp::kEq:
              return (both_signed ? (*lv == *rv) : (lu_u == ru_u)) ? 1 : 0;
            case ir::CBinaryOp::kNeq:
              return (both_signed ? (*lv != *rv) : (lu_u != ru_u)) ? 1 : 0;
            case ir::CBinaryOp::kLt:
              return (both_signed ? (*lv < *rv) : (lu_u < ru_u)) ? 1 : 0;
            case ir::CBinaryOp::kLe:
              return (both_signed ? (*lv <= *rv) : (lu_u <= ru_u)) ? 1 : 0;
            case ir::CBinaryOp::kGt:
              return (both_signed ? (*lv > *rv) : (lu_u > ru_u)) ? 1 : 0;
            case ir::CBinaryOp::kGe:
              return (both_signed ? (*lv >= *rv) : (lu_u >= ru_u)) ? 1 : 0;
            case ir::CBinaryOp::kShl:
            case ir::CBinaryOp::kAShl:
              return CheckedShlI64(*lv, *rv);
            case ir::CBinaryOp::kShr: {
              if (*rv < 0) {
                return std::nullopt;
              }
              if (*rv >= 64) {
                return 0;
              }
              return static_cast<int64_t>((lu & MaskForWidth(lw)) >> static_cast<unsigned>(*rv));
            }
            case ir::CBinaryOp::kAShr: {
              if (*rv < 0) {
                return std::nullopt;
              }
              if (!lhs_signed) {
                if (*rv >= 64) {
                  return 0;
                }
                return static_cast<int64_t>((lu & MaskForWidth(lw)) >> static_cast<unsigned>(*rv));
              }
              const int64_t ls = WrapBitsI64(lu, lw, true);
              if (*rv >= 64) {
                return (ls < 0) ? -1 : 0;
              }
              const auto s = static_cast<unsigned>(*rv);
              if (s == 0u) {
                return ls;
              }
              const uint64_t shifted = static_cast<uint64_t>(ls) >> s;
              if (ls < 0) {
                return static_cast<int64_t>(shifted | (~uint64_t{0} << (64u - s)));
              }
              return static_cast<int64_t>(shifted);
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          if (!node.cond || !node.then_expr || !node.else_expr) {
            return std::nullopt;
          }
          const auto cv =
              TryEvalConstI64(*node.cond, state_values, iter_env, array_sizes, active_vars);
          if (!cv.has_value()) {
            return std::nullopt;
          }
          return TryEvalConstI64(*cv != 0 ? *node.then_expr : *node.else_expr, state_values,
                                 iter_env, array_sizes, active_vars);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          if (!node.base || node.msb < node.lsb || node.msb >= 64u) {
            return std::nullopt;
          }
          const uint32_t sw = node.msb - node.lsb + 1u;
          const auto bv =
              TryEvalConstI64(*node.base, state_values, iter_env, array_sizes, active_vars);
          if (!bv.has_value()) {
            return std::nullopt;
          }
          return static_cast<int64_t>((static_cast<uint64_t>(*bv) >> node.lsb) & MaskForWidth(sw));
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          if (!node.operand) {
            return std::nullopt;
          }
          const auto ov =
              TryEvalConstI64(*node.operand, state_values, iter_env, array_sizes, active_vars);
          if (!ov.has_value()) {
            return std::nullopt;
          }
          const uint32_t w = (node.target_width > 0u)
                                 ? std::clamp(node.target_width, 1u, 64u)
                                 : InferConstWidth(*node.operand, state_values);
          const bool sgn =
              node.target_signed.value_or(InferConstSigned(*node.operand, state_values));
          return WrapBitsI64(static_cast<uint64_t>(*ov), w, sgn);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (!node.arg) {
            return std::nullopt;
          }
          const auto av =
              TryEvalConstI64(*node.arg, state_values, iter_env, array_sizes, active_vars);
          if (!av.has_value()) {
            return std::nullopt;
          }
          if (node.kind == ir::CSysFunc::kClog2) {
            const uint32_t aw = InferConstWidth(*node.arg, state_values);
            const uint64_t u = static_cast<uint64_t>(*av) & MaskForWidth(aw);
            if (u <= 1u) {
              return int64_t{0};
            }
            uint64_t x = u - 1u;
            int64_t bits = 0;
            while (x > 0u) {
              x >>= 1u;
              ++bits;
            }
            return bits;
          }
          if (node.kind == ir::CSysFunc::kUnsigned) {
            const uint32_t w = InferConstWidth(*node.arg, state_values);
            return WrapBitsI64(static_cast<uint64_t>(*av), w, false);
          }
          if (node.kind == ir::CSysFunc::kSigned) {
            const uint32_t w = InferConstWidth(*node.arg, state_values);
            return WrapBitsI64(static_cast<uint64_t>(*av), w, true);
          }
          return std::nullopt;
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

bool InferConstraintExprSigned(
    const ir::ConstraintExpr& expr,
    const std::unordered_map<std::string, Logic4>& state_values) noexcept {
  return InferConstSigned(expr, state_values);
}

std::optional<uint64_t> TryEvalConstU64(
    const ir::ConstraintExpr& expr, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars) {
  auto logic_to_u64 = [](const Logic4& lv) -> std::optional<uint64_t> {
    if (lv.HasUnknown()) {
      return std::nullopt;
    }
    if (lv.Width() > 64u) {
      for (uint32_t b = 64u; b < lv.Width(); ++b) {
        if (lv.Bit(b) == Bit4::kOne) {
          return std::nullopt;
        }
      }
      return lv.Resize(64u, false).ToU64();
    }
    // Zero-extend raw width bits (IEEE 1800-2023 §11.8.2 unsigned context extension).
    return lv.Resize(64u, false).ToU64();
  };
  auto eval = [&](const ir::ConstraintExpr& sub) {
    return TryEvalConstU64(sub, state_values, iter_env, array_sizes, active_vars);
  };
  return std::visit(
      [&](const auto& node) -> std::optional<uint64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return logic_to_u64(node.value);
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = iter_env.find(node.name); iit != iter_env.end()) {
            const uint32_t w = std::clamp(node.width, 1u, 64u);
            return static_cast<uint64_t>(iit->second) & MaskForWidth(w);
          }
          if (active_vars != nullptr) {
            if (const auto vit = active_vars->find(node.name);
                vit != active_vars->end() && vit->second.is_rand) {
              return std::nullopt;
            }
          }
          const auto sit = state_values.find(node.name);
          return (sit != state_values.end()) ? logic_to_u64(sit->second) : std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          const auto it = array_sizes.find(node.array_name);
          return (it != array_sizes.end())
                     ? std::optional<uint64_t>(static_cast<uint64_t>(it->second))
                     : std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          const auto v = node.operand ? eval(*node.operand) : std::nullopt;
          if (!v.has_value()) {
            return std::nullopt;
          }
          const uint64_t m = MaskForWidth(InferConstWidth(*node.operand, state_values));
          switch (node.op) {
            case ir::CUnaryOp::kPlus: return *v;
            case ir::CUnaryOp::kMinus: return (uint64_t{0} - *v) & m;
            case ir::CUnaryOp::kBitNot: return (~*v) & m;
            case ir::CUnaryOp::kLogNot:
            case ir::CUnaryOp::kRedNor: return (*v == 0u) ? 1u : 0u;
            case ir::CUnaryOp::kRedOr: return (*v != 0u) ? 1u : 0u;
            case ir::CUnaryOp::kRedAnd: return ((*v & m) == m) ? 1u : 0u;
            case ir::CUnaryOp::kRedNand: return ((*v & m) != m) ? 1u : 0u;
            case ir::CUnaryOp::kRedXor: return static_cast<uint64_t>(std::popcount(*v & m) & 1);
            case ir::CUnaryOp::kRedXnor:
              return static_cast<uint64_t>((std::popcount(*v & m) & 1) ^ 1);
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.op >= ir::CBinaryOp::kEq && node.op <= ir::CBinaryOp::kGe && node.lhs &&
              node.rhs && InferConstSigned(*node.lhs, state_values) &&
              InferConstSigned(*node.rhs, state_values)) {
            const auto ls =
                TryEvalConstI64(*node.lhs, state_values, iter_env, array_sizes, active_vars);
            const auto rs =
                TryEvalConstI64(*node.rhs, state_values, iter_env, array_sizes, active_vars);
            if (!ls.has_value() || !rs.has_value()) {
              return std::nullopt;
            }
            const bool cmp = (node.op == ir::CBinaryOp::kEq)    ? (*ls == *rs)
                             : (node.op == ir::CBinaryOp::kNeq) ? (*ls != *rs)
                             : (node.op == ir::CBinaryOp::kLt)  ? (*ls < *rs)
                             : (node.op == ir::CBinaryOp::kLe)  ? (*ls <= *rs)
                             : (node.op == ir::CBinaryOp::kGt)  ? (*ls > *rs)
                                                                : (*ls >= *rs);
            return cmp ? uint64_t{1} : uint64_t{0};
          }
          const auto lv = node.lhs ? eval(*node.lhs) : std::nullopt;
          const auto rv = node.rhs ? eval(*node.rhs) : std::nullopt;
          if (!lv.has_value() || !rv.has_value()) {
            return std::nullopt;
          }
          const uint32_t lw = InferConstWidth(*node.lhs, state_values);
          const uint32_t rw = InferConstWidth(*node.rhs, state_values);
          const uint64_t mask = MaskForWidth(std::max(lw, rw));
          const uint64_t a = *lv;
          const uint64_t b = *rv;
          switch (node.op) {
            case ir::CBinaryOp::kAdd:
              return (a > std::numeric_limits<uint64_t>::max() - b)
                         ? std::nullopt
                         : std::optional<uint64_t>(a + b);
            case ir::CBinaryOp::kSub:
              return (a < b) ? std::nullopt : std::optional<uint64_t>(a - b);
            case ir::CBinaryOp::kMul:
              return (a != 0u && b > std::numeric_limits<uint64_t>::max() / a)
                         ? std::nullopt
                         : std::optional<uint64_t>(a * b);
            case ir::CBinaryOp::kDiv:
              return (b == 0u) ? std::nullopt : std::optional<uint64_t>(a / b);
            case ir::CBinaryOp::kMod:
              return (b == 0u) ? std::nullopt : std::optional<uint64_t>(a % b);
            case ir::CBinaryOp::kBitAnd: return (a & b) & mask;
            case ir::CBinaryOp::kBitOr: return (a | b) & mask;
            case ir::CBinaryOp::kBitXor: return (a ^ b) & mask;
            case ir::CBinaryOp::kBitXnor: return (~(a ^ b)) & mask;
            case ir::CBinaryOp::kLogAnd: return (a != 0u && b != 0u) ? 1u : 0u;
            case ir::CBinaryOp::kLogOr: return (a != 0u || b != 0u) ? 1u : 0u;
            case ir::CBinaryOp::kImplies: return (a == 0u || b != 0u) ? 1u : 0u;
            case ir::CBinaryOp::kIff: return ((a != 0u) == (b != 0u)) ? 1u : 0u;
            case ir::CBinaryOp::kEq: return (a == b) ? 1u : 0u;
            case ir::CBinaryOp::kNeq: return (a != b) ? 1u : 0u;
            case ir::CBinaryOp::kLt: return (a < b) ? 1u : 0u;
            case ir::CBinaryOp::kLe: return (a <= b) ? 1u : 0u;
            case ir::CBinaryOp::kGt: return (a > b) ? 1u : 0u;
            case ir::CBinaryOp::kGe: return (a >= b) ? 1u : 0u;
            case ir::CBinaryOp::kShl:
            case ir::CBinaryOp::kAShl:
              if (b >= 64u || (b > 0u && (a >> (64u - static_cast<unsigned>(b))) != 0u)) {
                return std::nullopt;
              }
              return a << static_cast<unsigned>(b);
            case ir::CBinaryOp::kShr:
              return (b >= 64u) ? 0u : ((a & MaskForWidth(lw)) >> static_cast<unsigned>(b));
            case ir::CBinaryOp::kAShr: {
              if (!InferConstSigned(*node.lhs, state_values)) {
                return (b >= 64u) ? 0u : ((a & MaskForWidth(lw)) >> static_cast<unsigned>(b));
              }
              const int64_t ls = WrapBitsI64(a, lw, true);
              const uint64_t shifted = (b >= 64u)
                                           ? (ls < 0 ? ~uint64_t{0} : 0u)
                                           : static_cast<uint64_t>(ls >> static_cast<unsigned>(b));
              return shifted & MaskForWidth(lw);
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          const auto cv = (node.cond && node.then_expr && node.else_expr) ? eval(*node.cond)
                                                                          : std::nullopt;
          return cv.has_value() ? eval(*cv != 0u ? *node.then_expr : *node.else_expr)
                                : std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          if (!node.base || node.msb < node.lsb || node.msb >= 64u) {
            return std::nullopt;
          }
          const auto bv = eval(*node.base);
          return bv.has_value()
                     ? std::optional<uint64_t>((*bv >> node.lsb) &
                                               MaskForWidth(node.msb - node.lsb + 1u))
                     : std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          if (!node.operand) {
            return std::nullopt;
          }
          const uint32_t w = (node.target_width > 0u)
                                 ? std::clamp(node.target_width, 1u, 64u)
                                 : InferConstWidth(*node.operand, state_values);
          if (InferConstSigned(*node.operand, state_values)) {
            const auto sv =
                TryEvalConstI64(*node.operand, state_values, iter_env, array_sizes, active_vars);
            return sv.has_value()
                       ? std::optional<uint64_t>(static_cast<uint64_t>(*sv) & MaskForWidth(w))
                       : std::nullopt;
          }
          const auto ov = eval(*node.operand);
          return ov.has_value() ? std::optional<uint64_t>(*ov & MaskForWidth(w)) : std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          const auto av = node.arg ? eval(*node.arg) : std::nullopt;
          if (!av.has_value()) {
            return std::nullopt;
          }
          const uint64_t u = *av & MaskForWidth(InferConstWidth(*node.arg, state_values));
          if (node.kind == ir::CSysFunc::kClog2) {
            return (u <= 1u) ? uint64_t{0} : static_cast<uint64_t>(64 - std::countl_zero(u - 1u));
          }
          return (node.kind == ir::CSysFunc::kUnsigned) ? std::optional<uint64_t>(u) : std::nullopt;
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

Result<crave::NodePtr> LowerLoopFoldExpr(LowerContext& lc, const ir::CLoopFoldExpr& node,
                                         SourceLoc loc) {
  if (!node.init_expr || !node.limit_expr || !node.step_expr || !node.init_acc || !node.body_expr) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "malformed CLoopFoldExpr node", loc));
  }
  static const std::unordered_map<std::string, Logic4> kEmptyStateVals;
  const auto& fold_state = (lc.state_refs != nullptr) ? kEmptyStateVals : lc.req.state_values;

  const auto init_opt =
      TryEvalConstI64(*node.init_expr, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
  const auto limit_opt =
      TryEvalConstI64(*node.limit_expr, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
  const auto step_opt =
      TryEvalConstI64(*node.step_expr, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
  if (!init_opt.has_value() || !limit_opt.has_value() || !step_opt.has_value()) {
    if (lc.state_refs != nullptr) {
      lc.state_refs->unsupported = true;
      return crave::NodePtr(
          new crave::Constant(0u, std::max<uint32_t>(1u, node.result_width), node.result_signed));
    }
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        "runtime-bounded CRV loop bounds and step must evaluate to state/array-size constants",
        loc));
  }
  if (*step_opt == 0) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime,
                                       "CRV loop step evaluated to 0 (non-terminating loop)", loc));
  }

  const uint32_t cap = std::max<uint32_t>(1u, node.max_iters);
  const uint32_t lim_w = InferConstWidth(*node.limit_expr, fold_state);
  std::vector<int64_t> iter_vals;
  int64_t cur = WrapBitsI64(static_cast<uint64_t>(*init_opt), node.iter_width, node.iter_signed);
  const int64_t lim = *limit_opt;
  const uint64_t step_u = static_cast<uint64_t>(*step_opt);
  while (EvalLoopCond(cur, node.iter_width, lim, lim_w, node.cond_op, node.cond_signed,
                      node.cmp_width)) {
    if (iter_vals.size() >= cap) {
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime,
                      fmt::format("CRV loop exceeded maximum iteration limit ({})", cap), loc));
    }
    iter_vals.push_back(cur);
    cur = WrapBitsI64(static_cast<uint64_t>(cur) + step_u, node.iter_width, node.iter_signed);
  }

  SVPP_ASSIGN_OR_RETURN(crave::NodePtr acc, LowerConstraintExpr(lc, *node.init_acc));
  if (iter_vals.empty()) {
    return acc;
  }

  struct ScopedFoldEnvGuard {
    LowerContext& ctx;
    std::string iter_var;
    std::optional<int64_t> prev_iter;
    std::string acc_var;
    std::optional<crave::NodePtr> prev_acc;

    ScopedFoldEnvGuard(LowerContext& c, std::string iv, std::string av)
        : ctx(c), iter_var(std::move(iv)), acc_var(std::move(av)) {
      if (const auto it = ctx.iter_env.find(iter_var); it != ctx.iter_env.end()) {
        prev_iter = it->second;
      }
      if (const auto it = ctx.expr_env.find(acc_var); it != ctx.expr_env.end()) {
        prev_acc = it->second;
      }
    }
    ~ScopedFoldEnvGuard() {
      if (prev_iter.has_value()) {
        ctx.iter_env[iter_var] = *prev_iter;
      } else {
        ctx.iter_env.erase(iter_var);
      }
      if (prev_acc.has_value()) {
        ctx.expr_env[acc_var] = std::move(*prev_acc);
      } else {
        ctx.expr_env.erase(acc_var);
      }
    }
  } env_guard(lc, node.iter_var, node.acc_var);

  const size_t n_iters = iter_vals.size();
  for (size_t idx = 0u; idx < n_iters; ++idx) {
    const int64_t k = node.reverse_fold ? iter_vals[n_iters - 1u - idx] : iter_vals[idx];
    lc.iter_env[node.iter_var] = k;
    lc.expr_env[node.acc_var] = acc;
    SVPP_ASSIGN_OR_RETURN(acc, LowerConstraintExpr(lc, *node.body_expr));
  }
  return acc;
}

}  // namespace svpp::crave_adapter::detail
