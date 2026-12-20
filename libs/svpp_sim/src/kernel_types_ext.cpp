// =============================================================================
// libs/svpp_sim/src/kernel_types_ext.cpp — IEEE 1800 §7.12/§10.6/§11.4.14/
//                                          §11.6/§11.8/§13.5.2 Runtime Engine
// =============================================================================
// Implements simulation execution for Track 2 language extensions:
//   - §11.6 / §11.8 expression self-width/signedness inference & assignment extension
//   - §11.4.14 streaming operators `{>>[S]{...}}` & `{<<[S]{...}}` pack + unpack
//   - §7.12 array locator, reduction & in-place ordering methods with `with (expr)`
//   - §13.5.2 live pass-by-reference `ref` argument read/write/chaining
//   - §10.6.1 procedural continuous `assign` / `deassign` + `force`/`release` interop
// =============================================================================

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

/// Reorders bits in slice chunks of `slice_size` from LSB-to-MSB into MSB-to-LSB (§11.4.14.2).
Logic4 ReorderStreamBits(const Logic4& raw, uint32_t slice_size) {
  const uint32_t w = raw.Width();
  const uint32_t s = std::max<uint32_t>(1u, slice_size);
  if (s >= w) {
    return raw.Resize(w, false);
  }
  Logic4 out(w, false);
  uint32_t pos = 0;
  uint32_t out_cursor = w;
  while (pos < w) {
    const uint32_t chunk = std::min(s, w - pos);
    out_cursor -= chunk;
    for (uint32_t b = 0; b < chunk; ++b) {
      out.SetBit(out_cursor + b, raw.Bit(pos + b));
    }
    pos += chunk;
  }
  return out;
}

/// Extracts `width` bits MSB-first starting at `cursor` from `bits` (zero-pads on right if short).
Logic4 ExtractStreamChunk(const Logic4& bits, uint32_t& cursor, uint32_t width, bool is_signed) {
  Logic4 out = Logic4::Zero(width, is_signed);
  for (uint32_t i = 0; i < width; ++i) {
    if (cursor == 0u) {
      break;
    }
    --cursor;
    out.SetBit(width - 1u - i, bits.Bit(cursor));
  }
  return out;
}

}  // namespace

// =============================================================================
// 1. IEEE 1800-2023 §11.6 / §11.8 Width & Signedness Inference
// =============================================================================

Logic4 Kernel::Impl::ResizeForAssign(const Logic4& rhs, uint32_t target_w, bool target_signed) {
  // IEEE 1800-2023 §10.7 & §11.8.2: RHS extends according to its OWN signedness, then adopts
  // the LHS signedness attribute without changing bit patterns.
  return rhs.Resize(target_w, rhs.IsSigned()).Resize(target_w, target_signed);
}

