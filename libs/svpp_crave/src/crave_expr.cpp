// =============================================================================
// crave_expr.cpp — Expression Lowering, Constant Folding & Bitstring Decoding
// =============================================================================
//
// Architectural invariants:
//   * Single source of truth for CRAVE MSB-first bitstring decoding
//     (`DecodeBitsWithFallback`, `DecodeCraveBits`) and deterministic PRNG
//     `Logic4` draws (`DrawRandomLogic4`).
//   * `TryEvalConstI64` checks signed overflow for add/sub/mul/neg/shift and
//     guards division/modulo against `divisor == 0` and `INT64_MIN / -1` using
//     pure ISO C++23 arithmetic (no compiler extensions), returning
//     `std::nullopt` on any overflow or undefined operation.
//   * `MakeCraveConstant` preserves exact width and `v.IsSigned()` even for
//     wide (> 64-bit) values by assembling 63-bit non-negative chunks inside a
//     `SelfDeterminedExpr`, avoiding signed `bvsint` chunk corruption under
//     CRAVE's IEEE 1800 `FixWidthVisitor` rules.
//   * Signedness casts (`$signed` / `signed'(...)`) and widening casts bind a
//     definitional helper variable (`__cast_*`) so CRAVE's `ir_node_signed` and
//     `FixWidthVisitor` propagate exact IEEE 1800 signedness and width.
// =============================================================================

/// @file crave_expr.cpp
/// @brief CRAVE expression lowering, overflow-safe constant folding, and shared bitstring codecs.

#include <fmt/format.h>

#include <algorithm>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Shared MSB-first bitstring decoder parameterized by don't-care bit fallback policy.
template <typename FallbackBitFn>
Logic4 DecodeCraveBitsImpl(std::string_view bits, uint32_t width, bool is_signed,
                           FallbackBitFn&& fallback_bit) {
  Logic4 out = Logic4::Zero(width, is_signed);
  const size_t n = bits.size();
  const Bit4 sign_fill = (is_signed && bits[0] == '1') ? Bit4::kOne : Bit4::kZero;
  for (uint32_t b = 0; b < width; ++b) {
    if (b < n) {
      const char ch = bits[n - 1u - b];
      if (ch == '1') {
        out.SetBit(b, Bit4::kOne);
      } else if (ch == '0') {
        out.SetBit(b, Bit4::kZero);
      } else {
        out.SetBit(b, fallback_bit(b));
      }
    } else {
      out.SetBit(b, sign_fill);
    }
  }
  return out;
}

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
    } else {
      if (b < kMin / a) {
        return std::nullopt;
      }
    }
  } else {
    if (b > 0) {
      if (a < kMin / b) {
        return std::nullopt;
      }
    } else {
      if (a < kMax / b) {
        return std::nullopt;
      }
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

/// @brief Binds a fresh CRAVE helper variable of `(width, is_signed)` equal to `rhs`.
/// Emits a definitional `__cast_<tag>_<id>` hard constraint so CRAVE's `FixWidthVisitor`
/// propagates the exact target width and signedness without altering satisfiability.
[[nodiscard]] crave::NodePtr BindCastHelperVar(LowerContext& lc, const crave::NodePtr& rhs,
                                               uint32_t width, bool is_signed,
                                               std::string_view tag) {
  const int tmp_id = lc.AllocLocalVarId();
  crave::NodePtr var = lc.ctx.new_var(static_cast<unsigned>(tmp_id), width, is_signed);
  crave::NodePtr eq(new crave::EqualOpr(var, new crave::SelfDeterminedExpr(rhs)));
  crave::FixWidthVisitor fwv;
  crave::NodePtr fixed(fwv.fixWidth(*eq));
  const int cid = lc.AllocLocalConstraintId();
  lc.cm.makeConstraint(fmt::format("__cast_{}_{}", tag, tmp_id), cid, fixed, &lc.ctx,
                       /*is_soft=*/false, /*is_cover=*/false);
  return var;
}

/// @brief Reinterprets `op` as a signed CRAVE IR expression (IEEE 1800 `$signed` / `signed'()`).
/// For 1-bit operands, promotes to a 2-bit signed `{0, -1}` representation because CRAVE treats
/// 1-bit `sign=true` terminals as unsigned booleans (`Terminal::isBool()`).
[[nodiscard]] crave::NodePtr CastNodeSigned(LowerContext& lc, crave::NodePtr op) {
  if (crave::expr_signed_ir_node(*op, true)) {
    return op;
  }
  const unsigned w = std::max(1u, crave::expr_width_ir_node(*op, true));
  if (w == 1u) {
    crave::NodePtr cond =
        crave::is_boolean_ir_node(*op)
            ? op
            : crave::NodePtr(new crave::NotEqualOpr(op, new crave::Constant(0u, 1u, false)));
    return {new crave::IfThenElse(cond, new crave::Constant(~uint64_t{0}, 2u, true),
                                  new crave::Constant(0u, 2u, true))};
  }
  if (w <= 64u) {
    if (const auto* c = dynamic_cast<const crave::Constant*>(op.get()); c != nullptr) {
      return {new crave::Constant(c->value() & MaskForWidth(w), w, true)};
    }
  }
  return BindCastHelperVar(lc, op, w, /*is_signed=*/true, "signed");
}

/// @brief Builds an unsigned all-ones CRAVE constant node of arbitrary width `w >= 1`.
[[nodiscard]] crave::NodePtr MakeAllOnesConstant(uint32_t width) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  if (w <= 64u) {
    return {new crave::Constant(MaskForWidth(w), w, false)};
  }
  // `~bvuint(0, w)` yields exact w-bit all-ones in O(1) IR nodes for widths > 64.
  return {new crave::ComplementOpr(new crave::Constant(0u, w, false))};
}

}  // namespace

