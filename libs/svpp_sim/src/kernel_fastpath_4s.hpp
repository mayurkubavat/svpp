// =============================================================================
// svpp_sim/src/kernel_fastpath_4s.hpp — Shared <=64b 4-State Register Evaluator
// =============================================================================
//
// Exposes the statically certified narrow (`<= 64`-bit) 4-state register-pair
// expression evaluator (`Fast4Val`, `IsFast4PureExpr`, `EvalFast4Expr`,
// `Fast4IsTrue`) shared between RTL fast-path cones (`kernel_fastpath_4s.cpp`)
// and concurrent SVA fast-path / parallel evaluation (`kernel_sva_fastpath.cpp`).
// =============================================================================

/// @file kernel_fastpath_4s.hpp
/// @brief Shared narrow (`<= 64`-bit) 4-state expression certification and
///        register-pair evaluation helpers.

#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <type_traits>
#include <variant>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim::detail {

/// Register-sized 4-state packed value (`<= 64` bits) in planar `(val, xz)` encoding.
struct Fast4Val {
  uint64_t val = 0;
  uint64_t xz = 0;
  uint32_t width = 1;
  bool is_signed = false;
};

/// Optional read-only local/template-signal binding context for `EvalFast4Expr`.
struct Fast4Context {
  const std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
};

/// Returns bitmask of the low @p w bits (`0` -> `0`, `>= 64` -> `~0ULL`).
[[nodiscard]] constexpr uint64_t Fast4Mask64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? uint64_t{0} : ((uint64_t{1} << w) - 1u));
}

/// Returns true iff every bit of @p v is known (`0` or `1`, no `X`/`Z`).
[[nodiscard]] constexpr bool Fast4IsKnown(const Fast4Val& v) noexcept {
  return v.xz == 0u;
}

/// IEEE 1800-2023 truthiness matching `Logic4::IsTrue()` (at least one known `1` bit).
[[nodiscard]] constexpr bool Fast4IsTrue(const Fast4Val& v) noexcept {
  return (v.val & ~v.xz & Fast4Mask64(v.width)) != 0u;
}

/// Constructs a width-masked `Fast4Val`.
[[nodiscard]] constexpr Fast4Val MakeFast4(uint64_t v, uint64_t x, uint32_t w, bool sg) noexcept {
  const uint32_t ew = (w == 0u) ? 1u : w;
  const uint64_t m = Fast4Mask64(ew);
  return {.val = v & m, .xz = x & m, .width = ew, .is_signed = sg};
}

/// Constructs an all-`X` `Fast4Val` of width @p w.
[[nodiscard]] constexpr Fast4Val MakeAllXFast4(uint32_t w, bool sg) noexcept {
  const uint32_t ew = (w == 0u) ? 1u : w;
  return {.val = 0u, .xz = Fast4Mask64(ew), .width = ew, .is_signed = sg};
}

/// Constructs a `Fast4Val` filled with repeated @p bit across @p w bits.
[[nodiscard]] constexpr Fast4Val MakeFillFast4(uint32_t w, Bit4 bit, bool sg) noexcept {
  const uint32_t ew = (w == 0u) ? 1u : w;
  const uint64_t m = Fast4Mask64(ew);
  const uint64_t fv = (bit == Bit4::kOne || bit == Bit4::kZ) ? m : 0u;
  const uint64_t fx = (bit == Bit4::kX || bit == Bit4::kZ) ? m : 0u;
  return {.val = fv, .xz = fx, .width = ew, .is_signed = sg};
}

/// Constructs a 1-bit unsigned `Fast4Val` from @p bit.
[[nodiscard]] constexpr Fast4Val MakeBitFast4(Bit4 bit) noexcept {
  return MakeFillFast4(1u, bit, false);
}

/// Constructs a 1-bit unsigned known boolean `Fast4Val`.
[[nodiscard]] constexpr Fast4Val MakeBoolFast4(bool b) noexcept {
  return {.val = b ? 1u : 0u, .xz = 0u, .width = 1u, .is_signed = false};
}

