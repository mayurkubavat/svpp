/**
 * @file lower_crv_helpers.cpp
 * @brief Multi-dimensional CRV array indexing/sizing and packed-struct field update helpers.
 */
#include <algorithm>
#include <bit>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
ir::ConstraintExprPtr CloneConstraintExpr(const ir::ConstraintExpr& ce);
ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldT(ir::ConstraintExprPtr c, ir::ConstraintExprPtr t,
                                   ir::ConstraintExprPtr e, SourceLoc loc);
std::optional<int64_t> CrvPureConstI64(const ir::ConstraintExprPtr& e) noexcept;
ir::ConstraintExprPtr CrvPureFoldSlice(ir::ConstraintExprPtr base, uint32_t msb, uint32_t lsb,
                                       SourceLoc loc);
ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn);

namespace {

ir::ConstraintExprPtr MkNode(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}

}  // namespace

uint32_t ComputeFlattenedFixedArraySize(const ir::ClassFieldMeta& fm) noexcept {
  uint32_t flat_fixed_sz = fm.fixed_array_size;
  if (fm.unpacked_dims.size() >= 2u && !fm.is_dynamic_array) {
    uint64_t prod = 1u;
    bool all_fixed = true;
    for (const auto& ud : fm.unpacked_dims) {
      all_fixed &= (ud.kind == ir::HvlKind::kDynArray && ud.fixed_size > 0u);
      prod = all_fixed ? std::min<uint64_t>(prod * ud.fixed_size, 65536u) : 0u;
    }
    if (all_fixed && prod > 0u) {
      flat_fixed_sz = static_cast<uint32_t>(prod);
    }
  }
  return flat_fixed_sz;
}

ir::ConstraintExprPtr BuildFlattenedMultiDimIndexExpr(
    std::span<const ir::ClassFieldDim> udims, std::vector<ir::ConstraintExprPtr> lowered_idxs,
    SourceLoc loc) {
  ir::ConstraintExprPtr flat;
  for (size_t d = 0u; d < lowered_idxs.size() && d < udims.size(); ++d) {
    ir::ConstraintExprPtr ie = std::move(lowered_idxs[d]);
    const auto& ud = udims[d];
    if (ud.fixed_descending) {
      auto hi = MkNode(ir::CConstExpr{Logic4::FromU64(
                           32u, static_cast<uint64_t>(ud.fixed_lo + ud.fixed_size - 1), true)},
                       loc);
      ie = MkNode(ir::CBinaryExpr{ir::CBinaryOp::kSub, std::move(hi), std::move(ie)}, loc);
    } else if (ud.fixed_lo != 0) {
      auto lo = MkNode(
          ir::CConstExpr{Logic4::FromU64(32u, static_cast<uint64_t>(ud.fixed_lo), true)}, loc);
      ie = MkNode(ir::CBinaryExpr{ir::CBinaryOp::kSub, std::move(ie), std::move(lo)}, loc);
    }
    if (!flat) {
      flat = std::move(ie);
    } else {
      auto sz = MkNode(ir::CConstExpr{Logic4::FromU64(32u, ud.fixed_size, true)}, loc);
      flat = MkNode(
          ir::CBinaryExpr{
              ir::CBinaryOp::kAdd,
              MkNode(ir::CBinaryExpr{ir::CBinaryOp::kMul, std::move(flat), std::move(sz)}, loc),
              std::move(ie)},
          loc);
    }
  }
  return flat;
}

