/**
 * @file lower_crv_func_lhs.cpp
 * @brief Unified packed bit-select, slice, 2-D packed, struct-member, and dynamic-shift
 *        LHS/RHS helpers for pure CRV constraint function inlining.
 */
#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
ir::ConstraintExprPtr CloneConstraintExpr(const ir::ConstraintExpr& ce);
std::optional<int64_t> CrvPureConstI64(const ir::ConstraintExprPtr& e) noexcept;
ir::ConstraintExprPtr CrvPureFoldU(ir::CUnaryOp op, ir::ConstraintExprPtr opnd, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldT(ir::ConstraintExprPtr c, ir::ConstraintExprPtr t,
                                   ir::ConstraintExprPtr e, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldSlice(ir::ConstraintExprPtr base, uint32_t msb, uint32_t lsb,
                                       SourceLoc loc);
ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn);
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;

std::pair<int64_t, int64_t> EffectivePackedBounds(const lang::ResolvedType& vt) noexcept {
  const int64_t hi = std::max<int64_t>(vt.msb, vt.lsb);
  const int64_t lo = std::min<int64_t>(vt.msb, vt.lsb);
  if (hi - lo + 1 == static_cast<int64_t>(vt.width)) {
    return {vt.msb, vt.lsb};
  }
  return {static_cast<int64_t>(vt.width) - 1, 0};
}

lang::ResolvedType ResolvedTypeFromStructField(const lang::ResolvedStructField& sf) {
  lang::ResolvedType rt;
  rt.is_packed = sf.is_packed;
  rt.width = sf.width;
  rt.is_signed = sf.is_signed;
  rt.four_state = sf.four_state;
  rt.packed_elem_width = sf.packed_elem_width;
  rt.packed_elem_signed_mask = sf.packed_elem_signed_mask;
  rt.packed_dims = sf.packed_dims;
  rt.struct_fields = sf.sub_fields;
  if (sf.packed_dims.size() == 1u) {
    rt.msb = sf.packed_dims[0].first;
    rt.lsb = sf.packed_dims[0].second;
  } else {
    rt.msb = (sf.width > 0u) ? static_cast<int32_t>(sf.width - 1u) : 0;
    rt.lsb = 0;
  }
  return rt;
}

namespace {

constexpr uint32_t kMaxCrvPureWidth = 4096u;
using CEPtr = ir::ConstraintExprPtr;
using PureVT = std::unordered_map<std::string, lang::ResolvedType>;

CEPtr Mk(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}

}  // namespace

std::optional<std::pair<uint32_t, uint32_t>> MapPackedBitIndex(const lang::ResolvedType& vt,
                                                               int64_t sv_idx) noexcept {
  if (!vt.is_packed || vt.width == 0u || vt.width > kMaxCrvPureWidth) {
    return std::nullopt;
  }
  if (vt.packed_elem_width > 0u && vt.packed_dims.size() == 2u) {
    const int64_t omsb = vt.packed_dims[0].first;
    const int64_t olsb = vt.packed_dims[0].second;
    const uint32_t ew = vt.packed_elem_width;
    const int64_t lo = std::min(omsb, olsb);
    const int64_t hi = std::max(omsb, olsb);
    if (sv_idx < lo || sv_idx > hi) {
      return std::nullopt;
    }
    const uint64_t phys_elem = (omsb >= olsb) ? static_cast<uint64_t>(sv_idx - olsb)
                                              : static_cast<uint64_t>(olsb - sv_idx);
    const uint64_t bit_lsb = phys_elem * ew;
    if (ew == 0u || bit_lsb + ew > vt.width) {
      return std::nullopt;
    }
    return std::make_pair(static_cast<uint32_t>(bit_lsb + ew - 1u), static_cast<uint32_t>(bit_lsb));
  }
  if (vt.packed_elem_width != 0u || vt.packed_dims.size() > 1u) {
    return std::nullopt;
  }
  const auto [emsb, elsb] = EffectivePackedBounds(vt);
  const int64_t lo = std::min(emsb, elsb);
  const int64_t hi = std::max(emsb, elsb);
  if (sv_idx < lo || sv_idx > hi) {
    return std::nullopt;
  }
  const auto phys = static_cast<uint32_t>((emsb >= elsb) ? (sv_idx - elsb) : (elsb - sv_idx));
  return std::make_pair(phys, phys);
}

std::optional<std::pair<uint32_t, uint32_t>> MapPackedSliceBounds(const lang::ResolvedType& vt,
                                                                  lang::SliceKind kind, int64_t lv,
                                                                  int64_t rv) noexcept {
  if (!vt.is_packed || vt.width == 0u || vt.width > kMaxCrvPureWidth ||
      vt.packed_elem_width != 0u || vt.packed_dims.size() > 1u) {
    return std::nullopt;
  }
  const auto [emsb, elsb] = EffectivePackedBounds(vt);
  const bool asc = (emsb < elsb);
  const int64_t lo = std::min(emsb, elsb);
  const int64_t hi = std::max(emsb, elsb);
  if (kind == lang::SliceKind::kConstRange) {
    if (!asc) {
      if (lv < rv || rv < lo || lv > hi) {
        return std::nullopt;
      }
      return std::make_pair(static_cast<uint32_t>(lv - elsb), static_cast<uint32_t>(rv - elsb));
    }
    if (lv > rv || lv < lo || rv > hi) {
      return std::nullopt;
    }
    return std::make_pair(static_cast<uint32_t>(elsb - lv), static_cast<uint32_t>(elsb - rv));
  }
  if (rv <= 0 || rv > static_cast<int64_t>(vt.width)) {
    return std::nullopt;
  }
  const int64_t wm1 = rv - 1;
  if (kind == lang::SliceKind::kIndexedPlus) {
    if (lv < lo || lv > hi - wm1) {
      return std::nullopt;
    }
    if (!asc) {
      const auto plsb = static_cast<uint32_t>(lv - elsb);
      return std::make_pair(plsb + static_cast<uint32_t>(wm1), plsb);
    }
    const auto pmsb = static_cast<uint32_t>(elsb - lv);
    return std::make_pair(pmsb, pmsb - static_cast<uint32_t>(wm1));
  }
  if (kind == lang::SliceKind::kIndexedMinus) {
    if (lv > hi || lv < lo + wm1) {
      return std::nullopt;
    }
    if (!asc) {
      const auto pmsb = static_cast<uint32_t>(lv - elsb);
      return std::make_pair(pmsb, pmsb - static_cast<uint32_t>(wm1));
    }
    const auto plsb = static_cast<uint32_t>(elsb - lv);
    return std::make_pair(plsb + static_cast<uint32_t>(wm1), plsb);
  }
  return std::nullopt;
}

namespace {

CEPtr MakeSubI64(CEPtr a, int64_t c, SourceLoc loc) {
  if (c == 0) {
    return a;
  }
  return CrvPureFoldB(ir::CBinaryOp::kSub, std::move(a),
                      Mk(ir::CConstExpr{Logic4::FromI64(32u, c, true)}, loc), loc);
}

CEPtr MakeConstSubExpr(int64_t c, CEPtr b, SourceLoc loc) {
  return CrvPureFoldB(ir::CBinaryOp::kSub, Mk(ir::CConstExpr{Logic4::FromI64(32u, c, true)}, loc),
                      std::move(b), loc);
}

}  // namespace

std::optional<std::pair<CEPtr, uint32_t>> BuildDynamicShift(
    const lang::ResolvedType& vt, CEPtr idx_e,
    std::optional<std::pair<lang::SliceKind, uint32_t>> slice_spec, SourceLoc loc) {
  if (!idx_e || !vt.is_packed || vt.width == 0u || vt.width > kMaxCrvPureWidth) {
    return std::nullopt;
  }
  if (!slice_spec.has_value() && vt.packed_elem_width > 0u && vt.packed_dims.size() == 2u) {
    const int64_t omsb = vt.packed_dims[0].first;
    const int64_t olsb = vt.packed_dims[0].second;
    const uint32_t ew = vt.packed_elem_width;
    CEPtr elem_sh = (omsb >= olsb) ? MakeSubI64(std::move(idx_e), olsb, loc)
                                   : MakeConstSubExpr(olsb, std::move(idx_e), loc);
    CEPtr bit_sh =
        (ew == 1u) ? std::move(elem_sh)
                   : CrvPureFoldB(ir::CBinaryOp::kMul, std::move(elem_sh),
                                  Mk(ir::CConstExpr{Logic4::FromU64(32u, ew, false)}, loc), loc);
    return std::make_pair(CrvPureCastFor(std::move(bit_sh), 32u, false), ew);
  }
  if (vt.packed_elem_width != 0u || vt.packed_dims.size() > 1u) {
    return std::nullopt;
  }
  const auto [emsb, elsb] = EffectivePackedBounds(vt);
  const bool asc = (emsb < elsb);
  if (!slice_spec.has_value()) {
    CEPtr sh = !asc ? MakeSubI64(std::move(idx_e), elsb, loc)
                    : MakeConstSubExpr(elsb, std::move(idx_e), loc);
    return std::make_pair(CrvPureCastFor(std::move(sh), 32u, false), 1u);
  }
  const auto [kind, w] = *slice_spec;
  if (w == 0u || w > vt.width || kind == lang::SliceKind::kConstRange) {
    return std::nullopt;
  }
  const int64_t wm1 = static_cast<int64_t>(w - 1u);
  CEPtr sh;
  if (!asc) {
    sh = (kind == lang::SliceKind::kIndexedPlus) ? MakeSubI64(std::move(idx_e), elsb, loc)
                                                 : MakeSubI64(std::move(idx_e), elsb + wm1, loc);
  } else {
    sh = (kind == lang::SliceKind::kIndexedPlus)
             ? MakeConstSubExpr(elsb - wm1, std::move(idx_e), loc)
             : MakeConstSubExpr(elsb, std::move(idx_e), loc);
  }
  return std::make_pair(CrvPureCastFor(std::move(sh), 32u, false), w);
}

namespace {

struct ResolvedPureTargetBase {
  std::string root_name;
  lang::ResolvedType root_vt;
  lang::ResolvedType field_rt;
  uint32_t acc_lsb = 0u;
};

std::optional<ResolvedPureTargetBase> ResolveTypedBase(const lang::Expr& base,
                                                       const PureVT& vtypes) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&base.node)) {
    if (!id->package_scope.empty() || !id->scope_chain.empty()) {
      return std::nullopt;
    }
    const auto vit = vtypes.find(id->name);
    if (vit == vtypes.end() || !vit->second.is_packed || vit->second.width == 0u ||
        vit->second.width > kMaxCrvPureWidth) {
      return std::nullopt;
    }
    return ResolvedPureTargetBase{
        .root_name = id->name,
        .root_vt = vit->second,
        .field_rt = vit->second,
        .acc_lsb = 0u,
    };
  }
  if (std::holds_alternative<lang::MemberExpr>(base.node)) {
    std::vector<std::string> tail;
    const lang::Expr* cur = &base;
    while (const auto* m = cur ? std::get_if<lang::MemberExpr>(&cur->node) : nullptr) {
      tail.push_back(m->member);
      cur = m->base.get();
    }
    const auto* rid = cur ? std::get_if<lang::IdentExpr>(&cur->node) : nullptr;
    if (!rid || !rid->package_scope.empty() || !rid->scope_chain.empty()) {
      return std::nullopt;
    }
    const auto vit = vtypes.find(rid->name);
    if (vit == vtypes.end() || !vit->second.is_packed || vit->second.is_tagged_union ||
        vit->second.struct_fields.empty() || vit->second.width == 0u ||
        vit->second.width > kMaxCrvPureWidth) {
      return std::nullopt;
    }
    const auto* sfs = &vit->second.struct_fields;
    const lang::ResolvedStructField* leaf = nullptr;
    uint32_t acc_lsb = 0u;
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
      leaf = nullptr;
      for (const auto& sf : *sfs) {
        if (sf.name == *it) {
          leaf = &sf;
          acc_lsb += sf.lsb_offset;
          sfs = &sf.sub_fields;
          break;
        }
      }
      if (leaf == nullptr) {
        return std::nullopt;
      }
    }
    if (leaf == nullptr || leaf->width == 0u || acc_lsb + leaf->width > vit->second.width) {
      return std::nullopt;
    }
    return ResolvedPureTargetBase{
        .root_name = rid->name,
        .root_vt = vit->second,
        .field_rt = ResolvedTypeFromStructField(*leaf),
        .acc_lsb = acc_lsb,
    };
  }
  return std::nullopt;
}

