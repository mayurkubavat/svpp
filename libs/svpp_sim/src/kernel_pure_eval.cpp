// =============================================================================
// svpp_sim/src/kernel_pure_eval.cpp — Thread-Local Pure RTL Evaluator
// =============================================================================
// Evaluates side-effect-free continuous assigns, gate primitives, pure
// `always_comb`, and pure NBA-only `always_ff` bodies against a read-only
// `StateBuffer` into 128B-aligned `SimWriteLog` buffers with zero shared
// mutable `Kernel::Impl` state touches.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "kernel_parallel_internal.hpp"

namespace svpp::sim::detail {

namespace {
struct PureTypeInfo {
  uint32_t width = 1u;
  bool is_signed = false;
};

Logic4 ResizeForPureAssign(const Logic4& rhs, uint32_t target_w, bool target_signed) {
  return rhs.Resize(target_w, rhs.IsSigned()).Resize(target_w, target_signed);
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
          const ir::SimSignal& s = ctx.design.signals[node.signal.Index()];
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
          const ir::SimArray& a = ctx.design.arrays[node.array.Index()];
          return {.width = a.elem_width, .is_signed = a.elem_signed};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {.width = node.width, .is_signed = node.result_signed};
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint32_t sum = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            sum += InferPureTypeInfo(ctx, *p).width;
          }
          return {.width = std::max<uint32_t>(1u, sum), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.count == 0u) {
            return {.width = 0u, .is_signed = false};
          }
          uint32_t sum = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            sum += InferPureTypeInfo(ctx, *p).width;
          }
          return {.width = std::max<uint32_t>(1u, sum * node.count), .is_signed = false};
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
        } else {
          return {.width = 32u, .is_signed = false};
        }
      },
      expr.node);
}

