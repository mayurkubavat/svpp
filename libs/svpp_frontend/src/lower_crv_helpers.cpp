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

struct ResolvedCrvFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};

const lang::Expr*& ActiveRandReceiverSlot() noexcept;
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
        vit->second.width > 4096u || total_w > 4096u - vit->second.width) {
      return std::nullopt;
    }
    total_w += vit->second.width;
  }
  return total_w;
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
  if (!cs.has_value() && eff_cls != nullptr && eff_cls->id.IsValid() &&
      eff_cls->id.Index() < class_owner_inst_by_id_.size()) {
    if (const lang::ElaboratedInstance* owner_inst = class_owner_inst_by_id_[eff_cls->id.Index()];
        owner_inst != nullptr) {
      for (size_t si = 0u; si < scopes_.size(); ++si) {
        if (scopes_[si].elab == owner_inst) {
          if (auto r = ResolveCallee(*eff_ce, si, eff_cp); r.has_value()) {
            return *r;
          }
          break;
        }
      }
    }
  }
  return std::nullopt;
}

namespace {

bool IsCrvArrayFieldMeta(const ir::ClassFieldMeta& fm) noexcept {
  return fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray;
}

bool MatchesRandReceiverImpl(const lang::Expr& a, const lang::Expr* b, uint32_t depth) noexcept {
  if (b == nullptr || depth > 16u) {
    return false;
  }
  if (const auto* aid = std::get_if<lang::IdentExpr>(&a.node)) {
    const auto* bid = std::get_if<lang::IdentExpr>(&b->node);
    if (bid == nullptr || aid->package_scope == "local" || bid->package_scope == "local") {
      return false;
    }
    if (aid->name != bid->name || aid->package_scope != bid->package_scope ||
        aid->scope_chain.size() != bid->scope_chain.size()) {
      return false;
    }
    for (size_t i = 0u; i < aid->scope_chain.size(); ++i) {
      if (aid->scope_chain[i].name != bid->scope_chain[i].name) {
        return false;
      }
    }
    return true;
  }
  if (std::holds_alternative<lang::ThisExpr>(a.node)) {
    return std::holds_alternative<lang::ThisExpr>(b->node);
  }
  if (const auto* alit = std::get_if<lang::IntLiteralExpr>(&a.node)) {
    const auto* blit = std::get_if<lang::IntLiteralExpr>(&b->node);
    return blit != nullptr && alit->raw == blit->raw;
  }
  if (const auto* am = std::get_if<lang::MemberExpr>(&a.node)) {
    const auto* bm = std::get_if<lang::MemberExpr>(&b->node);
    return bm != nullptr && am->member == bm->member && am->base != nullptr &&
           MatchesRandReceiverImpl(*am->base, bm->base.get(), depth + 1u);
  }
  if (const auto* aix = std::get_if<lang::IndexExpr>(&a.node)) {
    const auto* bix = std::get_if<lang::IndexExpr>(&b->node);
    return bix != nullptr && aix->base != nullptr && aix->index != nullptr &&
           MatchesRandReceiverImpl(*aix->base, bix->base.get(), depth + 1u) &&
           MatchesRandReceiverImpl(*aix->index, bix->index.get(), depth + 1u);
  }
  return false;
}

bool ExprFirstTargetSegShadowsField(const lang::Expr& e, const ir::SimClassDef& root_cls) noexcept {
  const lang::Expr* cur = &e;
  const lang::MemberExpr* above_this = nullptr;
  for (uint32_t d = 0u; d < 32u && cur != nullptr; ++d) {
    if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node)) {
      above_this = m;
      cur = m->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node)) {
      above_this = nullptr;
      cur = ix->base.get();
    } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node)) {
      if (id->package_scope == "local") {
        return true;
      }
      return id->package_scope.empty() && id->scope_chain.empty() &&
             root_cls.field_index.contains(id->name);
    } else if (std::holds_alternative<lang::ThisExpr>(cur->node)) {
      return above_this != nullptr && root_cls.field_index.contains(above_this->member);
    } else {
      return false;
    }
  }
  return false;
}