Kernel::Impl::ExprTypeInfo Kernel::Impl::InferExprTypeInfo(
    const ir::SimDesign& design, const ir::IrExpr& expr, const std::vector<Logic4>& locals) const {
  if (expr.cached_width > 0u) {
    return {.width = expr.cached_width, .is_signed = expr.cached_signed};
  }
  return std::visit(
      [&](const auto& node) -> ExprTypeInfo {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return {.width = node.is_unsized_fill ? 1u : node.value.Width(),
                  .is_signed = node.is_unsized_fill ? false : node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
          return {.width = static_cast<uint32_t>(std::max<size_t>(1u, node.value.size()) * 8u),
                  .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const ir::SimSignal& s = design.signals[node.signal.Index()];
          return {.width = s.width, .is_signed = s.is_signed};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (current_local_metas_ != nullptr && node.slot < current_local_metas_->size()) {
            const ir::LocalSlotMeta& lm = (*current_local_metas_)[node.slot];
            return {.width = lm.width, .is_signed = lm.is_signed};
          }
          if (node.slot < locals.size()) {
            return {.width = locals[node.slot].Width(), .is_signed = locals[node.slot].IsSigned()};
          }
          return {.width = node.width, .is_signed = node.is_signed};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const ir::SimArray& a = design.arrays[node.array.Index()];
          return {.width = a.elem_width, .is_signed = a.elem_signed};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {.width = node.width, .is_signed = node.result_signed};
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint32_t sum = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            sum += InferExprTypeInfo(design, *p, locals).width;
          }
          return {.width = std::max<uint32_t>(1u, sum), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (node.count == 0u) {
            return {.width = 0u, .is_signed = false};
          }
          uint32_t sum = 0;
          for (const ir::IrExprPtr& p : node.parts) {
            sum += InferExprTypeInfo(design, *p, locals).width;
          }
          return {.width = std::max<uint32_t>(1u, sum * node.count), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          return {.width = node.lhs->width, .is_signed = node.lhs->is_signed};
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot || node.op == ir::IrUnaryOp::kPostInc ||
              node.op == ir::IrUnaryOp::kPreInc || node.op == ir::IrUnaryOp::kPostDec ||
              node.op == ir::IrUnaryOp::kPreDec) {
            return InferExprTypeInfo(design, *node.operand, locals);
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
              return InferExprTypeInfo(design, *node.lhs, locals);
            default: {
              const ExprTypeInfo li = InferExprTypeInfo(design, *node.lhs, locals);
              const ExprTypeInfo ri = InferExprTypeInfo(design, *node.rhs, locals);
              return {.width = std::max(li.width, ri.width),
                      .is_signed = li.is_signed && ri.is_signed};
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const ExprTypeInfo ti = InferExprTypeInfo(design, *node.then_expr, locals);
          const ExprTypeInfo ei = InferExprTypeInfo(design, *node.else_expr, locals);
          return {.width = std::max(ti.width, ei.width), .is_signed = ti.is_signed && ei.is_signed};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          const ExprTypeInfo inner = InferExprTypeInfo(design, *node.operand, locals);
          return {.width = node.target_width > 0u ? node.target_width : inner.width,
                  .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          if ((node.kind == ir::SysFuncKind::kSampled || node.kind == ir::SysFuncKind::kPast) &&
              !node.args.empty() && node.args[0] != nullptr) {
            return InferExprTypeInfo(design, *node.args[0], locals);
          }
          if (node.kind == ir::SysFuncKind::kSigned && !node.args.empty()) {
            const ExprTypeInfo inner = InferExprTypeInfo(design, *node.args[0], locals);
            return {.width = inner.width, .is_signed = true};
          }
          if (node.kind == ir::SysFuncKind::kUnsigned && !node.args.empty()) {
            const ExprTypeInfo inner = InferExprTypeInfo(design, *node.args[0], locals);
            return {.width = inner.width, .is_signed = false};
          }
          if (node.kind == ir::SysFuncKind::kTime || node.kind == ir::SysFuncKind::kRealtime ||
              node.kind == ir::SysFuncKind::kItor || node.kind == ir::SysFuncKind::kRealToBits ||
              node.kind == ir::SysFuncKind::kBitsToReal ||
              node.kind == ir::SysFuncKind::kBitsToShortReal ||
              (node.kind >= ir::SysFuncKind::kSin && node.kind <= ir::SysFuncKind::kHypot)) {
            return {.width = 64u, .is_signed = false};
          }
          if (node.kind == ir::SysFuncKind::kShortRealToBits) {
            return {.width = 32u, .is_signed = false};
          }
          if (node.kind == ir::SysFuncKind::kOneHot || node.kind == ir::SysFuncKind::kOneHot0 ||
              node.kind == ir::SysFuncKind::kIsUnknown || node.kind == ir::SysFuncKind::kRose ||
              node.kind == ir::SysFuncKind::kFell || node.kind == ir::SysFuncKind::kStable ||
              node.kind == ir::SysFuncKind::kChanged ||
              node.kind == ir::SysFuncKind::kSeqTriggered) {
            return {.width = 1u, .is_signed = false};
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          if (node.subprogram_id < design.subprograms.size()) {
            const ir::SimSubprogram& sub = design.subprograms[node.subprogram_id];
            return {.width = sub.return_width, .is_signed = sub.return_signed};
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          if (node.with_expr != nullptr &&
              (node.kind == ir::ArrayMethodKind::kSum ||
               node.kind == ir::ArrayMethodKind::kProduct ||
               node.kind == ir::ArrayMethodKind::kAnd || node.kind == ir::ArrayMethodKind::kOr ||
               node.kind == ir::ArrayMethodKind::kXor)) {
            return InferExprTypeInfo(design, *node.with_expr, locals);
          }
          return {.width = node.elem_width, .is_signed = node.elem_signed};
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          if (node.handle_sig.IsValid() && node.handle_sig.Index() < design.signals.size()) {
            const ir::SimSignal& s = design.signals[node.handle_sig.Index()];
            return {.width = s.hvl_elem_width, .is_signed = s.hvl_elem_signed};
          }
          if (node.local_slot.has_value() && current_local_metas_ != nullptr &&
              *node.local_slot < current_local_metas_->size()) {
            const ir::LocalSlotMeta& lm = (*current_local_metas_)[*node.local_slot];
            return {.width = lm.hvl_elem_width, .is_signed = lm.hvl_elem_signed};
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrExpr>) {
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          return {.width = 32u, .is_signed = true};
        } else {
          return {.width = 32u, .is_signed = false};
        }
      },
      expr.node);
}

// =============================================================================
// 2. IEEE 1800-2023 §11.4.14 Streaming Pack & Unpack
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalStreamExpr(const ir::SimDesign& design,
                                                   const StateBuffer& state,
                                                   const ir::StreamIrExpr& se,
                                                   const std::vector<Logic4>& locals, uint64_t now,
                                                   uint32_t rec_depth) {
  uint32_t slice_size = se.slice_size;
  if (se.slice_size_expr != nullptr) {
    const EvalVal sv = EvalExpr(design, state, *se.slice_size_expr, locals, now, rec_depth + 1);
    slice_size = std::max<uint32_t>(1u, static_cast<uint32_t>(sv.logic.ToU64().value_or(1u)));
  }

  // String-queue / string join fast path (`{>>{str_q}}`, used by UVM `uvm_string_queue_join`).
  bool all_strings = !se.items.empty();
  for (const ir::StreamIrItem& it : se.items) {
    if (it.hvl_kind != ir::HvlKind::kString && !it.elem_is_string) {
      all_strings = false;
      break;
    }
  }
  if (all_strings) {
    std::string joined;
    for (const ir::StreamIrItem& it : se.items) {
      if (it.expr == nullptr) {
        continue;
      }
      const EvalVal ev = EvalExpr(design, state, *it.expr, locals, now, rec_depth + 1);
      if (it.hvl_kind == ir::HvlKind::kQueue) {
        const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
          for (const HvlValue& e : q->elems) {
            joined += e.str;
          }
        }
      } else if (it.hvl_kind == ir::HvlKind::kDynArray) {
        const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
          for (const HvlValue& e : da->elems) {
            joined += e.str;
          }
        }
      } else {
        joined += ev.str;
      }
    }
    return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = std::move(joined)};
  }

  // Collect packed bit chunks MSB-first.
  std::vector<Logic4> chunks;
  uint32_t total_w = 0;
  for (const ir::StreamIrItem& it : se.items) {
    if (it.fixed_array.IsValid()) {
      const ir::SimArray& arr = design.arrays[it.fixed_array.Index()];
      for (uint32_t idx = 0; idx < arr.total_elems; ++idx) {
        const Logic4 ev =
            state.ReadArrayElem(it.fixed_array, idx).value_or(Logic4::Zero(arr.elem_width));
        total_w += ev.Width();
        chunks.push_back(ev);
      }
      continue;
    }
    if (it.expr == nullptr) {
      continue;
    }
    const EvalVal ev = EvalExpr(design, state, *it.expr, locals, now, rec_depth + 1);
    if (it.hvl_kind == ir::HvlKind::kQueue) {
      const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
      if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        const uint32_t ew = (it.elem_width > 0u) ? it.elem_width : q->elem_width;
        for (const HvlValue& e : q->elems) {
          Logic4 elem_bits = e.bits.Resize(ew, false);
          total_w += ew;
          chunks.push_back(std::move(elem_bits));
        }
      }
    } else if (it.hvl_kind == ir::HvlKind::kDynArray) {
      const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
      if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        const uint32_t ew = (it.elem_width > 0u) ? it.elem_width : da->elem_width;
        for (const HvlValue& e : da->elems) {
          Logic4 elem_bits = e.bits.Resize(ew, false);
          total_w += ew;
          chunks.push_back(std::move(elem_bits));
        }
      }
    } else {
      total_w += ev.logic.Width();
      chunks.push_back(ev.logic);
    }
  }

  if (total_w == 0u) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(1, false)};
  }
  Logic4 raw(total_w, false);
  uint32_t cursor = total_w;
  for (const Logic4& ch : chunks) {
    cursor -= ch.Width();
    for (uint32_t b = 0; b < ch.Width(); ++b) {
      raw.SetBit(cursor + b, ch.Bit(b));
    }
  }
  if (se.is_left) {
    raw = ReorderStreamBits(raw, slice_size);
  }
  return EvalVal{.is_string = false, .logic = std::move(raw)};
}