Logic4 EvalPureExpr(PureEvalCtx& ctx, const ir::IrExpr& expr,
                    std::optional<uint32_t> ctx_width = std::nullopt,
                    std::optional<bool> ctx_signed = std::nullopt);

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
  const auto atoms = ctx.code_cov->GetConditionAtoms(cond_expr);
  if (atoms.empty()) {
    return;
  }
  const bool saved_cov = ctx.record_cov;
  ctx.record_cov = false;
  uint32_t bits = 0u;
  uint32_t mask = 0u;
  for (size_t i = 0; i < atoms.size() && i < CodeCoverageCollector::kMaxMcdcAtoms; ++i) {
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
  ctx.log.cov_cond_hits.push_back(SimWriteLog::StagedCovCond{
      .expr = cond_expr, .bits = bits, .mask = mask, .decision = decision_true});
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
          if (!ctx.sig_overlay.empty()) {
            if (const Logic4* ov = ctx.FindOverlay(node.signal); ov != nullptr) {
              return *ov;
            }
          }
          const auto r = ctx.state.ReadEffective(node.signal);
          return r.has_value() ? *r : Logic4::AllX(1);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (ctx.locals != nullptr && node.slot < ctx.locals->size()) {
            return (*ctx.locals)[node.slot];
          }
          return Logic4::AllX(node.width, node.is_signed);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ir::SimArray& arr = ctx.design.arrays[node.array.Index()];
          const auto lin = EvalPureArrayIndex(ctx, arr, node.indices);
          if (!lin.has_value()) {
            return arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                       : Logic4::Zero(arr.elem_width, arr.elem_signed);
          }
          if (!ctx.arr_overlay.empty()) {
            if (const Logic4* ov = ctx.FindArrayOverlay(node.array, *lin); ov != nullptr) {
              return *ov;
            }
          }
          const auto v = ctx.state.ReadArrayElem(node.array, *lin);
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
              ctx.log.cov_branch_hits.push_back(
                  SimWriteLog::StagedCovBranch{.ir_node = &expr, .arm_index = cond_true ? 0u : 1u});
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
          uint32_t total_w = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            if (const auto* rep = std::get_if<ir::ReplicateIrExpr>(&p->node);
                rep != nullptr && rep->count == 0u) {
              continue;
            }
            Logic4 pv = EvalPureExpr(ctx, *p);
            total_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          Logic4 out(std::max<uint32_t>(1u, total_w), false);
          uint32_t cursor = total_w;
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
          uint32_t unit_w = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            Logic4 pv = EvalPureExpr(ctx, *p);
            unit_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          const uint32_t total_w = std::max<uint32_t>(1u, unit_w * rep_count);
          Logic4 out(total_w, false);
          uint32_t cursor = unit_w * rep_count;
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
            return Logic4::AllX(node.width, node.result_signed);
          }
          const auto raw_idx =
              static_cast<int64_t>(idx.Resize(64, idx.IsSigned()).ToU64().value_or(0));
          const int64_t adj_idx = raw_idx + static_cast<int64_t>(node.index_offset);
          const int64_t phys_lsb =
              node.raw_zero_based
                  ? adj_idx
                  : (node.base_descending ? (adj_idx - static_cast<int64_t>(node.base_lsb))
                                          : (static_cast<int64_t>(node.base_lsb) - adj_idx));
          if (node.width == 1u) {
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.base->node); sr != nullptr) {
              if (ctx.sig_overlay.empty() || ctx.FindOverlay(sr->signal) == nullptr) {
                const Bit4 bit = ctx.state.ReadEffectiveBit(sr->signal, phys_lsb);
                const uint32_t v = (bit == Bit4::kOne || bit == Bit4::kZ) ? 1u : 0u;
                const uint32_t x = (bit == Bit4::kX || bit == Bit4::kZ) ? 1u : 0u;
                return Logic4::FromWordPair(1u, node.result_signed, v, x);
              }
            }
          }
          const Logic4 base = EvalPureExpr(ctx, *node.base);
          return ExtractSlice(base, phys_lsb, node.width, node.result_signed);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const std::optional<uint32_t> hint =
              node.target_width > 0 ? std::optional<uint32_t>(node.target_width) : std::nullopt;
          Logic4 op = EvalPureExpr(ctx, *node.operand, hint);
          const uint32_t tw = node.target_width > 0 ? node.target_width : op.Width();
          const bool ts = node.target_signed.value_or(op.IsSigned());
          op = op.Resize(tw, ts);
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
            } else {
              const Logic4 lo = EvalPureExpr(ctx, *r.low);
              const Logic4 hi = EvalPureExpr(ctx, *r.high);
              const uint32_t w = std::max({lhs.Width(), lo.Width(), hi.Width()});
              const bool sg_lo = lhs.IsSigned() && lo.IsSigned();
              const bool sg_hi = lhs.IsSigned() && hi.IsSigned();
              const Logic4 ge =
                  EvalBinary(ir::IrBinaryOp::kGe, lhs.Resize(w, sg_lo), lo.Resize(w, sg_lo));
              const Logic4 le =
                  EvalBinary(ir::IrBinaryOp::kLe, lhs.Resize(w, sg_hi), hi.Resize(w, sg_hi));
              const Logic4 in_r = EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le);
              if (in_r.IsTrue()) {
                return Bool1(true);
              }
              if (in_r.HasUnknown()) {
                saw_unknown = true;
              }
            }
          }
          return saw_unknown ? Bit1(Bit4::kX) : Bool1(false);
        } else {
          return Logic4::AllX(1);
        }
      },
      expr.node);
}

