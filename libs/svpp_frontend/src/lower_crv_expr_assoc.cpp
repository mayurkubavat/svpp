// =============================================================================
// lower_crv_expr_assoc.cpp — N-D Packed Array CRV Indexing & Slicing Helpers
// =============================================================================

/// @file lower_crv_expr_assoc.cpp
/// @brief Implements arbitrary N-dimensional packed-array dimension peeling,
///        constant index/slice bit-offset mapping, and dynamic shift generation
///        for CRV constraint lowering (IEEE 1800-2023 §7.4.1, §11.5.1, §18.5).

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

#include "lower_crv_assoc.hpp"

namespace svpp::frontend::detail {

std::pair<int64_t, int64_t> EffectivePackedBounds(const lang::ResolvedType& vt) noexcept;
ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc);
ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn);

namespace {

constexpr uint32_t kMaxCrvPackedWidth = 4096u;

struct OuterPackedSpec {
  int64_t msb = 0;
  int64_t lsb = 0;
  uint64_t span = 1u;
  uint32_t elem_w = 1u;
};

[[nodiscard]] uint64_t PackedDimSpan(int64_t msb, int64_t lsb) noexcept {
  const int64_t hi = std::max(msb, lsb);
  const int64_t lo = std::min(msb, lsb);
  return static_cast<uint64_t>(hi - lo) + 1u;
}

[[nodiscard]] std::optional<OuterPackedSpec> GetOuterPackedSpec(
    const lang::ResolvedType& vt) noexcept {
  if (!vt.is_packed || vt.width == 0u || vt.width > kMaxCrvPackedWidth) {
    return std::nullopt;
  }
  if (!vt.packed_dims.empty()) {
    const int64_t omsb = vt.packed_dims[0].first;
    const int64_t olsb = vt.packed_dims[0].second;
    const uint64_t span = PackedDimSpan(omsb, olsb);
    if (span == 0u || span > kMaxCrvPackedWidth) {
      return std::nullopt;
    }
    uint32_t ew = 0u;
    if (vt.packed_elem_width > 0u &&
        static_cast<uint64_t>(vt.packed_elem_width) * span == vt.width) {
      ew = vt.packed_elem_width;
    } else if ((vt.width % span) == 0u) {
      ew = static_cast<uint32_t>(vt.width / span);
    } else {
      return std::nullopt;
    }
    if (ew == 0u) {
      return std::nullopt;
    }
    return OuterPackedSpec{.msb = omsb, .lsb = olsb, .span = span, .elem_w = ew};
  }
  if (vt.packed_elem_width > 1u && vt.packed_elem_width <= vt.width &&
      (vt.width % vt.packed_elem_width) == 0u) {
    const uint64_t span = vt.width / vt.packed_elem_width;
    return OuterPackedSpec{.msb = static_cast<int64_t>(span - 1u),
                           .lsb = 0,
                           .span = span,
                           .elem_w = vt.packed_elem_width};
  }
  const auto [emsb, elsb] = EffectivePackedBounds(vt);
  return OuterPackedSpec{.msb = emsb, .lsb = elsb, .span = PackedDimSpan(emsb, elsb), .elem_w = 1u};
}

[[nodiscard]] ir::ConstraintExprPtr MkConstI32(int64_t v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = ir::CConstExpr{Logic4::FromI64(32u, v, true)}, .loc = loc});
}

[[nodiscard]] ir::ConstraintExprPtr MkConstU32(uint32_t v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = ir::CConstExpr{Logic4::FromU64(32u, v, false)}, .loc = loc});
}

[[nodiscard]] ir::ConstraintExprPtr MakeSubI64(ir::ConstraintExprPtr a, int64_t c, SourceLoc loc) {
  if (c == 0) {
    return a;
  }
  return CrvPureFoldB(ir::CBinaryOp::kSub, std::move(a), MkConstI32(c, loc), loc);
}

[[nodiscard]] ir::ConstraintExprPtr MakeConstSubExpr(int64_t c, ir::ConstraintExprPtr b,
                                                     SourceLoc loc) {
  return CrvPureFoldB(ir::CBinaryOp::kSub, MkConstI32(c, loc), std::move(b), loc);
}

}  // namespace

uint32_t CrvPackedOuterElemWidth(const lang::ResolvedType& rt) noexcept {
  const auto spec = GetOuterPackedSpec(rt);
  return spec.has_value() ? spec->elem_w : 1u;
}

