/// @file partition_internal.hpp
/// @brief Private helper declarations shared between `partition.cpp` and `partition_fastpath.cpp`.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <type_traits>
#include <variant>
#include <vector>

#include "svpp/ir/design.hpp"
#include "svpp/ir/partition.hpp"

namespace svpp::ir::detail {

/// @brief Maximum compile-time static trip count for bounded `ForIrStmt` narrow RTL eligibility.
inline constexpr uint32_t kMaxNarrowForTripCount = 64u;

/// @brief Compact known 64-bit constant value used for static bounded-`for` trip-count analysis.
struct StaticForVal {
  uint64_t val = 0u;
  uint32_t width = 32u;
  bool is_signed = true;
};

/// @brief Self-determined width/signedness descriptor for IEEE 1800-2023 §11.6 static analysis.
struct StaticForType {
  uint32_t width = 32u;
  bool is_signed = false;
};

[[nodiscard]] constexpr uint64_t StaticMask64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? uint64_t{0} : ((uint64_t{1} << w) - 1u));
}

[[nodiscard]] constexpr int64_t StaticSignExt64(uint64_t v, uint32_t w) noexcept {
  const uint64_t m = v & StaticMask64(w);
  if (w == 0u || w >= 64u) {
    return static_cast<int64_t>(m);
  }
  const uint64_t sb = uint64_t{1} << (w - 1u);
  return static_cast<int64_t>(((m & sb) != 0u) ? (m | ~StaticMask64(w)) : m);
}

[[nodiscard]] constexpr StaticForVal ResizeStaticForVal(const StaticForVal& v, uint32_t dst_w,
                                                        bool dst_sg) noexcept {
  const uint32_t w = (dst_w == 0u) ? 1u : dst_w;
  const uint64_t dm = StaticMask64(w);
  const uint64_t sm = StaticMask64(v.width);
  uint64_t nv = v.val & sm;
  if (w > v.width && v.is_signed && dst_sg && v.width > 0u && v.width < 64u) {
    if (((nv >> (v.width - 1u)) & 1u) != 0u) {
      nv |= (dm & ~sm);
    }
  }
  return {.val = nv & dm, .width = w, .is_signed = dst_sg};
}