CEPtr UpdatePhysBitSlice(const lang::ResolvedType& root_vt, uint32_t phys_msb, uint32_t phys_lsb,
                         const CEPtr& cur_val, std::optional<lang::BinaryOp> comp, CEPtr rhs,
                         SourceLoc loc) {
  if (!cur_val || !rhs || !root_vt.is_packed || root_vt.width == 0u ||
      root_vt.width > kMaxCrvPureWidth || phys_msb < phys_lsb || phys_msb >= root_vt.width) {
    return nullptr;
  }
  const uint32_t sw = root_vt.width;
  const uint32_t fw = phys_msb - phys_lsb + 1u;
  if (comp.has_value()) {
    auto cur_f = CrvPureFoldSlice(CloneConstraintExpr(*cur_val), phys_msb, phys_lsb, loc);
    rhs = CrvPureFoldB(MapConstraintBinaryOp(*comp), std::move(cur_f), std::move(rhs), loc);
  }
  Logic4 keep = Logic4::Zero(sw, false);
  for (uint32_t b = 0u; b < sw; ++b) {
    const bool in_slice = (b >= phys_lsb && b <= phys_msb);
    keep.SetBit(b, in_slice ? Bit4::kZero : Bit4::kOne);
  }
  auto ins = CrvPureCastFor(CrvPureCastFor(std::move(rhs), fw, false), sw, false);
  if (phys_lsb > 0u) {
    ins = CrvPureFoldB(ir::CBinaryOp::kShl, std::move(ins),
                       Mk(ir::CConstExpr{Logic4::FromU64(32u, phys_lsb, false)}, loc), loc);
  }
  auto cleared = CrvPureFoldB(ir::CBinaryOp::kBitAnd, CloneConstraintExpr(*cur_val),
                              Mk(ir::CConstExpr{std::move(keep)}, loc), loc);
  auto res = CrvPureFoldB(ir::CBinaryOp::kBitOr, std::move(cleared), std::move(ins), loc);
  return root_vt.is_signed ? CrvPureCastFor(std::move(res), sw, true) : std::move(res);
}

