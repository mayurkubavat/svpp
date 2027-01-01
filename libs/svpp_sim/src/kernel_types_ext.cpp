// =============================================================================
// kernel_types_ext.cpp — IEEE 1800 §11.6/§11.8 Widths, §11.4.14 Streaming & §10.10 Literals
// =============================================================================

/// @file kernel_types_ext.cpp
/// @brief Implements IEEE 1800-2023 §11.6/§11.8 expression width & signedness
///        inference (`ResizeForAssign`, `InferExprTypeInfo`), §11.4.14
///        streaming pack/unpack operators (`EvalStreamExpr`,
///        `EvalStreamSourceBits`, `CommitStreamLval`,
///        `TryAssignStreamToCollection`), and §10.10 unpacked collection
///        literals/concatenations (`EvalCollectionLit`).
///
/// Live pass-by-reference `ref` bindings and procedural continuous
/// `assign`/`deassign` live in `kernel_force_ref.cpp`.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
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

namespace detail {

std::string UnpackBitsToString(const Logic4& bits) {
  const uint32_t w = bits.Width();
  const uint32_t nbytes = (w + 7u) / 8u;
  std::string out;
  out.reserve(nbytes);
  for (uint32_t bi = nbytes; bi > 0u; --bi) {
    const uint32_t lo = (bi - 1u) * 8u;
    uint8_t ch = 0u;
    for (uint32_t b = 0; b < 8u && (lo + b) < w; ++b) {
      if (bits.Bit(lo + b) == Bit4::kOne) {
        ch |= static_cast<uint8_t>(1u << b);
      }
    }
    if (ch != 0u) {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

}  // namespace detail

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
          const SignalId rs = ResolveActiveSignal(node.signal);
          const ir::SimSignal& s = design.signals[rs.Index()];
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
          const ArrayId ra = ResolveActiveArray(node.array);
          const ir::SimArray& a = design.arrays[ra.Index()];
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
          if (node.kind == ir::HvlKind::kString) {
            return {.width = 8u, .is_signed = false};
          }
          if (node.elem_kind != ir::HvlKind::kNone) {
            return {.width = 64u, .is_signed = false};
          }
          if (node.handle_sig.IsValid() && node.handle_sig.Index() < design.signals.size()) {
            const ir::SimSignal& s = design.signals[node.handle_sig.Index()];
            return {.width = s.hvl_elem_width, .is_signed = s.hvl_elem_signed};
          }
          if (node.local_slot.has_value() && current_local_metas_ != nullptr &&
              *node.local_slot < current_local_metas_->size()) {
            const ir::LocalSlotMeta& lm = (*current_local_metas_)[*node.local_slot];
            return {.width = lm.hvl_elem_width, .is_signed = lm.hvl_elem_signed};
          }
          const ir::IrExpr* base = node.handle_expr.get();
          for (uint32_t d = 0u; d < 8u && base != nullptr; ++d) {
            const auto* inner = std::get_if<ir::HvlIndexReadIrExpr>(&base->node);
            if (inner == nullptr) {
              break;
            }
            if (inner->handle_sig.IsValid() && inner->handle_sig.Index() < design.signals.size()) {
              const ir::SimSignal& s = design.signals[inner->handle_sig.Index()];
              return {.width = s.hvl_elem_width, .is_signed = s.hvl_elem_signed};
            }
            if (inner->local_slot.has_value() && current_local_metas_ != nullptr &&
                *inner->local_slot < current_local_metas_->size()) {
              const ir::LocalSlotMeta& lm = (*current_local_metas_)[*inner->local_slot];
              return {.width = lm.hvl_elem_width, .is_signed = lm.hvl_elem_signed};
            }
            base = inner->handle_expr.get();
          }
          if (base != nullptr) {
            if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&base->node); of != nullptr) {
              if (const auto ti = InferObjFieldTypeInfo(design, *of, locals, /*want_elem=*/true);
                  ti.has_value()) {
                return *ti;
              }
            }
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          if (node != nullptr) {
            if (const auto ti = InferHvlMethodCallTypeInfo(design, *node, locals); ti.has_value()) {
              return *ti;
            }
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (const auto ti = InferObjFieldTypeInfo(design, node, locals, /*want_elem=*/false);
              ti.has_value()) {
            return *ti;
          }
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
  if (all_strings && !se.is_left) {
    std::string joined;
    for (const ir::StreamIrItem& it : se.items) {
      if (it.expr == nullptr) {
        continue;
      }
      const EvalVal ev = EvalExpr(design, state, *it.expr, locals, now, rec_depth + 1);
      if (it.hvl_kind == ir::HvlKind::kQueue) {
        const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
          for (size_t i = 0u; i < q->Size(); ++i) {
            joined += q->Get(i).str;
          }
        }
      } else if (it.hvl_kind == ir::HvlKind::kDynArray) {
        const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
          for (size_t i = 0u; i < da->Size(); ++i) {
            joined += da->Get(i).str;
          }
        }
      } else {
        joined += ev.str;
      }
    }
    Logic4 packed = Logic4::Zero(1u, false);
    if (!joined.empty()) {
      const uint32_t pw = static_cast<uint32_t>(joined.size()) * 8u;
      packed = Logic4(pw, false);
      uint32_t cursor = pw;
      for (const char raw_ch : joined) {
        const auto ch = static_cast<unsigned char>(raw_ch);
        cursor -= 8u;
        for (uint32_t b = 0u; b < 8u; ++b) {
          packed.SetBit(cursor + b, ((ch >> b) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
        }
      }
    }
    return EvalVal{.is_string = true,
                   .logic = std::move(packed),
                   .str = std::move(joined),
                   .runtime_hvl_kind = ir::HvlKind::kString};
  }

  // Collect packed bit chunks MSB-first.
  std::vector<Logic4> chunks;
  uint32_t total_w = 0;
  for (const ir::StreamIrItem& it : se.items) {
    if (it.fixed_array.IsValid()) {
      const ir::SimArray& arr = design.arrays[it.fixed_array.Index()];
      for (uint32_t idx = 0; idx < arr.total_elems; ++idx) {
        const Logic4 ev = ReadArrayElemWithOverlay(state, it.fixed_array, idx)
                              .value_or(Logic4::Zero(arr.elem_width));
        total_w += ev.Width();
        chunks.push_back(ev);
      }
      continue;
    }
    if (it.expr == nullptr) {
      continue;
    }
    const EvalVal ev = EvalExpr(design, state, *it.expr, locals, now, rec_depth + 1);
    const ir::HvlKind item_hk = (it.hvl_kind != ir::HvlKind::kNone)
                                    ? it.hvl_kind
                                    : ResolveReceiverHvlKind(design, ev, *it.expr);
    if (item_hk == ir::HvlKind::kQueue) {
      const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
      if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        const uint32_t ew = (it.elem_width > 0u) ? it.elem_width : q->elem_width;
        for (size_t i = 0u; i < q->Size(); ++i) {
          Logic4 elem_bits = q->Get(i).bits.Resize(ew, false);
          total_w += ew;
          chunks.push_back(std::move(elem_bits));
        }
      }
    } else if (item_hk == ir::HvlKind::kDynArray) {
      const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
      if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        const uint32_t ew = (it.elem_width > 0u) ? it.elem_width : da->elem_width;
        for (size_t i = 0u; i < da->Size(); ++i) {
          Logic4 elem_bits = da->Get(i).bits.Resize(ew, false);
          total_w += ew;
          chunks.push_back(std::move(elem_bits));
        }
      }
    } else if (item_hk == ir::HvlKind::kString) {
      for (const char raw_ch : ev.str) {
        chunks.push_back(Logic4::FromU64(8u, static_cast<unsigned char>(raw_ch), false));
        total_w += 8u;
      }
    } else {
      total_w += ev.logic.Width();
      chunks.push_back(ev.logic);
    }
  }