Logic4 Kernel::Impl::EvalStreamSourceBits(const ir::SimDesign& design, const StateBuffer& state,
                                          const ir::IrExpr& rhs_expr,
                                          const std::vector<Logic4>& locals, uint64_t now,
                                          uint32_t rec_depth) {
  const ir::HvlKind rk = InferReceiverHvlKind(design, rhs_expr);
  const EvalVal ev = EvalExpr(design, state, rhs_expr, locals, now, rec_depth);
  if (rk == ir::HvlKind::kQueue || rk == ir::HvlKind::kDynArray) {
    const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
    std::vector<Logic4> chunks;
    uint32_t total_w = 0;
    if (rk == ir::HvlKind::kQueue) {
      if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        for (const HvlValue& e : q->elems) {
          chunks.push_back(e.bits.Resize(q->elem_width, false));
          total_w += q->elem_width;
        }
      }
    } else {
      if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (const HvlValue& e : da->elems) {
          chunks.push_back(e.bits.Resize(da->elem_width, false));
          total_w += da->elem_width;
        }
      }
    }
    if (total_w == 0u) {
      return Logic4::Zero(1, false);
    }
    Logic4 out(total_w, false);
    uint32_t cursor = total_w;
    for (const Logic4& ch : chunks) {
      cursor -= ch.Width();
      for (uint32_t b = 0; b < ch.Width(); ++b) {
        out.SetBit(cursor + b, ch.Bit(b));
      }
    }
    return out;
  }
  return ev.logic;
}

