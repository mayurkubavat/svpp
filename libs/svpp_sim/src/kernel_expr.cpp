#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ranges>
#include <sstream>
#include <unordered_set>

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
  return std::visit(
      [&](const auto& node) -> EvalVal {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_real) {
            const auto rv = std::bit_cast<double>(node.value.ToU64().value_or(0));
            return EvalVal{
                .is_string = false, .is_real = true, .real_val = rv, .logic = node.value};
          }
          if (node.is_unsized_fill && ctx_width.has_value()) {
            return EvalVal{.is_string = false, .logic = FillBits(*ctx_width, node.fill_bit)};
          }
          return EvalVal{.is_string = false, .logic = node.value};
        } else if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
          // IEEE 1800-2023 §5.9: Pack ASCII bytes big-endian into `.logic` for byte/vector
          // comparisons (e.g. `s[0] == "+"`, `byte c = "A"`).
          const size_t n = node.value.size();
          if (n == 0u) {
            return EvalVal{.is_string = true, .logic = Logic4::Zero(8, false), .str = node.value};
          }
          if (n > UINT32_MAX / 8u) {
            runtime_error =
                Error::Make(ErrorCode::kRuntime, "string literal exceeds packed width", expr.loc);
            return EvalVal{.logic = Logic4::AllX(1)};
          }
          const auto width = static_cast<uint32_t>(n * 8u);
          if (n <= 8u) {
            uint64_t packed = 0;
            for (const char ch : node.value) {
              packed = (packed << 8u) | static_cast<uint8_t>(ch);
            }
            return EvalVal{.is_string = true,
                           .logic = Logic4::FromU64(width, packed, false),
                           .str = node.value};
          }
          std::vector<uint32_t> words(WordCount(width));
          for (size_t i = 0; i < n; ++i) {
            const auto byte = static_cast<uint8_t>(node.value[n - 1u - i]);
            words[i / 4u] |= static_cast<uint32_t>(byte) << (8u * (i % 4u));
          }
          return EvalVal{.is_string = true,
                         .logic = Logic4::FromPlanes(width, false, std::move(words),
                                                     std::vector<uint32_t>(WordCount(width))),
                         .str = node.value};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const ir::SimSignal& meta = design.signals[node.signal.Index()];
          if (meta.hvl_kind == ir::HvlKind::kString) {
            const std::string& sv = (node.signal.Index() < string_signals.size())
                                        ? string_signals[node.signal.Index()]
                                        : std::string{};
            return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = sv};
          }
          Logic4 lv = Logic4::AllX(1);
          if (xprop_overlay_ != nullptr) {
            if (const auto ov = ReadXPropOverlaySig(node.signal); ov.has_value()) {
              lv = *ov;
            } else {
              const auto r = state.ReadEffective(node.signal);
              lv = r.has_value() ? *r : Logic4::AllX(1);
            }
          } else {
            const auto r = state.ReadEffective(node.signal);
            lv = r.has_value() ? *r : Logic4::AllX(1);
          }
          if (meta.is_real) {
            const auto rv = std::bit_cast<double>(lv.ToU64().value_or(0));
            return EvalVal{
                .is_string = false, .is_real = true, .real_val = rv, .logic = std::move(lv)};
          }
          return EvalVal{.is_string = false, .logic = std::move(lv)};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (active_ref_bindings_ != nullptr && node.slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[node.slot].has_value()) {
            return ReadRefBinding(design, state, *(*active_ref_bindings_)[node.slot], now,
                                  rec_depth + 1);
          }
          if (node.slot < locals.size()) {
            const Logic4& slot_val = ReadLocalSlot(node.slot, locals);
            if (current_local_metas_ != nullptr && node.slot < current_local_metas_->size()) {
              const ir::LocalSlotMeta& lm = (*current_local_metas_)[node.slot];
              if (lm.hvl_kind == ir::HvlKind::kString) {
                const uint64_t sid = slot_val.ToU64().value_or(0);
                return EvalVal{
                    .is_string = true, .logic = Logic4::Zero(1), .str = LookupLocalString(sid)};
              }
              if (lm.is_real) {
                const auto rv = std::bit_cast<double>(slot_val.ToU64().value_or(0));
                return EvalVal{
                    .is_string = false, .is_real = true, .real_val = rv, .logic = slot_val};
              }
            }
            return EvalVal{.is_string = false, .logic = slot_val};
          }
          return EvalVal{.is_string = false, .logic = Logic4::AllX(node.width, node.is_signed)};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ir::SimArray& arr = design.arrays[node.array.Index()];
          const auto lin =
              EvalArrayLinearIndex(design, state, arr, node.indices, locals, now, rec_depth);
          if (!lin.has_value()) {
            return EvalVal{
                .is_string = false,
                .logic = arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                             : Logic4::Zero(arr.elem_width, arr.elem_signed),
            };
          }
          if (xprop_overlay_ != nullptr) {
            if (const auto ov = ReadXPropOverlayArr(node.array, *lin); ov.has_value()) {
              return EvalVal{.is_string = false, .logic = *ov};
            }
          }
          const auto v = state.ReadArrayElem(node.array, *lin);
          return EvalVal{.is_string = false,
                         .logic = v.has_value() ? *v : Logic4::AllX(arr.elem_width)};
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          const auto& lhs = *node.lhs;
          auto rhs = EvalExpr(design, state, *node.rhs, locals, now, rec_depth, lhs.width);
          CoerceAssignRhs(design, lhs, rhs);
          if (std::holds_alternative<ir::StreamIrExpr>(node.rhs->node) &&
              lhs.width > rhs.logic.Width()) {
            rhs.logic = rhs.logic.Resize(lhs.width, false).Shl(lhs.width - rhs.logic.Width());
          }
          auto stored = ResizeForAssign(rhs.logic, lhs.width, lhs.is_signed);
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
          return EvalVal{.is_string = false, .logic = std::move(stored)};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec) {
            const EvalVal old_v = EvalExpr(design, state, *node.operand, locals, now, rec_depth);
            const bool is_inc =
                (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc);
            const bool is_post =
                (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPostDec);
            const uint32_t w = old_v.logic.Width();
            const bool sg = old_v.logic.IsSigned();
            const Logic4 one = Logic4::FromU64(w, 1u, sg);
            const Logic4 new_l =
                EvalBinary(is_inc ? ir::IrBinaryOp::kAdd : ir::IrBinaryOp::kSub, old_v.logic, one);
            if (node.incdec_lval != nullptr && mut_state_for_calls_ != nullptr) {
              std::vector<Logic4> fallback_locs = locals;
              std::vector<Logic4>& target_locs =
                  (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
              CommitBlockingLvalue(design, *mut_state_for_calls_, *node.incdec_lval, new_l,
                                   target_locs, now, current_proc_);
            }
            return EvalVal{.is_string = false, .logic = is_post ? old_v.logic : new_l};
          }
          const bool ctx_det =
              (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
               node.op == ir::IrUnaryOp::kBitNot);
          if (ctx_det) {
            const ExprTypeInfo oi = InferExprTypeInfo(design, *node.operand, locals);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            const EvalVal op =
                EvalExpr(design, state, *node.operand, locals, now, rec_depth, w, sg);
            if (op.is_real) {
              const double rv = (node.op == ir::IrUnaryOp::kMinus) ? -op.real_val : op.real_val;
              return EvalVal{.is_string = false,
                             .is_real = true,
                             .real_val = rv,
                             .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false)};
            }
            const uint32_t eff_w = std::max(w, op.logic.Width());
            return EvalVal{.is_string = false,
                           .logic = EvalUnary(node.op, op.logic.Resize(eff_w, sg))};
          }
          const EvalVal op = EvalExpr(design, state, *node.operand, locals, now, rec_depth);
          return EvalVal{.is_string = false, .logic = EvalUnary(node.op, op.logic)};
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
              return EvalVal{.is_string = false, .logic = Bool1(false)};
            }
            if (node.op == ir::IrBinaryOp::kLogOr && l.logic.IsTrue()) {
              return EvalVal{.is_string = false, .logic = Bool1(true)};
            }
            if (node.op == ir::IrBinaryOp::kImplies && l.logic.IsKnown() && !l.logic.IsTrue()) {
              return EvalVal{.is_string = false, .logic = Bool1(true)};
            }
            const EvalVal r = EvalExpr(design, state, *node.rhs, locals, now, rec_depth);
            return EvalVal{.is_string = false, .logic = EvalBinary(node.op, l.logic, r.logic)};
          }
          if (is_shift_or_pow) {
            const ExprTypeInfo li = InferExprTypeInfo(design, *node.lhs, locals);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            const EvalVal l = EvalExpr(design, state, *node.lhs, locals, now, rec_depth, w, sg);
            const EvalVal r = EvalExpr(design, state, *node.rhs, locals, now, rec_depth);
            if (node.op == ir::IrBinaryOp::kPow && (l.is_real || r.is_real)) {
              const double res = std::pow(EvalValAsDouble(l), EvalValAsDouble(r));
              return EvalVal{.is_string = false,
                             .is_real = true,
                             .real_val = res,
                             .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(res), false)};
            }
            const uint32_t eff_w = std::max(w, l.logic.Width());
            return EvalVal{.is_string = false,
                           .logic = EvalBinary(node.op, l.logic.Resize(eff_w, sg), r.logic)};
          }
          const auto is_dyn_typed = [](const ir::IrExpr& e) -> bool {
            return std::holds_alternative<ir::ObjFieldReadIrExpr>(e.node) ||
                   std::holds_alternative<ir::HvlMethodCallIrExpr>(e.node);
          };
          const bool dyn_l = is_dyn_typed(*node.lhs);
          const bool dyn_r = is_dyn_typed(*node.rhs);
          const ExprTypeInfo li = InferExprTypeInfo(design, *node.lhs, locals);
          const ExprTypeInfo ri = InferExprTypeInfo(design, *node.rhs, locals);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          const EvalVal l = dyn_l
                                ? EvalExpr(design, state, *node.lhs, locals, now, rec_depth)
                                : EvalExpr(design, state, *node.lhs, locals, now, rec_depth, w, sg);
          const EvalVal r = dyn_r
                                ? EvalExpr(design, state, *node.rhs, locals, now, rec_depth)
                                : EvalExpr(design, state, *node.rhs, locals, now, rec_depth, w, sg);
          const uint32_t eff_w_dyn =
              (dyn_l || dyn_r) ? std::max({w, l.logic.Width(), r.logic.Width()}) : w;
          const bool eff_sg_dyn =
              (dyn_l || dyn_r)
                  ? (is_cmp ? (l.logic.IsSigned() && r.logic.IsSigned())
                            : ctx_signed.value_or(l.logic.IsSigned() && r.logic.IsSigned()))
                  : sg;
          if (l.is_string && r.is_string) {
            if (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kCaseEq) {
              return EvalVal{.is_string = false, .logic = Bool1(l.str == r.str)};
            }
            if (node.op == ir::IrBinaryOp::kNeq || node.op == ir::IrBinaryOp::kCaseNeq) {
              return EvalVal{.is_string = false, .logic = Bool1(l.str != r.str)};
            }
          }
          if (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
              node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq) {
            const ir::HvlKind lk = InferReceiverHvlKind(design, *node.lhs);
            const ir::HvlKind rk = InferReceiverHvlKind(design, *node.rhs);
            if (auto ceq = EvalContainerEquality(
                    node.op, lk, rk, static_cast<uint32_t>(l.logic.ToU64().value_or(0)),
                    static_cast<uint32_t>(r.logic.ToU64().value_or(0)));
                ceq.has_value()) {
              return EvalVal{.is_string = false, .logic = std::move(*ceq)};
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
                return EvalVal{.is_string = false,
                               .is_real = true,
                               .real_val = res,
                               .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(res), false)};
              }
              case ir::IrBinaryOp::kEq:
              case ir::IrBinaryOp::kCaseEq:
                return EvalVal{.is_string = false, .logic = Bool1(ld == rd)};
              case ir::IrBinaryOp::kNeq:
              case ir::IrBinaryOp::kCaseNeq:
                return EvalVal{.is_string = false, .logic = Bool1(ld != rd)};
              case ir::IrBinaryOp::kLt:
                return EvalVal{.is_string = false, .logic = Bool1(ld < rd)};
              case ir::IrBinaryOp::kLe:
                return EvalVal{.is_string = false, .logic = Bool1(ld <= rd)};
              case ir::IrBinaryOp::kGt:
                return EvalVal{.is_string = false, .logic = Bool1(ld > rd)};
              case ir::IrBinaryOp::kGe:
                return EvalVal{.is_string = false, .logic = Bool1(ld >= rd)};
              default:
                break;
            }
          }
          return EvalVal{.is_string = false,
                         .logic = EvalBinary(node.op, l.logic.Resize(eff_w_dyn, eff_sg_dyn),
                                             r.logic.Resize(eff_w_dyn, eff_sg_dyn))};
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
          const ExprTypeInfo ti = InferExprTypeInfo(design, *node.then_expr, locals);
          const ExprTypeInfo ei = InferExprTypeInfo(design, *node.else_expr, locals);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (c.logic.IsTrue() || c.logic.IsKnown()) {
            const bool cond_true = c.logic.IsTrue();
            if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
              owner_kernel_->code_cov_->RecordBranchHit(&expr, cond_true ? 0u : 1u);
              RecordConditionDecision(design, state, node.cond.get(), cond_true, locals, now,
                                      rec_depth);
            }
            EvalVal res = EvalExpr(design, state, cond_true ? *node.then_expr : *node.else_expr,
                                   locals, now, rec_depth, w, sg);
            if (!res.is_string && !res.is_real) {
              res.logic = res.logic.Resize(std::max(w, res.logic.Width()), sg);
            }
            return res;
          }
          const EvalVal tv =
              EvalExpr(design, state, *node.then_expr, locals, now, rec_depth, w, sg);
          const EvalVal ev =
              EvalExpr(design, state, *node.else_expr, locals, now, rec_depth, w, sg);
          const uint32_t eff_w = std::max({w, tv.logic.Width(), ev.logic.Width()});
          if (ActiveXPropMode(current_proc_) == XPropMode::kXMerge) {
            ++xprop_merges;
            return EvalVal{.is_string = false, .logic = Logic4::AllX(eff_w, sg)};
          }
          const Logic4 st = tv.logic.Resize(eff_w, sg);
          const Logic4 se = ev.logic.Resize(eff_w, sg);
          Logic4 out(eff_w, sg);
          for (uint32_t b = 0; b < eff_w; ++b) {
            // IEEE 1800-2023 §11.4.11 Table 11-20: 0/0 -> 0, 1/1 -> 1, all else (incl. Z/Z) -> X.
            const Bit4 bt = st.Bit(b);
            const Bit4 be = se.Bit(b);
            out.SetBit(b, (bt == be && (bt == Bit4::kZero || bt == Bit4::kOne)) ? bt : Bit4::kX);
          }
          return EvalVal{.is_string = false, .logic = std::move(out)};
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
            return EvalVal{.logic = Logic4::AllX(1)};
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
          return EvalVal{.is_string = all_strings, .logic = std::move(out), .str = std::move(text)};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          const EvalVal idx = EvalExpr(design, state, *node.lsb_expr, locals, now, rec_depth);
          if (!idx.logic.IsKnown()) {
            return EvalVal{.is_string = false,
                           .logic = Logic4::AllX(node.width, node.result_signed)};
          }
          const auto raw_idx =
              static_cast<int64_t>(idx.logic.Resize(64, idx.logic.IsSigned()).ToU64().value_or(0));
          const int64_t adj_idx = raw_idx + static_cast<int64_t>(node.index_offset);
          const int64_t phys_lsb =
              node.raw_zero_based
                  ? adj_idx
                  : (node.base_descending ? (adj_idx - static_cast<int64_t>(node.base_lsb))
                                          : (static_cast<int64_t>(node.base_lsb) - adj_idx));
          if (node.width == 1u && !node.tag_check) {
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.base->node);
                sr != nullptr &&
                design.signals[sr->signal.Index()].hvl_kind != ir::HvlKind::kString) {
              const Bit4 bit = state.ReadEffectiveBit(sr->signal, phys_lsb);
              const uint32_t v = (bit == Bit4::kOne || bit == Bit4::kZ) ? 1u : 0u;
              const uint32_t x = (bit == Bit4::kX || bit == Bit4::kZ) ? 1u : 0u;
              return EvalVal{
                  .is_string = false,
                  .logic = Logic4::FromWordPair(1u, node.result_signed, v, x),
              };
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
              return EvalVal{.logic = Logic4::AllX(node.width, node.result_signed)};
            }
          }
          Logic4 sl = ExtractSlice(base.logic, phys_lsb, node.width, node.result_signed);
          if (node.is_real) {
            const auto rv = std::bit_cast<double>(sl.Resize(64, false).ToU64().value_or(0));
            return EvalVal{
                .is_string = false,
                .is_real = true,
                .real_val = rv,
                .logic = std::move(sl),
            };
          }
          if (node.is_string) {
            const uint64_t sid = sl.ToU64().value_or(0);
            return EvalVal{
                .is_string = true,
                .logic = Logic4::Zero(1),
                .str = LookupLocalString(sid),
            };
          }
          return EvalVal{
              .is_string = false,
              .logic = std::move(sl),
          };
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::optional<uint32_t> hint =
              node.target_width > 0 ? std::optional<uint32_t>(node.target_width) : std::nullopt;
          const EvalVal op = EvalExpr(design, state, *node.operand, locals, now, rec_depth, hint);
          if (node.to_real) {
            const double rv = EvalValAsDouble(op);
            return EvalVal{.is_string = false,
                           .is_real = true,
                           .real_val = rv,
                           .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false)};
          }
          if (node.to_string_id) {
            const uint64_t sid = InternLocalString(op.str);
            return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, sid, false)};
          }
          if (node.from_real_to_int && op.is_real) {
            const uint32_t w = node.target_width > 0 ? node.target_width : 32u;
            const bool sg = node.target_signed.value_or(true);
            const auto iv = static_cast<int64_t>(std::llround(op.real_val));
            return EvalVal{.is_string = false, .logic = Logic4::FromI64(w, iv, sg)};
          }
          if (node.target_width > 0) {
            const bool sg = node.target_signed.value_or(op.logic.IsSigned());
            Logic4 out = ResizeForAssign(op.logic, node.target_width, sg);
            if (node.to_two_state) {
              if (!out.IsKnown()) {
                WarnTwoStateXLoss(design, "2-state cast", std::nullopt, std::nullopt, out, now);
              }
              out = out.ToTwoState();
            }
            return EvalVal{.is_string = false, .logic = std::move(out)};
          }
          const bool sg = node.target_signed.value_or(op.logic.IsSigned());
          Logic4 out = op.logic.Resize(op.logic.Width(), sg);
          if (node.to_two_state) {
            out = out.ToTwoState();
          }
          return EvalVal{.is_string = false, .logic = std::move(out)};
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          switch (node.kind) {
            case ir::SysFuncKind::kTime: {
              const uint64_t scale = design.timescale.TicksPerUnit();
              const uint64_t t = (scale <= 1u) ? now : ((now + (scale / 2u)) / scale);
              return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, t, false)};
            }
            case ir::SysFuncKind::kStime: {
              const uint64_t scale = design.timescale.TicksPerUnit();
              const uint64_t t = (scale <= 1u) ? now : ((now + (scale / 2u)) / scale);
              return EvalVal{.is_string = false,
                             .logic = Logic4::FromU64(32, t & 0xFFFF'FFFFu, false)};
            }
            case ir::SysFuncKind::kSigned: {
              if (node.args.empty())
                return EvalVal{};
              const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
              return EvalVal{.is_string = false, .logic = a.logic.Resize(a.logic.Width(), true)};
            }
            case ir::SysFuncKind::kUnsigned: {
              if (node.args.empty())
                return EvalVal{};
              const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
              return EvalVal{.is_string = false, .logic = a.logic.Resize(a.logic.Width(), false)};
            }
            case ir::SysFuncKind::kClog2: {
              if (node.args.empty())
                return EvalVal{};
              const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
              const uint64_t v = a.logic.ToU64().value_or(0);
              uint32_t bits = 0;
              if (v > 1u) {
                uint64_t x = v - 1u;
                while (x > 0u) {
                  x >>= 1u;
                  ++bits;
                }
              }
              return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, bits, true)};
            }
            case ir::SysFuncKind::kBits: {
              if (node.args.empty())
                return EvalVal{};
              const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
              const ir::HvlKind hk = InferReceiverHvlKind(design, *node.args[0]);
              if (hk == ir::HvlKind::kQueue) {
                const auto h = static_cast<uint32_t>(a.logic.ToU64().value_or(0));
                if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
                  return EvalVal{
                      .is_string = false,
                      .logic = Logic4::FromU64(32, q->elems.size() * q->elem_width, true)};
                }
              } else if (hk == ir::HvlKind::kDynArray) {
                const auto h = static_cast<uint32_t>(a.logic.ToU64().value_or(0));
                if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
                  return EvalVal{
                      .is_string = false,
                      .logic = Logic4::FromU64(32, da->elems.size() * da->elem_width, true)};
                }
              }
              return EvalVal{.is_string = false,
                             .logic = Logic4::FromU64(32, a.logic.Width(), true)};
            }
            case ir::SysFuncKind::kOneHot:
            case ir::SysFuncKind::kOneHot0:
            case ir::SysFuncKind::kCountOnes: {
              if (node.args.empty())
                return EvalVal{};
              const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
              uint32_t ones = 0;
              for (uint32_t b = 0; b < a.logic.Width(); ++b) {
                if (a.logic.Bit(b) == Bit4::kOne) {
                  ++ones;
                }
              }
              if (node.kind == ir::SysFuncKind::kCountOnes) {
                return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, ones, true)};
              }
              const bool ok = (node.kind == ir::SysFuncKind::kOneHot) ? (ones == 1u) : (ones <= 1u);
              return EvalVal{.is_string = false, .logic = Bool1(ok)};
            }
            case ir::SysFuncKind::kCountBits: {
              if (node.args.size() < 2u) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              const EvalVal val = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
              std::array<bool, 4> match{false, false, false, false};
              for (size_t ci = 1u; ci < node.args.size(); ++ci) {
                const EvalVal cb = EvalExpr(design, state, *node.args[ci], locals, now, rec_depth);
                match[static_cast<size_t>(cb.logic.Bit(0))] = true;
              }
              uint32_t cnt = 0;
              for (uint32_t b = 0; b < val.logic.Width(); ++b) {
                if (match[static_cast<size_t>(val.logic.Bit(b))]) {
                  ++cnt;
                }
              }
              return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, cnt, true)};
            }
            case ir::SysFuncKind::kIsUnknown: {
              if (node.args.empty())
                return EvalVal{.is_string = false, .logic = Bool1(false)};
              const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
              return EvalVal{.is_string = false, .logic = Bool1(!a.logic.IsKnown())};
            }
            case ir::SysFuncKind::kSformatf: {
              ir::DisplayIrStmt fake;
              fake.kind = ir::DisplayKind::kWrite;
              // Format without trailing newline using FormatDisplay logic.
              std::string formatted = FormatDisplayArgs(design, state, node.args, locals, now);
              return EvalVal{
                  .is_string = true, .logic = Logic4::Zero(1), .str = std::move(formatted)};
            }
            case ir::SysFuncKind::kCast: {
              if (node.args.size() < 2u || node.arg_lvals.empty() ||
                  !node.arg_lvals[0].has_value() || mut_state_for_calls_ == nullptr) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              const EvalVal src_v =
                  EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
              std::vector<Logic4> fallback_locs = locals;
              std::vector<Logic4>& target_locs =
                  (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
              const bool ok = PerformCheckedCast(
                  design, *mut_state_for_calls_, *node.arg_lvals[0], src_v.logic,
                  src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt,
                  target_locs, now, current_proc_);
              return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, ok ? 1u : 0u, true)};
            }
            case ir::SysFuncKind::kProcessSelf: {
              const uint64_t ph =
                  current_proc_.IsValid() ? (static_cast<uint64_t>(current_proc_.raw) + 1u) : 0u;
              return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, ph, false)};
            }
            case ir::SysFuncKind::kFopen: {
              if (node.args.empty()) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              const EvalVal pv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
              std::string mode = "w";
              if (node.args.size() >= 2u) {
                const EvalVal mv =
                    EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
                if (mv.is_string && !mv.str.empty()) {
                  mode = mv.str;
                }
              }
              const int32_t fd = ExecFopen(pv.str, mode);
              return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, fd, true)};
            }
            case ir::SysFuncKind::kFseek:
            case ir::SysFuncKind::kFtell:
            case ir::SysFuncKind::kRewind:
            case ir::SysFuncKind::kFgetc:
            case ir::SysFuncKind::kUngetc: {
              std::array<int32_t, 3> args{};
              for (size_t i = 0; i < node.args.size() && i < args.size(); ++i) {
                const auto value =
                    EvalExpr(design, state, *node.args[i], locals, now, rec_depth + 1);
                args[i] = static_cast<int32_t>(value.logic.Resize(32, true).ToU64().value_or(0));
              }
              if (node.kind == ir::SysFuncKind::kUngetc)
                std::swap(args[0], args[1]);
              const int32_t rc = ExecFilePosition(node.kind, args[0], args[1], args[2]);
              return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, rc, true)};
            }
            case ir::SysFuncKind::kCoverageGet:
            case ir::SysFuncKind::kCoverageGetMax:
            case ir::SysFuncKind::kCoverageControl:
            case ir::SysFuncKind::kCoverageSave:
            case ir::SysFuncKind::kCoverageMerge: {
              // §20.14 code metrics are separate from functional covergroup UCIS data.
              // Unsupported persistence requests must never open a design-specified path.
              std::string target;
              std::array<int32_t, 4> values{};
              for (size_t i = 0; i < node.args.size() && i < values.size(); ++i) {
                const auto v = EvalExpr(design, state, *node.args[i], locals, now, rec_depth + 1);
                if (i + 1 == node.args.size())
                  target = v.str;
                values[i] = static_cast<int32_t>(v.logic.ToU64().value_or(0));
              }
              const bool control = node.kind == ir::SysFuncKind::kCoverageControl;
              const bool db = node.kind == ir::SysFuncKind::kCoverageSave ||
                              node.kind == ir::SysFuncKind::kCoverageMerge;
              const int32_t metric = values[control ? 1 : 0];
              const int32_t scope = values[control ? 2 : 1];
              const bool invalid = db || metric < 20 || metric > 23 ||
                                   (scope != 10 && scope != 11) ||
                                   (control && (values[0] < 0 || values[0] > 3));
              const auto status = [](int32_t rc) {
                return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, rc, true)};
              };
              if (invalid)
                return status(-1);
              if (!owner_kernel_ || !owner_kernel_->code_cov_)
                return status(0);
              const auto report = owner_kernel_->code_cov_->BuildReport();
              const auto selected = [&](const std::string& path) {
                if (target == "$root")
                  return true;
                // §40.3.2.1. SV_COV_HIER includes descendants of every
                // matching module instance. SV_COV_MODULE stops at this scope.
                const auto it = design.scope_by_path.find(path);
                if (it == design.scope_by_path.end())
                  return false;
                for (auto id = it->second; id.IsValid();) {
                  const auto& instance = design.scopes[id.Index()];
                  if (instance.full_path == target || instance.module_name == target)
                    return true;
                  if (scope != 11)
                    break;
                  id = instance.parent;
                }
                return false;
              };
              uint64_t total = 0;
              uint64_t covered = 0;
              if (metric == 23) {
                for (const auto& item : report.toggles)
                  if (selected(item.scope)) {
                    total += item.total_bins;
                    covered += item.covered_bins;
                  }
              } else if (metric == 22) {
                for (const auto& item : report.lines)
                  if (selected(item.scope)) {
                    ++total;
                    if (item.hits)
                      ++covered;
                  }
              } else if (metric == 21) {
                for (const auto& item : report.fsms)
                  if (selected(item.scope)) {
                    total += item.total_states;
                    covered += item.covered_states;
                  }
              }
              if (!total)
                return status(0);
              // CHECK reports availability. The collector does not support
              // selectively mutating individual metric counters.
              if (control)
                return status(values[0] == 3 ? 1 : -1);
              const uint64_t n = node.kind == ir::SysFuncKind::kCoverageGetMax ? total : covered;
              return status(n > INT32_MAX ? -2 : static_cast<int32_t>(n));
            }
            case ir::SysFuncKind::kFeof: {
              if (node.args.empty()) {
                return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
              }
              const auto fd = static_cast<int32_t>(
                  EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                      .logic.Resize(32, true)
                      .ToU64()
                      .value_or(0));
              const auto fit = open_files.find(fd);
              const bool at_eof = (fit == open_files.end() || !fit->second->stream.is_open() ||
                                   (!fit->second->pushed &&
                                    fit->second->stream.peek() == std::char_traits<char>::eof()));
              return EvalVal{.is_string = false,
                             .logic = Logic4::FromU64(32, at_eof ? 1u : 0u, true)};
            }
            case ir::SysFuncKind::kFgets: {
              if (node.args.size() < 2u || node.arg_lvals.empty() ||
                  !node.arg_lvals[0].has_value() || mut_state_for_calls_ == nullptr) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              const auto fd = static_cast<int32_t>(
                  EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1)
                      .logic.Resize(32, true)
                      .ToU64()
                      .value_or(0));
              const auto fit = open_files.find(fd);
              if (fit == open_files.end() || !fit->second->stream.is_open()) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              std::string line;
              if (!std::getline(fit->second->stream, line)) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              if (!fit->second->stream.eof()) {
                line.push_back('\n');
              }
              std::vector<Logic4> fallback_locs = locals;
              std::vector<Logic4>& target_locs =
                  (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
              CommitBlockingLvalue(design, *mut_state_for_calls_, *node.arg_lvals[0],
                                   Logic4::Zero(64), target_locs, now, current_proc_,
                                   std::string_view(line));
              return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, line.size(), true)};
            }
            case ir::SysFuncKind::kSscanf:
            case ir::SysFuncKind::kFscanf: {
              if (node.args.size() < 2u) {
                return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, -1, true)};
              }
              auto input = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
              auto fmt_v = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
              // §21.3.4.3 allows packed values for both text and format arguments.
              // Unknown bits terminate scanning before any output is modified.
              const auto scan_text = [](EvalVal& value) {
                if (!value.is_string) {
                  if (!value.logic.IsKnown())
                    return false;
                  const size_t bytes = (static_cast<size_t>(value.logic.Width()) + 7u) / 8u;
                  const auto words = value.logic.ValWords();
                  value.str.reserve(bytes);
                  for (size_t i = bytes; i != 0; --i) {
                    const size_t b = i - 1u;
                    const char ch = static_cast<char>((words[b / 4u] >> (8u * (b % 4u))) & 0xffu);
                    if (ch != 0 || !value.str.empty())
                      value.str.push_back(ch);
                  }
                }
                std::ranges::replace(value.str, '\0', ' ');
                return true;
              };
              if (!scan_text(fmt_v) || (node.kind == ir::SysFuncKind::kSscanf && !scan_text(input)))
                return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, -1, true)};
              std::vector<Logic4> fallback_locs = locals;
              std::vector<Logic4>& target_locs =
                  (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
              if (node.kind == ir::SysFuncKind::kSscanf) {
                std::istringstream stream(std::move(input.str));
                const int32_t n =
                    ExecScan(design, stream, fmt_v.str, node.arg_lvals, 0u, target_locs, now);
                return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, n, true)};
              }
              const auto fd =
                  static_cast<int32_t>(input.logic.Resize(32, true).ToU64().value_or(0));
              const int32_t n =
                  ExecFscanfImpl(design, fd, fmt_v.str, node.arg_lvals, 2u, target_locs, now);
              return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, n, true)};
            }
            case ir::SysFuncKind::kGetCoverage: {
              double pct = 0.0;
              if (owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
                pct = owner_kernel_->coverage_->GetTotalCoverage();
              }
              return EvalVal{
                  .is_string = false,
                  .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true),
              };
            }
            case ir::SysFuncKind::kTestPlusargs: {
              if (node.args.empty() || owner_kernel_ == nullptr) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              const EvalVal pv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
              const bool matched = owner_kernel_->TestPlusarg(pv.str);
              return EvalVal{
                  .is_string = false,
                  .logic = Logic4::FromU64(32, matched ? 1u : 0u, true),
              };
            }
            case ir::SysFuncKind::kValuePlusargs: {
              if (node.args.size() < 2u || owner_kernel_ == nullptr) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              const EvalVal fv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
              const ir::IrLvalue* dst_lv =
                  (node.arg_lvals.size() >= 2u && node.arg_lvals[1].has_value())
                      ? &(*node.arg_lvals[1])
                      : nullptr;
              const uint32_t w = (dst_lv != nullptr) ? dst_lv->width : 32u;
              const bool sg = (dst_lv != nullptr) ? dst_lv->is_signed : true;
              const auto parsed = owner_kernel_->ValuePlusarg(fv.str, w, sg);
              if (!parsed.has_value()) {
                return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
              }
              if (dst_lv != nullptr && mut_state_for_calls_ != nullptr) {
                std::vector<Logic4> fallback_locs = locals;
                std::vector<Logic4>& target_locs = (caller_locals_for_calls_ != nullptr)
                                                       ? *caller_locals_for_calls_
                                                       : fallback_locs;
                CommitBlockingLvalue(design, *mut_state_for_calls_, *dst_lv, parsed->bits,
                                     target_locs, now, current_proc_,
                                     parsed->is_string
                                         ? std::optional<std::string_view>(parsed->str)
                                         : std::nullopt);
              }
              return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
            }
            case ir::SysFuncKind::kRandom:
            case ir::SysFuncKind::kUrandom: {
              // Deterministic per-process SplitMix64 step (IEEE 1800-2023 §9.7 / §18.13.1).
              uint64_t& rng = (node.kind == ir::SysFuncKind::kUrandom)
                                  ? ActivePrngState(current_proc_)
                                  : prng_state;
              if (node.kind == ir::SysFuncKind::kUrandom && !node.args.empty()) {
                const EvalVal sv =
                    EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
                const auto seed = static_cast<int64_t>(
                    sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
                ProcessSrandom(current_proc_, seed);
              }
              uint64_t z = (rng += 0x9E3779B97F4A7C15ULL);
              z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
              z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
              z = z ^ (z >> 31u);
              const bool is_signed = (node.kind == ir::SysFuncKind::kRandom);
              return EvalVal{.is_string = false,
                             .logic = Logic4::FromU64(32, z & 0xFFFF'FFFFu, is_signed)};
            }
            case ir::SysFuncKind::kUrandomRange: {
              uint64_t hi = 0;
              uint64_t lo = 0;
              if (!node.args.empty()) {
                hi = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                         .logic.ToU64()
                         .value_or(0);
              }
              if (node.args.size() >= 2u) {
                lo = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1)
                         .logic.ToU64()
                         .value_or(0);
              }
              if (lo > hi) {
                std::swap(lo, hi);
              }
              uint64_t& rng = ActivePrngState(current_proc_);
              uint64_t z = (rng += 0x9E3779B97F4A7C15ULL);
              z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
              z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
              z = z ^ (z >> 31u);
              const uint64_t span = (hi - lo) + 1u;
              const uint64_t val = (span == 0u) ? z : (lo + (z % span));
              return EvalVal{.is_string = false,
                             .logic = Logic4::FromU64(32, val & 0xFFFF'FFFFu, false)};
            }
            case ir::SysFuncKind::kPast:
            case ir::SysFuncKind::kRose:
            case ir::SysFuncKind::kFell:
            case ir::SysFuncKind::kStable:
            case ir::SysFuncKind::kChanged:
              return EvalSampledValueFunc(design, state, node, locals, now, rec_depth);
            case ir::SysFuncKind::kSeqTriggered: {
              bool matched_now = false;
              if (!node.args.empty() && node.args[0] != nullptr) {
                const EvalVal idv =
                    EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
                const auto mid = static_cast<uint32_t>(idv.logic.ToU64().value_or(UINT32_MAX));
                if (mid < sva_monitors.size() &&
                    sva_monitors[mid].last_event_match_time.has_value() &&
                    *sva_monitors[mid].last_event_match_time == now) {
                  matched_now = true;
                }
              }
              return EvalVal{.is_string = false,
                             .logic = Logic4::FromU64(1, matched_now ? 1u : 0u, false)};
            }
            case ir::SysFuncKind::kRealtime:
            case ir::SysFuncKind::kItor:
            case ir::SysFuncKind::kRtoi:
            case ir::SysFuncKind::kRealToBits:
            case ir::SysFuncKind::kBitsToReal:
            case ir::SysFuncKind::kShortRealToBits:
            case ir::SysFuncKind::kBitsToShortReal:
            case ir::SysFuncKind::kSin:
            case ir::SysFuncKind::kCos:
            case ir::SysFuncKind::kTan:
            case ir::SysFuncKind::kAsin:
            case ir::SysFuncKind::kAcos:
            case ir::SysFuncKind::kAtan:
            case ir::SysFuncKind::kAtan2:
            case ir::SysFuncKind::kSinh:
            case ir::SysFuncKind::kCosh:
            case ir::SysFuncKind::kTanh:
            case ir::SysFuncKind::kAsinh:
            case ir::SysFuncKind::kAcosh:
            case ir::SysFuncKind::kAtanh:
            case ir::SysFuncKind::kExp:
            case ir::SysFuncKind::kLn:
            case ir::SysFuncKind::kLog10:
            case ir::SysFuncKind::kSqrt:
            case ir::SysFuncKind::kPow:
            case ir::SysFuncKind::kFloor:
            case ir::SysFuncKind::kCeil:
            case ir::SysFuncKind::kHypot:
            case ir::SysFuncKind::kDistUniform:
            case ir::SysFuncKind::kDistNormal:
            case ir::SysFuncKind::kDistExponential:
            case ir::SysFuncKind::kDistPoisson:
            case ir::SysFuncKind::kDistChiSquare:
            case ir::SysFuncKind::kDistT:
            case ir::SysFuncKind::kDistErlang:
              return EvalRnmSysFunc(design, state, node, locals, now, rec_depth);
          }
          return EvalVal{};
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          return EvalPureOrMutatingFunc(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::ThisIrExpr>) {
          const uint32_t raw = current_this_.IsValid() ? current_this_.raw : 0u;
          return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, raw, false)};
        } else if constexpr (std::is_same_v<T, ir::NullIrExpr>) {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
        } else if constexpr (std::is_same_v<T, ir::DollarIrExpr>) {
          return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, queue_last_index, true)};
        } else if constexpr (std::is_same_v<T, ir::ScopeHandleIrExpr>) {
          return EvalVal{
              .is_string = false,
              .logic =
                  Logic4::FromU64(64, static_cast<uint64_t>(node.interface_scope.raw) + 1u, false),
          };
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          return EvalScopeArrayIndex(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::HvlNewIrExpr>) {
          return EvalHvlNew(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrExpr>) {
          return EvalHvlMethodExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          return EvalHvlIndexRead(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (!node.clocking_name.empty() ||
              std::holds_alternative<ir::ScopeArrayIndexIrExpr>(node.obj_expr->node)) {
            return EvalClockingOrVifFieldRead(design, state, node, locals, now, rec_depth);
          }
          return EvalObjFieldRead(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrExpr>) {
          return EvalRandomizeExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrExpr>) {
          return EvalCrvModeExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
          double pct = 0.0;
          if (owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
            pct = owner_kernel_->coverage_->GetTypeCoverage(node.covergroup_type);
          }
          return EvalVal{
              .is_string = false,
              .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true),
          };
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          return EvalStreamExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          return EvalArrayMethodExpr(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::CollectionLitIrExpr>) {
          return EvalCollectionLit(design, state, node, locals, now, rec_depth);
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
  const auto atoms = owner_kernel_->code_cov_->GetConditionAtoms(cond_expr);
  if (atoms.empty()) {
    return;
  }
  recording_cond_cov_ = true;
  uint32_t bits = 0u;
  uint32_t mask = 0u;
  for (size_t i = 0; i < atoms.size() && i < CodeCoverageCollector::kMaxMcdcAtoms; ++i) {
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
  owner_kernel_->code_cov_->RecordConditionEval(cond_expr, bits, mask, decision_true);
}

}  // namespace svpp::sim