Logic4 DrawRandomLogic4(uint32_t width, bool is_signed, std::mt19937& rng) {
  Logic4 out = Logic4::Zero(width, is_signed);
  uint32_t word = 0u;
  for (uint32_t b = 0; b < width; ++b) {
    if ((b & 31u) == 0u) {
      word = rng();
    }
    out.SetBit(b, (((word >> (b & 31u)) & 1u) != 0u) ? Bit4::kOne : Bit4::kZero);
  }
  return out;
}

Logic4 DecodeBitsWithFallback(std::string_view bits, uint32_t width, bool is_signed,
                              const Logic4& fallback) {
  if (bits.empty()) {
    return fallback;
  }
  return DecodeCraveBitsImpl(bits, width, is_signed,
                             [&fallback](uint32_t b) { return fallback.Bit(b); });
}

Logic4 DecodeCraveBits(std::string_view bits, uint32_t width, bool is_signed, std::mt19937& rng) {
  if (bits.empty()) {
    return Logic4::Zero(width, is_signed);
  }
  return DecodeCraveBitsImpl(bits, width, is_signed, [&rng](uint32_t) {
    return ((rng() & 1u) != 0u) ? Bit4::kOne : Bit4::kZero;
  });
}

crave::NodePtr MakeCraveConstant(const Logic4& v) {
  const uint32_t w = std::max<uint32_t>(1u, v.Width());
  const bool is_signed = v.IsSigned();
  if (w <= 64u) {
    const uint64_t raw = v.ToU64().value_or(0);
    return {new crave::Constant(raw, w, is_signed)};
  }
  // Wide constant (> 64 bits): assemble from 63-bit non-negative chunks into a w-bit accumulator
  // so `bvsint` never sign-extends an individual chunk while preserving `w` and `is_signed`.
  crave::NodePtr acc(new crave::Constant(0u, w, is_signed));
  for (uint32_t offset = 0; offset < w; offset += 63u) {
    const uint32_t chunk_w = std::min<uint32_t>(63u, w - offset);
    uint64_t chunk_val = 0;
    for (uint32_t b = 0; b < chunk_w; ++b) {
      if (v.Bit(offset + b) == Bit4::kOne) {
        chunk_val |= (uint64_t{1} << b);
      }
    }
    if (chunk_val == 0u) {
      continue;
    }
    // Width 64 with bit 63 == 0 guarantees `bvsint(chunk_val, w)` zero-extends even when signed.
    crave::NodePtr chunk(new crave::Constant(chunk_val, 64u, is_signed));
    if (offset > 0u) {
      chunk =
          crave::NodePtr(new crave::ShiftLeftOpr(chunk, new crave::Constant(offset, 32u, false)));
    }
    acc = crave::NodePtr(new crave::OrOpr(acc, chunk));
  }
  return {new crave::SelfDeterminedExpr(acc)};
}

