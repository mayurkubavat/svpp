// =============================================================================
// kernel_expr.cpp — IEEE 1800-2023 §11 Expression Evaluator
// =============================================================================

/// @file kernel_expr.cpp
/// @brief Evaluates SystemVerilog expressions (`Kernel::Impl::EvalExpr`),
///        unpacked array indexing (`EvalArrayLinearIndex`), and MC/DC
///        condition decision capture (`RecordConditionDecision`).

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

double Kernel::Impl::EvalValAsDouble(const EvalVal& v) noexcept {
  if (v.is_real) {
    return v.real_val;
  }
  if (v.logic.IsSigned()) {
    return static_cast<double>(static_cast<int64_t>(v.logic.Resize(64, true).ToU64().value_or(0)));
  }
  return static_cast<double>(v.logic.ToU64().value_or(0));
}

Kernel::Impl::EvalVal Kernel::Impl::EvalExpr(const ir::SimDesign& design, const StateBuffer& state,
                                             const ir::IrExpr& expr,
                                             const std::vector<Logic4>& locals, uint64_t now,
                                             uint32_t rec_depth, std::optional<uint32_t> ctx_width,
                                             std::optional<bool> ctx_signed) {
  const auto scalar = [](Logic4 v) {
    return EvalVal{.logic = std::move(v), .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  const auto real_ev = [](double rv, Logic4 bits) {
    return EvalVal{
        .is_real = true,
        .real_val = rv,
        .logic = std::move(bits),
        .runtime_hvl_kind = ir::HvlKind::kNone,
    };
  };
  return std::visit(
      [&](const auto& node) -> EvalVal {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_real) {
            return real_ev(std::bit_cast<double>(node.value.ToU64().value_or(0)), node.value);
          }
          if (node.is_unsized_fill && ctx_width.has_value()) {
            return scalar(FillBits(*ctx_width, node.fill_bit));
          }
          return scalar(node.value);
        } else if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
          // IEEE 1800-2023 §5.9: Pack ASCII bytes big-endian into `.logic` for byte/vector
          // comparisons (e.g. `s[0] == "+"`, `byte c = "A"`).
          const size_t n = node.value.size();
          if (n == 0u) {
            return EvalVal{.is_string = true,
                           .logic = Logic4::Zero(8, false),
                           .str = node.value,
                           .runtime_hvl_kind = ir::HvlKind::kString};
          }
          if (n > UINT32_MAX / 8u) {
            runtime_error =
                Error::Make(ErrorCode::kRuntime, "string literal exceeds packed width", expr.loc);
            return scalar(Logic4::AllX(1));
          }
          const auto width = static_cast<uint32_t>(n * 8u);
          if (n <= 8u) {
            uint64_t packed = 0;
            for (const char ch : node.value) {
              packed = (packed << 8u) | static_cast<uint8_t>(ch);
            }
            return EvalVal{.is_string = true,
                           .logic = Logic4::FromU64(width, packed, false),
                           .str = node.value,
                           .runtime_hvl_kind = ir::HvlKind::kString};
          }
          std::vector<uint32_t> words(WordCount(width));
          for (size_t i = 0; i < n; ++i) {
            const auto byte = static_cast<uint8_t>(node.value[n - 1u - i]);
            words[i / 4u] |= static_cast<uint32_t>(byte) << (8u * (i % 4u));
          }
          return EvalVal{.is_string = true,
                         .logic = Logic4::FromPlanes(width, false, std::move(words),
                                                     std::vector<uint32_t>(WordCount(width))),
                         .str = node.value,
                         .runtime_hvl_kind = ir::HvlKind::kString};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ResolveActiveSignal(node.signal);
          const ir::SimSignal& meta = design.signals[rs.Index()];
          if (meta.hvl_kind == ir::HvlKind::kString) {
            return EvalVal{.is_string = true,
                           .logic = Logic4::Zero(1),
                           .str = ReadStringSignal(state, rs),
                           .runtime_hvl_kind = ir::HvlKind::kString};
          }
          Logic4 lv = Logic4::AllX(1);
          if (xprop_overlay_ != nullptr) {
            if (const auto ov = ReadXPropOverlaySig(rs); ov.has_value()) {
              lv = *ov;
            } else {
              const auto r = ReadEffectiveSignal(state, rs);
              lv = r.has_value() ? *r : Logic4::AllX(1);
            }
          } else {
            const auto r = ReadEffectiveSignal(state, rs);
            lv = r.has_value() ? *r : Logic4::AllX(1);
          }
          if (meta.is_real) {
            const auto rv = std::bit_cast<double>(lv.ToU64().value_or(0));
            return EvalVal{.is_string = false,
                           .is_real = true,
                           .real_val = rv,
                           .logic = std::move(lv),
                           .runtime_hvl_kind = meta.hvl_kind};
          }
          return EvalVal{
              .is_string = false, .logic = std::move(lv), .runtime_hvl_kind = meta.hvl_kind};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (active_ref_bindings_ != nullptr && node.slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[node.slot].has_value()) {
            return ReadRefBinding(design, state, *(*active_ref_bindings_)[node.slot], now,
                                  rec_depth + 1);
          }
          if (node.slot < locals.size()) {
            const Logic4& slot_val = ReadLocalSlot(node.slot, locals);
            std::optional<ir::HvlKind> lhk;
            if (current_local_metas_ != nullptr && node.slot < current_local_metas_->size()) {
              const ir::LocalSlotMeta& lm = (*current_local_metas_)[node.slot];
              lhk = lm.hvl_kind;
              if (lm.hvl_kind == ir::HvlKind::kString) {
                const uint64_t sid = slot_val.ToU64().value_or(0);
                return EvalVal{.is_string = true,
                               .logic = Logic4::Zero(1),
                               .str = LookupLocalString(sid),
                               .runtime_hvl_kind = ir::HvlKind::kString};
              }
              if (lm.is_real) {
                const auto rv = std::bit_cast<double>(slot_val.ToU64().value_or(0));
                return EvalVal{.is_string = false,
                               .is_real = true,
                               .real_val = rv,
                               .logic = slot_val,
                               .runtime_hvl_kind = lhk};
              }
            }
            return EvalVal{.is_string = false, .logic = slot_val, .runtime_hvl_kind = lhk};
          }
          return scalar(Logic4::AllX(node.width, node.is_signed));
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ArrayId ra = ResolveActiveArray(node.array);
          const ir::SimArray& arr = design.arrays[ra.Index()];
          if (node.indices.size() < arr.dims.size())
            return MaterializeSimArrayAsDynArray(design, state, node, locals, now, rec_depth);
          const bool is_elem = (node.indices.size() == arr.dims.size());
          const std::optional<ir::HvlKind> elem_hk =
              is_elem ? std::optional<ir::HvlKind>(arr.hvl_elem_kind) : std::nullopt;
          const auto make_arr_val = [&](Logic4 lv) -> EvalVal {
            if (is_elem && arr.elem_is_real)
              return EvalVal{.is_real = true,
                             .real_val = std::bit_cast<double>(lv.ToU64().value_or(0)),
                             .logic = std::move(lv),
                             .runtime_hvl_kind = elem_hk};
            return EvalVal{.logic = std::move(lv), .runtime_hvl_kind = elem_hk};
          };
          const auto lin =
              EvalArrayLinearIndex(design, state, arr, node.indices, locals, now, rec_depth);
          if (!lin.has_value()) {
            return make_arr_val(arr.elem_four_state
                                    ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                    : Logic4::Zero(arr.elem_width, arr.elem_signed));
          }
          if (xprop_overlay_ != nullptr) {
            if (const auto ov = ReadXPropOverlayArr(ra, *lin); ov.has_value()) {
              return make_arr_val(*ov);
            }
          }
          const auto v = ReadArrayElemWithOverlay(state, ra, *lin);
          return make_arr_val(v.has_value() ? *v : Logic4::AllX(arr.elem_width));
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          const auto& lhs = *node.lhs;
          auto rhs = EvalExpr(design, state, *node.rhs, locals, now, rec_depth, lhs.width);
          CoerceAssignRhs(design, lhs, rhs);
          if (std::holds_alternative<ir::StreamIrExpr>(node.rhs->node) &&
              lhs.width > rhs.logic.Width()) {
            rhs.logic = rhs.logic.Resize(lhs.width, false).Shl(lhs.width - rhs.logic.Width());
          }
          auto stored = std::move(rhs.logic).ResizeForAssign(lhs.width, lhs.is_signed);
          if (!lhs.four_state) {
            stored = stored.ToTwoState();
          }
          if (mut_state_for_calls_ && caller_locals_for_calls_) {
            CommitBlockingLvalue(design, *mut_state_for_calls_, lhs, stored,
                                 *caller_locals_for_calls_, now, current_proc_);
          } else {
            // A function invoked by a continuous driver has a writable local
            // frame, even when the simulation state is read-only.
            const auto write_local = [&](auto&& self, const ir::IrLvalue& dest,
                                         const Logic4& value) -> void {
              if (const auto* cat = std::get_if<ir::ConcatLval>(&dest.target)) {
                uint32_t cursor = dest.width;
                for (const auto& part : cat->parts) {
                  cursor -= part.width;
                  self(self, part, ExtractSlice(value, cursor, part.width, part.is_signed));
                }
              } else if (const auto* local = std::get_if<ir::LocalLval>(&dest.target);
                         local && caller_locals_for_calls_) {
                WriteLocalLval(*local, value, *caller_locals_for_calls_, design, state, now,
                               rec_depth);
              } else {
                runtime_error = Error::Make(
                    ErrorCode::kRuntime, "assignment expression requires writable state", expr.loc);
              }
            };
            write_local(write_local, lhs, stored);
          }
          const std::optional<ir::HvlKind> res_hk = (lhs.hvl_kind != ir::HvlKind::kNone)
                                                        ? std::optional<ir::HvlKind>(lhs.hvl_kind)
                                                        : rhs.runtime_hvl_kind;
          return EvalVal{
              .is_string = false, .logic = std::move(stored), .runtime_hvl_kind = res_hk};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec) {
            EvalVal old_v = EvalExpr(design, state, *node.operand, locals, now, rec_depth);
            const bool is_inc =
                (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc);
            const bool is_post =
                (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPostDec);
            const Logic4 one = Logic4::FromU64(old_v.logic.Width(), 1u, old_v.logic.IsSigned());
            Logic4 new_l =
                EvalBinary(is_inc ? ir::IrBinaryOp::kAdd : ir::IrBinaryOp::kSub, old_v.logic, one);
            if (node.incdec_lval != nullptr && mut_state_for_calls_ != nullptr) {
              std::vector<Logic4> fallback_locs;
              std::vector<Logic4>* target_locs = caller_locals_for_calls_;
              if (target_locs == nullptr) {
                fallback_locs = locals;
                target_locs = &fallback_locs;
              }
              CommitBlockingLvalue(design, *mut_state_for_calls_, *node.incdec_lval, new_l,
                                   *target_locs, now, current_proc_);
            } else if (node.incdec_lval != nullptr && caller_locals_for_calls_ != nullptr) {
              if (const auto* ll = std::get_if<ir::LocalLval>(&node.incdec_lval->target))
                WriteLocalLval(*ll, new_l, *caller_locals_for_calls_, design, state, now,
                               rec_depth);
            }
            return scalar(is_post ? std::move(old_v.logic) : std::move(new_l));
          }
          const bool ctx_det =
              (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
               node.op == ir::IrUnaryOp::kBitNot);
          if (ctx_det) {
            const bool dyn_o = ExprHasDynamicTypedLeaf(*node.operand);
            const ExprTypeInfo oi = InferExprTypeInfo(design, *node.operand, locals);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            const std::optional<bool> prop_sg =
                (dyn_o && sg) ? std::nullopt : std::optional<bool>(sg);
            const EvalVal op =
                EvalExpr(design, state, *node.operand, locals, now, rec_depth, w, prop_sg);
            if (op.is_real) {
              const double rv = (node.op == ir::IrUnaryOp::kMinus) ? -op.real_val : op.real_val;
              return real_ev(rv, Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false));
            }
            const uint32_t eff_w = std::max(w, op.logic.Width());
            const bool eff_sg =
                dyn_o ? ((ctx_signed.has_value() && !*ctx_signed) ? false : op.logic.IsSigned())
                      : sg;
            return scalar(EvalUnary(node.op, op.logic.Resize(eff_w, eff_sg)));
          }
          const EvalVal op = EvalExpr(design, state, *node.operand, locals, now, rec_depth);
          return scalar(EvalUnary(node.op, op.logic));
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          const bool is_logical =
              (node.op == ir::IrBinaryOp::kLogAnd || node.op == ir::IrBinaryOp::kLogOr ||
               node.op == ir::IrBinaryOp::kImplies || node.op == ir::IrBinaryOp::kIff);
          const bool is_cmp =
              (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
               node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq ||
               node.op == ir::IrBinaryOp::kWildEq || node.op == ir::IrBinaryOp::kWildNeq ||
               node.op == ir::IrBinaryOp::kLt || node.op == ir::IrBinaryOp::kLe ||
               node.op == ir::IrBinaryOp::kGt || node.op == ir::IrBinaryOp::kGe);
          const bool is_shift_or_pow =
              (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
               node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr ||
               node.op == ir::IrBinaryOp::kPow);
          if (is_logical) {
            const EvalVal l = EvalExpr(design, state, *node.lhs, locals, now, rec_depth);
            // IEEE 1800-2023 §11.4.7: short-circuit evaluation for `&&`, `||`, `->`.
            if (node.op == ir::IrBinaryOp::kLogAnd && l.logic.IsKnown() && !l.logic.IsTrue()) {
              return scalar(Bool1(false));
            }
            if (node.op == ir::IrBinaryOp::kLogOr && l.logic.IsTrue()) {
              return scalar(Bool1(true));
            }
            if (node.op == ir::IrBinaryOp::kImplies && l.logic.IsKnown() && !l.logic.IsTrue()) {
              return scalar(Bool1(true));
            }
            const EvalVal r = EvalExpr(design, state, *node.rhs, locals, now, rec_depth);
            return scalar(EvalBinary(node.op, l.logic, r.logic));
          }
          if (is_shift_or_pow) {
            const bool dyn_l = ExprHasDynamicTypedLeaf(*node.lhs);
            const ExprTypeInfo li = InferExprTypeInfo(design, *node.lhs, locals);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            const std::optional<bool> prop_sg =
                (dyn_l && sg) ? std::nullopt : std::optional<bool>(sg);
            const EvalVal l =
                EvalExpr(design, state, *node.lhs, locals, now, rec_depth, w, prop_sg);
            const EvalVal r = EvalExpr(design, state, *node.rhs, locals, now, rec_depth);
            if (node.op == ir::IrBinaryOp::kPow && (l.is_real || r.is_real)) {
              const double res = std::pow(EvalValAsDouble(l), EvalValAsDouble(r));
              return real_ev(res, Logic4::FromU64(64, std::bit_cast<uint64_t>(res), false));
            }
            const uint32_t eff_w = std::max(w, l.logic.Width());
            const bool eff_sg =
                dyn_l ? ((ctx_signed.has_value() && !*ctx_signed) ? false : l.logic.IsSigned())
                      : sg;
            return scalar(EvalBinary(node.op, l.logic.Resize(eff_w, eff_sg), r.logic));
          }
          const bool dyn_l = ExprHasDynamicTypedLeaf(*node.lhs), dyn_r = ExprHasDynamicTypedLeaf(*node.rhs);
          const bool any_dyn = dyn_l || dyn_r;
          const ExprTypeInfo li = InferExprTypeInfo(design, *node.lhs, locals);
          const ExprTypeInfo ri = InferExprTypeInfo(design, *node.rhs, locals);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          const std::optional<bool> prop_sg = (any_dyn && sg) ? std::nullopt : std::optional<bool>(sg);
          EvalVal l = EvalExpr(design, state, *node.lhs, locals, now, rec_depth, w, prop_sg);
          EvalVal r = EvalExpr(design, state, *node.rhs, locals, now, rec_depth, w, prop_sg);
          uint32_t eff_w_dyn = std::max({w, l.logic.Width(), r.logic.Width()});
          if (any_dyn) AdjustDynamicUnsizedFillPair(*node.lhs, *node.rhs, dyn_l, dyn_r,
                                                    is_cmp ? 0u : ctx_width.value_or(0u), l, r, eff_w_dyn);
          const bool eff_sg_dyn =
              any_dyn ? (is_cmp ? (l.logic.IsSigned() && r.logic.IsSigned())
                                : ((ctx_signed.has_value() && !*ctx_signed)
                                       ? false
                                       : (l.logic.IsSigned() && r.logic.IsSigned())))
                      : sg;
          if (l.is_string && r.is_string) {
            if (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kCaseEq) {
              return scalar(Bool1(l.str == r.str));
            }
            if (node.op == ir::IrBinaryOp::kNeq || node.op == ir::IrBinaryOp::kCaseNeq) {
              return scalar(Bool1(l.str != r.str));
            }
            if (node.op == ir::IrBinaryOp::kLt) {
              return scalar(Bool1(l.str < r.str));
            }
            if (node.op == ir::IrBinaryOp::kLe) {
              return scalar(Bool1(l.str <= r.str));
            }
            if (node.op == ir::IrBinaryOp::kGt) {
              return scalar(Bool1(l.str > r.str));
            }
            if (node.op == ir::IrBinaryOp::kGe) {
              return scalar(Bool1(l.str >= r.str));
            }
          }
          if (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
              node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq) {
            const ir::HvlKind lk = ResolveReceiverHvlKind(design, l, *node.lhs);
            const ir::HvlKind rk = ResolveReceiverHvlKind(design, r, *node.rhs);
            if (auto ceq = EvalContainerEquality(
                    state, node.op, lk, rk, static_cast<uint32_t>(l.logic.ToU64().value_or(0)),
                    static_cast<uint32_t>(r.logic.ToU64().value_or(0)));
                ceq.has_value()) {
              return scalar(std::move(*ceq));
            }
          }
          if (l.is_real || r.is_real) {
            const double ld = EvalValAsDouble(l);
            const double rd = EvalValAsDouble(r);
            switch (node.op) {
              case ir::IrBinaryOp::kAdd:
              case ir::IrBinaryOp::kSub:
              case ir::IrBinaryOp::kMul:
              case ir::IrBinaryOp::kDiv:
              case ir::IrBinaryOp::kPow: {
                double res = 0.0;
                if (node.op == ir::IrBinaryOp::kAdd)
                  res = ld + rd;
                else if (node.op == ir::IrBinaryOp::kSub)
                  res = ld - rd;
                else if (node.op == ir::IrBinaryOp::kMul)
                  res = ld * rd;
                else if (node.op == ir::IrBinaryOp::kPow)
                  res = std::pow(ld, rd);
                else
                  res = (rd != 0.0) ? (ld / rd) : 0.0;
                return real_ev(res, Logic4::FromU64(64, std::bit_cast<uint64_t>(res), false));
              }
              case ir::IrBinaryOp::kEq:
              case ir::IrBinaryOp::kCaseEq:
                return scalar(Bool1(ld == rd));
              case ir::IrBinaryOp::kNeq:
              case ir::IrBinaryOp::kCaseNeq:
                return scalar(Bool1(ld != rd));
              case ir::IrBinaryOp::kLt:
                return scalar(Bool1(ld < rd));
              case ir::IrBinaryOp::kLe:
                return scalar(Bool1(ld <= rd));
              case ir::IrBinaryOp::kGt:
                return scalar(Bool1(ld > rd));
              case ir::IrBinaryOp::kGe:
                return scalar(Bool1(ld >= rd));
              default:
                break;
            }
          }
          return scalar(EvalBinary(node.op, l.logic.Resize(eff_w_dyn, eff_sg_dyn),
                                   r.logic.Resize(eff_w_dyn, eff_sg_dyn)));
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
          const bool dyn_t = ExprHasDynamicTypedLeaf(*node.then_expr), dyn_e = ExprHasDynamicTypedLeaf(*node.else_expr);
          const bool any_dyn = dyn_t || dyn_e;
          const ExprTypeInfo ti = InferExprTypeInfo(design, *node.then_expr, locals);
          const ExprTypeInfo ei = InferExprTypeInfo(design, *node.else_expr, locals);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          const std::optional<bool> prop_sg = (any_dyn && sg) ? std::nullopt : std::optional<bool>(sg);
          if (c.logic.IsTrue() || c.logic.IsKnown()) {
            const bool cond_true = c.logic.IsTrue();
            if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
              owner_kernel_->code_cov_->RecordBranchHit(ActiveCovScope(design), &expr,
                                                        cond_true ? 0u : 1u);
              RecordConditionDecision(design, state, node.cond.get(), cond_true, locals, now,
                                      rec_depth);
            }
            EvalVal res = EvalExpr(design, state, cond_true ? *node.then_expr : *node.else_expr,
                                   locals, now, rec_depth, w, prop_sg);
            if (!res.is_string && !res.is_real) {
              const bool eff_sg =
                  any_dyn
                      ? ((ctx_signed.has_value() && !*ctx_signed)
                             ? false
                             : (res.logic.IsSigned() && (cond_true ? ei.is_signed : ti.is_signed)))
                      : sg;
              res.logic = res.logic.Resize(std::max(w, res.logic.Width()), eff_sg);
            }
            return res;
          }
          EvalVal tv = EvalExpr(design, state, *node.then_expr, locals, now, rec_depth, w, prop_sg);
          EvalVal ev = EvalExpr(design, state, *node.else_expr, locals, now, rec_depth, w, prop_sg);
          const std::optional<ir::HvlKind> merged_hk =
              (tv.runtime_hvl_kind.has_value() && tv.runtime_hvl_kind == ev.runtime_hvl_kind)
                  ? tv.runtime_hvl_kind : std::nullopt;
          uint32_t eff_w = std::max({w, tv.logic.Width(), ev.logic.Width()});
          if (any_dyn) AdjustDynamicUnsizedFillPair(*node.then_expr, *node.else_expr, dyn_t, dyn_e,
                                                    ctx_width.value_or(0u), tv, ev, eff_w);
          const bool eff_sg = any_dyn ? ((ctx_signed.has_value() && !*ctx_signed)
                                             ? false
                                             : (tv.logic.IsSigned() && ev.logic.IsSigned()))
                                      : sg;
          if (ActiveXPropMode(current_proc_) == XPropMode::kXMerge) {
            ++xprop_merges;
            return EvalVal{.is_string = false,
                           .logic = Logic4::AllX(eff_w, eff_sg),
                           .runtime_hvl_kind = merged_hk};
          }
          const Logic4 st = tv.logic.Resize(eff_w, eff_sg);
          const Logic4 se = ev.logic.Resize(eff_w, eff_sg);
          Logic4 out(eff_w, eff_sg);
          for (uint32_t b = 0; b < eff_w; ++b) {
            // IEEE 1800-2023 §11.4.11 Table 11-20: 0/0 -> 0, 1/1 -> 1, all else (incl. Z/Z) -> X.
            const Bit4 bt = st.Bit(b);
            const Bit4 be = se.Bit(b);
            out.SetBit(b, (bt == be && (bt == Bit4::kZero || bt == Bit4::kOne)) ? bt : Bit4::kX);
          }
          return EvalVal{
              .is_string = false, .logic = std::move(out), .runtime_hvl_kind = merged_hk};
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                             std::is_same_v<T, ir::ReplicateIrExpr>) {
          uint32_t rep_count = 1;
          if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            rep_count = node.count;
            if (node.dyn_count != nullptr) {
              const EvalVal cv = EvalExpr(design, state, *node.dyn_count, locals, now, rec_depth);
              const auto count = static_cast<int64_t>(
                  cv.logic.Resize(64, cv.logic.IsSigned()).ToU64().value_or(0));
              rep_count = count > 0 ? static_cast<uint32_t>(std::min<int64_t>(count, 65536)) : 0u;
            }
          }
          // §5.9 and §11.4.12. A string literal has a packed value as well
          // as text. Preserve both without evaluating any operand twice.
          std::vector<EvalVal> evals;
          evals.reserve(node.parts.size());
          // Table 6-9. A mixed literal and integral concatenation is
          // packed. Its numeric operands must never become decimal text.
          bool all_strings = !node.parts.empty();
          uint64_t unit_width = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&p->node);
                rep && rep->count == 0u && !rep->dyn_count) {
              continue;
            }
            EvalVal pv = EvalExpr(design, state, *p, locals, now, rec_depth);
            all_strings = all_strings && pv.is_string;
            unit_width += pv.logic.Width();
            evals.push_back(std::move(pv));
          }
          if (rep_count && unit_width > UINT32_MAX / rep_count) {
            runtime_error =
                Error::Make(ErrorCode::kRuntime, "concatenation exceeds packed width", expr.loc);
            return scalar(Logic4::AllX(1));
          }
          std::string text;
          if (all_strings) {
            std::string unit;
            for (const EvalVal& pv : evals) {
              unit += pv.str;
            }
            text.reserve(unit.size() * rep_count);
            for (uint32_t r = 0; r < rep_count; ++r) {
              text += unit;
            }
          }
          auto cursor = static_cast<uint32_t>(unit_width * rep_count);
          Logic4 out(std::max<uint32_t>(1u, cursor), false);
          for (uint32_t r = 0; r < rep_count; ++r) {
            for (const EvalVal& pv : evals) {
              cursor -= pv.logic.Width();
              for (uint32_t b = 0; b < pv.logic.Width(); ++b) {
                out.SetBit(cursor + b, pv.logic.Bit(b));
              }
            }
          }
          return EvalVal{
              .is_string = all_strings,
              .logic = std::move(out),
              .str = std::move(text),
              .runtime_hvl_kind = all_strings ? ir::HvlKind::kString : ir::HvlKind::kNone};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          const EvalVal idx = EvalExpr(design, state, *node.lsb_expr, locals, now, rec_depth);
          if (!idx.logic.IsKnown()) {
            return scalar(node.four_state ? Logic4::AllX(node.width, node.result_signed)
                                          : Logic4::Zero(node.width, node.result_signed));
          }
          const auto raw_idx =
              static_cast<int64_t>(idx.logic.Resize(64, idx.logic.IsSigned()).ToU64().value_or(0));
          const int64_t adj_idx = AddI64Wrap(raw_idx, static_cast<int64_t>(node.index_offset));
          const int64_t phys_lsb =
              node.raw_zero_based
                  ? adj_idx
                  : (node.base_descending
                         ? SubI64Wrap(adj_idx, static_cast<int64_t>(node.base_lsb))
                         : SubI64Wrap(static_cast<int64_t>(node.base_lsb), adj_idx));
          if (node.width == 1u && !node.tag_check && xprop_overlay_ == nullptr) {
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.base->node); sr != nullptr) {
              const SignalId rs = ResolveActiveSignal(sr->signal);
              if (design.signals[rs.Index()].hvl_kind != ir::HvlKind::kString) {
                if (phys_lsb < 0 ||
                    phys_lsb >= static_cast<int64_t>(design.signals[rs.Index()].width)) {
                  return scalar(node.four_state ? Logic4::AllX(1u, node.result_signed)
                                                : Logic4::Zero(1u, node.result_signed));
                }
                const Bit4 bit = ReadEffectiveBitWithOverlay(state, rs, phys_lsb);
                const uint32_t v = (bit == Bit4::kOne || bit == Bit4::kZ) ? 1u : 0u;
                const uint32_t x = (bit == Bit4::kX || bit == Bit4::kZ) ? 1u : 0u;
                return scalar(Logic4::FromWordPair(1u, node.result_signed, v, x));
              }
            }
          }
          const EvalVal base = EvalExpr(design, state, *node.base, locals, now, rec_depth);
          if (const auto& check = node.tag_check; check && !runtime_error) {
            const auto tag = ExtractSlice(base.logic, check->tag_lsb, check->tag_width, false);
            if (tag.ToU64() != check->expected) {
              runtime_error = Error::Make(
                  ErrorCode::kRuntime,
                  fmt::format("read of inactive tagged union member '{}' (IEEE 1800-2023 §11.9)",
                              check->member),
                  expr.loc);
              return scalar(Logic4::AllX(node.width, node.result_signed));
            }
          }
          Logic4 sl =
              ExtractSlice(base.logic, phys_lsb, node.width, node.result_signed, node.four_state);
          if (node.is_real) {
            const auto rv = std::bit_cast<double>(sl.Resize(64, false).ToU64().value_or(0));
            return real_ev(rv, std::move(sl));
          }
          if (node.is_string) {
            const uint64_t sid = sl.ToU64().value_or(0);
            return EvalVal{.is_string = true,
                           .logic = Logic4::Zero(1),
                           .str = LookupLocalString(sid),
                           .runtime_hvl_kind = ir::HvlKind::kString};
          }
          if (node.hvl_kind != ir::HvlKind::kNone) {
            return EvalVal{.logic = std::move(sl), .runtime_hvl_kind = node.hvl_kind};
          }
          return scalar(std::move(sl));
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::optional<uint32_t> hint =
              (!node.self_determined_operand && node.target_width > 0)
                  ? std::optional<uint32_t>(node.target_width)
                  : std::nullopt;
          EvalVal op = EvalExpr(design, state, *node.operand, locals, now, rec_depth, hint);
          if (node.to_real) {
            const double rv = EvalValAsDouble(op);
            return real_ev(rv, Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false));
          }
          if (node.to_string) {
            if (op.is_string) {
              return EvalVal{.is_string = true,
                             .logic = Logic4::Zero(1),
                             .str = op.str,
                             .runtime_hvl_kind = ir::HvlKind::kString};
            }
            // IEEE 1800-2023 §6.16: `string'(integral)` unpacks MSB-first 8-bit ASCII bytes,
            // skipping 0x00 bytes.
            const uint32_t w = op.logic.Width();
            const uint32_t nbytes = (w + 7u) / 8u;
            std::string out;
            out.reserve(nbytes);
            for (uint32_t bi = nbytes; bi > 0u; --bi) {
              const uint32_t lo = (bi - 1u) * 8u;
              uint8_t ch = 0u;
              for (uint32_t b = 0; b < 8u && (lo + b) < w; ++b) {
                if (op.logic.Bit(lo + b) == Bit4::kOne) {
                  ch |= static_cast<uint8_t>(1u << b);
                }
              }
              if (ch != 0u) {
                out.push_back(static_cast<char>(ch));
              }
            }
            return EvalVal{.is_string = true,
                           .logic = Logic4::Zero(1),
                           .str = std::move(out),
                           .runtime_hvl_kind = ir::HvlKind::kString};
          }
          if (node.to_string_id) {
            const uint64_t sid = InternLocalString(op.str);
            return scalar(Logic4::FromU64(64, sid, false));
          }
          if (op.is_real && !node.to_real && !node.to_string && !node.to_string_id) {
            const uint32_t w = node.target_width > 0 ? node.target_width : 32u;
            const bool sg = node.target_signed.value_or(true);
            if (!std::isfinite(op.real_val)) {
              return scalar(Logic4::Zero(w, sg));
            }
            if (w == 64u && !sg && op.real_val >= 0.0) {
              const uint64_t uv = SafeDoubleToU64(op.real_val);
              return scalar(Logic4::FromU64(w, uv, false));
            }
            const int64_t iv = SafeDoubleToI64(op.real_val);
            return scalar(Logic4::FromI64(w, iv, sg));
          }
          if (node.target_width > 0) {
            const bool sg = node.target_signed.value_or(op.logic.IsSigned());
            Logic4 out = std::move(op.logic).ResizeForAssign(node.target_width, sg);
            if (node.to_two_state) {
              if (!out.IsKnown()) {
                WarnTwoStateXLoss(design, "2-state cast", std::nullopt, std::nullopt, out, now);
              }
              out = out.ToTwoState();
            }
            return scalar(std::move(out));
          }
          const bool sg = node.target_signed.value_or(op.logic.IsSigned());
          Logic4 out = op.logic.Resize(op.logic.Width(), sg);
          if (node.to_two_state) {
            out = out.ToTwoState();
          }
          return scalar(std::move(out));
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          return EvalSysFuncExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          return EvalPureOrMutatingFunc(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::ThisIrExpr>) {
          const uint32_t raw = current_this_.IsValid() ? current_this_.raw : 0u;
          return EvalVal{.is_string = false,
                         .logic = Logic4::FromU64(64, raw, false),
                         .runtime_hvl_kind = ir::HvlKind::kClassObject};
        } else if constexpr (std::is_same_v<T, ir::NullIrExpr>) {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
        } else if constexpr (std::is_same_v<T, ir::DollarIrExpr>) {
          return scalar(Logic4::FromI64(32, queue_last_index, true));
        } else if constexpr (std::is_same_v<T, ir::ScopeHandleIrExpr>) {
          return EvalVal{
              .is_string = false,
              .logic =
                  Logic4::FromU64(64, static_cast<uint64_t>(node.interface_scope.raw) + 1u, false),
              .runtime_hvl_kind = ir::HvlKind::kVirtualInterface,
          };
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          return EvalScopeArrayIndex(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
          return node != nullptr ? EvalHvlNew(design, state, *node, locals, now, rec_depth)
                                 : EvalVal{};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          return node != nullptr ? EvalHvlMethodExpr(design, state, *node, locals, now, rec_depth)
                                 : EvalVal{};
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          return EvalHvlIndexRead(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (!node.clocking_name.empty() ||
              std::holds_alternative<ir::ScopeArrayIndexIrExpr>(node.obj_expr->node)) {
            return EvalClockingOrVifFieldRead(design, state, node, locals, now, rec_depth);
          }
          return EvalObjFieldRead(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::RandomizeIrExpr>>) {
          return node != nullptr ? EvalRandomizeExpr(design, state, *node, locals, now, rec_depth)
                                 : EvalVal{};
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrExpr>) {
          return EvalCrvModeExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
          double pct = 0.0;
          if (owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
            pct = owner_kernel_->coverage_->GetTypeCoverage(node.covergroup_type);
          }
          return real_ev(pct, Logic4::FromU64(64, std::bit_cast<uint64_t>(pct), false));
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          return EvalStreamExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          return EvalArrayMethodExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
          return node != nullptr ? EvalCollectionLit(design, state, *node, locals, now, rec_depth)
                                 : EvalVal{};
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          return EvalInsideExpr(design, state, node, locals, now, rec_depth);
        }
      },
      expr.node);
}

