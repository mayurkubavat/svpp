// =============================================================================
// kernel_sva_fastpath_expr.cpp — Extended SVA Fastpath Runtime Evaluator
// =============================================================================

/// @file kernel_sva_fastpath_expr.cpp
/// @brief Zero-allocation dense-switch 4-state runtime evaluation for extended
///        concurrent SVA expressions (wide slices, `<= 256b` wide ops, fixed
///        `ArrayReadExpr`, `InsideIrExpr`, pure `SysFuncIrExpr`, `$sampled()`,
///        and 1-cycle `$rose`/`$fell`/`$stable`/`$changed`/`$past`).

#include "kernel_sva_fastpath_expr.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

#include "kernel_fastpath_4s_wide.hpp"

namespace svpp::sim::detail {

namespace {

struct SvaTypeInfo {
  uint32_t width = 1u;
  bool is_signed = false;
};

struct SvaReadFrame {
  const SvaFastEvalEnv& env;
  const StateBuffer* cur_state = nullptr;
  bool cur_has_force = false;
  const SvaSampledSnapshot* snap = nullptr;
};

[[nodiscard]] SvaTypeInfo InferSvaType(const SvaReadFrame& frame, const ir::IrExpr& expr) noexcept {
  if (expr.cached_width > 0u) {
    return {.width = expr.cached_width, .is_signed = expr.cached_signed};
  }
  switch (expr.node.index()) {
    case kExprIdx<ir::ConstExpr>: {
      const auto& node = std::get<kExprIdx<ir::ConstExpr>>(expr.node);
      return {.width = node.is_unsized_fill ? 1u : node.value.Width(),
              .is_signed = node.is_unsized_fill ? false : node.value.IsSigned()};
    }
    case kExprIdx<ir::SignalReadExpr>: {
      const auto& node = std::get<kExprIdx<ir::SignalReadExpr>>(expr.node);
      const ir::SimSignal& s = frame.env.design.signals[node.signal.Index()];
      return {.width = s.width, .is_signed = s.is_signed};
    }
    case kExprIdx<ir::ArrayReadExpr>: {
      const auto& node = std::get<kExprIdx<ir::ArrayReadExpr>>(expr.node);
      const ir::SimArray& a = frame.env.design.arrays[node.array.Index()];
      return {.width = a.elem_width, .is_signed = a.elem_signed};
    }
    case kExprIdx<ir::SliceIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::SliceIrExpr>>(expr.node);
      return {.width = node.width, .is_signed = node.result_signed};
    }
    case kExprIdx<ir::ConcatIrExpr>: {
      uint32_t sum = 0u;
      for (const ir::IrExprPtr& p : std::get<kExprIdx<ir::ConcatIrExpr>>(expr.node).parts) {
        sum += InferSvaType(frame, *p).width;
      }
      return {.width = std::max<uint32_t>(1u, sum), .is_signed = false};
    }
    case kExprIdx<ir::ReplicateIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::ReplicateIrExpr>>(expr.node);
      uint32_t uw = 0u;
      for (const ir::IrExprPtr& p : node.parts) uw += InferSvaType(frame, *p).width;
      return {.width = std::max<uint32_t>(1u, uw * node.count), .is_signed = false};
    }
    case kExprIdx<ir::InsideIrExpr>:
      return {.width = 1u, .is_signed = false};
    case kExprIdx<ir::UnaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::UnaryIrExpr>>(expr.node);
      return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot)
                 ? InferSvaType(frame, *node.operand)
                 : SvaTypeInfo{.width = 1u, .is_signed = false};
    }
    case kExprIdx<ir::BinaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::BinaryIrExpr>>(expr.node);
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
          return InferSvaType(frame, *node.lhs);
        default: {
          const SvaTypeInfo li = InferSvaType(frame, *node.lhs);
          const SvaTypeInfo ri = InferSvaType(frame, *node.rhs);
          return {.width = std::max(li.width, ri.width), .is_signed = li.is_signed && ri.is_signed};
        }
      }
    }
    case kExprIdx<ir::TernaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::TernaryIrExpr>>(expr.node);
      const SvaTypeInfo ti = InferSvaType(frame, *node.then_expr);
      const SvaTypeInfo ei = InferSvaType(frame, *node.else_expr);
      return {.width = std::max(ti.width, ei.width), .is_signed = ti.is_signed && ei.is_signed};
    }
    case kExprIdx<ir::CastIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::CastIrExpr>>(expr.node);
      const SvaTypeInfo inner = InferSvaType(frame, *node.operand);
      return {.width = (node.target_width > 0u) ? node.target_width : inner.width,
              .is_signed = node.target_signed.value_or(inner.is_signed)};
    }
    case kExprIdx<ir::SysFuncIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::SysFuncIrExpr>>(expr.node);
      if ((node.kind == ir::SysFuncKind::kSampled || node.kind == ir::SysFuncKind::kPast) &&
          !node.args.empty() && node.args[0] != nullptr) {
        return InferSvaType(frame, *node.args[0]);
      }
      if (node.kind == ir::SysFuncKind::kSigned && !node.args.empty()) {
        return {.width = InferSvaType(frame, *node.args[0]).width, .is_signed = true};
      }
      if (node.kind == ir::SysFuncKind::kUnsigned && !node.args.empty()) {
        return {.width = InferSvaType(frame, *node.args[0]).width, .is_signed = false};
      }
      if (node.kind == ir::SysFuncKind::kOneHot || node.kind == ir::SysFuncKind::kOneHot0 ||
          node.kind == ir::SysFuncKind::kIsUnknown || node.kind == ir::SysFuncKind::kRose ||
          node.kind == ir::SysFuncKind::kFell || node.kind == ir::SysFuncKind::kStable ||
          node.kind == ir::SysFuncKind::kChanged) {
        return {.width = 1u, .is_signed = false};
      }
      return {.width = 32u, .is_signed = true};
    }
    default:
      return {.width = 32u, .is_signed = false};
  }
}