void Kernel::Impl::CommitStreamLval(const ir::SimDesign& design, StateBuffer& state,
                                    const ir::StreamLval& slv, const Logic4& src_bits,
                                    std::vector<Logic4>& locals, uint64_t now, ProcessId driver) {
  uint32_t slice_size = slv.slice_size;
  if (slv.slice_size_expr != nullptr) {
    const EvalVal sv = EvalExpr(design, state, *slv.slice_size_expr, locals, now, 0);
    slice_size = std::max<uint32_t>(1u, static_cast<uint32_t>(sv.logic.ToU64().value_or(1u)));
  }

  Logic4 bits = slv.is_left ? ReorderStreamBits(src_bits, slice_size) : src_bits;

  // Compute total bits consumed by fixed-size targets to size any dynamic array / queue target.
  uint32_t fixed_bits = 0;
  for (const ir::StreamLvalItem& it : slv.items) {
    if (it.fixed_array.IsValid()) {
      const ir::SimArray& arr = design.arrays[it.fixed_array.Index()];
      fixed_bits += arr.total_elems * arr.elem_width;
    } else if (it.hvl_kind == ir::HvlKind::kNone && it.lval != nullptr) {
      fixed_bits += it.lval->width;
    }
  }
  const uint32_t dyn_bits = (bits.Width() > fixed_bits) ? (bits.Width() - fixed_bits) : 0u;

  uint32_t cursor = bits.Width();
  for (const ir::StreamLvalItem& it : slv.items) {
    if (it.fixed_array.IsValid()) {
      const ir::SimArray& arr = design.arrays[it.fixed_array.Index()];
      for (uint32_t idx = 0; idx < arr.total_elems; ++idx) {
        const Logic4 chunk = ExtractStreamChunk(bits, cursor, arr.elem_width, arr.elem_signed);
        CommitArrayWrite(state, it.fixed_array, idx, chunk);
      }
      continue;
    }
    if (it.lval == nullptr) {
      continue;
    }
    if (it.hvl_kind == ir::HvlKind::kQueue || it.hvl_kind == ir::HvlKind::kDynArray) {
      const uint32_t ew = std::max<uint32_t>(1u, it.elem_width);
      const uint32_t count = dyn_bits / ew;
      if (it.hvl_kind == ir::HvlKind::kQueue) {
        const uint32_t qh = hvl_heap.AllocQueue(ew, it.elem_signed, false);
        if (auto* q = hvl_heap.GetQueue(qh); q != nullptr) {
          for (uint32_t k = 0; k < count; ++k) {
            q->elems.push_back(
                HvlValue::FromLogic(ExtractStreamChunk(bits, cursor, ew, it.elem_signed)));
          }
        }
        CommitBlockingLvalue(design, state, *it.lval, Logic4::FromU64(64u, qh, false), locals, now,
                             driver);
      } else {
        const uint32_t dh = hvl_heap.AllocDynArray(ew, it.elem_signed, false);
        if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
          da->elems.reserve(count);
          for (uint32_t k = 0; k < count; ++k) {
            da->elems.push_back(
                HvlValue::FromLogic(ExtractStreamChunk(bits, cursor, ew, it.elem_signed)));
          }
        }
        CommitBlockingLvalue(design, state, *it.lval, Logic4::FromU64(64u, dh, false), locals, now,
                             driver);
      }
      continue;
    }
    const Logic4 chunk = ExtractStreamChunk(bits, cursor, it.lval->width, it.lval->is_signed);
    CommitBlockingLvalue(design, state, *it.lval, chunk, locals, now, driver);
  }
}

