/**
 * @file lower_crv_func.cpp
 * @brief Pure package/class function symbolic inlining in CRV constraints.
 */
#include <bit>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept;
ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;
ir::ConstraintExprPtr CloneConstraintExpr(const ir::ConstraintExpr& ce);
Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc);
std::optional<int64_t> CrvPureConstI64(const ir::ConstraintExprPtr& e) noexcept;
ir::ConstraintExprPtr CrvPureFoldU(ir::CUnaryOp op, ir::ConstraintExprPtr opnd, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldT(ir::ConstraintExprPtr c, ir::ConstraintExprPtr t,
                                   ir::ConstraintExprPtr e, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldSlice(ir::ConstraintExprPtr base, uint32_t msb, uint32_t lsb,
                                       SourceLoc loc);
ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn);
ir::ConstraintExprPtr CrvPureMatchCasezLit(const ir::ConstraintExprPtr& sel, const lang::Expr& pat,
                                           bool allow_x);
ir::ConstraintExprPtr CrvPureBuildConstArrayMux(std::span<const Logic4> celems,
                                                const ir::ConstraintExprPtr& ie, SourceLoc loc);
ir::ConstraintExprPtr CrvPureResolveStructMember(const lang::ResolvedType& rt,
                                                 const std::vector<std::string>& tail,
                                                 ir::ConstraintExprPtr base_val, SourceLoc loc);
ir::ConstraintExprPtr CrvPureUpdateStructMember(const lang::ResolvedType& st,
                                                std::string_view member,
                                                const ir::ConstraintExprPtr& cur_val,
                                                std::optional<lang::BinaryOp> comp,
                                                ir::ConstraintExprPtr rhs, SourceLoc loc);
std::pair<uint32_t, uint32_t> ResolveCrvSliceBounds(lang::SliceKind kind, uint32_t lhs_v,
                                                    uint32_t rhs_v) noexcept;
std::optional<std::pair<uint32_t, uint32_t>> CrvPureCheckedBitIndex(
    std::optional<int64_t> bi) noexcept;
std::optional<std::pair<uint32_t, uint32_t>> CrvPureCheckedSliceBounds(
    lang::SliceKind kind, std::optional<int64_t> lv, std::optional<int64_t> rv) noexcept;
std::optional<uint32_t> CrvPureValidateConcatLhs(
    const lang::ConcatExpr& cat,
    const std::unordered_map<std::string, lang::ResolvedType>& vtypes) noexcept;
ir::ConstraintExprPtr CrvPureUpdateBitSlice(const lang::ResolvedType& vt, uint32_t msb,
                                            uint32_t lsb, const ir::ConstraintExprPtr& cur_val,
                                            std::optional<lang::BinaryOp> comp,
                                            ir::ConstraintExprPtr rhs, SourceLoc loc);
ir::ConstraintExprPtr CrvPureBuildCastNode(uint32_t tw, std::optional<bool> ts,
                                           ir::ConstraintExprPtr op, SourceLoc loc);
std::optional<std::pair<uint32_t, bool>> CrvPureBuiltinCastSpec(std::string_view tname) noexcept;
ir::ConstraintExprPtr CrvPureEvalSysFunc(std::string_view fn, ir::ConstraintExprPtr arg,
                                         SourceLoc loc);

namespace {

thread_local uint32_t g_crv_pure_inline_depth = 0u;
struct ScopedPureDepth {
  ScopedPureDepth() noexcept { ++g_crv_pure_inline_depth; }
  ~ScopedPureDepth() noexcept { --g_crv_pure_inline_depth; }
};
using CEPtr = ir::ConstraintExprPtr;
using PureEnv = std::unordered_map<std::string, CEPtr>;
using PureVT = std::unordered_map<std::string, lang::ResolvedType>;
using PureLP = std::unordered_map<std::string, Logic4>;
struct PureRet {
  CEPtr val, guard;
  bool definite = false;
};
struct ScopeVarGuard {
  PureEnv& env;
  PureVT& vtypes;
  PureLP& lparams;
  struct Entry {
    std::string name;
    CEPtr val;
    std::optional<lang::ResolvedType> vt;
    std::optional<Logic4> lp;
  };
  std::vector<Entry> saved;
  ScopeVarGuard(PureEnv& e, PureVT& vt, PureLP& lp, const std::vector<lang::VarDecl>& ds)
      : env(e), vtypes(vt), lparams(lp) {
    for (const auto& v : ds)
      saved.push_back({v.name, env.contains(v.name) ? env[v.name] : nullptr,
                       vtypes.contains(v.name) ? std::optional(vtypes[v.name]) : std::nullopt,
                       lparams.contains(v.name) ? std::optional(lparams[v.name]) : std::nullopt});
  }
  ~ScopeVarGuard() {
    for (auto& e : saved) {
      e.val ? (void)(env[e.name] = std::move(e.val)) : (void)env.erase(e.name);
      e.vt ? (void)(vtypes[e.name] = std::move(*e.vt)) : (void)vtypes.erase(e.name);
      e.lp ? (void)(lparams[e.name] = std::move(*e.lp)) : (void)lparams.erase(e.name);
    }
  }
};
CEPtr Mk(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}
CEPtr Cl(const CEPtr& p) {
  return p ? CloneConstraintExpr(*p) : nullptr;
}
constexpr auto CI64 = CrvPureConstI64;
constexpr auto FU = CrvPureFoldU;
constexpr auto FB = CrvPureFoldB;
constexpr auto FT = CrvPureFoldT;
constexpr auto FS = CrvPureFoldSlice;
constexpr auto FC = CrvPureCastFor;

template <typename EvalFn>
CEPtr EvalPureCaseInsideItem(const CEPtr& sel, const lang::InsideExpr& ie, EvalFn&& ev,
                             SourceLoc loc) {
  CEPtr pm;
  for (const auto& r : ie.ranges) {
    auto lo = r.low ? ev(*r.low) : nullptr, hi = r.high ? ev(*r.high) : nullptr;
    if (!lo || (r.high && !hi) || r.is_tol_plus_pct)
      return nullptr;
    CEPtr rm = r.high
                   ? FB(ir::CBinaryOp::kLogAnd,
                        FB(ir::CBinaryOp::kGe, Cl(sel),
                           r.is_tol_plus_minus ? FB(ir::CBinaryOp::kSub, Cl(lo), Cl(hi), loc)
                                               : std::move(lo),
                           loc),
                        FB(ir::CBinaryOp::kLe, Cl(sel),
                           r.is_tol_plus_minus ? FB(ir::CBinaryOp::kAdd, Cl(lo), std::move(hi), loc)
                                               : std::move(hi),
                           loc),
                        loc)
                   : FB(ir::CBinaryOp::kEq, Cl(sel), std::move(lo), loc);
    pm = pm ? FB(ir::CBinaryOp::kLogOr, std::move(pm), std::move(rm), loc) : std::move(rm);
  }
  return pm;
}

void MergeBranch(const CEPtr& c, const PureEnv& base, PureEnv& te, PureEnv& ee, PureEnv& dst,
                 PureRet& tr, PureRet& er, PureRet& out_r, const std::string& fn, uint32_t rw,
                 bool rsgn, SourceLoc loc) {
  for (const auto& [k, _] : base)
    if (te[k] != ee[k])
      dst[k] = FT(Cl(c), Cl(te[k]), Cl(ee[k]), loc);
  if (!base.contains(fn) && (te.contains(fn) || ee.contains(fn))) {
    auto z = Mk(ir::CConstExpr{Logic4::Zero(rw, rsgn)}, loc);
    dst[fn] = FT(Cl(c), te.contains(fn) ? te[fn] : z, ee.contains(fn) ? ee[fn] : z, loc);
  }
  out_r.definite = tr.definite && er.definite;
  out_r.val = (tr.val && er.val) ? FT(Cl(c), std::move(tr.val), std::move(er.val), loc)
                                 : (tr.val ? std::move(tr.val) : std::move(er.val));
  if (!out_r.definite && (tr.definite || tr.guard || er.definite || er.guard)) {
    auto tg = tr.definite ? Cl(c)
                          : (tr.guard ? FB(ir::CBinaryOp::kLogAnd, Cl(c), tr.guard, loc) : nullptr);
    auto nc = CrvPureFoldU(ir::CUnaryOp::kLogNot, Cl(c), loc);
    auto eg = er.definite
                  ? std::move(nc)
                  : (er.guard ? FB(ir::CBinaryOp::kLogAnd, std::move(nc), er.guard, loc) : nullptr);
    out_r.guard = (tg && eg) ? FB(ir::CBinaryOp::kLogOr, std::move(tg), std::move(eg), loc)
                             : (tg ? std::move(tg) : std::move(eg));
  }
}

void CombineRet(PureRet& out, PureRet& in, SourceLoc loc) {
  if (in.val)
    out.val = out.guard ? FT(Cl(out.guard), out.val, std::move(in.val), loc) : std::move(in.val);
  if (in.definite) {
    out.guard = nullptr;
    out.definite = true;
  } else if (in.guard) {
    out.guard = out.guard
                    ? FB(ir::CBinaryOp::kLogOr, std::move(out.guard), std::move(in.guard), loc)
                    : std::move(in.guard);
  }
}

template <typename EvalFn, typename ResDtFn, typename TryBitsFn>
CEPtr EvalPureSysCall(const lang::CallExpr& nc, EvalFn&& ev, ResDtFn&& res_dt, TryBitsFn&& try_bits,
                      SourceLoc loc) {
  const auto* cid = std::get_if<lang::IdentExpr>(&nc.callee->node);
  if (!cid || !cid->package_scope.empty() || !cid->scope_chain.empty() || nc.args.size() != 1u ||
      !nc.args[0] || cid->name.empty() || cid->name[0] != '$')
    return nullptr;
  if (cid->name != "$bits") {
    auto a = ev(*nc.args[0]);
    return a ? CrvPureEvalSysFunc(cid->name, std::move(a), loc) : nullptr;
  }
  if (const auto* ta = std::get_if<lang::TypeArgExpr>(&nc.args[0]->node); ta && ta->type)
    if (const auto rt = res_dt(*ta->type); rt.width > 0u)
      return Mk(ir::CConstExpr{Logic4::FromU64(32u, rt.width, true)}, loc);
  if (auto a = ev(*nc.args[0]))
    return Mk(ir::CConstExpr{Logic4::FromU64(32u, InferConstraintExprWidth(*a), true)}, loc);
  if (auto bw = try_bits(nc))
    return Mk(ir::CConstExpr{std::move(*bw)}, loc);
  if (const auto* aid = std::get_if<lang::IdentExpr>(&nc.args[0]->node)) {
    const auto rt = res_dt(lang::DataType{.kind = lang::BaseTypeKind::kNamed,
                                          .type_name = lang::CompactString(aid->name),
                                          .package_name = lang::CompactString(aid->package_scope)});
    if (rt.kind != lang::BaseTypeKind::kNamed && rt.width > 0u)
      return Mk(ir::CConstExpr{Logic4::FromU64(32u, rt.width, true)}, loc);
  }
  return nullptr;
}

template <typename EvalFn, typename ResDtFn>
CEPtr EvalPureCast(const lang::CastExpr& cast, EvalFn&& ev, ResDtFn&& res_dt, SourceLoc loc) {
  auto op = ev(*cast.operand);
  if (!op)
    return nullptr;
  uint32_t tw = 0u;
  std::optional<bool> ts;
  if (cast.target_type == "signed" || cast.target_type == "unsigned")
    ts = (cast.target_type == "signed");
  else if (const auto spec = CrvPureBuiltinCastSpec(cast.target_type))
    tw = spec->first, ts = spec->second;
  else if (cast.target_data_type) {
    const auto rt = res_dt(*cast.target_data_type);
    tw = std::max<uint32_t>(1u, rt.width), ts = rt.is_signed;
  } else if (cast.width_expr)
    if (const auto wv = CI64(ev(*cast.width_expr)); wv && *wv > 0)
      tw = static_cast<uint32_t>(*wv);
  return CrvPureBuildCastNode(tw, ts, std::move(op), loc);
}

}  // namespace

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryInlinePureConstraintCall(
    const lang::CallExpr& call, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  if (g_crv_pure_inline_depth >= 16u || !call.callee)
    return std::nullopt;
  const std::string eff_pkg = !pkg_ctx.empty() ? pkg_ctx
                                               : ((target_cls && target_cls->id.IsValid() &&
                                                   target_cls->id.Index() < class_pkg_by_id_.size())
                                                      ? class_pkg_by_id_[target_cls->id.Index()]
                                                      : current_pkg_ctx_);
  auto resolve_sub = [&](const lang::Expr& ce, std::optional<size_t> cs, const std::string& cp,
                         const LocalFrameBuilder* cfb, const ir::SimClassDef* ccls) {
    return ResolvePureConstraintCallee(ce, cs, cp, cfb, ccls);
  };
  auto find_pure = [&](uint32_t sid) -> const PendingSubprogram* {
    for (const auto& ps : pending_subprograms_) {
      if (ps.id != sid)
        continue;
      if (!ps.decl || ps.decl->is_task || ps.decl->return_type.kind == lang::BaseTypeKind::kVoid)
        return nullptr;
      for (const auto& a : ps.decl->args)
        if (a.dir != lang::PortDir::kInput || !a.unpacked_dims.empty())
          return nullptr;
      return &ps;
    }
    return nullptr;
  };
  auto bind_args = [&](const lang::CallExpr& c, const PendingSubprogram& ps, auto&& ev_arg,
                       SourceLoc cloc) -> std::optional<std::vector<CEPtr>> {
    const auto& fa = ps.decl->args;
    std::vector<CEPtr> out(fa.size());
    size_t pos = 0u;
    for (size_t i = 0u; i < c.args.size(); ++i) {
      const bool named = (i < c.arg_names.size() && !c.arg_names[i].empty());
      size_t sl = named ? fa.size() : pos++;
      if (named)
        for (size_t k = 0u; k < fa.size(); ++k)
          if (fa[k].name == c.arg_names[i])
            sl = k;
      if (sl >= fa.size() || !c.args[i] || !(out[sl] = ev_arg(*c.args[i])))
        return std::nullopt;
    }
    for (size_t k = 0u; k < fa.size(); ++k) {
      if (out[k])
        continue;
      if (!fa[k].default_value)
        return std::nullopt;
      const ScopedActiveLocalFrame clear_fb(nullptr);
      const ScopedPkgCtx dpkg(current_pkg_ctx_, ps.pkg_name);
      auto dv =
          EvalStaticLogic(*fa[k].default_value, ps.scope_idx.value_or(scopes_.size()), nullptr);
      if (!dv || !dv->IsKnown())
        return std::nullopt;
      out[k] = Mk(ir::CConstExpr{std::move(*dv)}, cloc);
    }
    return out;
  };

  const auto root_sid = resolve_sub(*call.callee, sidx, eff_pkg, fb, target_cls);
  const PendingSubprogram* root_ps = root_sid ? find_pure(*root_sid) : nullptr;
  if (!root_ps)
    return std::nullopt;

  auto eval_fn = [&](auto&& self, const PendingSubprogram& ps, std::vector<CEPtr> bound,
                     uint32_t depth) -> std::optional<CEPtr> {
    if (depth >= 16u || !ps.decl || bound.size() != ps.decl->args.size())
      return std::nullopt;
    const lang::SubprogramDecl& decl = *ps.decl;
    const size_t sep = decl.name.rfind("::");
    const std::string fn_bare = (sep != std::string::npos) ? decl.name.substr(sep + 2u) : decl.name;
    const ScopedActiveLocalFrame clear_fb(nullptr);
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, ps.pkg_name);
    const ScopedClassCtx cls_guard(current_class_, ps.owner_class);
    const ScopedScopeState fn_ctx(active_local_imports_, decl.local_imports, block_typedefs_, true);
    for (const lang::TypedefDecl& td : decl.local_typedefs)
      if (!td.name.empty())
        block_typedefs_.insert_or_assign(td.name, ResolveDataTypeFull(td.type, ps.scope_idx));

    const size_t csidx = ps.scope_idx.value_or(scopes_.size());
    PureEnv env;
    PureVT vtypes;
    PureLP lparams;
    auto norm_rt = [&](const lang::DataType& dt) {
      auto rt = ResolveDataTypeFull(dt, ps.scope_idx);
      rt.width = (rt.is_packed && rt.width > 0u) ? rt.width : 32u;
      return rt;
    };
    const lang::ResolvedType ret_rt = norm_rt(decl.return_type);
    const uint32_t rw = ret_rt.width;
    vtypes[fn_bare] = ret_rt;
    for (size_t i = 0u; i < decl.args.size(); ++i) {
      const auto art = norm_rt(decl.args[i].type);
      vtypes[decl.args[i].name] = art;
      env[decl.args[i].name] = FC(std::move(bound[i]), art.width, art.is_signed);
    }

    auto eval_expr = [&](auto&& ev, const lang::Expr& e) -> CEPtr {
      auto e1 = [&](const lang::Expr& sub) { return ev(ev, sub); };
      if (const auto* lit = std::get_if<lang::IntLiteralExpr>(&e.node)) {
        auto p = Logic4::ParseSvLiteral(lit->raw);
        return (p && p->IsKnown()) ? Mk(ir::CConstExpr{std::move(*p)}, e.loc) : nullptr;
      }
      if (const auto* id = std::get_if<lang::IdentExpr>(&e.node)) {
        if (id->package_scope.empty() && id->scope_chain.empty()) {
          if (const auto it = env.find(id->name); it != env.end() && it->second)
            return Cl(it->second);
          if (const auto lp = lparams.find(id->name); lp != lparams.end())
            return Mk(ir::CConstExpr{lp->second}, e.loc);
          if (auto le = TryLowerLocalImportIdent(*id, ps.scope_idx, nullptr, ps.pkg_name, e.loc))
            if (const auto* ce = std::get_if<ir::ConstExpr>(&le->node); ce && ce->value.IsKnown())
              return Mk(ir::CConstExpr{ce->value}, e.loc);
          ClassId w = ps.owner_class;
          for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < class_param_envs_.size();
               w = design_.classes[w.Index()].base_class, ++g)
            if (const auto pit = class_param_envs_[w.Index()].val_params.find(id->name);
                pit != class_param_envs_[w.Index()].val_params.end())
              return Mk(ir::CConstExpr{pit->second}, e.loc);
        }
        if (auto pe = TryLowerPackageConstIdent(*id, ps.scope_idx, ps.pkg_name, e.loc))
          if (const auto* ce = std::get_if<ir::ConstExpr>(&pe->node); ce && ce->value.IsKnown())
            return Mk(ir::CConstExpr{ce->value}, e.loc);
        auto cv = EvalStaticLogic(e, csidx, nullptr);
        return (cv && cv->IsKnown()) ? Mk(ir::CConstExpr{std::move(*cv)}, e.loc) : nullptr;
      }
      if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node); mem && mem->base) {
        std::vector<std::string> tail;
        const lang::Expr* cur = &e;
        while (const auto* m = cur ? std::get_if<lang::MemberExpr>(&cur->node) : nullptr) {
          tail.push_back(m->member);
          cur = m->base.get();
        }
        if (const auto* rid = cur ? std::get_if<lang::IdentExpr>(&cur->node) : nullptr;
            rid && rid->package_scope.empty() && rid->scope_chain.empty()) {
          if (const auto sit = vtypes.find(rid->name);
              sit != vtypes.end() && sit->second.is_packed && !sit->second.struct_fields.empty()) {
            CEPtr bv;
            if (const auto eit = env.find(rid->name); eit != env.end() && eit->second)
              bv = Cl(eit->second);
            else if (const auto lpit = lparams.find(rid->name); lpit != lparams.end())
              bv = Mk(ir::CConstExpr{lpit->second}, e.loc);
            if (bv)
              if (auto sr = CrvPureResolveStructMember(sit->second, tail, std::move(bv), e.loc))
                return sr;
          }
        }
        if (auto cv = EvalStaticLogic(e, csidx, nullptr); cv && cv->IsKnown())
          return Mk(ir::CConstExpr{std::move(*cv)}, e.loc);
        return nullptr;
      }
      if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node);
          u && u->operand && u->op < lang::UnaryOp::kPreInc) {
        auto op = e1(*u->operand);
        return op ? FU(MapConstraintUnaryOp(u->op), std::move(op), e.loc) : nullptr;
      }
      if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node); b && b->lhs && b->rhs) {
        auto l = e1(*b->lhs), r = e1(*b->rhs);
        if (!l || !r)
          return nullptr;
        if (b->op == lang::BinaryOp::kPow) {
          const auto lv = CI64(l), rv = CI64(r);
          if (!lv || !rv || *rv < 0 || *rv > 62)
            return nullptr;
          uint64_t acc = 1u;
          for (int64_t k = 0; k < *rv; ++k)
            acc *= static_cast<uint64_t>(*lv);
          return Mk(ir::CConstExpr{Logic4::FromU64(32u, acc, true)}, e.loc);
        }
        return FB(MapConstraintBinaryOp(b->op), std::move(l), std::move(r), e.loc);
      }
      if (const auto* t = std::get_if<lang::TernaryExpr>(&e.node);
          t && t->cond && t->then_expr && t->else_expr) {
        auto c = e1(*t->cond);
        if (!c)
          return nullptr;
        if (const auto cv = CI64(c))
          return e1(*cv ? *t->then_expr : *t->else_expr);
        auto te = e1(*t->then_expr), ee = e1(*t->else_expr);
        return (te && ee) ? FT(std::move(c), std::move(te), std::move(ee), e.loc) : nullptr;
      }
      if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node); ix && ix->base && ix->index) {
        if (const auto* bid = std::get_if<lang::IdentExpr>(&ix->base->node);
            bid && (!bid->package_scope.empty() || !bid->scope_chain.empty() ||
                    (!env.contains(bid->name) && !lparams.contains(bid->name))))
          if (const auto cel = LookupConstraintConstArray(*bid, ps.scope_idx, nullptr, ps.pkg_name);
              !cel.empty())
            return CrvPureBuildConstArrayMux(cel, e1(*ix->index), e.loc);
        auto be = e1(*ix->base), ie = e1(*ix->index);
        if (!be || !ie)
          return nullptr;
        if (const auto bi = CI64(ie); bi && *bi >= 0)
          return FS(std::move(be), static_cast<uint32_t>(*bi), static_cast<uint32_t>(*bi), e.loc);
        return FS(FB(ir::CBinaryOp::kShr, std::move(be), std::move(ie), e.loc), 0u, 0u, e.loc);
      }
      if (const auto* sl = std::get_if<lang::SliceExpr>(&e.node);
          sl && sl->base && sl->lhs && sl->rhs) {
        auto be = e1(*sl->base);
        const auto lv = CI64(e1(*sl->lhs)), rv = CI64(e1(*sl->rhs));
        if (!be || !lv || !rv || *lv < 0 || *rv < 0)
          return nullptr;
        const auto lu = static_cast<uint32_t>(*lv), ru = static_cast<uint32_t>(*rv);
        const auto [msb, lsb] = ResolveCrvSliceBounds(sl->kind, lu, ru);
        return FS(std::move(be), msb, lsb, e.loc);
      }
      if (const auto* cat = std::get_if<lang::ConcatExpr>(&e.node)) {
        std::vector<CEPtr> els;
        for (const auto& el : cat->elements)
          if (auto ce = el ? e1(*el) : nullptr)
            els.push_back(std::move(ce));
          else
            return nullptr;
        auto r = BuildConstraintConcat(els, e.loc);
        return r ? std::move(*r) : nullptr;
      }
      if (const auto* rep = std::get_if<lang::ReplicateExpr>(&e.node); rep && rep->count) {
        const auto cnt = CI64(e1(*rep->count));
        if (!cnt || *cnt < 0 || *cnt > 64)
          return nullptr;
        std::vector<CEPtr> uels, exp;
        for (const auto& el : rep->elements)
          if (auto ce = el ? e1(*el) : nullptr)
            uels.push_back(std::move(ce));
          else
            return nullptr;
        for (int64_t k = 0; k < *cnt; ++k)
          for (const auto& ue : uels)
            exp.push_back(Cl(ue));
        auto r = BuildConstraintConcat(exp, e.loc);
        return r ? std::move(*r) : nullptr;
      }
      if (const auto* cast = std::get_if<lang::CastExpr>(&e.node); cast && cast->operand)
        return EvalPureCast(
            *cast, e1,
            [&](const lang::DataType& dt) { return ResolveDataTypeFull(dt, ps.scope_idx); }, e.loc);
      if (const auto* ie = std::get_if<lang::InsideExpr>(&e.node); ie && ie->value) {
        auto val = e1(*ie->value);
        if (!val)
          return nullptr;
        ir::CInsideExpr out{.value = std::move(val), .ranges = {}};
        for (const auto& r : ie->ranges) {
          auto lo = r.low ? e1(*r.low) : nullptr, hi = r.high ? e1(*r.high) : nullptr;
          if (!lo || (r.high && !hi))
            return nullptr;
          out.ranges.push_back(
              {std::move(lo), std::move(hi), r.is_tol_plus_minus, r.is_tol_plus_pct});
        }
        return Mk(std::move(out), e.loc);
      }
      if (const auto* nc = std::get_if<lang::CallExpr>(&e.node); nc && nc->callee) {
        auto res_dt = [&](const lang::DataType& dt) {
          return ResolveDataTypeFull(dt, ps.scope_idx);
        };
        auto try_b = [&](const lang::CallExpr& bc) -> std::optional<Logic4> {
          if (auto br = TryLowerBitsCall(bc, ps.scope_idx, nullptr, ps.pkg_name, e.loc); br && *br)
            if (const auto* ce = std::get_if<ir::ConstExpr>(&(**br)->node);
                ce && ce->value.IsKnown())
              return ce->value;
          return std::nullopt;
        };
        if (auto sr = EvalPureSysCall(*nc, e1, res_dt, try_b, e.loc))
          return sr;
        const auto* oc =
            (ps.owner_class.IsValid() && ps.owner_class.Index() < design_.classes.size())
                ? &design_.classes[ps.owner_class.Index()]
                : nullptr;
        if (const auto nsub = resolve_sub(*nc->callee, ps.scope_idx, ps.pkg_name, nullptr, oc))
          if (const auto* nps = find_pure(*nsub))
            if (auto na = bind_args(*nc, *nps, e1, e.loc))
              return self(self, *nps, std::move(*na), depth + 1u).value_or(nullptr);
      }
      return nullptr;
    };

    auto ev_e = [&](const lang::Expr& x) { return eval_expr(eval_expr, x); };
    auto apply_assign = [&](const std::string& nm, std::optional<lang::BinaryOp> comp, CEPtr rhs,
                            SourceLoc aloc) -> bool {
      if (!rhs || (!env.contains(nm) && nm != fn_bare))
        return false;
      if (comp) {
        if (!env.contains(nm) || !env[nm])
          return false;
        rhs = FB(MapConstraintBinaryOp(*comp), Cl(env[nm]), std::move(rhs), aloc);
      }
      if (const auto tit = vtypes.find(nm); tit != vtypes.end())
        rhs = FC(std::move(rhs), tit->second.width, tit->second.is_signed);
      env[nm] = std::move(rhs);
      return true;
    };
    auto assign_lhs = [&](auto&& self_asgn, const lang::Expr* lhs,
                          std::optional<lang::BinaryOp> comp, CEPtr rhs, SourceLoc aloc) -> bool {
      if (!lhs || !rhs)
        return false;
      if (const auto* lid = std::get_if<lang::IdentExpr>(&lhs->node))
        return lid->package_scope.empty() && lid->scope_chain.empty() &&
               apply_assign(lid->name, comp, std::move(rhs), aloc);
      if (const auto* mem = std::get_if<lang::MemberExpr>(&lhs->node); mem && mem->base)
        if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
            bid && bid->package_scope.empty() && bid->scope_chain.empty())
          if (const auto vit = vtypes.find(bid->name); vit != vtypes.end())
            if (const auto eit = env.find(bid->name); eit != env.end())
              if (auto upd = CrvPureUpdateStructMember(vit->second, mem->member, eit->second, comp,
                                                       std::move(rhs), aloc))
                return (env[bid->name] = std::move(upd), true);
      auto update_var_bits = [&](const lang::Expr* base, uint32_t msb, uint32_t lsb) -> bool {
        const auto* bid = base ? std::get_if<lang::IdentExpr>(&base->node) : nullptr;
        if (!bid || !bid->package_scope.empty() || !bid->scope_chain.empty())
          return false;
        const auto vit = vtypes.find(bid->name);
        const auto eit = env.find(bid->name);
        if (vit == vtypes.end() || eit == env.end())
          return false;
        if (auto upd = CrvPureUpdateBitSlice(vit->second, msb, lsb, eit->second, comp,
                                             std::move(rhs), aloc))
          return (env[bid->name] = std::move(upd), true);
        return false;
      };
      if (const auto* ix = std::get_if<lang::IndexExpr>(&lhs->node); ix && ix->base && ix->index)
        if (const auto b = CrvPureCheckedBitIndex(CI64(ev_e(*ix->index))))
          return update_var_bits(ix->base.get(), b->first, b->second);
      if (const auto* sl = std::get_if<lang::SliceExpr>(&lhs->node);
          sl && sl->base && sl->lhs && sl->rhs)
        if (const auto b =
                CrvPureCheckedSliceBounds(sl->kind, CI64(ev_e(*sl->lhs)), CI64(ev_e(*sl->rhs))))
          return update_var_bits(sl->base.get(), b->first, b->second);
      if (const auto* cat = std::get_if<lang::ConcatExpr>(&lhs->node); cat && !comp) {
        const auto total_w = CrvPureValidateConcatLhs(*cat, vtypes);
        if (!total_w)
          return false;
        rhs = FC(std::move(rhs), *total_w, false);
        uint32_t off = 0u;
        for (size_t i = cat->elements.size(); i-- > 0u;) {
          const lang::Expr* el = cat->elements[i].get();
          const uint32_t ew = vtypes.at(std::get<lang::IdentExpr>(el->node).name).width;
          if (!self_asgn(self_asgn, el, std::nullopt, FS(Cl(rhs), off + ew - 1u, off, aloc), aloc))
            return false;
          off += ew;
        }
        return true;
      }
      return false;
    };
    auto do_assign = [&](const lang::Expr* lhs, std::optional<lang::BinaryOp> comp, CEPtr rhs,
                         SourceLoc aloc) {
      return assign_lhs(assign_lhs, lhs, comp, std::move(rhs), aloc);
    };
    auto bind_var = [&](const lang::VarDecl& lv, bool is_for_init = false) -> bool {
      if (!lv.unpacked_dims.empty())
        return false;
      const auto lrt = norm_rt(lv.type);
      if (lv.is_localparam) {
        if (!lv.init)
          return false;
        std::optional<Logic4> val;
        if (auto cv = ev_e(*lv.init))
          if (const auto* ce = std::get_if<ir::CConstExpr>(&cv->node); ce && ce->value.IsKnown())
            val = ce->value;
        if (!val)
          if (auto sl = EvalStaticLogic(*lv.init, csidx, nullptr); sl && sl->IsKnown())
            val = std::move(*sl);
        if (!val)
          return false;
        env.erase(lv.name);
        if (!lrt.struct_fields.empty())
          vtypes[lv.name] = lrt;
        else
          vtypes.erase(lv.name);
        return (lparams[lv.name] = std::move(*val), true);
      }
      if (lv.is_static || (!is_for_init && !decl.is_automatic && !ps.owner_class.IsValid() &&
                           !lv.is_automatic && lv.init))
        return false;
      vtypes[lv.name] = lrt;
      CEPtr iv = lv.init ? ev_e(*lv.init)
                         : Mk(ir::CConstExpr{Logic4::Zero(lrt.width, lrt.is_signed)}, lv.loc);
      return iv ? (env[lv.name] = FC(std::move(iv), lrt.width, lrt.is_signed), true) : false;
    };

    auto exec_stmt = [&](auto&& ex, const lang::Stmt& st, PureRet& rs) -> bool {
      if (rs.definite)
        return true;
      return std::visit(
          [&](const auto& n) -> bool {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, lang::EmptyStmt>)
              return true;
            else if constexpr (std::is_same_v<T, lang::BlockStmt>) {
              const ScopedScopeState blk_ctx(active_local_imports_, n.local_imports,
                                             block_typedefs_, false);
              for (const auto& td : n.local_typedefs)
                if (td && !td->name.empty())
                  block_typedefs_.insert_or_assign(td->name,
                                                   ResolveDataTypeFull(td->type, ps.scope_idx));
              ScopeVarGuard guard(env, vtypes, lparams, n.local_vars);
              for (const auto& lv : n.local_vars)
                if (!bind_var(lv))
                  return false;
              for (const auto& sub : n.stmts) {
                if (sub && !ex(ex, *sub, rs))
                  return false;
                if (rs.definite)
                  break;
              }
              return true;
            } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
              return n.rhs && do_assign(n.lhs.get(), n.compound_op, ev_e(*n.rhs), st.loc);
            } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
              if (!n.expr)
                return true;
              if (const auto* ae = std::get_if<lang::AssignExpr>(&n.expr->node); ae && ae->rhs)
                return do_assign(ae->lhs.get(), ae->compound_op, ev_e(*ae->rhs), st.loc);
              if (const auto* ue = std::get_if<lang::UnaryExpr>(&n.expr->node);
                  ue && ue->operand && ue->op >= lang::UnaryOp::kPreInc)
                return do_assign(
                    ue->operand.get(),
                    (ue->op == lang::UnaryOp::kPreInc || ue->op == lang::UnaryOp::kPostInc)
                        ? lang::BinaryOp::kAdd
                        : lang::BinaryOp::kSub,
                    Mk(ir::CConstExpr{Logic4::FromU64(32u, 1u, true)}, st.loc), st.loc);
              return false;
            } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
              auto rv = n.value ? ev_e(*n.value) : nullptr;
              if (!rv)
                return false;
              if (ret_rt.is_packed && ret_rt.width > 0u)
                rv = FC(std::move(rv), rw, ret_rt.is_signed);
              PureRet hit{std::move(rv), nullptr, true};
              return CombineRet(rs, hit, st.loc), true;
            } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
              auto c = n.cond ? ev_e(*n.cond) : nullptr;
              if (!c)
                return false;
              if (const auto cv = CI64(c))
                return (*cv ? n.then_branch : n.else_branch)
                           ? ex(ex, *(*cv ? n.then_branch : n.else_branch), rs)
                           : true;
              const PureEnv base = env;
              PureRet tr, er, m;
              if (n.then_branch && !ex(ex, *n.then_branch, tr))
                return false;
              PureEnv te = std::move(env);
              env = base;
              if (n.else_branch && !ex(ex, *n.else_branch, er))
                return false;
              PureEnv ee = std::move(env);
              env = base;
              MergeBranch(c, base, te, ee, env, tr, er, m, fn_bare, rw, ret_rt.is_signed, st.loc);
              return CombineRet(rs, m, st.loc), true;
            } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
              const bool is_in = (n.kind == lang::CaseKind::kCaseInside);
              if ((n.kind != lang::CaseKind::kCase && n.kind != lang::CaseKind::kCasez && !is_in) ||
                  !n.selector)
                return false;
              auto sel = ev_e(*n.selector);
              if (!sel)
                return false;
              const lang::CaseItem* def_ci = nullptr;
              const PureEnv base = env;
              std::vector<CEPtr> conds;
              std::vector<PureEnv> aenvs;
              std::vector<PureRet> ars;
              for (const auto& ci : n.items) {
                if (ci.is_default) {
                  def_ci = &ci;
                  continue;
                }
                CEPtr mc;
                for (const auto& p : ci.patterns) {
                  CEPtr pm;
                  if (is_in && p)
                    if (const auto* ie = std::get_if<lang::InsideExpr>(&p->node);
                        ie && !ie->ranges.empty())
                      pm = EvalPureCaseInsideItem(sel, *ie, ev_e, p->loc);
                  if (!pm && (n.kind == lang::CaseKind::kCasez || is_in) && p)
                    pm = CrvPureMatchCasezLit(sel, *p, is_in);
                  if (!pm && p)
                    if (auto pe = ev_e(*p))
                      pm = FB(ir::CBinaryOp::kEq, Cl(sel), std::move(pe), p->loc);
                  if (!pm)
                    return false;
                  mc = mc ? FB(ir::CBinaryOp::kLogOr, std::move(mc), std::move(pm), st.loc)
                          : std::move(pm);
                }
                if (!mc)
                  continue;
                env = base;
                PureRet r;
                if (ci.body && !ex(ex, *ci.body, r))
                  return false;
                conds.push_back(std::move(mc));
                aenvs.push_back(std::move(env));
                ars.push_back(std::move(r));
              }
              env = base;
              PureRet cur_rs;
              if (def_ci && def_ci->body && !ex(ex, *def_ci->body, cur_rs))
                return false;
              PureEnv cur_env = std::move(env);
              for (size_t i = conds.size(); i-- > 0u;) {
                PureEnv nxt = base;
                PureRet m;
                MergeBranch(conds[i], base, aenvs[i], cur_env, nxt, ars[i], cur_rs, m, fn_bare, rw,
                            ret_rt.is_signed, st.loc);
                cur_env = std::move(nxt);
                cur_rs = std::move(m);
              }
              env = std::move(cur_env);
              return CombineRet(rs, cur_rs, st.loc), true;
            } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
              if (!n.cond)
                return false;
              ScopeVarGuard guard(env, vtypes, lparams, n.init_vars);
              for (const auto& iv : n.init_vars)
                if (!bind_var(iv, true))
                  return false;
              for (const auto& is : n.init_stmts)
                if (is && !ex(ex, *is, rs))
                  return false;
              for (uint32_t it = 0u; it < 256u; ++it) {
                const auto cv = CI64(ev_e(*n.cond));
                if (!cv)
                  return false;
                if (*cv == 0)
                  return true;
                if (n.body && !ex(ex, *n.body, rs))
                  return false;
                if (rs.definite)
                  return true;
                for (const auto& ss : n.step_stmts)
                  if (ss && !ex(ex, *ss, rs))
                    return false;
              }
              return CI64(ev_e(*n.cond)) == 0;
            } else {
              return false;
            }
          },
          st.node);
    };

    for (const auto& lv : decl.local_vars)
      if (!bind_var(lv))
        return std::nullopt;
    PureRet rs;
    for (const auto& st : decl.body) {
      if (st && !exec_stmt(exec_stmt, *st, rs))
        return std::nullopt;
      if (rs.definite)
        break;
    }
    if (rs.definite && rs.val)
      return rs.val;
    if (const auto fit = env.find(fn_bare); fit != env.end() && fit->second)
      return rs.guard ? FT(Cl(rs.guard), rs.val, fit->second, loc) : fit->second;
    return std::nullopt;
  };

  ScopedPureDepth depth_guard;
  const size_t saved_caps = captures.size();
  auto actuals = bind_args(
      call, *root_ps,
      [&](const lang::Expr& a) -> CEPtr {
        auto r = LowerConstraintExpr(a, target_cls, adhoc_fields, sidx, fb, pkg_ctx, iter_vars,
                                     captures);
        return r ? std::move(*r) : nullptr;
      },
      loc);
  auto inlined = actuals ? eval_fn(eval_fn, *root_ps, std::move(*actuals), g_crv_pure_inline_depth)
                         : std::nullopt;
  return inlined ? std::optional<Result<CEPtr>>(Result<CEPtr>(std::move(*inlined)))
                 : (captures.resize(saved_caps), std::nullopt);
}

}  // namespace svpp::frontend::detail