std::optional<lang::ResolvedType> PeelCrvPackedDim(const lang::ResolvedType& outer_rt) {
  const auto spec = GetOuterPackedSpec(outer_rt);
  if (!spec.has_value()) {
    return std::nullopt;
  }
  // Plain 1-D bit vector yields a 1-bit scalar, not an indexable packed sub-array.
  if (outer_rt.packed_dims.size() <= 1u && spec->elem_w <= 1u) {
    return std::nullopt;
  }
  lang::ResolvedType inner_rt;
  inner_rt.is_packed = true;
  inner_rt.width = spec->elem_w;
  inner_rt.is_signed = (outer_rt.packed_elem_signed_mask & 1ULL) != 0u;
  inner_rt.packed_elem_signed_mask = outer_rt.packed_elem_signed_mask >> 1u;
  inner_rt.struct_fields = outer_rt.struct_fields;
  if (outer_rt.packed_dims.size() >= 2u) {
    inner_rt.packed_dims.assign(outer_rt.packed_dims.begin() + 1, outer_rt.packed_dims.end());
    const uint64_t next_span =
        PackedDimSpan(inner_rt.packed_dims[0].first, inner_rt.packed_dims[0].second);
    const bool inner_multi =
        (inner_rt.packed_dims.size() >= 2u) ||
        (next_span > 0u && inner_rt.width > next_span && (inner_rt.width % next_span) == 0u);
    if (inner_multi && next_span > 0u && (inner_rt.width % next_span) == 0u) {
      inner_rt.msb = static_cast<int32_t>(inner_rt.width - 1u);
      inner_rt.lsb = 0;
      inner_rt.packed_elem_width = static_cast<uint32_t>(inner_rt.width / next_span);
    } else {
      inner_rt.msb = inner_rt.packed_dims[0].first;
      inner_rt.lsb = inner_rt.packed_dims[0].second;
      inner_rt.packed_elem_width = 0u;
    }
  } else {
    // 1-D packed array of multi-bit elements (e.g., `struct packed` or `byte [1:0]`).
    inner_rt.msb = (inner_rt.width > 0u) ? static_cast<int32_t>(inner_rt.width - 1u) : 0;
    inner_rt.lsb = 0;
    inner_rt.packed_elem_width = 0u;
  }
  return inner_rt;
}

std::optional<std::pair<uint32_t, uint32_t>> MapCrvPackedBitIndex(const lang::ResolvedType& vt,
                                                                  int64_t sv_idx) noexcept {
  const auto spec = GetOuterPackedSpec(vt);
  if (!spec.has_value()) {
    return std::nullopt;
  }
  const int64_t lo = std::min(spec->msb, spec->lsb);
  const int64_t hi = std::max(spec->msb, spec->lsb);
  if (sv_idx < lo || sv_idx > hi) {
    return std::nullopt;
  }
  const uint64_t phys_elem = (spec->msb >= spec->lsb) ? static_cast<uint64_t>(sv_idx - spec->lsb)
                                                      : static_cast<uint64_t>(spec->lsb - sv_idx);
  const uint64_t bit_lsb = phys_elem * spec->elem_w;
  if (bit_lsb + spec->elem_w > vt.width) {
    return std::nullopt;
  }
  return std::make_pair(static_cast<uint32_t>(bit_lsb + spec->elem_w - 1u),
                        static_cast<uint32_t>(bit_lsb));
}