bool Kernel::Impl::TryAssignStreamToCollection(const ir::SimDesign& design, StateBuffer& state,
                                               const ir::IrLvalue& lhs, const Logic4& stream_bits,
                                               std::vector<Logic4>& locals, uint64_t now) {
  if (lhs.hvl_kind != ir::HvlKind::kQueue && lhs.hvl_kind != ir::HvlKind::kDynArray) {
    return false;
  }
  uint32_t ew = 32u;
  bool esigned = true;
  if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    ew = design.signals[sl->signal.Index()].hvl_elem_width;
    esigned = design.signals[sl->signal.Index()].hvl_elem_signed;
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && current_local_metas_ != nullptr &&
             ll->slot < current_local_metas_->size()) {
    ew = (*current_local_metas_)[ll->slot].hvl_elem_width;
    esigned = (*current_local_metas_)[ll->slot].hvl_elem_signed;
  }
  ew = std::max<uint32_t>(1u, ew);
  const uint32_t count = stream_bits.Width() / ew;
  uint32_t cursor = stream_bits.Width();
  uint32_t handle = 0u;
  if (lhs.hvl_kind == ir::HvlKind::kQueue) {
    handle = hvl_heap.AllocQueue(ew, esigned, false);
    if (auto* q = hvl_heap.GetQueue(handle); q != nullptr) {
      for (uint32_t k = 0; k < count; ++k) {
        q->elems.push_back(
            HvlValue::FromLogic(ExtractStreamChunk(stream_bits, cursor, ew, esigned)));
      }
    }
  } else {
    handle = hvl_heap.AllocDynArray(ew, esigned, false);
    if (auto* da = hvl_heap.GetDynArray(handle); da != nullptr) {
      da->elems.reserve(count);
      for (uint32_t k = 0; k < count; ++k) {
        da->elems.push_back(
            HvlValue::FromLogic(ExtractStreamChunk(stream_bits, cursor, ew, esigned)));
      }
    }
  }
  CommitBlockingLvalue(design, state, lhs, Logic4::FromU64(64u, handle, false), locals, now,
                       current_proc_);
  return true;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalCollectionLit(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::CollectionLitIrExpr& clit,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  std::vector<HvlValue> vals;
  vals.reserve(clit.elems.size());
  const auto append_logic = [&](const Logic4& bits) {
    vals.push_back(HvlValue::FromLogic(ResizeForAssign(bits, clit.elem_width, clit.elem_signed)));
  };
  const auto append_values = [&](const auto& elems) {
    for (const HvlValue& value : elems) {
      if (value.is_string) {
        vals.push_back(value);
      } else {
        append_logic(value.bits);
      }
    }
  };
  for (const ir::IrExprPtr& e : clit.elems) {
    // §10.10: splice unpacked operands in declaration order. Evaluate each operand
    // once and finish reading the old destination before replacing it (q = {q, x}).
    if (clit.is_concat) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e->node);
          ar != nullptr && ar->indices.empty()) {
        const auto& arr = design.arrays[ar->array.Index()];
        for (uint32_t i = 0; i < arr.total_elems; ++i) {
          append_logic(state.ReadArrayElem(ar->array, i).value_or(arr.elem_init));
        }
        continue;
      }
      const auto kind = InferReceiverHvlKind(design, *e);
      if (kind == ir::HvlKind::kQueue || kind == ir::HvlKind::kDynArray) {
        const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1);
        const auto handle = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (kind == ir::HvlKind::kQueue) {
          if (const auto* q = hvl_heap.GetQueue(handle)) {
            append_values(q->elems);
          }
        } else if (const auto* da = hvl_heap.GetDynArray(handle)) {
          append_values(da->elems);
        }
        continue;
      }
    }
    const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1, clit.elem_width);
    if (clit.elem_is_string || ev.is_string) {
      vals.push_back(HvlValue::FromString(ev.str));
    } else {
      append_logic(ev.logic);
    }
  }
  uint32_t h = 0u;
  if (clit.kind == ir::HvlKind::kAssocArray) {
    h = hvl_heap.AllocAssocArray(clit.elem_width, clit.elem_signed, clit.key_is_string);
    if (auto* aa = hvl_heap.GetAssocArray(h)) {
      for (size_t i = 0; i < vals.size() && i < clit.assoc_keys.size(); ++i) {
        if (const auto key = clit.assoc_keys[i]; key.has_value()) {
          aa->int_map.insert_or_assign(*key, std::move(vals[i]));
        } else {
          aa->default_value = std::move(vals[i]);
        }
      }
    }
  } else if (clit.kind == ir::HvlKind::kDynArray) {
    h = hvl_heap.AllocDynArray(clit.elem_width, clit.elem_signed, clit.elem_is_string);
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      da->elems = std::move(vals);
    }
  } else {
    h = hvl_heap.AllocQueue(clit.elem_width, clit.elem_signed, clit.elem_is_string);
    if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
      for (HvlValue& v : vals) {
        q->elems.push_back(std::move(v));
      }
    }
  }
  return EvalVal{.is_string = false, .logic = Logic4::FromU64(64u, h, false)};
}

// =============================================================================
// 3. IEEE 1800-2023 §13.5.2 Live Pass-by-Reference `ref` Bindings
// =============================================================================

const std::vector<std::optional<Kernel::Impl::RefBinding>>* Kernel::Impl::ActiveRefBindingsForProc(
    ProcessId pid) const {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return nullptr;
  }
  const auto& frames = procs[pid.Index()].frames;
  for (const auto& f : std::views::reverse(frames)) {
    if (f.kind == ExecFrame::Kind::kTaskCall) {
      return f.ref_bindings.empty() ? nullptr : &f.ref_bindings;
    }
  }
  return nullptr;
}