ir::ConstraintExprPtr CrvPureUpdateStructMember(const lang::ResolvedType& st,
                                                std::string_view member,
                                                const ir::ConstraintExprPtr& cur_val,
                                                std::optional<lang::BinaryOp> comp,
                                                ir::ConstraintExprPtr rhs, SourceLoc loc) {
  if (!cur_val || !rhs || !st.is_packed || st.is_tagged_union || st.width == 0u ||
      st.width > 128u) {
    return nullptr;
  }
  for (const auto& sf : st.struct_fields) {
    if (sf.name != member || sf.width == 0u || sf.lsb_offset + sf.width > st.width) {
      continue;
    }
    const uint32_t sw = st.width;
    if (comp.has_value()) {
      auto cur_f = CrvPureFoldSlice(CloneConstraintExpr(*cur_val), sf.lsb_offset + sf.width - 1u,
                                    sf.lsb_offset, loc);
      if (sf.is_signed) {
        cur_f = CrvPureCastFor(std::move(cur_f), sf.width, true);
      }
      rhs = CrvPureFoldB(MapConstraintBinaryOp(*comp), std::move(cur_f), std::move(rhs), loc);
    }
    Logic4 keep = Logic4::Zero(sw, false);
    for (uint32_t b = 0u; b < sw; ++b) {
      const bool in_field = (b >= sf.lsb_offset && b < sf.lsb_offset + sf.width);
      keep.SetBit(b, in_field ? Bit4::kZero : Bit4::kOne);
    }
    auto ins = CrvPureCastFor(CrvPureCastFor(std::move(rhs), sf.width, false), sw, false);
    if (sf.lsb_offset > 0u) {
      ins = CrvPureFoldB(ir::CBinaryOp::kShl, std::move(ins),
                         MkNode(ir::CConstExpr{Logic4::FromU64(32u, sf.lsb_offset, false)}, loc),
                         loc);
    }
    auto cleared = CrvPureFoldB(ir::CBinaryOp::kBitAnd, CloneConstraintExpr(*cur_val),
                                MkNode(ir::CConstExpr{std::move(keep)}, loc), loc);
    return CrvPureFoldB(ir::CBinaryOp::kBitOr, std::move(cleared), std::move(ins), loc);
  }
  return nullptr;
}

std::pair<const lang::Expr*, std::vector<const lang::Expr*>> UnwindIndexExprChain(
    const lang::Expr& expr) {
  std::vector<const lang::Expr*> idxs;
  const lang::Expr* cur = &expr;
  while (const auto* nix = std::get_if<lang::IndexExpr>(&cur->node)) {
    if (!nix->base || !nix->index) {
      break;
    }
    idxs.push_back(nix->index.get());
    cur = nix->base.get();
  }
  std::ranges::reverse(idxs);
  return {cur, std::move(idxs)};
}

bool IsAllFixedMultiDim(std::span<const ir::ClassFieldDim> udims) noexcept {
  return udims.size() >= 2u && std::ranges::all_of(udims, [](const auto& d) {
           return d.kind == ir::HvlKind::kDynArray && d.fixed_size > 0u;
         });
}

bool IsAllFixedDims(std::span<const ir::ClassFieldDim> udims) noexcept {
  return !udims.empty() && std::ranges::all_of(udims, [](const auto& d) {
    return d.kind == ir::HvlKind::kDynArray && d.fixed_size > 0u;
  });
}

const ir::ClassFieldMeta* ResolveForeachTargetField(
    std::string_view dotted_name, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes) noexcept {
  const ir::SimClassDef* cur = root_cls;
  size_t pos = 0u;
  while (cur != nullptr && pos < dotted_name.size()) {
    const size_t dot = dotted_name.find('.', pos);
    const std::string seg(dotted_name.substr(pos, dot == std::string_view::npos ? dot : dot - pos));
    const auto fit = cur->field_index.find(seg);
    if (fit == cur->field_index.end() || fit->second >= cur->fields.size()) {
      return nullptr;
    }
    const ir::ClassFieldMeta& fm = cur->fields[fit->second];
    if (dot == std::string_view::npos) {
      return &fm;
    }
    if (!fm.class_id.IsValid() || fm.class_id.Index() >= classes.size()) {
      return nullptr;
    }
    cur = &classes[fm.class_id.Index()];
    pos = dot + 1u;
  }
  return nullptr;
}

ir::ConstraintExprPtr CrvPureBuildCastNode(uint32_t tw, std::optional<bool> ts,
                                           ir::ConstraintExprPtr op, SourceLoc loc) {
  if (!op) {
    return nullptr;
  }
  if (const auto* ce = std::get_if<ir::CConstExpr>(&op->node); ce && ce->value.IsKnown()) {
    const uint32_t rw = tw ? tw : ce->value.Width();
    return MkNode(ir::CConstExpr{ce->value.Resize(rw, ce->value.IsSigned())
                                     .Resize(rw, ts.value_or(ce->value.IsSigned()))},
                  loc);
  }
  return MkNode(ir::CCastExpr{tw, ts, std::move(op)}, loc);
}

std::optional<std::pair<uint32_t, bool>> CrvPureBuiltinCastSpec(std::string_view tname) noexcept {
  if (tname == "byte")
    return std::make_pair(8u, true);
  if (tname == "shortint")
    return std::make_pair(16u, true);
  if (tname == "int")
    return std::make_pair(32u, true);
  if (tname == "longint")
    return std::make_pair(64u, true);
  return std::nullopt;
}

