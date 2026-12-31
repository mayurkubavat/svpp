/// @file partition_internal.hpp
/// @brief Private helper declarations shared between `partition.cpp` and `partition_fastpath.cpp`.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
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

}  // namespace svpp::ir::detail