std::vector<Logic4>* Kernel::Impl::ResolveRefLocals(const RefBinding& rb) {
  if (rb.sync_locals != nullptr) {
    return rb.sync_locals;
  }
  if (rb.proc_frame_owner.has_value() && current_proc_.IsValid() &&
      current_proc_.Index() < procs.size()) {
    auto& frames = procs[current_proc_.Index()].frames;
    if (*rb.proc_frame_owner < frames.size()) {
      return &frames[*rb.proc_frame_owner].saved_locals;
    }
  }
  return nullptr;
}

std::vector<std::optional<Kernel::Impl::RefBinding>> Kernel::Impl::BuildRefBindings(
    const ir::SimSubprogram& sub, const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
    std::vector<Logic4>* sync_caller_locals, std::optional<size_t> proc_frame_owner,
    const ir::SimDesign& design, const StateBuffer& state, uint64_t now) {
  std::vector<std::optional<RefBinding>> bindings;
  bool any_ref = false;
  for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
    if (sub.args[i].dir == ir::ArgDir::kRef && arg_lvals[i].has_value()) {
      any_ref = true;
      break;
    }
  }
  if (!any_ref) {
    return bindings;
  }
  bindings.resize(sub.locals.size());
  for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
    const std::optional<ir::IrLvalue>& opt_lv = arg_lvals[i];
    if (sub.args[i].dir != ir::ArgDir::kRef || !opt_lv.has_value()) {
      continue;
    }
    const uint32_t slot = sub.args[i].local_slot;
    if (slot >= bindings.size()) {
      continue;
    }
    const ir::IrLvalue& lv = *opt_lv;
    // Transitive `ref` chaining: if caller's arg is itself a `ref` slot, forward the root binding!
    if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target);
        ll != nullptr && !ll->slice.has_value() && active_ref_bindings_ != nullptr &&
        ll->slot < active_ref_bindings_->size() && (*active_ref_bindings_)[ll->slot].has_value()) {
      bindings[slot] = (*active_ref_bindings_)[ll->slot];
      continue;
    }
    if (const auto* ar = std::get_if<ir::ArrayRefLval>(&lv.target); ar != nullptr) {
      bindings[slot] = RefBinding{.fixed_array = ar->array};
      continue;
    }
    if (const auto* idx = std::get_if<ir::HvlIndexLval>(&lv.target);
        idx && idx->kind == ir::HvlKind::kQueue) {
      const auto* caller = sync_caller_locals ? sync_caller_locals : caller_locals_for_calls_;
      static const std::vector<Logic4> empty;
      const auto& locs = caller ? *caller : empty;
      Logic4 handle = Logic4::Zero(64);
      if (idx->handle_expr) {
        handle = EvalExpr(design, state, *idx->handle_expr, locs, now, 0).logic;
      } else if (idx->handle_sig.IsValid()) {
        handle = state.ReadEffective(idx->handle_sig).value_or(Logic4::Zero(64));
      } else if (idx->local_slot && *idx->local_slot < locs.size()) {
        const auto local = *idx->local_slot;
        if (active_ref_bindings_ && local < active_ref_bindings_->size()) {
          if (const auto& rb = (*active_ref_bindings_)[local]; rb.has_value()) {
            handle = ReadRefBinding(design, state, *rb, now, 0).logic;
          } else {
            handle = ReadLocalSlot(local, locs);
          }
        } else {
          handle = ReadLocalSlot(local, locs);
        }
      }
      const auto h = static_cast<uint32_t>(handle.ToU64().value_or(0));
      const auto pos = EvalQueueIndex(design, state, h, *idx->key_expr, locs, now, 0).logic.ToU64();
      if (auto* q = hvl_heap.GetQueue(h); q && pos && *pos < q->elems.size()) {
        bindings[slot] = RefBinding{.lval = &lv, .queue_handle = h, .queue_token = q->Bind(*pos)};
      }
      continue;
    }
    bindings[slot] = RefBinding{
        .lval = &lv,
        .sync_locals = sync_caller_locals,
        .sync_shared_cells =
            (sync_caller_locals != nullptr && sync_caller_locals == current_locals_base_)
                ? current_shared_cells_
                : nullptr,
        .proc_frame_owner = proc_frame_owner,
    };
  }
  return bindings;
}