/// @brief Infers IEEE 1800-2023 §11.6 self-determined width and signedness for a static loop
///        expression, or returns `std::nullopt` if unsupported or wider than 64 bits.
[[nodiscard]] inline std::optional<StaticForType> InferStaticForExprType(
    const IrExpr& expr, uint32_t idx_slot, const StaticForVal& idx_val) noexcept {
  return std::visit(
      [&](const auto& node) -> std::optional<StaticForType> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          if (node.is_real || node.is_unsized_fill || !node.value.IsKnown()) {
            return std::nullopt;
          }
          const uint32_t w = node.value.Width();
          if (w == 0u || w > 64u) {
            return std::nullopt;
          }
          return StaticForType{.width = w, .is_signed = node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          if (node.slot != idx_slot || idx_val.width == 0u || idx_val.width > 64u) {
            return std::nullopt;
          }
          return StaticForType{.width = idx_val.width, .is_signed = idx_val.is_signed};
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.operand == nullptr) {
            return std::nullopt;
          }
          if (node.op == IrUnaryOp::kPlus || node.op == IrUnaryOp::kMinus ||
              node.op == IrUnaryOp::kBitNot) {
            return InferStaticForExprType(*node.operand, idx_slot, idx_val);
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > 64u || node.operand == nullptr) {
            return std::nullopt;
          }
          const auto inner = InferStaticForExprType(*node.operand, idx_slot, idx_val);
          if (!inner.has_value()) {
            return std::nullopt;
          }
          const uint32_t tw = (node.target_width > 0u) ? node.target_width : inner->width;
          if (tw == 0u || tw > 64u) {
            return std::nullopt;
          }
          return StaticForType{
              .width = tw,
              .is_signed = node.target_signed.value_or(inner->is_signed),
          };
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            return std::nullopt;
          }
          switch (node.op) {
            case IrBinaryOp::kEq:
            case IrBinaryOp::kNeq:
            case IrBinaryOp::kCaseEq:
            case IrBinaryOp::kCaseNeq:
            case IrBinaryOp::kLt:
            case IrBinaryOp::kLe:
            case IrBinaryOp::kGt:
            case IrBinaryOp::kGe: {
              const auto li = InferStaticForExprType(*node.lhs, idx_slot, idx_val);
              const auto ri = InferStaticForExprType(*node.rhs, idx_slot, idx_val);
              if (!li.has_value() || !ri.has_value()) {
                return std::nullopt;
              }
              return StaticForType{.width = 1u, .is_signed = false};
            }
            case IrBinaryOp::kShl:
            case IrBinaryOp::kAShl:
            case IrBinaryOp::kShr:
            case IrBinaryOp::kAShr: {
              if (!InferStaticForExprType(*node.rhs, idx_slot, idx_val).has_value()) {
                return std::nullopt;
              }
              return InferStaticForExprType(*node.lhs, idx_slot, idx_val);
            }
            case IrBinaryOp::kAdd:
            case IrBinaryOp::kSub:
            case IrBinaryOp::kMul:
            case IrBinaryOp::kDiv:
            case IrBinaryOp::kMod:
            case IrBinaryOp::kBitAnd:
            case IrBinaryOp::kBitOr:
            case IrBinaryOp::kBitXor:
            case IrBinaryOp::kBitXnor: {
              const auto li = InferStaticForExprType(*node.lhs, idx_slot, idx_val);
              const auto ri = InferStaticForExprType(*node.rhs, idx_slot, idx_val);
              if (!li.has_value() || !ri.has_value()) {
                return std::nullopt;
              }
              return StaticForType{
                  .width = std::max(li->width, ri->width),
                  .is_signed = li->is_signed && ri->is_signed,
              };
            }
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) {
            return std::nullopt;
          }
          if (!InferStaticForExprType(*node.cond, idx_slot, idx_val).has_value()) {
            return std::nullopt;
          }
          const auto ti = InferStaticForExprType(*node.then_expr, idx_slot, idx_val);
          const auto ei = InferStaticForExprType(*node.else_expr, idx_slot, idx_val);
          if (!ti.has_value() || !ei.has_value()) {
            return std::nullopt;
          }
          return StaticForType{
              .width = std::max(ti->width, ei->width),
              .is_signed = ti->is_signed && ei->is_signed,
          };
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

/// @brief Evaluates a pure constant/loop-counter expression for bounded-`for` static simulation
///        following IEEE 1800-2023 §11.6 context-determined width and signedness propagation.
[[nodiscard]] inline std::optional<StaticForVal> EvalStaticForExpr(
    const IrExpr& expr, uint32_t idx_slot, const StaticForVal& idx_val,
    std::optional<uint32_t> ctx_w = std::nullopt,
    std::optional<bool> ctx_sg = std::nullopt) noexcept {
  return std::visit(
      [&](const auto& node) -> std::optional<StaticForVal> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          if (node.is_real || node.is_unsized_fill || !node.value.IsKnown()) {
            return std::nullopt;
          }
          const uint32_t w = node.value.Width();
          if (w == 0u || w > 64u) {
            return std::nullopt;
          }
          const auto u = node.value.ToU64();
          if (!u.has_value()) {
            return std::nullopt;
          }
          return StaticForVal{
              .val = *u & StaticMask64(w), .width = w, .is_signed = node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          if (node.slot != idx_slot || idx_val.width == 0u || idx_val.width > 64u) {
            return std::nullopt;
          }
          return idx_val;
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.operand == nullptr) {
            return std::nullopt;
          }
          if (node.op == IrUnaryOp::kPlus || node.op == IrUnaryOp::kMinus ||
              node.op == IrUnaryOp::kBitNot) {
            const auto oi = InferStaticForExprType(*node.operand, idx_slot, idx_val);
            if (!oi.has_value()) {
              return std::nullopt;
            }
            const uint32_t w = std::max(ctx_w.value_or(0u), oi->width);
            if (w == 0u || w > 64u) {
              return std::nullopt;
            }
            const bool sg = ctx_sg.value_or(oi->is_signed);
            const auto ov = EvalStaticForExpr(*node.operand, idx_slot, idx_val, w, sg);
            if (!ov.has_value()) {
              return std::nullopt;
            }
            const uint32_t eff_w = std::max(w, ov->width);
            if (eff_w == 0u || eff_w > 64u) {
              return std::nullopt;
            }
            const StaticForVal rv = ResizeStaticForVal(*ov, eff_w, sg);
            const uint64_t m = StaticMask64(eff_w);
            if (node.op == IrUnaryOp::kPlus) return rv;
            if (node.op == IrUnaryOp::kMinus) {
              return StaticForVal{(uint64_t{0} - rv.val) & m, eff_w, sg};
            }
            return StaticForVal{(~rv.val) & m, eff_w, sg};
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > 64u || node.operand == nullptr) {
            return std::nullopt;
          }
          const auto hint = (!node.self_determined_operand && node.target_width > 0u)
                                ? std::optional<uint32_t>(node.target_width)
                                : std::nullopt;
          const auto ov = EvalStaticForExpr(*node.operand, idx_slot, idx_val, hint, std::nullopt);
          if (!ov.has_value()) {
            return std::nullopt;
          }
          const uint32_t tw = (node.target_width > 0u) ? node.target_width : ov->width;
          if (tw == 0u || tw > 64u) {
            return std::nullopt;
          }
          StaticForVal out = ResizeStaticForVal(*ov, tw, ov->is_signed);
          out.is_signed = node.target_signed.value_or(ov->is_signed);
          return out;
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            return std::nullopt;
          }
          if (node.op == IrBinaryOp::kShl || node.op == IrBinaryOp::kAShl ||
              node.op == IrBinaryOp::kShr || node.op == IrBinaryOp::kAShr) {
            const auto li = InferStaticForExprType(*node.lhs, idx_slot, idx_val);
            if (!li.has_value()) {
              return std::nullopt;
            }
            const uint32_t w = std::max(ctx_w.value_or(0u), li->width);
            if (w == 0u || w > 64u) {
              return std::nullopt;
            }
            const bool sg = ctx_sg.value_or(li->is_signed);
            const auto lv = EvalStaticForExpr(*node.lhs, idx_slot, idx_val, w, sg);
            const auto rv =
                EvalStaticForExpr(*node.rhs, idx_slot, idx_val, std::nullopt, std::nullopt);
            if (!lv.has_value() || !rv.has_value()) {
              return std::nullopt;
            }
            const uint32_t eff_w = std::max(w, lv->width);
            if (eff_w == 0u || eff_w > 64u) {
              return std::nullopt;
            }
            const StaticForVal la = ResizeStaticForVal(*lv, eff_w, sg);
            const uint64_t sh = rv->val & StaticMask64(rv->width);
            const uint64_t m = StaticMask64(eff_w);
            if (sh >= eff_w) {
              if (node.op == IrBinaryOp::kAShr && sg) {
                const bool sign_bit = ((la.val >> (eff_w - 1u)) & 1u) != 0u;
                return StaticForVal{sign_bit ? m : 0u, eff_w, true};
              }
              return StaticForVal{0u, eff_w, sg};
            }
            if (sh == 0u) {
              return la;
            }
            const auto sh32 = static_cast<uint32_t>(sh);
            if (node.op == IrBinaryOp::kShl || node.op == IrBinaryOp::kAShl) {
              return StaticForVal{(la.val << sh32) & m, eff_w, sg};
            }
            if (node.op == IrBinaryOp::kShr || !sg) {
              return StaticForVal{(la.val >> sh32) & m, eff_w, sg};
            }
            const uint64_t fill_mask = m & ~(m >> sh32);
            const bool sign_bit = ((la.val >> (eff_w - 1u)) & 1u) != 0u;
            return StaticForVal{((la.val >> sh32) | (sign_bit ? fill_mask : 0u)) & m, eff_w, true};
          }
          const bool is_cmp =
              (node.op == IrBinaryOp::kEq || node.op == IrBinaryOp::kNeq ||
               node.op == IrBinaryOp::kCaseEq || node.op == IrBinaryOp::kCaseNeq ||
               node.op == IrBinaryOp::kLt || node.op == IrBinaryOp::kLe ||
               node.op == IrBinaryOp::kGt || node.op == IrBinaryOp::kGe);
          const auto li = InferStaticForExprType(*node.lhs, idx_slot, idx_val);
          const auto ri = InferStaticForExprType(*node.rhs, idx_slot, idx_val);
          if (!li.has_value() || !ri.has_value()) {
            return std::nullopt;
          }
          const uint32_t w = is_cmp ? std::max(li->width, ri->width)
                                    : std::max({ctx_w.value_or(0u), li->width, ri->width});
          if (w == 0u || w > 64u) {
            return std::nullopt;
          }
          const bool sg = is_cmp ? (li->is_signed && ri->is_signed)
                                 : ctx_sg.value_or(li->is_signed && ri->is_signed);
          const auto lv = EvalStaticForExpr(*node.lhs, idx_slot, idx_val, w, sg);
          const auto rv = EvalStaticForExpr(*node.rhs, idx_slot, idx_val, w, sg);
          if (!lv.has_value() || !rv.has_value()) {
            return std::nullopt;
          }
          const StaticForVal la = ResizeStaticForVal(*lv, w, sg);
          const StaticForVal rb = ResizeStaticForVal(*rv, w, sg);
          const uint64_t m = StaticMask64(w);
          switch (node.op) {
            case IrBinaryOp::kAdd:
              return StaticForVal{(la.val + rb.val) & m, w, sg};
            case IrBinaryOp::kSub:
              return StaticForVal{(la.val - rb.val) & m, w, sg};
            case IrBinaryOp::kMul:
              return StaticForVal{(la.val * rb.val) & m, w, sg};
            case IrBinaryOp::kDiv:
            case IrBinaryOp::kMod: {
              if (rb.val == 0u) {
                return std::nullopt;
              }
              if (sg) {
                const int64_t sa = StaticSignExt64(la.val, w);
                const int64_t sb = StaticSignExt64(rb.val, w);
                if (sb == 0) {
                  return std::nullopt;
                }
                if (sa == std::numeric_limits<int64_t>::min() && sb == -1) {
                  return StaticForVal{
                      (node.op == IrBinaryOp::kDiv) ? (static_cast<uint64_t>(sa) & m) : 0u, w, sg};
                }
                const int64_t res = (node.op == IrBinaryOp::kDiv) ? (sa / sb) : (sa % sb);
                return StaticForVal{static_cast<uint64_t>(res) & m, w, sg};
              }
              const uint64_t res =
                  (node.op == IrBinaryOp::kDiv) ? (la.val / rb.val) : (la.val % rb.val);
              return StaticForVal{res & m, w, sg};
            }
            case IrBinaryOp::kBitAnd:
              return StaticForVal{(la.val & rb.val) & m, w, sg};
            case IrBinaryOp::kBitOr:
              return StaticForVal{(la.val | rb.val) & m, w, sg};
            case IrBinaryOp::kBitXor:
              return StaticForVal{(la.val ^ rb.val) & m, w, sg};
            case IrBinaryOp::kBitXnor:
              return StaticForVal{(~(la.val ^ rb.val)) & m, w, sg};
            case IrBinaryOp::kEq:
            case IrBinaryOp::kCaseEq:
              return StaticForVal{la.val == rb.val ? 1u : 0u, 1u, false};
            case IrBinaryOp::kNeq:
            case IrBinaryOp::kCaseNeq:
              return StaticForVal{la.val != rb.val ? 1u : 0u, 1u, false};
            case IrBinaryOp::kLt:
            case IrBinaryOp::kLe:
            case IrBinaryOp::kGt:
            case IrBinaryOp::kGe: {
              const int cmp = sg ? ((StaticSignExt64(la.val, w) < StaticSignExt64(rb.val, w))
                                        ? -1
                                        : ((StaticSignExt64(la.val, w) > StaticSignExt64(rb.val, w))
                                               ? 1
                                               : 0))
                                 : ((la.val < rb.val) ? -1 : ((la.val > rb.val) ? 1 : 0));
              const bool res = (node.op == IrBinaryOp::kLt)   ? (cmp < 0)
                               : (node.op == IrBinaryOp::kLe) ? (cmp <= 0)
                               : (node.op == IrBinaryOp::kGt) ? (cmp > 0)
                                                              : (cmp >= 0);
              return StaticForVal{res ? 1u : 0u, 1u, false};
            }
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) {
            return std::nullopt;
          }
          const auto cv =
              EvalStaticForExpr(*node.cond, idx_slot, idx_val, std::nullopt, std::nullopt);
          if (!cv.has_value()) {
            return std::nullopt;
          }
          const auto ti = InferStaticForExprType(*node.then_expr, idx_slot, idx_val);
          const auto ei = InferStaticForExprType(*node.else_expr, idx_slot, idx_val);
          if (!ti.has_value() || !ei.has_value()) {
            return std::nullopt;
          }
          const uint32_t w = std::max({ctx_w.value_or(0u), ti->width, ei->width});
          if (w == 0u || w > 64u) {
            return std::nullopt;
          }
          const bool sg = ctx_sg.value_or(ti->is_signed && ei->is_signed);
          const auto bv = EvalStaticForExpr((cv->val != 0u) ? *node.then_expr : *node.else_expr,
                                            idx_slot, idx_val, w, sg);
          if (!bv.has_value()) {
            return std::nullopt;
          }
          const uint32_t eff_w = std::max(w, bv->width);
          if (eff_w == 0u || eff_w > 64u) {
            return std::nullopt;
          }
          return ResizeStaticForVal(*bv, eff_w, sg);
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

/// @brief Returns true if @p lval writes local slot @p slot (directly or inside `ConcatLval`).
[[nodiscard]] inline bool LvalWritesLocalSlot(const IrLvalue& lval, uint32_t slot) noexcept {
  if (const auto* ll = std::get_if<LocalLval>(&lval.target); ll != nullptr) {
    return ll->slot == slot;
  }
  if (const auto* cat = std::get_if<ConcatLval>(&lval.target); cat != nullptr) {
    for (const IrLvalue& p : cat->parts) {
      if (LvalWritesLocalSlot(p, slot)) {
        return true;
      }
    }
  }
  return false;
}

/// @brief Returns true if @p stmt (or any nested statement) assigns to local slot @p slot.
[[nodiscard]] inline bool StmtWritesLocalSlot(const IrStmt* stmt, uint32_t slot) noexcept {
  if (stmt == nullptr) {
    return false;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            if (StmtWritesLocalSlot(s.get(), slot)) {
              return true;
            }
          }
          return false;
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          return LvalWritesLocalSlot(node.lhs, slot);
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          return StmtWritesLocalSlot(node.then_branch.get(), slot) ||
                 StmtWritesLocalSlot(node.else_branch.get(), slot);
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          for (const CaseIrItem& item : node.items) {
            if (StmtWritesLocalSlot(item.body.get(), slot)) {
              return true;
            }
          }
          return false;
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& s : node.init) {
            if (StmtWritesLocalSlot(s.get(), slot)) return true;
          }
          for (const IrStmtPtr& s : node.step) {
            if (StmtWritesLocalSlot(s.get(), slot)) return true;
          }
          return StmtWritesLocalSlot(node.body.get(), slot);
        } else {
          return false;
        }
      },
      stmt->node);
}

