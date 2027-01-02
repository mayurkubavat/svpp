// =============================================================================
// svpp_sim/src/kernel_template_bc_ops.cpp — Extended Bytecode Expr Lowering
// =============================================================================

/// @file kernel_template_bc_ops.cpp
/// @brief Implements `BcCompiler` lowering for wide (`> 64`-bit) signal slices,
///        pure bit-vector `SysFuncIrExpr`, IEEE 1800-2023 §11.4.13 `InsideIrExpr`,
///        and fixed unpacked `ArrayReadExpr`.

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <variant>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_template_bc_internal.hpp"

namespace svpp::sim::detail {

uint16_t BcCompiler::RegisterWideSigRef(SignalId raw_sig) {
  for (size_t i = 0u; i < prog_.template_wide_sig_refs.size(); ++i) {
    if (prog_.template_wide_sig_refs[i] == raw_sig) {
      return static_cast<uint16_t>(i);
    }
  }
  if (prog_.template_wide_sig_refs.size() >= TemplateBytecodeRuntime::kMaxWideSigBindings) {
    failed_ = true;
    return 0u;
  }
  const SignalId rs = ir::ResolveTemplateSignal(raw_sig, sig_map_);
  if (!rs.IsValid() || rs.Index() >= design_.signals.size() || rs.Index() >= state_.SignalCount()) {
    failed_ = true;
    return 0u;
  }
  const ir::SimSignal& meta = design_.signals[rs.Index()];
  const SignalLayout& lay = state_.LayoutUnchecked(rs);
  if (meta.hvl_kind != ir::HvlKind::kNone || !meta.embedded_handle_offsets.empty() ||
      meta.is_real || lay.width <= 64u ||
      lay.word_offset + lay.word_count > state_.ValWords().size()) {
    failed_ = true;
    return 0u;
  }
  const auto idx = static_cast<uint16_t>(prog_.template_wide_sig_refs.size());
  prog_.template_wide_sig_refs.push_back(raw_sig);
  prog_.wide_sig_metas.push_back(BcWideSigMeta{.width = lay.width});
  return idx;
}

uint16_t BcCompiler::RegisterArrayRef(ArrayId raw_arr) {
  for (size_t i = 0u; i < prog_.template_arr_refs.size(); ++i) {
    if (prog_.template_arr_refs[i] == raw_arr) {
      return static_cast<uint16_t>(i);
    }
  }
  if (prog_.template_arr_refs.size() >= TemplateBytecodeRuntime::kMaxArrayBindings) {
    failed_ = true;
    return 0u;
  }
  const ArrayId ra = ir::ResolveTemplateArray(raw_arr, arr_map_);
  if (!ra.IsValid() || ra.Index() >= design_.arrays.size() || ra.Index() >= state_.ArrayCount()) {
    failed_ = true;
    return 0u;
  }
  const ir::SimArray& arr = design_.arrays[ra.Index()];
  if (arr.hvl_elem_kind != ir::HvlKind::kNone || !arr.embedded_handle_offsets.empty() ||
      arr.elem_is_real || arr.elem_width == 0u || arr.elem_width > 64u || arr.dims.empty() ||
      arr.dims.size() > BcArrReadMeta::kMaxDims) {
    failed_ = true;
    return 0u;
  }
  for (const ir::ArrayDimInfo& d : arr.dims) {
    if (d.count == 0u) {
      failed_ = true;
      return 0u;
    }
  }
  const auto idx = static_cast<uint16_t>(prog_.template_arr_refs.size());
  const auto dim_off = static_cast<uint32_t>(prog_.array_dims.size());
  for (const ir::ArrayDimInfo& d : arr.dims) {
    prog_.array_dims.push_back(BcArrayDim{.left = d.left, .right = d.right, .count = d.count});
  }
  prog_.template_arr_refs.push_back(raw_arr);
  prog_.arr_metas.push_back(BcArrayMeta{
      .elem_width = static_cast<uint8_t>(arr.elem_width),
      .flags = PackBcArrayFlags(arr),
      .num_dims = static_cast<uint8_t>(arr.dims.size()),
      .pad = 0u,
      .dim_offset = dim_off,
  });
  return idx;
}

BcExprRes BcCompiler::CompileWideSliceExpr(const ir::SliceIrExpr& outer) {
  if (outer.tag_check != nullptr || outer.is_real || outer.is_string ||
      outer.hvl_kind != ir::HvlKind::kNone || outer.width == 0u || outer.width > 64u ||
      outer.base == nullptr) {
    failed_ = true;
    return {};
  }
  std::array<const ir::SliceIrExpr*, 16u> chain{};
  size_t len = 0u;
  chain[len++] = &outer;
  const ir::IrExpr* cur_base = outer.base.get();
  while (cur_base != nullptr && cur_base->node.index() == kExprIdx<ir::SliceIrExpr>) {
    if (len >= chain.size()) {
      failed_ = true;
      return {};
    }
    const auto& st = std::get<ir::SliceIrExpr>(cur_base->node);
    if (st.tag_check != nullptr || st.is_real || st.is_string ||
        st.hvl_kind != ir::HvlKind::kNone || st.width == 0u || st.four_state != outer.four_state) {
      failed_ = true;
      return {};
    }
    chain[len++] = &st;
    cur_base = st.base.get();
  }
  if (cur_base == nullptr || cur_base->node.index() != kExprIdx<ir::SignalReadExpr>) {
    failed_ = true;
    return {};
  }
  const auto& sr = std::get<ir::SignalReadExpr>(cur_base->node);
  const uint16_t wslot = RegisterWideSigRef(sr.signal);
  if (failed_) return {};

  const int64_t sig_w = static_cast<int64_t>(prog_.wide_sig_metas[wslot].width);
  int64_t clip_lo = 0;
  int64_t clip_hi = sig_w;
  int64_t cur_off = 0;
  for (size_t k = len; --k > 0u;) {
    const ir::SliceIrExpr* st = chain[k];
    const auto cidx = TryEvalConstSliceIndex(*st);
    if (!cidx.has_value()) {
      failed_ = true;
      return {};
    }
    const int64_t stage_lo = SaturatingAddI64(cur_off, ComputePhysSliceLsb(*st, *cidx));
    clip_lo = std::max(clip_lo, stage_lo);
    clip_hi = std::max<int64_t>(
        0, std::min(clip_hi, SaturatingAddI64(stage_lo, static_cast<int64_t>(st->width))));
    cur_off = stage_lo;
  }

  const uint16_t dst = AllocTemp();
  const uint16_t mark = next_temp_;
  const BcType res_t{.width = static_cast<uint8_t>(outer.width), .is_signed = outer.result_signed};

  if (clip_lo >= clip_hi) {
    const uint64_t m = Fast4Mask64(outer.width);
    const uint16_t cidx = AddConst(0u, outer.four_state ? m : 0u, outer.width);
    Emit(BcInst{.op = BcOp::kConst, .width = res_t.width, .dst = dst, .imm = cidx});
    next_temp_ = mark;
    return {.reg = dst, .type = res_t};
  }

  if (const auto outer_cidx = TryEvalConstSliceIndex(outer); outer_cidx.has_value()) {
    const int64_t stage_lo = SaturatingAddI64(cur_off, ComputePhysSliceLsb(outer, *outer_cidx));
    const auto cl = ClipSliceWrite(stage_lo, outer.width, clip_lo, clip_hi);
    if (!cl.has_value()) {
      const uint64_t m = Fast4Mask64(outer.width);
      const uint16_t cidx = AddConst(0u, outer.four_state ? m : 0u, outer.width);
      Emit(BcInst{.op = BcOp::kConst, .width = res_t.width, .dst = dst, .imm = cidx});
      next_temp_ = mark;
      return {.reg = dst, .type = res_t};
    }
    if (prog_.wide_const_slices.size() >= 65535u) {
      failed_ = true;
      return {};
    }
    const auto midx = static_cast<uint16_t>(prog_.wide_const_slices.size());
    prog_.wide_const_slices.push_back(BcWideConstSliceMeta{
        .bit_lo = cl->dst_bit_offset,
        .wide_slot = wslot,
        .width = res_t.width,
        .src_bit_offset = static_cast<uint8_t>(cl->src_bit_offset),
        .write_width = static_cast<uint8_t>(cl->write_width),
        .four_state = outer.four_state ? uint8_t{1u} : uint8_t{0u},
    });
    Emit(BcInst{.op = BcOp::kLoadWideSliceConst, .width = res_t.width, .dst = dst, .imm = midx});
    next_temp_ = mark;
    return {.reg = dst, .type = res_t};
  }

  const BcExprRes idx = CompileExpr(*outer.lsb_expr);
  if (failed_ || prog_.wide_dyn_slices.size() >= 65535u) {
    failed_ = true;
    return {};
  }
  uint8_t mf = 0u;
  if (outer.raw_zero_based) mf |= BcSliceMeta::kRawZeroBased;
  if (outer.base_descending) mf |= BcSliceMeta::kBaseDescending;
  if (outer.four_state) mf |= BcSliceMeta::kFourState;
  if (idx.type.is_signed) mf |= BcSliceMeta::kIdxSigned;
  const auto midx = static_cast<uint16_t>(prog_.wide_dyn_slices.size());
  prog_.wide_dyn_slices.push_back(BcWideDynSliceMeta{
      .clip_lo = clip_lo,
      .clip_hi = clip_hi,
      .cur_off = cur_off,
      .base_lsb = outer.base_lsb,
      .index_offset = outer.index_offset,
      .wide_slot = wslot,
      .width = res_t.width,
      .idx_width = idx.type.width,
      .flags = mf,
  });
  Emit(BcInst{
      .op = BcOp::kLoadWideSliceDyn, .width = res_t.width, .dst = dst, .src1 = idx.reg, .imm = midx});
  next_temp_ = mark;
  return {.reg = dst, .type = res_t};
}

BcExprRes BcCompiler::CompileSysFuncExpr(const ir::SysFuncIrExpr& node) {
  if (node.args.size() != 1u || node.args[0] == nullptr) {
    failed_ = true;
    return {};
  }
  if (node.kind == ir::SysFuncKind::kSigned || node.kind == ir::SysFuncKind::kUnsigned) {
    BcExprRes a = CompileExpr(*node.args[0]);
    if (failed_) return {};
    a.type.is_signed = (node.kind == ir::SysFuncKind::kSigned);
    return a;
  }
  BcSysFuncOp sf_op = BcSysFuncOp::kOneHot;
  BcType res_t{.width = 1u, .is_signed = false};
  switch (node.kind) {
    case ir::SysFuncKind::kOneHot:
      sf_op = BcSysFuncOp::kOneHot;
      break;
    case ir::SysFuncKind::kOneHot0:
      sf_op = BcSysFuncOp::kOneHot0;
      break;
    case ir::SysFuncKind::kCountOnes:
      sf_op = BcSysFuncOp::kCountOnes;
      res_t = {.width = 32u, .is_signed = true};
      break;
    case ir::SysFuncKind::kIsUnknown:
      sf_op = BcSysFuncOp::kIsUnknown;
      break;
    case ir::SysFuncKind::kClog2:
      sf_op = BcSysFuncOp::kClog2;
      res_t = {.width = 32u, .is_signed = true};
      break;
    default:
      failed_ = true;
      return {};
  }
  const uint16_t dst = AllocTemp();
  const uint16_t mark = next_temp_;
  const BcExprRes a = CompileExpr(*node.args[0]);
  if (failed_) return {};
  Emit(BcInst{
      .op = BcOp::kSysFunc,
      .subop = static_cast<uint8_t>(sf_op),
      .width = a.type.width,
      .dst = dst,
      .src1 = a.reg,
  });
  next_temp_ = mark;
  return {.reg = dst, .type = res_t};
}

BcExprRes BcCompiler::CompileInsideExpr(const ir::InsideIrExpr& node) {
  if (node.value == nullptr) {
    failed_ = true;
    return {};
  }
  const uint16_t dst = AllocTemp();
  const uint16_t mark = next_temp_;
  Emit(BcInst{.op = BcOp::kConst, .width = 1u, .dst = dst, .imm = AddConst(0u, 0u, 1u)});
  const BcExprRes lhs = CompileExpr(*node.value);
  if (failed_) return {};
  const uint16_t range_mark = next_temp_;

  std::vector<uint32_t> end_jumps;
  for (size_t ri = 0u; ri < node.ranges.size(); ++ri) {
    const ir::InsideIrRange& r = node.ranges[ri];
    if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
      failed_ = true;
      return {};
    }
    if (r.low == nullptr) continue;
    const bool has_more = (ri + 1u < node.ranges.size());
    if (r.high == nullptr) {
      const BcExprRes pat = CompileExpr(*r.low);
      if (failed_) return {};
      const uint32_t w = std::max<uint32_t>(lhs.type.width, pat.type.width);
      const bool sg = lhs.type.is_signed && pat.type.is_signed;
      const uint16_t la = EmitResizeTemp(lhs, w, sg);
      const uint16_t pb = EmitResizeTemp(pat, w, sg);
      const uint16_t eq_r = AllocTemp();
      Emit(BcInst{
          .op = BcOp::kBinary,
          .subop = static_cast<uint8_t>(ir::IrBinaryOp::kWildEq),
          .width = static_cast<uint8_t>(w),
          .flags = sg ? BcInst::kFlagDstSigned : uint8_t{0u},
          .dst = eq_r,
          .src1 = la,
          .src2 = pb,
      });
      Emit(BcInst{
          .op = BcOp::kBinary,
          .subop = static_cast<uint8_t>(ir::IrBinaryOp::kLogOr),
          .width = 1u,
          .dst = dst,
          .src1 = dst,
          .src2 = eq_r,
      });
    } else {
      const BcExprRes lo = CompileExpr(*r.low);
      const BcExprRes hi = CompileExpr(*r.high);
      if (failed_ || prog_.inside_range_metas.size() >= 65535u) {
        failed_ = true;
        return {};
      }
      uint8_t rf = 0u;
      if (lhs.type.is_signed) rf |= BcInsideRangeMeta::kLhsSigned;
      if (lo.type.is_signed) rf |= BcInsideRangeMeta::kLoSigned;
      if (hi.type.is_signed) rf |= BcInsideRangeMeta::kHiSigned;
      const auto midx = static_cast<uint16_t>(prog_.inside_range_metas.size());
      prog_.inside_range_metas.push_back(BcInsideRangeMeta{
          .lhs_reg = lhs.reg,
          .lhs_width = lhs.type.width,
          .lo_width = lo.type.width,
          .hi_width = hi.type.width,
          .flags = rf,
      });
      Emit(BcInst{
          .op = BcOp::kInsideRange,
          .width = 1u,
          .dst = dst,
          .src1 = lo.reg,
          .src2 = hi.reg,
          .imm = midx,
      });
    }
    if (has_more) {
      end_jumps.push_back(Emit(BcInst{.op = BcOp::kJumpIfTrue, .src1 = dst}));
    }
    next_temp_ = range_mark;
  }
  const auto end_pc = static_cast<uint16_t>(prog_.code.size());
  for (uint32_t jpc : end_jumps) {
    PatchImm(jpc, end_pc);
  }
  next_temp_ = mark;
  return {.reg = dst, .type = {.width = 1u, .is_signed = false}};
}