[[nodiscard]] Fast4Val ReadSignal64(const SvaReadFrame& frame, SignalId sig) noexcept {
  if (frame.snap != nullptr) {
    if (frame.snap->fallback_full != nullptr) {
      const StateBuffer& fs = *frame.snap->fallback_full;
      const SignalLayout& lay = fs.LayoutUnchecked(sig);
      const StateBuffer::WordPair64 wp = fs.HasAnyActiveForce()
                                             ? fs.ReadEffectiveU64Unchecked(sig)
                                             : fs.ReadUnforcedU64Unchecked(sig);
      return MakeFast4(wp.val, wp.xz, lay.width, lay.is_signed);
    }
    if (frame.env.tracked_sig_to_slot != nullptr) {
      if (const auto it = frame.env.tracked_sig_to_slot->find(sig.raw);
          it != frame.env.tracked_sig_to_slot->end() &&
          it->second < frame.snap->signal_vals.size()) {
        return UnpackLogic4ToFast4(frame.snap->signal_vals[it->second]);
      }
    }
  }
  const StateBuffer& st = *frame.cur_state;
  const SignalLayout& lay = st.LayoutUnchecked(sig);
  const StateBuffer::WordPair64 wp =
      frame.cur_has_force ? st.ReadEffectiveU64Unchecked(sig) : st.ReadUnforcedU64Unchecked(sig);
  return MakeFast4(wp.val, wp.xz, lay.width, lay.is_signed);
}

[[nodiscard]] std::pair<uint64_t, uint64_t> ReadSignalSlice64(const SvaReadFrame& frame,
                                                              SignalId sig, uint32_t bit_lo,
                                                              uint32_t w) noexcept {
  auto read_from_buf = [&](const StateBuffer& st, bool has_force) -> std::pair<uint64_t, uint64_t> {
    if (!has_force || !st.IsForced(sig)) {
      const SignalLayout& lay = st.LayoutUnchecked(sig);
      const size_t off = static_cast<size_t>(lay.word_offset);
      return ExtractSlice64FromWords(st.ValWords().data() + off, st.XzWords().data() + off, bit_lo,
                                     w);
    }
    uint64_t rv = 0u, rx = 0u;
    for (uint32_t b = 0u; b < w; ++b) {
      const Bit4 bit = st.ReadEffectiveBit(sig, static_cast<int64_t>(bit_lo + b));
      if (bit == Bit4::kOne || bit == Bit4::kZ) rv |= (uint64_t{1} << b);
      if (bit == Bit4::kX || bit == Bit4::kZ) rx |= (uint64_t{1} << b);
    }
    return {rv, rx};
  };
  if (frame.snap != nullptr) {
    if (frame.snap->fallback_full != nullptr) {
      const StateBuffer& fs = *frame.snap->fallback_full;
      return read_from_buf(fs, fs.HasAnyActiveForce());
    }
    if (frame.env.tracked_sig_to_slot != nullptr) {
      if (const auto it = frame.env.tracked_sig_to_slot->find(sig.raw);
          it != frame.env.tracked_sig_to_slot->end() &&
          it->second < frame.snap->signal_vals.size()) {
        const Logic4& lv = frame.snap->signal_vals[it->second];
        return ExtractSlice64FromWords(lv.ValWords().data(), lv.XzWords().data(), bit_lo, w);
      }
    }
  }
  return read_from_buf(*frame.cur_state, frame.cur_has_force);
}

[[nodiscard]] Fast4Val MakeArrayDefaultElem64(const ir::SimArray& arr) noexcept {
  Fast4Val out =
      ResizeForAssignFast4(UnpackLogic4ToFast4(arr.elem_init), arr.elem_width, arr.elem_signed);
  if (!arr.elem_four_state) {
    out.val &= ~out.xz;
    out.xz = 0u;
  }
  return out;
}

