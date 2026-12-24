/**
 * @file lower_crv_func.cpp
 * @brief Pure package/class function symbolic inlining in CRV constraints.
 */
#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept;
ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;
ir::ConstraintExprPtr CloneConstraintExpr(const ir::ConstraintExpr& ce);
Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc);

namespace {

thread_local uint32_t g_crv_pure_inline_depth = 0u;
struct ScopedPureDepth {
  ScopedPureDepth() noexcept { ++g_crv_pure_inline_depth; }
  ~ScopedPureDepth() noexcept { --g_crv_pure_inline_depth; }
};
struct RestoreCls {
  ClassId &s, p;
  ~RestoreCls() noexcept { s = p; }
};
using CEPtr = ir::ConstraintExprPtr;
using PureEnv = std::unordered_map<std::string, CEPtr>;
using PureVT = std::unordered_map<std::string, std::pair<uint32_t, bool>>;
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
    std::optional<std::pair<uint32_t, bool>> vt;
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
      e.vt ? (void)(vtypes[e.name] = *e.vt) : (void)vtypes.erase(e.name);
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

std::optional<int64_t> ConstI64(const CEPtr& e) noexcept {
  const auto* ce = e ? std::get_if<ir::CConstExpr>(&e->node) : nullptr;
  const auto u = (ce && ce->value.IsKnown()) ? ce->value.Resize(64u, ce->value.IsSigned()).ToU64()
                                             : std::nullopt;
  return u ? std::optional<int64_t>(static_cast<int64_t>(*u)) : std::nullopt;
}

CEPtr FoldU(ir::CUnaryOp op, CEPtr opnd, SourceLoc loc) {
  const auto* ce = std::get_if<ir::CConstExpr>(&opnd->node);
  if (ce && ce->value.IsKnown() && ce->value.Width() <= 64u) {
    if (op == ir::CUnaryOp::kPlus)
      return opnd;
    if (const auto u = ce->value.Resize(64u, ce->value.IsSigned()).ToU64()) {
      const uint32_t w = std::max<uint32_t>(1u, ce->value.Width());
      const uint64_t m = (w >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1u), r = *u & m;
      using U = ir::CUnaryOp;
      if (op == U::kMinus || op == U::kBitNot)
        return Mk(ir::CConstExpr{Logic4::FromU64(w, ((op == U::kMinus) ? (~r + 1u) : ~r) & m,
                                                 ce->value.IsSigned())},
                  loc);
      const bool b = (op == U::kLogNot || op == U::kRedNor) ? !r
                     : (op == U::kRedAnd)                   ? (r == m)
                     : (op == U::kRedNand)                  ? (r != m)
                     : (op == U::kRedOr)                    ? (r != 0u)
                     : (op == U::kRedXor)                   ? ((std::popcount(r) & 1) != 0)
                                                            : ((std::popcount(r) & 1) == 0);
      return Mk(ir::CConstExpr{Logic4::FromU64(1u, b, false)}, loc);
    }
  }
  return Mk(ir::CUnaryExpr{op, std::move(opnd)}, loc);
}

CEPtr FoldB(ir::CBinaryOp op, CEPtr lhs, CEPtr rhs, SourceLoc loc) {
  const auto* lc = std::get_if<ir::CConstExpr>(&lhs->node);
  const auto* rc = std::get_if<ir::CConstExpr>(&rhs->node);
  if (lc && rc && lc->value.IsKnown() && rc->value.IsKnown() && lc->value.Width() <= 64u &&
      rc->value.Width() <= 64u) {
    const uint32_t w = std::max(lc->value.Width(), rc->value.Width()), lw = lc->value.Width();
    const bool sgn = lc->value.IsSigned() && rc->value.IsSigned();
    const auto lu = lc->value.Resize(64u, sgn).ToU64(), ru = rc->value.Resize(64u, sgn).ToU64();
    if (lu && ru) {
      const uint64_t a = *lu, b = *ru, lm = (lw >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << lw) - 1u);
      const auto sa = static_cast<int64_t>(a), sb = static_cast<int64_t>(b);
      using O = ir::CBinaryOp;
      if (op >= O::kLogAnd && op <= O::kGe) {
        const bool v = (op == O::kLogAnd)    ? (a && b)
                       : (op == O::kLogOr)   ? (a || b)
                       : (op == O::kImplies) ? (!a || b)
                       : (op == O::kIff)     ? ((a != 0u) == (b != 0u))
                       : (op == O::kEq)      ? (a == b)
                       : (op == O::kNeq)     ? (a != b)
                       : (op == O::kLt)      ? (sgn ? sa < sb : a < b)
                       : (op == O::kLe)      ? (sgn ? sa <= sb : a <= b)
                       : (op == O::kGt)      ? (sgn ? sa > sb : a > b)
                                             : (sgn ? sa >= sb : a >= b);
        return Mk(ir::CConstExpr{Logic4::FromU64(1u, v, false)}, loc);
      }
      if (op >= O::kShl) {
        const auto sl = lc->value.Resize(64u, lc->value.IsSigned()).ToU64();
        const auto sr = rc->value.Resize(64u, false).ToU64();
        if (!sl || !sr)
          return Mk(ir::CBinaryExpr{op, std::move(lhs), std::move(rhs)}, loc);
        const uint64_t sh = *sr;
        const auto ssa = static_cast<int64_t>(*sl);
        const uint64_t v = (op == O::kShl || op == O::kAShl) ? (sh >= 64u ? 0u : (*sl << sh))
                           : (op == O::kAShr && lc->value.IsSigned())
                               ? static_cast<uint64_t>(sh >= 64u ? (ssa < 0 ? -1 : 0) : (ssa >> sh))
                               : (sh >= 64u ? 0u : ((*sl & lm) >> sh));
        return Mk(ir::CConstExpr{Logic4::FromU64(lw, v, lc->value.IsSigned())}, loc);
      }
      if ((op != O::kDiv && op != O::kMod) || b != 0u) {
        const bool md = (sgn && sa == std::numeric_limits<int64_t>::min() && sb == -1);
        const uint64_t v =
            (op == O::kAdd)   ? (a + b)
            : (op == O::kSub) ? (a - b)
            : (op == O::kMul) ? (a * b)
            : (op == O::kDiv)
                ? (md ? static_cast<uint64_t>(sa) : (sgn ? static_cast<uint64_t>(sa / sb) : a / b))
            : (op == O::kMod)    ? (md ? 0u : (sgn ? static_cast<uint64_t>(sa % sb) : a % b))
            : (op == O::kBitAnd) ? (a & b)
            : (op == O::kBitOr)  ? (a | b)
            : (op == O::kBitXor) ? (a ^ b)
                                 : ~(a ^ b);
        return Mk(ir::CConstExpr{Logic4::FromU64(w, v, sgn)}, loc);
      }
    }
  }
  return Mk(ir::CBinaryExpr{op, std::move(lhs), std::move(rhs)}, loc);
}