/// Sign-extends the low @p width bits of @p val into a 64-bit signed integer.
[[nodiscard]] constexpr int64_t Fast4SignExtend64(uint64_t val, uint32_t width) noexcept {
  const uint64_t masked = val & Fast4Mask64(width);
  if (width == 0u || width >= 64u) {
    return static_cast<int64_t>(masked);
  }
  const uint64_t sign_bit = uint64_t{1} << (width - 1u);
  return static_cast<int64_t>(((masked & sign_bit) != 0u) ? (masked | ~Fast4Mask64(width))
                                                          : masked);
}

/// Resizes @p v to @p dst_w bits following IEEE 1800-2023 sign-extension rules.
[[nodiscard]] constexpr Fast4Val ResizeFast4(const Fast4Val& v, uint32_t dst_w,
                                             bool target_signed) noexcept {
  const uint32_t w = (dst_w == 0u) ? 1u : dst_w;
  const uint64_t dst_mask = Fast4Mask64(w);
  const uint64_t src_mask = Fast4Mask64(v.width);
  uint64_t nv = v.val & src_mask;
  uint64_t nx = v.xz & src_mask;
  if (w > v.width && v.is_signed && target_signed && v.width > 0u && v.width < 64u) {
    const uint64_t hi_mask = dst_mask & ~src_mask;
    if (((nv >> (v.width - 1u)) & 1u) != 0u) {
      nv |= hi_mask;
    }
    if (((nx >> (v.width - 1u)) & 1u) != 0u) {
      nx |= hi_mask;
    }
  }
  return {.val = nv & dst_mask, .xz = nx & dst_mask, .width = w, .is_signed = target_signed};
}

/// Resizes @p rhs for assignment to a target of width @p target_w and signedness @p target_signed.
[[nodiscard]] constexpr Fast4Val ResizeForAssignFast4(const Fast4Val& rhs, uint32_t target_w,
                                                      bool target_signed) noexcept {
  Fast4Val out = ResizeFast4(rhs, target_w, rhs.is_signed);
  out.is_signed = target_signed;
  return out;
}

/// Checks whether @p cert covers the signal planar buffers of @p buf (including
/// `preponed_state` buffers whose array planes may be selectively omitted).
[[nodiscard]] inline bool CertCoversSignalPlanes(const DesignLayoutCertificate& cert,
                                                 const StateBuffer& buf) noexcept {
  return cert.valid && buf.SignalCount() == cert.signal_count &&
         buf.ValWords().size() == cert.total_signal_words &&
         buf.XzWords().size() == cert.total_signal_words &&
         (buf.ForceMaskWords().empty() || buf.ForceMaskWords().size() == cert.total_signal_words);
}

