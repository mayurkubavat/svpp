// =============================================================================
// svpp_sim/src/kernel_template_bc_stmt.cpp — Bytecode Statement & Lvalue Lowering
// =============================================================================

/// @file kernel_template_bc_stmt.cpp
/// @brief Implements `BcCompiler::ResolveStaticSlice`, `BcCompiler::CompileStoreLval`,
///        and `BcCompiler::CompileStmt` for flat 4-state register bytecode.

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <variant>
#include <vector>

#include "kernel_template_bc_internal.hpp"

namespace svpp::sim::detail {

std::optional<ClippedSlice> BcCompiler::ResolveStaticSlice(const ir::BitSliceTarget& leaf,
                                                           uint32_t target_w) noexcept {
  std::array<const ir::BitSliceTarget*, 65u> chain{};
  size_t len = 0u;
  for (const ir::BitSliceTarget* cur = &leaf; cur != nullptr; cur = cur->parent.get()) {
    if (len >= chain.size() || cur->lsb_expr != nullptr) return std::nullopt;
    chain[len++] = cur;
  }
  int64_t clip_lo = 0;
  int64_t clip_hi = static_cast<int64_t>(target_w);
  int64_t base = 0;
  for (size_t k = len; k-- > 0;) {
    const ir::BitSliceTarget* st = chain[k];
    const int64_t slo = SaturatingAddI64(base, static_cast<int64_t>(st->lsb));
    const int64_t shi = SaturatingAddI64(slo, static_cast<int64_t>(st->width));
    if (k > 0u) {
      clip_lo = std::max<int64_t>(clip_lo, slo);
      clip_hi = std::min<int64_t>(clip_hi, shi);
      base = slo;
    } else {
      return ClipSliceWrite(slo, st->width, clip_lo, clip_hi);
    }
  }
  return std::nullopt;
}

void BcCompiler::CompileStoreLval(const ir::IrLvalue& lv, const BcExprRes& rhs, bool non_blocking) {
  if (failed_) return;
  const uint16_t mark = next_temp_;
  if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target); sl != nullptr) {
    const uint16_t sslot = RegisterSigRef(sl->signal);
    if (failed_) return;
    const BcSigMeta& sm = prog_.sig_metas[sslot];
    if (!non_blocking) prog_.has_blocking_sig_writes = true;
    if (!sl->slice.has_value()) {
      const uint16_t val_r = EmitResizeForAssign(rhs, sm.width);
      Emit(BcInst{
          .op = non_blocking ? BcOp::kStoreSigNba : BcOp::kStoreSigBlock,
          .subop = 0u,
          .width = sm.width,
          .flags = sm.flags,
          .dst = sslot,
          .src1 = val_r,
          .src2 = 0u,
      });
      next_temp_ = mark;
      return;
    }
    if (sl->slice->parent == nullptr && sl->slice->lsb_expr != nullptr) {
      const uint16_t sized_r = EmitResizeTemp(rhs, sl->slice->width, false);
      const BcExprRes idx = CompileExpr(*sl->slice->lsb_expr);
      Emit(BcInst{
          .op = non_blocking ? BcOp::kStoreSigNbaDyn : BcOp::kStoreSigBlockDyn,
          .subop = idx.type.width,
          .width = static_cast<uint8_t>(sl->slice->width),
          .flags = idx.type.is_signed ? BcInst::kFlagSrcSigned : uint8_t{0u},
          .dst = sslot,
          .src1 = sized_r,
          .src2 = idx.reg,
      });
      next_temp_ = mark;
      return;
    }
    const auto cl = ResolveStaticSlice(*sl->slice, sm.width);
    if (!cl.has_value()) {
      next_temp_ = mark;
      return;
    }
    uint16_t val_r = EmitResizeTemp(rhs, sl->slice->width, false);
    if (cl->src_bit_offset > 0u || cl->write_width < sl->slice->width) {
      const uint16_t shifted = AllocTemp();
      Emit(BcInst{
          .op = BcOp::kSliceConst,
          .subop = static_cast<uint8_t>(cl->src_bit_offset),
          .width = static_cast<uint8_t>(cl->write_width),
          .dst = shifted,
          .src1 = val_r,
      });
      val_r = shifted;
    }
    Emit(BcInst{
        .op = non_blocking ? BcOp::kStoreSigNba : BcOp::kStoreSigBlock,
        .subop = static_cast<uint8_t>(cl->dst_bit_offset),
        .width = sm.width,
        .flags = sm.flags,
        .dst = sslot,
        .src1 = val_r,
        .src2 = static_cast<uint16_t>(cl->write_width),
    });
    next_temp_ = mark;
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target); ll != nullptr) {
    if (ll->slot >= prog_.num_locals) {
      failed_ = true;
      return;
    }
    const auto lslot = static_cast<uint16_t>(ll->slot);
    if (!ll->slice.has_value()) {
      uint8_t fl = 0u;
      if (ll->is_signed) fl |= BcInst::kFlagDstSigned;
      if (rhs.type.is_signed) fl |= BcInst::kFlagSrcSigned;
      if (ll->four_state) fl |= BcInst::kFlagFourState;
      Emit(BcInst{
          .op = BcOp::kStoreLocal,
          .width = static_cast<uint8_t>(ll->width),
          .flags = fl,
          .dst = lslot,
          .src1 = rhs.reg,
          .src2 = rhs.type.width,
      });
      next_temp_ = mark;
      return;
    }
    if (ll->slice->parent == nullptr && ll->slice->lsb_expr != nullptr) {
      const uint16_t sized_r = EmitResizeTemp(rhs, ll->slice->width, false);
      const BcExprRes idx = CompileExpr(*ll->slice->lsb_expr);
      uint8_t fl = ll->four_state ? BcInst::kFlagFourState : uint8_t{0u};
      if (idx.type.is_signed) fl |= BcInst::kFlagSrcSigned;
      Emit(BcInst{
          .op = BcOp::kStoreLocalDynSl,
          .subop = idx.type.width,
          .width = static_cast<uint8_t>(ll->slice->width),
          .flags = fl,
          .dst = lslot,
          .src1 = sized_r,
          .src2 = idx.reg,
          .imm = static_cast<uint16_t>(ll->width),
      });
      next_temp_ = mark;
      return;
    }
    const auto cl = ResolveStaticSlice(*ll->slice, ll->width);
    if (!cl.has_value()) {
      next_temp_ = mark;
      return;
    }
    uint16_t val_r = EmitResizeTemp(rhs, ll->slice->width, false);
    if (cl->src_bit_offset > 0u || cl->write_width < ll->slice->width) {
      const uint16_t shifted = AllocTemp();
      Emit(BcInst{
          .op = BcOp::kSliceConst,
          .subop = static_cast<uint8_t>(cl->src_bit_offset),
          .width = static_cast<uint8_t>(cl->write_width),
          .dst = shifted,
          .src1 = val_r,
      });
      val_r = shifted;
    }
    Emit(BcInst{
        .op = BcOp::kStoreLocalSlice,
        .subop = static_cast<uint8_t>(cl->dst_bit_offset),
        .width = static_cast<uint8_t>(cl->write_width),
        .flags = ll->four_state ? BcInst::kFlagFourState : uint8_t{0u},
        .dst = lslot,
        .src1 = val_r,
        .src2 = static_cast<uint16_t>(ll->width),
    });
    next_temp_ = mark;
  } else if (const auto* cat = std::get_if<ir::ConcatLval>(&lv.target); cat != nullptr) {
    uint16_t sized_r = EmitResizeTemp(rhs, lv.width, false);
    if (sized_r < prog_.num_locals) {
      const uint16_t copy_r = AllocTemp();
      Emit(BcInst{.op = BcOp::kMove,
                  .width = static_cast<uint8_t>(lv.width),
                  .dst = copy_r,
                  .src1 = sized_r});
      sized_r = copy_r;
    }
    const uint16_t part_mark = next_temp_;
    uint32_t cursor = lv.width;
    for (const ir::IrLvalue& part : cat->parts) {
      cursor -= part.width;
      const uint16_t preg = AllocTemp();
      Emit(BcInst{
          .op = BcOp::kSliceConst,
          .subop = static_cast<uint8_t>(cursor),
          .width = static_cast<uint8_t>(part.width),
          .dst = preg,
          .src1 = sized_r,
      });
      CompileStoreLval(
          part,
          BcExprRes{.reg = preg,
                    .type = {.width = static_cast<uint8_t>(part.width), .is_signed = part.is_signed}},
          non_blocking);
      next_temp_ = part_mark;
    }
    next_temp_ = mark;
  } else {
    failed_ = true;
  }
}