CEPtr FoldT(CEPtr c, CEPtr t, CEPtr e, SourceLoc loc) {
  if (const auto cv = ConstI64(c))
    return *cv ? std::move(t) : std::move(e);
  return Mk(ir::CTernaryExpr{std::move(c), std::move(t), std::move(e)}, loc);
}

CEPtr FoldSlice(CEPtr base, uint32_t msb, uint32_t lsb, SourceLoc loc) {
  if (msb < lsb)
    std::swap(msb, lsb);
  const uint32_t sw = msb - lsb + 1u;
  if (const auto* ce = std::get_if<ir::CConstExpr>(&base->node); ce && ce->value.IsKnown()) {
    Logic4 out = Logic4::Zero(sw, false);
    for (uint32_t b = 0u; b < sw; ++b)
      out.SetBit(b, (lsb + b < ce->value.Width()) ? ce->value.Bit(lsb + b) : Bit4::kZero);
    return Mk(ir::CConstExpr{std::move(out)}, loc);
  }
  return Mk(ir::CSliceExpr{std::move(base), msb, lsb}, loc);
}

CEPtr CastFor(CEPtr val, uint32_t w, bool sgn) {
  if (!val || w == 0u || w > 128u)
    return val;
  if (const auto* ce = std::get_if<ir::CConstExpr>(&val->node); ce && ce->value.IsKnown())
    return Mk(ir::CConstExpr{ce->value.Resize(w, ce->value.IsSigned()).Resize(w, sgn)}, val->loc);
  if (const auto* cc = std::get_if<ir::CCastExpr>(&val->node);
      cc && cc->target_width == w && cc->target_signed == sgn)
    return val;
  return Mk(ir::CCastExpr{w, sgn, val}, val->loc);
}