CEPtr UpdateDynamicBitSlice(const lang::ResolvedType& root_vt, CEPtr phys_sh, uint32_t slice_w,
                            const CEPtr& cur_val, std::optional<lang::BinaryOp> comp, CEPtr rhs,
                            SourceLoc loc) {
  if (!cur_val || !rhs || !phys_sh || !root_vt.is_packed || root_vt.width == 0u ||
      root_vt.width > kMaxCrvPureWidth || slice_w == 0u || slice_w > root_vt.width) {
    return nullptr;
  }
  const uint32_t sw = root_vt.width;
  if (comp.has_value()) {
    auto cur_f = CrvPureFoldSlice(CrvPureFoldB(ir::CBinaryOp::kShr, CloneConstraintExpr(*cur_val),
                                               CloneConstraintExpr(*phys_sh), loc),
                                  slice_w - 1u, 0u, loc);
    rhs = CrvPureFoldB(MapConstraintBinaryOp(*comp), std::move(cur_f), std::move(rhs), loc);
  }
  Logic4 wmask = Logic4::Zero(sw, false);
  for (uint32_t b = 0u; b < slice_w; ++b) {
    wmask.SetBit(b, Bit4::kOne);
  }
  auto shifted_mask = CrvPureFoldB(ir::CBinaryOp::kShl, Mk(ir::CConstExpr{std::move(wmask)}, loc),
                                   CloneConstraintExpr(*phys_sh), loc);
  auto cleared =
      CrvPureFoldB(ir::CBinaryOp::kBitAnd, CloneConstraintExpr(*cur_val),
                   CrvPureFoldU(ir::CUnaryOp::kBitNot, std::move(shifted_mask), loc), loc);
  auto ins = CrvPureFoldB(ir::CBinaryOp::kShl,
                          CrvPureCastFor(CrvPureCastFor(std::move(rhs), slice_w, false), sw, false),
                          std::move(phys_sh), loc);
  auto res = CrvPureFoldB(ir::CBinaryOp::kBitOr, std::move(cleared), std::move(ins), loc);
  return root_vt.is_signed ? CrvPureCastFor(std::move(res), sw, true) : std::move(res);
}

}  // namespace