void StagePureLvalueWrite(PureEvalCtx& ctx, const ir::IrLvalue& lv, const Logic4& rhs,
                          bool non_blocking) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          if (target.slice.has_value()) {
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const Logic4 iv = EvalPureExpr(ctx, *target.slice->lsb_expr);
              if (!iv.IsKnown()) {
                return;
              }
              lsb = static_cast<int64_t>(iv.Resize(64, iv.IsSigned()).ToU64().value_or(0));
            }
            slice_lsb = lsb;
            slice_w = target.slice->width;
          }
          if (non_blocking) {
            ctx.log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
                .proc = ctx.pid,
                .sig = target.signal,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = rhs,
            });
          } else {
            // Update local overlay so later statements in the same `always_comb` observe it.
            const ir::SimSignal& meta = ctx.design.signals[target.signal.Index()];
            Logic4 full_val;
            if (!slice_lsb.has_value()) {
              full_val = ResizeForPureAssign(rhs, meta.width, meta.is_signed);
            } else {
              const Logic4* prev_ov = ctx.FindOverlay(target.signal);
              Logic4 base =
                  prev_ov != nullptr
                      ? *prev_ov
                      : ctx.state.ReadDriven(target.signal).value_or(Logic4::AllX(meta.width));
              full_val = ApplySliceWrite(base, rhs, *slice_lsb, slice_w);
            }
            if (!meta.four_state) {
              full_val = full_val.ToTwoState();
            }
            ctx.PutOverlay(target.signal, full_val);
            ctx.log.direct_writes.push_back(SimWriteLog::DirectWrite{
                .proc = ctx.pid,
                .sig = target.signal,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = rhs,
            });
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          const ir::SimArray& arr = ctx.design.arrays[target.array.Index()];
          const auto lin = EvalPureArrayIndex(ctx, arr, target.indices);
          if (!lin.has_value()) {
            return;
          }
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          if (target.slice.has_value()) {
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const Logic4 iv = EvalPureExpr(ctx, *target.slice->lsb_expr);
              if (!iv.IsKnown()) {
                return;
              }
              lsb = static_cast<int64_t>(iv.Resize(64, iv.IsSigned()).ToU64().value_or(0));
            }
            slice_lsb = lsb;
            slice_w = target.slice->width;
          }
          if (non_blocking) {
            ctx.log.nba_arr_writes.push_back(SimWriteLog::NbaArrEntry{
                .proc = ctx.pid,
                .arr = target.array,
                .linear_idx = *lin,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = rhs,
            });
          } else {
            Logic4 full_val;
            if (!slice_lsb.has_value()) {
              full_val = ResizeForPureAssign(rhs, arr.elem_width, arr.elem_signed);
            } else {
              const Logic4* prev_ov = ctx.FindArrayOverlay(target.array, *lin);
              Logic4 base = prev_ov != nullptr ? *prev_ov
                                               : ctx.state.ReadArrayElem(target.array, *lin)
                                                     .value_or(Logic4::AllX(arr.elem_width));
              full_val = ApplySliceWrite(base, rhs, *slice_lsb, slice_w);
            }
            if (!arr.elem_four_state) {
              full_val = full_val.ToTwoState();
            }
            ctx.PutArrayOverlay(target.array, *lin, full_val);
            ctx.log.array_writes.push_back(SimWriteLog::ArrayWrite{
                .proc = ctx.pid,
                .arr = target.array,
                .linear_idx = *lin,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = rhs,
            });
          }
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (ctx.locals == nullptr || target.slot >= ctx.locals->size()) {
            return;
          }
          if (!target.slice.has_value()) {
            Logic4 v = ResizeForPureAssign(rhs, target.width, target.is_signed);
            if (!target.four_state) {
              v = v.ToTwoState();
            }
            (*ctx.locals)[target.slot] = std::move(v);
          } else {
            int64_t lsb = target.slice->const_lsb;
            if (target.slice->lsb_expr != nullptr) {
              const Logic4 iv = EvalPureExpr(ctx, *target.slice->lsb_expr);
              if (!iv.IsKnown()) {
                return;
              }
              lsb = static_cast<int64_t>(iv.Resize(64, iv.IsSigned()).ToU64().value_or(0));
            }
            (*ctx.locals)[target.slot] =
                ApplySliceWrite((*ctx.locals)[target.slot], rhs, lsb, target.slice->width);
            if (!target.four_state) {
              (*ctx.locals)[target.slot] = (*ctx.locals)[target.slot].ToTwoState();
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          const Logic4 sized = rhs.Resize(lv.width, false);
          uint32_t cursor = lv.width;
          for (const ir::IrLvalue& part : target.parts) {
            cursor -= part.width;
            const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
            StagePureLvalueWrite(ctx, part, slice, non_blocking);
          }
        }
      },
      lv.target);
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

}  // namespace