CEPtr MatchCasezLit(const CEPtr& sel, const lang::Expr& pat) {
  const auto* lit = std::get_if<lang::IntLiteralExpr>(&pat.node);
  auto lv = lit ? Logic4::ParseSvLiteral(lit->raw) : std::nullopt;
  if (!lv || lv->IsKnown())
    return nullptr;
  const uint32_t pw = std::max<uint32_t>({1u, lv->Width(), InferConstraintExprWidth(*sel)});
  Logic4 msk = Logic4::Zero(pw, false), val = Logic4::Zero(pw, false);
  for (uint32_t b = 0u; b < pw; ++b) {
    const Bit4 bit = (b < lv->Width()) ? lv->Bit(b) : Bit4::kZero;
    if (bit == Bit4::kX)
      return Mk(ir::CConstExpr{Logic4::Zero(1u, false)}, pat.loc);
    if (bit != Bit4::kZ) {
      msk.SetBit(b, Bit4::kOne);
      val.SetBit(b, bit);
    }
  }
  return FoldB(ir::CBinaryOp::kEq,
               FoldB(ir::CBinaryOp::kBitAnd, Cl(sel), Mk(ir::CConstExpr{msk}, pat.loc), pat.loc),
               Mk(ir::CConstExpr{val}, pat.loc), pat.loc);
}

void MergeBranch(const CEPtr& c, const PureEnv& base, PureEnv& te, PureEnv& ee, PureEnv& dst,
                 PureRet& tr, PureRet& er, PureRet& out_r, const std::string& fn, uint32_t rw,
                 bool rsgn, SourceLoc loc) {
  for (const auto& [k, _] : base)
    if (te[k] != ee[k])
      dst[k] = FoldT(Cl(c), Cl(te[k]), Cl(ee[k]), loc);
  if (!base.contains(fn) && (te.contains(fn) || ee.contains(fn))) {
    auto z = Mk(ir::CConstExpr{Logic4::Zero(rw, rsgn)}, loc);
    dst[fn] = FoldT(Cl(c), te.contains(fn) ? te[fn] : z, ee.contains(fn) ? ee[fn] : z, loc);
  }
  out_r.definite = tr.definite && er.definite;
  out_r.val = (tr.val && er.val) ? FoldT(Cl(c), std::move(tr.val), std::move(er.val), loc)
                                 : (tr.val ? std::move(tr.val) : std::move(er.val));
  if (!out_r.definite && (tr.definite || tr.guard || er.definite || er.guard)) {
    auto tg = tr.definite
                  ? Cl(c)
                  : (tr.guard ? FoldB(ir::CBinaryOp::kLogAnd, Cl(c), tr.guard, loc) : nullptr);
    auto nc = FoldU(ir::CUnaryOp::kLogNot, Cl(c), loc);
    auto eg = er.definite ? std::move(nc)
                          : (er.guard ? FoldB(ir::CBinaryOp::kLogAnd, std::move(nc), er.guard, loc)
                                      : nullptr);
    out_r.guard = (tg && eg) ? FoldB(ir::CBinaryOp::kLogOr, std::move(tg), std::move(eg), loc)
                             : (tg ? std::move(tg) : std::move(eg));
  }
}

void CombineRet(PureRet& out, PureRet& in, SourceLoc loc) {
  if (in.val)
    out.val = out.guard ? FoldT(Cl(out.guard), out.val, std::move(in.val), loc) : std::move(in.val);
  if (in.definite) {
    out.guard = nullptr;
    out.definite = true;
  } else if (in.guard) {
    out.guard = out.guard
                    ? FoldB(ir::CBinaryOp::kLogOr, std::move(out.guard), std::move(in.guard), loc)
                    : std::move(in.guard);
  }
}

