// =============================================================================
// svpp_sim/src/kernel_pure_eval.cpp — Thread-Local Pure RTL Expression Evaluator
// =============================================================================

/// @file kernel_pure_eval.cpp
/// @brief Side-effect-free RTL expression & gate-primitive evaluator used by
///        both scalar fast paths and multi-threaded `ParallelWavePool` workers.
///
/// Workers read only immutable `SimDesign` + frozen `StateBuffer` and stage
/// results into their thread-local `PureEvalCtx` and 128B-aligned `SimWriteLog`.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "kernel_parallel_internal.hpp"

namespace svpp::sim::detail {

Logic4 ResizeForPureAssign(const Logic4& rhs, uint32_t target_w, bool target_signed) {
  return rhs.ResizeForAssign(target_w, target_signed);
}

PureTypeInfo InferPureTypeInfo(const PureEvalCtx& ctx, const ir::IrExpr& expr) noexcept {
  if (expr.cached_width > 0u) {
    return {.width = expr.cached_width, .is_signed = expr.cached_signed};
  }
  return std::visit(
      [&](const auto& node) -> PureTypeInfo {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return {.width = node.is_unsized_fill ? 1u : node.value.Width(),
                  .is_signed = node.is_unsized_fill ? false : node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.sig_map);
          const ir::SimSignal& s = ctx.design.signals[rs.Index()];
          return {.width = s.width, .is_signed = s.is_signed};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (ctx.local_metas != nullptr && node.slot < ctx.local_metas->size()) {
            const ir::LocalSlotMeta& lm = (*ctx.local_metas)[node.slot];
            return {.width = lm.width, .is_signed = lm.is_signed};
          }
          if (ctx.locals != nullptr && node.slot < ctx.locals->size()) {
            return {.width = (*ctx.locals)[node.slot].Width(),
                    .is_signed = (*ctx.locals)[node.slot].IsSigned()};
          }
          return {.width = node.width, .is_signed = node.is_signed};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ArrayId ra = ir::ResolveTemplateArray(node.array, ctx.arr_map);
          const ir::SimArray& a = ctx.design.arrays[ra.Index()];
          return {.width = a.elem_width, .is_signed = a.elem_signed};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {.width = node.width, .is_signed = node.result_signed};
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint64_t sum = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            sum += InferPureTypeInfo(ctx, *p).width;
          }
          const auto clamped =
              static_cast<uint32_t>(std::min<uint64_t>(sum, std::numeric_limits<uint32_t>::max()));
          return {.width = std::max<uint32_t>(1u, clamped), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.count == 0u && node.dyn_count == nullptr) {
            return {.width = 0u, .is_signed = false};
          }
          uint64_t sum = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            sum += InferPureTypeInfo(ctx, *p).width;
          }
          const uint64_t prod = sum * static_cast<uint64_t>(node.count);
          const auto clamped =
              static_cast<uint32_t>(std::min<uint64_t>(prod, std::numeric_limits<uint32_t>::max()));
          return {.width = std::max<uint32_t>(1u, clamped), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot) {
            return InferPureTypeInfo(ctx, *node.operand);
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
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
              return {.width = 1u, .is_signed = false};
            case ir::IrBinaryOp::kShl:
            case ir::IrBinaryOp::kShr:
            case ir::IrBinaryOp::kAShl:
            case ir::IrBinaryOp::kAShr:
            case ir::IrBinaryOp::kPow:
              return InferPureTypeInfo(ctx, *node.lhs);
            default: {
              const PureTypeInfo li = InferPureTypeInfo(ctx, *node.lhs);
              const PureTypeInfo ri = InferPureTypeInfo(ctx, *node.rhs);
              return {.width = std::max(li.width, ri.width),
                      .is_signed = li.is_signed && ri.is_signed};
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const PureTypeInfo ti = InferPureTypeInfo(ctx, *node.then_expr);
          const PureTypeInfo ei = InferPureTypeInfo(ctx, *node.else_expr);
          return {.width = std::max(ti.width, ei.width), .is_signed = ti.is_signed && ei.is_signed};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const PureTypeInfo inner = InferPureTypeInfo(ctx, *node.operand);
          return {.width = node.target_width > 0u ? node.target_width : inner.width,
                  .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          if (node.kind == ir::SysFuncKind::kSigned && !node.args.empty() &&
              node.args[0] != nullptr) {
            const PureTypeInfo inner = InferPureTypeInfo(ctx, *node.args[0]);
            return {.width = inner.width, .is_signed = true};
          }
          if (node.kind == ir::SysFuncKind::kUnsigned && !node.args.empty() &&
              node.args[0] != nullptr) {
            const PureTypeInfo inner = InferPureTypeInfo(ctx, *node.args[0]);
            return {.width = inner.width, .is_signed = false};
          }
          if (node.kind == ir::SysFuncKind::kOneHot || node.kind == ir::SysFuncKind::kOneHot0 ||
              node.kind == ir::SysFuncKind::kIsUnknown) {
            return {.width = 1u, .is_signed = false};
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          if (node.subprogram_id < ctx.design.subprograms.size()) {
            const ir::SimSubprogram& sub = ctx.design.subprograms[node.subprogram_id];
            if (!sub.returns_void) {
              return {.width = sub.return_width, .is_signed = sub.return_signed};
            }
          }
          return {.width = 1u, .is_signed = false};
        } else {
          return {.width = 32u, .is_signed = false};
        }
      },
      expr.node);
}

std::optional<uint32_t> EvalPureArrayIndex(PureEvalCtx& ctx, const ir::SimArray& arr,
                                           const std::vector<ir::IrExprPtr>& idx_exprs) {
  if (idx_exprs.size() != arr.dims.size()) {
    return std::nullopt;
  }
  uint32_t linear = 0;
  for (size_t d = 0; d < arr.dims.size(); ++d) {
    const Logic4 iv = EvalPureExpr(ctx, *idx_exprs[d]);
    if (!iv.IsKnown()) {
      return std::nullopt;
    }
    const auto idx_i64 = static_cast<int64_t>(iv.Resize(64, iv.IsSigned()).ToU64().value_or(0));
    const auto norm = arr.NormalizeIndex(d, idx_i64);
    if (!norm.has_value()) {
      return std::nullopt;
    }
    linear = linear * arr.dims[d].count + *norm;
  }
  return linear;
}

void StagePureConditionDecision(PureEvalCtx& ctx, const ir::IrExpr* cond_expr, bool decision_true) {
  if (!ctx.record_cov || ctx.code_cov == nullptr || cond_expr == nullptr) {
    return;
  }
  const auto atoms = ctx.code_cov->GetConditionAtoms(ctx.scope, cond_expr);
  if (atoms.empty()) {
    return;
  }
  const bool saved_cov = ctx.record_cov;
  ctx.record_cov = false;
  uint32_t bits = 0u;
  uint32_t mask = 0u;
  for (size_t i = 0; i < atoms.size() && i < CodeCoverageCollector::kMaxMcdcAtoms && i < 32u; ++i) {
    if (atoms[i].expr == nullptr || !atoms[i].is_pure) {
      continue;
    }
    const Logic4 av = EvalPureExpr(ctx, *atoms[i].expr);
    if (av.IsKnown() || av.IsTrue()) {
      mask |= (uint32_t{1} << i);
      if (av.IsTrue()) {
        bits |= (uint32_t{1} << i);
      }
    }
  }
  ctx.record_cov = saved_cov;
  ctx.log.cov_cond_hits.push_back(SimWriteLog::StagedCovCond{.scope = ctx.scope,
                                                             .expr = cond_expr,
                                                             .bits = bits,
                                                             .mask = mask,
                                                             .decision = decision_true});
}

Logic4 EvalPureExpr(PureEvalCtx& ctx, const ir::IrExpr& expr, std::optional<uint32_t> ctx_width,
                    std::optional<bool> ctx_signed) {
  return std::visit(
      [&](const auto& node) -> Logic4 {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          if (node.is_unsized_fill && ctx_width.has_value()) {
            return FillBits(*ctx_width, node.fill_bit);
          }
          return node.value;
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, ctx.sig_map);
          if (!ctx.sig_overlay.empty()) {
            if (const Logic4* ov = ctx.FindOverlay(rs); ov != nullptr) {
              return *ov;
            }
          }
          const auto r = ctx.state.ReadEffective(rs);
          return r.has_value() ? *r : Logic4::AllX(1);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (ctx.locals != nullptr && node.slot < ctx.locals->size()) {
            return (*ctx.locals)[node.slot];
          }
          return Logic4::AllX(node.width, node.is_signed);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ArrayId ra = ir::ResolveTemplateArray(node.array, ctx.arr_map);
          const ir::SimArray& arr = ctx.design.arrays[ra.Index()];
          const auto lin = EvalPureArrayIndex(ctx, arr, node.indices);
          if (!lin.has_value()) {
            return arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                       : Logic4::Zero(arr.elem_width, arr.elem_signed);
          }
          if (ctx.state.IsArrayElemForced(ra, *lin)) [[unlikely]] {
            const auto v = ctx.state.ReadArrayElem(ra, *lin);
            return v.has_value() ? *v : Logic4::AllX(arr.elem_width);
          }
          if (!ctx.arr_overlay.empty()) {
            if (const Logic4* ov = ctx.FindArrayOverlay(ra, *lin); ov != nullptr) {
              return *ov;
            }
          }
          const auto v = ctx.state.ReadArrayElem(ra, *lin);
          return v.has_value() ? *v : Logic4::AllX(arr.elem_width);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          const bool ctx_det =
              (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
               node.op == ir::IrUnaryOp::kBitNot);
          if (ctx_det) {
            const PureTypeInfo oi = InferPureTypeInfo(ctx, *node.operand);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            const Logic4 op = EvalPureExpr(ctx, *node.operand, w, sg);
            const uint32_t eff_w = std::max(w, op.Width());
            return EvalUnary(node.op, op.Resize(eff_w, sg));
          }
          return EvalUnary(node.op, EvalPureExpr(ctx, *node.operand));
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
            const Logic4 l = EvalPureExpr(ctx, *node.lhs);
            if (node.op == ir::IrBinaryOp::kLogAnd && l.IsKnown() && !l.IsTrue()) {
              return Bool1(false);
            }
            if (node.op == ir::IrBinaryOp::kLogOr && l.IsTrue()) {
              return Bool1(true);
            }
            if (node.op == ir::IrBinaryOp::kImplies && l.IsKnown() && !l.IsTrue()) {
              return Bool1(true);
            }
            const Logic4 r = EvalPureExpr(ctx, *node.rhs);
            return EvalBinary(node.op, l, r);
          }
          if (is_shift_or_pow) {
            const PureTypeInfo li = InferPureTypeInfo(ctx, *node.lhs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            const Logic4 l = EvalPureExpr(ctx, *node.lhs, w, sg);
            const Logic4 r = EvalPureExpr(ctx, *node.rhs);
            const uint32_t eff_w = std::max(w, l.Width());
            return EvalBinary(node.op, l.Resize(eff_w, sg), r);
          }
          const PureTypeInfo li = InferPureTypeInfo(ctx, *node.lhs);
          const PureTypeInfo ri = InferPureTypeInfo(ctx, *node.rhs);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          const Logic4 l = EvalPureExpr(ctx, *node.lhs, w, sg);
          const Logic4 r = EvalPureExpr(ctx, *node.rhs, w, sg);
          if (l.Width() == w && l.IsSigned() == sg && r.Width() == w && r.IsSigned() == sg) {
            return EvalBinary(node.op, l, r);
          }
          return EvalBinary(node.op, l.Resize(w, sg), r.Resize(w, sg));
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const Logic4 c = EvalPureExpr(ctx, *node.cond);
          const PureTypeInfo ti = InferPureTypeInfo(ctx, *node.then_expr);
          const PureTypeInfo ei = InferPureTypeInfo(ctx, *node.else_expr);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (c.IsTrue() || c.IsKnown()) {
            const bool cond_true = c.IsTrue();
            if (ctx.record_cov) {
              ctx.log.cov_branch_hits.push_back(SimWriteLog::StagedCovBranch{
                  .scope = ctx.scope, .ir_node = &expr, .arm_index = cond_true ? 0u : 1u});
              StagePureConditionDecision(ctx, node.cond.get(), cond_true);
            }
            const Logic4 res =
                EvalPureExpr(ctx, cond_true ? *node.then_expr : *node.else_expr, w, sg);
            const uint32_t eff_w = std::max(w, res.Width());
            return (res.Width() == eff_w && res.IsSigned() == sg) ? res : res.Resize(eff_w, sg);
          }
          const Logic4 tv = EvalPureExpr(ctx, *node.then_expr, w, sg);
          const Logic4 ev = EvalPureExpr(ctx, *node.else_expr, w, sg);
          const uint32_t eff_w = std::max({w, tv.Width(), ev.Width()});
          if (ctx.xprop_mode == XPropMode::kXMerge) {
            ++ctx.log.xprop_merges;
            return Logic4::AllX(eff_w, sg);
          }
          const Logic4 st = tv.Resize(eff_w, sg);
          const Logic4 se = ev.Resize(eff_w, sg);
          Logic4 out(eff_w, sg);
          for (uint32_t b = 0; b < eff_w; ++b) {
            const Bit4 bt = st.Bit(b);
            const Bit4 be = se.Bit(b);
            out.SetBit(b, (bt == be && (bt == Bit4::kZero || bt == Bit4::kOne)) ? bt : Bit4::kX);
          }
          return out;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          std::vector<Logic4> parts;
          parts.reserve(node.parts.size());
          uint64_t total_w = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&p->node); rep != nullptr) {
              if (rep->count == 0u && rep->dyn_count == nullptr) {
                continue;
              }
              if (rep->dyn_count != nullptr) {
                const Logic4 cv = EvalPureExpr(ctx, *rep->dyn_count);
                const auto sc =
                    static_cast<int64_t>(cv.Resize(64, cv.IsSigned()).ToU64().value_or(0));
                if (sc <= 0) {
                  continue;
                }
              }
            }
            Logic4 pv = EvalPureExpr(ctx, *p);
            total_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          if (total_w > std::numeric_limits<uint32_t>::max()) {
            ctx.log.worker_error = std::make_pair(
                ctx.pid,
                Error::Make(ErrorCode::kRuntime, "concatenation exceeds packed width", expr.loc));
            return Logic4::AllX(1);
          }
          const auto total_u32 = static_cast<uint32_t>(total_w);
          Logic4 out(std::max<uint32_t>(1u, total_u32), false);
          uint32_t cursor = total_u32;
          for (const Logic4& pv : parts) {
            cursor -= pv.Width();
            for (uint32_t b = 0; b < pv.Width(); ++b) {
              out.SetBit(cursor + b, pv.Bit(b));
            }
          }
          return out;
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          uint32_t rep_count = node.count;
          if (node.dyn_count != nullptr) {
            const Logic4 cv = EvalPureExpr(ctx, *node.dyn_count);
            const auto signed_c =
                static_cast<int64_t>(cv.Resize(64, cv.IsSigned()).ToU64().value_or(0));
            rep_count =
                (signed_c > 0) ? static_cast<uint32_t>(std::min<int64_t>(signed_c, 65536)) : 0u;
          }
          std::vector<Logic4> parts;
          parts.reserve(node.parts.size());
          uint64_t unit_w = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            Logic4 pv = EvalPureExpr(ctx, *p);
            unit_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          if (rep_count > 0u && unit_w > (std::numeric_limits<uint32_t>::max() / rep_count)) {
            ctx.log.worker_error = std::make_pair(
                ctx.pid,
                Error::Make(ErrorCode::kRuntime, "replication exceeds packed width", expr.loc));
            return Logic4::AllX(1);
          }
          const auto total_bits = static_cast<uint32_t>(unit_w * rep_count);
          const uint32_t total_w = std::max<uint32_t>(1u, total_bits);
          Logic4 out(total_w, false);
          uint32_t cursor = total_bits;
          for (uint32_t r = 0; r < rep_count; ++r) {
            for (const Logic4& pv : parts) {
              cursor -= pv.Width();
              for (uint32_t b = 0; b < pv.Width(); ++b) {
                out.SetBit(cursor + b, pv.Bit(b));
              }
            }
          }
          return out;
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          const Logic4 idx = EvalPureExpr(ctx, *node.lsb_expr);
          if (!idx.IsKnown()) {
            return node.four_state ? Logic4::AllX(node.width, node.result_signed)
                                   : Logic4::Zero(node.width, node.result_signed);
          }
          const auto raw_idx =
              static_cast<int64_t>(idx.Resize(64, idx.IsSigned()).ToU64().value_or(0));
          const int64_t adj_idx = AddI64Wrap(raw_idx, static_cast<int64_t>(node.index_offset));
          const int64_t phys_lsb =
              node.raw_zero_based
                  ? adj_idx
                  : (node.base_descending
                         ? SubI64Wrap(adj_idx, static_cast<int64_t>(node.base_lsb))
                         : SubI64Wrap(static_cast<int64_t>(node.base_lsb), adj_idx));
          if (node.width == 1u) {
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.base->node); sr != nullptr) {
              const SignalId rs = ir::ResolveTemplateSignal(sr->signal, ctx.sig_map);
              if (ctx.sig_overlay.empty() || ctx.FindOverlay(rs) == nullptr) {
                if (phys_lsb < 0 ||
                    phys_lsb >= static_cast<int64_t>(ctx.design.signals[rs.Index()].width)) {
                  return node.four_state ? Logic4::AllX(1u, node.result_signed)
                                         : Logic4::Zero(1u, node.result_signed);
                }
                const Bit4 bit = ctx.state.ReadEffectiveBit(rs, phys_lsb);
                const uint32_t v = (bit == Bit4::kOne || bit == Bit4::kZ) ? 1u : 0u;
                const uint32_t x = (bit == Bit4::kX || bit == Bit4::kZ) ? 1u : 0u;
                return Logic4::FromWordPair(1u, node.result_signed, v, x);
              }
            }
          }
          const Logic4 base = EvalPureExpr(ctx, *node.base);
          return ExtractSlice(base, phys_lsb, node.width, node.result_signed, node.four_state);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::optional<uint32_t> hint =
              (!node.self_determined_operand && node.target_width > 0)
                  ? std::optional<uint32_t>(node.target_width)
                  : std::nullopt;
          Logic4 op = EvalPureExpr(ctx, *node.operand, hint);
          const uint32_t tw = node.target_width > 0 ? node.target_width : op.Width();
          const bool ts = node.target_signed.value_or(op.IsSigned());
          op = std::move(op).ResizeForAssign(tw, ts);
          if (node.to_two_state) {
            op = op.ToTwoState();
          }
          return op;
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          if (node.value == nullptr) {
            return Bool1(false);
          }
          const Logic4 lhs = EvalPureExpr(ctx, *node.value);
          bool saw_unknown = false;
          for (const ir::InsideIrRange& r : node.ranges) {
            if (r.low == nullptr) {
              continue;
            }
            if (r.high == nullptr) {
              const Logic4 pat = EvalPureExpr(ctx, *r.low);
              const Logic4 eq = EvalWildEq(lhs, pat, false);
              if (eq.IsTrue()) {
                return Bool1(true);
              }
              if (eq.HasUnknown()) {
                saw_unknown = true;
              }
            } else if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
              const Logic4 val = EvalPureExpr(ctx, *r.low);
              const Logic4 tol = EvalPureExpr(ctx, *r.high);
              const Logic4 in_r = EvalTolRangeLogic4(lhs, val, tol, r.is_tol_plus_pct);
              if (in_r.IsTrue()) {
                return Bool1(true);
              }
              if (in_r.HasUnknown()) {
                saw_unknown = true;
              }
            } else {
              const Logic4 lo = EvalPureExpr(ctx, *r.low);
              const Logic4 hi = EvalPureExpr(ctx, *r.high);
              const Logic4 in_r = EvalInsideInclusiveRangeLogic4(lhs, lo, hi);
              if (in_r.IsTrue()) {
                return Bool1(true);
              }
              if (in_r.HasUnknown()) {
                saw_unknown = true;
              }
            }
          }
          return saw_unknown ? Bit1(Bit4::kX) : Bool1(false);
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          if (node.args.empty() || node.args[0] == nullptr) {
            return Logic4::AllX(1);
          }
          const Logic4 a = EvalPureExpr(ctx, *node.args[0]);
          switch (node.kind) {
            case ir::SysFuncKind::kSigned:
              return a.Resize(a.Width(), true);
            case ir::SysFuncKind::kUnsigned:
              return a.Resize(a.Width(), false);
            case ir::SysFuncKind::kBits:
              return Logic4::FromU64(32u, a.Width(), true);
            case ir::SysFuncKind::kIsUnknown:
              return Bool1(!a.IsKnown());
            case ir::SysFuncKind::kOneHot:
            case ir::SysFuncKind::kOneHot0:
            case ir::SysFuncKind::kCountOnes: {
              uint32_t ones = 0u;
              for (uint32_t b = 0u; b < a.Width(); ++b) {
                if (a.Bit(b) == Bit4::kOne) {
                  ++ones;
                }
              }
              if (node.kind == ir::SysFuncKind::kCountOnes) {
                return Logic4::FromU64(32u, ones, true);
              }
              return Bool1(node.kind == ir::SysFuncKind::kOneHot ? (ones == 1u) : (ones <= 1u));
            }
            case ir::SysFuncKind::kClog2: {
              const Logic4 clean = a.IsKnown() ? a : a.ToTwoState();
              uint32_t bits = 0u;
              if (clean.Width() <= 64u) {
                const uint64_t v = clean.ToU64().value_or(0u);
                if (v > 1u) {
                  uint64_t x = v - 1u;
                  while (x > 0u) {
                    x >>= 1u;
                    ++bits;
                  }
                }
              } else {
                bool gt_one = false;
                for (uint32_t b = 1u; b < clean.Width(); ++b) {
                  if (clean.Bit(b) == Bit4::kOne) {
                    gt_one = true;
                    break;
                  }
                }
                if (gt_one) {
                  const Logic4 minus_one = EvalBinary(ir::IrBinaryOp::kSub, clean,
                                                      Logic4::FromU64(clean.Width(), 1u, false));
                  for (uint32_t b = clean.Width(); b > 0u; --b) {
                    if (minus_one.Bit(b - 1u) == Bit4::kOne) {
                      bits = b;
                      break;
                    }
                  }
                }
              }
              return Logic4::FromU64(32u, bits, true);
            }
            default:
              return Logic4::AllX(1);
          }
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          if (ctx.log.worker_error.has_value() ||
              node.subprogram_id >= ctx.design.subprograms.size()) {
            return Logic4::AllX(1);
          }
          const ir::SimSubprogram& sub = ctx.design.subprograms[node.subprogram_id];
          if (ctx.max_rec_depth > 0u && ctx.rec_depth >= ctx.max_rec_depth) {
            ctx.log.worker_error = std::make_pair(
                ctx.pid, Error::Make(ErrorCode::kResourceLimit,
                                     fmt::format("recursion depth limit ({}) exceeded in '{}'",
                                                 ctx.max_rec_depth, sub.full_path),
                                     expr.loc));
            return Logic4::AllX(sub.return_width, sub.return_signed);
          }
          std::vector<Logic4> flocs;
          flocs.reserve(sub.locals.size());
          for (const ir::LocalSlotMeta& lm : sub.locals) {
            flocs.push_back(lm.init_val);
          }
          for (size_t i = 0; i < sub.args.size() && i < node.args.size(); ++i) {
            if (node.args[i] == nullptr) {
              continue;
            }
            const uint32_t slot = sub.args[i].local_slot;
            if (slot >= flocs.size()) {
              continue;
            }
            Logic4 av = EvalPureExpr(ctx, *node.args[i], sub.args[i].width);
            if (ctx.log.worker_error.has_value()) {
              return Logic4::AllX(sub.return_width, sub.return_signed);
            }
            av = std::move(av).ResizeForAssign(sub.args[i].width, sub.args[i].is_signed);
            if (!sub.locals[slot].four_state) {
              av = av.ToTwoState();
            }
            flocs[slot] = std::move(av);
          }
          std::vector<Logic4>* const saved_locals = ctx.locals;
          const std::vector<ir::LocalSlotMeta>* const saved_metas = ctx.local_metas;
          const auto saved_sig_map = ctx.sig_map;
          const auto saved_arr_map = ctx.arr_map;
          const uint32_t saved_rec = ctx.rec_depth;
          const uint32_t saved_ret_slot = ctx.return_slot;
          const uint32_t saved_ret_w = ctx.return_width;
          const bool saved_ret_sg = ctx.return_signed;
          const bool saved_ret_4s = ctx.return_4s;
          const bool saved_returned = ctx.func_returned;
          const bool saved_broke = ctx.loop_broke;
          const bool saved_continued = ctx.loop_continued;
          const bool saved_ff_nba = ctx.ff_nba_mode;
          const bool saved_rec_branches = ctx.record_branches;
          const bool saved_rec_cov = ctx.record_cov;
          const bool saved_in_func = ctx.in_pure_func;

          ctx.locals = &flocs;
          ctx.local_metas = &sub.locals;
          ctx.sig_map = {};
          ctx.arr_map = {};
          ctx.rec_depth = saved_rec + 1u;
          ctx.return_slot = sub.return_slot;
          ctx.return_width = sub.return_width;
          ctx.return_signed = sub.return_signed;
          ctx.return_4s = sub.return_four_state;
          ctx.func_returned = false;
          ctx.loop_broke = false;
          ctx.loop_continued = false;
          ctx.ff_nba_mode = false;
          ctx.record_branches = false;
          ctx.record_cov = false;
          ctx.in_pure_func = true;

          for (const ir::IrStmtPtr& st : sub.body) {
            if (st != nullptr) {
              EvalPureStmt(ctx, *st);
            }
            if (ctx.func_returned || ctx.log.worker_error.has_value()) {
              break;
            }
          }

          ctx.locals = saved_locals;
          ctx.local_metas = saved_metas;
          ctx.sig_map = saved_sig_map;
          ctx.arr_map = saved_arr_map;
          ctx.rec_depth = saved_rec;
          ctx.return_slot = saved_ret_slot;
          ctx.return_width = saved_ret_w;
          ctx.return_signed = saved_ret_sg;
          ctx.return_4s = saved_ret_4s;
          ctx.func_returned = saved_returned;
          ctx.loop_broke = saved_broke;
          ctx.loop_continued = saved_continued;
          ctx.ff_nba_mode = saved_ff_nba;
          ctx.record_branches = saved_rec_branches;
          ctx.record_cov = saved_rec_cov;
          ctx.in_pure_func = saved_in_func;

          if (sub.returns_void || sub.return_slot >= flocs.size()) {
            return Logic4::Zero(1);
          }
          Logic4& ret_slot = flocs[sub.return_slot];
          Logic4 rv =
              (ret_slot.Width() == sub.return_width && ret_slot.IsSigned() == sub.return_signed)
                  ? std::move(ret_slot)
                  : ret_slot.Resize(sub.return_width, sub.return_signed);
          if (!sub.return_four_state) {
            rv = rv.ToTwoState();
          }
          return rv;
        } else {
          return Logic4::AllX(1);
        }
      },
      expr.node);
}

