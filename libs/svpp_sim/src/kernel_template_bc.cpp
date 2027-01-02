// =============================================================================
// svpp_sim/src/kernel_template_bc.cpp — Template Bytecode Expression Compiler
// =============================================================================

/// @file kernel_template_bc.cpp
/// @brief Implements core `BcCompiler` expression lowering (including 4-state
///        short-circuit `&&`, `||`, and `? :`) and written-local bitmask tracking.

#include "kernel_template_bc.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <variant>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_template_bc_internal.hpp"

namespace svpp::sim::detail {

BcCompiler::BcCompiler(const ir::SimDesign& design, const StateBuffer& state,
                       const std::vector<ir::LocalSlotMeta>& locals,
                       std::span<const SignalId> sig_map, std::span<const ArrayId> arr_map,
                       BcProgram& prog)
    : design_(design),
      state_(state),
      locals_(locals),
      sig_map_(sig_map),
      arr_map_(arr_map),
      prog_(prog) {
  if (locals_.size() > TemplateBytecodeRuntime::kMaxRegs / 2u) {
    failed_ = true;
    return;
  }
  prog_.num_locals = static_cast<uint16_t>(locals_.size());
  prog_.local_metas.reserve(locals_.size());
  for (const ir::LocalSlotMeta& lm : locals_) {
    if (lm.width == 0u || lm.width > 64u || lm.is_real || lm.hvl_kind != ir::HvlKind::kNone) {
      failed_ = true;
      return;
    }
    uint8_t flags = 0u;
    if (lm.is_signed) flags |= BcSigBinding::kFlagSigned;
    if (lm.four_state) flags |= BcSigBinding::kFlagFourState;
    prog_.local_metas.push_back(
        BcLocalMeta{.width = static_cast<uint8_t>(lm.width), .flags = flags});
  }
  next_temp_ = prog_.num_locals;
  max_regs_used_ = prog_.num_locals;
}

bool BcCompiler::CompileContNet(const ir::IrExpr& rhs, uint32_t target_width) {
  if (failed_ || target_width == 0u || target_width > 64u) return false;
  prog_.is_cont_net = true;
  const BcExprRes r = CompileExpr(rhs, target_width, std::nullopt);
  if (failed_) return false;
  const uint16_t sized = EmitResizeForAssign(r, target_width);
  Emit(BcInst{
      .op = BcOp::kStoreNetCont,
      .width = static_cast<uint8_t>(target_width),
      .src1 = sized,
  });
  prog_.num_regs = max_regs_used_;
  prog_.written_local_mask = 0u;
  prog_.repack_all_locals = false;
  return !failed_;
}

bool BcCompiler::CompileBody(const ir::IrStmt& body) {
  if (failed_) return false;
  CompileStmt(body);
  prog_.num_regs = max_regs_used_;
  prog_.written_local_mask = 0u;
  prog_.repack_all_locals = (prog_.num_locals > 64u);
  if (!prog_.repack_all_locals) {
    for (const BcInst& inst : prog_.code) {
      if (inst.op == BcOp::kStoreLocal || inst.op == BcOp::kStoreLocalSlice ||
          inst.op == BcOp::kStoreLocalDynSl) {
        if (inst.dst < 64u) {
          prog_.written_local_mask |= (uint64_t{1} << inst.dst);
        }
      }
    }
  }
  return !failed_;
}

uint16_t BcCompiler::AllocTemp() noexcept {
  if (next_temp_ >= TemplateBytecodeRuntime::kMaxRegs) {
    failed_ = true;
    return 0u;
  }
  const uint16_t r = next_temp_++;
  if (next_temp_ > max_regs_used_) max_regs_used_ = next_temp_;
  return r;
}

uint32_t BcCompiler::Emit(const BcInst& inst) {
  if (failed_ || prog_.code.size() >= TemplateBytecodeRuntime::kMaxCodeSize) {
    failed_ = true;
    return 0u;
  }
  const auto pc = static_cast<uint32_t>(prog_.code.size());
  prog_.code.push_back(inst);
  return pc;
}

uint16_t BcCompiler::AddConst(uint64_t val, uint64_t xz, uint32_t w) {
  const uint64_t m = Fast4Mask64(w);
  const uint64_t mv = val & m;
  const uint64_t mx = xz & m;
  for (size_t i = 0u; i < prog_.consts.size(); ++i) {
    if (prog_.consts[i].val == mv && prog_.consts[i].xz == mx) {
      return static_cast<uint16_t>(i);
    }
  }
  if (prog_.consts.size() >= 65535u) {
    failed_ = true;
    return 0u;
  }
  const auto idx = static_cast<uint16_t>(prog_.consts.size());
  prog_.consts.push_back(BcReg{.val = mv, .xz = mx});
  return idx;
}

uint16_t BcCompiler::RegisterSigRef(SignalId raw_sig) {
  for (size_t i = 0u; i < prog_.template_sig_refs.size(); ++i) {
    if (prog_.template_sig_refs[i] == raw_sig) {
      return static_cast<uint16_t>(i);
    }
  }
  if (prog_.template_sig_refs.size() >= TemplateBytecodeRuntime::kMaxSigBindings) {
    failed_ = true;
    return 0u;
  }
  const SignalId rs = ir::ResolveTemplateSignal(raw_sig, sig_map_);
  if (!rs.IsValid() || rs.Index() >= design_.signals.size() || rs.Index() >= state_.SignalCount()) {
    failed_ = true;
    return 0u;
  }
  const SignalLayout& lay = state_.LayoutUnchecked(rs);
  if (lay.width == 0u || lay.width > 64u ||
      lay.word_offset > std::numeric_limits<uint32_t>::max()) {
    failed_ = true;
    return 0u;
  }
  const auto idx = static_cast<uint16_t>(prog_.template_sig_refs.size());
  prog_.template_sig_refs.push_back(raw_sig);
  prog_.sig_metas.push_back(
      BcSigMeta{.width = static_cast<uint8_t>(lay.width), .flags = PackBcSigFlags(lay)});
  return idx;
}

uint32_t BcCompiler::InferRawWidth(const ir::IrExpr& expr) noexcept {
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr.node); sr != nullptr) {
    const SignalId rs = ir::ResolveTemplateSignal(sr->signal, sig_map_);
    if (rs.IsValid() && rs.Index() < state_.SignalCount()) {
      return state_.LayoutUnchecked(rs).width;
    }
    return 1u;
  }
  if (const auto* sl = std::get_if<ir::SliceIrExpr>(&expr.node); sl != nullptr) {
    return sl->width;
  }
  return InferType(expr).width;
}