CEPtr CrvPureEvalIndexExpr(const lang::Expr& base_ast, CEPtr be, CEPtr ie, const PureVT& vtypes,
                           SourceLoc loc) {
  if (!be || !ie) {
    return nullptr;
  }
  if (auto tb = ResolveTypedBase(base_ast, vtypes); tb.has_value()) {
    const bool es = (tb->field_rt.packed_elem_signed_mask & 1ULL) != 0u;
    auto wrap = [&](CEPtr e, uint32_t w) {
      return (e && es) ? CrvPureCastFor(std::move(e), w, true) : std::move(e);
    };
    if (const auto bi = CrvPureConstI64(ie)) {
      const auto mapped = MapPackedBitIndex(tb->field_rt, *bi);
      return mapped ? wrap(CrvPureFoldSlice(std::move(be), mapped->first, mapped->second, loc),
                           mapped->first - mapped->second + 1u)
                    : nullptr;
    }
    if (auto dyn = BuildDynamicShift(tb->field_rt, std::move(ie), std::nullopt, loc))
      return wrap(CrvPureFoldSlice(
                      CrvPureFoldB(ir::CBinaryOp::kShr, std::move(be), std::move(dyn->first), loc),
                      dyn->second - 1u, 0u, loc),
                  dyn->second);
    return nullptr;
  }
  if (const auto* bix = std::get_if<lang::IndexExpr>(&base_ast.node); bix && bix->base) {
    const lang::Expr* root = bix->base.get();
    uint32_t depth = 1u;
    while (const auto* nix = root ? std::get_if<lang::IndexExpr>(&root->node) : nullptr) {
      root = nix->base.get();
      ++depth;
    }
    if (auto tb = root ? ResolveTypedBase(*root, vtypes) : std::nullopt; tb.has_value()) {
      if (tb->field_rt.packed_dims.size() > 2u || depth > 1u) {
        return nullptr;
      }
      if (tb->field_rt.packed_elem_width > 0u && tb->field_rt.packed_dims.size() == 2u) {
        lang::ResolvedType inner_rt;
        inner_rt.is_packed = true;
        inner_rt.width = tb->field_rt.packed_elem_width;
        inner_rt.msb = tb->field_rt.packed_dims[1].first;
        inner_rt.lsb = tb->field_rt.packed_dims[1].second;
        if (const auto bi = CrvPureConstI64(ie)) {
          const auto mapped = MapPackedBitIndex(inner_rt, *bi);
          return mapped ? CrvPureFoldSlice(std::move(be), mapped->first, mapped->second, loc)
                        : nullptr;
        }
        if (auto dyn = BuildDynamicShift(inner_rt, std::move(ie), std::nullopt, loc)) {
          return CrvPureFoldSlice(
              CrvPureFoldB(ir::CBinaryOp::kShr, std::move(be), std::move(dyn->first), loc),
              dyn->second - 1u, 0u, loc);
        }
        return nullptr;
      }
    }
  }
  const uint32_t bw = std::max<uint32_t>(1u, InferConstraintExprWidth(*be));
  if (const auto bi = CrvPureConstI64(ie)) {
    if (*bi < 0 || *bi >= static_cast<int64_t>(bw)) {
      return Mk(ir::CConstExpr{Logic4::Zero(1u, false)}, loc);
    }
    const auto u = static_cast<uint32_t>(*bi);
    return CrvPureFoldSlice(std::move(be), u, u, loc);
  }
  return CrvPureFoldSlice(CrvPureFoldB(ir::CBinaryOp::kShr, std::move(be), std::move(ie), loc), 0u,
                          0u, loc);
}