/// @brief Returns true if @p slice is an all-static `BitSliceTarget` chain (depth `<= 64`, width
///        in `[1, 64]`).
[[nodiscard]] inline bool IsStaticNarrowBitSlice(const BitSliceTarget& slice) noexcept {
  size_t depth = 0u;
  for (const BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (++depth > 64u || cur->lsb_expr != nullptr || cur->width == 0u || cur->width > 64u) {
      return false;
    }
  }
  return depth > 0u;
}

/// @brief Simulates a simple bounded `ForIrStmt` header (`init`, `cond`, `step`) up to @p budget
///        iterations and returns the static trip count on success, or `std::nullopt` if unbounded
///        or non-constant.
[[nodiscard]] inline std::optional<uint32_t> TrySimulateBoundedFor(
    const ForIrStmt& node, size_t local_count, uint32_t budget) noexcept {
  if (budget == 0u || node.init.size() != 1u || node.step.size() != 1u ||
      node.init[0] == nullptr || node.step[0] == nullptr || node.cond == nullptr ||
      node.body == nullptr) {
    return std::nullopt;
  }
  const auto* ia = std::get_if<AssignIrStmt>(&node.init[0]->node);
  const auto* sa = std::get_if<AssignIrStmt>(&node.step[0]->node);
  if (ia == nullptr || sa == nullptr || ia->non_blocking || sa->non_blocking ||
      ia->HasIntraTiming() || sa->HasIntraTiming() || ia->rhs == nullptr || sa->rhs == nullptr) {
    return std::nullopt;
  }
  const auto* il = std::get_if<LocalLval>(&ia->lhs.target);
  const auto* sl = std::get_if<LocalLval>(&sa->lhs.target);
  if (il == nullptr || sl == nullptr || il->slice.has_value() || sl->slice.has_value() ||
      il->slot != sl->slot || il->slot >= local_count || il->width == 0u || il->width > 64u ||
      il->width != sl->width || il->is_signed != sl->is_signed ||
      StmtWritesLocalSlot(node.body.get(), il->slot)) {
    return std::nullopt;
  }
  const auto init_v = EvalStaticForExpr(*ia->rhs, std::numeric_limits<uint32_t>::max(), {},
                                        il->width, std::nullopt);
  if (!init_v.has_value()) {
    return std::nullopt;
  }
  StaticForVal cur = ResizeStaticForVal(*init_v, il->width, init_v->is_signed);
  cur.is_signed = il->is_signed;
  uint32_t trips = 0u;
  while (true) {
    const auto cv = EvalStaticForExpr(*node.cond, il->slot, cur);
    if (!cv.has_value()) return std::nullopt;
    if (cv->val == 0u) return trips;
    if (trips >= budget) return std::nullopt;
    ++trips;
    const auto nv = EvalStaticForExpr(*sa->rhs, il->slot, cur, sl->width, std::nullopt);
    if (!nv.has_value()) return std::nullopt;
    cur = ResizeStaticForVal(*nv, il->width, nv->is_signed);
    cur.is_signed = il->is_signed;
  }
}