Kernel::Impl::EvalVal Kernel::Impl::ReadRefBinding(const ir::SimDesign& design,
                                                   const StateBuffer& state, const RefBinding& rb,
                                                   uint64_t now, uint32_t rec_depth) {
  if (rb.queue_token) {
    if (auto* q = hvl_heap.GetQueue(rb.queue_handle)) {
      if (const auto* value = q->Resolve(rb.queue_token)) {
        return EvalVal{.is_string = value->is_string, .logic = value->bits, .str = value->str};
      }
    }
  }
  if (rb.fixed_array.IsValid()) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64u, rb.fixed_array.raw, false)};
  }
  if (rb.lval == nullptr) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }
  const std::vector<Logic4>* ref_locs = ResolveRefLocals(rb);
  std::vector<uint32_t>* ref_shared = ResolveRefSharedCells(rb);
  static const std::vector<Logic4> kEmptyLocals;
  const std::vector<Logic4>& locs = (ref_locs != nullptr) ? *ref_locs : kEmptyLocals;
  const auto* saved_refs = active_ref_bindings_;
  const std::vector<Logic4>* saved_base = current_locals_base_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  active_ref_bindings_ = nullptr;
  current_locals_base_ = ref_locs;
  current_shared_cells_ = ref_shared;
  EvalVal res = std::visit(
      [&](const auto& t) -> EvalVal {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          const ir::SimSignal& meta = design.signals[t.signal.Index()];
          if (meta.hvl_kind == ir::HvlKind::kString) {
            const std::string& sv = (t.signal.Index() < string_signals.size())
                                        ? string_signals[t.signal.Index()]
                                        : std::string{};
            return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = sv};
          }
          Logic4 v = state.ReadEffective(t.signal).value_or(Logic4::AllX(meta.width));
          if (t.slice.has_value()) {
            int64_t lsb = t.slice->const_lsb;
            if (t.slice->lsb_expr != nullptr) {
              const EvalVal iv =
                  EvalExpr(design, state, *t.slice->lsb_expr, locs, now, rec_depth + 1);
              lsb = static_cast<int64_t>(
                  iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
            }
            v = ExtractSlice(v, lsb, t.slice->width, rb.lval->is_signed);
          }
          return EvalVal{.is_string = false, .logic = std::move(v)};
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (t.slot < locs.size()) {
            const Logic4& slot_val = ReadLocalSlot(t.slot, locs);
            if (rb.lval->hvl_kind == ir::HvlKind::kString) {
              return EvalVal{.is_string = true,
                             .logic = Logic4::Zero(1),
                             .str = LookupLocalString(slot_val.ToU64().value_or(0))};
            }
            Logic4 v = slot_val;
            if (t.slice.has_value()) {
              int64_t lsb = t.slice->const_lsb;
              if (t.slice->lsb_expr != nullptr) {
                const EvalVal iv =
                    EvalExpr(design, state, *t.slice->lsb_expr, locs, now, rec_depth + 1);
                lsb = static_cast<int64_t>(
                    iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
              }
              v = ExtractSlice(v, lsb, t.slice->width, rb.lval->is_signed);
            }
            return EvalVal{.is_string = false, .logic = std::move(v)};
          }
          return EvalVal{.is_string = false, .logic = Logic4::AllX(t.width, t.is_signed)};
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          const ir::SimArray& arr = design.arrays[t.array.Index()];
          const auto lin =
              EvalArrayLinearIndex(design, state, arr, t.indices, locs, now, rec_depth + 1);
          if (!lin.has_value()) {
            return EvalVal{.is_string = false,
                           .logic = Logic4::AllX(arr.elem_width, arr.elem_signed)};
          }
          Logic4 v = state.ReadArrayElem(t.array, *lin).value_or(Logic4::AllX(arr.elem_width));
          if (t.slice.has_value()) {
            v = ExtractSlice(v, t.slice->const_lsb, t.slice->width, rb.lval->is_signed);
          }
          return EvalVal{.is_string = false, .logic = std::move(v)};
        } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
          ir::ObjFieldReadIrExpr rd{.obj_expr = nullptr, .field_name = t.field_name};
          const EvalVal base = EvalExpr(design, state, *t.obj_expr, locs, now, rec_depth + 1);
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
            const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
            if (const auto fit = cdef.field_index.find(t.field_name);
                fit != cdef.field_index.end()) {
              const HvlValue& fv = obj->fields[fit->second];
              return EvalVal{.is_string = fv.is_string, .logic = fv.bits, .str = fv.str};
            }
          }
          (void)rd;
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        } else {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
      },
      rb.lval->target);
  current_shared_cells_ = saved_shared;
  current_locals_base_ = saved_base;
  active_ref_bindings_ = saved_refs;
  return res;
}