BcType BcCompiler::InferType(const ir::IrExpr& expr) noexcept {
  return std::visit(
      [&](const auto& node) -> BcType {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          const uint32_t w = node.is_unsized_fill ? 1u : node.value.Width();
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(w, 1u, 64u)),
                  .is_signed = node.is_unsized_fill ? false : node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const SignalId rs = ir::ResolveTemplateSignal(node.signal, sig_map_);
          if (!rs.IsValid() || rs.Index() >= state_.SignalCount()) return {.width = 1u};
          const SignalLayout& lay = state_.LayoutUnchecked(rs);
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(lay.width, 1u, 64u)),
                  .is_signed = lay.is_signed};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (node.slot < locals_.size()) {
            return {.width = static_cast<uint8_t>(locals_[node.slot].width),
                    .is_signed = locals_[node.slot].is_signed};
          }
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(node.width, 1u, 64u)),
                  .is_signed = node.is_signed};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ArrayId ra = ir::ResolveTemplateArray(node.array, arr_map_);
          if (!ra.IsValid() || ra.Index() >= design_.arrays.size()) return {.width = 1u};
          const ir::SimArray& arr = design_.arrays[ra.Index()];
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(arr.elem_width, 1u, 64u)),
                  .is_signed = arr.elem_signed};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(node.width, 1u, 64u)),
                  .is_signed = node.result_signed};
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint32_t sum = 0u;
          for (const ir::IrExprPtr& p : node.parts) sum += InferType(*p).width;
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(sum, 1u, 64u)),
                  .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          uint32_t unit_w = 0u;
          for (const ir::IrExprPtr& p : node.parts) unit_w += InferType(*p).width;
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(unit_w * node.count, 1u, 64u)),
                  .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          if (node.kind == ir::SysFuncKind::kSigned && !node.args.empty() &&
              node.args[0] != nullptr) {
            return {.width = InferType(*node.args[0]).width, .is_signed = true};
          }
          if (node.kind == ir::SysFuncKind::kUnsigned && !node.args.empty() &&
              node.args[0] != nullptr) {
            return {.width = InferType(*node.args[0]).width, .is_signed = false};
          }
          if (node.kind == ir::SysFuncKind::kOneHot || node.kind == ir::SysFuncKind::kOneHot0 ||
              node.kind == ir::SysFuncKind::kIsUnknown) {
            return {.width = 1u, .is_signed = false};
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          return (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
                  node.op == ir::IrUnaryOp::kBitNot)
                     ? InferType(*node.operand)
                     : BcType{.width = 1u, .is_signed = false};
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
              return InferType(*node.lhs);
            default: {
              const BcType li = InferType(*node.lhs);
              const BcType ri = InferType(*node.rhs);
              return {.width = std::max(li.width, ri.width),
                      .is_signed = li.is_signed && ri.is_signed};
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const BcType ti = InferType(*node.then_expr);
          const BcType ei = InferType(*node.else_expr);
          return {.width = std::max(ti.width, ei.width),
                  .is_signed = ti.is_signed && ei.is_signed};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const BcType inner = InferType(*node.operand);
          const uint32_t w = (node.target_width > 0u) ? node.target_width : inner.width;
          return {.width = static_cast<uint8_t>(std::clamp<uint32_t>(w, 1u, 64u)),
                  .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else {
          return {.width = 32u, .is_signed = false};
        }
      },
      expr.node);
}