void EvalPureStmt(PureEvalCtx& ctx, const ir::IrStmt& stmt) {
  if (ctx.log.worker_error.has_value()) {
    return;
  }
  if (ctx.record_cov && stmt.loc.IsKnown() && !std::holds_alternative<ir::NopStmt>(stmt.node) &&
      !std::holds_alternative<ir::BlockIrStmt>(stmt.node)) {
    const ScopeId sc = (ctx.pid.IsValid() && ctx.pid.Index() < ctx.design.processes.size())
                           ? ctx.design.processes[ctx.pid.Index()].scope
                           : ScopeId::Invalid();
    ctx.log.cov_line_hits.push_back(SimWriteLog::StagedCovLine{.scope = sc, .loc = stmt.loc});
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              EvalPureStmt(ctx, *s);
              if (ctx.log.worker_error.has_value()) {
                return;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          const Logic4 rhs = EvalPureExpr(ctx, *node.rhs, node.lhs.width);
          StagePureLvalueWrite(ctx, node.lhs, rhs, node.non_blocking);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          const Logic4 c = EvalPureExpr(ctx, *node.cond);
          const bool taken = c.IsTrue();
          if (ctx.record_branches) {
            ctx.log.branch_decisions.push_back(SimWriteLog::StagedBranch{
                .proc = ctx.pid,
                .decision =
                    BranchDecision{
                        .time = ctx.now,
                        .delta = ctx.current_delta,
                        .process = ctx.pid,
                        .loc = stmt.loc,
                        .kind = "if",
                        .condition = node.cond_text,
                        .evaluated = c.FormatCompactSv(),
                        .taken = taken,
                        .arm_index = taken ? 0 : (node.else_branch != nullptr ? 1 : -1),
                    },
            });
          }
          if (ctx.record_cov) {
            ctx.log.cov_branch_hits.push_back(
                SimWriteLog::StagedCovBranch{.ir_node = &stmt, .arm_index = taken ? 0u : 1u});
            if (c.IsKnown() || taken) {
              StagePureConditionDecision(ctx, node.cond.get(), taken);
            }
          }
          if (taken) {
            if (node.then_branch != nullptr) {
              EvalPureStmt(ctx, *node.then_branch);
            }
          } else if (node.else_branch != nullptr) {
            EvalPureStmt(ctx, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const PureTypeInfo sel_info = InferPureTypeInfo(ctx, *node.selector);
          uint32_t ctx_w = sel_info.width;
          bool all_signed = sel_info.is_signed;
          for (const ir::CaseIrItem& item : node.items) {
            if (item.is_default) {
              continue;
            }
            for (const ir::IrExprPtr& pat : item.patterns) {
              if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
                  rp != nullptr && rp->value == nullptr) {
                for (const ir::InsideIrRange& r : rp->ranges) {
                  if (r.low != nullptr) {
                    const PureTypeInfo li = InferPureTypeInfo(ctx, *r.low);
                    ctx_w = std::max(ctx_w, li.width);
                    all_signed = all_signed && li.is_signed;
                  }
                  if (r.high != nullptr) {
                    const PureTypeInfo hi = InferPureTypeInfo(ctx, *r.high);
                    ctx_w = std::max(ctx_w, hi.width);
                    all_signed = all_signed && hi.is_signed;
                  }
                }
                continue;
              }
              const PureTypeInfo pi = InferPureTypeInfo(ctx, *pat);
              ctx_w = std::max(ctx_w, pi.width);
              all_signed = all_signed && pi.is_signed;
            }
          }
          Logic4 sel = EvalPureExpr(ctx, *node.selector, ctx_w, all_signed);
          sel = sel.Resize(std::max(ctx_w, sel.Width()), all_signed);

          const ir::IrStmt* chosen = nullptr;
          int32_t matched_arm = -1;
          int32_t matched_item_idx = -1;
          const ir::CaseIrItem* def_item = nullptr;
          int32_t def_item_idx = -1;
          int32_t arm_idx = 0;

          for (size_t ii = 0; ii < node.items.size() && chosen == nullptr; ++ii) {
            const ir::CaseIrItem& item = node.items[ii];
            if (item.is_default) {
              def_item = &item;
              def_item_idx = static_cast<int32_t>(ii);
              continue;
            }
            for (const ir::IrExprPtr& pat : item.patterns) {
              bool eq = false;
              if (node.kind == ir::IrCaseKind::kCaseInside) {
                if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
                    rp != nullptr && rp->value == nullptr) {
                  for (const ir::InsideIrRange& r : rp->ranges) {
                    if (r.low == nullptr || r.high == nullptr) {
                      continue;
                    }
                    const Logic4 lo = EvalPureExpr(ctx, *r.low, ctx_w, all_signed);
                    const Logic4 hi = EvalPureExpr(ctx, *r.high, ctx_w, all_signed);
                    const uint32_t w = std::max({sel.Width(), lo.Width(), hi.Width()});
                    const Logic4 ge = EvalBinary(ir::IrBinaryOp::kGe, sel.Resize(w, all_signed),
                                                 lo.Resize(w, all_signed));
                    const Logic4 le = EvalBinary(ir::IrBinaryOp::kLe, sel.Resize(w, all_signed),
                                                 hi.Resize(w, all_signed));
                    if (EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le).IsTrue()) {
                      eq = true;
                      break;
                    }
                  }
                } else {
                  Logic4 pv = EvalPureExpr(ctx, *pat, ctx_w, all_signed);
                  pv = pv.Resize(std::max(ctx_w, pv.Width()), all_signed);
                  eq = EvalWildEq(sel, pv, false).IsTrue();
                }
              } else {
                Logic4 pv = EvalPureExpr(ctx, *pat, ctx_w, all_signed);
                pv = pv.Resize(std::max(ctx_w, pv.Width()), all_signed);
                if (node.kind == ir::IrCaseKind::kCase) {
                  eq = EvalCaseEq(sel, pv, false).IsTrue();
                } else if (node.kind == ir::IrCaseKind::kCasez) {
                  eq = EvalCaseZEq(sel, pv).IsTrue();
                } else {
                  eq = EvalCaseXEq(sel, pv).IsTrue();
                }
              }
              if (eq) {
                chosen = item.body.get();
                matched_arm = arm_idx;
                matched_item_idx = static_cast<int32_t>(ii);
                break;
              }
            }
            ++arm_idx;
          }
          if (chosen == nullptr && def_item != nullptr) {
            chosen = def_item->body.get();
            matched_arm = -1;
            matched_item_idx = def_item_idx;
          }
          if (ctx.record_cov && matched_item_idx >= 0) {
            ctx.log.cov_branch_hits.push_back(SimWriteLog::StagedCovBranch{
                .ir_node = &stmt, .arm_index = static_cast<uint32_t>(matched_item_idx)});
          }
          if (ctx.record_branches) {
            const char* ckind = "case";
            if (node.kind == ir::IrCaseKind::kCasex) {
              ckind = "casex";
            } else if (node.kind == ir::IrCaseKind::kCasez) {
              ckind = "casez";
            } else if (node.kind == ir::IrCaseKind::kCaseInside) {
              ckind = "case_inside";
            }
            ctx.log.branch_decisions.push_back(SimWriteLog::StagedBranch{
                .proc = ctx.pid,
                .decision =
                    BranchDecision{
                        .time = ctx.now,
                        .delta = ctx.current_delta,
                        .process = ctx.pid,
                        .loc = stmt.loc,
                        .kind = ckind,
                        .condition = node.selector_text,
                        .evaluated = sel.FormatCompactSv(),
                        .taken = chosen != nullptr,
                        .arm_index = matched_arm,
                    },
            });
          }
          if (chosen != nullptr) {
            EvalPureStmt(ctx, *chosen);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& init : node.init) {
            if (init != nullptr) {
              EvalPureStmt(ctx, *init);
              if (ctx.log.worker_error.has_value()) {
                return;
              }
            }
          }
          while (!ctx.log.worker_error.has_value()) {
            if (node.cond != nullptr) {
              const Logic4 fc = EvalPureExpr(ctx, *node.cond);
              const bool ftrue = fc.IsTrue();
              if (ctx.record_cov) {
                ctx.log.cov_branch_hits.push_back(
                    SimWriteLog::StagedCovBranch{.ir_node = &stmt, .arm_index = ftrue ? 0u : 1u});
                if (fc.IsKnown() || ftrue) {
                  StagePureConditionDecision(ctx, node.cond.get(), ftrue);
                }
              }
              if (!ftrue) {
                break;
              }
            } else if (ctx.record_cov) {
              ctx.log.cov_branch_hits.push_back(
                  SimWriteLog::StagedCovBranch{.ir_node = &stmt, .arm_index = 0u});
            }
            ++ctx.loop_iters;
            if (ctx.max_loop_iters > 0u && ctx.loop_iters > ctx.max_loop_iters) {
              ctx.log.worker_error = std::make_pair(
                  ctx.pid,
                  Error::Make(ErrorCode::kWatchdogTimeout,
                              fmt::format("loop iteration limit ({}) exceeded in parallel worker",
                                          ctx.max_loop_iters),
                              stmt.loc));
              return;
            }
            if (node.body != nullptr) {
              EvalPureStmt(ctx, *node.body);
            }
            for (const ir::IrStmtPtr& st : node.step) {
              if (st != nullptr && !ctx.log.worker_error.has_value()) {
                EvalPureStmt(ctx, *st);
              }
            }
          }
        }
      },
      stmt.node);
}

