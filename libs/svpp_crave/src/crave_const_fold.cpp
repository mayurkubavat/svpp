// =============================================================================
// crave_const_fold.cpp — Context-Width-Safe CRAVE Constant Folding
// =============================================================================
//
// Architectural invariants:
//   * Follows IEEE 1800-2023 §11.8.2 context-determined width and signedness
//     rules: only folds operations whose value is invariant under wider signed
//     or unsigned parent contexts (for example, non-negative signed operands
//     fitting in `w - 1` bits, and unsigned non-overflowing arithmetic).
//   * Bitwise negation (`~`) and `^~` are never folded because their extended
//     upper bits depend on enclosing context width.
// =============================================================================

/// @file crave_const_fold.cpp
/// @brief Context-width-safe constant folders for CRAVE IR constraint expressions.

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

[[nodiscard]] const crave::Constant* AsIntConst64(const crave::NodePtr& n) noexcept {
  if (!n) {
    return nullptr;
  }
  const auto* c = dynamic_cast<const crave::Constant*>(n.get());
  return (c != nullptr && !c->isBool() && c->bitsize() >= 1u && c->bitsize() <= 64u) ? c : nullptr;
}

[[nodiscard]] std::optional<bool> AsConstBoolTruth(const crave::NodePtr& n) noexcept {
  if (!n) {
    return std::nullopt;
  }
  const auto* c = dynamic_cast<const crave::Constant*>(n.get());
  if (c == nullptr || c->bitsize() > 64u) {
    return std::nullopt;
  }
  return c->isBool() ? (c->value() != 0u) : ((c->value() & MaskForWidth(c->bitsize())) != 0u);
}

[[nodiscard]] WideInt128 ConstSignedVal128(const crave::Constant& c) {
  const uint32_t w = c.bitsize();
  const uint64_t m = MaskForWidth(w);
  const uint64_t bits = c.value() & m;
  if (c.sign() && (bits & (uint64_t{1} << (w - 1u))) != 0u) {
    return static_cast<WideInt128>(static_cast<int64_t>(w >= 64u ? bits : (bits | ~m)));
  }
  return static_cast<WideInt128>(bits);
}

[[nodiscard]] bool FitsNonNegSigned(const WideInt128& v, uint32_t w) {
  if (w < 2u || w > 64u) {
    return false;
  }
  return v >= WideInt128{0} && v < (WideInt128{1} << (w - 1u));
}

[[nodiscard]] bool FitsUnsignedWidth(const WideUint128& v, uint32_t w) {
  return (w == 64u) ? (v <= static_cast<WideUint128>(~uint64_t{0}))
                    : (w >= 1u && w < 64u && v < (WideUint128{1} << w));
}

}  // namespace

crave::NodePtr TryFoldUnaryConst(ir::CUnaryOp op, const crave::NodePtr& operand) {
  if (op == ir::CUnaryOp::kLogNot) {
    const auto b = AsConstBoolTruth(operand);
    return b.has_value() ? crave::NodePtr(new crave::Constant(!*b)) : crave::NodePtr();
  }
  const crave::Constant* c = AsIntConst64(operand);
  if (c == nullptr) {
    return {};
  }
  const uint32_t w = c->bitsize();
  const uint64_t m = MaskForWidth(w);
  const uint64_t raw = c->value() & m;
  switch (op) {
    case ir::CUnaryOp::kPlus:
      return operand;
    case ir::CUnaryOp::kMinus:
      // IEEE 1800-2023 §11.8.2: only `-0` is invariant across wider unsigned/signed contexts.
      return (raw == 0u) ? crave::NodePtr(new crave::Constant(0u, w, c->sign())) : crave::NodePtr();
    case ir::CUnaryOp::kBitNot:
      // Context-width-sensitive (`~0` fills extended bits with 1s); always keep unfolded for Z3.
      return {};
    case ir::CUnaryOp::kRedOr:
      return {new crave::Constant(raw != 0u)};
    case ir::CUnaryOp::kRedNor:
      return {new crave::Constant(raw == 0u)};
    case ir::CUnaryOp::kRedAnd:
      return {new crave::Constant(raw == m)};
    case ir::CUnaryOp::kRedNand:
      return {new crave::Constant(raw != m)};
    case ir::CUnaryOp::kRedXor:
      return {new crave::Constant((std::popcount(raw) & 1) != 0)};
    case ir::CUnaryOp::kRedXnor:
      return {new crave::Constant((std::popcount(raw) & 1) == 0)};
    case ir::CUnaryOp::kLogNot:
      return {};
  }
  return {};
}