uint16_t BcCompiler::EmitResizeInto(uint16_t dst, uint16_t src, BcType src_t, uint32_t dst_w,
                                    bool dst_sg) {
  if (src_t.width == dst_w) {
    if (dst != src) {
      Emit(BcInst{.op = BcOp::kMove, .width = static_cast<uint8_t>(dst_w), .dst = dst, .src1 = src});
    }
    return dst;
  }
  uint8_t fl = 0u;
  if (dst_sg) fl |= BcInst::kFlagDstSigned;
  if (src_t.is_signed) fl |= BcInst::kFlagSrcSigned;
  Emit(BcInst{
      .op = BcOp::kResize,
      .width = static_cast<uint8_t>(dst_w),
      .flags = fl,
      .dst = dst,
      .src1 = src,
      .src2 = src_t.width,
  });
  return dst;
}

uint16_t BcCompiler::EmitResizeTemp(const BcExprRes& src, uint32_t dst_w, bool dst_sg) {
  if (src.type.width == dst_w) return src.reg;
  const uint16_t tmp = AllocTemp();
  return EmitResizeInto(tmp, src.reg, src.type, dst_w, dst_sg);
}

uint16_t BcCompiler::EmitResizeForAssign(const BcExprRes& rhs, uint32_t target_w) {
  return EmitResizeTemp(rhs, target_w, rhs.type.is_signed);
}