/// Internal width checker returning self-determined width in `[1, 64]` if @p expr
/// is certified pure 4-state narrow, else `0`.
[[nodiscard]] inline uint32_t CheckFast4PureExprWidth(const ir::IrExpr* expr,
                                                      const ir::SimDesign& design) noexcept {
  if (expr == nullptr || expr->cached_width > 64u) {
    return 0u;
  }
  return std::visit(
      [&](const auto& node) -> uint32_t {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_real) {
            return 0u;
          }
          if (node.is_unsized_fill) {
            return (node.value.Width() >= 1u && node.value.Width() <= 64u) ? 1u : 0u;
          }
          const uint32_t w = node.value.Width();
          return (w >= 1u && w <= 64u) ? w : 0u;
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          if (!node.signal.IsValid() || node.signal.Index() >= design.signals.size()) {
            return 0u;
          }
          const ir::SimSignal& s = design.signals[node.signal.Index()];
          if (s.hvl_kind != ir::HvlKind::kNone || !s.embedded_handle_offsets.empty() || s.is_real ||
              s.width == 0u || s.width > 64u) {
            return 0u;
          }
          return s.width;
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec ||
              node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = CheckFast4PureExprWidth(node.operand.get(), design);
          if (ow == 0u) {
            return 0u;
          }
          return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
                  node.op == ir::IrUnaryOp::kBitNot)
                     ? ow
                     : 1u;
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.op == ir::IrBinaryOp::kDiv || node.op == ir::IrBinaryOp::kMod ||
              node.op == ir::IrBinaryOp::kPow || node.lhs == nullptr || node.rhs == nullptr) {
            return 0u;
          }
          const uint32_t lw = CheckFast4PureExprWidth(node.lhs.get(), design);
          const uint32_t rw = CheckFast4PureExprWidth(node.rhs.get(), design);
          if (lw == 0u || rw == 0u) {
            return 0u;
          }
          switch (node.op) {
            case ir::IrBinaryOp::kLogAnd:
            case ir::IrBinaryOp::kLogOr:
            case ir::IrBinaryOp::kImplies:
            case ir::IrBinaryOp::kIff:
            case ir::IrBinaryOp::kEq:
            case ir::IrBinaryOp::kNeq:
            case ir::IrBinaryOp::kCaseEq:
            case ir::IrBinaryOp::kCaseNeq:
            case ir::IrBinaryOp::kWildEq:
            case ir::IrBinaryOp::kWildNeq:
            case ir::IrBinaryOp::kLt:
            case ir::IrBinaryOp::kLe:
            case ir::IrBinaryOp::kGt:
            case ir::IrBinaryOp::kGe:
              return 1u;
            case ir::IrBinaryOp::kShl:
            case ir::IrBinaryOp::kShr:
            case ir::IrBinaryOp::kAShl:
            case ir::IrBinaryOp::kAShr:
              return lw;
            default:
              return std::max(lw, rw);
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) {
            return 0u;
          }
          const uint32_t cw = CheckFast4PureExprWidth(node.cond.get(), design);
          const uint32_t tw = CheckFast4PureExprWidth(node.then_expr.get(), design);
          const uint32_t ew = CheckFast4PureExprWidth(node.else_expr.get(), design);
          return (cw > 0u && tw > 0u && ew > 0u) ? std::max(tw, ew) : 0u;
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          if (node.tag_check != nullptr || node.is_real || node.is_string ||
              node.hvl_kind != ir::HvlKind::kNone || node.width == 0u || node.width > 64u ||
              node.base == nullptr || CheckFast4PureExprWidth(node.base.get(), design) == 0u) {
            return 0u;
          }
          if (node.lsb_expr != nullptr &&
              CheckFast4PureExprWidth(node.lsb_expr.get(), design) == 0u) {
            return 0u;
          }
          return node.width;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          if (node.parts.empty()) {
            return 0u;
          }
          uint32_t sum = 0u;
          for (const ir::IrExprPtr& p : node.parts) {
            if (p == nullptr || std::holds_alternative<ir::ReplicateIrExpr>(p->node)) {
              return 0u;
            }
            const uint32_t pw = CheckFast4PureExprWidth(p.get(), design);
            if (pw == 0u || pw > 64u - sum) {
              return 0u;
            }
            sum += pw;
          }
          return (sum >= 1u && sum <= 64u) ? sum : 0u;
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id ||
              node.target_width > 64u || node.operand == nullptr) {
            return 0u;
          }
          const uint32_t ow = CheckFast4PureExprWidth(node.operand.get(), design);
          return (ow == 0u) ? 0u : ((node.target_width > 0u) ? node.target_width : ow);
        } else {
          return 0u;
        }
      },
      expr->node);
}

/// Statically certifies that @p expr references only `<= 64`-bit non-HVL,
/// non-real, non-array packed signals and pure operators supported with 100%
/// IEEE 1800-2023 4-state parity by `EvalFast4Expr` (no local reads, function
/// calls, sampled-value functions, XMR, or side effects).
[[nodiscard]] inline bool IsFast4PureExpr(const ir::IrExpr* expr,
                                          const ir::SimDesign& design) noexcept {
  return CheckFast4PureExprWidth(expr, design) > 0u;
}

/// Evaluates a statically certified pure narrow (`<= 64`-bit) 4-state
/// expression directly in `(val, xz)` registers using unchecked planar reads
/// justified by @p cert. Safe to call concurrently from read-only worker threads.
[[nodiscard]] Fast4Val EvalFast4Expr(const ir::IrExpr* expr, const ir::SimDesign& design,
                                     const StateBuffer& state, const DesignLayoutCertificate& cert,
                                     const Fast4Context* ctx = nullptr) noexcept;

}  // namespace svpp::sim::detail