  if (total_w == 0u) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(1, false),
                   .runtime_hvl_kind = ir::HvlKind::kNone};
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
  return EvalVal{
      .is_string = false, .logic = std::move(raw), .runtime_hvl_kind = ir::HvlKind::kNone};
}

Logic4 Kernel::Impl::EvalStreamSourceBits(const ir::SimDesign& design, const StateBuffer& state,
                                          const ir::IrExpr& rhs_expr,
                                          const std::vector<Logic4>& locals, uint64_t now,
                                          uint32_t rec_depth) {
  const EvalVal ev = EvalExpr(design, state, rhs_expr, locals, now, rec_depth);
  const ir::HvlKind rk = ResolveReceiverHvlKind(design, ev, rhs_expr);
  if (rk == ir::HvlKind::kQueue || rk == ir::HvlKind::kDynArray) {
    const auto h = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
    std::vector<Logic4> chunks;
    uint32_t total_w = 0;
    if (rk == ir::HvlKind::kQueue) {
      if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        for (size_t i = 0u; i < q->Size(); ++i) {
          chunks.push_back(q->Get(i).bits.Resize(q->elem_width, false));
          total_w += q->elem_width;
        }
      }
    } else {
      if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (size_t i = 0u; i < da->Size(); ++i) {
          chunks.push_back(da->Get(i).bits.Resize(da->elem_width, false));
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
  if (rk == ir::HvlKind::kString || ev.is_string) {
    if (ev.str.empty()) {
      return Logic4::Zero(1, false);
    }
    const uint32_t total_w = static_cast<uint32_t>(ev.str.size()) * 8u;
    Logic4 out(total_w, false);
    uint32_t cursor = total_w;
    for (const char raw_ch : ev.str) {
      const auto ch = static_cast<unsigned char>(raw_ch);
      cursor -= 8u;
      for (uint32_t b = 0; b < 8u; ++b) {
        out.SetBit(cursor + b, ((ch >> b) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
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
      const bool elem_4s = bits.HasUnknown();
      if (it.hvl_kind == ir::HvlKind::kQueue) {
        const uint32_t qh = hvl_heap.AllocQueue(ew, it.elem_signed, false, 0u, false, {}, 0u,
                                                ir::HvlKind::kNone, {}, elem_4s);
        if (auto* q = hvl_heap.GetQueue(qh); q != nullptr) {
          for (uint32_t k = 0; k < count; ++k)
            q->PushBack(HvlValue::FromLogic(ExtractStreamChunk(bits, cursor, ew, it.elem_signed)));
          if (!CheckHeapBudget(q->ElemBytes())) { q->Clear(); return; }
        }
        CommitBlockingLvalue(design, state, *it.lval, Logic4::FromU64(64u, qh, false), locals, now,
                             driver);
      } else {
        const uint32_t dh = hvl_heap.AllocDynArray(ew, it.elem_signed, false, 0u, elem_4s);
        if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
          da->Reserve(count);
          for (uint32_t k = 0; k < count; ++k)
            da->PushBack(HvlValue::FromLogic(ExtractStreamChunk(bits, cursor, ew, it.elem_signed)));
          if (!CheckHeapBudget(da->ElemBytes())) { da->Clear(); return; }
        }
        CommitBlockingLvalue(design, state, *it.lval, Logic4::FromU64(64u, dh, false), locals, now,
                             driver);
      }
      continue;
    }
    if (it.hvl_kind == ir::HvlKind::kString) {
      const uint32_t byte_count = dyn_bits / 8u;
      std::string unpacked;
      unpacked.reserve(byte_count);
      for (uint32_t k = 0; k < byte_count; ++k) {
        const Logic4 b = ExtractStreamChunk(bits, cursor, 8u, false);
        const char ch = static_cast<char>(b.ToU64().value_or(0) & 0xFFu);
        if (ch != '\0') {
          unpacked.push_back(ch);
        }
      }
      CommitBlockingLvalue(design, state, *it.lval, Logic4::Zero(64u, false), locals, now, driver,
                           std::string_view(unpacked));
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
  bool e4s = stream_bits.HasUnknown();
  if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    const SignalId rs = ResolveActiveSignal(sl->signal);
    ew = design.signals[rs.Index()].hvl_elem_width;
    esigned = design.signals[rs.Index()].hvl_elem_signed;
    e4s = design.signals[rs.Index()].hvl_elem_four_state;
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && current_local_metas_ != nullptr &&
             ll->slot < current_local_metas_->size()) {
    ew = (*current_local_metas_)[ll->slot].hvl_elem_width;
    esigned = (*current_local_metas_)[ll->slot].hvl_elem_signed;
    e4s = (*current_local_metas_)[ll->slot].hvl_elem_four_state;
  }
  ew = std::max<uint32_t>(1u, ew);
  const uint32_t count = stream_bits.Width() / ew;
  uint32_t cursor = stream_bits.Width();
  uint32_t handle = 0u;
  if (lhs.hvl_kind == ir::HvlKind::kQueue) {
    handle = hvl_heap.AllocQueue(ew, esigned, false, 0u, false, {}, 0u, ir::HvlKind::kNone, {}, e4s);
    if (auto* q = hvl_heap.GetQueue(handle); q != nullptr) {
      for (uint32_t k = 0; k < count; ++k)
        q->PushBack(HvlValue::FromLogic(ExtractStreamChunk(stream_bits, cursor, ew, esigned)));
      if (!CheckHeapBudget(q->ElemBytes())) { q->Clear(); return true; }
    }
  } else {
    handle = hvl_heap.AllocDynArray(ew, esigned, false, 0u, e4s);
    if (auto* da = hvl_heap.GetDynArray(handle); da != nullptr) {
      da->Reserve(count);
      for (uint32_t k = 0; k < count; ++k)
        da->PushBack(HvlValue::FromLogic(ExtractStreamChunk(stream_bits, cursor, ew, esigned)));
      if (!CheckHeapBudget(da->ElemBytes())) { da->Clear(); return true; }
    }
  }
  CommitBlockingLvalue(design, state, lhs, Logic4::FromU64(64u, handle, false), locals, now,
                       current_proc_);
  return true;
}

// =============================================================================
// 3. IEEE 1800-2023 §10.10 Unpacked Collection Literals & Concatenation
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalCollectionLit(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::CollectionLitIrExpr& clit,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  std::vector<HvlValue> vals;
  vals.reserve(clit.elems.size());
  bool elem_is_handle = clit.elem_is_handle || detail::IsGcTracedHvlKind(clit.elem_kind);
  ir::HvlKind elem_kind = clit.elem_kind;
  std::vector<uint32_t> elem_offs = clit.elem_handle_offsets;
  std::vector<ir::HvlKind> elem_kinds = clit.elem_handle_kinds;
  const auto append_logic = [&](const Logic4& bits) {
    vals.push_back(HvlValue::FromLogic(ResizeForAssign(bits, clit.elem_width, clit.elem_signed)));
  };
  const auto append_seq_vals = [&](const auto& seq) {
    for (size_t i = 0u; i < seq.Size(); ++i) {
      const HvlValue value = seq.Get(i);
      if (value.is_string) {
        vals.push_back(value);
      } else {
        append_logic(value.bits);
      }
    }
  };
  for (const ir::IrExprPtr& e : clit.elems) {
    // §10.10: splice unpacked operands in declaration order. Evaluate each operand
    // once and finish reading the old destination before replacing it (`q = {q, x}`).
    if (clit.is_concat) {
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e->node);
          ar != nullptr && ar->indices.empty()) {
        const ArrayId ra = ResolveActiveArray(ar->array);
        const auto& arr = design.arrays[ra.Index()];
        if (detail::IsGcTracedHvlKind(arr.hvl_elem_kind)) {
          elem_is_handle = true;
        }
        if (elem_kind == ir::HvlKind::kNone && arr.hvl_elem_kind != ir::HvlKind::kNone) {
          elem_kind = arr.hvl_elem_kind;
        }
        if (elem_offs.empty() && !arr.embedded_handle_offsets.empty()) {
          elem_offs = arr.embedded_handle_offsets;
        }
        for (uint32_t i = 0; i < arr.total_elems; ++i) {
          append_logic(ReadArrayElemWithOverlay(state, ra, i).value_or(arr.elem_init));
        }
        continue;
      }
      const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1, clit.elem_width);
      const auto kind = ResolveReceiverHvlKind(design, ev, *e);
      if (kind == ir::HvlKind::kQueue || kind == ir::HvlKind::kDynArray) {
        const auto handle = static_cast<uint32_t>(ev.logic.ToU64().value_or(0));
        if (kind == ir::HvlKind::kQueue) {
          if (const auto* q = hvl_heap.GetQueue(handle)) {
            elem_is_handle = elem_is_handle || q->elem_is_handle;
            if (elem_kind == ir::HvlKind::kNone && q->elem_kind != ir::HvlKind::kNone) {
              elem_kind = q->elem_kind;
            }
            if (elem_offs.empty() && !q->elem_handle_offsets.empty()) {
              elem_offs = q->elem_handle_offsets;
              elem_kinds = q->elem_handle_kinds;
            }
            append_seq_vals(*q);
          }
        } else if (const auto* da = hvl_heap.GetDynArray(handle)) {
          elem_is_handle = elem_is_handle || da->elem_is_handle;
          if (elem_kind == ir::HvlKind::kNone && da->elem_kind != ir::HvlKind::kNone) {
            elem_kind = da->elem_kind;
          }
          if (elem_offs.empty() && !da->elem_handle_offsets.empty()) {
            elem_offs = da->elem_handle_offsets;
            elem_kinds = da->elem_handle_kinds;
          }
          append_seq_vals(*da);
        }
        continue;
      }
      if (clit.elem_is_string || ev.is_string) {
        vals.push_back(HvlValue::FromString(ev.str));
      } else {
        append_logic(ev.logic);
      }
      continue;
    }
    const EvalVal ev = EvalExpr(design, state, *e, locals, now, rec_depth + 1, clit.elem_width);
    if (clit.elem_is_string || ev.is_string) {
      vals.push_back(HvlValue::FromString(ev.str));
    } else if (clit.elem_kind == ir::HvlKind::kQueue || clit.elem_kind == ir::HvlKind::kDynArray ||
               clit.elem_kind == ir::HvlKind::kAssocArray) {
      vals.push_back(HvlValue::FromLogic(CloneContainerIfNeeded(
          clit.elem_kind, ResolveReceiverHvlKind(design, ev, *e), ev.logic, 0u, std::nullopt, 0u,
          clit.elem_four_state ? std::optional<bool>(true) : std::nullopt)));
    } else if (!clit.elem_handle_kinds.empty()) {
      vals.push_back(PrepareContainerElemWrite(clit.elem_kind, 0u, clit.elem_handle_offsets,
                                               clit.elem_handle_kinds,
                                               ResolveReceiverHvlKind(design, ev, *e), ev.logic,
                                               clit.elem_width, clit.elem_signed, true));
    } else {
      append_logic(ev.logic);
    }
  }
  uint32_t h = 0u;
  if (clit.kind == ir::HvlKind::kAssocArray) {
    h = hvl_heap.AllocAssocArray(clit.elem_width, clit.elem_signed, clit.key_is_string,
                                 elem_is_handle, false, std::move(elem_offs), clit.elem_is_string,
                                 0u, elem_kind, std::move(elem_kinds), clit.key_width,
                                 clit.key_signed, clit.elem_four_state);
    if (auto* aa = hvl_heap.GetAssocArray(h)) {
      if (clit.key_is_string) {
        for (size_t i = 0; i < vals.size() && i < clit.assoc_str_keys.size(); ++i) {
          if (const auto& key = clit.assoc_str_keys[i]; key.has_value()) {
            aa->str_map.insert_or_assign(*key, std::move(vals[i]));
          } else {
            aa->default_value = std::move(vals[i]);
          }
        }
      } else {
        for (size_t i = 0; i < vals.size() && i < clit.assoc_keys.size(); ++i) {
          if (const auto key = clit.assoc_keys[i]; key.has_value()) {
            const int64_t norm_k = aa->NormalizeIntKey(Logic4::FromI64(64u, *key, true));
            aa->int_map.insert_or_assign(norm_k, std::move(vals[i]));
          } else {
            aa->default_value = std::move(vals[i]);
          }
        }
      }
    }
  } else if (clit.kind == ir::HvlKind::kDynArray) {
    h = hvl_heap.AllocDynArray(clit.elem_width, clit.elem_signed, clit.elem_is_string, 0u,
                               clit.elem_four_state, 0, false, elem_is_handle, std::move(elem_offs),
                               0u, elem_kind, std::move(elem_kinds));
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      da->AssignFromBoxed(std::move(vals));
      if (!CheckHeapBudget(da->ElemBytes())) {
        da->Clear();
        return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
      }
    }
  } else {
    h = hvl_heap.AllocQueue(clit.elem_width, clit.elem_signed, clit.elem_is_string, 0u,
                            elem_is_handle, std::move(elem_offs), 0u, elem_kind,
                            std::move(elem_kinds), clit.elem_four_state);
    if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
      q->AssignFromBoxed(std::move(vals));
      if (!CheckHeapBudget(q->ElemBytes())) {
        q->Clear();
        return EvalVal{.logic = Logic4::Zero(64u, false), .runtime_hvl_kind = clit.kind};
      }
    }
  }
  return EvalVal{.is_string = false,
                 .is_fresh_temp_container = (clit.kind == ir::HvlKind::kDynArray && h != 0u),
                 .logic = Logic4::FromU64(64u, h, false),
                 .runtime_hvl_kind = clit.kind};
}

}  // namespace svpp::sim