BcExprRes BcCompiler::CompileArrayReadExpr(const ir::ArrayReadExpr& node) {
  const uint16_t aslot = RegisterArrayRef(node.array);
  if (failed_) return {};
  const BcArrayMeta& am = prog_.arr_metas[aslot];
  if (node.indices.size() != am.num_dims) {
    failed_ = true;
    return {};
  }
  const ArrayId ra = ir::ResolveTemplateArray(node.array, arr_map_);
  const ir::SimArray& arr = design_.arrays[ra.Index()];
  const BcType res_t{.width = am.elem_width,
                     .is_signed = (am.flags & BcArrayBinding::kFlagSigned) != 0u};
  const uint16_t dst = AllocTemp();
  const uint16_t mark = next_temp_;

  bool all_const = true;
  uint32_t const_linear = 0u;
  bool const_oob = false;
  for (size_t d = 0u; d < node.indices.size(); ++d) {
    if (node.indices[d] == nullptr) {
      failed_ = true;
      return {};
    }
    const auto* ce = std::get_if<ir::ConstExpr>(&node.indices[d]->node);
    if (ce == nullptr || ce->is_unsized_fill || ce->is_real || !ce->value.IsKnown() ||
        ce->value.Width() == 0u || ce->value.Width() > 64u) {
      all_const = false;
      break;
    }
    const Fast4Val cv = UnpackLogic4ToFast4(ce->value);
    const int64_t idx_i64 =
        cv.is_signed ? Fast4SignExtend64(cv.val, cv.width) : static_cast<int64_t>(cv.val);
    const auto norm = arr.NormalizeIndex(d, idx_i64);
    if (!norm.has_value()) {
      const_oob = true;
    } else if (!const_oob) {
      const_linear = const_linear * arr.dims[d].count + *norm;
    }
  }

  if (all_const) {
    if (const_oob) {
      const uint64_t m = Fast4Mask64(am.elem_width);
      const bool is_4s = (am.flags & BcArrayBinding::kFlagFourState) != 0u;
      const uint16_t cidx = AddConst(0u, is_4s ? m : 0u, am.elem_width);
      Emit(BcInst{.op = BcOp::kConst, .width = am.elem_width, .dst = dst, .imm = cidx});
      next_temp_ = mark;
      return {.reg = dst, .type = res_t};
    }
    if (prog_.arr_const_reads.size() >= 65535u) {
      failed_ = true;
      return {};
    }
    const auto midx = static_cast<uint16_t>(prog_.arr_const_reads.size());
    prog_.arr_const_reads.push_back(BcArrConstReadMeta{.linear = const_linear, .arr_slot = aslot});
    Emit(BcInst{.op = BcOp::kLoadArrConst, .width = am.elem_width, .dst = dst, .imm = midx});
    next_temp_ = mark;
    return {.reg = dst, .type = res_t};
  }

  if (prog_.arr_read_metas.size() >= 65535u) {
    failed_ = true;
    return {};
  }
  BcArrReadMeta rm{.arr_slot = aslot, .num_dims = am.num_dims};
  for (uint8_t d = 0u; d < am.num_dims; ++d) {
    const BcExprRes iv = CompileExpr(*node.indices[d]);
    if (failed_) return {};
    rm.idx_regs[d] = iv.reg;
    rm.idx_widths[d] = iv.type.width;
    if (iv.type.is_signed) {
      rm.idx_signed_mask = static_cast<uint8_t>(rm.idx_signed_mask | (uint8_t{1u} << d));
    }
  }
  const auto midx = static_cast<uint16_t>(prog_.arr_read_metas.size());
  prog_.arr_read_metas.push_back(rm);
  Emit(BcInst{.op = BcOp::kLoadArrDyn, .width = am.elem_width, .dst = dst, .imm = midx});
  next_temp_ = mark;
  return {.reg = dst, .type = res_t};
}

}  // namespace svpp::sim::detail