[[nodiscard]] Fast4Val ReadArrayElem64(const SvaReadFrame& frame, ArrayId aid,
                                       uint32_t linear) noexcept {
  const ir::SimArray& arr = frame.env.design.arrays[aid.Index()];
  auto read_from_buf = [&](const StateBuffer& st) -> Fast4Val {
    if (aid.Index() >= st.ArrayCount()) return MakeArrayDefaultElem64(arr);
    const ArrayLayout& lay = st.ArrayLayouts()[aid.Index()];
    if (linear >= lay.elem_count) {
      return lay.four_state ? MakeAllXFast4(lay.elem_width, lay.is_signed)
                            : MakeFast4(0u, 0u, lay.elem_width, lay.is_signed);
    }
    if (st.IsArrayElemForced(aid, linear)) {
      const auto fv = st.ReadArrayElem(aid, linear);
      return fv.has_value() ? UnpackLogic4ToFast4(*fv)
                            : MakeAllXFast4(lay.elem_width, lay.is_signed);
    }
    if (!lay.storage_allocated) {
      const auto dv = st.ReadArrayElemDriven(aid, linear);
      return dv.has_value() ? UnpackLogic4ToFast4(*dv) : MakeArrayDefaultElem64(arr);
    }
    const size_t base = static_cast<size_t>(lay.word_offset) +
                        static_cast<size_t>(linear) * static_cast<size_t>(lay.elem_word_count);
    const auto av = st.ArrayValWords();
    const auto ax = st.ArrayXzWords();
    if (base + lay.elem_word_count <= av.size() && base + lay.elem_word_count <= ax.size()) {
      uint64_t v = static_cast<uint64_t>(av[base]);
      uint64_t x = static_cast<uint64_t>(ax[base]);
      if (lay.elem_word_count == 2u) {
        v |= static_cast<uint64_t>(av[base + 1u]) << 32u;
        x |= static_cast<uint64_t>(ax[base + 1u]) << 32u;
      }
      return MakeFast4(v, x, lay.elem_width, lay.is_signed);
    }
    return MakeArrayDefaultElem64(arr);
  };
  if (frame.snap != nullptr) {
    if (!frame.snap->arrays.empty()) {
      if (const auto it = frame.snap->arrays.find(aid.raw); it != frame.snap->arrays.end()) {
        if (linear < it->second.size()) return UnpackLogic4ToFast4(it->second[linear]);
        return arr.elem_four_state ? MakeAllXFast4(arr.elem_width, arr.elem_signed)
                                   : MakeFast4(0u, 0u, arr.elem_width, arr.elem_signed);
      }
    }
    if (frame.snap->fallback_full != nullptr) return read_from_buf(*frame.snap->fallback_full);
    return MakeArrayDefaultElem64(arr);
  }
  return read_from_buf(*frame.cur_state);
}

[[nodiscard]] Fast4Val EvalPureSysFunc256(ir::SysFuncKind kind, const Fast4Val256& v,
                                          uint32_t countbits_mask) noexcept {
  const uint32_t nw = Fast4_256WordCount(v.width);
  const uint64_t top = Fast4_256TopMask(v.width);
  if (kind == ir::SysFuncKind::kIsUnknown) return MakeBoolFast4(!Fast4_256IsKnown(v));
  if (kind == ir::SysFuncKind::kOneHot || kind == ir::SysFuncKind::kOneHot0 ||
      kind == ir::SysFuncKind::kCountOnes) {
    uint32_t ones = 0u;
    for (uint32_t i = 0u; i < nw; ++i) {
      const uint64_t wm = (i + 1u == nw) ? top : ~uint64_t{0};
      ones += static_cast<uint32_t>(std::popcount((v.aval[i] & ~v.bval[i]) & wm));
    }
    if (kind == ir::SysFuncKind::kCountOnes) return MakeFast4(ones, 0u, 32u, true);
    return MakeBoolFast4(kind == ir::SysFuncKind::kOneHot ? (ones == 1u) : (ones <= 1u));
  }
  if (kind == ir::SysFuncKind::kCountBits) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < nw; ++i) {
      const uint64_t wm = (i + 1u == nw) ? top : ~uint64_t{0};
      uint64_t hit = 0u;
      if ((countbits_mask & 1u) != 0u) hit |= (~v.aval[i] & ~v.bval[i]);
      if ((countbits_mask & 2u) != 0u) hit |= (v.aval[i] & ~v.bval[i]);
      if ((countbits_mask & 4u) != 0u) hit |= (~v.aval[i] & v.bval[i]);
      if ((countbits_mask & 8u) != 0u) hit |= (v.aval[i] & v.bval[i]);
      cnt += static_cast<uint32_t>(std::popcount(hit & wm));
    }
    return MakeFast4(cnt, 0u, 32u, true);
  }
  std::array<uint64_t, 4> clean{};
  for (uint32_t i = 0u; i < nw; ++i) {
    const uint64_t wm = (i + 1u == nw) ? top : ~uint64_t{0};
    clean[i] = (v.aval[i] & ~v.bval[i]) & wm;
  }
  if ((clean[1] | clean[2] | clean[3]) == 0u && clean[0] <= 1u) return MakeFast4(0u, 0u, 32u, true);
  const std::array<uint64_t, 4> m1 = Sub256(clean, std::array<uint64_t, 4>{1u, 0u, 0u, 0u});
  uint32_t bits = 0u;
  for (uint32_t i = nw; i-- > 0u;) {
    if (m1[i] != 0u) {
      bits = i * 64u + (64u - static_cast<uint32_t>(std::countl_zero(m1[i])));
      break;
    }
  }
  return MakeFast4(bits, 0u, 32u, true);
}