std::optional<std::string> FormatDottedReceiverExpr(const lang::Expr* e, uint32_t depth = 0u) {
  if (e == nullptr || depth > 16u) {
    return std::nullopt;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e->node)) {
    if (id->package_scope.empty() && id->scope_chain.empty()) {
      return id->name;
    }
    return std::nullopt;
  }
  if (std::holds_alternative<lang::ThisExpr>(e->node)) {
    return std::string("this");
  }
  if (const auto* m = std::get_if<lang::MemberExpr>(&e->node)) {
    if (auto base = FormatDottedReceiverExpr(m->base.get(), depth + 1u)) {
      return *base + "." + m->member;
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<ResolvedCrvFieldChain> WalkClassFieldSegs(
    const ir::SimClassDef* cls, const std::vector<std::string>& segs,
    const std::vector<ir::SimClassDef>& classes) {
  if (cls == nullptr || segs.empty()) {
    return std::nullopt;
  }
  std::string dotted;
  for (size_t i = 0; i < segs.size(); ++i) {
    const auto fit = cls->field_index.find(segs[i]);
    if (fit == cls->field_index.end()) {
      return std::nullopt;
    }
    const ir::ClassFieldMeta& fm = cls->fields[fit->second];
    if (!dotted.empty()) {
      dotted.push_back('.');
    }
    dotted.append(fm.name);
    if (i + 1u < segs.size()) {
      if (fm.hvl_kind != ir::HvlKind::kClassObject || !fm.class_id.IsValid() ||
          fm.class_id.Index() >= classes.size()) {
        return std::nullopt;
      }
      cls = &classes[fm.class_id.Index()];
    } else {
      return ResolvedCrvFieldChain{.dotted_name = std::move(dotted), .leaf = &fm};
    }
  }
  return std::nullopt;
}

bool MatchesRandReceiver(const lang::Expr& e, const lang::Expr* recv,
                         const ir::SimClassDef* root_cls) noexcept {
  if (recv == nullptr || root_cls == nullptr) {
    return false;
  }
  if (ExprFirstTargetSegShadowsField(e, *root_cls)) {
    return false;
  }
  return MatchesRandReceiverImpl(e, recv, 0u);
}

std::string StripActiveRandReceiverPrefix(std::string_view arr_name,
                                          const ir::SimClassDef* root_cls) {
  const lang::Expr* recv = ActiveRandReceiverSlot();
  if (recv != nullptr && root_cls != nullptr && !ExprFirstTargetSegShadowsField(*recv, *root_cls)) {
    if (auto pfx = FormatDottedReceiverExpr(recv); pfx.has_value() && !pfx->empty()) {
      const std::string dot_pfx = *pfx + ".";
      if (arr_name.starts_with(dot_pfx)) {
        return std::string(arr_name.substr(dot_pfx.size()));
      }
    }
  }
  return std::string(arr_name);
}

std::optional<ResolvedCrvFieldChain> ResolveCrvFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes) {
  if (root_cls == nullptr) {
    return std::nullopt;
  }
  const lang::Expr* recv = ActiveRandReceiverSlot();
  std::vector<std::string> segs;
  const lang::Expr* cur = &expr;
  bool rooted = false;
  for (size_t d = 0; d < 32u && cur != nullptr; ++d) {
    if (!segs.empty() && MatchesRandReceiver(*cur, recv, root_cls)) {
      rooted = true;
      break;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      segs.push_back(mem->member);
      cur = mem->base.get();
    } else if (std::holds_alternative<lang::ThisExpr>(cur->node)) {
      rooted = true;
      break;
    } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
               id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      segs.push_back(id->name);
      rooted = true;
      break;
    } else {
      return std::nullopt;
    }
  }
  if (!rooted || segs.empty()) {
    return std::nullopt;
  }
  std::ranges::reverse(segs);
  return WalkClassFieldSegs(root_cls, segs, classes);
}