crave::NodePtr TryFoldBinaryConst(ir::CBinaryOp op, const crave::NodePtr& lhs,
                                  const crave::NodePtr& rhs) {
  if (op == ir::CBinaryOp::kLogAnd || op == ir::CBinaryOp::kLogOr ||
      op == ir::CBinaryOp::kImplies || op == ir::CBinaryOp::kIff) {
    const auto lb = AsConstBoolTruth(lhs);
    const auto rb = AsConstBoolTruth(rhs);
    if (lb.has_value() && rb.has_value()) {
      const bool res = (op == ir::CBinaryOp::kLogAnd)    ? (*lb && *rb)
                       : (op == ir::CBinaryOp::kLogOr)   ? (*lb || *rb)
                       : (op == ir::CBinaryOp::kImplies) ? (!*lb || *rb)
                                                         : (*lb == *rb);
      return {new crave::Constant(res)};
    }
    if (op == ir::CBinaryOp::kLogAnd) {
      if (lb.has_value()) {
        return !*lb ? crave::NodePtr(new crave::Constant(false))
                    : (crave::is_boolean_ir_node(*rhs) ? rhs : crave::NodePtr());
      }
      if (rb.has_value()) {
        return !*rb ? crave::NodePtr(new crave::Constant(false))
                    : (crave::is_boolean_ir_node(*lhs) ? lhs : crave::NodePtr());
      }
    } else if (op == ir::CBinaryOp::kLogOr) {
      if (lb.has_value()) {
        return *lb ? crave::NodePtr(new crave::Constant(true))
                   : (crave::is_boolean_ir_node(*rhs) ? rhs : crave::NodePtr());
      }
      if (rb.has_value()) {
        return *rb ? crave::NodePtr(new crave::Constant(true))
                   : (crave::is_boolean_ir_node(*lhs) ? lhs : crave::NodePtr());
      }
    } else if (op == ir::CBinaryOp::kImplies) {
      if (lb.has_value()) {
        return !*lb ? crave::NodePtr(new crave::Constant(true))
                    : (crave::is_boolean_ir_node(*rhs) ? rhs : crave::NodePtr());
      }
      if (rb.has_value() && *rb) {
        return {new crave::Constant(true)};
      }
    }
    return {};
  }
  const crave::Constant* lc_c = AsIntConst64(lhs);
  const crave::Constant* rc_c = AsIntConst64(rhs);
  if (lc_c == nullptr || rc_c == nullptr) {
    if ((op == ir::CBinaryOp::kEq || op == ir::CBinaryOp::kNeq) &&
        crave::is_boolean_ir_node(*lhs) && crave::is_boolean_ir_node(*rhs)) {
      if (const auto lb = AsConstBoolTruth(lhs), rb = AsConstBoolTruth(rhs);
          lb.has_value() && rb.has_value()) {
        return {new crave::Constant(op == ir::CBinaryOp::kEq ? (*lb == *rb) : (*lb != *rb))};
      }
    }
    return {};
  }
  const uint32_t lw = lc_c->bitsize();
  const uint32_t rw = rc_c->bitsize();
  const uint32_t w = std::max(lw, rw);
  const uint64_t m = MaskForWidth(w);
  const bool bs = lc_c->sign() && rc_c->sign();
  const uint64_t lu = lc_c->value() & MaskForWidth(lw);
  const uint64_t ru = rc_c->value() & MaskForWidth(rw);
  const WideInt128 ls = ConstSignedVal128(*lc_c);
  const WideInt128 rs = ConstSignedVal128(*rc_c);
  switch (op) {
    case ir::CBinaryOp::kEq:
      return {new crave::Constant(bs ? (ls == rs) : (lu == ru))};
    case ir::CBinaryOp::kNeq:
      return {new crave::Constant(bs ? (ls != rs) : (lu != ru))};
    case ir::CBinaryOp::kLt:
      return {new crave::Constant(bs ? (ls < rs) : (lu < ru))};
    case ir::CBinaryOp::kLe:
      return {new crave::Constant(bs ? (ls <= rs) : (lu <= ru))};
    case ir::CBinaryOp::kGt:
      return {new crave::Constant(bs ? (ls > rs) : (lu > ru))};
    case ir::CBinaryOp::kGe:
      return {new crave::Constant(bs ? (ls >= rs) : (lu >= ru))};
    case ir::CBinaryOp::kAdd:
    case ir::CBinaryOp::kSub:
    case ir::CBinaryOp::kMul:
      if (bs) {
        // IEEE 1800-2023 §11.8.2: only fold signed context-determined ops when all operands and
        // results are non-negative (fitting in `w-1` bits) so zero- and sign-extension agree.
        if (ls >= WideInt128{0} && rs >= WideInt128{0}) {
          const WideInt128 r = (op == ir::CBinaryOp::kAdd)   ? (ls + rs)
                               : (op == ir::CBinaryOp::kSub) ? (ls - rs)
                                                             : (ls * rs);
          if (FitsNonNegSigned(r, w)) {
            return {new crave::Constant(WideSignedToU64(r) & m, w, true)};
          }
        }
      } else if (op == ir::CBinaryOp::kSub) {
        if (lu >= ru) {
          return {new crave::Constant(lu - ru, w, false)};
        }
      } else {
        const WideUint128 r = (op == ir::CBinaryOp::kAdd) ? (WideUint128{lu} + WideUint128{ru})
                                                          : (WideUint128{lu} * WideUint128{ru});
        if (FitsUnsignedWidth(r, w)) {
          return {new crave::Constant(static_cast<uint64_t>(r), w, false)};
        }
      }
      return {};
    case ir::CBinaryOp::kDiv:
    case ir::CBinaryOp::kMod:
      if (bs) {
        if (ls >= WideInt128{0} && rs > WideInt128{0}) {
          const WideInt128 r = (op == ir::CBinaryOp::kDiv) ? (ls / rs) : (ls % rs);
          if (FitsNonNegSigned(r, w)) {
            return {new crave::Constant(WideSignedToU64(r) & m, w, true)};
          }
        }
      } else if (ru != 0u) {
        const uint64_t r = (op == ir::CBinaryOp::kDiv) ? (lu / ru) : (lu % ru);
        return {new crave::Constant(r & m, w, false)};
      }
      return {};
    case ir::CBinaryOp::kBitAnd:
    case ir::CBinaryOp::kBitOr:
    case ir::CBinaryOp::kBitXor:
      if (bs) {
        if (w >= 2u && ls >= WideInt128{0} && rs >= WideInt128{0}) {
          const uint64_t r = (op == ir::CBinaryOp::kBitAnd)  ? (lu & ru)
                             : (op == ir::CBinaryOp::kBitOr) ? (lu | ru)
                                                             : (lu ^ ru);
          return {new crave::Constant(r & m, w, true)};
        }
        return {};
      }
      {
        const uint64_t r = (op == ir::CBinaryOp::kBitAnd)  ? (lu & ru)
                           : (op == ir::CBinaryOp::kBitOr) ? (lu | ru)
                                                           : (lu ^ ru);
        return {new crave::Constant(r & m, w, false)};
      }
    case ir::CBinaryOp::kBitXnor:
      // Context-width-sensitive (`~(0 ^ 0) == 1` in extended bits); always keep unfolded for Z3.
      return {};
    case ir::CBinaryOp::kShl:
    case ir::CBinaryOp::kAShl:
      if (ru == 0u) {
        return lhs;
      }
      if (ru < lw) {
        if (!lc_c->sign()) {
          const WideUint128 r = WideUint128{lu} << static_cast<unsigned>(ru);
          if (FitsUnsignedWidth(r, lw)) {
            return {new crave::Constant(static_cast<uint64_t>(r), lw, false)};
          }
        } else if (lw >= 2u && ls >= WideInt128{0}) {
          const WideInt128 r = ls * (WideInt128{1} << static_cast<unsigned>(ru));
          if (FitsNonNegSigned(r, lw)) {
            return {new crave::Constant(WideSignedToU64(r) & MaskForWidth(lw), lw, true)};
          }
        }
      }
      return {};
    case ir::CBinaryOp::kShr:
      return !lc_c->sign() ? crave::NodePtr(new crave::Constant(
                                 ru >= 64u ? 0u : (lu >> static_cast<unsigned>(ru)), lw, false))
                           : crave::NodePtr();
    case ir::CBinaryOp::kAShr:
      if (!lc_c->sign()) {
        return {new crave::Constant(ru >= 64u ? 0u : (lu >> static_cast<unsigned>(ru)), lw, false)};
      }
      if (lw >= 2u && ls >= WideInt128{0}) {
        const uint64_t r = (ru >= 64u) ? 0u : (lu >> static_cast<unsigned>(ru));
        return {new crave::Constant(r & MaskForWidth(lw), lw, true)};
      }
      return {};
    default:
      return {};
  }
}