std::optional<uint32_t> Kernel::Impl::EvalArrayLinearIndex(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimArray& arr,
    const std::vector<ir::IrExprPtr>& idx_exprs, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  if (idx_exprs.size() != arr.dims.size()) {
    return std::nullopt;
  }
  uint32_t linear = 0;
  for (size_t d = 0; d < arr.dims.size(); ++d) {
    const EvalVal iv = EvalExpr(design, state, *idx_exprs[d], locals, now, rec_depth);
    if (!iv.logic.IsKnown()) {
      return std::nullopt;
    }
    const auto idx_i64 =
        static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
    const auto norm = arr.NormalizeIndex(d, idx_i64);
    if (!norm.has_value()) {
      return std::nullopt;
    }
    linear = linear * arr.dims[d].count + *norm;
  }
  return linear;
}

void Kernel::Impl::RecordConditionDecision(const ir::SimDesign& design, const StateBuffer& state,
                                           const ir::IrExpr* cond_expr, bool decision_true,
                                           const std::vector<Logic4>& locals, uint64_t now,
                                           uint32_t rec_depth) {
  if (recording_cond_cov_ || cond_expr == nullptr || owner_kernel_ == nullptr ||
      owner_kernel_->code_cov_ == nullptr) {
    return;
  }
  const ScopeId cov_scope = ActiveCovScope(design);
  const auto atoms = owner_kernel_->code_cov_->GetConditionAtoms(cov_scope, cond_expr);
  if (atoms.empty()) {
    return;
  }
  recording_cond_cov_ = true;
  uint32_t bits = 0u;
  uint32_t mask = 0u;
  for (size_t i = 0; i < atoms.size() && i < CodeCoverageCollector::kMaxMcdcAtoms && i < 32u; ++i) {
    if (atoms[i].expr == nullptr || !atoms[i].is_pure) {
      continue;
    }
    const EvalVal av = EvalExpr(design, state, *atoms[i].expr, locals, now, rec_depth + 1u);
    if (av.logic.IsKnown() || av.logic.IsTrue()) {
      mask |= (uint32_t{1} << i);
      if (av.logic.IsTrue()) {
        bits |= (uint32_t{1} << i);
      }
    }
  }
  recording_cond_cov_ = false;
  owner_kernel_->code_cov_->RecordConditionEval(cov_scope, cond_expr, bits, mask, decision_true);
}

}  // namespace svpp::sim