template <typename EvalFn>
CEPtr EvalPureSysCall(const lang::CallExpr& nc, EvalFn&& ev, SourceLoc loc) {
  const auto* cid = std::get_if<lang::IdentExpr>(&nc.callee->node);
  if (!cid || !cid->package_scope.empty() || !cid->scope_chain.empty() || nc.args.size() != 1u ||
      !nc.args[0])
    return nullptr;
  static constexpr std::pair<std::string_view, ir::CSysFunc> kSys[] = {
      {"$onehot", ir::CSysFunc::kOneHot},       {"$onehot0", ir::CSysFunc::kOneHot0},
      {"$countones", ir::CSysFunc::kCountOnes}, {"$clog2", ir::CSysFunc::kClog2},
      {"$signed", ir::CSysFunc::kSigned},       {"$unsigned", ir::CSysFunc::kUnsigned},
  };
  for (const auto& [fn, k] : kSys)
    if (cid->name == fn) {
      auto a = ev(*nc.args[0]);
      return a ? Mk(ir::CSysFuncExpr{k, std::move(a)}, loc) : nullptr;
    }
  if (cid->name == "$bits")
    if (auto a = ev(*nc.args[0]))
      return Mk(ir::CConstExpr{Logic4::FromU64(32u, InferConstraintExprWidth(*a), true)}, loc);
  return nullptr;
}

template <typename EvalFn, typename ResDtFn>
CEPtr EvalPureCast(const lang::CastExpr& cast, EvalFn&& ev, ResDtFn&& res_dt, SourceLoc loc) {
  auto op = ev(*cast.operand);
  if (!op)
    return nullptr;
  uint32_t tw = 0u;
  std::optional<bool> ts;
  if (cast.target_type == "signed" || cast.target_type == "unsigned") {
    ts = (cast.target_type == "signed");
  } else if (cast.target_type == "int" || cast.target_type == "byte" ||
             cast.target_type == "shortint" || cast.target_type == "longint") {
    tw = (cast.target_type == "byte")       ? 8u
         : (cast.target_type == "shortint") ? 16u
         : (cast.target_type == "longint")  ? 64u
                                            : 32u;
    ts = true;
  } else if (cast.target_data_type) {
    const auto rt = res_dt(*cast.target_data_type);
    tw = std::max<uint32_t>(1u, rt.width);
    ts = rt.is_signed;
  } else if (cast.width_expr) {
    if (const auto wv = ConstI64(ev(*cast.width_expr)); wv && *wv > 0)
      tw = static_cast<uint32_t>(*wv);
  }
  if (const auto* ce = std::get_if<ir::CConstExpr>(&op->node); ce && ce->value.IsKnown()) {
    const uint32_t rw = tw ? tw : ce->value.Width();
    return Mk(ir::CConstExpr{ce->value.Resize(rw, ce->value.IsSigned())
                                 .Resize(rw, ts.value_or(ce->value.IsSigned()))},
              loc);
  }
  return Mk(ir::CCastExpr{tw, ts, std::move(op)}, loc);
}

}  // namespace

