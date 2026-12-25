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
Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr);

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

std::optional<std::pair<uint32_t, uint32_t>> CrvPureCheckedBitIndex(
    std::optional<int64_t> bi) noexcept {
  if (!bi.has_value() || *bi < 0 || *bi > 128) {
    return std::nullopt;
  }
  const auto u = static_cast<uint32_t>(*bi);
  return std::make_pair(u, u);
}

std::optional<std::pair<uint32_t, uint32_t>> CrvPureCheckedSliceBounds(
    lang::SliceKind kind, std::optional<int64_t> lv, std::optional<int64_t> rv) noexcept {
  if (!lv.has_value() || !rv.has_value() || *lv < 0 || *lv > 128 || *rv < 0 || *rv > 128) {
    return std::nullopt;
  }
  if (kind == lang::SliceKind::kIndexedPlus) {
    if (*rv <= 0 || (*lv + *rv - 1) > 128) {
      return std::nullopt;
    }
  } else if (kind == lang::SliceKind::kIndexedMinus) {
    if (*rv <= 0 || (*lv + 1) < *rv) {
      return std::nullopt;
    }
  } else if (*lv < *rv) {
    return std::nullopt;
  }
  return ResolveCrvSliceBounds(kind, static_cast<uint32_t>(*lv), static_cast<uint32_t>(*rv));
}

std::optional<uint32_t> CrvPureValidateConcatLhs(
    const lang::ConcatExpr& cat,
    const std::unordered_map<std::string, lang::ResolvedType>& vtypes) noexcept {
  if (cat.elements.empty()) {
    return std::nullopt;
  }
  uint32_t total_w = 0u;
  for (const lang::ExprPtr& el : cat.elements) {
    const auto* eid = el ? std::get_if<lang::IdentExpr>(&el->node) : nullptr;
    if (!eid || !eid->package_scope.empty() || !eid->scope_chain.empty()) {
      return std::nullopt;
    }
    const auto vit = vtypes.find(eid->name);
    if (vit == vtypes.end() || !vit->second.is_packed || vit->second.width == 0u ||
        vit->second.width > 128u || total_w > 128u - vit->second.width) {
      return std::nullopt;
    }
    total_w += vit->second.width;
  }
  return total_w;
}

ir::ConstraintExprPtr CrvPureUpdateBitSlice(const lang::ResolvedType& vt, uint32_t msb,
                                            uint32_t lsb, const ir::ConstraintExprPtr& cur_val,
                                            std::optional<lang::BinaryOp> comp,
                                            ir::ConstraintExprPtr rhs, SourceLoc loc) {
  if (!cur_val || !rhs || !vt.is_packed || vt.width == 0u || vt.width > 128u || vt.lsb != 0 ||
      vt.msb < vt.lsb || vt.packed_elem_width != 0u || vt.packed_dims.size() > 1u) {
    return nullptr;
  }
  if (msb < lsb || msb >= vt.width) {
    return nullptr;
  }
  const uint32_t sw = vt.width;
  const uint32_t fw = msb - lsb + 1u;
  if (comp.has_value()) {
    auto cur_f = CrvPureFoldSlice(CloneConstraintExpr(*cur_val), msb, lsb, loc);
    rhs = CrvPureFoldB(MapConstraintBinaryOp(*comp), std::move(cur_f), std::move(rhs), loc);
  }
  Logic4 keep = Logic4::Zero(sw, false);
  for (uint32_t b = 0u; b < sw; ++b) {
    const bool in_slice = (b >= lsb && b <= msb);
    keep.SetBit(b, in_slice ? Bit4::kZero : Bit4::kOne);
  }
  auto ins = CrvPureCastFor(CrvPureCastFor(std::move(rhs), fw, false), sw, false);
  if (lsb > 0u) {
    ins = CrvPureFoldB(ir::CBinaryOp::kShl, std::move(ins),
                       MkNode(ir::CConstExpr{Logic4::FromU64(32u, lsb, false)}, loc), loc);
  }
  auto cleared = CrvPureFoldB(ir::CBinaryOp::kBitAnd, CloneConstraintExpr(*cur_val),
                              MkNode(ir::CConstExpr{std::move(keep)}, loc), loc);
  auto res = CrvPureFoldB(ir::CBinaryOp::kBitOr, std::move(cleared), std::move(ins), loc);
  return vt.is_signed ? CrvPureCastFor(std::move(res), sw, true) : std::move(res);
}

std::optional<uint32_t> Lowerer::ResolvePureConstraintCallee(const lang::Expr& ce,
                                                             std::optional<size_t> cs,
                                                             const std::string& cp,
                                                             const LocalFrameBuilder* cfb,
                                                             const ir::SimClassDef* ccls) const {
  const lang::Expr* eff_ce = &ce;
  std::optional<lang::Expr> local_stripped;
  std::string eff_cp = cp;
  const ir::SimClassDef* eff_cls = ccls;
  if (const auto* cid = std::get_if<lang::IdentExpr>(&ce.node)) {
    if (!cid->name.empty() && cid->name[0] == '$') {
      return std::nullopt;
    }
    if (cid->package_scope == "local") {
      auto cloned = CloneWithoutLocalPrefix(ce);
      if (!cloned.has_value()) {
        return std::nullopt;
      }
      local_stripped = std::move(*cloned);
      eff_ce = &(*local_stripped);
      eff_cp = current_pkg_ctx_;
      eff_cls = (current_class_.IsValid() && current_class_.Index() < design_.classes.size())
                    ? &design_.classes[current_class_.Index()]
                    : nullptr;
    }
  }
  if (const auto* cid = std::get_if<lang::IdentExpr>(&eff_ce->node)) {
    if (!cid->scope_chain.empty() || !cid->package_scope.empty()) {
      if (auto s = TryResolveScopedClassMethod(*cid, cs)) {
        return *s;
      }
    } else {
      if (eff_cls != nullptr) {
        if (const auto it = eff_cls->static_methods.find(cid->name);
            it != eff_cls->static_methods.end()) {
          return it->second;
        }
        if (const auto it = eff_cls->vtable.find(cid->name); it != eff_cls->vtable.end()) {
          return it->second;
        }
      }
      if (current_class_.IsValid() && current_class_.Index() < design_.classes.size() &&
          (eff_cls == nullptr || eff_cls->id != current_class_)) {
        const auto& cur = design_.classes[current_class_.Index()];
        if (const auto it = cur.static_methods.find(cid->name); it != cur.static_methods.end()) {
          return it->second;
        }
        if (const auto it = cur.vtable.find(cid->name); it != cur.vtable.end()) {
          return it->second;
        }
      }
      if (auto s = TryResolveLocalImportSubprogram(cid->name, cfb)) {
        return *s;
      }
    }
  }
  if (auto r = ResolveCallee(*eff_ce, cs, eff_cp); r.has_value()) {
    return *r;
  }
  if (eff_cls != nullptr && eff_cls->id.IsValid() &&
      eff_cls->id.Index() < class_pkg_by_id_.size()) {
    const std::string& cls_pkg = class_pkg_by_id_[eff_cls->id.Index()];
    if (!cls_pkg.empty() && cls_pkg != eff_cp) {
      if (auto r = ResolveCallee(*eff_ce, cs, cls_pkg); r.has_value()) {
        return *r;
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