std::optional<std::pair<const lang::ResolvedStructField*, uint32_t>> LookupPackedStructTail(
    const lang::ResolvedType& rt, const std::vector<std::string>& rev_tail) noexcept {
  if (!rt.is_packed || rt.is_tagged_union || rt.struct_fields.empty() || rev_tail.empty()) {
    return std::nullopt;
  }
  const auto* sfs = &rt.struct_fields;
  const lang::ResolvedStructField* leaf_sf = nullptr;
  uint32_t acc_lsb = 0u;
  for (auto it = rev_tail.rbegin(); it != rev_tail.rend(); ++it) {
    leaf_sf = nullptr;
    for (const auto& sf : *sfs) {
      if (sf.name == *it) {
        if (!sf.is_packed || sf.is_string || sf.is_real || sf.is_void ||
            !sf.unpacked_dims.empty()) {
          return std::nullopt;
        }
        if (sf.lsb_offset > rt.width || acc_lsb > rt.width - sf.lsb_offset) {
          return std::nullopt;
        }
        leaf_sf = &sf;
        acc_lsb += sf.lsb_offset;
        sfs = &sf.sub_fields;
        break;
      }
    }
    if (leaf_sf == nullptr) {
      return std::nullopt;
    }
  }
  if (leaf_sf == nullptr || leaf_sf->width == 0u || leaf_sf->width > rt.width ||
      acc_lsb > rt.width - leaf_sf->width) {
    return std::nullopt;
  }
  return std::make_pair(leaf_sf, acc_lsb);
}

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerConstraintObjArrayMember(
    const lang::MemberExpr& mem, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  if (target_cls == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> suffix_segs;
  suffix_segs.push_back(mem.member);
  const lang::Expr* cur = mem.base.get();
  for (size_t d = 0; d < 32u && cur != nullptr; ++d) {
    if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node); m != nullptr) {
      suffix_segs.push_back(m->member);
      cur = m->base.get();
    } else if (std::holds_alternative<lang::IndexExpr>(cur->node)) {
      break;
    } else {
      return std::nullopt;
    }
  }
  if (cur == nullptr || !std::holds_alternative<lang::IndexExpr>(cur->node) ||
      suffix_segs.empty()) {
    return std::nullopt;
  }
  auto [arr_base, idxs] = UnwindIndexExprChain(*cur);
  if (arr_base == nullptr || idxs.empty()) {
    return std::nullopt;
  }
  const auto arr_chain = ResolveCrvFieldChain(*arr_base, target_cls, design_.classes);
  if (!arr_chain.has_value() || !IsCrvArrayFieldMeta(*arr_chain->leaf) ||
      !arr_chain->leaf->class_id.IsValid() ||
      arr_chain->leaf->class_id.Index() >= design_.classes.size()) {
    return std::nullopt;
  }
  const auto& udims = arr_chain->leaf->unpacked_dims;
  if (idxs.size() != 1u && !(idxs.size() == udims.size() && IsAllFixedMultiDim(udims))) {
    return std::nullopt;
  }
  std::ranges::reverse(suffix_segs);
  auto walked = WalkClassFieldSegs(&design_.classes[arr_chain->leaf->class_id.Index()], suffix_segs,
                                   design_.classes);
  if (!walked.has_value()) {
    return std::nullopt;
  }
  std::vector<ir::ConstraintExprPtr> lowered_idxs;
  lowered_idxs.reserve(idxs.size());
  for (const lang::Expr* idx_ast : idxs) {
    auto idx_res = LowerConstraintExpr(*idx_ast, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                       iter_vars, captures);
    if (!idx_res.has_value()) {
      return std::unexpected(std::move(idx_res).error());
    }
    lowered_idxs.push_back(std::move(*idx_res));
  }
  ir::ConstraintExprPtr idx_expr =
      (idxs.size() == udims.size() && IsAllFixedDims(udims))
          ? BuildFlattenedMultiDimIndexExpr(udims, std::move(lowered_idxs), loc)
          : std::move(lowered_idxs[0]);
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{
      .node = ir::CArrayIndexExpr{.array_name = arr_chain->dotted_name,
                                  .index = std::move(idx_expr),
                                  .elem_width = walked->leaf->width,
                                  .elem_signed = walked->leaf->is_signed,
                                  .field_suffix = std::move(walked->dotted_name)},
      .loc = loc,
  });
}

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerConstraintPackedStructMember(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  if (target_cls == nullptr) {
    return std::nullopt;
  }
  auto resolve_owner = [&](const lang::Expr& base_e,
                           const ResolvedCrvFieldChain& base_ch) -> const ir::SimClassDef* {
    if (base_ch.dotted_name.find('.') != std::string::npos) {
      if (const auto* pm = std::get_if<lang::MemberExpr>(&base_e.node); pm && pm->base) {
        if (const auto pc = ResolveCrvFieldChain(*pm->base, target_cls, design_.classes);
            pc.has_value() && pc->leaf->class_id.IsValid()) {
          return &design_.classes[pc->leaf->class_id.Index()];
        }
      }
    }
    return target_cls;
  };
  auto wrap_sf = [&](ir::ConstraintExprPtr base_ref, const lang::ResolvedStructField& sf,
                     uint32_t acc_lsb) {
    auto sl = MkNode(ir::CSliceExpr{std::move(base_ref), acc_lsb + sf.width - 1u, acc_lsb}, loc);
    return sf.is_signed ? MkNode(ir::CCastExpr{0u, true, std::move(sl)}, loc) : sl;
  };
  std::vector<std::string> tail;
  const lang::Expr* cur = &expr;
  while (const auto* m = cur ? std::get_if<lang::MemberExpr>(&cur->node) : nullptr) {
    tail.push_back(m->member);
    cur = m->base.get();
    if (cur && std::holds_alternative<lang::IndexExpr>(cur->node)) {
      auto [arr_base, idxs] = UnwindIndexExprChain(*cur);
      if (const auto base_ch = arr_base
                                   ? ResolveCrvFieldChain(*arr_base, target_cls, design_.classes)
                                   : std::nullopt;
          base_ch.has_value() && !base_ch->leaf->class_id.IsValid() &&
          IsCrvArrayFieldMeta(*base_ch->leaf)) {
        const ir::SimClassDef* owner = resolve_owner(*arr_base, *base_ch);
        if (owner->id.Index() < class_field_types_.size()) {
          const auto tit = class_field_types_[owner->id.Index()].find(base_ch->leaf->name);
          if (tit != class_field_types_[owner->id.Index()].end()) {
            if (const auto sf = LookupPackedStructTail(tit->second, tail); sf.has_value()) {
              const auto& udims = base_ch->leaf->unpacked_dims;
              if (idxs.size() == 1u || (idxs.size() == udims.size() && IsAllFixedMultiDim(udims))) {
                std::vector<ir::ConstraintExprPtr> lowered_idxs;
                for (const lang::Expr* idx_ast : idxs) {
                  auto ie = LowerConstraintExpr(*idx_ast, target_cls, adhoc_fields, sidx, fb,
                                                pkg_ctx, iter_vars, captures);
                  if (!ie.has_value()) {
                    return std::unexpected(std::move(ie).error());
                  }
                  lowered_idxs.push_back(std::move(*ie));
                }
                auto elem_ref = MkNode(
                    ir::CArrayIndexExpr{
                        base_ch->dotted_name,
                        (idxs.size() == udims.size() && IsAllFixedDims(udims))
                            ? BuildFlattenedMultiDimIndexExpr(udims, std::move(lowered_idxs), loc)
                            : std::move(lowered_idxs[0]),
                        base_ch->leaf->elem_width,
                        base_ch->leaf->elem_signed,
                        {}},
                    loc);
                return Result<ir::ConstraintExprPtr>(
                    wrap_sf(std::move(elem_ref), *sf->first, sf->second));
              }
            }
          }
        }
      }
      break;
    }
    if (const auto base_ch =
            cur ? ResolveCrvFieldChain(*cur, target_cls, design_.classes) : std::nullopt;
        base_ch.has_value() && !base_ch->leaf->class_id.IsValid()) {
      const ir::SimClassDef* owner = resolve_owner(*cur, *base_ch);
      if (owner->id.Index() < class_field_types_.size()) {
        const auto tit = class_field_types_[owner->id.Index()].find(base_ch->leaf->name);
        if (tit != class_field_types_[owner->id.Index()].end()) {
          if (const auto sf = LookupPackedStructTail(tit->second, tail); sf.has_value()) {
            auto base_ref = MkNode(ir::CVarRefExpr{base_ch->dotted_name, base_ch->leaf->width,
                                                   base_ch->leaf->is_signed},
                                   loc);
            return Result<ir::ConstraintExprPtr>(
                wrap_sf(std::move(base_ref), *sf->first, sf->second));
          }
        }
      }
      break;
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