/// @brief Overflow-safe static slice over a packed base of `(base_w, emsb, elsb)`, zero-padding
/// any out-of-bounds bits per IEEE 1800-2023 §11.5.1. Returns `nullptr` only if slice width is
/// outside `[1, 4096]`.
ir::ConstraintExprPtr CrvFoldSafeOobSlice(ir::ConstraintExprPtr be, uint32_t base_w, int64_t emsb,
                                          int64_t elsb, lang::SliceKind kind, int64_t lv,
                                          int64_t rv, SourceLoc loc) {
  const bool asc = (emsb < elsb);
  const int64_t d_lo = std::min(emsb, elsb);
  const int64_t d_hi = std::max(emsb, elsb);
  uint32_t sw = 0u;
  int64_t sv_lo = 0;
  int64_t sv_hi = 0;
  if (kind == lang::SliceKind::kConstRange) {
    sv_lo = std::min(lv, rv);
    sv_hi = std::max(lv, rv);
    const uint64_t span = static_cast<uint64_t>(sv_hi) - static_cast<uint64_t>(sv_lo);
    if (span >= kMaxCrvPureWidth) {
      return nullptr;
    }
    sw = static_cast<uint32_t>(span + 1u);
  } else {
    if (rv <= 0 || rv > static_cast<int64_t>(kMaxCrvPureWidth)) {
      return nullptr;
    }
    sw = static_cast<uint32_t>(rv);
    const int64_t wm1 = rv - 1;
    if (kind == lang::SliceKind::kIndexedPlus) {
      if (lv > std::numeric_limits<int64_t>::max() - wm1) {
        return Mk(ir::CConstExpr{Logic4::Zero(sw, false)}, loc);
      }
      sv_lo = lv;
      sv_hi = lv + wm1;
    } else {
      if (lv < std::numeric_limits<int64_t>::min() + wm1) {
        return Mk(ir::CConstExpr{Logic4::Zero(sw, false)}, loc);
      }
      sv_hi = lv;
      sv_lo = lv - wm1;
    }
  }
  // Short-circuit completely out-of-bounds ranges before subtracting `elsb` (prevents overflow).
  if (sv_hi < d_lo || sv_lo > d_hi) {
    return Mk(ir::CConstExpr{Logic4::Zero(sw, false)}, loc);
  }
  const int64_t ov_sv_lo = std::max(d_lo, sv_lo);
  const int64_t ov_sv_hi = std::min(d_hi, sv_hi);
  const int64_t ov_lo = !asc ? (ov_sv_lo - elsb) : (elsb - ov_sv_hi);
  const int64_t ov_hi = !asc ? (ov_sv_hi - elsb) : (elsb - ov_sv_lo);
  if (ov_lo < 0 || ov_hi < ov_lo || ov_hi >= static_cast<int64_t>(base_w)) {
    return Mk(ir::CConstExpr{Logic4::Zero(sw, false)}, loc);
  }
  auto part = CrvPureFoldSlice(std::move(be), static_cast<uint32_t>(ov_hi),
                               static_cast<uint32_t>(ov_lo), loc);
  const uint32_t ov_w = static_cast<uint32_t>(ov_hi - ov_lo + 1);
  if (ov_w == sw) {
    return part;
  }
  part = CrvPureCastFor(std::move(part), sw, false);
  const uint64_t shift_lo = !asc ? (static_cast<uint64_t>(ov_sv_lo) - static_cast<uint64_t>(sv_lo))
                                 : (static_cast<uint64_t>(sv_hi) - static_cast<uint64_t>(ov_sv_hi));
  if (shift_lo > 0u) {
    part = CrvPureFoldB(ir::CBinaryOp::kShl, std::move(part),
                        Mk(ir::CConstExpr{Logic4::FromU64(32u, shift_lo, false)}, loc), loc);
  }
  return part;
}