std::optional<std::pair<uint32_t, uint32_t>> MapCrvPackedSliceBounds(const lang::ResolvedType& vt,
                                                                     lang::SliceKind kind,
                                                                     int64_t lv,
                                                                     int64_t rv) noexcept {
  const auto spec = GetOuterPackedSpec(vt);
  if (!spec.has_value()) {
    return std::nullopt;
  }
  const bool asc = (spec->msb < spec->lsb);
  const int64_t lo = std::min(spec->msb, spec->lsb);
  const int64_t hi = std::max(spec->msb, spec->lsb);
  uint64_t elem_hi = 0u;
  uint64_t elem_lo = 0u;
  if (kind == lang::SliceKind::kConstRange) {
    if (!asc) {
      if (lv < rv || rv < lo || lv > hi) {
        return std::nullopt;
      }
      elem_hi = static_cast<uint64_t>(lv - spec->lsb);
      elem_lo = static_cast<uint64_t>(rv - spec->lsb);
    } else {
      if (lv > rv || lv < lo || rv > hi) {
        return std::nullopt;
      }
      elem_hi = static_cast<uint64_t>(spec->lsb - lv);
      elem_lo = static_cast<uint64_t>(spec->lsb - rv);
    }
  } else {
    if (rv <= 0 || static_cast<uint64_t>(rv) > spec->span) {
      return std::nullopt;
    }
    const int64_t wm1 = rv - 1;
    if (kind == lang::SliceKind::kIndexedPlus) {
      if (lv < lo || lv > hi - wm1) {
        return std::nullopt;
      }
      if (!asc) {
        elem_lo = static_cast<uint64_t>(lv - spec->lsb);
        elem_hi = elem_lo + static_cast<uint64_t>(wm1);
      } else {
        elem_hi = static_cast<uint64_t>(spec->lsb - lv);
        elem_lo = elem_hi - static_cast<uint64_t>(wm1);
      }
    } else if (kind == lang::SliceKind::kIndexedMinus) {
      if (lv > hi || lv < lo + wm1) {
        return std::nullopt;
      }
      if (!asc) {
        elem_hi = static_cast<uint64_t>(lv - spec->lsb);
        elem_lo = elem_hi - static_cast<uint64_t>(wm1);
      } else {
        elem_lo = static_cast<uint64_t>(spec->lsb - lv);
        elem_hi = elem_lo + static_cast<uint64_t>(wm1);
      }
    } else {
      return std::nullopt;
    }
  }
  const uint64_t bit_lsb = elem_lo * spec->elem_w;
  const uint64_t bit_msb = (elem_hi + 1u) * spec->elem_w - 1u;
  if (bit_msb >= vt.width || bit_msb < bit_lsb) {
    return std::nullopt;
  }
  return std::make_pair(static_cast<uint32_t>(bit_msb), static_cast<uint32_t>(bit_lsb));
}

std::optional<std::pair<ir::ConstraintExprPtr, uint32_t>> BuildCrvDynamicShift(
    const lang::ResolvedType& vt, ir::ConstraintExprPtr idx_e,
    std::optional<std::pair<lang::SliceKind, uint32_t>> slice_spec, SourceLoc loc) {
  if (!idx_e) {
    return std::nullopt;
  }
  const auto spec = GetOuterPackedSpec(vt);
  if (!spec.has_value()) {
    return std::nullopt;
  }
  const bool asc = (spec->msb < spec->lsb);
  auto scale_shift = [&](ir::ConstraintExprPtr elem_sh) -> ir::ConstraintExprPtr {
    if (spec->elem_w == 1u) {
      return CrvPureCastFor(std::move(elem_sh), 32u, false);
    }
    return CrvPureCastFor(
        CrvPureFoldB(ir::CBinaryOp::kMul, std::move(elem_sh), MkConstU32(spec->elem_w, loc), loc),
        32u, false);
  };
  if (!slice_spec.has_value()) {
    ir::ConstraintExprPtr elem_sh = !asc ? MakeSubI64(std::move(idx_e), spec->lsb, loc)
                                         : MakeConstSubExpr(spec->lsb, std::move(idx_e), loc);
    return std::make_pair(scale_shift(std::move(elem_sh)), spec->elem_w);
  }
  const auto [kind, w] = *slice_spec;
  if (w == 0u || static_cast<uint64_t>(w) > spec->span || kind == lang::SliceKind::kConstRange) {
    return std::nullopt;
  }
  const uint64_t total_w = static_cast<uint64_t>(w) * spec->elem_w;
  if (total_w == 0u || total_w > vt.width) {
    return std::nullopt;
  }
  const int64_t wm1 = static_cast<int64_t>(w - 1u);
  ir::ConstraintExprPtr elem_sh;
  if (!asc) {
    elem_sh = (kind == lang::SliceKind::kIndexedPlus)
                  ? MakeSubI64(std::move(idx_e), spec->lsb, loc)
                  : MakeSubI64(std::move(idx_e), spec->lsb + wm1, loc);
  } else {
    elem_sh = (kind == lang::SliceKind::kIndexedPlus)
                  ? MakeConstSubExpr(spec->lsb - wm1, std::move(idx_e), loc)
                  : MakeConstSubExpr(spec->lsb, std::move(idx_e), loc);
  }
  return std::make_pair(scale_shift(std::move(elem_sh)), static_cast<uint32_t>(total_w));
}

