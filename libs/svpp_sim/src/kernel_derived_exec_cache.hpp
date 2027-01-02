// =============================================================================
// svpp_sim/src/kernel_derived_exec_cache.hpp — Derived Execution Artifact Cache
// =============================================================================

/// @file kernel_derived_exec_cache.hpp
/// @brief Compile-time ABI fingerprint, bit-packing helpers, and FlatBuffers
///        `BcProgram` codec/validator for caching derived execution tables
///        (`PartitionPlan`, `TemplateBytecodeRuntime`, `SvaFastMeta[]`).

#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "kernel_sva_fastpath_expr.hpp"
#include "kernel_sva_state.hpp"
#include "kernel_template_bc.hpp"
#include "svpp/cache/derived_exec_generated.h"
#include "svpp/ir/codec.hpp"
#include "svpp/ir/partition.hpp"

namespace svpp::sim::detail {

/// Canonical schema tag embedded in `DerivedExecArtifact` FlatBuffers payloads.
inline constexpr std::string_view kDerivedExecSchemaTag = "svpp.derived_exec/1";

/// Computes a compile-time 64-bit ABI fingerprint folding `ir::kIrCacheLayoutFingerprint`,
/// POD struct layouts, maximum enum enumerators, and bytecode VM limits.
[[nodiscard]] constexpr uint64_t ComputeDerivedExecAbiVersion() noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix_u64 = [&](uint64_t v) noexcept {
    for (uint32_t i = 0u; i < 8u; ++i) {
      h ^= (v >> (i * 8u)) & 0xFFu;
      h *= 1099511628211ULL;
    }
  };
  mix_u64(1u);  // Derived execution artifact format revision.
  mix_u64(ir::kIrCacheLayoutFingerprint);
  mix_u64(static_cast<uint64_t>(sizeof(ir::PartitionPlan)));
  mix_u64(static_cast<uint64_t>(sizeof(BcInst)));
  mix_u64(static_cast<uint64_t>(sizeof(BcReg)));
  mix_u64(static_cast<uint64_t>(sizeof(BcSliceMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcWideConstSliceMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcWideDynSliceMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcArrConstReadMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcArrReadMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcInsideRangeMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcSigMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcWideSigMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcArrayMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcArrayDim)));
  mix_u64(static_cast<uint64_t>(sizeof(BcLocalMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(BcSigBinding)));
  mix_u64(static_cast<uint64_t>(sizeof(BcWideSigBinding)));
  mix_u64(static_cast<uint64_t>(sizeof(BcArrayBinding)));
  mix_u64(static_cast<uint64_t>(sizeof(SvaFastMeta)));
  mix_u64(static_cast<uint64_t>(BcOp::kStoreNetCont));
  mix_u64(static_cast<uint64_t>(BcSysFuncOp::kClog2));
  mix_u64(static_cast<uint64_t>(SvaFastKind::kNonOverlapBoolImpl));
  mix_u64(static_cast<uint64_t>(DisablePredKind::kBitNot));
  mix_u64(static_cast<uint64_t>(TemplateBytecodeRuntime::kMaxRegs));
  mix_u64(static_cast<uint64_t>(TemplateBytecodeRuntime::kMaxSigBindings));
  mix_u64(static_cast<uint64_t>(TemplateBytecodeRuntime::kMaxWideSigBindings));
  mix_u64(static_cast<uint64_t>(TemplateBytecodeRuntime::kMaxArrayBindings));
  mix_u64(static_cast<uint64_t>(TemplateBytecodeRuntime::kMaxCodeSize));
  mix_u64(static_cast<uint64_t>(BcArrReadMeta::kMaxDims));
  return h;
}

/// Compile-time ABI version constant folded into derived-exec cache keys and headers.
inline constexpr uint64_t kDerivedExecAbiVersion = ComputeDerivedExecAbiVersion();

inline constexpr uint8_t kBcProgFlagRepackAll = 1u << 0;
inline constexpr uint8_t kBcProgFlagHasBlockWrites = 1u << 1;
inline constexpr uint8_t kBcProgFlagIsContNet = 1u << 2;
inline constexpr uint8_t kBcProgFlagFromTemplate = 1u << 3;

[[nodiscard]] constexpr bool ValidBcWidth64(uint32_t w) noexcept { return w >= 1u && w <= 64u; }

template <typename FbT, typename SrcRange, typename Fn>
inline auto PackFbStructs(flatbuffers::FlatBufferBuilder& fbb, const SrcRange& src, Fn&& fn) {
  std::vector<FbT> tmp;
  tmp.reserve(src.size());
  for (const auto& item : src) tmp.push_back(fn(item));
  return fbb.CreateVectorOfStructs(tmp);
}

template <typename IdT>
inline auto PackFbRawIds(flatbuffers::FlatBufferBuilder& fbb, const std::vector<IdT>& ids) {
  std::vector<uint32_t> raw(ids.size());
  for (size_t i = 0u; i < ids.size(); ++i) raw[i] = ids[i].raw;
  return fbb.CreateVector(raw);
}

template <typename FbT, typename DstT, typename Fn>
inline void UnpackFbStructs(const flatbuffers::Vector<const FbT*>* vec, std::vector<DstT>& dst,
                            Fn&& fn) {
  if (vec == nullptr) return;
  dst.reserve(vec->size());
  for (const FbT* item : *vec) dst.push_back(fn(*item));
}

template <typename IdT>
inline void UnpackFbRawIds(const flatbuffers::Vector<uint32_t>* vec, std::vector<IdT>& dst) {
  if (vec == nullptr) return;
  dst.reserve(vec->size());
  for (uint32_t raw : *vec) dst.emplace_back(raw);
}

[[nodiscard]] inline std::vector<uint8_t> PackBoolBits(const std::vector<bool>& bits) {
  std::vector<uint8_t> out((bits.size() + 7u) / 8u, 0u);
  for (size_t i = 0u; i < bits.size(); ++i) {
    if (bits[i]) out[i >> 3u] = static_cast<uint8_t>(out[i >> 3u] | (1u << (i & 7u)));
  }
  return out;
}

[[nodiscard]] inline bool UnpackBoolBits(const flatbuffers::Vector<uint8_t>* vec, size_t nbits,
                                         std::vector<bool>& out) {
  const size_t nbytes = (nbits + 7u) / 8u;
  if (nbytes == 0u) {
    if (vec != nullptr && vec->size() != 0u) return false;
    out.clear();
    return true;
  }
  if (vec == nullptr || vec->size() != nbytes) return false;
  if ((nbits & 7u) != 0u) {
    const auto tail_mask = static_cast<uint8_t>(~((1u << (nbits & 7u)) - 1u));
    if ((vec->Get(static_cast<flatbuffers::uoffset_t>(nbytes - 1u)) & tail_mask) != 0u) {
      return false;
    }
  }
  out.assign(nbits, false);
  for (size_t i = 0u; i < nbits; ++i) {
    out[i] = ((vec->Get(static_cast<flatbuffers::uoffset_t>(i >> 3u)) >> (i & 7u)) & 1u) != 0u;
  }
  return true;
}

[[nodiscard]] inline flatbuffers::Offset<cache::BcProgramFb> SerializeBcProgramFb(
    flatbuffers::FlatBufferBuilder& fbb, const BcProgram& p) {
  const auto code = PackFbStructs<cache::BcInstFb>(fbb, p.code, [](const BcInst& i) {
    return cache::BcInstFb(static_cast<uint8_t>(i.op), i.subop, i.width, i.flags, i.dst, i.src1,
                           i.src2, i.imm);
  });
  const auto consts = PackFbStructs<cache::BcRegFb>(
      fbb, p.consts, [](const BcReg& c) { return cache::BcRegFb(c.val, c.xz); });
  const auto slices = PackFbStructs<cache::BcSliceMetaFb>(fbb, p.slice_metas, [](const auto& s) {
    return cache::BcSliceMetaFb(s.base_lsb, s.index_offset, s.base_width, s.width, s.idx_width,
                                s.flags);
  });
  const auto wc = PackFbStructs<cache::BcWideConstSliceMetaFb>(
      fbb, p.wide_const_slices, [](const auto& s) {
        return cache::BcWideConstSliceMetaFb(s.bit_lo, s.wide_slot, s.width, s.src_bit_offset,
                                             s.write_width, s.four_state);
      });
  const auto wd =
      PackFbStructs<cache::BcWideDynSliceMetaFb>(fbb, p.wide_dyn_slices, [](const auto& s) {
        return cache::BcWideDynSliceMetaFb(s.clip_lo, s.clip_hi, s.cur_off, s.base_lsb,
                                           s.index_offset, s.wide_slot, s.width, s.idx_width,
                                           s.flags);
      });
  const auto ac = PackFbStructs<cache::BcArrConstReadMetaFb>(
      fbb, p.arr_const_reads,
      [](const auto& a) { return cache::BcArrConstReadMetaFb(a.linear, a.arr_slot, a.pad); });
  const auto ad = PackFbStructs<cache::BcArrReadMetaFb>(fbb, p.arr_read_metas, [](const auto& a) {
    return cache::BcArrReadMetaFb(a.arr_slot, a.num_dims, a.idx_signed_mask,
                                  std::span<const uint16_t, 8>(a.idx_regs),
                                  std::span<const uint8_t, 8>(a.idx_widths));
  });
  const auto ir =
      PackFbStructs<cache::BcInsideRangeMetaFb>(fbb, p.inside_range_metas, [](const auto& r) {
        return cache::BcInsideRangeMetaFb(r.lhs_reg, r.lhs_width, r.lo_width, r.hi_width, r.flags);
      });
  const auto sm = PackFbStructs<cache::BcSigMetaFb>(
      fbb, p.sig_metas, [](const auto& m) { return cache::BcSigMetaFb(m.width, m.flags); });
  const auto wsm = PackFbStructs<cache::BcWideSigMetaFb>(
      fbb, p.wide_sig_metas, [](const auto& m) { return cache::BcWideSigMetaFb(m.width); });
  const auto am = PackFbStructs<cache::BcArrayMetaFb>(fbb, p.arr_metas, [](const auto& m) {
    return cache::BcArrayMetaFb(m.elem_width, m.flags, m.num_dims, m.pad, m.dim_offset);
  });
  const auto dims = PackFbStructs<cache::BcArrayDimFb>(
      fbb, p.array_dims,
      [](const auto& d) { return cache::BcArrayDimFb(d.left, d.right, d.count); });
  const auto lm = PackFbStructs<cache::BcLocalMetaFb>(
      fbb, p.local_metas, [](const auto& l) { return cache::BcLocalMetaFb(l.width, l.flags); });
  const auto pf = static_cast<uint8_t>((p.repack_all_locals ? kBcProgFlagRepackAll : 0u) |
                                       (p.has_blocking_sig_writes ? kBcProgFlagHasBlockWrites : 0u) |
                                       (p.is_cont_net ? kBcProgFlagIsContNet : 0u) |
                                       (p.from_template ? kBcProgFlagFromTemplate : 0u));
  return cache::CreateBcProgramFb(
      fbb, code, consts, slices, wc, wd, ac, ad, ir, PackFbRawIds(fbb, p.template_sig_refs), sm,
      PackFbRawIds(fbb, p.template_wide_sig_refs), wsm, PackFbRawIds(fbb, p.template_arr_refs), am,
      dims, lm, p.written_local_mask, p.num_regs, p.num_locals, pf);
}

[[nodiscard]] inline bool ValidateBcInst(const BcInst& ins, size_t pc_idx,
                                         const BcProgram& p) noexcept {
  if (static_cast<uint8_t>(ins.op) > static_cast<uint8_t>(BcOp::kStoreNetCont)) return false;
  const uint16_t nr = p.num_regs;
  const uint16_t nl = p.num_locals;
  const size_t nsig = p.template_sig_refs.size();
  const size_t csz = p.code.size();
  switch (ins.op) {
    case BcOp::kConst:
      return ins.dst < nr && ins.imm < p.consts.size();
    case BcOp::kLoadSig:
      return ins.dst < nr && ins.imm < nsig;
    case BcOp::kLoadWideSliceConst:
      return ins.dst < nr && ins.imm < p.wide_const_slices.size();
    case BcOp::kLoadWideSliceDyn:
      return ins.dst < nr && ins.src1 < nr && ins.imm < p.wide_dyn_slices.size();
    case BcOp::kLoadArrConst:
      return ins.dst < nr && ins.imm < p.arr_const_reads.size();
    case BcOp::kLoadArrDyn:
      return ins.dst < nr && ins.imm < p.arr_read_metas.size();
    case BcOp::kMove:
    case BcOp::kCast2State:
    case BcOp::kConcatAccum:
    case BcOp::kReplicate:
      return ins.dst < nr && ins.src1 < nr && ValidBcWidth64(ins.width);
    case BcOp::kUnary:
      return ins.dst < nr && ins.src1 < nr && ValidBcWidth64(ins.width) &&
             ins.subop <= static_cast<uint8_t>(ir::IrUnaryOp::kRedXnor);
    case BcOp::kSliceConst:
      return ins.dst < nr && ins.src1 < nr && ins.subop < 64u && ValidBcWidth64(ins.width);
    case BcOp::kResize:
      return ins.dst < nr && ins.src1 < nr && ValidBcWidth64(ins.width) && ValidBcWidth64(ins.src2);
    case BcOp::kBinary: {
      if (ins.dst >= nr || ins.src1 >= nr || ins.src2 >= nr || !ValidBcWidth64(ins.width) ||
          ins.subop > static_cast<uint8_t>(ir::IrBinaryOp::kIff)) {
        return false;
      }
      const auto bop = static_cast<ir::IrBinaryOp>(ins.subop);
      if (bop == ir::IrBinaryOp::kShl || bop == ir::IrBinaryOp::kShr ||
          bop == ir::IrBinaryOp::kAShl || bop == ir::IrBinaryOp::kAShr) {
        return ValidBcWidth64(ins.imm);
      }
      return true;
    }
    case BcOp::kSysFunc:
      return ins.dst < nr && ins.src1 < nr && ValidBcWidth64(ins.width) &&
             ins.subop <= static_cast<uint8_t>(BcSysFuncOp::kClog2);
    case BcOp::kInsideRange:
      return ins.dst < nr && ins.src1 < nr && ins.src2 < nr &&
             ins.imm < p.inside_range_metas.size();
    case BcOp::kTernarySelect:
      return ins.dst < nr && ins.src1 < nr && ins.src2 < nr && ins.imm < nr &&
             ValidBcWidth64(ins.width);
    case BcOp::kSliceDyn:
      return ins.dst < nr && ins.src1 < nr && ins.src2 < nr && ins.imm < p.slice_metas.size();
    case BcOp::kJump:
      return ins.imm <= csz;
    case BcOp::kJumpIfFalse:
    case BcOp::kJumpIfTrue:
    case BcOp::kJumpIfKnownFalse:
      return ins.src1 < nr && ins.imm > pc_idx && ins.imm <= csz;
    case BcOp::kCaseEqJump:
      return ins.src1 < nr && ins.src2 < nr && ins.imm > pc_idx && ins.imm <= csz &&
             ValidBcWidth64(ins.width) &&
             ins.subop <= static_cast<uint8_t>(ir::IrCaseKind::kCasez);
    case BcOp::kStoreLocal:
      return ins.dst < nl && ins.src1 < nr && ValidBcWidth64(ins.width) && ValidBcWidth64(ins.src2);
    case BcOp::kStoreLocalSlice:
      return ins.dst < nl && ins.src1 < nr && ins.subop < 64u && ValidBcWidth64(ins.width) &&
             ValidBcWidth64(ins.src2);
    case BcOp::kStoreLocalDynSl:
      return ins.dst < nl && ins.src1 < nr && ins.src2 < nr && ValidBcWidth64(ins.width) &&
             ValidBcWidth64(ins.imm) &&
             ((ins.flags & BcInst::kFlagSrcSigned) == 0u || ValidBcWidth64(ins.subop));
    case BcOp::kStoreSigBlock:
    case BcOp::kStoreSigNba:
      return ins.dst < nsig && ins.src1 < nr && ins.src2 <= 64u &&
             (ins.src2 == 0u || ins.subop < 64u);
    case BcOp::kStoreSigBlockDyn:
    case BcOp::kStoreSigNbaDyn:
      return ins.dst < nsig && ins.src1 < nr && ins.src2 < nr && ValidBcWidth64(ins.width) &&
             ((ins.flags & BcInst::kFlagSrcSigned) == 0u || ValidBcWidth64(ins.subop));
    case BcOp::kStoreNetCont:
      return ins.src1 < nr && ValidBcWidth64(ins.width);
  }
  return false;
}

[[nodiscard]] inline bool HydrateBcProgramFb(const cache::BcProgramFb* pf, BcProgram& p) {
  if (pf == nullptr || pf->code() == nullptr || pf->code()->empty() ||
      pf->code()->size() > TemplateBytecodeRuntime::kMaxCodeSize ||
      pf->num_regs() > TemplateBytecodeRuntime::kMaxRegs || pf->num_locals() > pf->num_regs()) {
    return false;
  }
  const uint8_t fl = pf->flags();
  if ((fl & ~0x0Fu) != 0u) return false;
  p.written_local_mask = pf->written_local_mask();
  p.num_regs = pf->num_regs();
  p.num_locals = pf->num_locals();
  p.repack_all_locals = (fl & kBcProgFlagRepackAll) != 0u;
  p.has_blocking_sig_writes = (fl & kBcProgFlagHasBlockWrites) != 0u;
  p.is_cont_net = (fl & kBcProgFlagIsContNet) != 0u;
  p.from_template = (fl & kBcProgFlagFromTemplate) != 0u;

  UnpackFbStructs(pf->code(), p.code, [](const cache::BcInstFb& i) {
    return BcInst{static_cast<BcOp>(i.op()), i.subop(), i.width(), i.flags(),
                  i.dst(),                   i.src1(),  i.src2(),  i.imm()};
  });
  UnpackFbStructs(pf->consts(), p.consts,
                  [](const cache::BcRegFb& c) { return BcReg{c.val(), c.xz()}; });
  UnpackFbStructs(pf->slice_metas(), p.slice_metas, [](const cache::BcSliceMetaFb& s) {
    return BcSliceMeta{s.base_lsb(), s.index_offset(), s.base_width(),
                       s.width(),    s.idx_width(),    s.flags()};
  });
  UnpackFbStructs(pf->wide_const_slices(), p.wide_const_slices,
                  [](const cache::BcWideConstSliceMetaFb& s) {
                    return BcWideConstSliceMeta{s.bit_lo(),        s.wide_slot(),   s.width(),
                                                s.src_bit_offset(), s.write_width(), s.four_state()};
                  });
  UnpackFbStructs(pf->wide_dyn_slices(), p.wide_dyn_slices,
                  [](const cache::BcWideDynSliceMetaFb& s) {
                    return BcWideDynSliceMeta{s.clip_lo(), s.clip_hi(),      s.cur_off(),
                                              s.base_lsb(), s.index_offset(), s.wide_slot(),
                                              s.width(),    s.idx_width(),    s.flags()};
                  });
  UnpackFbStructs(pf->arr_const_reads(), p.arr_const_reads,
                  [](const cache::BcArrConstReadMetaFb& a) {
                    return BcArrConstReadMeta{a.linear(), a.arr_slot(), a.pad()};
                  });
  if (pf->arr_read_metas() != nullptr) {
    p.arr_read_metas.reserve(pf->arr_read_metas()->size());
    for (const cache::BcArrReadMetaFb* a : *pf->arr_read_metas()) {
      if (a->num_dims() > BcArrReadMeta::kMaxDims) return false;
      BcArrReadMeta m{};
      m.arr_slot = a->arr_slot();
      m.num_dims = a->num_dims();
      m.idx_signed_mask = a->idx_signed_mask();
      for (uint8_t d = 0u; d < BcArrReadMeta::kMaxDims; ++d) {
        m.idx_regs[d] = a->idx_regs()->Get(d);
        m.idx_widths[d] = a->idx_widths()->Get(d);
      }
      p.arr_read_metas.push_back(m);
    }
  }
  UnpackFbStructs(pf->inside_range_metas(), p.inside_range_metas,
                  [](const cache::BcInsideRangeMetaFb& r) {
                    return BcInsideRangeMeta{r.lhs_reg(), r.lhs_width(), r.lo_width(), r.hi_width(),
                                             r.flags()};
                  });
  UnpackFbRawIds(pf->template_sig_refs(), p.template_sig_refs);
  UnpackFbStructs(pf->sig_metas(), p.sig_metas,
                  [](const cache::BcSigMetaFb& m) { return BcSigMeta{m.width(), m.flags()}; });
  UnpackFbRawIds(pf->template_wide_sig_refs(), p.template_wide_sig_refs);
  UnpackFbStructs(pf->wide_sig_metas(), p.wide_sig_metas,
                  [](const cache::BcWideSigMetaFb& m) { return BcWideSigMeta{m.width()}; });
  UnpackFbRawIds(pf->template_arr_refs(), p.template_arr_refs);
  UnpackFbStructs(pf->arr_metas(), p.arr_metas, [](const cache::BcArrayMetaFb& m) {
    return BcArrayMeta{m.elem_width(), m.flags(), m.num_dims(), m.pad(), m.dim_offset()};
  });
  UnpackFbStructs(pf->array_dims(), p.array_dims, [](const cache::BcArrayDimFb& d) {
    return BcArrayDim{d.left(), d.right(), d.count()};
  });
  UnpackFbStructs(pf->local_metas(), p.local_metas,
                  [](const cache::BcLocalMetaFb& l) { return BcLocalMeta{l.width(), l.flags()}; });

  if (p.template_sig_refs.size() != p.sig_metas.size() ||
      p.template_sig_refs.size() > TemplateBytecodeRuntime::kMaxSigBindings ||
      p.template_wide_sig_refs.size() != p.wide_sig_metas.size() ||
      p.template_wide_sig_refs.size() > TemplateBytecodeRuntime::kMaxWideSigBindings ||
      p.template_arr_refs.size() != p.arr_metas.size() ||
      p.template_arr_refs.size() > TemplateBytecodeRuntime::kMaxArrayBindings ||
      p.local_metas.size() != p.num_locals) {
    return false;
  }
  for (const BcSigMeta& m : p.sig_metas) {
    if (!ValidBcWidth64(m.width)) return false;
  }
  for (const BcLocalMeta& l : p.local_metas) {
    if (!ValidBcWidth64(l.width)) return false;
  }
  for (const BcSliceMeta& s : p.slice_metas) {
    if (!ValidBcWidth64(s.width) || !ValidBcWidth64(s.base_width) || !ValidBcWidth64(s.idx_width)) {
      return false;
    }
  }
  for (const BcArrayMeta& am : p.arr_metas) {
    if (!ValidBcWidth64(am.elem_width) || am.num_dims > BcArrReadMeta::kMaxDims ||
        am.dim_offset > p.array_dims.size() || am.num_dims > p.array_dims.size() - am.dim_offset) {
      return false;
    }
  }
  for (const BcWideSigMeta& wm : p.wide_sig_metas) {
    if (wm.width == 0u) return false;
  }
  for (const BcWideConstSliceMeta& s : p.wide_const_slices) {
    if (s.wide_slot >= p.wide_sig_metas.size() || !ValidBcWidth64(s.width) ||
        !ValidBcWidth64(s.write_width) || s.src_bit_offset >= 64u || s.four_state > 1u ||
        static_cast<uint64_t>(s.src_bit_offset) + s.write_width > s.width ||
        static_cast<uint64_t>(s.bit_lo) + s.write_width > p.wide_sig_metas[s.wide_slot].width) {
      return false;
    }
  }
  for (const BcWideDynSliceMeta& s : p.wide_dyn_slices) {
    if (s.wide_slot >= p.wide_sig_metas.size() || !ValidBcWidth64(s.width) ||
        !ValidBcWidth64(s.idx_width) || (s.flags & ~0x0Fu) != 0u || s.clip_lo < 0 ||
        s.clip_hi < s.clip_lo ||
        static_cast<uint64_t>(s.clip_hi) > p.wide_sig_metas[s.wide_slot].width) {
      return false;
    }
  }
  for (const BcArrConstReadMeta& a : p.arr_const_reads) {
    if (a.arr_slot >= p.arr_metas.size()) return false;
  }
  for (const BcArrReadMeta& a : p.arr_read_metas) {
    if (a.arr_slot >= p.arr_metas.size() || a.num_dims != p.arr_metas[a.arr_slot].num_dims) {
      return false;
    }
    for (uint8_t d = 0u; d < a.num_dims; ++d) {
      if (a.idx_regs[d] >= p.num_regs || !ValidBcWidth64(a.idx_widths[d])) return false;
    }
  }
  for (const BcInsideRangeMeta& r : p.inside_range_metas) {
    if (r.lhs_reg >= p.num_regs || !ValidBcWidth64(r.lhs_width) || !ValidBcWidth64(r.lo_width) ||
        !ValidBcWidth64(r.hi_width)) {
      return false;
    }
  }
  for (size_t pc_idx = 0u; pc_idx < p.code.size(); ++pc_idx) {
    if (!ValidateBcInst(p.code[pc_idx], pc_idx, p)) return false;
  }
  return true;
}

}  // namespace svpp::sim::detail
