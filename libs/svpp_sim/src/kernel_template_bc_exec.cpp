// =============================================================================
// svpp_sim/src/kernel_template_bc_exec.cpp — Flat 4-State Bytecode VM & Unboxed
//                                            64-Bit Write Log Commit
// =============================================================================
//
// Executes template-compiled flat 4-state register bytecode (`BcProgram`) with
// zero `std::variant`, zero AST pointer chasing, and zero heap allocation, and
// commits unboxed `NarrowWrite64` records directly into `StateBuffer` while
// preserving 100% bit-exact IEEE 1800-2023 semantics (forces, VCD, hooks, GLS,
// gate-switch, code coverage, X-prop, checkpoints).
// =============================================================================

/// @file kernel_template_bc_exec.cpp
/// @brief Flat 4-state register bytecode executor (`TryEvalTemplateBytecodeProcess`)
///        and unboxed `NarrowWrite64` write log filtering, flushing, and commit.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_internal.hpp"
#include "kernel_parallel_internal.hpp"
#include "kernel_template_bc.hpp"
#include "kernel_template_bc_ops.hpp"

namespace svpp::sim::detail {

namespace {

[[nodiscard]] inline BcReg ReadDrivenBinding(std::span<const uint32_t> val_w,
                                             std::span<const uint32_t> xz_w,
                                             const BcSigBinding& b) noexcept {
  const size_t off = b.word_offset;
  uint64_t v = static_cast<uint64_t>(val_w[off]);
  uint64_t x = static_cast<uint64_t>(xz_w[off]);
  if (b.IsTwoWords()) {
    v |= static_cast<uint64_t>(val_w[off + 1u]) << 32u;
    x |= static_cast<uint64_t>(xz_w[off + 1u]) << 32u;
  }
  return {.val = v & b.width_mask, .xz = x & b.width_mask};
}

[[nodiscard]] inline Logic4 BoxNarrowWrite(const NarrowWrite64& w) {
  const uint32_t bw = (w.slice_width > 0u) ? static_cast<uint32_t>(w.slice_width)
                                           : static_cast<uint32_t>(w.width);
  const bool sg = (w.slice_width == 0u) && (w.is_signed != 0u);
  return PackFast4ToLogic4(MakeFast4(w.val, w.xz, bw, sg));
}

constexpr uint64_t kMaxBcLoopBackEdges = 65536u;

template <bool HasForce, bool HasShadow>
[[nodiscard]] bool ExecBytecodeLoop(const BcProgram& prog, std::span<const BcSigBinding> bindings,
                                    std::span<const BcWideSigBinding> wide_bindings,
                                    std::span<const BcArrayBinding> arr_bindings,
                                    const StateBuffer& state, const ir::SimProcess& proc,
                                    std::vector<Logic4>* locals, SimWriteLog& log,
                                    NarrowWriteLog* narrow_log, uint64_t max_back_edges) {
  std::array<BcReg, TemplateBytecodeRuntime::kMaxRegs> regs{};
  if (prog.num_locals > 0u && locals != nullptr) {
    const size_t n = std::min<size_t>(prog.num_locals, locals->size());
    for (size_t i = 0u; i < n; ++i) {
      const Fast4Val lv = UnpackLogic4ToFast4((*locals)[i]);
      regs[i] = {.val = lv.val, .xz = lv.xz};
    }
  }

  std::array<BcReg, TemplateBytecodeRuntime::kMaxSigBindings> shadow{};
  std::array<uint64_t, 4u> dirty_bits{0u, 0u, 0u, 0u};

  const auto val_w = state.ValWords();
  const auto xz_w = state.XzWords();
  const BcInst* const code = prog.code.data();
  const size_t code_sz = prog.code.size();
  const BcReg* const consts = prog.consts.data();
  const BcSliceMeta* const slice_metas = prog.slice_metas.data();
  const BcWideConstSliceMeta* const wide_const_slices = prog.wide_const_slices.data();
  const BcWideDynSliceMeta* const wide_dyn_slices = prog.wide_dyn_slices.data();
  const BcArrConstReadMeta* const arr_const_reads = prog.arr_const_reads.data();
  const BcArrReadMeta* const arr_read_metas = prog.arr_read_metas.data();
  const BcInsideRangeMeta* const inside_range_metas = prog.inside_range_metas.data();

  auto is_dirty = [&](uint16_t slot) noexcept -> bool {
    return ((dirty_bits[slot >> 6u] >> (slot & 63u)) & 1ULL) != 0ULL;
  };
  auto mark_dirty = [&](uint16_t slot) noexcept {
    dirty_bits[slot >> 6u] |= (1ULL << (slot & 63u));
  };

  auto emit_sig_write = [&](const BcSigBinding& b, uint64_t v, uint64_t x, uint8_t sl_lsb,
                            uint8_t sl_w, bool nba) {
    if (narrow_log != nullptr) {
      auto& vec = nba ? narrow_log->narrow_nba_writes : narrow_log->narrow_blocking_writes;
      vec.push_back(NarrowWrite64{
          .sig = b.sig,
          .driver = proc.id,
          .val = v,
          .xz = x,
          .width = b.width,
          .is_signed = b.IsSigned() ? uint8_t{1u} : uint8_t{0u},
          .slice_lsb = sl_lsb,
          .slice_width = sl_w,
      });
    } else if (nba) {
      const uint32_t bw = (sl_w > 0u) ? static_cast<uint32_t>(sl_w) : static_cast<uint32_t>(b.width);
      log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
          .proc = proc.id,
          .sig = b.sig,
          .slice_lsb = (sl_w > 0u) ? std::optional<int64_t>(sl_lsb) : std::nullopt,
          .slice_width = sl_w,
          .value = PackFast4ToLogic4(MakeFast4(v, x, bw, (sl_w == 0u) && b.IsSigned())),
      });
    } else {
      const uint32_t bw = (sl_w > 0u) ? static_cast<uint32_t>(sl_w) : static_cast<uint32_t>(b.width);
      log.direct_writes.push_back(SimWriteLog::DirectWrite{
          .proc = proc.id,
          .sig = b.sig,
          .slice_lsb = (sl_w > 0u) ? std::optional<int64_t>(sl_lsb) : std::nullopt,
          .slice_width = sl_w,
          .value = PackFast4ToLogic4(MakeFast4(v, x, bw, (sl_w == 0u) && b.IsSigned())),
      });
    }
  };