std::optional<Result<ir::ConstraintExprPtr>> Lowerer::TryInlinePureConstraintCall(
    const lang::CallExpr& call, const ir::SimClassDef* target_cls,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc) {
  if (g_crv_pure_inline_depth >= 8u || !call.callee)
    return std::nullopt;
  const std::string eff_pkg = !pkg_ctx.empty() ? pkg_ctx
                                               : ((target_cls && target_cls->id.IsValid() &&
                                                   target_cls->id.Index() < class_pkg_by_id_.size())
                                                      ? class_pkg_by_id_[target_cls->id.Index()]
                                                      : current_pkg_ctx_);
  auto resolve_sub = [&](const lang::Expr& ce, std::optional<size_t> cs, const std::string& cp,
                         const LocalFrameBuilder* cfb,
                         const ir::SimClassDef* ccls) -> std::optional<uint32_t> {
    if (const auto* cid = std::get_if<lang::IdentExpr>(&ce.node)) {
      if (!cid->name.empty() && cid->name[0] == '$')
        return std::nullopt;
      if (!cid->scope_chain.empty() || !cid->package_scope.empty()) {
        if (auto s = TryResolveScopedClassMethod(*cid, cs))
          return *s;
      } else {
        if (ccls)
          if (const auto it = ccls->static_methods.find(cid->name);
              it != ccls->static_methods.end())
            return it->second;
        if (cfb)
          if (auto s = TryResolveLocalImportSubprogram(cid->name, cfb))
            return *s;
      }
    }
    auto r = ResolveCallee(ce, cs, cp);
    return r ? std::optional<uint32_t>(*r) : std::nullopt;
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
    if (depth >= 8u || !ps.decl || bound.size() != ps.decl->args.size())
      return std::nullopt;
    const lang::SubprogramDecl& decl = *ps.decl;
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, ps.pkg_name);
    const RestoreCls cls_guard{current_class_, std::exchange(current_class_, ps.owner_class)};

    const size_t csidx = ps.scope_idx.value_or(scopes_.size());
    PureEnv env;
    PureVT vtypes;
    PureLP lparams;
    const lang::ResolvedType ret_rt = ResolveAstTypeQuick(decl.return_type, ps.scope_idx);
    const uint32_t rw = (ret_rt.is_packed && ret_rt.width > 0u) ? ret_rt.width : 32u;
    vtypes[decl.name] = {rw, ret_rt.is_signed};
    for (size_t i = 0u; i < decl.args.size(); ++i) {
      const auto art = ResolveAstTypeQuick(decl.args[i].type, ps.scope_idx);
      const uint32_t aw = (art.is_packed && art.width > 0u) ? art.width : 32u;
      vtypes[decl.args[i].name] = {aw, art.is_signed};
      env[decl.args[i].name] = CastFor(std::move(bound[i]), aw, art.is_signed);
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
          for (ClassId w = ps.owner_class; w.IsValid() && w.Index() < class_param_envs_.size();
               w = design_.classes[w.Index()].base_class)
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
      if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node);
          u && u->operand && u->op < lang::UnaryOp::kPreInc) {
        auto op = e1(*u->operand);
        return op ? FoldU(MapConstraintUnaryOp(u->op), std::move(op), e.loc) : nullptr;
      }
      if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node); b && b->lhs && b->rhs) {
        auto l = e1(*b->lhs), r = e1(*b->rhs);
        if (!l || !r)
          return nullptr;
        if (b->op == lang::BinaryOp::kPow) {
          const auto lv = ConstI64(l), rv = ConstI64(r);
          if (!lv || !rv || *rv < 0 || *rv > 62)
            return nullptr;
          uint64_t acc = 1u;
          for (int64_t k = 0; k < *rv; ++k)
            acc *= static_cast<uint64_t>(*lv);
          return Mk(ir::CConstExpr{Logic4::FromU64(32u, acc, true)}, e.loc);
        }
        return FoldB(MapConstraintBinaryOp(b->op), std::move(l), std::move(r), e.loc);
      }
      if (const auto* t = std::get_if<lang::TernaryExpr>(&e.node);
          t && t->cond && t->then_expr && t->else_expr) {
        auto c = e1(*t->cond);
        if (!c)
          return nullptr;
        if (const auto cv = ConstI64(c))
          return e1(*cv ? *t->then_expr : *t->else_expr);
        auto te = e1(*t->then_expr), ee = e1(*t->else_expr);
        return (te && ee) ? FoldT(std::move(c), std::move(te), std::move(ee), e.loc) : nullptr;
      }
      if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node); ix && ix->base && ix->index) {
        auto be = e1(*ix->base), ie = e1(*ix->index);
        if (!be || !ie)
          return nullptr;
        if (const auto bi = ConstI64(ie); bi && *bi >= 0)
          return FoldSlice(std::move(be), static_cast<uint32_t>(*bi), static_cast<uint32_t>(*bi),
                           e.loc);
        return FoldSlice(FoldB(ir::CBinaryOp::kShr, std::move(be), std::move(ie), e.loc), 0u, 0u,
                         e.loc);
      }
      if (const auto* sl = std::get_if<lang::SliceExpr>(&e.node);
          sl && sl->base && sl->lhs && sl->rhs) {
        auto be = e1(*sl->base);
        const auto lv = ConstI64(e1(*sl->lhs)), rv = ConstI64(e1(*sl->rhs));
        if (!be || !lv || !rv || *lv < 0 || *rv < 0)
          return nullptr;
        const auto lu = static_cast<uint32_t>(*lv), ru = static_cast<uint32_t>(*rv);
        const uint32_t msb =
            (sl->kind == lang::SliceKind::kIndexedPlus) ? (lu + (ru ? ru - 1u : 0u)) : lu;
        const uint32_t lsb = (sl->kind == lang::SliceKind::kIndexedPlus) ? lu
                             : (sl->kind == lang::SliceKind::kIndexedMinus)
                                 ? (lu + 1u >= ru ? lu + 1u - ru : 0u)
                                 : ru;
        return FoldSlice(std::move(be), msb, lsb, e.loc);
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
        const auto cnt = ConstI64(e1(*rep->count));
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
            [&](const lang::DataType& dt) { return ResolveAstTypeQuick(dt, ps.scope_idx); }, e.loc);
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
        if (auto sr = EvalPureSysCall(*nc, e1, e.loc))
          return sr;
        const ir::SimClassDef* owner_cdef =
            (ps.owner_class.IsValid() && ps.owner_class.Index() < design_.classes.size())
                ? &design_.classes[ps.owner_class.Index()]
                : nullptr;
        if (const auto nsub =
                resolve_sub(*nc->callee, ps.scope_idx, ps.pkg_name, nullptr, owner_cdef))
          if (const auto* nps = find_pure(*nsub))
            if (auto na = bind_args(*nc, *nps, e1, e.loc))
              return self(self, *nps, std::move(*na), depth + 1u).value_or(nullptr);
      }
      return nullptr;
    };

    auto apply_assign = [&](const std::string& nm, std::optional<lang::BinaryOp> comp, CEPtr rhs,
                            SourceLoc aloc) -> bool {
      if (!rhs || (!env.contains(nm) && nm != decl.name))
        return false;
      if (comp) {
        if (!env.contains(nm) || !env[nm])
          return false;
        rhs = FoldB(MapConstraintBinaryOp(*comp), Cl(env[nm]), std::move(rhs), aloc);
      }
      if (const auto tit = vtypes.find(nm); tit != vtypes.end())
        rhs = CastFor(std::move(rhs), tit->second.first, tit->second.second);
      env[nm] = std::move(rhs);
      return true;
    };
    auto bind_var = [&](const lang::VarDecl& lv) -> bool {
      if (!lv.unpacked_dims.empty())
        return false;
      if (lv.is_localparam) {
        if (!lv.init)
          return false;
        std::optional<Logic4> val;
        if (auto cv = eval_expr(eval_expr, *lv.init))
          if (const auto* ce = std::get_if<ir::CConstExpr>(&cv->node); ce && ce->value.IsKnown())
            val = ce->value;
        if (!val)
          if (auto sl = EvalStaticLogic(*lv.init, csidx, nullptr); sl && sl->IsKnown())
            val = std::move(*sl);
        return val ? (env.erase(lv.name), vtypes.erase(lv.name), lparams[lv.name] = std::move(*val),
                      true)
                   : false;
      }
      if (lv.is_static ||
          (!decl.is_automatic && !ps.owner_class.IsValid() && !lv.is_automatic && lv.init))
        return false;
      const auto lrt = ResolveAstTypeQuick(lv.type, ps.scope_idx);
      const uint32_t w = (lrt.is_packed && lrt.width > 0u) ? lrt.width : 32u;
      vtypes[lv.name] = {w, lrt.is_signed};
      CEPtr iv = lv.init ? eval_expr(eval_expr, *lv.init)
                         : Mk(ir::CConstExpr{Logic4::Zero(w, lrt.is_signed)}, lv.loc);
      return iv ? (env[lv.name] = CastFor(std::move(iv), w, lrt.is_signed), true) : false;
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
              const auto* lid = n.lhs ? std::get_if<lang::IdentExpr>(&n.lhs->node) : nullptr;
              return lid && n.rhs && lid->package_scope.empty() && lid->scope_chain.empty() &&
                     apply_assign(lid->name, n.compound_op, eval_expr(eval_expr, *n.rhs), st.loc);
            } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
              if (!n.expr)
                return true;
              if (const auto* ae = std::get_if<lang::AssignExpr>(&n.expr->node);
                  ae && ae->lhs && ae->rhs) {
                const auto* lid = std::get_if<lang::IdentExpr>(&ae->lhs->node);
                return lid && lid->package_scope.empty() && lid->scope_chain.empty() &&
                       apply_assign(lid->name, ae->compound_op, eval_expr(eval_expr, *ae->rhs),
                                    st.loc);
              }
              if (const auto* ue = std::get_if<lang::UnaryExpr>(&n.expr->node);
                  ue && ue->operand && ue->op >= lang::UnaryOp::kPreInc) {
                const auto* lid = std::get_if<lang::IdentExpr>(&ue->operand->node);
                const bool inc =
                    (ue->op == lang::UnaryOp::kPreInc || ue->op == lang::UnaryOp::kPostInc);
                return lid && lid->package_scope.empty() && lid->scope_chain.empty() &&
                       apply_assign(lid->name, inc ? lang::BinaryOp::kAdd : lang::BinaryOp::kSub,
                                    Mk(ir::CConstExpr{Logic4::FromU64(32u, 1u, true)}, st.loc),
                                    st.loc);
              }
              return false;
            } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
              auto rv = n.value ? eval_expr(eval_expr, *n.value) : nullptr;
              if (!rv)
                return false;
              if (ret_rt.is_packed && ret_rt.width > 0u)
                rv = CastFor(std::move(rv), rw, ret_rt.is_signed);
              PureRet hit{.val = std::move(rv), .guard = nullptr, .definite = true};
              CombineRet(rs, hit, st.loc);
              return true;
            } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
              auto c = n.cond ? eval_expr(eval_expr, *n.cond) : nullptr;
              if (!c)
                return false;
              if (const auto cv = ConstI64(c)) {
                const auto& br = *cv ? n.then_branch : n.else_branch;
                return br ? ex(ex, *br, rs) : true;
              }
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
              MergeBranch(c, base, te, ee, env, tr, er, m, decl.name, rw, ret_rt.is_signed, st.loc);
              CombineRet(rs, m, st.loc);
              return true;
            } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
              if ((n.kind != lang::CaseKind::kCase && n.kind != lang::CaseKind::kCasez) ||
                  !n.selector)
                return false;
              auto sel = eval_expr(eval_expr, *n.selector);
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
                  CEPtr pm =
                      (n.kind == lang::CaseKind::kCasez && p) ? MatchCasezLit(sel, *p) : nullptr;
                  if (!pm && p)
                    if (auto pe = eval_expr(eval_expr, *p))
                      pm = FoldB(ir::CBinaryOp::kEq, Cl(sel), std::move(pe), p->loc);
                  if (!pm)
                    return false;
                  mc = mc ? FoldB(ir::CBinaryOp::kLogOr, std::move(mc), std::move(pm), st.loc)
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
                MergeBranch(conds[i], base, aenvs[i], cur_env, nxt, ars[i], cur_rs, m, decl.name,
                            rw, ret_rt.is_signed, st.loc);
                cur_env = std::move(nxt);
                cur_rs = std::move(m);
              }
              env = std::move(cur_env);
              CombineRet(rs, cur_rs, st.loc);
              return true;
            } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
              if (!n.cond)
                return false;
              ScopeVarGuard guard(env, vtypes, lparams, n.init_vars);
              for (const auto& iv : n.init_vars)
                if (!bind_var(iv))
                  return false;
              for (const auto& is : n.init_stmts)
                if (is && !ex(ex, *is, rs))
                  return false;
              for (uint32_t it = 0u; it < 64u; ++it) {
                const auto cv = ConstI64(eval_expr(eval_expr, *n.cond));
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
              return ConstI64(eval_expr(eval_expr, *n.cond)) == 0;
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
    if (const auto fit = env.find(decl.name); fit != env.end() && fit->second)
      return rs.guard ? FoldT(Cl(rs.guard), rs.val, fit->second, loc) : fit->second;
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
  if (!inlined)
    return (captures.resize(saved_caps), std::nullopt);
  return Result<CEPtr>(std::move(*inlined));
}

}  // namespace svpp::frontend::detail