BcExprRes BcCompiler::CompileExpr(const ir::IrExpr& expr, std::optional<uint32_t> ctx_w,
                                  std::optional<bool> ctx_sg) {
  if (failed_) return {};
  return std::visit(
      [&](const auto& node) -> BcExprRes {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          const Fast4Val fv = (node.is_unsized_fill && ctx_w.has_value())
                                  ? MakeFillFast4(*ctx_w, node.fill_bit, false)
                                  : UnpackLogic4ToFast4(node.value);
          if (fv.width == 0u || fv.width > 64u) {
            failed_ = true;
            return {};
          }
          const uint16_t dst = AllocTemp();
          const uint16_t cidx = AddConst(fv.val, fv.xz, fv.width);
          Emit(BcInst{
              .op = BcOp::kConst, .width = static_cast<uint8_t>(fv.width), .dst = dst, .imm = cidx});
          return {.reg = dst,
                  .type = {.width = static_cast<uint8_t>(fv.width), .is_signed = fv.is_signed}};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const uint16_t sslot = RegisterSigRef(node.signal);
          if (failed_) return {};
          const BcSigMeta& sm = prog_.sig_metas[sslot];
          const uint16_t dst = AllocTemp();
          Emit(BcInst{.op = BcOp::kLoadSig, .width = sm.width, .dst = dst, .imm = sslot});
          return {.reg = dst,
                  .type = {.width = sm.width,
                           .is_signed = (sm.flags & BcSigBinding::kFlagSigned) != 0u}};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (node.slot >= prog_.num_locals) {
            failed_ = true;
            return {};
          }
          const BcLocalMeta& lm = prog_.local_metas[node.slot];
          return {.reg = static_cast<uint16_t>(node.slot),
                  .type = {.width = lm.width,
                           .is_signed = (lm.flags & BcSigBinding::kFlagSigned) != 0u}};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          return CompileArrayReadExpr(node);
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          return CompileInsideExpr(node);
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          return CompileSysFuncExpr(node);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.operand == nullptr) {
            failed_ = true;
            return {};
          }
          const uint16_t dst = AllocTemp();
          const uint16_t mark = next_temp_;
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot) {
            const BcType oi = InferType(*node.operand);
            const uint32_t w = std::max<uint32_t>(ctx_w.value_or(0u), oi.width);
            const bool sg = ctx_sg.value_or(oi.is_signed);
            const BcExprRes op = CompileExpr(*node.operand, w, sg);
            const uint32_t eff_w = std::max<uint32_t>(w, op.type.width);
            if (node.op == ir::IrUnaryOp::kPlus) {
              EmitResizeInto(dst, op.reg, op.type, eff_w, sg);
            } else {
              const uint16_t rv = EmitResizeTemp(op, eff_w, sg);
              Emit(BcInst{
                  .op = BcOp::kUnary,
                  .subop = static_cast<uint8_t>(node.op),
                  .width = static_cast<uint8_t>(eff_w),
                  .flags = sg ? BcInst::kFlagDstSigned : uint8_t{0u},
                  .dst = dst,
                  .src1 = rv,
              });
            }
            next_temp_ = mark;
            return {.reg = dst, .type = {.width = static_cast<uint8_t>(eff_w), .is_signed = sg}};
          }
          const BcExprRes op = CompileExpr(*node.operand);
          Emit(BcInst{
              .op = BcOp::kUnary,
              .subop = static_cast<uint8_t>(node.op),
              .width = op.type.width,
              .dst = dst,
              .src1 = op.reg,
          });
          next_temp_ = mark;
          return {.reg = dst, .type = {.width = 1u, .is_signed = false}};
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            failed_ = true;
            return {};
          }
          const uint16_t dst = AllocTemp();
          const uint16_t mark = next_temp_;
          if (node.op == ir::IrBinaryOp::kLogAnd) {
            const BcExprRes l = CompileExpr(*node.lhs);
            Emit(BcInst{.op = BcOp::kConst, .width = 1u, .dst = dst, .imm = AddConst(0u, 0u, 1u)});
            const uint32_t j_sc = Emit(BcInst{.op = BcOp::kJumpIfKnownFalse, .src1 = l.reg});
            const BcExprRes r = CompileExpr(*node.rhs);
            Emit(BcInst{.op = BcOp::kBinary,
                        .subop = static_cast<uint8_t>(ir::IrBinaryOp::kLogAnd),
                        .width = 1u,
                        .dst = dst,
                        .src1 = l.reg,
                        .src2 = r.reg});
            PatchImm(j_sc, static_cast<uint16_t>(prog_.code.size()));
            next_temp_ = mark;
            return {.reg = dst, .type = {.width = 1u, .is_signed = false}};
          }
          if (node.op == ir::IrBinaryOp::kLogOr) {
            const BcExprRes l = CompileExpr(*node.lhs);
            Emit(BcInst{.op = BcOp::kConst, .width = 1u, .dst = dst, .imm = AddConst(1u, 0u, 1u)});
            const uint32_t j_sc = Emit(BcInst{.op = BcOp::kJumpIfTrue, .src1 = l.reg});
            const BcExprRes r = CompileExpr(*node.rhs);
            Emit(BcInst{.op = BcOp::kBinary,
                        .subop = static_cast<uint8_t>(ir::IrBinaryOp::kLogOr),
                        .width = 1u,
                        .dst = dst,
                        .src1 = l.reg,
                        .src2 = r.reg});
            PatchImm(j_sc, static_cast<uint16_t>(prog_.code.size()));
            next_temp_ = mark;
            return {.reg = dst, .type = {.width = 1u, .is_signed = false}};
          }
          if (node.op == ir::IrBinaryOp::kImplies || node.op == ir::IrBinaryOp::kIff) {
            const BcExprRes l = CompileExpr(*node.lhs);
            const BcExprRes r = CompileExpr(*node.rhs);
            Emit(BcInst{.op = BcOp::kBinary,
                        .subop = static_cast<uint8_t>(node.op),
                        .width = 1u,
                        .dst = dst,
                        .src1 = l.reg,
                        .src2 = r.reg});
            next_temp_ = mark;
            return {.reg = dst, .type = {.width = 1u, .is_signed = false}};
          }
          if (node.op == ir::IrBinaryOp::kShl || node.op == ir::IrBinaryOp::kShr ||
              node.op == ir::IrBinaryOp::kAShl || node.op == ir::IrBinaryOp::kAShr) {
            const BcType li = InferType(*node.lhs);
            const uint32_t w = std::max<uint32_t>(ctx_w.value_or(0u), li.width);
            const bool sg = ctx_sg.value_or(li.is_signed);
            const BcExprRes l = CompileExpr(*node.lhs, w, sg);
            const BcExprRes r = CompileExpr(*node.rhs);
            const uint32_t eff_w = std::max<uint32_t>(w, l.type.width);
            const uint16_t lv = EmitResizeTemp(l, eff_w, sg);
            Emit(BcInst{.op = BcOp::kBinary,
                        .subop = static_cast<uint8_t>(node.op),
                        .width = static_cast<uint8_t>(eff_w),
                        .flags = sg ? BcInst::kFlagDstSigned : uint8_t{0u},
                        .dst = dst,
                        .src1 = lv,
                        .src2 = r.reg,
                        .imm = r.type.width});
            next_temp_ = mark;
            return {.reg = dst, .type = {.width = static_cast<uint8_t>(eff_w), .is_signed = sg}};
          }
          const bool is_cmp =
              (node.op == ir::IrBinaryOp::kEq || node.op == ir::IrBinaryOp::kNeq ||
               node.op == ir::IrBinaryOp::kCaseEq || node.op == ir::IrBinaryOp::kCaseNeq ||
               node.op == ir::IrBinaryOp::kWildEq || node.op == ir::IrBinaryOp::kWildNeq ||
               node.op == ir::IrBinaryOp::kLt || node.op == ir::IrBinaryOp::kLe ||
               node.op == ir::IrBinaryOp::kGt || node.op == ir::IrBinaryOp::kGe);
          const BcType li = InferType(*node.lhs);
          const BcType ri = InferType(*node.rhs);
          const uint32_t w = is_cmp ? std::max<uint32_t>(li.width, ri.width)
                                    : std::max<uint32_t>({ctx_w.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_sg.value_or(li.is_signed && ri.is_signed);
          const BcExprRes l = CompileExpr(*node.lhs, w, sg);
          const BcExprRes r = CompileExpr(*node.rhs, w, sg);
          const uint16_t la = EmitResizeTemp(l, w, sg);
          const uint16_t rb = EmitResizeTemp(r, w, sg);
          Emit(BcInst{.op = BcOp::kBinary,
                      .subop = static_cast<uint8_t>(node.op),
                      .width = static_cast<uint8_t>(w),
                      .flags = sg ? BcInst::kFlagDstSigned : uint8_t{0u},
                      .dst = dst,
                      .src1 = la,
                      .src2 = rb});
          next_temp_ = mark;
          return {.reg = dst,
                  .type = is_cmp ? BcType{.width = 1u, .is_signed = false}
                                 : BcType{.width = static_cast<uint8_t>(w), .is_signed = sg}};
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          if (node.cond == nullptr || node.then_expr == nullptr || node.else_expr == nullptr) {
            failed_ = true;
            return {};
          }
          const uint16_t dst = AllocTemp();
          const uint16_t mark = next_temp_;
          const BcType ti = InferType(*node.then_expr);
          const BcType ei = InferType(*node.else_expr);
          const uint32_t w = std::max<uint32_t>({ctx_w.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_sg.value_or(ti.is_signed && ei.is_signed);
          if (w == 0u || w > 64u) {
            failed_ = true;
            return {};
          }
          const BcExprRes c = CompileExpr(*node.cond);
          const uint16_t cond_mark = next_temp_;
          const uint32_t j_false = Emit(BcInst{.op = BcOp::kJumpIfKnownFalse, .src1 = c.reg});
          const BcExprRes tv = CompileExpr(*node.then_expr, w, sg);
          if (failed_ || tv.type.width > w) {
            failed_ = true;
            return {};
          }
          EmitResizeInto(dst, tv.reg, tv.type, w, sg);
          next_temp_ = cond_mark;
          const uint32_t j_done_t = Emit(BcInst{.op = BcOp::kJumpIfTrue, .src1 = c.reg});
          PatchImm(j_false, static_cast<uint16_t>(prog_.code.size()));
          const BcExprRes ev = CompileExpr(*node.else_expr, w, sg);
          if (failed_ || ev.type.width > w) {
            failed_ = true;
            return {};
          }
          const uint16_t re = EmitResizeTemp(ev, w, sg);
          Emit(BcInst{.op = BcOp::kTernarySelect,
                      .width = static_cast<uint8_t>(w),
                      .flags = sg ? BcInst::kFlagDstSigned : uint8_t{0u},
                      .dst = dst,
                      .src1 = dst,
                      .src2 = re,
                      .imm = c.reg});
          PatchImm(j_done_t, static_cast<uint16_t>(prog_.code.size()));
          next_temp_ = mark;
          return {.reg = dst, .type = {.width = static_cast<uint8_t>(w), .is_signed = sg}};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          if (node.base == nullptr || node.width == 0u || node.width > 64u) {
            failed_ = true;
            return {};
          }
          if (InferRawWidth(*node.base) > 64u) {
            return CompileWideSliceExpr(node);
          }
          const uint16_t dst = AllocTemp();
          const uint16_t mark = next_temp_;
          const BcExprRes base = CompileExpr(*node.base);
          if (const auto const_raw_idx = TryEvalConstSliceIndex(node); const_raw_idx.has_value()) {
            const int64_t phys_lsb = ComputePhysSliceLsb(node, *const_raw_idx);
            const auto cl =
                ClipSliceWrite(phys_lsb, node.width, 0, static_cast<int64_t>(base.type.width));
            if (!cl.has_value()) {
              const uint64_t m = Fast4Mask64(node.width);
              const uint16_t cidx = AddConst(0u, node.four_state ? m : 0u, node.width);
              Emit(BcInst{.op = BcOp::kConst,
                          .width = static_cast<uint8_t>(node.width),
                          .dst = dst,
                          .imm = cidx});
              next_temp_ = mark;
              return {.reg = dst,
                      .type = {.width = static_cast<uint8_t>(node.width),
                               .is_signed = node.result_signed}};
            }
            if (cl->src_bit_offset == 0u && cl->write_width == node.width) {
              Emit(BcInst{.op = BcOp::kSliceConst,
                          .subop = static_cast<uint8_t>(cl->dst_bit_offset),
                          .width = static_cast<uint8_t>(node.width),
                          .dst = dst,
                          .src1 = base.reg});
              next_temp_ = mark;
              return {.reg = dst,
                      .type = {.width = static_cast<uint8_t>(node.width),
                               .is_signed = node.result_signed}};
            }
          }
          BcExprRes idx{};
          if (node.lsb_expr != nullptr) {
            idx = CompileExpr(*node.lsb_expr);
          } else {
            const uint16_t zreg = AllocTemp();
            Emit(BcInst{.op = BcOp::kConst, .width = 32u, .dst = zreg, .imm = AddConst(0u, 0u, 32u)});
            idx = {.reg = zreg, .type = {.width = 32u, .is_signed = false}};
          }
          if (prog_.slice_metas.size() >= 65535u) {
            failed_ = true;
            return {};
          }
          uint8_t mf = 0u;
          if (node.raw_zero_based) mf |= BcSliceMeta::kRawZeroBased;
          if (node.base_descending) mf |= BcSliceMeta::kBaseDescending;
          if (node.four_state) mf |= BcSliceMeta::kFourState;
          if (idx.type.is_signed) mf |= BcSliceMeta::kIdxSigned;
          const auto midx = static_cast<uint16_t>(prog_.slice_metas.size());
          prog_.slice_metas.push_back(BcSliceMeta{
              .base_lsb = node.base_lsb,
              .index_offset = node.index_offset,
              .base_width = base.type.width,
              .width = static_cast<uint8_t>(node.width),
              .idx_width = idx.type.width,
              .flags = mf,
          });
          Emit(BcInst{.op = BcOp::kSliceDyn,
                      .width = static_cast<uint8_t>(node.width),
                      .dst = dst,
                      .src1 = base.reg,
                      .src2 = idx.reg,
                      .imm = midx});
          next_temp_ = mark;
          return {.reg = dst,
                  .type = {.width = static_cast<uint8_t>(node.width),
                           .is_signed = node.result_signed}};
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          const uint16_t dst = AllocTemp();
          const uint16_t mark = next_temp_;
          uint32_t total_w = 0u;
          for (size_t i = 0u; i < node.parts.size(); ++i) {
            const BcExprRes p = CompileExpr(*node.parts[i]);
            Emit(BcInst{.op = (i == 0u) ? BcOp::kMove : BcOp::kConcatAccum,
                        .width = p.type.width,
                        .dst = dst,
                        .src1 = p.reg});
            total_w += p.type.width;
            next_temp_ = mark;
          }
          if (total_w == 0u || total_w > 64u) {
            failed_ = true;
            return {};
          }
          return {.reg = dst, .type = {.width = static_cast<uint8_t>(total_w), .is_signed = false}};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.dyn_count != nullptr || node.count == 0u || node.parts.empty()) {
            failed_ = true;
            return {};
          }
          const uint16_t dst = AllocTemp();
          const uint16_t mark = next_temp_;
          const uint16_t unit_reg = AllocTemp();
          const uint16_t part_mark = next_temp_;
          uint32_t unit_w = 0u;
          for (size_t i = 0u; i < node.parts.size(); ++i) {
            const BcExprRes p = CompileExpr(*node.parts[i]);
            Emit(BcInst{.op = (i == 0u) ? BcOp::kMove : BcOp::kConcatAccum,
                        .width = p.type.width,
                        .dst = unit_reg,
                        .src1 = p.reg});
            unit_w += p.type.width;
            next_temp_ = part_mark;
          }
          const uint32_t total_w = unit_w * node.count;
          if (total_w == 0u || total_w > 64u) {
            failed_ = true;
            return {};
          }
          Emit(BcInst{.op = BcOp::kReplicate,
                      .width = static_cast<uint8_t>(unit_w),
                      .dst = dst,
                      .src1 = unit_reg,
                      .src2 = static_cast<uint16_t>(node.count)});
          next_temp_ = mark;
          return {.reg = dst, .type = {.width = static_cast<uint8_t>(total_w), .is_signed = false}};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const uint16_t dst = AllocTemp();
          const uint16_t mark = next_temp_;
          const std::optional<uint32_t> hint =
              (!node.self_determined_operand && node.target_width > 0u)
                  ? std::optional<uint32_t>(node.target_width)
                  : std::nullopt;
          const BcExprRes op = CompileExpr(*node.operand, hint, std::nullopt);
          const uint32_t tw = (node.target_width > 0u) ? node.target_width : op.type.width;
          const bool tsg = node.target_signed.value_or(op.type.is_signed);
          EmitResizeInto(dst, op.reg, op.type, tw, op.type.is_signed);
          if (node.to_two_state) {
            Emit(BcInst{
                .op = BcOp::kCast2State, .width = static_cast<uint8_t>(tw), .dst = dst, .src1 = dst});
          }
          next_temp_ = mark;
          return {.reg = dst, .type = {.width = static_cast<uint8_t>(tw), .is_signed = tsg}};
        } else {
          failed_ = true;
          return {};
        }
      },
      expr.node);
}

}  // namespace svpp::sim::detail