void Kernel::Impl::WriteRefBinding(const ir::SimDesign& design, StateBuffer& state,
                                   const RefBinding& rb,
                                   const std::optional<ir::BitSliceTarget>& slice,
                                   const Logic4& rhs, std::optional<std::string_view> rhs_str,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   ProcessId driver) {
  if (rb.lval == nullptr) {
    return;
  }
  Logic4 final_val = rhs;
  if (slice.has_value()) {
    const EvalVal cur = ReadRefBinding(design, state, rb, now, 0);
    int64_t lsb = slice->const_lsb;
    if (slice->lsb_expr != nullptr) {
      const EvalVal iv = EvalExpr(design, state, *slice->lsb_expr, locals, now, 0);
      if (!iv.logic.IsKnown()) {
        return;
      }
      lsb = static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
    }
    final_val = ApplySliceWrite(cur.logic, rhs, lsb, slice->width);
  }
  if (rb.queue_token) {
    if (auto* q = hvl_heap.GetQueue(rb.queue_handle)) {
      if (auto* value = q->Resolve(rb.queue_token)) {
        *value =
            rhs_str
                ? HvlValue::FromString(std::string(*rhs_str))
                : HvlValue::FromLogic(ResizeForAssign(final_val, q->elem_width, q->elem_signed));
      }
    }
    return;
  }
  std::vector<Logic4> dummy_locs;
  std::vector<Logic4>* ref_locs = ResolveRefLocals(rb);
  std::vector<uint32_t>* ref_shared = ResolveRefSharedCells(rb);
  std::vector<Logic4>& target_locs = (ref_locs != nullptr) ? *ref_locs : dummy_locs;
  const auto* saved_refs = active_ref_bindings_;
  const std::vector<Logic4>* saved_base = current_locals_base_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  active_ref_bindings_ = nullptr;
  current_locals_base_ = ref_locs;
  current_shared_cells_ = ref_shared;
  CommitBlockingLvalue(design, state, *rb.lval, final_val, target_locs, now, driver, rhs_str);
  current_shared_cells_ = saved_shared;
  current_locals_base_ = saved_base;
  active_ref_bindings_ = saved_refs;
}

// =============================================================================
// 5. IEEE 1800-2023 §10.6.1 Procedural `assign` / `deassign`
// =============================================================================

void Kernel::Impl::ApplyProcAssign(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                   const ir::IrExpr* rhs, const std::vector<SignalId>& rhs_reads,
                                   const std::vector<Logic4>& locals, uint64_t now,
                                   ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size() || rhs == nullptr) {
    return;
  }
  ApplyProcDeassign(sig);
  if (proc_assign_fanout.size() < design.signals.size()) {
    proc_assign_fanout.resize(design.signals.size());
  }
  proc_assigns.insert_or_assign(
      sig.raw, ProcAssignEntry{.rhs = rhs, .locals_snapshot = locals, .rhs_reads = rhs_reads});
  for (SignalId dep : rhs_reads) {
    if (dep.IsValid() && dep.Index() < proc_assign_fanout.size()) {
      auto& fans = proc_assign_fanout[dep.Index()];
      if (std::ranges::find(fans, sig) == fans.end()) {
        fans.push_back(sig);
      }
    }
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  const EvalVal v = EvalExpr(design, state, *rhs, locals, now, 0, meta.width);
  in_proc_assign_commit_ = true;
  CommitSignalWrite(design, state, sig, v.logic, driver);
  in_proc_assign_commit_ = false;
}

void Kernel::Impl::ApplyProcDeassign(SignalId sig) {
  const auto it = proc_assigns.find(sig.raw);
  if (it == proc_assigns.end()) {
    return;
  }
  for (SignalId dep : it->second.rhs_reads) {
    if (dep.IsValid() && dep.Index() < proc_assign_fanout.size()) {
      auto& fans = proc_assign_fanout[dep.Index()];
      std::erase(fans, sig);
    }
  }
  proc_assigns.erase(it);
}

void Kernel::Impl::ReevalProcAssignsOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                                SignalId dep_sig, uint64_t now) {
  if (!dep_sig.IsValid() || dep_sig.Index() >= proc_assign_fanout.size() ||
      proc_assign_fanout[dep_sig.Index()].empty()) {
    return;
  }
  const std::vector<SignalId> targets = proc_assign_fanout[dep_sig.Index()];
  for (SignalId target : targets) {
    const auto it = proc_assigns.find(target.raw);
    if (it == proc_assigns.end() || it->second.rhs == nullptr) {
      continue;
    }
    const ir::SimSignal& meta = design.signals[target.Index()];
    const EvalVal v =
        EvalExpr(design, state, *it->second.rhs, it->second.locals_snapshot, now, 0, meta.width);
    in_proc_assign_commit_ = true;
    CommitSignalWrite(design, state, target, v.logic, ProcessId::Invalid());
    in_proc_assign_commit_ = false;
  }
}

void Kernel::Impl::ReapplyProcAssignOnRelease(const ir::SimDesign& design, StateBuffer& state,
                                              SignalId sig, uint64_t now) {
  const auto it = proc_assigns.find(sig.raw);
  if (it == proc_assigns.end() || it->second.rhs == nullptr) {
    return;
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  const EvalVal v =
      EvalExpr(design, state, *it->second.rhs, it->second.locals_snapshot, now, 0, meta.width);
  Logic4 sized = ResizeForAssign(v.logic, meta.width, meta.is_signed);
  if (!meta.four_state) {
    sized = sized.ToTwoState();
  }
  const auto dep = state.Deposit(sig, sized);
  (void)dep;
}

}  // namespace svpp::sim