[[nodiscard]] Fast4Val EvalSvaFastExprImpl(const SvaReadFrame& frame, const ir::IrExpr& expr,
                                           std::optional<uint32_t> ctx_width = std::nullopt,
                                           std::optional<bool> ctx_signed = std::nullopt) noexcept {
  switch (expr.node.index()) {
    case kExprIdx<ir::ConstExpr>: {
      const auto& node = std::get<kExprIdx<ir::ConstExpr>>(expr.node);
      if (node.is_unsized_fill && ctx_width.has_value()) {
        return MakeFillFast4(*ctx_width, node.fill_bit, false);
      }
      return UnpackLogic4ToFast4(node.value);
    }
    case kExprIdx<ir::SignalReadExpr>:
      return ReadSignal64(frame, std::get<kExprIdx<ir::SignalReadExpr>>(expr.node).signal);
    case kExprIdx<ir::ArrayReadExpr>: {
      const auto& node = std::get<kExprIdx<ir::ArrayReadExpr>>(expr.node);
      const ir::SimArray& arr = frame.env.design.arrays[node.array.Index()];
      uint32_t linear = 0u;
      for (size_t d = 0u; d < arr.dims.size(); ++d) {
        const Fast4Val iv = EvalSvaFastExprImpl(frame, *node.indices[d]);
        if (!Fast4IsKnown(iv)) {
          return arr.elem_four_state ? MakeAllXFast4(arr.elem_width, arr.elem_signed)
                                     : MakeFast4(0u, 0u, arr.elem_width, arr.elem_signed);
        }
        const int64_t idx_i64 =
            iv.is_signed ? Fast4SignExtend64(iv.val, iv.width) : static_cast<int64_t>(iv.val);
        const auto norm = arr.NormalizeIndex(d, idx_i64);
        if (!norm.has_value()) {
          return arr.elem_four_state ? MakeAllXFast4(arr.elem_width, arr.elem_signed)
                                     : MakeFast4(0u, 0u, arr.elem_width, arr.elem_signed);
        }
        linear = linear * arr.dims[d].count + *norm;
      }
      return ReadArrayElem64(frame, node.array, linear);
    }
    case kExprIdx<ir::UnaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::UnaryIrExpr>>(expr.node);
      const SvaTypeInfo oi = InferSvaType(frame, *node.operand);
      if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
          node.op == ir::IrUnaryOp::kBitNot) {
        const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
        const bool sg = ctx_signed.value_or(oi.is_signed);
        const Fast4Val op = EvalSvaFastExprImpl(frame, *node.operand, w, sg);
        const uint32_t eff_w = std::max(w, op.width);
        const Fast4Val rv = ResizeFast4(op, eff_w, sg);
        if (node.op == ir::IrUnaryOp::kPlus) return rv;
        if (node.op == ir::IrUnaryOp::kMinus) {
          return Fast4IsKnown(rv) ? MakeFast4(uint64_t{0} - rv.val, 0u, eff_w, sg)
                                  : MakeAllXFast4(eff_w, sg);
        }
        return MakeFast4(~rv.val & ~rv.xz, rv.xz, eff_w, sg);
      }
      if (oi.width > 64u) {
        bool bailout = false;
        const Fast4Val256 op256 =
            EvalFast4WideExpr(*node.operand, *frame.cur_state, frame.cur_has_force, bailout);
        if (bailout) return MakeAllXFast4(1u, false);
        const Fast4Val256 res = EvalUnarySelfDetFast4_256(node.op, op256);
        return MakeFast4(res.aval[0], res.bval[0], 1u, false);
      }
      return EvalUnarySelfDetFast4(node.op, EvalSvaFastExprImpl(frame, *node.operand));
    }
    case kExprIdx<ir::BinaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::BinaryIrExpr>>(expr.node);
      const SvaTypeInfo li = InferSvaType(frame, *node.lhs);
      const SvaTypeInfo ri = InferSvaType(frame, *node.rhs);
      if (std::max(li.width, ri.width) > 64u) {
        bool bailout = false;
        const Fast4Val256 res =
            EvalFast4WideExpr(expr, *frame.cur_state, frame.cur_has_force, bailout);
        return bailout ? MakeAllXFast4(1u, false) : MakeFast4(res.aval[0], res.bval[0], 1u, false);
      }
      if (node.op == ir::IrBinaryOp::kLogAnd || node.op == ir::IrBinaryOp::kLogOr ||
          node.op == ir::IrBinaryOp::kImplies || node.op == ir::IrBinaryOp::kIff) {
        return EvalLogicalBinaryFast4(node.op, EvalSvaFastExprImpl(frame, *node.lhs),
                                      EvalSvaFastExprImpl(frame, *node.rhs));
      }
      if (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
          node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr) {
        const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
        const bool sg = ctx_signed.value_or(li.is_signed);
        const Fast4Val l = EvalSvaFastExprImpl(frame, *node.lhs, w, sg);
        const Fast4Val r = EvalSvaFastExprImpl(frame, *node.rhs);
        const uint32_t eff_w = std::max(w, l.width);
        return EvalShiftFast4(node.op, ResizeFast4(l, eff_w, sg), r, eff_w, sg);
      }
      const bool is_cmp =
          (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
           node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq ||
           node.op == ir::IrBinaryOp::kWildEq || node.op == ir::IrBinaryOp::kWildNeq ||
           node.op == ir::IrBinaryOp::kLt || node.op == ir::IrBinaryOp::kLe ||
           node.op == ir::IrBinaryOp::kGt || node.op == ir::IrBinaryOp::kGe);
      const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                : std::max({ctx_width.value_or(0u), li.width, ri.width});
      const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                             : ctx_signed.value_or(li.is_signed && ri.is_signed);
      const Fast4Val la = ResizeFast4(EvalSvaFastExprImpl(frame, *node.lhs, w, sg), w, sg);
      const Fast4Val rb = ResizeFast4(EvalSvaFastExprImpl(frame, *node.rhs, w, sg), w, sg);
      if (node.op == ir::IrBinaryOp::kDiv || node.op == ir::IrBinaryOp::kMod) {
        if (!Fast4IsKnown(la) || !Fast4IsKnown(rb)) return MakeAllXFast4(w, sg);
        if (sg) {
          const int64_t sa = Fast4SignExtend64(la.val, w);
          const int64_t sb = Fast4SignExtend64(rb.val, w);
          if (sb == 0) return MakeAllXFast4(w, true);
          if (sa == std::numeric_limits<int64_t>::min() && sb == -1) {
            return (node.op == ir::IrBinaryOp::kDiv) ? MakeFast4(static_cast<uint64_t>(sa), 0u, w, true)
                                                     : MakeFast4(0u, 0u, w, true);
          }
          const int64_t res = (node.op == ir::IrBinaryOp::kDiv) ? (sa / sb) : (sa % sb);
          return MakeFast4(static_cast<uint64_t>(res), 0u, w, true);
        }
        if (rb.val == 0u) return MakeAllXFast4(w, false);
        const uint64_t res = (node.op == ir::IrBinaryOp::kDiv) ? (la.val / rb.val) : (la.val % rb.val);
        return MakeFast4(res, 0u, w, false);
      }
      return is_cmp ? EvalCmpFast4(node.op, la, rb, w, sg)
                    : EvalArithBitFast4(node.op, la, rb, w, sg);
    }
    case kExprIdx<ir::TernaryIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::TernaryIrExpr>>(expr.node);
      const Fast4Val c = EvalSvaFastExprImpl(frame, *node.cond);
      const SvaTypeInfo ti = InferSvaType(frame, *node.then_expr);
      const SvaTypeInfo ei = InferSvaType(frame, *node.else_expr);
      const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
      const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
      if (Fast4IsTrue(c) || Fast4IsKnown(c)) {
        const Fast4Val res =
            EvalSvaFastExprImpl(frame, Fast4IsTrue(c) ? *node.then_expr : *node.else_expr, w, sg);
        return ResizeFast4(res, std::max(w, res.width), sg);
      }
      const Fast4Val tv = EvalSvaFastExprImpl(frame, *node.then_expr, w, sg);
      const Fast4Val ev = EvalSvaFastExprImpl(frame, *node.else_expr, w, sg);
      const uint32_t eff_w = std::max({w, tv.width, ev.width});
      const Fast4Val st = ResizeFast4(tv, eff_w, sg);
      const Fast4Val se = ResizeFast4(ev, eff_w, sg);
      const uint64_t same_known = (~st.xz & ~se.xz) & ~(st.val ^ se.val);
      return MakeFast4(st.val & same_known, ~same_known, eff_w, sg);
    }
    case kExprIdx<ir::SliceIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::SliceIrExpr>>(expr.node);
      const SvaTypeInfo bi = InferSvaType(frame, *node.base);
      if (bi.width > 64u) {
        std::array<const ir::SliceIrExpr*, 16u> chain{};
        size_t len = 0u;
        const ir::IrExpr* cur_base = node.base.get();
        bool same_four_state = true;
        chain[len++] = &node;
        while (cur_base != nullptr && cur_base->node.index() == kExprIdx<ir::SliceIrExpr> &&
               len < chain.size()) {
          const auto& st = std::get<kExprIdx<ir::SliceIrExpr>>(cur_base->node);
          if (st.four_state != node.four_state) {
            same_four_state = false;
            break;
          }
          chain[len++] = &st;
          cur_base = st.base.get();
        }
        if (same_four_state && cur_base != nullptr &&
            cur_base->node.index() == kExprIdx<ir::SignalReadExpr>) {
          const SignalId sig = std::get<kExprIdx<ir::SignalReadExpr>>(cur_base->node).signal;
          const int64_t sig_w = static_cast<int64_t>(frame.env.design.signals[sig.Index()].width);
          int64_t clip_lo = 0, clip_hi = sig_w, cur_off = 0;
          Fast4Val out = node.four_state ? MakeAllXFast4(node.width, node.result_signed)
                                         : MakeFast4(0u, 0u, node.width, node.result_signed);
          for (size_t k = len; k-- > 0u;) {
            const ir::SliceIrExpr* st = chain[k];
            int64_t raw_idx = 0;
            if (st->lsb_expr != nullptr) {
              const Fast4Val idx = EvalSvaFastExprImpl(frame, *st->lsb_expr);
              if (!Fast4IsKnown(idx)) return out;
              raw_idx = idx.is_signed ? Fast4SignExtend64(idx.val, idx.width)
                                      : static_cast<int64_t>(idx.val);
            }
            const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(st->index_offset));
            const int64_t phys_lsb =
                st->raw_zero_based
                    ? adj
                    : (st->base_descending ? SubI64Wrap(adj, static_cast<int64_t>(st->base_lsb))
                                           : SubI64Wrap(static_cast<int64_t>(st->base_lsb), adj));
            const int64_t stage_lo = SaturatingAddI64(cur_off, phys_lsb);
            if (k > 0u) {
              clip_lo = std::max(clip_lo, stage_lo);
              clip_hi = std::max<int64_t>(
                  0, std::min(clip_hi, SaturatingAddI64(stage_lo, static_cast<int64_t>(st->width))));
              if (clip_lo >= clip_hi) return out;
            }
            cur_off = stage_lo;
          }
          if (const auto cl = ClipSliceWrite(cur_off, node.width, clip_lo, clip_hi);
              cl.has_value()) {
            const auto [sv, sx] = ReadSignalSlice64(frame, sig, cl->dst_bit_offset, cl->write_width);
            const uint64_t dm = Fast4Mask64(cl->write_width) << cl->src_bit_offset;
            out.val = (out.val & ~dm) | (sv << cl->src_bit_offset);
            out.xz = (out.xz & ~dm) | (sx << cl->src_bit_offset);
          }
          return out;
        }
        bool bailout = false;
        const Fast4Val256 res =
            EvalFast4WideExpr(expr, *frame.cur_state, frame.cur_has_force, bailout);
        return bailout ? MakeAllXFast4(node.width, node.result_signed)
                       : MakeFast4(res.aval[0], res.bval[0], node.width, node.result_signed);
      }
      int64_t raw_idx = 0;
      if (node.lsb_expr != nullptr) {
        const Fast4Val idx = EvalSvaFastExprImpl(frame, *node.lsb_expr);
        if (!Fast4IsKnown(idx)) {
          return node.four_state ? MakeAllXFast4(node.width, node.result_signed)
                                 : MakeFast4(0u, 0u, node.width, node.result_signed);
        }
        raw_idx =
            idx.is_signed ? Fast4SignExtend64(idx.val, idx.width) : static_cast<int64_t>(idx.val);
      }
      const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(node.index_offset));
      const int64_t phys_lsb =
          node.raw_zero_based
              ? adj
              : (node.base_descending ? SubI64Wrap(adj, static_cast<int64_t>(node.base_lsb))
                                      : SubI64Wrap(static_cast<int64_t>(node.base_lsb), adj));
      const Fast4Val base = EvalSvaFastExprImpl(frame, *node.base);
      Fast4Val out = node.four_state ? MakeAllXFast4(node.width, node.result_signed)
                                     : MakeFast4(0u, 0u, node.width, node.result_signed);
      if (const auto cl =
              ClipSliceWrite(phys_lsb, node.width, 0, static_cast<int64_t>(base.width));
          cl.has_value()) {
        const uint64_t wm = Fast4Mask64(cl->write_width);
        const uint64_t dm = wm << cl->src_bit_offset;
        out.val = (out.val & ~dm) | (((base.val >> cl->dst_bit_offset) & wm) << cl->src_bit_offset);
        out.xz = (out.xz & ~dm) | (((base.xz >> cl->dst_bit_offset) & wm) << cl->src_bit_offset);
      }
      return out;
    }
    case kExprIdx<ir::ConcatIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::ConcatIrExpr>>(expr.node);
      uint64_t ov = 0u, ox = 0u;
      uint32_t total_w = 0u;
      for (const ir::IrExprPtr& p : node.parts) {
        const Fast4Val pv = EvalSvaFastExprImpl(frame, *p);
        if (pv.width >= 64u) {
          ov = pv.val;
          ox = pv.xz;
        } else {
          const uint64_t pm = Fast4Mask64(pv.width);
          ov = (ov << pv.width) | (pv.val & pm);
          ox = (ox << pv.width) | (pv.xz & pm);
        }
        total_w += pv.width;
      }
      return MakeFast4(ov, ox, std::max<uint32_t>(1u, total_w), false);
    }
    case kExprIdx<ir::ReplicateIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::ReplicateIrExpr>>(expr.node);
      uint64_t uv = 0u, ux = 0u;
      uint32_t unit_w = 0u;
      for (const ir::IrExprPtr& p : node.parts) {
        const Fast4Val pv = EvalSvaFastExprImpl(frame, *p);
        if (pv.width >= 64u) {
          uv = pv.val;
          ux = pv.xz;
        } else {
          const uint64_t pm = Fast4Mask64(pv.width);
          uv = (uv << pv.width) | (pv.val & pm);
          ux = (ux << pv.width) | (pv.xz & pm);
        }
        unit_w += pv.width;
      }
      uint64_t ov = 0u, ox = 0u;
      const uint64_t um = Fast4Mask64(unit_w);
      for (uint32_t k = 0u; k < node.count; ++k) {
        ov = (unit_w >= 64u) ? (uv & um) : ((ov << unit_w) | (uv & um));
        ox = (unit_w >= 64u) ? (ux & um) : ((ox << unit_w) | (ux & um));
      }
      return MakeFast4(ov, ox, std::max<uint32_t>(1u, unit_w * node.count), false);
    }
    case kExprIdx<ir::CastIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::CastIrExpr>>(expr.node);
      if (InferSvaType(frame, *node.operand).width > 64u) {
        bool bailout = false;
        const Fast4Val256 res =
            EvalFast4WideExpr(expr, *frame.cur_state, frame.cur_has_force, bailout);
        return bailout ? MakeAllXFast4(1u, false)
                       : MakeFast4(res.aval[0], res.bval[0], res.width, res.is_signed);
      }
      const std::optional<uint32_t> hint =
          (!node.self_determined_operand && node.target_width > 0u)
              ? std::optional<uint32_t>(node.target_width)
              : std::nullopt;
      Fast4Val op = EvalSvaFastExprImpl(frame, *node.operand, hint, std::nullopt);
      const uint32_t tw = (node.target_width > 0u) ? node.target_width : op.width;
      op = ResizeForAssignFast4(op, tw, node.target_signed.value_or(op.is_signed));
      if (node.to_two_state) {
        op.val &= ~op.xz;
        op.xz = 0u;
      }
      return op;
    }
    case kExprIdx<ir::InsideIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::InsideIrExpr>>(expr.node);
      const Fast4Val lhs = EvalSvaFastExprImpl(frame, *node.value);
      bool saw_unknown = false;
      for (const ir::InsideIrRange& r : node.ranges) {
        if (r.low == nullptr) continue;
        if (r.high == nullptr) {
          const Fast4Val pat = EvalSvaFastExprImpl(frame, *r.low);
          const uint32_t w = std::max(lhs.width, pat.width);
          const bool sg = lhs.is_signed && pat.is_signed;
          const Fast4Val eq = EvalCmpFast4(ir::IrBinaryOp::kWildEq, ResizeFast4(lhs, w, sg),
                                           ResizeFast4(pat, w, sg), w, sg);
          if (Fast4IsTrue(eq)) return MakeBoolFast4(true);
          if (!Fast4IsKnown(eq)) saw_unknown = true;
        } else {
          const Fast4Val in_r = EvalInsideRangeFast4(lhs, EvalSvaFastExprImpl(frame, *r.low),
                                                     EvalSvaFastExprImpl(frame, *r.high));
          if (Fast4IsTrue(in_r)) return MakeBoolFast4(true);
          if (!Fast4IsKnown(in_r)) saw_unknown = true;
        }
      }
      return saw_unknown ? MakeBitFast4(Bit4::kX) : MakeBoolFast4(false);
    }
    case kExprIdx<ir::SysFuncIrExpr>: {
      const auto& node = std::get<kExprIdx<ir::SysFuncIrExpr>>(expr.node);
      switch (node.kind) {
        case ir::SysFuncKind::kSampled: {
          const SvaReadFrame pf{.env = frame.env,
                                .cur_state = &frame.env.prep_state,
                                .cur_has_force = frame.env.prep_has_force,
                                .snap = nullptr};
          return EvalSvaFastExprImpl(pf, *node.args[0]);
        }
        case ir::SysFuncKind::kPast: {
          const SvaReadFrame prev_f{
              .env = frame.env,
              .cur_state = node.clock_sig.IsValid() ? &frame.env.prep_state : frame.cur_state,
              .cur_has_force =
                  node.clock_sig.IsValid() ? frame.env.prep_has_force : frame.cur_has_force,
              .snap = frame.env.prev_snap};
          return EvalSvaFastExprImpl(prev_f, *node.args[0]);
        }
        case ir::SysFuncKind::kRose:
        case ir::SysFuncKind::kFell:
        case ir::SysFuncKind::kStable:
        case ir::SysFuncKind::kChanged: {
          const SvaReadFrame cur_f{
              .env = frame.env,
              .cur_state = node.clock_sig.IsValid() ? &frame.env.prep_state : frame.cur_state,
              .cur_has_force =
                  node.clock_sig.IsValid() ? frame.env.prep_has_force : frame.cur_has_force,
              .snap = nullptr};
          SvaReadFrame prev_f = cur_f;
          prev_f.snap = frame.env.prev_snap;
          const Fast4Val cur_v = EvalSvaFastExprImpl(cur_f, *node.args[0]);
          const Fast4Val prev_v = EvalSvaFastExprImpl(prev_f, *node.args[0]);
          if (node.kind == ir::SysFuncKind::kStable || node.kind == ir::SysFuncKind::kChanged) {
            const uint32_t w = std::max(prev_v.width, cur_v.width);
            const bool sg = prev_v.is_signed && cur_v.is_signed;
            const bool eq = Fast4IsTrue(EvalCmpFast4(ir::IrBinaryOp::kCaseEq,
                                                     ResizeFast4(prev_v, w, sg),
                                                     ResizeFast4(cur_v, w, sg), w, sg));
            return MakeBoolFast4(node.kind == ir::SysFuncKind::kStable ? eq : !eq);
          }
          if (node.kind == ir::SysFuncKind::kRose) {
            const bool p1 = ((prev_v.val & 1u) != 0u) && ((prev_v.xz & 1u) == 0u);
            const bool c1 = ((cur_v.val & 1u) != 0u) && ((cur_v.xz & 1u) == 0u);
            return MakeBoolFast4(!p1 && c1);
          }
          const bool p0 = ((prev_v.val & 1u) == 0u) && ((prev_v.xz & 1u) == 0u);
          const bool c0 = ((cur_v.val & 1u) == 0u) && ((cur_v.xz & 1u) == 0u);
          return MakeBoolFast4(!p0 && c0);
        }
        case ir::SysFuncKind::kSigned: {
          Fast4Val a = EvalSvaFastExprImpl(frame, *node.args[0]);
          a.is_signed = true;
          return a;
        }
        case ir::SysFuncKind::kUnsigned: {
          Fast4Val a = EvalSvaFastExprImpl(frame, *node.args[0]);
          a.is_signed = false;
          return a;
        }
        case ir::SysFuncKind::kBits:
          return MakeFast4(InferSvaType(frame, *node.args[0]).width, 0u, 32u, true);
        case ir::SysFuncKind::kOneHot:
        case ir::SysFuncKind::kOneHot0:
        case ir::SysFuncKind::kCountOnes:
        case ir::SysFuncKind::kCountBits:
        case ir::SysFuncKind::kIsUnknown:
        case ir::SysFuncKind::kClog2: {
          uint32_t cb_mask = 0u;
          if (node.kind == ir::SysFuncKind::kCountBits) {
            for (size_t ci = 1u; ci < node.args.size(); ++ci) {
              const Fast4Val cb = EvalSvaFastExprImpl(frame, *node.args[ci]);
              const uint32_t idx = (static_cast<uint32_t>(cb.val & 1u)) |
                                   (static_cast<uint32_t>(cb.xz & 1u) << 1u);
              cb_mask |= (1u << idx);
            }
          }
          if (InferSvaType(frame, *node.args[0]).width > 64u) {
            bool bailout = false;
            const Fast4Val256 v256 =
                EvalFast4WideExpr(*node.args[0], *frame.cur_state, frame.cur_has_force, bailout);
            if (bailout) {
              const bool is_int32 = (node.kind == ir::SysFuncKind::kCountOnes ||
                                     node.kind == ir::SysFuncKind::kCountBits ||
                                     node.kind == ir::SysFuncKind::kClog2);
              return MakeAllXFast4(is_int32 ? 32u : 1u, is_int32);
            }
            return EvalPureSysFunc256(node.kind, v256, cb_mask);
          }
          const Fast4Val a = EvalSvaFastExprImpl(frame, *node.args[0]);
          const uint64_t wm = Fast4Mask64(a.width);
          const uint64_t v = a.val & wm;
          const uint64_t x = a.xz & wm;
          if (node.kind == ir::SysFuncKind::kIsUnknown) return MakeBoolFast4(x != 0u);
          if (node.kind == ir::SysFuncKind::kOneHot || node.kind == ir::SysFuncKind::kOneHot0 ||
              node.kind == ir::SysFuncKind::kCountOnes) {
            const uint32_t ones = static_cast<uint32_t>(std::popcount(v & ~x));
            if (node.kind == ir::SysFuncKind::kCountOnes) return MakeFast4(ones, 0u, 32u, true);
            return MakeBoolFast4(node.kind == ir::SysFuncKind::kOneHot ? (ones == 1u)
                                                                       : (ones <= 1u));
          }
          if (node.kind == ir::SysFuncKind::kCountBits) {
            uint64_t hit = 0u;
            if ((cb_mask & 1u) != 0u) hit |= (~v & ~x);
            if ((cb_mask & 2u) != 0u) hit |= (v & ~x);
            if ((cb_mask & 4u) != 0u) hit |= (~v & x);
            if ((cb_mask & 8u) != 0u) hit |= (v & x);
            return MakeFast4(static_cast<uint32_t>(std::popcount(hit & wm)), 0u, 32u, true);
          }
          const uint64_t clean = v & ~x;
          const uint32_t bits =
              (clean <= 1u) ? 0u : (64u - static_cast<uint32_t>(std::countl_zero(clean - 1u)));
          return MakeFast4(bits, 0u, 32u, true);
        }
        default:
          return MakeAllXFast4(1u, false);
      }
    }
    default:
      return MakeAllXFast4(1u, false);
  }
}

}  // namespace

Fast4Val EvalSvaFastExpr(const ir::IrExpr& expr, const SvaFastEvalEnv& env,
                         bool use_live_root) noexcept {
  const SvaReadFrame frame{
      .env = env,
      .cur_state = use_live_root ? &env.live_state : &env.prep_state,
      .cur_has_force = use_live_root ? env.live_has_force : env.prep_has_force,
      .snap = nullptr,
  };
  return EvalSvaFastExprImpl(frame, expr);
}

}  // namespace svpp::sim::detail
