/**
 * @file lower_crv_outer.cpp
 * @brief Outer-scope array detection/indexing, `this`-root validation, `std::randomize` structural
 *        target keys, and scalar sub-object classification for CRV lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "elab_bind_gen.hpp"
#include "lower_crv_util.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr);
bool ExprReferencesConstraintTarget(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars);

namespace {

ir::ConstraintExprPtr MkNode(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}

}  // namespace

bool HasThisRootExpr(const lang::Expr& expr) noexcept {
  const lang::Expr* cur = &expr;
  for (uint32_t d = 0u; d < 32u && cur != nullptr; ++d) {
    if (std::holds_alternative<lang::ThisExpr>(cur->node)) {
      return true;
    }
    if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node)) {
      cur = m->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node)) {
      cur = ix->base.get();
    } else {
      return false;
    }
  }
  return false;
}

std::optional<std::string> FormatStdRandTargetKey(const lang::Expr& expr) {
  auto fmt_key = [&](auto&& self, const lang::Expr* p,
                     uint32_t depth) -> std::optional<std::string> {
    if (p == nullptr || depth > 16u) {
      return std::nullopt;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&p->node)) {
      return (id->package_scope.empty() && id->scope_chain.empty())
                 ? std::optional<std::string>(id->name)
                 : std::nullopt;
    }
    if (std::holds_alternative<lang::ThisExpr>(p->node)) {
      return std::string("this");
    }
    if (const auto* lit = std::get_if<lang::IntLiteralExpr>(&p->node)) {
      if (auto lv = Logic4::ParseSvLiteral(lit->raw); lv.has_value() && lv->IsKnown()) {
        if (auto u = lv->ToU64(); u.has_value()) {
          return std::to_string(*u);
        }
      }
      return lit->raw;
    }
    if (const auto* m = std::get_if<lang::MemberExpr>(&p->node)) {
      if (auto bk = self(self, m->base.get(), depth + 1u)) {
        return *bk + "." + m->member;
      }
      return std::nullopt;
    }
    if (const auto* ix = std::get_if<lang::IndexExpr>(&p->node)) {
      auto bk = self(self, ix->base.get(), depth + 1u);
      auto ik = self(self, ix->index.get(), depth + 1u);
      if (bk && ik) {
        return *bk + "[" + *ik + "]";
      }
    }
    return std::nullopt;
  };
  return fmt_key(fmt_key, &expr, 0u);
}

bool MatchesStdRandTarget(const lang::Expr& expr,
                          const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields) {
  if (adhoc_fields == nullptr) {
    return false;
  }
  const auto key = FormatStdRandTargetKey(expr);
  return key.has_value() && adhoc_fields->contains(*key);
}

ir::ConstraintExprPtr NormalizeFixedArrayIdx(uint32_t fixed_size, int64_t fixed_lo, bool fixed_desc,
                                             ir::ConstraintExprPtr ie, SourceLoc loc) {
  if (fixed_size == 0u) {
    return ie;
  }
  if (fixed_desc) {
    auto hi = MkNode(
        ir::CConstExpr{Logic4::FromI64(32u, fixed_lo + static_cast<int64_t>(fixed_size) - 1, true)},
        loc);
    return MkNode(ir::CBinaryExpr{ir::CBinaryOp::kSub, std::move(hi), std::move(ie)}, loc);
  }
  if (fixed_lo != 0) {
    auto lo = MkNode(ir::CConstExpr{Logic4::FromI64(32u, fixed_lo, true)}, loc);
    return MkNode(ir::CBinaryExpr{ir::CBinaryOp::kSub, std::move(ie), std::move(lo)}, loc);
  }
  return ie;
}

bool Lowerer::IsScalarClassMemberExpr(const lang::Expr& mem_expr, std::optional<size_t> sidx,
                                      const LocalFrameBuilder* fb) const {
  const auto* mem = std::get_if<lang::MemberExpr>(&mem_expr.node);
  if (mem == nullptr || mem->base == nullptr) {
    return false;
  }
  if (const ir::SimClassDef* base_cls = InferClassDefOfExpr(*mem->base, sidx, fb)) {
    if (const auto fit = base_cls->field_index.find(mem->member);
        fit != base_cls->field_index.end()) {
      const auto& fm = base_cls->fields[fit->second];
      return fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid() && !fm.is_array;
    }
    ClassId w = base_cls->id;
    for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
         ++g, w = design_.classes[w.Index()].base_class) {
      if (const auto sfit = design_.classes[w.Index()].static_fields.find(mem->member);
          sfit != design_.classes[w.Index()].static_fields.end()) {
        const auto& s = design_.signals[sfit->second.Index()];
        return s.hvl_kind == ir::HvlKind::kClassObject && s.class_id.IsValid();
      }
    }
    return false;
  }
  return InferClassDefOfExpr(mem_expr, sidx, fb) != nullptr;
}

std::optional<OuterArrayCapture> Lowerer::DetectOuterConstraintArray(
    const lang::Expr& orig_e, const ir::SimClassDef* target_cls, std::optional<size_t> sidx,
    const LocalFrameBuilder* fb) const {
  if (!sidx && !fb) {
    return std::nullopt;
  }
  const bool has_local = HasLocalScopeRoot(orig_e);
  if (target_cls != nullptr && !has_local && HasThisRootExpr(orig_e)) {
    return std::nullopt;
  }
  auto cap_from_hvl = [](ir::HvlKind k, uint32_t ew, bool es, uint32_t fsz, int64_t flo, bool fdesc,
                         const std::string& hint) -> std::optional<OuterArrayCapture> {
    if (k != ir::HvlKind::kQueue && k != ir::HvlKind::kDynArray && k != ir::HvlKind::kAssocArray &&
        k != ir::HvlKind::kFixedArrayRef) {
      return std::nullopt;
    }
    const bool keep_fixed = (k == ir::HvlKind::kDynArray || k == ir::HvlKind::kFixedArrayRef);
    return OuterArrayCapture{k,
                             std::max<uint32_t>(1u, ew),
                             es,
                             keep_fixed ? fsz : 0u,
                             keep_fixed ? flo : 0,
                             keep_fixed && fdesc,
                             hint,
                             std::nullopt};
  };
  auto cap_from_sig = [&](const ir::SimSignal& s, const std::string& hint) {
    return cap_from_hvl(s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, s.fixed_array_size,
                        s.fixed_array_lo, s.fixed_array_descending, hint);
  };
  auto cap_from_fld = [&](const ir::ClassFieldMeta& fm, const std::string& hint) {
    const bool is_arr =
        fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray;
    const ir::HvlKind k =
        (fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kAssocArray)
            ? fm.hvl_kind
            : (is_arr ? ir::HvlKind::kDynArray : ir::HvlKind::kNone);
    return cap_from_hvl(k, fm.elem_width, fm.elem_signed,
                        fm.is_dynamic_array ? 0u : fm.fixed_array_size, fm.fixed_array_lo,
                        fm.fixed_array_descending, hint);
  };
  std::optional<lang::Expr> stripped;
  if (has_local) {
    if (auto cl = CloneWithoutLocalPrefix(orig_e); cl.has_value()) {
      stripped = std::move(*cl);
    }
  }
  const lang::Expr& e = stripped ? *stripped : orig_e;
  auto attach = [&](std::optional<OuterArrayCapture> cap) {
    if (cap && stripped) {
      cap->stripped_expr = std::move(*stripped);
    }
    return cap;
  };
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node)) {
    if (const auto* cdef = InferClassDefOfExpr(*mem->base, sidx, fb)) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        return attach(cap_from_fld(cdef->fields[fit->second], mem->member));
      }
      if (const auto sfit = cdef->static_fields.find(mem->member);
          sfit != cdef->static_fields.end()) {
        return attach(cap_from_sig(design_.signals[sfit->second.Index()], mem->member));
      }
    }
    return std::nullopt;
  }
  if (const auto* aid = std::get_if<lang::IdentExpr>(&e.node)) {
    if (!aid->scope_chain.empty() || !aid->package_scope.empty()) {
      if (const auto cid = ResolveScopedClassTarget(*aid, sidx)) {
        ClassId w = *cid;
        for (uint32_t g = 0u; g < 32u && w.IsValid();
             ++g, w = design_.classes[w.Index()].base_class) {
          if (const auto it = design_.classes[w.Index()].static_fields.find(aid->name);
              it != design_.classes[w.Index()].static_fields.end()) {
            return cap_from_sig(design_.signals[it->second.Index()], aid->name);
          }
        }
      }
      return std::nullopt;
    }
    if (fb) {
      if (const auto it = fb->slot_by_name.find(aid->name); it != fb->slot_by_name.end()) {
        const auto& lm = (*fb->slots)[it->second];
        return attach(cap_from_hvl(lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_signed,
                                   lm.fixed_array_size, lm.fixed_array_lo,
                                   lm.fixed_array_descending, aid->name));
      }
      if (const auto it = fb->static_signals.find(aid->name); it != fb->static_signals.end()) {
        return attach(cap_from_sig(design_.signals[it->second.Index()], aid->name));
      }
    }
    if (current_class_.IsValid()) {
      const auto& cur = design_.classes[current_class_.Index()];
      if (const auto fit = cur.field_index.find(aid->name); fit != cur.field_index.end()) {
        return attach(cap_from_fld(cur.fields[fit->second], aid->name));
      }
      if (const auto sfit = cur.static_fields.find(aid->name); sfit != cur.static_fields.end()) {
        return attach(cap_from_sig(design_.signals[sfit->second.Index()], aid->name));
      }
    }
    if (sidx) {
      if (const auto sid = LookupScopeSignal(*sidx, aid->name); sid.has_value()) {
        return attach(cap_from_sig(design_.signals[sid->Index()], aid->name));
      }
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryLowerOuterConstraintArrayIndex(
    const lang::IndexExpr& ix, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  auto lower_idx = [&]() -> Result<ir::ConstraintExprPtr> {
    if (!ExprReferencesConstraintTarget(*ix.index, target_cls, design_.classes, adhoc_fields,
                                        iter_vars)) {
      if (auto iv = EvalStaticLogic(*ix.index, eval_sidx, fb); iv.has_value() && iv->IsKnown()) {
        return MkNode(ir::CConstExpr{.value = std::move(*iv)}, loc);
      }
    }
    return LowerConstraintExpr(*ix.index, target_cls, adhoc_fields, sidx, fb, pkg_ctx, iter_vars,
                               captures);
  };
  if (const auto cap = DetectOuterConstraintArray(*ix.base, target_cls, sidx, fb);
      cap.has_value() && cap->kind != ir::HvlKind::kAssocArray) {
    const lang::Expr& cap_expr = cap->stripped_expr ? *cap->stripped_expr : *ix.base;
    auto lowered_outer = LowerExpr(cap_expr, sidx, fb, nullptr, pkg_ctx);
    if (!lowered_outer.has_value()) {
      return std::unexpected(std::move(lowered_outer).error());
    }
    const std::string_view tag = (cap->kind == ir::HvlKind::kQueue)
                                     ? "q"
                                     : (cap->kind == ir::HvlKind::kFixedArrayRef ? "f" : "d");
    const std::string ck = fmt::format("__cap_arr_{}_{}_{}", tag, captures.size(),
                                       cap->hint.empty() ? "v" : cap->hint);
    captures.emplace_back(ck, std::move(*lowered_outer));
    auto idx_res = lower_idx();
    if (!idx_res.has_value()) {
      return std::unexpected(std::move(idx_res).error());
    }
    ir::ConstraintExprPtr idx_e = NormalizeFixedArrayIdx(
        cap->fixed_size, cap->fixed_lo, cap->fixed_descending, std::move(*idx_res), loc);
    return Result<ir::ConstraintExprPtr>(MkNode(
        ir::CArrayIndexExpr{ck, std::move(idx_e), cap->elem_width, cap->elem_signed, {}}, loc));
  }
  if (!sidx) {
    return std::nullopt;
  }
  std::optional<lang::Expr> stripped_b;
  if (HasLocalScopeRoot(*ix.base)) {
    if (auto cl = CloneWithoutLocalPrefix(*ix.base); cl.has_value()) {
      stripped_b = std::move(*cl);
    }
  }
  const lang::Expr& probe_b = stripped_b ? *stripped_b : *ix.base;
  const auto* aid = std::get_if<lang::IdentExpr>(&probe_b.node);
  if (aid == nullptr || !aid->package_scope.empty() || !aid->scope_chain.empty()) {
    return std::nullopt;
  }
  const auto arr_id = LookupFrameArray(*sidx, aid->name, fb);
  if (!arr_id.has_value()) {
    return std::nullopt;
  }
  const ir::SimArray& sa = design_.arrays[arr_id->Index()];
  if (sa.dims.size() != 1u || sa.total_elems == 0u || sa.total_elems > 256u) {
    return std::nullopt;
  }
  auto idx_res = lower_idx();
  if (!idx_res.has_value()) {
    return std::unexpected(std::move(idx_res).error());
  }
  const int64_t lo = std::min(sa.dims[0].left, sa.dims[0].right);
  const bool desc = (sa.dims[0].left > sa.dims[0].right);
  const int32_t step = desc ? -1 : 1;
  ir::ConstraintExprPtr idx_e =
      NormalizeFixedArrayIdx(sa.total_elems, lo, desc, std::move(*idx_res), loc);
  const uint32_t ew = std::max<uint32_t>(1u, sa.elem_width);
  ir::ConstraintExprPtr mux = MkNode(ir::CConstExpr{Logic4::Zero(ew, sa.elem_signed)}, loc);
  for (uint32_t k = sa.total_elems; k-- > 0u;) {
    std::vector<ir::IrExprPtr> aidxs;
    aidxs.push_back(
        MakeConstI64(static_cast<int64_t>(sa.dims[0].left) + static_cast<int64_t>(k) * step, loc));
    const std::string ck = fmt::format("__cap_{}_{}_{}", captures.size(), aid->name, k);
    captures.emplace_back(
        ck, std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::ArrayReadExpr{*arr_id, std::move(aidxs)}, .loc = loc}));
    auto cond = MkNode(ir::CBinaryExpr{ir::CBinaryOp::kEq, idx_e,
                                       MkNode(ir::CConstExpr{Logic4::FromU64(32u, k, true)}, loc)},
                       loc);
    mux = MkNode(
        ir::CTernaryExpr{std::move(cond), MkNode(ir::CVarRefExpr{ck, ew, sa.elem_signed}, loc),
                         std::move(mux)},
        loc);
  }
  return Result<ir::ConstraintExprPtr>(std::move(mux));
}

bool IsCrvStringEqOp(lang::BinaryOp op) noexcept {
  return op == lang::BinaryOp::kEq || op == lang::BinaryOp::kNeq ||
         op == lang::BinaryOp::kCaseEq || op == lang::BinaryOp::kCaseNeq;
}

std::optional<SignalId> FindCrvClassStaticField(const ir::SimClassDef* cls, const std::string& name,
                                                const std::vector<ir::SimClassDef>& classes);
bool CrvDottedChainHasRandHop(std::string_view dotted_name, const ir::SimClassDef* target_cls,
                              const std::vector<ir::SimClassDef>& classes);
void RewriteTargetNonRandFields(lang::Expr& e, const ir::SimClassDef* target_cls,
                                const lang::Expr* recv_ast,
                                const std::vector<ir::SimClassDef>& classes);

namespace {

bool HasLocalRootExpr(const lang::Expr& expr) noexcept {
  for (const lang::Expr* cur = &expr; cur != nullptr;) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node))
      return id->package_scope == "local";
    if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node))
      cur = m->base.get();
    else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node))
      cur = ix->base.get();
    else if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node))
      cur = sl->base.get();
    else
      break;
  }
  return false;
}

bool IsCrvStringRecvMethod(std::string_view m) noexcept {
  return m == "substr" || m == "toupper" || m == "tolower" || m == "getc" || m == "len" ||
         m == "compare" || m == "icompare";
}

bool IsCrvStringReturnRecvMethod(std::string_view m) noexcept {
  return m == "substr" || m == "toupper" || m == "tolower";
}

}  // namespace

std::optional<Result<lang::Expr>> PrepareNonRandCrvStringCmp(
    const lang::Expr& expr, const ir::SimClassDef* target_cls, const ir::SimDesign& design,
    const LocalFrameBuilder* fb, ClassId current_class,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    const lang::Expr* recv_ast, const std::function<uint8_t(const lang::Expr&)>& probe_leaf) {
  const auto* b = std::get_if<lang::BinaryExpr>(&expr.node);
  if (b == nullptr || b->lhs == nullptr || b->rhs == nullptr || !IsCrvStringEqOp(b->op))
    return std::nullopt;

  auto is_enum_sig = [](const ir::SimSignal& s) noexcept {
    return s.hvl_kind == ir::HvlKind::kNone && s.enum_id.has_value();
  };
  auto is_enum_fld = [](const ir::ClassFieldMeta& fm) noexcept {
    return fm.hvl_kind == ir::HvlKind::kNone && !fm.is_array && fm.enum_id.has_value();
  };
  auto is_enum_expr = [&](const lang::Expr& e) -> bool {
    const bool has_local = HasLocalRootExpr(e);
    std::optional<lang::Expr> stripped;
    if (has_local) {
      if (auto cl = CloneWithoutLocalPrefix(e); cl.has_value())
        stripped = std::move(*cl);
    }
    const lang::Expr& pe = stripped ? *stripped : e;
    if (const auto* id = std::get_if<lang::IdentExpr>(&pe.node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (!has_local && target_cls != nullptr) {
        if (const auto fit = target_cls->field_index.find(id->name);
            fit != target_cls->field_index.end())
          return is_enum_fld(target_cls->fields[fit->second]);
        if (const auto sid = FindCrvClassStaticField(target_cls, id->name, design.classes))
          return is_enum_sig(design.signals[sid->Index()]);
      }
      if (fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name);
            lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
          const auto& lm = (*fb->slots)[lit->second];
          return lm.hvl_kind == ir::HvlKind::kNone && lm.enum_id.has_value();
        }
        if (const auto stit = fb->static_signals.find(id->name);
            stit != fb->static_signals.end() && stit->second.Index() < design.signals.size())
          return is_enum_sig(design.signals[stit->second.Index()]);
      }
      if (current_class.IsValid() && current_class.Index() < design.classes.size()) {
        const auto& cdef = design.classes[current_class.Index()];
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end())
          return is_enum_fld(cdef.fields[fit->second]);
        if (const auto sid = FindCrvClassStaticField(&cdef, id->name, design.classes))
          return is_enum_sig(design.signals[sid->Index()]);
      }
    } else if (!has_local && target_cls != nullptr) {
      if (const auto* mem = std::get_if<lang::MemberExpr>(&pe.node); mem && mem->base) {
        if (const auto ch = ResolveCrvFieldChain(pe, target_cls, design.classes))
          return is_enum_fld(*ch->leaf);
        if (std::holds_alternative<lang::ThisExpr>(mem->base->node))
          if (const auto sid = FindCrvClassStaticField(target_cls, mem->member, design.classes))
            return is_enum_sig(design.signals[sid->Index()]);
      }
    }
    return probe_leaf ? (probe_leaf(pe) == 2u) : false;
  };

  auto is_str_expr = [&](auto&& self, const lang::Expr& e, uint32_t depth) -> bool {
    if (depth > 32u)
      return false;
    if (std::holds_alternative<lang::StringLiteralExpr>(e.node))
      return true;
    if (const auto* c = std::get_if<lang::CastExpr>(&e.node))
      return c->target_type == "string";
    if (const auto* call = std::get_if<lang::CallExpr>(&e.node)) {
      if (call->callee == nullptr || call->has_array_with)
        return false;
      if (const auto* id = std::get_if<lang::IdentExpr>(&call->callee->node))
        return id->package_scope.empty() && id->scope_chain.empty() &&
               (id->name == "$sformatf" || id->name == "$psprintf");
      if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem && mem->base) {
        if (IsCrvStringReturnRecvMethod(mem->member))
          return self(self, *mem->base, depth + 1u);
        if (mem->member == "name")
          return is_enum_expr(*mem->base);
      }
      return false;
    }
    if (const auto* t = std::get_if<lang::TernaryExpr>(&e.node))
      return (t->then_expr && self(self, *t->then_expr, depth + 1u)) ||
             (t->else_expr && self(self, *t->else_expr, depth + 1u));
    if (const auto* cat = std::get_if<lang::ConcatExpr>(&e.node))
      return std::ranges::any_of(cat->elements, [&](const lang::ExprPtr& el) {
        return el && self(self, *el, depth + 1u);
      });
    if (const auto* rep = std::get_if<lang::ReplicateExpr>(&e.node))
      return std::ranges::any_of(rep->elements, [&](const lang::ExprPtr& el) {
        return el && self(self, *el, depth + 1u);
      });
    const bool has_local = HasLocalRootExpr(e);
    std::optional<lang::Expr> stripped;
    if (has_local) {
      if (auto cl = CloneWithoutLocalPrefix(e); cl.has_value())
        stripped = std::move(*cl);
    }
    const lang::Expr& pe = stripped ? *stripped : e;
    if (const auto* id = std::get_if<lang::IdentExpr>(&pe.node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (!has_local && target_cls != nullptr) {
        if (const auto fit = target_cls->field_index.find(id->name);
            fit != target_cls->field_index.end())
          return target_cls->fields[fit->second].hvl_kind == ir::HvlKind::kString;
        if (const auto sid = FindCrvClassStaticField(target_cls, id->name, design.classes))
          return design.signals[sid->Index()].hvl_kind == ir::HvlKind::kString;
      }
      if (fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name);
            lit != fb->slot_by_name.end() && lit->second < fb->slots->size())
          return (*fb->slots)[lit->second].hvl_kind == ir::HvlKind::kString;
        if (const auto stit = fb->static_signals.find(id->name);
            stit != fb->static_signals.end() && stit->second.Index() < design.signals.size())
          return design.signals[stit->second.Index()].hvl_kind == ir::HvlKind::kString;
        if (fb->local_str_params.contains(id->name))
          return true;
      }
      if (current_class.IsValid() && current_class.Index() < design.classes.size()) {
        const auto& cdef = design.classes[current_class.Index()];
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end())
          return cdef.fields[fit->second].hvl_kind == ir::HvlKind::kString;
        if (const auto sid = FindCrvClassStaticField(&cdef, id->name, design.classes))
          return design.signals[sid->Index()].hvl_kind == ir::HvlKind::kString;
      }
    } else if (!has_local && std::holds_alternative<lang::MemberExpr>(pe.node) &&
               target_cls != nullptr) {
      if (const auto ch = ResolveCrvFieldChain(pe, target_cls, design.classes))
        return ch->leaf->hvl_kind == ir::HvlKind::kString;
      const auto& mem = std::get<lang::MemberExpr>(pe.node);
      if (mem.base && std::holds_alternative<lang::ThisExpr>(mem.base->node))
        if (const auto sid = FindCrvClassStaticField(target_cls, mem.member, design.classes))
          return design.signals[sid->Index()].hvl_kind == ir::HvlKind::kString;
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&pe.node); ix != nullptr) {
      const lang::Expr* base = ix->base.get();
      while (const auto* nix = base ? std::get_if<lang::IndexExpr>(&base->node) : nullptr)
        base = nix->base.get();
      if (const auto* bid = base ? std::get_if<lang::IdentExpr>(&base->node) : nullptr;
          bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
        if (!has_local && target_cls != nullptr) {
          if (const auto fit = target_cls->field_index.find(bid->name);
              fit != target_cls->field_index.end())
            return target_cls->fields[fit->second].hvl_elem_is_string;
          if (const auto sid = FindCrvClassStaticField(target_cls, bid->name, design.classes))
            return design.signals[sid->Index()].hvl_elem_is_string;
        }
        if (fb != nullptr) {
          if (const auto lit = fb->slot_by_name.find(bid->name);
              lit != fb->slot_by_name.end() && lit->second < fb->slots->size())
            return (*fb->slots)[lit->second].hvl_elem_is_string;
          if (const auto stit = fb->static_signals.find(bid->name);
              stit != fb->static_signals.end() && stit->second.Index() < design.signals.size())
            return design.signals[stit->second.Index()].hvl_elem_is_string;
        }
        if (current_class.IsValid() && current_class.Index() < design.classes.size()) {
          const auto& cdef = design.classes[current_class.Index()];
          if (const auto fit = cdef.field_index.find(bid->name); fit != cdef.field_index.end())
            return cdef.fields[fit->second].hvl_elem_is_string;
          if (const auto sid = FindCrvClassStaticField(&cdef, bid->name, design.classes))
            return design.signals[sid->Index()].hvl_elem_is_string;
        }
      }
    }
    return probe_leaf ? (probe_leaf(pe) == 1u) : false;
  };
  if (!is_str_expr(is_str_expr, *b->lhs, 0u) && !is_str_expr(is_str_expr, *b->rhs, 0u))
    return std::nullopt;

  auto reject = [&]() -> std::optional<Result<lang::Expr>> {
    return Result<lang::Expr>(std::unexpected(Error::Make(
        ErrorCode::kElaboration, "unsupported string comparison inside constraint", expr.loc)));
  };

  auto is_pure = [&](auto&& self, const lang::Expr* p, uint32_t depth) -> bool {
    if (p == nullptr || depth > 48u)
      return false;
    auto rec = [&](const lang::Expr* c) { return self(self, c, depth + 1u); };
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::IntLiteralExpr> ||
                        std::is_same_v<T, lang::StringLiteralExpr> ||
                        std::is_same_v<T, lang::IdentExpr> || std::is_same_v<T, lang::ThisExpr> ||
                        std::is_same_v<T, lang::SuperExpr> || std::is_same_v<T, lang::DollarExpr> ||
                        std::is_same_v<T, lang::NullExpr>) {
            return true;
          } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
            return rec(n.base.get());
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            return rec(n.base.get()) && rec(n.index.get());
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            return rec(n.base.get()) && rec(n.lhs.get()) && rec(n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            return rec(n.operand.get());
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            return rec(n.lhs.get()) && rec(n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            return rec(n.cond.get()) && rec(n.then_expr.get()) && rec(n.else_expr.get());
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            return rec(n.operand.get()) && (!n.width_expr || rec(n.width_expr.get()));
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
            return std::ranges::all_of(n.elements, [&](const auto& el) { return rec(el.get()); });
          } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
            return rec(n.count.get()) &&
                   std::ranges::all_of(n.elements, [&](const auto& el) { return rec(el.get()); });
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            if (n.callee == nullptr || n.has_array_with)
              return false;
            bool ok = false;
            if (const auto* id = std::get_if<lang::IdentExpr>(&n.callee->node)) {
              ok = id->package_scope.empty() && id->scope_chain.empty() &&
                   (id->name == "$sformatf" || id->name == "$psprintf");
            } else if (const auto* mem = std::get_if<lang::MemberExpr>(&n.callee->node);
                       mem && mem->base) {
              if (IsCrvStringRecvMethod(mem->member))
                ok = is_str_expr(is_str_expr, *mem->base, 0u) && rec(mem->base.get());
              else if (mem->member == "name")
                ok = is_enum_expr(*mem->base) && rec(mem->base.get());
            }
            return ok && std::ranges::all_of(n.args, [&](const auto& a) { return rec(a.get()); });
          } else {
            return false;
          }
        },
        p->node);
  };
  if (!is_pure(is_pure, &expr, 0u) || ExprUsesIterVar(expr, iter_vars))
    return reject();

  lang::Expr synth_this{lang::ThisExpr{}, expr.loc};
  const lang::Expr* eff_recv =
      recv_ast ? recv_ast
               : ((target_cls != nullptr && current_class.IsValid() &&
                   current_class == target_cls->id)
                      ? &synth_this
                      : nullptr);
  bool needs_target_rewrite = false;
  auto require_rewrite = [&]() noexcept -> bool {
    if (eff_recv == nullptr)
      return false;
    needs_target_rewrite = true;
    return true;
  };
  auto check_non_rand = [&](auto&& self, const lang::Expr* p) -> bool {
    if (p == nullptr)
      return true;
    if (MatchesStdRandTarget(*p, adhoc_fields))
      return false;
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            if (n.package_scope == "local" || !n.package_scope.empty() || !n.scope_chain.empty())
              return true;
            if (adhoc_fields != nullptr && adhoc_fields->contains(n.name))
              return false;
            if (target_cls != nullptr) {
              if (const auto fit = target_cls->field_index.find(n.name);
                  fit != target_cls->field_index.end()) {
                if (target_cls->fields[fit->second].rand_qual != ir::RandQualifier::kNone)
                  return false;
                return require_rewrite();
              }
              if (FindCrvClassStaticField(target_cls, n.name, design.classes).has_value())
                return require_rewrite();
            }
            return true;
          } else if constexpr (std::is_same_v<T, lang::ThisExpr>) {
            return (target_cls == nullptr) ? true : require_rewrite();
          } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
            if (target_cls != nullptr && !HasLocalRootExpr(*p)) {
              if (const auto ch = ResolveCrvFieldChain(*p, target_cls, design.classes)) {
                if (CrvDottedChainHasRandHop(ch->dotted_name, target_cls, design.classes))
                  return false;
                return require_rewrite();
              }
              if (HasThisRootExpr(*p)) {
                if (n.base && std::holds_alternative<lang::ThisExpr>(n.base->node) &&
                    FindCrvClassStaticField(target_cls, n.member, design.classes).has_value())
                  return require_rewrite();
                return false;
              }
            }
            return self(self, n.base.get());
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            return self(self, n.base.get()) && self(self, n.index.get());
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            return self(self, n.base.get()) && self(self, n.lhs.get()) && self(self, n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            return self(self, n.operand.get());
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            return self(self, n.lhs.get()) && self(self, n.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            return self(self, n.cond.get()) && self(self, n.then_expr.get()) &&
                   self(self, n.else_expr.get());
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            return self(self, n.operand.get()) && self(self, n.width_expr.get());
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
            return std::ranges::all_of(
                n.elements, [&](const lang::ExprPtr& el) { return self(self, el.get()); });
          } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
            return self(self, n.count.get()) &&
                   std::ranges::all_of(
                       n.elements, [&](const lang::ExprPtr& el) { return self(self, el.get()); });
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            if (n.callee) {
              if (const auto* mem = std::get_if<lang::MemberExpr>(&n.callee->node);
                  mem != nullptr && mem->base != nullptr && !self(self, mem->base.get()))
                return false;
            }
            return std::ranges::all_of(n.args,
                                       [&](const lang::ExprPtr& a) { return self(self, a.get()); });
          } else {
            return true;
          }
        },
        p->node);
  };
  if (!check_non_rand(check_non_rand, b->lhs.get()) ||
      !check_non_rand(check_non_rand, b->rhs.get()))
    return reject();

  auto cloned = CloneAstExpr(&expr);
  if (cloned == nullptr)
    return reject();
  if (needs_target_rewrite)
    RewriteTargetNonRandFields(*cloned, target_cls, eff_recv, design.classes);
  return Result<lang::Expr>(std::move(*cloned));
}

}  // namespace svpp::frontend::detail