std::pair<uint32_t, bool> InferCapturedIrExprWS(const ir::IrExpr& e, const ir::SimDesign& design,
                                                const LocalFrameBuilder* fb, ClassId cur_cls,
                                                uint32_t fallback_w) {
  auto recv_class = [&](auto&& self, const ir::IrExpr* p) -> ClassId {
    if (p == nullptr)
      return ClassId::Invalid();
    if (std::holds_alternative<ir::ThisIrExpr>(p->node))
      return cur_cls;
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&p->node);
        lr != nullptr && fb != nullptr && fb->slots != nullptr && lr->slot < fb->slots->size()) {
      return (*fb->slots)[lr->slot].class_id;
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&p->node);
        sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design.signals.size()) {
      return design.signals[sr->signal.Index()].class_id;
    }
    if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&p->node); of != nullptr) {
      const ClassId bc = self(self, of->obj_expr.get());
      if (bc.IsValid() && bc.Index() < design.classes.size()) {
        const auto& cdef = design.classes[bc.Index()];
        if (const auto it = cdef.field_index.find(of->field_name); it != cdef.field_index.end()) {
          return cdef.fields[it->second].class_id;
        }
      }
    }
    return ClassId::Invalid();
  };
  return std::visit(
      [&](const auto& n) -> std::pair<uint32_t, bool> {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return {std::max<uint32_t>(1u, n.value.Width()), n.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return {std::max<uint32_t>(1u, n.width), n.is_signed};
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          const auto& s = design.signals[n.signal.Index()];
          return {std::max<uint32_t>(1u, s.width), s.is_signed};
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          const auto& a = design.arrays[n.array.Index()];
          return {std::max<uint32_t>(1u, a.elem_width), a.elem_signed};
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return {std::max<uint32_t>(1u, n.width), n.result_signed};
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          const auto& sub = design.subprograms[n.subprogram_id];
          return {std::max<uint32_t>(1u, sub.return_width), sub.return_signed};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          if (n != nullptr) {
            if (const ClassId rc = recv_class(recv_class, n->receiver.get());
                rc.IsValid() && rc.Index() < design.classes.size()) {
              const auto& cdef = design.classes[rc.Index()];
              if (const auto mit = cdef.vtable.find(n->method); mit != cdef.vtable.end()) {
                const auto& sub = design.subprograms[mit->second];
                return {std::max<uint32_t>(1u, sub.return_width), sub.return_signed};
              }
            }
          }
          return {32u, true};
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          const ir::HvlIndexReadIrExpr* root = &n;
          for (uint32_t d = 0u; d < 16u && !root->handle_sig.IsValid() &&
                                !root->local_slot.has_value() && root->handle_expr != nullptr;
               ++d) {
            const auto* inner = std::get_if<ir::HvlIndexReadIrExpr>(&root->handle_expr->node);
            if (inner == nullptr) {
              break;
            }
            root = inner;
          }
          if (root->handle_sig.IsValid() && root->handle_sig.Index() < design.signals.size()) {
            const auto& s = design.signals[root->handle_sig.Index()];
            return {std::max<uint32_t>(1u, s.hvl_elem_width), s.hvl_elem_signed};
          }
          if (root->local_slot.has_value() && fb != nullptr && fb->slots != nullptr &&
              *root->local_slot < fb->slots->size()) {
            const auto& lm = (*fb->slots)[*root->local_slot];
            return {std::max<uint32_t>(1u, lm.hvl_elem_width), lm.hvl_elem_signed};
          }
          if (const auto* of = root->handle_expr
                                   ? std::get_if<ir::ObjFieldReadIrExpr>(&root->handle_expr->node)
                                   : nullptr;
              of != nullptr) {
            if (const ClassId rc = recv_class(recv_class, of->obj_expr.get());
                rc.IsValid() && rc.Index() < design.classes.size()) {
              const auto& cdef = design.classes[rc.Index()];
              if (const auto it = cdef.field_index.find(of->field_name);
                  it != cdef.field_index.end()) {
                return {std::max<uint32_t>(1u, cdef.fields[it->second].elem_width),
                        cdef.fields[it->second].elem_signed};
              }
            }
          }
          return {fallback_w > 0u ? fallback_w : 32u, false};
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (const ClassId rc = recv_class(recv_class, n.obj_expr.get());
              rc.IsValid() && rc.Index() < design.classes.size()) {
            const auto& cdef = design.classes[rc.Index()];
            if (const auto it = cdef.field_index.find(n.field_name); it != cdef.field_index.end()) {
              return {std::max<uint32_t>(1u, cdef.fields[it->second].width),
                      cdef.fields[it->second].is_signed};
            }
          }
          return {fallback_w > 0u ? fallback_w : 32u, true};
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          return {n.target_width > 0u ? n.target_width : (fallback_w > 0u ? fallback_w : 32u),
                  n.target_signed.value_or(false)};
        } else {
          return {fallback_w > 0u ? fallback_w : 32u, true};
        }
      },
      e.node);
}

}  // namespace svpp::frontend::detail