uint64_t MaskForWidth(uint32_t w) noexcept {
  if (w == 0u) {
    return 0u;
  }
  if (w >= 64u) {
    return ~uint64_t{0};
  }
  return (uint64_t{1} << w) - 1u;
}

std::string ArrayElemKey(std::string_view arr_name, size_t idx) {
  return fmt::format("{}__elem_{}", arr_name, idx);
}

std::optional<int64_t> TryEvalConstI64(const ir::ConstraintExpr& expr,
                                       const std::unordered_map<std::string, Logic4>& state_values,
                                       const std::unordered_map<std::string, int64_t>& iter_env,
                                       const std::unordered_map<std::string, size_t>& array_sizes) {
  return std::visit(
      [&](const auto& node) -> std::optional<int64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return static_cast<int64_t>(
              node.value.Resize(64, node.value.IsSigned()).ToU64().value_or(0));
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = iter_env.find(node.name); iit != iter_env.end()) {
            return iit->second;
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
          const auto v = TryEvalConstI64(*node.operand, state_values, iter_env, array_sizes);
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
            case ir::CUnaryOp::kBitNot:
              return static_cast<int64_t>(~static_cast<uint64_t>(*v));
            case ir::CUnaryOp::kLogNot:
              return (*v == 0) ? 1 : 0;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (!node.lhs || !node.rhs) {
            return std::nullopt;
          }
          const auto lv = TryEvalConstI64(*node.lhs, state_values, iter_env, array_sizes);
          const auto rv = TryEvalConstI64(*node.rhs, state_values, iter_env, array_sizes);
          if (!lv.has_value() || !rv.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case ir::CBinaryOp::kAdd:
              return CheckedAddI64(*lv, *rv);
            case ir::CBinaryOp::kSub:
              return CheckedSubI64(*lv, *rv);
            case ir::CBinaryOp::kMul:
              return CheckedMulI64(*lv, *rv);
            case ir::CBinaryOp::kDiv:
              if (*rv == 0 || (*lv == std::numeric_limits<int64_t>::min() && *rv == -1)) {
                return std::nullopt;
              }
              return *lv / *rv;
            case ir::CBinaryOp::kMod:
              if (*rv == 0 || (*lv == std::numeric_limits<int64_t>::min() && *rv == -1)) {
                return std::nullopt;
              }
              return *lv % *rv;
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
              return static_cast<int64_t>(static_cast<uint64_t>(*lv) >> static_cast<unsigned>(*rv));
            }
            case ir::CBinaryOp::kAShr: {
              if (*rv < 0) {
                return std::nullopt;
              }
              if (*rv >= 64) {
                return (*lv < 0) ? -1 : 0;
              }
              const auto s = static_cast<unsigned>(*rv);
              if (s == 0u) {
                return lv;
              }
              const uint64_t shifted = static_cast<uint64_t>(*lv) >> s;
              if (*lv < 0) {
                return static_cast<int64_t>(shifted | (~uint64_t{0} << (64u - s)));
              }
              return static_cast<int64_t>(shifted);
            }
            default:
              return std::nullopt;
          }
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

Result<crave::NodePtr> LowerConstraintExpr(LowerContext& lc, const ir::ConstraintExpr& expr) {
  return std::visit(
      [&](const auto& node) -> Result<crave::NodePtr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return MakeCraveConstant(node.value);
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = lc.iter_env.find(node.name); iit != lc.iter_env.end()) {
            return crave::NodePtr(
                new crave::Constant(static_cast<uint64_t>(iit->second), 32u, true));
          }
          if (const auto vit = lc.vars.find(node.name); vit != lc.vars.end()) {
            return vit->second.node;
          }
          if (lc.state_refs != nullptr) {
            return lc.state_refs->GetOrCreate(lc.vcon, lc.ctx, node.name, node.width,
                                              node.is_signed);
          }
          if (const auto sit = lc.req.state_values.find(node.name);
              sit != lc.req.state_values.end()) {
            return MakeCraveConstant(sit->second.Resize(node.width, node.is_signed));
          }
          return crave::NodePtr(
              new crave::Constant(0u, std::max<uint32_t>(1u, node.width), node.is_signed));
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (lc.array_size_vars != nullptr) {
            if (const auto svit = lc.array_size_vars->find(node.array_name);
                svit != lc.array_size_vars->end()) {
              return svit->second.node;
            }
          }
          size_t sz = 0u;
          if (const auto asit = lc.array_sizes.find(node.array_name);
              asit != lc.array_sizes.end()) {
            sz = asit->second;
          } else {
            if (lc.state_refs != nullptr) {
              lc.state_refs->unsupported = true;
            }
            if (const auto avit = lc.req.array_values.find(node.array_name);
                avit != lc.req.array_values.end()) {
              sz = avit->second.size();
            }
          }
          return crave::NodePtr(new crave::Constant(static_cast<uint64_t>(sz), 32u, true));
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          const uint32_t ew = std::max<uint32_t>(1u, node.elem_width);
          const size_t sz =
              lc.array_sizes.contains(node.array_name) ? lc.array_sizes.at(node.array_name) : 0u;
          if (sz == 0u) {
            return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
          }
          auto lookup_elem = [&](size_t idx) -> crave::NodePtr {
            std::string ename = ArrayElemKey(node.array_name, idx);
            if (!node.field_suffix.empty()) {
              ename.push_back('.');
              ename.append(node.field_suffix);
            }
            if (const auto vit = lc.vars.find(ename); vit != lc.vars.end()) {
              return vit->second.node;
            }
            if (lc.state_refs != nullptr) {
              return lc.state_refs->GetOrCreate(lc.vcon, lc.ctx, ename, ew, node.elem_signed);
            }
            if (const auto sit = lc.req.state_values.find(ename);
                sit != lc.req.state_values.end()) {
              return MakeCraveConstant(sit->second.Resize(ew, node.elem_signed));
            }
            return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
          };
          static const std::unordered_map<std::string, Logic4> kEmptyStateVals;
          const auto& fold_state =
              (lc.state_refs != nullptr) ? kEmptyStateVals : lc.req.state_values;
          if (const auto cidx =
                  TryEvalConstI64(*node.index, fold_state, lc.iter_env, lc.array_sizes);
              cidx.has_value()) {
            if (*cidx >= 0 && static_cast<size_t>(*cidx) < sz) {
              return lookup_elem(static_cast<size_t>(*cidx));
            }
            return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
          }
          // Dynamic index into array: build ITE mux over `0..sz-1` with `0` OOB default
          // (matching constant OOB indexing above).
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr idx_node, LowerConstraintExpr(lc, *node.index));
          const bool idx_signed = crave::expr_signed_ir_node(*idx_node, true);
          crave::NodePtr acc(new crave::Constant(0u, ew, node.elem_signed));
          for (size_t k = sz; k > 0u; --k) {
            const size_t i = k - 1u;
            crave::NodePtr cond(new crave::EqualOpr(
                idx_node, new crave::Constant(static_cast<uint64_t>(i), 32u, idx_signed)));
            acc = crave::NodePtr(new crave::IfThenElse(cond, lookup_elem(i), acc));
          }
          return acc;
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          const size_t sz =
              lc.array_sizes.contains(node.array_name) ? lc.array_sizes.at(node.array_name) : 0u;
          const uint32_t ew = std::max<uint32_t>(1u, node.elem_width);
          if (sz == 0u) {
            return crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed));
          }
          std::vector<crave::NodePtr> terms;
          terms.reserve(sz);
          const auto saved_iter = lc.iter_env;
          for (size_t i = 0; i < sz; ++i) {
            if (node.with_expr != nullptr) {
              lc.iter_env[node.index_var] = static_cast<int64_t>(i);
              auto tres = LowerConstraintExpr(lc, *node.with_expr);
              if (!tres.has_value()) {
                lc.iter_env = saved_iter;
                return std::unexpected(std::move(tres).error());
              }
              terms.push_back(std::move(*tres));
            } else {
              const std::string ename = ArrayElemKey(node.array_name, i);
              if (const auto vit = lc.vars.find(ename); vit != lc.vars.end()) {
                terms.push_back(vit->second.node);
              } else {
                terms.push_back(crave::NodePtr(new crave::Constant(0u, ew, node.elem_signed)));
              }
            }
          }
          lc.iter_env = saved_iter;
          const bool is_bool = crave::is_boolean_ir_node(*terms[0]);
          crave::NodePtr acc;
          if (node.op == ir::CArrayReduceOp::kSum && is_bool) {
            for (const crave::NodePtr& t : terms) {
              crave::NodePtr elem(new crave::IfThenElse(t, new crave::Constant(1u, 32u, true),
                                                        new crave::Constant(0u, 32u, true)));
              acc = acc ? crave::NodePtr(new crave::PlusOpr(acc, elem)) : elem;
            }
          } else if (is_bool) {
            acc = terms[0];
            for (size_t i = 1u; i < terms.size(); ++i) {
              switch (node.op) {
                case ir::CArrayReduceOp::kProduct:
                case ir::CArrayReduceOp::kAnd:
                  acc = crave::NodePtr(new crave::LogicalAndOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kOr:
                  acc = crave::NodePtr(new crave::LogicalOrOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kXor:
                  acc = crave::NodePtr(new crave::NotEqualOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kSum:
                  break;
              }
            }
          } else {
            acc = terms[0];
            for (size_t i = 1u; i < terms.size(); ++i) {
              switch (node.op) {
                case ir::CArrayReduceOp::kSum:
                  acc = crave::NodePtr(new crave::PlusOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kProduct:
                  acc = crave::NodePtr(new crave::MultipliesOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kAnd:
                  acc = crave::NodePtr(new crave::AndOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kOr:
                  acc = crave::NodePtr(new crave::OrOpr(acc, terms[i]));
                  break;
                case ir::CArrayReduceOp::kXor:
                  acc = crave::NodePtr(new crave::XorOpr(acc, terms[i]));
                  break;
              }
            }
          }
          return (!is_bool || node.op == ir::CArrayReduceOp::kSum)
                     ? crave::NodePtr(new crave::SelfDeterminedExpr(acc))
                     : acc;
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr op, LowerConstraintExpr(lc, *node.operand));
          const unsigned ow = crave::expr_width_ir_node(*op, true);
          switch (node.op) {
            case ir::CUnaryOp::kPlus:
              return op;
            case ir::CUnaryOp::kMinus:
              return crave::NodePtr(new crave::NegOpr(op));
            case ir::CUnaryOp::kBitNot:
              return crave::NodePtr(new crave::ComplementOpr(op));
            case ir::CUnaryOp::kLogNot:
              return crave::NodePtr(new crave::NotOpr(op));
            case ir::CUnaryOp::kRedOr:
              return crave::NodePtr(
                  new crave::NotEqualOpr(op, new crave::Constant(0u, std::max(1u, ow), false)));
            case ir::CUnaryOp::kRedNor:
              return crave::NodePtr(
                  new crave::EqualOpr(op, new crave::Constant(0u, std::max(1u, ow), false)));
            case ir::CUnaryOp::kRedAnd:
              return crave::NodePtr(new crave::EqualOpr(op, MakeAllOnesConstant(ow)));
            case ir::CUnaryOp::kRedNand:
              return crave::NodePtr(new crave::NotEqualOpr(op, MakeAllOnesConstant(ow)));
            case ir::CUnaryOp::kRedXor: {
              crave::NodePtr cnt(new crave::CountOnesExpr(op));
              crave::NodePtr lsb(new crave::AndOpr(cnt, new crave::Constant(1u, 32u, false)));
              return crave::NodePtr(new crave::EqualOpr(lsb, new crave::Constant(1u, 32u, false)));
            }
            case ir::CUnaryOp::kRedXnor: {
              crave::NodePtr cnt(new crave::CountOnesExpr(op));
              crave::NodePtr lsb(new crave::AndOpr(cnt, new crave::Constant(1u, 32u, false)));
              return crave::NodePtr(new crave::EqualOpr(lsb, new crave::Constant(0u, 32u, false)));
            }
          }
          return op;
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr lhs, LowerConstraintExpr(lc, *node.lhs));
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr rhs, LowerConstraintExpr(lc, *node.rhs));
          switch (node.op) {
            case ir::CBinaryOp::kAdd:
              return crave::NodePtr(new crave::PlusOpr(lhs, rhs));
            case ir::CBinaryOp::kSub:
              return crave::NodePtr(new crave::MinusOpr(lhs, rhs));
            case ir::CBinaryOp::kMul:
              return crave::NodePtr(new crave::MultipliesOpr(lhs, rhs));
            case ir::CBinaryOp::kDiv:
              return crave::NodePtr(new crave::DevideOpr(lhs, rhs));
            case ir::CBinaryOp::kMod:
              return crave::NodePtr(new crave::ModuloOpr(lhs, rhs));
            case ir::CBinaryOp::kBitAnd:
              return crave::NodePtr(new crave::AndOpr(lhs, rhs));
            case ir::CBinaryOp::kBitOr:
              return crave::NodePtr(new crave::OrOpr(lhs, rhs));
            case ir::CBinaryOp::kBitXor:
              return crave::NodePtr(new crave::XorOpr(lhs, rhs));
            case ir::CBinaryOp::kBitXnor:
              return crave::NodePtr(new crave::ComplementOpr(new crave::XorOpr(lhs, rhs)));
            case ir::CBinaryOp::kLogAnd:
              return crave::NodePtr(new crave::LogicalAndOpr(lhs, rhs));
            case ir::CBinaryOp::kLogOr:
              return crave::NodePtr(new crave::LogicalOrOpr(lhs, rhs));
            case ir::CBinaryOp::kImplies:
              return crave::NodePtr(new crave::LogicalOrOpr(new crave::NotOpr(lhs), rhs));
            case ir::CBinaryOp::kIff:
              return crave::NodePtr(new crave::LogicalIffOpr(lhs, rhs));
            case ir::CBinaryOp::kEq:
              return crave::NodePtr(new crave::EqualOpr(lhs, rhs));
            case ir::CBinaryOp::kNeq:
              return crave::NodePtr(new crave::NotEqualOpr(lhs, rhs));
            case ir::CBinaryOp::kLt:
              return crave::NodePtr(new crave::LessOpr(lhs, rhs));
            case ir::CBinaryOp::kLe:
              return crave::NodePtr(new crave::LessEqualOpr(lhs, rhs));
            case ir::CBinaryOp::kGt:
              return crave::NodePtr(new crave::GreaterOpr(lhs, rhs));
            case ir::CBinaryOp::kGe:
              return crave::NodePtr(new crave::GreaterEqualOpr(lhs, rhs));
            case ir::CBinaryOp::kShl:
            case ir::CBinaryOp::kAShl:
              return crave::NodePtr(new crave::ShiftLeftOpr(lhs, rhs));
            case ir::CBinaryOp::kShr: {
              // Logical shift right is always zero-filling (unsigned LHS via Bitslice).
              const unsigned lw = crave::expr_width_ir_node(*lhs, true);
              if (crave::expr_signed_ir_node(*lhs, true) && lw > 0u) {
                lhs = crave::NodePtr(new crave::Bitslice(lhs, static_cast<int>(lw - 1u), 0));
              }
              return crave::NodePtr(new crave::ShiftRightOpr(lhs, rhs));
            }
            case ir::CBinaryOp::kAShr:
              return crave::NodePtr(new crave::ShiftRightOpr(lhs, rhs));
          }
          return lhs;
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr c, LowerConstraintExpr(lc, *node.cond));
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr t, LowerConstraintExpr(lc, *node.then_expr));
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr e, LowerConstraintExpr(lc, *node.else_expr));
          return crave::NodePtr(new crave::IfThenElse(c, t, e));
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr base, LowerConstraintExpr(lc, *node.base));
          return crave::NodePtr(
              new crave::Bitslice(base, static_cast<int>(node.msb), static_cast<int>(node.lsb)));
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr op, LowerConstraintExpr(lc, *node.operand));
          const bool orig_signed = crave::expr_signed_ir_node(*op, true);
          if (crave::is_boolean_ir_node(*op)) {
            op = crave::NodePtr(new crave::IfThenElse(op, new crave::Constant(1u, 1u, false),
                                                      new crave::Constant(0u, 1u, false)));
          }
          const unsigned ow = std::max(1u, crave::expr_width_ir_node(*op, true));
          const bool want_signed = node.target_signed.value_or(orig_signed);
          if (node.target_width > 0u) {
            if (node.target_width < ow) {
              op = crave::NodePtr(
                  new crave::Bitslice(op, static_cast<int>(node.target_width - 1u), 0));
            } else if (node.target_width > ow) {
              op = BindCastHelperVar(lc, op, node.target_width, want_signed, "width");
            }
          }
          if (want_signed) {
            op = CastNodeSigned(lc, std::move(op));
          } else if (crave::expr_signed_ir_node(*op, true)) {
            const unsigned cur_w = crave::expr_width_ir_node(*op, true);
            if (cur_w > 0u) {
              op = crave::NodePtr(new crave::Bitslice(op, static_cast<int>(cur_w - 1u), 0));
            }
          }
          return op;
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr arg, LowerConstraintExpr(lc, *node.arg));
          switch (node.kind) {
            case ir::CSysFunc::kOneHot:
              return crave::NodePtr(new crave::OneHotExpr(arg));
            case ir::CSysFunc::kOneHot0:
              return crave::NodePtr(new crave::OneHot0Expr(arg));
            case ir::CSysFunc::kCountOnes:
              return crave::NodePtr(new crave::CountOnesExpr(arg));
            case ir::CSysFunc::kClog2:
              return crave::NodePtr(new crave::Clog2Expr(arg));
            case ir::CSysFunc::kUnsigned: {
              if (crave::is_boolean_ir_node(*arg)) {
                return crave::NodePtr(new crave::IfThenElse(arg, new crave::Constant(1u, 1u, false),
                                                            new crave::Constant(0u, 1u, false)));
              }
              const unsigned aw = crave::expr_width_ir_node(*arg, true);
              return aw > 0u
                         ? crave::NodePtr(new crave::Bitslice(arg, static_cast<int>(aw - 1u), 0))
                         : arg;
            }
            case ir::CSysFunc::kSigned:
              return CastNodeSigned(lc, std::move(arg));
          }
          return arg;
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr val, LowerConstraintExpr(lc, *node.value));
          crave::NodePtr acc;
          for (const ir::CInsideRange& r : node.ranges) {
            if (r.high == nullptr) {
              if (const auto* vr = std::get_if<ir::CVarRefExpr>(&r.low->node); vr != nullptr) {
                if (lc.array_size_vars != nullptr) {
                  if (const auto svit = lc.array_size_vars->find(vr->name);
                      svit != lc.array_size_vars->end()) {
                    // Phase-1 abstraction of `val inside {dyn_arr}`: false iff size == 0,
                    // unconstrained boolean when size > 0 (sound under both polarities).
                    const int tmp_id = lc.AllocLocalVarId();
                    crave::NodePtr bvar = lc.ctx.new_var(static_cast<unsigned>(tmp_id), 1u, false);
                    crave::NodePtr bcond(
                        new crave::NotEqualOpr(bvar, new crave::Constant(0u, 1u, false)));
                    crave::NodePtr non_empty(new crave::GreaterOpr(
                        svit->second.node, new crave::Constant(0u, 32u, true)));
                    crave::NodePtr term(new crave::LogicalAndOpr(non_empty, bcond));
                    acc = acc ? crave::NodePtr(new crave::LogicalOrOpr(acc, term)) : term;
                    continue;
                  }
                }
                if (const auto aeit = lc.array_elem_names.find(vr->name);
                    aeit != lc.array_elem_names.end()) {
                  for (const std::string& ename : aeit->second) {
                    if (const auto vit = lc.vars.find(ename); vit != lc.vars.end()) {
                      crave::NodePtr term(new crave::EqualOpr(val, vit->second.node));
                      acc = acc ? crave::NodePtr(new crave::LogicalOrOpr(acc, term)) : term;
                    }
                  }
                  continue;
                }
                if (const auto avit = lc.req.array_values.find(vr->name);
                    avit != lc.req.array_values.end()) {
                  if (lc.state_refs != nullptr) {
                    lc.state_refs->unsupported = true;
                    return crave::NodePtr(new crave::Constant(false));
                  }
                  for (const Logic4& ev : avit->second) {
                    crave::NodePtr term(new crave::EqualOpr(val, MakeCraveConstant(ev)));
                    acc = acc ? crave::NodePtr(new crave::LogicalOrOpr(acc, term)) : term;
                  }
                  continue;
                }
              }
            }
            SVPP_ASSIGN_OR_RETURN(crave::NodePtr lo, LowerConstraintExpr(lc, *r.low));
            crave::NodePtr term;
            if (r.high == nullptr) {
              term = crave::NodePtr(new crave::EqualOpr(val, lo));
            } else {
              SVPP_ASSIGN_OR_RETURN(crave::NodePtr hi, LowerConstraintExpr(lc, *r.high));
              if (r.is_tol_plus_minus) {
                term = crave::NodePtr(new crave::TolPlusMinusExpr(val, lo, hi));
              } else if (r.is_tol_plus_pct) {
                term = crave::NodePtr(new crave::TolPlusPctExpr(val, lo, hi));
              } else {
                term = crave::NodePtr(new crave::RangeExpr(val, lo, hi));
              }
            }
            acc = acc ? crave::NodePtr(new crave::LogicalOrOpr(acc, term)) : term;
          }
          if (!acc) {
            return crave::NodePtr(new crave::Constant(false));
          }
          return crave::NodePtr(new crave::SelfDeterminedExpr(acc));
        }
      },
      expr.node);
}

}  // namespace svpp::crave_adapter::detail