  auto update_shadow_full = [&](uint16_t slot, const BcSigBinding& b, uint64_t v, uint64_t x) {
    uint64_t ov_v = v & b.width_mask;
    uint64_t ov_x = x & b.width_mask;
    if (!b.IsFourState()) {
      ov_v &= ~ov_x;
      ov_x = 0u;
    }
    shadow[slot] = {.val = ov_v, .xz = ov_x};
    mark_dirty(slot);
  };

  auto update_shadow_slice = [&](uint16_t slot, const BcSigBinding& b, uint64_t sv, uint64_t sx,
                                 uint8_t dst_lsb, uint8_t wr_w) {
    BcReg base = is_dirty(slot) ? shadow[slot] : ReadDrivenBinding(val_w, xz_w, b);
    const uint64_t wm = Fast4Mask64(wr_w);
    const uint64_t sm = (wm << dst_lsb) & b.width_mask;
    uint64_t nv = (base.val & ~sm) | (((sv & wm) << dst_lsb) & sm);
    uint64_t nx = (base.xz & ~sm) | (((sx & wm) << dst_lsb) & sm);
    if (!b.IsFourState()) {
      nv &= ~nx;
      nx = 0u;
    }
    shadow[slot] = {.val = nv, .xz = nx};
    mark_dirty(slot);
  };