/// @brief Recursively records all signals targeted by procedural `force`/`release`/`assign`/
///        `deassign` statements inside @p stmt.
void ScanStmtForceTargets(const IrStmt* stmt, std::vector<bool>& forced_sigs,
                          bool& any_force) noexcept;

/// @brief Classifies process @p proc_idx for the 2-state <=32b or 4-state narrow <=64b
///        check-free planar fast paths, updating `plan.two_state_cone_eligible` and
///        `plan.four_state_narrow_cone_eligible`.
void ClassifyProcessFastPath(const SimDesign& design, PartitionPlan& plan,
                             size_t proc_idx) noexcept;

/// @brief Classifies pure combinational helper functions in `SimDesign::subprograms` via
///        cycle-rejecting 3-state DFS and estimates per-subprogram AST cost.
void BuildPureSubprogramMask(const SimDesign& design, std::vector<bool>& pure_subs,
                             std::vector<uint32_t>& sub_costs);

/// @brief Collects canonical written packed signals and unpacked arrays from @p lval.
inline void CollectDisjointLvalWrites(const std::span<const SignalId>& sig_map,
                                      const std::span<const ArrayId>& arr_map,
                                      const IrLvalue& lval, std::vector<uint32_t>& sig_writes,
                                      std::vector<uint32_t>* arr_writes) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval>) {
          const SignalId rs = ResolveTemplateSignal(target.signal, sig_map);
          if (rs.IsValid()) {
            sig_writes.push_back(rs.raw);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayLval>>) {
          if (arr_writes != nullptr && target != nullptr) {
            const ArrayId ra = ResolveTemplateArray(target->array, arr_map);
            if (ra.IsValid()) {
              arr_writes->push_back(ra.raw);
            }
          }
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            CollectDisjointLvalWrites(sig_map, arr_map, part, sig_writes, arr_writes);
          }
        }
      },
      lval.target);
}

/// @brief Recursively collects canonical written signals and arrays inside @p stmt.
inline void CollectDisjointStmtWrites(const std::span<const SignalId>& sig_map,
                                      const std::span<const ArrayId>& arr_map, const IrStmt* stmt,
                                      std::vector<uint32_t>& sig_writes,
                                      std::vector<uint32_t>* arr_writes) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, AssignIrStmt>) {
          CollectDisjointLvalWrites(sig_map, arr_map, node.lhs, sig_writes, arr_writes);
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            CollectDisjointStmtWrites(sig_map, arr_map, s.get(), sig_writes, arr_writes);
          }
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          CollectDisjointStmtWrites(sig_map, arr_map, node.then_branch.get(), sig_writes,
                                    arr_writes);
          CollectDisjointStmtWrites(sig_map, arr_map, node.else_branch.get(), sig_writes,
                                    arr_writes);
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          for (const CaseIrItem& item : node.items) {
            CollectDisjointStmtWrites(sig_map, arr_map, item.body.get(), sig_writes, arr_writes);
          }
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& s : node.init) {
            CollectDisjointStmtWrites(sig_map, arr_map, s.get(), sig_writes, arr_writes);
          }
          for (const IrStmtPtr& s : node.step) {
            CollectDisjointStmtWrites(sig_map, arr_map, s.get(), sig_writes, arr_writes);
          }
          CollectDisjointStmtWrites(sig_map, arr_map, node.body.get(), sig_writes, arr_writes);
        } else if constexpr (std::is_same_v<T, EventWaitIrStmt>) {
          CollectDisjointStmtWrites(sig_map, arr_map, node.body.get(), sig_writes, arr_writes);
        }
      },
      stmt->node);
}

/// @brief Forward declaration for fallback statement read collection (used by pure subprogram
///        traversal inside `CollectFallbackExprReads`).
inline void CollectFallbackStmtReads(const SimDesign& design,
                                     const std::span<const SignalId>& sig_map, const IrStmt* stmt,
                                     std::vector<uint32_t>& out, uint32_t sub_depth = 0u);

/// @brief Recursively collects canonical read signals from @p expr (fallback when `read_signals`
///        was not pre-populated by frontend lowering).
inline void CollectFallbackExprReads(const SimDesign& design,
                                     const std::span<const SignalId>& sig_map, const IrExpr* expr,
                                     std::vector<uint32_t>& out, uint32_t sub_depth = 0u);