std::pair<uint32_t, uint32_t> ResolveCrvSliceBounds(lang::SliceKind kind, uint32_t lhs_v,
                                                    uint32_t rhs_v) noexcept {
  uint32_t msb = lhs_v;
  uint32_t lsb = rhs_v;
  if (kind == lang::SliceKind::kIndexedPlus) {
    lsb = lhs_v;
    msb = lhs_v + (rhs_v > 0u ? rhs_v - 1u : 0u);
  } else if (kind == lang::SliceKind::kIndexedMinus) {
    msb = lhs_v;
    lsb = (lhs_v + 1u >= rhs_v) ? (lhs_v + 1u - rhs_v) : 0u;
  } else if (msb < lsb) {
    std::swap(msb, lsb);
  }
  return {msb, lsb};
}

ir::ConstraintExprPtr CrvPureEvalSysFunc(std::string_view fn, ir::ConstraintExprPtr arg,
                                         SourceLoc loc) {
  static constexpr std::pair<std::string_view, ir::CSysFunc> kSys[] = {
      {"$onehot", ir::CSysFunc::kOneHot},       {"$onehot0", ir::CSysFunc::kOneHot0},
      {"$countones", ir::CSysFunc::kCountOnes}, {"$clog2", ir::CSysFunc::kClog2},
      {"$signed", ir::CSysFunc::kSigned},       {"$unsigned", ir::CSysFunc::kUnsigned},
  };
  for (const auto& [name, k] : kSys) {
    if (fn != name) {
      continue;
    }
    if (k == ir::CSysFunc::kClog2) {
      if (const auto* ce = std::get_if<ir::CConstExpr>(&arg->node);
          ce && ce->value.IsKnown() && ce->value.Width() <= 64u) {
        if (const auto u = ce->value.ToU64()) {
          const uint32_t lg = (*u <= 1u) ? 0u : static_cast<uint32_t>(std::bit_width(*u - 1u));
          return MkNode(ir::CConstExpr{Logic4::FromU64(32u, lg, true)}, loc);
        }
      }
    }
    return MkNode(ir::CSysFuncExpr{k, std::move(arg)}, loc);
  }
  return nullptr;
}

ir::ConstraintExprPtr CrvPureBuildConstArrayMux(std::span<const Logic4> celems,
                                                const ir::ConstraintExprPtr& ie, SourceLoc loc) {
  if (celems.empty() || !ie)
    return nullptr;
  auto mk_zero = [&]() {
    return MkNode(ir::CConstExpr{Logic4::Zero(celems[0].Width(), celems[0].IsSigned())}, loc);
  };
  if (const auto bi = CrvPureConstI64(ie))
    return (*bi >= 0 && static_cast<size_t>(*bi) < celems.size())
               ? MkNode(ir::CConstExpr{celems[static_cast<size_t>(*bi)]}, loc)
               : mk_zero();
  if (celems.size() > 256u)
    return nullptr;
  auto build = [&](auto&& self, size_t lo, size_t hi) -> ir::ConstraintExprPtr {
    if (lo + 1u >= hi)
      return MkNode(ir::CConstExpr{celems[lo]}, loc);
    const size_t mid = lo + (hi - lo) / 2u;
    auto cond = CrvPureFoldB(ir::CBinaryOp::kLt, CloneConstraintExpr(*ie),
                             MkNode(ir::CConstExpr{Logic4::FromU64(32u, mid, true)}, loc), loc);
    return CrvPureFoldT(std::move(cond), self(self, lo, mid), self(self, mid, hi), loc);
  };
  auto ge0 = CrvPureFoldB(ir::CBinaryOp::kGe, CloneConstraintExpr(*ie),
                          MkNode(ir::CConstExpr{Logic4::Zero(32u, true)}, loc), loc);
  auto ltn =
      CrvPureFoldB(ir::CBinaryOp::kLt, CloneConstraintExpr(*ie),
                   MkNode(ir::CConstExpr{Logic4::FromU64(32u, celems.size(), true)}, loc), loc);
  return CrvPureFoldT(CrvPureFoldB(ir::CBinaryOp::kLogAnd, std::move(ge0), std::move(ltn), loc),
                      build(build, 0u, celems.size()), mk_zero(), loc);
}

}  // namespace svpp::frontend::detail