void EvalPureProcessIntoLog(PureEvalCtx& ctx, const ir::SimProcess& proc) {
  ctx.pid = proc.id;
  ctx.sig_overlay.clear();
  ctx.arr_overlay.clear();
  if (proc.kind == ir::SimProcessKind::kGatePrimitive && proc.gate_spec.has_value()) {
    const ir::GateEvalSpec& spec = *proc.gate_spec;
    Logic4 val = EvalPureGate(ctx, spec);
    if (spec.net_target.has_value()) {
      ctx.log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = spec.net_target->net,
          .driver = spec.net_target->driver,
          .value = std::move(val),
      });
    } else if (spec.direct_target.has_value()) {
      StagePureLvalueWrite(ctx, *spec.direct_target, val, false);
    }
    return;
  }
  if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
    if (ctx.record_cov && proc.loc.IsKnown()) {
      ctx.log.cov_line_hits.push_back(
          SimWriteLog::StagedCovLine{.scope = proc.scope, .loc = proc.loc});
    }
    if (proc.cont_net_target.has_value() && proc.cont_rhs != nullptr) {
      Logic4 rv = EvalPureExpr(ctx, *proc.cont_rhs, proc.cont_net_target->width);
      ctx.log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = proc.cont_net_target->net,
          .driver = proc.cont_net_target->driver,
          .value = std::move(rv),
      });
    } else if (proc.body != nullptr) {
      EvalPureStmt(ctx, *proc.body);
    }
    return;
  }
  if (proc.kind == ir::SimProcessKind::kAlwaysComb && proc.body != nullptr) {
    EvalPureStmt(ctx, *proc.body);
  }
}

}  // namespace svpp::sim::detail