CEPtr CrvPureEvalSliceExpr(const lang::Expr& base_ast, lang::SliceKind kind, CEPtr be, CEPtr le,
                           CEPtr re, const PureVT& vtypes, SourceLoc loc) {
  if (!be || !le || !re) {
    return nullptr;
  }
  const auto lv = CrvPureConstI64(le);
  const auto rv = CrvPureConstI64(re);
  auto eval_with_rt = [&](const lang::ResolvedType& rt) -> CEPtr {
    if (lv.has_value() && rv.has_value()) {
      const auto mapped = MapPackedSliceBounds(rt, kind, *lv, *rv);
      return mapped ? CrvPureFoldSlice(std::move(be), mapped->first, mapped->second, loc) : nullptr;
    }
    if ((kind == lang::SliceKind::kIndexedPlus || kind == lang::SliceKind::kIndexedMinus) &&
        rv.has_value() && *rv > 0 && *rv <= static_cast<int64_t>(rt.width)) {
      if (auto dyn = BuildDynamicShift(rt, std::move(le),
                                       std::make_pair(kind, static_cast<uint32_t>(*rv)), loc)) {
        return CrvPureFoldSlice(
            CrvPureFoldB(ir::CBinaryOp::kShr, std::move(be), std::move(dyn->first), loc),
            dyn->second - 1u, 0u, loc);
      }
    }
    return nullptr;
  };
  if (auto tb = ResolveTypedBase(base_ast, vtypes); tb.has_value()) {
    return eval_with_rt(tb->field_rt);
  }
  if (const auto* bix = std::get_if<lang::IndexExpr>(&base_ast.node); bix && bix->base) {
    const lang::Expr* root = bix->base.get();
    uint32_t depth = 1u;
    while (const auto* nix = root ? std::get_if<lang::IndexExpr>(&root->node) : nullptr) {
      root = nix->base.get();
      ++depth;
    }
    if (auto tb = root ? ResolveTypedBase(*root, vtypes) : std::nullopt; tb.has_value()) {
      if (tb->field_rt.packed_dims.size() > 2u || depth > 1u) {
        return nullptr;
      }
      if (tb->field_rt.packed_elem_width > 0u && tb->field_rt.packed_dims.size() == 2u) {
        lang::ResolvedType inner_rt;
        inner_rt.is_packed = true;
        inner_rt.width = tb->field_rt.packed_elem_width;
        inner_rt.msb = tb->field_rt.packed_dims[1].first;
        inner_rt.lsb = tb->field_rt.packed_dims[1].second;
        return eval_with_rt(inner_rt);
      }
    }
  }
  const uint32_t bw = std::max<uint32_t>(1u, InferConstraintExprWidth(*be));
  if (lv.has_value() && rv.has_value()) {
    return CrvFoldSafeOobSlice(std::move(be), bw, static_cast<int64_t>(bw) - 1, 0, kind, *lv, *rv,
                               loc);
  }
  if ((kind == lang::SliceKind::kIndexedPlus || kind == lang::SliceKind::kIndexedMinus) &&
      rv.has_value() && *rv > 0 && *rv <= static_cast<int64_t>(kMaxCrvPureWidth)) {
    const auto w = static_cast<uint32_t>(*rv);
    CEPtr sh = (kind == lang::SliceKind::kIndexedPlus)
                   ? std::move(le)
                   : MakeSubI64(std::move(le), static_cast<int64_t>(w - 1u), loc);
    return CrvPureFoldSlice(CrvPureFoldB(ir::CBinaryOp::kShr, std::move(be), std::move(sh), loc),
                            w - 1u, 0u, loc);
  }
  return nullptr;
}

struct PureLhsUpdateResult {
  std::string root_name;
  CEPtr new_val;
};

std::optional<PureLhsUpdateResult> CrvPureApplyMemberLhs(
    const lang::MemberExpr& mem, const PureVT& vtypes,
    const std::function<CEPtr(const std::string&)>& get_cur, std::optional<lang::BinaryOp> comp,
    CEPtr rhs, SourceLoc loc) {
  std::vector<std::string> tail;
  tail.push_back(mem.member);
  const lang::Expr* cur = mem.base.get();
  while (const auto* m = cur ? std::get_if<lang::MemberExpr>(&cur->node) : nullptr) {
    tail.push_back(m->member);
    cur = m->base.get();
  }
  const auto* rid = cur ? std::get_if<lang::IdentExpr>(&cur->node) : nullptr;
  if (!rid || !rid->package_scope.empty() || !rid->scope_chain.empty()) {
    return std::nullopt;
  }
  const auto vit = vtypes.find(rid->name);
  if (vit == vtypes.end() || !vit->second.is_packed || vit->second.is_tagged_union ||
      vit->second.struct_fields.empty() || vit->second.width == 0u ||
      vit->second.width > kMaxCrvPureWidth) {
    return std::nullopt;
  }
  const auto* sfs = &vit->second.struct_fields;
  const lang::ResolvedStructField* leaf = nullptr;
  uint32_t acc_lsb = 0u;
  for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
    leaf = nullptr;
    for (const auto& sf : *sfs) {
      if (sf.name == *it) {
        leaf = &sf;
        acc_lsb += sf.lsb_offset;
        sfs = &sf.sub_fields;
        break;
      }
    }
    if (leaf == nullptr) {
      return std::nullopt;
    }
  }
  if (leaf == nullptr || leaf->width == 0u || acc_lsb + leaf->width > vit->second.width) {
    return std::nullopt;
  }
  CEPtr cur_val = get_cur(rid->name);
  if (!cur_val) {
    return std::nullopt;
  }
  if (comp.has_value() && leaf->is_signed) {
    auto cur_f = CrvPureCastFor(
        CrvPureFoldSlice(CloneConstraintExpr(*cur_val), acc_lsb + leaf->width - 1u, acc_lsb, loc),
        leaf->width, true);
    rhs = CrvPureFoldB(MapConstraintBinaryOp(*comp), std::move(cur_f), std::move(rhs), loc);
    comp = std::nullopt;
  }
  auto upd = UpdatePhysBitSlice(vit->second, acc_lsb + leaf->width - 1u, acc_lsb, cur_val, comp,
                                std::move(rhs), loc);
  if (!upd) {
    return std::nullopt;
  }
  return PureLhsUpdateResult{.root_name = rid->name, .new_val = std::move(upd)};
}

