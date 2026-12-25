/**
 * @file lower_crv_func_loop.cpp
 * @brief Runtime-bounded `for`-loop lowering (`ir::CLoopFoldExpr`) and signedness inference for
 *        pure CRV constraint function inlining.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;
ir::ConstraintExprPtr CloneConstraintExpr(const ir::ConstraintExpr& ce);
ir::ConstraintExprPtr CrvPureFoldU(ir::CUnaryOp op, ir::ConstraintExprPtr opnd, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc);
ir::ConstraintExprPtr CrvPureFoldT(ir::ConstraintExprPtr c, ir::ConstraintExprPtr t,
                                   ir::ConstraintExprPtr e, SourceLoc loc);
ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn);

struct CrvPureRet {
  ir::ConstraintExprPtr val, guard;
  bool definite = false;
};

void CrvPureCombineRet(CrvPureRet& out, CrvPureRet& in, SourceLoc loc);

bool InferConstraintExprSigned(const ir::ConstraintExpr& ce) noexcept {
  return std::visit(
      [](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>)
          return n.value.IsSigned();
        else if constexpr (std::is_same_v<T, ir::CVarRefExpr>)
          return n.is_signed;
        else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>)
          return n.elem_signed;
        else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>)
          return true;
        else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>)
          return n.with_expr ? InferConstraintExprSigned(*n.with_expr) : n.elem_signed;
        else if constexpr (std::is_same_v<T, ir::CSliceExpr>)
          return false;
        else if constexpr (std::is_same_v<T, ir::CCastExpr>)
          return n.target_signed.value_or(n.operand ? InferConstraintExprSigned(*n.operand)
                                                    : false);
        else if constexpr (std::is_same_v<T, ir::CUnaryExpr>)
          return (n.op <= ir::CUnaryOp::kBitNot) && n.operand &&
                 InferConstraintExprSigned(*n.operand);
        else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (n.op >= ir::CBinaryOp::kLogAnd && n.op <= ir::CBinaryOp::kGe)
            return false;
          if (n.op >= ir::CBinaryOp::kShl)
            return n.lhs && InferConstraintExprSigned(*n.lhs);
          return n.lhs && n.rhs && InferConstraintExprSigned(*n.lhs) &&
                 InferConstraintExprSigned(*n.rhs);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>)
          return n.then_expr && n.else_expr && InferConstraintExprSigned(*n.then_expr) &&
                 InferConstraintExprSigned(*n.else_expr);
        else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (n.kind == ir::CSysFunc::kSigned || n.kind == ir::CSysFunc::kClog2 ||
              n.kind == ir::CSysFunc::kCountOnes)
            return true;
          return false;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>)
          return n.result_signed;
        else
          return false;
      },
      ce.node);
}

namespace {

using CEPtr = ir::ConstraintExprPtr;
using PureEnv = std::unordered_map<std::string, CEPtr>;
using PureVT = std::unordered_map<std::string, lang::ResolvedType>;

CEPtr Mk(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}

CEPtr Cl(const CEPtr& p) {
  return p ? CloneConstraintExpr(*p) : nullptr;
}

bool IsPlainIdent(const lang::Expr* e, std::string_view name) noexcept {
  const auto* id = e ? std::get_if<lang::IdentExpr>(&e->node) : nullptr;
  return id != nullptr && id->package_scope.empty() && id->scope_chain.empty() && id->name == name;
}

std::optional<std::string> GetPlainIdentName(const lang::Expr* e) {
  const auto* id = e ? std::get_if<lang::IdentExpr>(&e->node) : nullptr;
  if (id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    return id->name;
  }
  return std::nullopt;
}

bool AstExprRefsIdent(const lang::Expr* e, std::string_view name) noexcept {
  if (e == nullptr) {
    return false;
  }
  return std::visit(
      [&](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          return n.package_scope.empty() && n.scope_chain.empty() && n.name == name;
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          return AstExprRefsIdent(n.base.get(), name);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          return AstExprRefsIdent(n.base.get(), name) || AstExprRefsIdent(n.index.get(), name);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          return AstExprRefsIdent(n.base.get(), name) || AstExprRefsIdent(n.lhs.get(), name) ||
                 AstExprRefsIdent(n.rhs.get(), name);
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          return AstExprRefsIdent(n.operand.get(), name);
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          return AstExprRefsIdent(n.lhs.get(), name) || AstExprRefsIdent(n.rhs.get(), name);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          return AstExprRefsIdent(n.cond.get(), name) ||
                 AstExprRefsIdent(n.then_expr.get(), name) ||
                 AstExprRefsIdent(n.else_expr.get(), name);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          return std::ranges::any_of(n.elements, [&](const lang::ExprPtr& el) {
            return AstExprRefsIdent(el.get(), name);
          });
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          return AstExprRefsIdent(n.count.get(), name) ||
                 std::ranges::any_of(n.elements, [&](const lang::ExprPtr& el) {
                   return AstExprRefsIdent(el.get(), name);
                 });
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          return AstExprRefsIdent(n.operand.get(), name) ||
                 AstExprRefsIdent(n.width_expr.get(), name);
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          return AstExprRefsIdent(n.value.get(), name) ||
                 std::ranges::any_of(n.ranges, [&](const lang::InsideRange& r) {
                   return AstExprRefsIdent(r.low.get(), name) ||
                          AstExprRefsIdent(r.high.get(), name);
                 });
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          return AstExprRefsIdent(n.callee.get(), name) ||
                 std::ranges::any_of(
                     n.args,
                     [&](const lang::ExprPtr& a) { return AstExprRefsIdent(a.get(), name); }) ||
                 AstExprRefsIdent(n.array_with_expr.get(), name);
        } else {
          return false;
        }
      },
      e->node);
}

bool ConstraintExprRefsVar(const ir::ConstraintExpr* e, std::string_view name) noexcept {
  if (e == nullptr) {
    return false;
  }
  return std::visit(
      [&](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          return n.name == name;
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          return ConstraintExprRefsVar(n.index.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          return n.item_var != name && n.index_var != name &&
                 ConstraintExprRefsVar(n.with_expr.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          return ConstraintExprRefsVar(n.operand.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          return ConstraintExprRefsVar(n.lhs.get(), name) ||
                 ConstraintExprRefsVar(n.rhs.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return ConstraintExprRefsVar(n.cond.get(), name) ||
                 ConstraintExprRefsVar(n.then_expr.get(), name) ||
                 ConstraintExprRefsVar(n.else_expr.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return ConstraintExprRefsVar(n.base.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return ConstraintExprRefsVar(n.operand.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          return ConstraintExprRefsVar(n.arg.get(), name);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          if (ConstraintExprRefsVar(n.value.get(), name)) {
            return true;
          }
          for (const auto& r : n.ranges) {
            if (ConstraintExprRefsVar(r.low.get(), name) ||
                ConstraintExprRefsVar(r.high.get(), name)) {
              return true;
            }
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          if (ConstraintExprRefsVar(n.init_expr.get(), name) ||
              ConstraintExprRefsVar(n.limit_expr.get(), name) ||
              ConstraintExprRefsVar(n.step_expr.get(), name) ||
              ConstraintExprRefsVar(n.init_acc.get(), name)) {
            return true;
          }
          return n.iter_var != name && n.acc_var != name &&
                 ConstraintExprRefsVar(n.body_expr.get(), name);
        } else {
          return false;
        }
      },
      e->node);
}

CEPtr MakeNegatedStep(CEPtr raw, SourceLoc loc) {
  if (!raw) {
    return nullptr;
  }
  const bool was_signed = InferConstraintExprSigned(*raw);
  CEPtr ext = CrvPureCastFor(std::move(raw), 64u, was_signed);
  if (!was_signed) {
    ext = Mk(ir::CCastExpr{64u, true, std::move(ext)}, loc);
  }
  return CrvPureFoldU(ir::CUnaryOp::kMinus, std::move(ext), loc);
}

CEPtr ParseCanonicalStep(const lang::Stmt& step_stmt, std::string_view iv,
                         const std::function<CEPtr(const lang::Expr&)>& eval_e, SourceLoc loc) {
  auto parse_assign = [&](const lang::Expr* lhs, std::optional<lang::BinaryOp> comp,
                          const lang::Expr* rhs) -> CEPtr {
    if (!IsPlainIdent(lhs, iv) || rhs == nullptr) {
      return nullptr;
    }
    if (comp.has_value()) {
      if (AstExprRefsIdent(rhs, iv)) {
        return nullptr;
      }
      if (*comp == lang::BinaryOp::kAdd) {
        return eval_e(*rhs);
      }
      if (*comp == lang::BinaryOp::kSub) {
        return MakeNegatedStep(eval_e(*rhs), loc);
      }
      return nullptr;
    }
    const auto* bin = std::get_if<lang::BinaryExpr>(&rhs->node);
    if (bin == nullptr || !bin->lhs || !bin->rhs) {
      return nullptr;
    }
    if (bin->op == lang::BinaryOp::kAdd) {
      if (IsPlainIdent(bin->lhs.get(), iv) && !AstExprRefsIdent(bin->rhs.get(), iv)) {
        return eval_e(*bin->rhs);
      }
      if (IsPlainIdent(bin->rhs.get(), iv) && !AstExprRefsIdent(bin->lhs.get(), iv)) {
        return eval_e(*bin->lhs);
      }
      return nullptr;
    }
    if (bin->op == lang::BinaryOp::kSub && IsPlainIdent(bin->lhs.get(), iv) &&
        !AstExprRefsIdent(bin->rhs.get(), iv)) {
      return MakeNegatedStep(eval_e(*bin->rhs), loc);
    }
    return nullptr;
  };

  if (const auto* as = std::get_if<lang::AssignStmt>(&step_stmt.node)) {
    return parse_assign(as->lhs.get(), as->compound_op, as->rhs.get());
  }
  if (const auto* es = std::get_if<lang::ExprStmt>(&step_stmt.node); es != nullptr && es->expr) {
    if (const auto* ae = std::get_if<lang::AssignExpr>(&es->expr->node)) {
      return parse_assign(ae->lhs.get(), ae->compound_op, ae->rhs.get());
    }
    if (const auto* ue = std::get_if<lang::UnaryExpr>(&es->expr->node);
        ue != nullptr && ue->operand && IsPlainIdent(ue->operand.get(), iv)) {
      if (ue->op == lang::UnaryOp::kPreInc || ue->op == lang::UnaryOp::kPostInc) {
        return Mk(ir::CConstExpr{Logic4::FromI64(32u, 1, true)}, loc);
      }
      if (ue->op == lang::UnaryOp::kPreDec || ue->op == lang::UnaryOp::kPostDec) {
        return Mk(ir::CConstExpr{Logic4::FromI64(32u, -1, true)}, loc);
      }
    }
  }
  return nullptr;
}

std::optional<std::pair<ir::CBinaryOp, const lang::Expr*>> ParseCanonicalCond(
    const lang::Expr& cond, std::string_view iv) noexcept {
  const auto* bin = std::get_if<lang::BinaryExpr>(&cond.node);
  if (bin == nullptr || !bin->lhs || !bin->rhs) {
    return std::nullopt;
  }
  const ir::CBinaryOp mapped = MapConstraintBinaryOp(bin->op);
  if (mapped != ir::CBinaryOp::kLt && mapped != ir::CBinaryOp::kLe &&
      mapped != ir::CBinaryOp::kGt && mapped != ir::CBinaryOp::kGe &&
      mapped != ir::CBinaryOp::kNeq) {
    return std::nullopt;
  }
  if (IsPlainIdent(bin->lhs.get(), iv) && !AstExprRefsIdent(bin->rhs.get(), iv)) {
    return std::make_pair(mapped, bin->rhs.get());
  }
  if (IsPlainIdent(bin->rhs.get(), iv) && !AstExprRefsIdent(bin->lhs.get(), iv)) {
    const ir::CBinaryOp flipped = (mapped == ir::CBinaryOp::kLt)   ? ir::CBinaryOp::kGt
                                  : (mapped == ir::CBinaryOp::kLe) ? ir::CBinaryOp::kGe
                                  : (mapped == ir::CBinaryOp::kGt) ? ir::CBinaryOp::kLt
                                  : (mapped == ir::CBinaryOp::kGe) ? ir::CBinaryOp::kLe
                                                                   : ir::CBinaryOp::kNeq;
    return std::make_pair(flipped, bin->lhs.get());
  }
  return std::nullopt;
}

}  // namespace

bool TryLowerRuntimeBoundedCrvForLoop(
    const lang::ForStmt& n, SourceLoc loc, PureEnv& env, const PureVT& vtypes,
    const lang::ResolvedType& ret_rt, const std::function<CEPtr(const lang::Expr&)>& eval_e,
    const std::function<bool(const lang::Stmt&, CrvPureRet&)>& exec_stmt, CrvPureRet& rs,
    uint32_t& loop_seq) {
  if (!n.cond || n.step_stmts.size() != 1u || !n.step_stmts[0]) {
    return false;
  }
  std::string iv;
  bool iv_survives = false;
  if (n.init_vars.size() == 1u && n.init_stmts.empty()) {
    iv = n.init_vars[0].name;
  } else if (n.init_vars.empty() && n.init_stmts.size() == 1u && n.init_stmts[0]) {
    std::optional<std::string> nm;
    if (const auto* as = std::get_if<lang::AssignStmt>(&n.init_stmts[0]->node);
        as != nullptr && !as->compound_op.has_value()) {
      nm = GetPlainIdentName(as->lhs.get());
    } else if (const auto* es = std::get_if<lang::ExprStmt>(&n.init_stmts[0]->node);
               es != nullptr && es->expr) {
      if (const auto* ae = std::get_if<lang::AssignExpr>(&es->expr->node);
          ae != nullptr && !ae->compound_op.has_value()) {
        nm = GetPlainIdentName(ae->lhs.get());
      }
    }
    if (!nm.has_value()) {
      return false;
    }
    iv = std::move(*nm);
    iv_survives = true;
  } else {
    return false;
  }

  const auto iv_eit = env.find(iv);
  const auto iv_vit = vtypes.find(iv);
  if (iv_eit == env.end() || !iv_eit->second || iv_vit == vtypes.end() ||
      !iv_vit->second.is_packed || iv_vit->second.width == 0u || iv_vit->second.width > 64u) {
    return false;
  }
  const lang::ResolvedType iv_rt = iv_vit->second;
  const CEPtr init_expr = Cl(iv_eit->second);

  const auto parsed_cond = ParseCanonicalCond(*n.cond, iv);
  if (!parsed_cond.has_value()) {
    return false;
  }
  const ir::CBinaryOp cond_op = parsed_cond->first;
  const CEPtr limit_expr = eval_e(*parsed_cond->second);
  const CEPtr step_expr = ParseCanonicalStep(*n.step_stmts[0], iv, eval_e, loc);
  if (!limit_expr || !step_expr) {
    return false;
  }

  const bool cond_signed = iv_rt.is_signed && InferConstraintExprSigned(*limit_expr);
  const uint32_t cmp_width =
      std::clamp(std::max(iv_rt.width, InferConstraintExprWidth(*limit_expr)), 1u, 64u);

  const std::string iter_var = fmt::format("__crv_for_k_{}", loop_seq++);
  const CEPtr iter_ref = Mk(ir::CVarRefExpr{iter_var, iv_rt.width, iv_rt.is_signed}, loc);
  env[iv] = iter_ref;
  const PureEnv pre_env = env;

  CrvPureRet body_ret;
  if (n.body && !exec_stmt(*n.body, body_ret)) {
    env = pre_env;
    return false;
  }
  if (env.find(iv) == env.end() || env[iv] != iter_ref) {
    env = pre_env;
    return false;
  }

  std::vector<std::string> mutated_vars;
  for (const auto& [k, v] : env) {
    if (k == iv) {
      continue;
    }
    const auto pit = pre_env.find(k);
    if (pit == pre_env.end() || pit->second != v) {
      mutated_vars.push_back(k);
    }
  }

  auto make_fold = [&](std::string acc_var, uint32_t res_w, bool res_s, bool rev, CEPtr init_acc,
                       CEPtr body_expr) -> CEPtr {
    return Mk(
        ir::CLoopFoldExpr{
            .iter_var = iter_var,
            .iter_width = iv_rt.width,
            .iter_signed = iv_rt.is_signed,
            .init_expr = Cl(init_expr),
            .limit_expr = Cl(limit_expr),
            .cond_op = cond_op,
            .cond_signed = cond_signed,
            .cmp_width = cmp_width,
            .step_expr = Cl(step_expr),
            .acc_var = std::move(acc_var),
            .result_width = res_w,
            .result_signed = res_s,
            .reverse_fold = rev,
            .init_acc = std::move(init_acc),
            .body_expr = std::move(body_expr),
            .max_iters = 1024u,
        },
        loc);
  };

  const bool has_ret = body_ret.definite || (body_ret.guard != nullptr);
  if (mutated_vars.empty() && has_ret) {
    if (!body_ret.val) {
      env = pre_env;
      return false;
    }
    CEPtr hit_cond = body_ret.definite ? Mk(ir::CConstExpr{Logic4::FromU64(1u, 1u, false)}, loc)
                                       : body_ret.guard;
    const std::string acc_g = fmt::format("__crv_for_g_{}", loop_seq++);
    CrvPureRet loop_ret;
    loop_ret.guard =
        make_fold(acc_g, 1u, false, false, Mk(ir::CConstExpr{Logic4::Zero(1u, false)}, loc),
                  CrvPureFoldB(ir::CBinaryOp::kLogOr, Mk(ir::CVarRefExpr{acc_g, 1u, false}, loc),
                               Cl(hit_cond), loc));
    if (!ConstraintExprRefsVar(body_ret.val.get(), iter_var)) {
      loop_ret.val = body_ret.val;
    } else {
      const std::string acc_v = fmt::format("__crv_for_v_{}", loop_seq++);
      const uint32_t rw = std::max<uint32_t>(1u, ret_rt.width);
      loop_ret.val =
          make_fold(acc_v, rw, ret_rt.is_signed, true,
                    Mk(ir::CConstExpr{Logic4::Zero(rw, ret_rt.is_signed)}, loc),
                    CrvPureFoldT(Cl(hit_cond), body_ret.val,
                                 Mk(ir::CVarRefExpr{acc_v, rw, ret_rt.is_signed}, loc), loc));
    }
    CrvPureCombineRet(rs, loop_ret, loc);
    env = pre_env;
  } else if (mutated_vars.size() == 1u && !has_ret) {
    const std::string acc_name = mutated_vars[0];
    const auto avit = vtypes.find(acc_name);
    if (avit == vtypes.end() || !avit->second.is_packed || avit->second.width == 0u ||
        avit->second.width > 4096u) {
      env = pre_env;
      return false;
    }
    const uint32_t acc_w = avit->second.width;
    const bool acc_s = avit->second.is_signed;
    CEPtr init_acc = (pre_env.contains(acc_name) && pre_env.at(acc_name))
                         ? Cl(pre_env.at(acc_name))
                         : Mk(ir::CConstExpr{Logic4::Zero(acc_w, acc_s)}, loc);
    const std::string acc_var = fmt::format("__crv_for_a_{}", loop_seq++);
    env = pre_env;
    env[acc_name] = Mk(ir::CVarRefExpr{acc_var, acc_w, acc_s}, loc);
    const PureEnv step_base = env;
    CrvPureRet check_ret;
    if (n.body && !exec_stmt(*n.body, check_ret)) {
      env = pre_env;
      return false;
    }
    if (check_ret.definite || check_ret.guard != nullptr || env.find(iv) == env.end() ||
        env[iv] != iter_ref || !env.contains(acc_name) || !env[acc_name]) {
      env = pre_env;
      return false;
    }
    for (const auto& [k, v] : env) {
      if (k == iv || k == acc_name) {
        continue;
      }
      const auto sit = step_base.find(k);
      if (sit == step_base.end() || sit->second != v) {
        env = pre_env;
        return false;
      }
    }
    CEPtr step_body = env[acc_name];
    env = pre_env;
    env[acc_name] =
        make_fold(acc_var, acc_w, acc_s, false, std::move(init_acc), std::move(step_body));
  } else if (mutated_vars.empty() && !has_ret) {
    env = pre_env;
  } else {
    env = pre_env;
    return false;
  }

  if (iv_survives) {
    const std::string iv_acc = fmt::format("__crv_for_iv_{}", loop_seq++);
    CEPtr iv_step = CrvPureCastFor(
        CrvPureFoldB(ir::CBinaryOp::kAdd,
                     Mk(ir::CVarRefExpr{iter_var, iv_rt.width, iv_rt.is_signed}, loc),
                     Cl(step_expr), loc),
        iv_rt.width, iv_rt.is_signed);
    env[iv] =
        make_fold(iv_acc, iv_rt.width, iv_rt.is_signed, false, Cl(init_expr), std::move(iv_step));
  }
  return true;
}

}  // namespace svpp::frontend::detail