void BcCompiler::CompileStmt(const ir::IrStmt& stmt) {
  if (failed_) return;
  const uint16_t stmt_mark = next_temp_;
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) CompileStmt(*s);
          }
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          if (loops_.empty()) {
            failed_ = true;
            return;
          }
          loops_.back().break_pcs.push_back(Emit(BcInst{.op = BcOp::kJump}));
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          if (loops_.empty()) {
            failed_ = true;
            return;
          }
          loops_.back().continue_pcs.push_back(Emit(BcInst{.op = BcOp::kJump}));
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          const BcExprRes rv = CompileExpr(*node.rhs, node.lhs.width, std::nullopt);
          CompileStoreLval(node.lhs, rv, node.non_blocking);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          const BcExprRes c = CompileExpr(*node.cond);
          const uint32_t j_false = Emit(BcInst{.op = BcOp::kJumpIfFalse, .src1 = c.reg});
          next_temp_ = stmt_mark;
          if (node.then_branch != nullptr) CompileStmt(*node.then_branch);
          if (node.else_branch != nullptr) {
            const uint32_t j_end = Emit(BcInst{.op = BcOp::kJump});
            PatchImm(j_false, static_cast<uint16_t>(prog_.code.size()));
            CompileStmt(*node.else_branch);
            PatchImm(j_end, static_cast<uint16_t>(prog_.code.size()));
          } else {
            PatchImm(j_false, static_cast<uint16_t>(prog_.code.size()));
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const BcType sel_t = InferType(*node.selector);
          uint32_t ctx_w = sel_t.width;
          bool all_sg = sel_t.is_signed;
          for (const ir::CaseIrItem& it : node.items) {
            if (it.is_default) continue;
            for (const ir::IrExprPtr& pat : it.patterns) {
              const BcType pt = InferType(*pat);
              ctx_w = std::max<uint32_t>(ctx_w, pt.width);
              all_sg = all_sg && pt.is_signed;
            }
          }
          const BcExprRes sel_raw = CompileExpr(*node.selector, ctx_w, all_sg);
          const uint32_t cmp_w = std::max<uint32_t>(ctx_w, sel_raw.type.width);
          const uint16_t sel_reg = AllocTemp();
          EmitResizeInto(sel_reg, sel_raw.reg, sel_raw.type, cmp_w, all_sg);
          const uint16_t pat_mark = next_temp_;

          struct ArmPatch {
            size_t item_idx = 0u;
            std::vector<uint32_t> jump_pcs;
          };
          std::vector<ArmPatch> arm_patches;
          const ir::CaseIrItem* def_item = nullptr;
          for (size_t ii = 0u; ii < node.items.size(); ++ii) {
            const ir::CaseIrItem& it = node.items[ii];
            if (it.is_default) {
              def_item = &it;
              continue;
            }
            ArmPatch ap{.item_idx = ii};
            for (const ir::IrExprPtr& pat : it.patterns) {
              const BcExprRes pv_raw = CompileExpr(*pat, ctx_w, all_sg);
              const uint32_t pw = std::max<uint32_t>(cmp_w, pv_raw.type.width);
              const uint16_t s_cmp = (pw == cmp_w)
                                         ? sel_reg
                                         : EmitResizeTemp(
                                               BcExprRes{.reg = sel_reg,
                                                         .type = {static_cast<uint8_t>(cmp_w),
                                                                  all_sg}},
                                               pw, all_sg);
              const uint16_t p_cmp = EmitResizeTemp(pv_raw, pw, all_sg);
              ap.jump_pcs.push_back(Emit(BcInst{
                  .op = BcOp::kCaseEqJump,
                  .subop = static_cast<uint8_t>(node.kind),
                  .width = static_cast<uint8_t>(pw),
                  .src1 = s_cmp,
                  .src2 = p_cmp,
              }));
              next_temp_ = pat_mark;
            }
            arm_patches.push_back(std::move(ap));
          }
          next_temp_ = stmt_mark;
          std::vector<uint32_t> end_jumps;
          if (def_item != nullptr && def_item->body != nullptr) CompileStmt(*def_item->body);
          end_jumps.push_back(Emit(BcInst{.op = BcOp::kJump}));
          for (const ArmPatch& ap : arm_patches) {
            const auto body_pc = static_cast<uint16_t>(prog_.code.size());
            for (uint32_t jpc : ap.jump_pcs) PatchImm(jpc, body_pc);
            const ir::CaseIrItem& it = node.items[ap.item_idx];
            if (it.body != nullptr) CompileStmt(*it.body);
            end_jumps.push_back(Emit(BcInst{.op = BcOp::kJump}));
          }
          const auto end_pc = static_cast<uint16_t>(prog_.code.size());
          for (uint32_t ej : end_jumps) PatchImm(ej, end_pc);
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& init : node.init) {
            if (init != nullptr) CompileStmt(*init);
          }
          const auto cond_pc = static_cast<uint16_t>(prog_.code.size());
          std::optional<uint32_t> j_exit;
          if (node.cond != nullptr) {
            const BcExprRes c = CompileExpr(*node.cond);
            j_exit = Emit(BcInst{.op = BcOp::kJumpIfFalse, .src1 = c.reg});
            next_temp_ = stmt_mark;
          }
          loops_.emplace_back();
          if (node.body != nullptr) CompileStmt(*node.body);
          const auto step_pc = static_cast<uint16_t>(prog_.code.size());
          for (uint32_t cpc : loops_.back().continue_pcs) PatchImm(cpc, step_pc);
          for (const ir::IrStmtPtr& st : node.step) {
            if (st != nullptr) CompileStmt(*st);
          }
          Emit(BcInst{.op = BcOp::kJump, .imm = cond_pc});
          const auto end_pc = static_cast<uint16_t>(prog_.code.size());
          if (j_exit.has_value()) PatchImm(*j_exit, end_pc);
          for (uint32_t bpc : loops_.back().break_pcs) PatchImm(bpc, end_pc);
          loops_.pop_back();
        } else {
          failed_ = true;
        }
      },
      stmt.node);
  next_temp_ = stmt_mark;
}

}  // namespace svpp::sim::detail