std::optional<PureLhsUpdateResult> CrvPureApplyIndexLhs(
    const lang::IndexExpr& ix, const PureVT& vtypes,
    const std::function<CEPtr(const lang::Expr&)>& eval_e,
    const std::function<CEPtr(const std::string&)>& get_cur, std::optional<lang::BinaryOp> comp,
    CEPtr rhs, SourceLoc loc) {
  if (!ix.base || !ix.index || !rhs) {
    return std::nullopt;
  }
  std::optional<ResolvedPureTargetBase> tb = ResolveTypedBase(*ix.base, vtypes);
  if (!tb.has_value()) {
    if (const auto* bix = std::get_if<lang::IndexExpr>(&ix.base->node);
        bix && bix->base && bix->index) {
      auto outer = ResolveTypedBase(*bix->base, vtypes);
      if (outer.has_value() && outer->field_rt.packed_elem_width > 0u &&
          outer->field_rt.packed_dims.size() == 2u) {
        const auto oi = CrvPureConstI64(eval_e(*bix->index));
        const auto mapped_outer = oi ? MapPackedBitIndex(outer->field_rt, *oi) : std::nullopt;
        if (mapped_outer.has_value()) {
          lang::ResolvedType inner_rt;
          inner_rt.is_packed = true;
          inner_rt.width = outer->field_rt.packed_elem_width;
          inner_rt.msb = outer->field_rt.packed_dims[1].first;
          inner_rt.lsb = outer->field_rt.packed_dims[1].second;
          outer->acc_lsb += mapped_outer->second;
          outer->field_rt = std::move(inner_rt);
          tb = std::move(outer);
        }
      }
    }
  }
  if (!tb.has_value()) {
    return std::nullopt;
  }
  CEPtr cur_val = get_cur(tb->root_name);
  CEPtr ie = eval_e(*ix.index);
  if (!cur_val || !ie) {
    return std::nullopt;
  }
  if (const auto bi = CrvPureConstI64(ie)) {
    const auto mapped = MapPackedBitIndex(tb->field_rt, *bi);
    if (!mapped.has_value()) {
      return std::nullopt;
    }
    auto upd = UpdatePhysBitSlice(tb->root_vt, mapped->first + tb->acc_lsb,
                                  mapped->second + tb->acc_lsb, cur_val, comp, std::move(rhs), loc);
    if (!upd) {
      return std::nullopt;
    }
    return PureLhsUpdateResult{.root_name = std::move(tb->root_name), .new_val = std::move(upd)};
  }
  auto dyn = BuildDynamicShift(tb->field_rt, std::move(ie), std::nullopt, loc);
  if (!dyn.has_value()) {
    return std::nullopt;
  }
  CEPtr phys_sh =
      (tb->acc_lsb == 0u)
          ? std::move(dyn->first)
          : CrvPureFoldB(ir::CBinaryOp::kAdd, std::move(dyn->first),
                         Mk(ir::CConstExpr{Logic4::FromU64(32u, tb->acc_lsb, false)}, loc), loc);
  auto upd = UpdateDynamicBitSlice(tb->root_vt, std::move(phys_sh), dyn->second, cur_val, comp,
                                   std::move(rhs), loc);
  if (!upd) {
    return std::nullopt;
  }
  return PureLhsUpdateResult{.root_name = std::move(tb->root_name), .new_val = std::move(upd)};
}