/// @brief Recursively collects canonical read signals from dynamic slice indices in @p slice.
inline void CollectFallbackSliceReads(const SimDesign& design,
                                      const std::span<const SignalId>& sig_map,
                                      const BitSliceTarget& slice, std::vector<uint32_t>& out,
                                      uint32_t sub_depth = 0u) {
  for (const BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    CollectFallbackExprReads(design, sig_map, cur->lsb_expr.get(), out, sub_depth);
  }
}

/// @brief Recursively collects canonical read signals from index/slice subexpressions in @p lval.
inline void CollectFallbackLvalReads(const SimDesign& design,
                                     const std::span<const SignalId>& sig_map, const IrLvalue& lval,
                                     std::vector<uint32_t>& out, uint32_t sub_depth = 0u) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval> || std::is_same_v<T, LocalLval>) {
          if (target.slice.has_value()) {
            CollectFallbackSliceReads(design, sig_map, *target.slice, out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayLval>>) {
          if (target != nullptr) {
            for (const IrExprPtr& idx : target->indices) {
              CollectFallbackExprReads(design, sig_map, idx.get(), out, sub_depth);
            }
            if (target->slice.has_value()) {
              CollectFallbackSliceReads(design, sig_map, *target->slice, out, sub_depth);
            }
          }
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (const IrLvalue& part : target.parts) {
            CollectFallbackLvalReads(design, sig_map, part, out, sub_depth);
          }
        }
      },
      lval.target);
}