crave::NodePtr TryFoldTernaryConst(const crave::NodePtr& cond, const crave::NodePtr& then_n,
                                   const crave::NodePtr& else_n) {
  const auto cb = AsConstBoolTruth(cond);
  if (!cb.has_value()) {
    return {};
  }
  const crave::Constant* tc = AsIntConst64(then_n);
  const crave::Constant* ec = AsIntConst64(else_n);
  if (tc != nullptr && ec != nullptr) {
    const uint32_t rw = std::max(tc->bitsize(), ec->bitsize());
    const bool rs = tc->sign() && ec->sign();
    if (!(rw == 1u && rs)) {
      const crave::Constant* pick = *cb ? tc : ec;
      if (rs && pick->bitsize() != rw && ConstSignedVal128(*pick) < WideInt128{0}) {
        return {};
      }
      const uint64_t val = rs ? (WideSignedToU64(ConstSignedVal128(*pick)) & MaskForWidth(rw))
                              : (pick->value() & MaskForWidth(pick->bitsize()));
      return {new crave::Constant(val, rw, rs)};
    }
  } else if ((crave::is_boolean_ir_node(*then_n) && crave::is_boolean_ir_node(*else_n)) ||
             (crave::expr_width_ir_node(*then_n, true) ==
                  crave::expr_width_ir_node(*else_n, true) &&
              crave::expr_signed_ir_node(*then_n, true) ==
                  crave::expr_signed_ir_node(*else_n, true))) {
    return *cb ? then_n : else_n;
  }
  return {};
}