std::optional<PureLhsUpdateResult> CrvPureApplySliceLhs(
    const lang::SliceExpr& sl, const PureVT& vtypes,
    const std::function<CEPtr(const lang::Expr&)>& eval_e,
    const std::function<CEPtr(const std::string&)>& get_cur, std::optional<lang::BinaryOp> comp,
    CEPtr rhs, SourceLoc loc) {
  if (!sl.base || !sl.lhs || !sl.rhs || !rhs) {
    return std::nullopt;
  }
  auto tb = ResolveTypedBase(*sl.base, vtypes);
  if (!tb.has_value()) {
    return std::nullopt;
  }
  CEPtr cur_val = get_cur(tb->root_name);
  CEPtr le = eval_e(*sl.lhs);
  CEPtr re = eval_e(*sl.rhs);
  if (!cur_val || !le || !re) {
    return std::nullopt;
  }
  const auto lv = CrvPureConstI64(le);
  const auto rv = CrvPureConstI64(re);
  if (lv.has_value() && rv.has_value()) {
    const auto mapped = MapPackedSliceBounds(tb->field_rt, sl.kind, *lv, *rv);
    if (!mapped.has_value()) {
      return std::nullopt;
    }
    auto upd = UpdatePhysBitSlice(tb->root_vt, mapped->first + tb->acc_lsb,
                                  mapped->second + tb->acc_lsb, cur_val, comp, std::move(rhs), loc);
    if (!upd) {
      return std::nullopt;
    }
    return PureLhsUpdateResult{.root_name = std::move(tb->root_name), .new_val = std::move(upd)};
  }
  if ((sl.kind == lang::SliceKind::kIndexedPlus || sl.kind == lang::SliceKind::kIndexedMinus) &&
      rv.has_value() && *rv > 0 && *rv <= static_cast<int64_t>(tb->field_rt.width)) {
    auto dyn = BuildDynamicShift(tb->field_rt, std::move(le),
                                 std::make_pair(sl.kind, static_cast<uint32_t>(*rv)), loc);
    if (!dyn.has_value()) {
      return std::nullopt;
    }
    CEPtr phys_sh =
        (tb->acc_lsb == 0u)
            ? std::move(dyn->first)
            : CrvPureFoldB(ir::CBinaryOp::kAdd, std::move(dyn->first),
                           Mk(ir::CConstExpr{Logic4::FromU64(32u, tb->acc_lsb, false)}, loc), loc);
    auto upd = UpdateDynamicBitSlice(tb->root_vt, std::move(phys_sh), dyn->second, cur_val, comp,
                                     std::move(rhs), loc);
    if (!upd) {
      return std::nullopt;
    }
    return PureLhsUpdateResult{.root_name = std::move(tb->root_name), .new_val = std::move(upd)};
  }
  return std::nullopt;
}

struct CrvPureRet {
  CEPtr val, guard;
  bool definite = false;
};

void CrvPureMergeBranch(const CEPtr& c, const std::unordered_map<std::string, CEPtr>& base,
                        std::unordered_map<std::string, CEPtr>& te,
                        std::unordered_map<std::string, CEPtr>& ee,
                        std::unordered_map<std::string, CEPtr>& dst, CrvPureRet& tr, CrvPureRet& er,
                        CrvPureRet& out_r, const std::string& fn, uint32_t rw, bool rsgn,
                        SourceLoc loc) {
  auto cl = [](const CEPtr& p) { return p ? CloneConstraintExpr(*p) : nullptr; };
  for (const auto& [k, _] : base) {
    if (te[k] != ee[k]) {
      dst[k] = CrvPureFoldT(cl(c), cl(te[k]), cl(ee[k]), loc);
    }
  }
  if (!base.contains(fn) && (te.contains(fn) || ee.contains(fn))) {
    auto z = Mk(ir::CConstExpr{Logic4::Zero(rw, rsgn)}, loc);
    dst[fn] = CrvPureFoldT(cl(c), te.contains(fn) ? te[fn] : z, ee.contains(fn) ? ee[fn] : z, loc);
  }
  out_r.definite = tr.definite && er.definite;
  out_r.val = (tr.val && er.val) ? CrvPureFoldT(cl(c), std::move(tr.val), std::move(er.val), loc)
                                 : (tr.val ? std::move(tr.val) : std::move(er.val));
  if (!out_r.definite && (tr.definite || tr.guard || er.definite || er.guard)) {
    auto tg = tr.definite ? cl(c)
                          : (tr.guard ? CrvPureFoldB(ir::CBinaryOp::kLogAnd, cl(c), tr.guard, loc)
                                      : nullptr);
    auto nc = CrvPureFoldU(ir::CUnaryOp::kLogNot, cl(c), loc);
    auto eg = er.definite
                  ? std::move(nc)
                  : (er.guard ? CrvPureFoldB(ir::CBinaryOp::kLogAnd, std::move(nc), er.guard, loc)
                              : nullptr);
    out_r.guard = (tg && eg)
                      ? CrvPureFoldB(ir::CBinaryOp::kLogOr, std::move(tg), std::move(eg), loc)
                      : (tg ? std::move(tg) : std::move(eg));
  }
}

void CrvPureCombineRet(CrvPureRet& out, CrvPureRet& in, SourceLoc loc) {
  if (in.val) {
    out.val = out.guard
                  ? CrvPureFoldT(CloneConstraintExpr(*out.guard), out.val, std::move(in.val), loc)
                  : std::move(in.val);
  }
  if (in.definite) {
    out.guard = nullptr;
    out.definite = true;
  } else if (in.guard) {
    out.guard = out.guard ? CrvPureFoldB(ir::CBinaryOp::kLogOr, std::move(out.guard),
                                         std::move(in.guard), loc)
                          : std::move(in.guard);
  }
}

}  // namespace svpp::frontend::detail