  uint64_t back_edges = 0u;
  for (size_t pc = 0u; pc < code_sz;) {
    const BcInst& inst = code[pc++];
    switch (inst.op) {
      case BcOp::kConst:
        regs[inst.dst] = consts[inst.imm];
        break;
      case BcOp::kLoadSig: {
        const BcSigBinding& b = bindings[inst.imm];
        if constexpr (HasShadow) {
          if (is_dirty(inst.imm)) {
            if constexpr (HasForce) {
              const StateBuffer::WordPair64 bl =
                  state.BlendForcedU64Unchecked(b.sig, shadow[inst.imm].val, shadow[inst.imm].xz);
              regs[inst.dst] = {.val = bl.val & b.width_mask, .xz = bl.xz & b.width_mask};
            } else {
              regs[inst.dst] = shadow[inst.imm];
            }
            break;
          }
        }
        if constexpr (HasForce) {
          if (state.IsForcedUnchecked(b.sig)) {
            const StateBuffer::WordPair64 eff = state.ReadEffectiveU64Unchecked(b.sig);
            regs[inst.dst] = {.val = eff.val & b.width_mask, .xz = eff.xz & b.width_mask};
            break;
          }
        }
        regs[inst.dst] = ReadDrivenBinding(val_w, xz_w, b);
        break;
      }
      case BcOp::kLoadWideSliceConst:
        regs[inst.dst] = EvalBcWideConstSlice<HasForce>(state, val_w, xz_w, wide_bindings,
                                                        wide_const_slices[inst.imm]);
        break;
      case BcOp::kLoadWideSliceDyn:
        regs[inst.dst] = EvalBcWideDynSlice<HasForce>(state, val_w, xz_w, wide_bindings,
                                                      wide_dyn_slices[inst.imm], regs[inst.src1]);
        break;
      case BcOp::kLoadArrConst: {
        const BcArrConstReadMeta& cm = arr_const_reads[inst.imm];
        regs[inst.dst] = ReadBcArrayElem64(state, arr_bindings[cm.arr_slot], cm.linear);
        break;
      }
      case BcOp::kLoadArrDyn:
        regs[inst.dst] =
            EvalBcArrayDynRead(state, prog, arr_bindings, regs.data(), arr_read_metas[inst.imm]);
        break;
      case BcOp::kMove:
        regs[inst.dst] = regs[inst.src1];
        break;
      case BcOp::kResize: {
        const bool dst_sg = (inst.flags & BcInst::kFlagDstSigned) != 0u;
        const bool src_sg = (inst.flags & BcInst::kFlagSrcSigned) != 0u;
        const Fast4Val r = ResizeFast4(
            Fast4Val{regs[inst.src1].val, regs[inst.src1].xz, inst.src2, src_sg}, inst.width,
            dst_sg);
        regs[inst.dst] = {.val = r.val, .xz = r.xz};
        break;
      }
      case BcOp::kCast2State: {
        const uint64_t m = Fast4Mask64(inst.width);
        regs[inst.dst] = {.val = (regs[inst.src1].val & ~regs[inst.src1].xz) & m, .xz = 0u};
        break;
      }
      case BcOp::kUnary: {
        const auto uop = static_cast<ir::IrUnaryOp>(inst.subop);
        const uint64_t m = Fast4Mask64(inst.width);
        const BcReg& s = regs[inst.src1];
        if (uop == ir::IrUnaryOp::kMinus) {
          regs[inst.dst] = (s.xz == 0u) ? BcReg{(uint64_t{0} - s.val) & m, 0u} : BcReg{0u, m};
        } else if (uop == ir::IrUnaryOp::kBitNot) {
          regs[inst.dst] = {.val = (~s.val & ~s.xz) & m, .xz = s.xz & m};
        } else if (uop == ir::IrUnaryOp::kPlus) {
          regs[inst.dst] = {.val = s.val & m, .xz = s.xz & m};
        } else {
          const Fast4Val r = EvalUnarySelfDetFast4(uop, Fast4Val{s.val, s.xz, inst.width, false});
          regs[inst.dst] = {.val = r.val, .xz = r.xz};
        }
        break;
      }
      case BcOp::kBinary: {
        const auto bop = static_cast<ir::IrBinaryOp>(inst.subop);
        const bool sg = (inst.flags & BcInst::kFlagDstSigned) != 0u;
        const BcReg& l = regs[inst.src1];
        const BcReg& r = regs[inst.src2];
        Fast4Val out{};
        switch (bop) {
          case ir::IrBinaryOp::kLogAnd:
          case ir::IrBinaryOp::kLogOr:
          case ir::IrBinaryOp::kImplies:
          case ir::IrBinaryOp::kIff:
            out = EvalLogicalBinaryFast4(bop, Fast4Val{l.val, l.xz, 64u, false},
                                         Fast4Val{r.val, r.xz, 64u, false});
            break;
          case ir::IrBinaryOp::kShl:
          case ir::IrBinaryOp::kShr:
          case ir::IrBinaryOp::kAShl:
          case ir::IrBinaryOp::kAShr:
            out = EvalShiftFast4(bop, Fast4Val{l.val, l.xz, inst.width, sg},
                                 Fast4Val{r.val, r.xz, inst.imm, false}, inst.width, sg);
            break;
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
            out = EvalCmpFast4(bop, Fast4Val{l.val, l.xz, inst.width, sg},
                               Fast4Val{r.val, r.xz, inst.width, sg}, inst.width, sg);
            break;
          default:
            out = EvalArithBitFast4(bop, Fast4Val{l.val, l.xz, inst.width, sg},
                                    Fast4Val{r.val, r.xz, inst.width, sg}, inst.width, sg);
            break;
        }
        regs[inst.dst] = {.val = out.val, .xz = out.xz};
        break;
      }
      case BcOp::kSysFunc:
        regs[inst.dst] =
            EvalBcSysFunc(static_cast<BcSysFuncOp>(inst.subop), regs[inst.src1], inst.width);
        break;
      case BcOp::kInsideRange: {
        const BcInsideRangeMeta& rm = inside_range_metas[inst.imm];
        regs[inst.dst] = EvalBcInsideRangeAccum(regs[inst.dst], regs[rm.lhs_reg], regs[inst.src1],
                                                regs[inst.src2], rm);
        break;
      }
      case BcOp::kTernarySelect: {
        const BcReg& c = regs[inst.imm];
        const BcReg& t = regs[inst.src1];
        const BcReg& e = regs[inst.src2];
        if ((c.val & ~c.xz) != 0u) {
          regs[inst.dst] = t;
        } else if (c.xz == 0u) {
          regs[inst.dst] = e;
        } else {
          const uint64_t m = Fast4Mask64(inst.width);
          const uint64_t same_known = (~t.xz & ~e.xz) & ~(t.val ^ e.val);
          regs[inst.dst] = {.val = (t.val & same_known) & m, .xz = (~same_known) & m};
        }
        break;
      }
      case BcOp::kSliceConst: {
        const uint64_t m = Fast4Mask64(inst.width);
        regs[inst.dst] = {.val = (regs[inst.src1].val >> inst.subop) & m,
                          .xz = (regs[inst.src1].xz >> inst.subop) & m};
        break;
      }
      case BcOp::kSliceDyn: {
        const BcSliceMeta& sm = slice_metas[inst.imm];
        const BcReg& idx = regs[inst.src2];
        const uint64_t wm_full = Fast4Mask64(sm.width);
        const bool is_4s = (sm.flags & BcSliceMeta::kFourState) != 0u;
        if (idx.xz != 0u) {
          regs[inst.dst] = {.val = 0u, .xz = is_4s ? wm_full : 0u};
          break;
        }
        const int64_t raw_idx = ((sm.flags & BcSliceMeta::kIdxSigned) != 0u)
                                    ? Fast4SignExtend64(idx.val, sm.idx_width)
                                    : static_cast<int64_t>(idx.val);
        const int64_t adj = AddI64Wrap(raw_idx, static_cast<int64_t>(sm.index_offset));
        const int64_t phys_lsb =
            ((sm.flags & BcSliceMeta::kRawZeroBased) != 0u)
                ? adj
                : (((sm.flags & BcSliceMeta::kBaseDescending) != 0u)
                       ? SubI64Wrap(adj, static_cast<int64_t>(sm.base_lsb))
                       : SubI64Wrap(static_cast<int64_t>(sm.base_lsb), adj));
        BcReg out{.val = 0u, .xz = is_4s ? wm_full : 0u};
        if (const auto cl =
                ClipSliceWrite(phys_lsb, sm.width, 0, static_cast<int64_t>(sm.base_width));
            cl.has_value()) {
          const uint64_t wm = Fast4Mask64(cl->write_width);
          const uint64_t dm = wm << cl->src_bit_offset;
          const BcReg& base = regs[inst.src1];
          out.val = (out.val & ~dm) | (((base.val >> cl->dst_bit_offset) & wm) << cl->src_bit_offset);
          out.xz = (out.xz & ~dm) | (((base.xz >> cl->dst_bit_offset) & wm) << cl->src_bit_offset);
        }
        regs[inst.dst] = out;
        break;
      }
      case BcOp::kConcatAccum: {
        const BcReg& p = regs[inst.src1];
        if (inst.width >= 64u) {
          regs[inst.dst] = p;
        } else {
          const uint64_t pm = Fast4Mask64(inst.width);
          regs[inst.dst].val = (regs[inst.dst].val << inst.width) | (p.val & pm);
          regs[inst.dst].xz = (regs[inst.dst].xz << inst.width) | (p.xz & pm);
        }
        break;
      }
      case BcOp::kReplicate: {
        const uint64_t um = Fast4Mask64(inst.width);
        const uint64_t uv = regs[inst.src1].val & um;
        const uint64_t ux = regs[inst.src1].xz & um;
        uint64_t ov = 0u;
        uint64_t ox = 0u;
        for (uint16_t k = 0u; k < inst.src2; ++k) {
          ov = (inst.width >= 64u) ? uv : ((ov << inst.width) | uv);
          ox = (inst.width >= 64u) ? ux : ((ox << inst.width) | ux);
        }
        regs[inst.dst] = {.val = ov, .xz = ox};
        break;
      }
      case BcOp::kJump:
        if (inst.imm < pc && ++back_edges > max_back_edges) {
          return false;
        }
        pc = inst.imm;
        break;
      case BcOp::kJumpIfFalse:
        if ((regs[inst.src1].val & ~regs[inst.src1].xz) == 0u) pc = inst.imm;
        break;
      case BcOp::kJumpIfTrue:
        if ((regs[inst.src1].val & ~regs[inst.src1].xz) != 0u) pc = inst.imm;
        break;
      case BcOp::kJumpIfKnownFalse:
        if (regs[inst.src1].val == 0u && regs[inst.src1].xz == 0u) pc = inst.imm;
        break;
      case BcOp::kCaseEqJump: {
        const BcReg& s = regs[inst.src1];
        const BcReg& p = regs[inst.src2];
        const auto kind = static_cast<ir::IrCaseKind>(inst.subop);
        bool eq = false;
        if (kind == ir::IrCaseKind::kCase) {
          eq = (s.val == p.val) && (s.xz == p.xz);
        } else if (kind == ir::IrCaseKind::kCasez) {
          const uint64_t care = (~((s.val & s.xz) | (p.val & p.xz))) & Fast4Mask64(inst.width);
          eq = (((s.val ^ p.val) | (s.xz ^ p.xz)) & care) == 0u;
        } else {
          const uint64_t care = (~(s.xz | p.xz)) & Fast4Mask64(inst.width);
          eq = ((s.val ^ p.val) & care) == 0u;
        }
        if (eq) pc = inst.imm;
        break;
      }
      case BcOp::kStoreLocal: {
        const bool dst_sg = (inst.flags & BcInst::kFlagDstSigned) != 0u;
        const bool src_sg = (inst.flags & BcInst::kFlagSrcSigned) != 0u;
        const bool is_4s = (inst.flags & BcInst::kFlagFourState) != 0u;
        Fast4Val v = ResizeForAssignFast4(
            Fast4Val{regs[inst.src1].val, regs[inst.src1].xz, inst.src2, src_sg}, inst.width,
            dst_sg);
        if (!is_4s) {
          v.val &= ~v.xz;
          v.xz = 0u;
        }
        regs[inst.dst] = {.val = v.val, .xz = v.xz};
        break;
      }
      case BcOp::kStoreLocalSlice: {
        const uint64_t lm = Fast4Mask64(inst.src2);
        const uint64_t wm = Fast4Mask64(inst.width);
        const uint64_t sm = (wm << inst.subop) & lm;
        uint64_t nv = (regs[inst.dst].val & ~sm) | (((regs[inst.src1].val & wm) << inst.subop) & sm);
        uint64_t nx = (regs[inst.dst].xz & ~sm) | (((regs[inst.src1].xz & wm) << inst.subop) & sm);
        if ((inst.flags & BcInst::kFlagFourState) == 0u) {
          nv &= ~nx;
          nx = 0u;
        }
        regs[inst.dst] = {.val = nv, .xz = nx};
        break;
      }
      case BcOp::kStoreLocalDynSl: {
        const BcReg& idx = regs[inst.src2];
        if (idx.xz != 0u) break;
        const int64_t lsb = ((inst.flags & BcInst::kFlagSrcSigned) != 0u)
                                ? Fast4SignExtend64(idx.val, inst.subop)
                                : static_cast<int64_t>(idx.val);
        const auto cl = ClipSliceWrite(lsb, inst.width, 0, static_cast<int64_t>(inst.imm));
        if (!cl.has_value()) break;
        const uint64_t wm = Fast4Mask64(cl->write_width);
        const uint64_t sm = wm << cl->dst_bit_offset;
        uint64_t nv = (regs[inst.dst].val & ~sm) |
                      (((regs[inst.src1].val >> cl->src_bit_offset) & wm) << cl->dst_bit_offset);
        uint64_t nx = (regs[inst.dst].xz & ~sm) |
                      (((regs[inst.src1].xz >> cl->src_bit_offset) & wm) << cl->dst_bit_offset);
        if ((inst.flags & BcInst::kFlagFourState) == 0u) {
          nv &= ~nx;
          nx = 0u;
        }
        regs[inst.dst] = {.val = nv, .xz = nx};
        break;
      }
      case BcOp::kStoreSigBlock:
      case BcOp::kStoreSigNba: {
        const bool nba = (inst.op == BcOp::kStoreSigNba);
        const BcSigBinding& b = bindings[inst.dst];
        const BcReg& v = regs[inst.src1];
        const auto sl_w = static_cast<uint8_t>(inst.src2);
        if (!nba) {
          if constexpr (HasShadow) {
            if (sl_w == 0u) {
              update_shadow_full(inst.dst, b, v.val, v.xz);
            } else {
              update_shadow_slice(inst.dst, b, v.val, v.xz, inst.subop, sl_w);
            }
          }
        }
        emit_sig_write(b, v.val, v.xz, inst.subop, sl_w, nba);
        break;
      }
      case BcOp::kStoreSigBlockDyn:
      case BcOp::kStoreSigNbaDyn: {
        const bool nba = (inst.op == BcOp::kStoreSigNbaDyn);
        const BcReg& idx = regs[inst.src2];
        if (idx.xz != 0u) break;
        const BcSigBinding& b = bindings[inst.dst];
        const int64_t lsb = ((inst.flags & BcInst::kFlagSrcSigned) != 0u)
                                ? Fast4SignExtend64(idx.val, inst.subop)
                                : static_cast<int64_t>(idx.val);
        const auto cl = ClipSliceWrite(lsb, inst.width, 0, static_cast<int64_t>(b.width));
        if (!cl.has_value()) break;
        const uint64_t wm = Fast4Mask64(cl->write_width);
        const uint64_t sv = (regs[inst.src1].val >> cl->src_bit_offset) & wm;
        const uint64_t sx = (regs[inst.src1].xz >> cl->src_bit_offset) & wm;
        const auto dst_lsb = static_cast<uint8_t>(cl->dst_bit_offset);
        const auto wr_w = static_cast<uint8_t>(cl->write_width);
        if (!nba) {
          if constexpr (HasShadow) {
            update_shadow_slice(inst.dst, b, sv, sx, dst_lsb, wr_w);
          }
        }
        emit_sig_write(b, sv, sx, dst_lsb, wr_w, nba);
        break;
      }
      case BcOp::kStoreNetCont: {
        if (proc.cont_net_target.has_value()) {
          const ir::NetDriverTarget& nt = *proc.cont_net_target;
          const BcReg& r = regs[inst.src1];
          log.net_writes.push_back(SimWriteLog::NetDriverWrite{
              .proc = proc.id,
              .net = nt.net,
              .driver = nt.driver,
              .value = PackFast4ToLogic4(MakeFast4(r.val, r.xz, inst.width, false)),
          });
        }
        break;
      }
    }
  }