crave::NodePtr TryFoldSliceConst(const crave::NodePtr& base, uint32_t msb, uint32_t lsb) {
  const crave::Constant* bc = AsIntConst64(base);
  const uint32_t slice_w = msb - lsb + 1u;
  if (bc == nullptr || slice_w > 64u) {
    return {};
  }
  const uint64_t raw = bc->value() & MaskForWidth(bc->bitsize());
  const uint64_t sv = (lsb >= 64u) ? 0u : ((raw >> lsb) & MaskForWidth(slice_w));
  return {new crave::Constant(sv, slice_w, false)};
}

crave::NodePtr TryFoldCastConst(const crave::NodePtr& op, uint32_t target_width, bool want_signed,
                                bool orig_1bit_signed) {
  const crave::Constant* oc = AsIntConst64(op);
  if (oc == nullptr || orig_1bit_signed) {
    return {};
  }
  const uint32_t out_w = (target_width > 0u) ? target_width : oc->bitsize();
  if (out_w > 64u || (out_w == 1u && want_signed)) {
    return {};
  }
  const uint64_t raw = oc->sign()
                           ? (WideSignedToU64(ConstSignedVal128(*oc)) & MaskForWidth(out_w))
                           : ((oc->value() & MaskForWidth(oc->bitsize())) & MaskForWidth(out_w));
  return {new crave::Constant(raw, out_w, want_signed)};
}

}  // namespace svpp::crave_adapter::detail