inline void CollectFallbackExprReads(const SimDesign& design,
                                     const std::span<const SignalId>& sig_map, const IrExpr* expr,
                                     std::vector<uint32_t>& out, uint32_t sub_depth) {
  if (expr == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, SignalReadExpr>) {
          const SignalId rs = ResolveTemplateSignal(node.signal, sig_map);
          if (rs.IsValid()) {
            out.push_back(rs.raw);
          }
        } else if constexpr (std::is_same_v<T, AssignmentIrExpr>) {
          if (node.lhs != nullptr) {
            CollectFallbackLvalReads(design, sig_map, *node.lhs, out, sub_depth);
          }
          CollectFallbackExprReads(design, sig_map, node.rhs.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          CollectFallbackExprReads(design, sig_map, node.operand.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          CollectFallbackExprReads(design, sig_map, node.lhs.get(), out, sub_depth);
          CollectFallbackExprReads(design, sig_map, node.rhs.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          CollectFallbackExprReads(design, sig_map, node.cond.get(), out, sub_depth);
          CollectFallbackExprReads(design, sig_map, node.then_expr.get(), out, sub_depth);
          CollectFallbackExprReads(design, sig_map, node.else_expr.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          for (const IrExprPtr& p : node.parts) {
            CollectFallbackExprReads(design, sig_map, p.get(), out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          CollectFallbackExprReads(design, sig_map, node.dyn_count.get(), out, sub_depth);
          for (const IrExprPtr& p : node.parts) {
            CollectFallbackExprReads(design, sig_map, p.get(), out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          CollectFallbackExprReads(design, sig_map, node.base.get(), out, sub_depth);
          CollectFallbackExprReads(design, sig_map, node.lsb_expr.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          CollectFallbackExprReads(design, sig_map, node.operand.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          for (const IrExprPtr& idx : node.indices) {
            CollectFallbackExprReads(design, sig_map, idx.get(), out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          CollectFallbackExprReads(design, sig_map, node.value.get(), out, sub_depth);
          for (const InsideIrRange& r : node.ranges) {
            CollectFallbackExprReads(design, sig_map, r.low.get(), out, sub_depth);
            CollectFallbackExprReads(design, sig_map, r.high.get(), out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, SysFuncIrExpr>) {
          for (const IrExprPtr& a : node.args) {
            CollectFallbackExprReads(design, sig_map, a.get(), out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, FuncCallIrExpr>) {
          for (const IrExprPtr& a : node.args) {
            CollectFallbackExprReads(design, sig_map, a.get(), out, sub_depth);
          }
          if (sub_depth < 16u && node.subprogram_id < design.subprograms.size()) {
            const std::span<const SignalId> empty_map{};
            for (const IrStmtPtr& st : design.subprograms[node.subprogram_id].body) {
              CollectFallbackStmtReads(design, empty_map, st.get(), out, sub_depth + 1u);
            }
          }
        }
      },
      expr->node);
}

/// @brief Recursively collects canonical read signals from @p stmt (fallback path).
inline void CollectFallbackStmtReads(const SimDesign& design,
                                     const std::span<const SignalId>& sig_map, const IrStmt* stmt,
                                     std::vector<uint32_t>& out, uint32_t sub_depth) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, AssignIrStmt>) {
          CollectFallbackLvalReads(design, sig_map, node.lhs, out, sub_depth);
          CollectFallbackExprReads(design, sig_map, node.rhs.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (const IrStmtPtr& s : node.stmts) {
            CollectFallbackStmtReads(design, sig_map, s.get(), out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          CollectFallbackExprReads(design, sig_map, node.cond.get(), out, sub_depth);
          CollectFallbackStmtReads(design, sig_map, node.then_branch.get(), out, sub_depth);
          CollectFallbackStmtReads(design, sig_map, node.else_branch.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          CollectFallbackExprReads(design, sig_map, node.selector.get(), out, sub_depth);
          for (const CaseIrItem& item : node.items) {
            for (const IrExprPtr& pat : item.patterns) {
              CollectFallbackExprReads(design, sig_map, pat.get(), out, sub_depth);
            }
            CollectFallbackStmtReads(design, sig_map, item.body.get(), out, sub_depth);
          }
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (const IrStmtPtr& s : node.init) {
            CollectFallbackStmtReads(design, sig_map, s.get(), out, sub_depth);
          }
          CollectFallbackExprReads(design, sig_map, node.cond.get(), out, sub_depth);
          for (const IrStmtPtr& s : node.step) {
            CollectFallbackStmtReads(design, sig_map, s.get(), out, sub_depth);
          }
          CollectFallbackStmtReads(design, sig_map, node.body.get(), out, sub_depth);
        } else if constexpr (std::is_same_v<T, EventWaitIrStmt>) {
          for (const Sensitivity& ev : node.events) {
            const SignalId rs = ResolveTemplateSignal(ev.signal, sig_map);
            if (rs.IsValid()) {
              out.push_back(rs.raw);
            }
            CollectFallbackExprReads(design, sig_map, ev.iff_expr.get(), out, sub_depth);
          }
          CollectFallbackStmtReads(design, sig_map, node.body.get(), out, sub_depth);
        }
      },
      stmt->node);
}

/// @brief Populates sorted, deduplicated signal write indices (and optional array write indices)
///        for @p proc.
inline void GatherProcessWriteSets(const SimDesign& design, const SimProcess& proc,
                                   std::vector<uint32_t>& sig_writes,
                                   std::vector<uint32_t>* arr_writes) {
  const size_t nsigs = design.signals.size();
  sig_writes.clear();
  if (arr_writes != nullptr) {
    arr_writes->clear();
  }
  const auto sig_map = design.ProcessSigTable(proc);
  const auto arr_map = design.ProcessArrTable(proc);
  if (!proc.write_signals.empty()) {
    sig_writes.reserve(proc.write_signals.size());
    for (SignalId s : proc.write_signals) {
      const SignalId rs = ResolveTemplateSignal(s, sig_map);
      if (rs.IsValid() && rs.Index() < nsigs) {
        sig_writes.push_back(rs.raw);
      }
    }
  } else {
    CollectDisjointStmtWrites(sig_map, arr_map, design.ProcessBody(proc), sig_writes, arr_writes);
    if (proc.gate_spec.has_value() && proc.gate_spec->direct_target.has_value()) {
      CollectDisjointLvalWrites(sig_map, arr_map, *proc.gate_spec->direct_target, sig_writes,
                                arr_writes);
    }
  }
  auto add_net_sig = [&](const std::optional<NetDriverTarget>& nt) {
    if (nt.has_value() && nt->net.IsValid() && nt->net.Index() < design.nets.size()) {
      const SignalId ns = design.nets[nt->net.Index()].signal;
      if (ns.IsValid() && ns.Index() < nsigs) {
        sig_writes.push_back(ns.raw);
      }
    }
  };
  add_net_sig(proc.cont_net_target);
  if (proc.gate_spec.has_value()) {
    add_net_sig(proc.gate_spec->net_target);
  }
  if (arr_writes != nullptr && !design.arrays.empty() && arr_writes->empty()) {
    std::vector<uint32_t> dummy_sigs;
    CollectDisjointStmtWrites(sig_map, arr_map, design.ProcessBody(proc), dummy_sigs, arr_writes);
  }
  std::erase_if(sig_writes, [&](uint32_t s) { return s >= nsigs; });
  std::ranges::sort(sig_writes);
  sig_writes.erase(std::unique(sig_writes.begin(), sig_writes.end()), sig_writes.end());
  if (arr_writes != nullptr) {
    const size_t narrs = design.arrays.size();
    std::erase_if(*arr_writes, [&](uint32_t a) { return a >= narrs; });
    std::ranges::sort(*arr_writes);
    arr_writes->erase(std::unique(arr_writes->begin(), arr_writes->end()), arr_writes->end());
  }
}

/// @brief Populates sorted, deduplicated signal read indices for @p proc.
inline void GatherProcessReadSignals(const SimDesign& design, const SimProcess& proc,
                                     std::vector<uint32_t>& sig_reads) {
  const size_t nsigs = design.signals.size();
  sig_reads.clear();
  const auto sig_map = design.ProcessSigTable(proc);
  const IrStmt* body = design.ProcessBody(proc);
  if (!proc.read_signals.empty()) {
    sig_reads.reserve(proc.read_signals.size() + proc.sensitivity.size());
    for (SignalId s : proc.read_signals) {
      const SignalId rs = ResolveTemplateSignal(s, sig_map);
      if (rs.IsValid() && rs.Index() < nsigs) {
        sig_reads.push_back(rs.raw);
      }
    }
    for (const Sensitivity& s : proc.sensitivity) {
      const SignalId rs = ResolveTemplateSignal(s.signal, sig_map);
      if (rs.IsValid() && rs.Index() < nsigs) {
        sig_reads.push_back(rs.raw);
      }
      CollectFallbackExprReads(design, sig_map, s.iff_expr.get(), sig_reads);
    }
    if (body != nullptr) {
      if (const auto* ew = std::get_if<EventWaitIrStmt>(&body->node); ew != nullptr) {
        for (const Sensitivity& ev : ew->events) {
          const SignalId rs = ResolveTemplateSignal(ev.signal, sig_map);
          if (rs.IsValid() && rs.Index() < nsigs) {
            sig_reads.push_back(rs.raw);
          }
          CollectFallbackExprReads(design, sig_map, ev.iff_expr.get(), sig_reads);
        }
      }
    }
  } else {
    for (const Sensitivity& s : proc.sensitivity) {
      const SignalId rs = ResolveTemplateSignal(s.signal, sig_map);
      if (rs.IsValid() && rs.Index() < nsigs) {
        sig_reads.push_back(rs.raw);
      }
      CollectFallbackExprReads(design, sig_map, s.iff_expr.get(), sig_reads);
    }
    CollectFallbackExprReads(design, sig_map, design.ProcessContRhs(proc), sig_reads);
    if (proc.gate_spec.has_value()) {
      CollectFallbackExprReads(design, sig_map, proc.gate_spec->data_expr.get(), sig_reads);
      CollectFallbackExprReads(design, sig_map, proc.gate_spec->ctrl_expr.get(), sig_reads);
      for (const IrExprPtr& ex : proc.gate_spec->extra_inputs) {
        CollectFallbackExprReads(design, sig_map, ex.get(), sig_reads);
      }
      if (proc.gate_spec->direct_target.has_value()) {
        CollectFallbackLvalReads(design, sig_map, *proc.gate_spec->direct_target, sig_reads);
      }
    }
    CollectFallbackStmtReads(design, sig_map, body, sig_reads);
  }
  std::erase_if(sig_reads, [&](uint32_t s) { return s >= nsigs; });
  std::ranges::sort(sig_reads);
  sig_reads.erase(std::unique(sig_reads.begin(), sig_reads.end()), sig_reads.end());
}

/// @brief Builds the pure combinational signal-dependency DAG and runs Kahn's topological
///        levelization to populate `plan.comb_level` (`0..max_comb_level`) and `plan.max_comb_level`
///        (assigning `UINT32_MAX` to non-comb and cyclic processes).
inline void ComputeTopologicalCombLevels(const SimDesign& design, PartitionPlan& plan,
                                         const std::vector<std::vector<uint32_t>>& proc_sig_writes,
                                         const std::vector<std::vector<uint32_t>>& proc_arr_writes) {
  constexpr uint32_t kUnlevelized = std::numeric_limits<uint32_t>::max();
  constexpr size_t kMaxWritersPerSig = 64u;
  const size_t n = design.processes.size();
  const size_t nsigs = design.signals.size();
  const size_t narrs = design.arrays.size();
  plan.comb_level.assign(n, kUnlevelized);
  plan.max_comb_level = 0u;

  std::vector<uint8_t> is_comb(n, 0u);
  size_t comb_count = 0u;
  for (size_t i = 0u; i < n; ++i) {
    if (plan.parallel_eligible[i] || plan.parallel_comb_eligible[i] ||
        plan.parallel_level_comb[i]) {
      is_comb[i] = 1u;
      ++comb_count;
    }
  }
  if (comb_count == 0u) {
    return;
  }

  std::vector<std::vector<uint32_t>> sig_writers(nsigs);
  std::vector<uint8_t> sig_high_fanin(nsigs, 0u);
  std::vector<std::vector<uint32_t>> arr_writers(narrs);
  std::vector<uint8_t> arr_high_fanin(narrs, 0u);
  for (size_t i = 0u; i < n; ++i) {
    if (is_comb[i] == 0u) {
      continue;
    }
    for (uint32_t s : proc_sig_writes[i]) {
      if (sig_writers[s].size() >= kMaxWritersPerSig) {
        sig_high_fanin[s] = 1u;
      } else {
        sig_writers[s].push_back(static_cast<uint32_t>(i));
      }
    }
    if (!proc_arr_writes.empty()) {
      for (uint32_t a : proc_arr_writes[i]) {
        if (arr_writers[a].size() >= kMaxWritersPerSig) {
          arr_high_fanin[a] = 1u;
        } else {
          arr_writers[a].push_back(static_cast<uint32_t>(i));
        }
      }
    }
  }

  std::vector<std::vector<uint32_t>> adj(n);
  std::vector<uint32_t> in_degree(n, kUnlevelized);
  std::vector<uint32_t> seen_src_gen(n, 0u);
  uint32_t cur_gen = 0u;
  std::vector<uint32_t> reads;

  for (size_t dst = 0u; dst < n; ++dst) {
    if (is_comb[dst] == 0u) {
      continue;
    }
    const SimProcess& proc = design.processes[dst];
    bool cyclic_or_ineligible = false;
    for (uint32_t ws : proc_sig_writes[dst]) {
      if (sig_high_fanin[ws] != 0u) {
        cyclic_or_ineligible = true;
        break;
      }
    }
    if (!cyclic_or_ineligible && !proc_arr_writes.empty()) {
      for (uint32_t wa : proc_arr_writes[dst]) {
        if (arr_high_fanin[wa] != 0u) {
          cyclic_or_ineligible = true;
          break;
        }
      }
    }
    if (cyclic_or_ineligible) {
      continue;
    }
    GatherProcessReadSignals(design, proc, reads);
    const bool strict_self_loop = (proc.kind == SimProcessKind::kContinuousAssign ||
                                   proc.kind == SimProcessKind::kGatePrimitive);
    uint32_t deg = 0u;
    if (++cur_gen == 0u) {
      std::fill(seen_src_gen.begin(), seen_src_gen.end(), 0u);
      cur_gen = 1u;
    }
    for (uint32_t rs : reads) {
      if (sig_high_fanin[rs] != 0u) {
        cyclic_or_ineligible = true;
        break;
      }
      for (uint32_t src : sig_writers[rs]) {
        if (src == dst) {
          if (strict_self_loop) {
            cyclic_or_ineligible = true;
            break;
          }
          continue;
        }
        if (seen_src_gen[src] != cur_gen) {
          seen_src_gen[src] = cur_gen;
          adj[src].push_back(static_cast<uint32_t>(dst));
          ++deg;
        }
      }
      if (cyclic_or_ineligible) {
        break;
      }
    }
    if (!cyclic_or_ineligible && !arr_writers.empty()) {
      const auto arr_map = design.ProcessArrTable(proc);
      for (ArrayId aid : proc.read_arrays) {
        const ArrayId ra = ResolveTemplateArray(aid, arr_map);
        if (!ra.IsValid() || ra.Index() >= narrs) {
          continue;
        }
        if (arr_high_fanin[ra.Index()] != 0u) {
          cyclic_or_ineligible = true;
          break;
        }
        for (uint32_t src : arr_writers[ra.Index()]) {
          if (src == dst) {
            continue;
          }
          if (seen_src_gen[src] != cur_gen) {
            seen_src_gen[src] = cur_gen;
            adj[src].push_back(static_cast<uint32_t>(dst));
            ++deg;
          }
        }
      }
    }
    if (!cyclic_or_ineligible) {
      in_degree[dst] = deg;
    }
  }

  std::vector<uint32_t> cur_frontier;
  std::vector<uint32_t> next_frontier;
  cur_frontier.reserve(comb_count);
  for (size_t i = 0u; i < n; ++i) {
    if (in_degree[i] == 0u) {
      cur_frontier.push_back(static_cast<uint32_t>(i));
    }
  }

  uint32_t level = 0u;
  while (!cur_frontier.empty()) {
    next_frontier.clear();
    for (uint32_t u : cur_frontier) {
      plan.comb_level[u] = level;
      plan.max_comb_level = level;
      for (uint32_t v : adj[u]) {
        if (in_degree[v] != kUnlevelized && in_degree[v] > 0u) {
          if (--in_degree[v] == 0u) {
            next_frontier.push_back(v);
          }
        }
      }
    }
    cur_frontier.swap(next_frontier);
    ++level;
  }
}

/// @brief Groups co-writing parallel processes into write-connected components, assigns balanced
///        buckets (preferring cache-line-isolated contiguous component spans), and computes
///        `plan.signal_disjoint_commit_safe` and `plan.has_disjoint_parallel_commit`.
inline void AssignPartitionsAndDisjointCommitSafety(
    const SimDesign& design, PartitionPlan& plan,
    const std::vector<std::vector<uint32_t>>& proc_sig_writes) {
  const uint32_t kParts = plan.num_partitions;
  const size_t n = design.processes.size();
  const size_t nsigs = design.signals.size();

  std::vector<uint8_t> is_par(n, 0u);
  for (size_t i = 0u; i < n; ++i) {
    if (plan.parallel_eligible[i] || plan.parallel_comb_eligible[i] ||
        plan.parallel_level_comb[i] || plan.parallel_ff_eligible[i]) {
      is_par[i] = 1u;
    }
  }

  // Disjoint-set union grouping all parallel-eligible processes that share any written signal.
  std::vector<uint32_t> parent(n);
  std::iota(parent.begin(), parent.end(), 0u);
  auto find_root = [&](uint32_t x) noexcept -> uint32_t {
    uint32_t r = x;
    while (parent[r] != r) {
      r = parent[r];
    }
    while (parent[x] != r) {
      const uint32_t nxt = parent[x];
      parent[x] = r;
      x = nxt;
    }
    return r;
  };
  auto unite = [&](uint32_t a, uint32_t b) noexcept {
    const uint32_t ra = find_root(a);
    const uint32_t rb = find_root(b);
    if (ra != rb) {
      if (ra < rb) {
        parent[rb] = ra;
      } else {
        parent[ra] = rb;
      }
    }
  };

  constexpr uint32_t kNoOwner = std::numeric_limits<uint32_t>::max();
  std::vector<uint32_t> first_writer(nsigs, kNoOwner);
  for (size_t i = 0u; i < n; ++i) {
    if (is_par[i] == 0u) {
      continue;
    }
    for (uint32_t s : proc_sig_writes[i]) {
      if (first_writer[s] == kNoOwner) {
        first_writer[s] = static_cast<uint32_t>(i);
      } else {
        unite(first_writer[s], static_cast<uint32_t>(i));
      }
    }
  }

  struct WriteComponent {
    uint32_t min_pid = 0u;
    uint64_t total_cost = 0u;
    std::vector<uint32_t> members;
  };
  std::vector<uint32_t> root_to_comp(n, kNoOwner);
  std::vector<WriteComponent> comps;
  comps.reserve(n);
  uint64_t total_cost = 0u;
  for (size_t i = 0u; i < n; ++i) {
    const uint32_t r = find_root(static_cast<uint32_t>(i));
    if (root_to_comp[r] == kNoOwner) {
      root_to_comp[r] = static_cast<uint32_t>(comps.size());
      comps.push_back(WriteComponent{.min_pid = static_cast<uint32_t>(i), .total_cost = 0u});
    }
    WriteComponent& c = comps[root_to_comp[r]];
    c.members.push_back(static_cast<uint32_t>(i));
    c.total_cost += plan.process_cost[i];
    total_cost += plan.process_cost[i];
  }

  // First try contiguous prefix-sum partitioning over components ordered by min_pid so tiled
  // designs remain cache-line isolated and ordered by ascending ProcessId across buckets.
  std::vector<uint32_t> comp_bucket(comps.size(), 0u);
  bool use_contiguous = (kParts <= 1u || total_cost == 0u);
  if (!use_contiguous && comps.size() >= kParts) {
    std::vector<uint64_t> contig_load(kParts, 0u);
    size_t cursor = 0u;
    uint64_t prefix = 0u;
    for (uint32_t p = 0u; p < kParts && cursor < comps.size(); ++p) {
      if (p + 1u == kParts) {
        while (cursor < comps.size()) {
          comp_bucket[cursor] = p;
          contig_load[p] += comps[cursor].total_cost;
          ++cursor;
        }
        break;
      }
      const uint64_t target =
          (total_cost * static_cast<uint64_t>(p + 1u)) / static_cast<uint64_t>(kParts);
      const size_t start = cursor;
      while (cursor < comps.size()) {
        const uint64_t nc = comps[cursor].total_cost;
        if (cursor > start && prefix + nc > target && (prefix + nc - target) > (target - prefix)) {
          break;
        }
        comp_bucket[cursor] = p;
        contig_load[p] += nc;
        prefix += nc;
        ++cursor;
        if (prefix >= target) {
          break;
        }
      }
    }
    uint64_t max_load = 0u;
    for (uint64_t l : contig_load) {
      max_load = std::max(max_load, l);
    }
    use_contiguous = (max_load * static_cast<uint64_t>(kParts) * 4u <= total_cost * 5u);
  }

  if (!use_contiguous) {
    std::vector<size_t> order(comps.size());
    std::iota(order.begin(), order.end(), size_t{0u});
    std::ranges::stable_sort(
        order, [&](size_t a, size_t b) { return comps[a].total_cost > comps[b].total_cost; });
    std::vector<uint64_t> bucket_load(kParts, 0u);
    for (size_t ci : order) {
      uint32_t best = 0u;
      for (uint32_t p = 1u; p < kParts; ++p) {
        if (bucket_load[p] < bucket_load[best]) {
          best = p;
        }
      }
      comp_bucket[ci] = best;
      bucket_load[best] += comps[ci].total_cost;
    }
  }

  for (size_t ci = 0u; ci < comps.size(); ++ci) {
    const uint32_t b = comp_bucket[ci];
    for (uint32_t idx : comps[ci].members) {
      plan.process_partition[idx] = b;
      plan.buckets[b].push_back(design.processes[idx].id);
    }
  }
  for (auto& b : plan.buckets) {
    std::ranges::sort(b, [](ProcessId a, ProcessId b_id) { return a.raw < b_id.raw; });
  }

  // Compute per-signal disjoint direct-commit eligibility.
  plan.signal_disjoint_commit_safe.assign(nsigs, false);
  plan.has_disjoint_parallel_commit = false;
  if (nsigs == 0u) {
    return;
  }

  std::vector<uint8_t> sig_blocked(nsigs, 0u);
  for (const SimNet& net : design.nets) {
    if (net.signal.IsValid() && net.signal.Index() < nsigs) {
      sig_blocked[net.signal.Index()] = 1u;
    }
  }
  for (const SimClockingBlock& cb : design.clockings) {
    if (cb.clock_sig.IsValid() && cb.clock_sig.Index() < nsigs) {
      sig_blocked[cb.clock_sig.Index()] = 1u;
    }
    for (const auto& [name, sid] : cb.signals) {
      if (sid.IsValid() && sid.Index() < nsigs) {
        sig_blocked[sid.Index()] = 1u;
      }
    }
  }
  for (const NetAliasIR& al : design.gate_switch.aliases) {
    for (const SignalBitRef& m : al.members) {
      if (m.signal.IsValid() && m.signal.Index() < nsigs) {
        sig_blocked[m.signal.Index()] = 1u;
      }
    }
  }
  for (const ArrayElemNetBridgeIR& br : design.gate_switch.array_bridges) {
    if (br.proxy_signal.IsValid() && br.proxy_signal.Index() < nsigs) {
      sig_blocked[br.proxy_signal.Index()] = 1u;
    }
  }

  constexpr uint32_t kConflict = std::numeric_limits<uint32_t>::max() - 1u;
  std::vector<uint32_t> sig_owner_bucket(nsigs, kNoOwner);
  for (size_t i = 0u; i < n; ++i) {
    if (is_par[i] == 0u) {
      continue;
    }
    const uint32_t b = plan.process_partition[i];
    for (uint32_t s : proc_sig_writes[i]) {
      if (sig_owner_bucket[s] == kNoOwner) {
        sig_owner_bucket[s] = b;
      } else if (sig_owner_bucket[s] != b) {
        sig_owner_bucket[s] = kConflict;
      }
    }
  }

  for (size_t s = 0u; s < nsigs; ++s) {
    if (sig_owner_bucket[s] >= kParts || sig_blocked[s] != 0u) {
      continue;
    }
    const SimSignal& meta = design.signals[s];
    if (meta.backing_net.IsValid() || meta.is_user_nettype ||
        (meta.net_kind != NetKind::kVar && meta.net_kind != NetKind::kWire) ||
        meta.hvl_kind != HvlKind::kNone || !meta.embedded_handle_offsets.empty() || meta.is_real ||
        (s < plan.signal_is_forced_target.size() && plan.signal_is_forced_target[s])) {
      continue;
    }
    plan.signal_disjoint_commit_safe[s] = true;
    plan.has_disjoint_parallel_commit = true;
  }
}

}  // namespace svpp::ir::detail