  if (prog.num_locals > 0u && locals != nullptr) {
    const size_t n = std::min<size_t>(prog.num_locals, locals->size());
    if (prog.repack_all_locals) {
      for (size_t i = 0u; i < n; ++i) {
        const BcLocalMeta& lm = prog.local_metas[i];
        (*locals)[i] = PackFast4ToLogic4(MakeFast4(
            regs[i].val, regs[i].xz, lm.width, (lm.flags & BcSigBinding::kFlagSigned) != 0u));
      }
    } else {
      uint64_t mask = prog.written_local_mask;
      while (mask != 0u) {
        const auto i = static_cast<size_t>(std::countr_zero(mask));
        mask &= (mask - 1u);
        if (i < n) {
          const BcLocalMeta& lm = prog.local_metas[i];
          (*locals)[i] = PackFast4ToLogic4(MakeFast4(
              regs[i].val, regs[i].xz, lm.width, (lm.flags & BcSigBinding::kFlagSigned) != 0u));
        }
      }
    }
  }
  return true;
}

}  // namespace

bool TryEvalTemplateBytecodeProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                    const DesignLayoutCertificate& cert,
                                    const TemplateBytecodeRuntime& bc_rt) {
  if (!cert.valid || pctx.record_branches || pctx.record_cov || pctx.warn_two_state ||
      pctx.xprop_mode != XPropMode::kOff) {
    return false;
  }
  const BcProgram* prog = bc_rt.ProgramForProcess(proc.id);
  if (prog == nullptr) return false;
  const auto bindings = bc_rt.BindingsForProcess(proc.id);
  const auto wide_bindings = bc_rt.WideBindingsForProcess(proc.id);
  const auto arr_bindings = bc_rt.ArrayBindingsForProcess(proc.id);
  const bool has_force = pctx.state.HasAnyActiveForce();
  const bool has_shadow = prog->has_blocking_sig_writes;
  const size_t saved_direct = pctx.log.direct_writes.size();
  const size_t saved_nba = pctx.log.nba_sig_writes.size();
  const size_t saved_net = pctx.log.net_writes.size();
  const size_t saved_nb =
      (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_blocking_writes.size() : 0u;
  const size_t saved_nn =
      (pctx.narrow_log != nullptr) ? pctx.narrow_log->narrow_nba_writes.size() : 0u;
  const uint64_t max_back_edges =
      (pctx.max_loop_iters > 0u)
          ? std::min<uint64_t>(pctx.max_loop_iters - 1u, kMaxBcLoopBackEdges)
          : kMaxBcLoopBackEdges;
  bool ok = false;
  if (!has_force && !has_shadow) {
    ok = ExecBytecodeLoop<false, false>(*prog, bindings, wide_bindings, arr_bindings, pctx.state,
                                        proc, pctx.locals, pctx.log, pctx.narrow_log,
                                        max_back_edges);
  } else if (!has_force && has_shadow) {
    ok = ExecBytecodeLoop<false, true>(*prog, bindings, wide_bindings, arr_bindings, pctx.state,
                                       proc, pctx.locals, pctx.log, pctx.narrow_log,
                                       max_back_edges);
  } else if (has_force && !has_shadow) {
    ok = ExecBytecodeLoop<true, false>(*prog, bindings, wide_bindings, arr_bindings, pctx.state,
                                       proc, pctx.locals, pctx.log, pctx.narrow_log,
                                       max_back_edges);
  } else {
    ok = ExecBytecodeLoop<true, true>(*prog, bindings, wide_bindings, arr_bindings, pctx.state,
                                      proc, pctx.locals, pctx.log, pctx.narrow_log, max_back_edges);
  }
  if (!ok) {
    pctx.log.direct_writes.resize(saved_direct);
    pctx.log.nba_sig_writes.resize(saved_nba);
    pctx.log.net_writes.resize(saved_net);
    if (pctx.narrow_log != nullptr) {
      pctx.narrow_log->narrow_blocking_writes.resize(saved_nb);
      pctx.narrow_log->narrow_nba_writes.resize(saved_nn);
    }
    return false;
  }
  ++pctx.log.fastpath_evals;
  return true;
}

template <typename Vec>
inline void ReserveGeometric(Vec& vec, size_t add) {
  const size_t need = vec.size() + add;
  if (need > vec.capacity()) {
    vec.reserve(std::max(need, vec.capacity() * 2u));
  }
}

void FlushNarrowBlockingToDirect(NarrowWriteLog& nlog, SimWriteLog& log) {
  if (nlog.narrow_blocking_writes.empty()) return;
  ReserveGeometric(log.direct_writes, nlog.narrow_blocking_writes.size());
  for (const NarrowWrite64& w : nlog.narrow_blocking_writes) {
    log.direct_writes.push_back(SimWriteLog::DirectWrite{
        .proc = w.driver,
        .sig = w.sig,
        .slice_lsb = (w.slice_width > 0u) ? std::optional<int64_t>(w.slice_lsb) : std::nullopt,
        .slice_width = w.slice_width,
        .value = BoxNarrowWrite(w),
    });
  }
  nlog.narrow_blocking_writes.clear();
}

void FlushNarrowNbaToBoxed(NarrowWriteLog& nlog, SimWriteLog& log) {
  if (nlog.narrow_nba_writes.empty()) return;
  ReserveGeometric(log.nba_sig_writes, nlog.narrow_nba_writes.size());
  for (const NarrowWrite64& w : nlog.narrow_nba_writes) {
    log.nba_sig_writes.push_back(SimWriteLog::NbaSigEntry{
        .proc = w.driver,
        .sig = w.sig,
        .slice_lsb = (w.slice_width > 0u) ? std::optional<int64_t>(w.slice_lsb) : std::nullopt,
        .slice_width = w.slice_width,
        .value = BoxNarrowWrite(w),
    });
  }
  nlog.narrow_nba_writes.clear();
}

void FilterUnchangedNarrowWrites(const StateBuffer& state, std::span<const uint8_t> unique_flags,
                                 std::vector<NarrowWrite64>& writes, size_t start_idx,
                                 uint8_t req_flag) noexcept {
  const size_t sz = writes.size();
  if (start_idx >= sz) return;
  auto can_drop = [&](const NarrowWrite64& w) noexcept -> bool {
    return w.slice_width == 0u && w.sig.IsValid() && w.sig.Index() < unique_flags.size() &&
           (unique_flags[w.sig.Index()] & req_flag) != 0u &&
           state.DrivenEqualsNarrow64Unchecked(w.sig, w.val, w.xz);
  };
  if (sz == start_idx + 1u) [[likely]] {
    if (can_drop(writes[start_idx])) writes.pop_back();
    return;
  }
  size_t widx = start_idx;
  for (size_t i = start_idx; i < sz; ++i) {
    if (can_drop(writes[i])) continue;
    if (widx != i) writes[widx] = writes[i];
    ++widx;
  }
  writes.resize(widx);
}

}  // namespace svpp::sim::detail

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::CommitNarrow64Write(const ir::SimDesign& design, StateBuffer& state,
                                       const NarrowWrite64& w) {
  if (!w.sig.IsValid() || w.sig.Index() >= design.signals.size()) return;
  if (xprop_overlay_ != nullptr) {
    RecordXPropOverlaySigWrite(design, state, w.sig, BoxNarrowWrite(w),
                               (w.slice_width > 0u) ? std::optional<int64_t>(w.slice_lsb)
                                                    : std::nullopt,
                               w.slice_width, false);
    return;
  }
  if (!proc_assigns.empty() && !in_proc_assign_commit_ && proc_assigns.contains(w.sig.raw)) {
    return;
  }
  const size_t sidx = w.sig.Index();
  const ir::SimSignal& meta = design.signals[sidx];
  if (meta.backing_net.IsValid()) InvalidateNetDirectWrite(design, w.sig);
  const uint8_t hflags =
      (sidx < signal_hook_flags_.size()) ? signal_hook_flags_[sidx] : static_cast<uint8_t>(0xFFu);
  const bool need_slow_fallback =
      (!meta.four_state && w.xz != 0u) ||
      (gls_timing != nullptr && !in_gls_commit_ && gls_timing->IsTimedSignal(w.sig)) ||
      ((gate_switch != nullptr || gls_timing != nullptr) &&
       (hflags & kHookGlsOrGateSwitch) != 0u);
  if (need_slow_fallback) [[unlikely]] {
    const Logic4 boxed = BoxNarrowWrite(w);
    if (w.slice_width == 0u) {
      CommitSignalWrite(design, state, w.sig, boxed, w.driver);
    } else if (const auto cur = state.ReadDriven(w.sig); cur.has_value()) {
      CommitSignalWrite(design, state, w.sig,
                        ApplySliceWrite(*cur, boxed, static_cast<int64_t>(w.slice_lsb),
                                        w.slice_width),
                        w.driver);
    }
    return;
  }

  StateBuffer::WordPair64 prev_eff{};
  StateBuffer::WordPair64 new_eff{};
  if (!state.DepositNarrow64WithChange(w.sig, w.val, w.xz, w.slice_lsb, w.slice_width, prev_eff,
                                       new_eff)) {
    return;
  }

  const bool no_observers =
      !phase_profile_enabled_ && lp_prev_state.empty() && !debugger.HasActiveBreakpoints() &&
      !HookWantsSignalChanges() &&
      (owner_kernel_ == nullptr || owner_kernel_->code_cov_ == nullptr) && !vcd.IsOpen();
  if (no_observers && (hflags & ~kHookStaticFanout) == 0u) [[likely]] {
    if ((hflags & kHookStaticFanout) != 0u) {
      for (ProcessId pid : static_fanout[sidx]) {
        if (pid != w.driver) EnqueueActive(pid);
      }
    }
    return;
  }

  const Logic4 prev =
      PackFast4ToLogic4(MakeFast4(prev_eff.val, prev_eff.xz, meta.width, meta.is_signed));
  const Logic4 cur =
      PackFast4ToLogic4(MakeFast4(new_eff.val, new_eff.xz, meta.width, meta.is_signed));
  OnSignalChanged(w.sig, prev, cur, w.driver);
}