Logic4 EvalPureGate(PureEvalCtx& ctx, const ir::GateEvalSpec& spec) {
  const Logic4 d = EvalPureExpr(ctx, *spec.data_expr);
  const uint32_t w = spec.width;
  if (spec.kind == ir::SimGateKind::kBufif1 || spec.kind == ir::SimGateKind::kBufif0 ||
      spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0) {
    const Logic4 c = EvalPureExpr(ctx, *spec.ctrl_expr);
    const bool inv_d =
        (spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0);
    const bool inv_e =
        (spec.kind == ir::SimGateKind::kBufif0 || spec.kind == ir::SimGateKind::kNotif0);
    const bool broadcast_ctrl = (c.Width() == 1u && w > 1u);
    Logic4 out(w, false);
    for (uint32_t b = 0; b < w; ++b) {
      const Bit4 db = (b < d.Width()) ? d.Bit(b) : Bit4::kZero;
      const Bit4 eb = broadcast_ctrl ? c.Bit(0) : ((b < c.Width()) ? c.Bit(b) : Bit4::kZero);
      out.SetBit(b, EvalTriBufBit(db, eb, inv_d, inv_e));
    }
    return out;
  }
  if (spec.kind == ir::SimGateKind::kBuf) {
    return d.Resize(w, false);
  }
  if (spec.kind == ir::SimGateKind::kNot) {
    return d.Resize(w, false).BitNot();
  }
  Logic4 acc = d.Resize(w, false);
  for (const ir::IrExprPtr& ex : spec.extra_inputs) {
    const Logic4 ev = EvalPureExpr(ctx, *ex).Resize(w, false);
    switch (spec.kind) {
      case ir::SimGateKind::kAnd:
      case ir::SimGateKind::kNand:
        acc = acc.BitAnd(ev);
        break;
      case ir::SimGateKind::kOr:
      case ir::SimGateKind::kNor:
        acc = acc.BitOr(ev);
        break;
      case ir::SimGateKind::kXor:
      case ir::SimGateKind::kXnor:
        acc = acc.BitXor(ev);
        break;
      default:
        break;
    }
  }
  if (spec.kind == ir::SimGateKind::kNand || spec.kind == ir::SimGateKind::kNor ||
      spec.kind == ir::SimGateKind::kXnor) {
    acc = acc.BitNot();
  }
  return acc;
}

}  // namespace svpp::sim::detail