void Kernel::Impl::FlushWorkerNarrowNbaLogs(uint32_t active_workers) {
  bool any_boxed = !nba_signal_queue.empty();
  for (uint32_t p = 0u; p < active_workers && !any_boxed; ++p) {
    if (!parallel_logs[p].nba_sig_writes.empty()) any_boxed = true;
  }
  if (!any_boxed) {
    size_t add_total = 0u;
    for (uint32_t p = 0u; p < active_workers && p < parallel_narrow_logs.size(); ++p) {
      add_total += parallel_narrow_logs[p].narrow_nba_writes.size();
    }
    if (add_total > 0u) {
      ReserveGeometric(narrow_nba_queue, add_total);
      for (uint32_t p = 0u; p < active_workers && p < parallel_narrow_logs.size(); ++p) {
        const auto& src = parallel_narrow_logs[p].narrow_nba_writes;
        narrow_nba_queue.insert(narrow_nba_queue.end(), src.begin(), src.end());
      }
    }
    return;
  }
  for (uint32_t p = 0u; p < active_workers; ++p) {
    for (auto& w : parallel_logs[p].nba_sig_writes) {
      nba_signal_queue.push_back(NbaSignalWrite{
          .sig = w.sig,
          .slice_lsb = w.slice_lsb,
          .slice_width = w.slice_width,
          .value = std::move(w.value),
          .driver = w.proc,
      });
    }
    if (p < parallel_narrow_logs.size()) {
      for (const NarrowWrite64& nw : parallel_narrow_logs[p].narrow_nba_writes) {
        nba_signal_queue.push_back(NbaSignalWrite{
            .sig = nw.sig,
            .slice_lsb =
                (nw.slice_width > 0u) ? std::optional<int64_t>(nw.slice_lsb) : std::nullopt,
            .slice_width = nw.slice_width,
            .value = BoxNarrowWrite(nw),
            .driver = nw.driver,
        });
      }
    }
  }
}

void Kernel::Impl::MaterializeNarrowNbaQueue() {
  if (narrow_nba_queue.empty()) return;
  std::vector<NbaSignalWrite> materialized;
  materialized.reserve(narrow_nba_queue.size() + nba_signal_queue.size());
  for (const NarrowWrite64& nw : narrow_nba_queue) {
    materialized.push_back(NbaSignalWrite{
        .sig = nw.sig,
        .slice_lsb = (nw.slice_width > 0u) ? std::optional<int64_t>(nw.slice_lsb) : std::nullopt,
        .slice_width = nw.slice_width,
        .value = BoxNarrowWrite(nw),
        .driver = nw.driver,
    });
  }
  narrow_nba_queue.clear();
  for (auto& existing : nba_signal_queue) {
    materialized.push_back(std::move(existing));
  }
  nba_signal_queue = std::move(materialized);
}

}  // namespace svpp::sim
