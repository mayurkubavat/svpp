#include "elab_eval.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

namespace svpp::lang::detail {

namespace {

uint32_t Clog2U64(uint64_t v) noexcept {
  if (v <= 1u) {
    return 0u;
  }
  uint64_t x = v - 1u;
  uint32_t bits = 0;
  while (x > 0u) {
    x >>= 1u;
    ++bits;
  }
  return bits;
}

std::vector<std::string> SuggestConstIdent(std::string_view needle, const ElabScopeEnv& env) {
  std::vector<std::string_view> cands;
  cands.reserve(env.params.size() + env.enums.size());
  for (const auto& [k, _] : env.params) {
    cands.push_back(k);
  }
  for (const auto& [k, _] : env.enums) {
    cands.push_back(k);
  }
  return DidYouMean(needle, cands);
}

// IEEE 1800-2023 §5.9: string literal in an integral context packs big-endian 8 bits/char.
Logic4 PackStringLiteralToLogic4(std::string_view s) {
  if (s.empty()) {
    return Logic4::Zero(8u, false);
  }
  const auto width = static_cast<uint32_t>(s.size() * 8u);
  Logic4 out = Logic4::Zero(width, false);
  for (size_t i = 0; i < s.size(); ++i) {
    const auto ch = static_cast<uint32_t>(static_cast<uint8_t>(s[i]));
    const auto byte_lsb = static_cast<uint32_t>((s.size() - 1u - i) * 8u);
    for (uint32_t b = 0; b < 8u; ++b) {
      out.SetBit(byte_lsb + b, ((ch >> b) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
    }
  }
  return out;
}

Result<Logic4> ExpectLogicConst(Result<ConstValue> res, SourceLoc loc) {
  SVPP_ASSIGN_OR_RETURN(ConstValue cv, std::move(res));
  if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    return std::move(*lv);
  }
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return PackStringLiteralToLogic4(*sv);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "expected integer constant expression", loc));
}

}  // namespace

Result<int64_t> EvalElabConstI64(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  SVPP_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(EvalElabConst(e, env, pkg_envs), e.loc));
  const auto wide = lv.Resize(64, lv.IsSigned()).ToU64();
  if (!wide.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant expression contains X/Z", e.loc));
  }
  return static_cast<int64_t>(*wide);
}

Result<ConstValue> EvalTypedParamElab(
    const ParamDecl& param, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::function<Result<ResolvedType>(const DataType&)>& resolve_type) {
  const bool has_explicit_type = !param.type.packed_dims.empty() ||
                                 param.type.kind != BaseTypeKind::kLogic || param.type.is_signed ||
                                 param.type.explicit_unsigned;
  std::optional<ResolvedType> target_rt;
  std::optional<uint32_t> ctx_w;
  if (has_explicit_type && param.type.kind != BaseTypeKind::kString &&
      param.type.kind != BaseTypeKind::kReal) {
    if (auto rt = resolve_type(param.type); rt.has_value()) {
      ctx_w = rt->width;
      target_rt = std::move(*rt);
    }
  }
  SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*param.default_value, env, pkg_envs, ctx_w));
  if (target_rt.has_value()) {
    if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
      cv = PackStringLiteralToLogic4(*sv);
    }
    if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      Logic4 sized = lv->Resize(target_rt->width, lv->IsSigned())
                         .Resize(target_rt->width, target_rt->is_signed);
      if (!target_rt->four_state) {
        sized = sized.ToTwoState();
      }
      cv = std::move(sized);
    }
  }
  return cv;
}

Result<ConstValue> EvalElabConst(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                 std::optional<uint32_t> ctx_width,
                                 std::optional<bool> ctx_signed) {
  return std::visit(
      [&](const auto& node) -> Result<ConstValue> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          Bit4 fb = Bit4::kZero;
          if (IsUnsizedFillRaw(node.raw, fb)) {
            return ConstValue{FillConstBits(ctx_width.value_or(1u), fb, false)};
          }
          auto parsed = Logic4::ParseSvLiteral(node.raw);
          if (!parsed.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                fmt::format("invalid SystemVerilog integer literal '{}'", node.raw), e.loc));
          }
          return ConstValue{std::move(*parsed)};
        } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
          return ConstValue{node.value};
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          const ElabScopeEnv* lookup = &env;
          if (!node.package_scope.empty()) {
            const auto pit = pkg_envs.find(node.package_scope);
            if (pit != pkg_envs.end()) {
              lookup = &pit->second;
            }
          }
          if (const auto pit = lookup->params.find(node.name); pit != lookup->params.end()) {
            return pit->second;
          }
          if (const auto eit = lookup->enums.find(node.name); eit != lookup->enums.end()) {
            return ConstValue{eit->second};
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("unknown constant identifier '{}'", node.name), e.loc)
                  .WithSuggestions(SuggestConstIdent(node.name, *lookup)));
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          const bool ctx_det = (node.op == UnaryOp::kPlus || node.op == UnaryOp::kMinus ||
                                node.op == UnaryOp::kBitNot);
          if (ctx_det) {
            const ConstTypeInfo oi = InferConstType(*node.operand, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            SVPP_ASSIGN_OR_RETURN(
                Logic4 v,
                ExpectLogicConst(EvalElabConst(*node.operand, env, pkg_envs, w, sg), e.loc));
            const uint32_t eff_w = std::max(w, v.Width());
            return ConstValue{EvalConstUnaryLogic(node.op, v.Resize(eff_w, sg))};
          }
          SVPP_ASSIGN_OR_RETURN(
              Logic4 v, ExpectLogicConst(EvalElabConst(*node.operand, env, pkg_envs), e.loc));
          return ConstValue{EvalConstUnaryLogic(node.op, v)};
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          const bool is_logical = (node.op == BinaryOp::kLogAnd || node.op == BinaryOp::kLogOr ||
                                   node.op == BinaryOp::kImplies || node.op == BinaryOp::kIff);
          const bool is_cmp = (node.op == BinaryOp::kEq || node.op == BinaryOp::kNeq ||
                               node.op == BinaryOp::kCaseEq || node.op == BinaryOp::kCaseNeq ||
                               node.op == BinaryOp::kWildEq || node.op == BinaryOp::kWildNeq ||
                               node.op == BinaryOp::kLt || node.op == BinaryOp::kLe ||
                               node.op == BinaryOp::kGt || node.op == BinaryOp::kGe);
          const bool is_shift_or_pow = (node.op == BinaryOp::kShl || node.op == BinaryOp::kShr ||
                                        node.op == BinaryOp::kAShl || node.op == BinaryOp::kAShr ||
                                        node.op == BinaryOp::kPow);
          if (is_logical) {
            SVPP_ASSIGN_OR_RETURN(Logic4 a,
                                  ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs), e.loc));
            SVPP_ASSIGN_OR_RETURN(Logic4 b,
                                  ExpectLogicConst(EvalElabConst(*node.rhs, env, pkg_envs), e.loc));
            return ConstValue{EvalConstBinaryLogic(node.op, a, b)};
          }
          if (is_shift_or_pow) {
            const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            SVPP_ASSIGN_OR_RETURN(
                Logic4 a, ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs, w, sg), e.loc));
            SVPP_ASSIGN_OR_RETURN(Logic4 b,
                                  ExpectLogicConst(EvalElabConst(*node.rhs, env, pkg_envs), e.loc));
            const uint32_t eff_w = std::max(w, a.Width());
            return ConstValue{EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b)};
          }
          const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
          const ConstTypeInfo ri = InferConstType(*node.rhs, env, pkg_envs);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          SVPP_ASSIGN_OR_RETURN(ConstValue lhs_cv, EvalElabConst(*node.lhs, env, pkg_envs, w, sg));
          SVPP_ASSIGN_OR_RETURN(ConstValue rhs_cv, EvalElabConst(*node.rhs, env, pkg_envs, w, sg));
          if (is_cmp) {
            const auto* ls = std::get_if<std::string>(&lhs_cv);
            const auto* rs = std::get_if<std::string>(&rhs_cv);
            if (ls != nullptr && rs != nullptr) {
              bool res = false;
              switch (node.op) {
                case BinaryOp::kEq:
                case BinaryOp::kCaseEq:
                case BinaryOp::kWildEq:
                  res = (*ls == *rs);
                  break;
                case BinaryOp::kNeq:
                case BinaryOp::kCaseNeq:
                case BinaryOp::kWildNeq:
                  res = (*ls != *rs);
                  break;
                case BinaryOp::kLt:
                  res = (*ls < *rs);
                  break;
                case BinaryOp::kLe:
                  res = (*ls <= *rs);
                  break;
                case BinaryOp::kGt:
                  res = (*ls > *rs);
                  break;
                case BinaryOp::kGe:
                  res = (*ls >= *rs);
                  break;
                default:
                  break;
              }
              return ConstValue{Logic4::FromU64(1u, res ? 1u : 0u, false)};
            }
          }
          SVPP_ASSIGN_OR_RETURN(Logic4 a, ExpectLogicConst(std::move(lhs_cv), e.loc));
          SVPP_ASSIGN_OR_RETURN(Logic4 b, ExpectLogicConst(std::move(rhs_cv), e.loc));
          const uint32_t eff_w = std::max({w, a.Width(), b.Width()});
          return ConstValue{
              EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b.Resize(eff_w, sg))};
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(Logic4 c,
                                ExpectLogicConst(EvalElabConst(*node.cond, env, pkg_envs), e.loc));
          const ConstTypeInfo ti = InferConstType(*node.then_expr, env, pkg_envs);
          const ConstTypeInfo ei = InferConstType(*node.else_expr, env, pkg_envs);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (c.IsTrue() || c.IsKnown()) {
            SVPP_ASSIGN_OR_RETURN(ConstValue res,
                                  EvalElabConst(c.IsTrue() ? *node.then_expr : *node.else_expr, env,
                                                pkg_envs, w, sg));
            if (auto* lv = std::get_if<Logic4>(&res); lv != nullptr) {
              *lv = lv->Resize(std::max(w, lv->Width()), sg);
            }
            return res;
          }
          SVPP_ASSIGN_OR_RETURN(
              Logic4 tv,
              ExpectLogicConst(EvalElabConst(*node.then_expr, env, pkg_envs, w, sg), e.loc));
          SVPP_ASSIGN_OR_RETURN(
              Logic4 ev,
              ExpectLogicConst(EvalElabConst(*node.else_expr, env, pkg_envs, w, sg), e.loc));
          const uint32_t eff_w = std::max({w, tv.Width(), ev.Width()});
          const Logic4 st = tv.Resize(eff_w, sg);
          const Logic4 se = ev.Resize(eff_w, sg);
          Logic4 out(eff_w, sg);
          for (uint32_t b = 0; b < eff_w; ++b) {
            const Bit4 bt = st.Bit(b);
            const Bit4 be = se.Bit(b);
            out.SetBit(b, (bt == be && (bt == Bit4::kZero || bt == Bit4::kOne)) ? bt : Bit4::kX);
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          std::vector<Logic4> parts;
          uint32_t total_w = 0;
          for (const ExprPtr& el : node.elements) {
            if (const auto* rep = std::get_if<ReplicateExpr>(&el->node); rep != nullptr) {
              SVPP_ASSIGN_OR_RETURN(const int64_t cnt,
                                    EvalElabConstI64(*rep->count, env, pkg_envs));
              if (cnt <= 0) {
                continue;
              }
            }
            SVPP_ASSIGN_OR_RETURN(Logic4 pv,
                                  ExpectLogicConst(EvalElabConst(*el, env, pkg_envs), el->loc));
            total_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          Logic4 out(std::max<uint32_t>(1u, total_w), false);
          uint32_t cursor = total_w;
          for (const Logic4& pv : parts) {
            cursor -= pv.Width();
            for (uint32_t b = 0; b < pv.Width(); ++b) {
              out.SetBit(cursor + b, pv.Bit(b));
            }
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          SVPP_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*node.count, env, pkg_envs));
          std::vector<Logic4> parts;
          uint32_t unit_w = 0;
          for (const ExprPtr& el : node.elements) {
            SVPP_ASSIGN_OR_RETURN(Logic4 pv,
                                  ExpectLogicConst(EvalElabConst(*el, env, pkg_envs), el->loc));
            unit_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          const uint32_t n = static_cast<uint32_t>(std::max<int64_t>(0, cnt));
          const uint32_t total_w = std::max<uint32_t>(1u, unit_w * n);
          Logic4 out(total_w, false);
          uint32_t cursor = unit_w * n;
          for (uint32_t rep = 0; rep < n; ++rep) {
            for (const Logic4& pv : parts) {
              cursor -= pv.Width();
              for (uint32_t b = 0; b < pv.Width(); ++b) {
                out.SetBit(cursor + b, pv.Bit(b));
              }
            }
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          SVPP_ASSIGN_OR_RETURN(const int64_t idx, EvalElabConstI64(*node.index, env, pkg_envs));
          if (const auto* bid = std::get_if<IdentExpr>(&node.base->node); bid != nullptr) {
            const ElabScopeEnv* lookup = &env;
            if (!bid->package_scope.empty()) {
              if (const auto pit = pkg_envs.find(bid->package_scope); pit != pkg_envs.end()) {
                lookup = &pit->second;
              }
            }
            if (const auto ait = lookup->array_params.find(bid->name);
                ait != lookup->array_params.end()) {
              if (idx >= 0 && static_cast<size_t>(idx) < ait->second.size()) {
                return ait->second[static_cast<size_t>(idx)];
              }
              return ConstValue{Logic4::Zero(32, false)};
            }
          }
          SVPP_ASSIGN_OR_RETURN(Logic4 base,
                                ExpectLogicConst(EvalElabConst(*node.base, env, pkg_envs), e.loc));
          if (idx < 0 || std::cmp_greater_equal(idx, base.Width())) {
            return ConstValue{Logic4::AllX(1, false)};
          }
          return ConstValue{Bit1Const(base.Bit(static_cast<uint32_t>(idx)))};
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          SVPP_ASSIGN_OR_RETURN(Logic4 base,
                                ExpectLogicConst(EvalElabConst(*node.base, env, pkg_envs), e.loc));
          int64_t lsb = 0;
          uint32_t width = 1;
          if (node.kind == SliceKind::kConstRange) {
            SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*node.lhs, env, pkg_envs));
            SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*node.rhs, env, pkg_envs));
            width = static_cast<uint32_t>(std::abs(hi - lo) + 1);
            lsb = std::min(hi, lo);
          } else {
            SVPP_ASSIGN_OR_RETURN(const int64_t start, EvalElabConstI64(*node.lhs, env, pkg_envs));
            SVPP_ASSIGN_OR_RETURN(const int64_t w_i64, EvalElabConstI64(*node.rhs, env, pkg_envs));
            width = static_cast<uint32_t>(std::max<int64_t>(1, w_i64));
            lsb = (node.kind == SliceKind::kIndexedMinus)
                      ? (start - static_cast<int64_t>(width) + 1)
                      : start;
          }
          Logic4 out(width, false);
          for (uint32_t i = 0; i < width; ++i) {
            const int64_t bit = lsb + static_cast<int64_t>(i);
            out.SetBit(i, (bit < 0 || std::cmp_greater_equal(bit, base.Width()))
                              ? Bit4::kX
                              : base.Bit(static_cast<uint32_t>(bit)));
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.callee->node); id != nullptr) {
            if (id->name == "$signed" && node.args.size() == 1) {
              SVPP_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{v.Resize(v.Width(), true)};
            }
            if (id->name == "$unsigned" && node.args.size() == 1) {
              SVPP_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{v.Resize(v.Width(), false)};
            }
            if (id->name == "$clog2" && node.args.size() == 1) {
              SVPP_ASSIGN_OR_RETURN(const int64_t v,
                                    EvalElabConstI64(*node.args[0], env, pkg_envs));
              const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
              return ConstValue{Logic4::FromU64(32, res, true)};
            }
            if (id->name == "$bits" && node.args.size() == 1 && node.args[0] != nullptr) {
              if (const auto* ta = std::get_if<TypeArgExpr>(&node.args[0]->node);
                  ta != nullptr && ta->type != nullptr) {
                SVPP_ASSIGN_OR_RETURN(const uint32_t w,
                                      EvalTypeBitWidthElab(*ta->type, env, pkg_envs));
                return ConstValue{Logic4::FromU64(32, w, true)};
              }
              if (const auto* tid = std::get_if<IdentExpr>(&node.args[0]->node); tid != nullptr) {
                const ElabScopeEnv* lookup = &env;
                if (!tid->package_scope.empty()) {
                  if (const auto pit = pkg_envs.find(tid->package_scope); pit != pkg_envs.end()) {
                    lookup = &pit->second;
                  }
                }
                if (const auto tit = lookup->typedefs.find(tid->name);
                    tit != lookup->typedefs.end()) {
                  return ConstValue{Logic4::FromU64(32, tit->second.width, true)};
                }
                if (const auto pit = lookup->params.find(tid->name); pit != lookup->params.end()) {
                  if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
                    return ConstValue{Logic4::FromU64(32, lv->Width(), true)};
                  }
                }
              }
              return ConstValue{Logic4::FromU64(32, 32, true)};
            }
            return EvalElabConstFuncCall(node, *id, env, pkg_envs, e.loc);
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported function call in constant expression", e.loc));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          std::optional<uint32_t> target_w;
          std::optional<bool> target_sg;
          bool to_two_state = false;
          if (node.target_type == "signed") {
            target_sg = true;
          } else if (node.target_type == "unsigned") {
            target_sg = false;
          } else if (node.target_type == "byte") {
            target_w = 8u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "shortint") {
            target_w = 16u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "int") {
            target_w = 32u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "integer") {
            target_w = 32u;
            target_sg = true;
          } else if (node.target_type == "longint") {
            target_w = 64u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "bit") {
            target_w = 1u;
            target_sg = false;
            to_two_state = true;
          } else if (node.target_type == "logic") {
            target_w = 1u;
            target_sg = false;
          } else if (!node.target_type.empty()) {
            if (const auto tit = env.typedefs.find(node.target_type); tit != env.typedefs.end()) {
              target_w = tit->second.width;
              target_sg = tit->second.is_signed;
              to_two_state = !tit->second.four_state;
            }
          } else if (node.width_expr != nullptr) {
            SVPP_ASSIGN_OR_RETURN(const int64_t w,
                                  EvalElabConstI64(*node.width_expr, env, pkg_envs));
            target_w = static_cast<uint32_t>(std::max<int64_t>(1, w));
          }
          SVPP_ASSIGN_OR_RETURN(ConstValue inner,
                                EvalElabConst(*node.operand, env, pkg_envs, target_w));
          if (auto* lv = std::get_if<Logic4>(&inner); lv != nullptr) {
            const uint32_t w = target_w.value_or(lv->Width());
            const bool sg = target_sg.value_or(lv->IsSigned());
            Logic4 out = lv->Resize(w, lv->IsSigned()).Resize(w, sg);
            if (to_two_state) {
              out = out.ToTwoState();
            }
            return ConstValue{std::move(out)};
          }
          return inner;
        } else {
          return EvalElabComplexExpr(e, env, pkg_envs);
        }
      },
      e.node);
}

Result<ResolvedType> ResolveStructOrUnionElab(
    const DataType& dt, const std::function<Result<ResolvedType>(const DataType&)>& resolve_field) {
  ResolvedType rt;
  rt.kind = dt.kind;
  rt.net_kind = dt.net_kind;
  rt.is_signed = dt.is_signed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;

  std::vector<ResolvedType> field_types;
  field_types.reserve(dt.struct_fields.size());
  bool any_four_state = false;
  for (const StructFieldDecl& f : dt.struct_fields) {
    if (f.type->kind == BaseTypeKind::kVoid) {
      ResolvedType vt;
      vt.kind = BaseTypeKind::kVoid;
      vt.width = 0;
      vt.four_state = false;
      field_types.push_back(std::move(vt));
      continue;
    }
    SVPP_ASSIGN_OR_RETURN(ResolvedType ft, resolve_field(*f.type));
    any_four_state = any_four_state || ft.four_state;
    field_types.push_back(std::move(ft));
  }

  if (dt.kind == BaseTypeKind::kStructPacked) {
    uint32_t total_bits = 0;
    for (const ResolvedType& ft : field_types) {
      total_bits += ft.width;
    }
    uint32_t cursor = total_bits;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      cursor -= ft.width;
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = cursor,
          .width = ft.width,
          .is_signed = ft.is_signed,
          .four_state = ft.four_state,
          .is_void = false,
          .tag_index = 0,
          .packed_elem_width = ft.packed_elem_width,
          .sub_fields = ft.struct_fields,
      });
    }
    rt.width = std::max<uint32_t>(1, total_bits);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed union (`union packed`) or Tagged union (`union tagged`, IEEE 1800-2023 §7.3).
  rt.is_union = true;
  uint32_t max_payload = 0;
  for (const ResolvedType& ft : field_types) {
    if (ft.kind != BaseTypeKind::kVoid) {
      max_payload = std::max(max_payload, ft.width);
    }
  }
  if (dt.kind == BaseTypeKind::kUnionTagged) {
    rt.is_tagged_union = true;
    const auto num_members = static_cast<uint32_t>(dt.struct_fields.size());
    rt.tag_width = std::max<uint32_t>(1u, Clog2U64(num_members));
    rt.tag_lsb = max_payload;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      const bool is_void_m = (ft.kind == BaseTypeKind::kVoid);
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = 0,
          .width = is_void_m ? 0u : ft.width,
          .is_signed = ft.is_signed,
          .four_state = ft.four_state,
          .is_void = is_void_m,
          .tag_index = static_cast<uint32_t>(i),
          .packed_elem_width = ft.packed_elem_width,
          .sub_fields = ft.struct_fields,
      });
    }
    rt.width = std::max<uint32_t>(1u, rt.tag_width + max_payload);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed union (`union packed`): all members alias at bit 0.
  for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
    const ResolvedType& ft = field_types[i];
    rt.struct_fields.push_back(ResolvedStructField{
        .name = dt.struct_fields[i].name,
        .lsb_offset = 0,
        .width = ft.width,
        .is_signed = ft.is_signed,
        .four_state = ft.four_state,
        .is_void = false,
        .tag_index = 0,
        .packed_elem_width = ft.packed_elem_width,
        .sub_fields = ft.struct_fields,
    });
  }
  rt.width = std::max<uint32_t>(1u, max_payload);
  rt.msb = static_cast<int32_t>(rt.width - 1);
  rt.lsb = 0;
  rt.four_state = any_four_state;
  return rt;
}

Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  uint32_t base_w = 1;
  switch (dt.kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
      base_w = 1;
      break;
    case BaseTypeKind::kByte:
      base_w = 8;
      break;
    case BaseTypeKind::kShortint:
      base_w = 16;
      break;
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
      base_w = 32;
      break;
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kReal:
      base_w = 64;
      break;
    case BaseTypeKind::kVoid:
      base_w = 0;
      break;
    case BaseTypeKind::kEnum:
      if (dt.enum_base != nullptr) {
        SVPP_ASSIGN_OR_RETURN(base_w, EvalTypeBitWidthElab(*dt.enum_base, env, pkg_envs));
      } else {
        base_w = 32;
      }
      break;
    case BaseTypeKind::kStructPacked: {
      uint32_t sum = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        SVPP_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        sum += fw;
      }
      base_w = std::max<uint32_t>(1u, sum);
      break;
    }
    case BaseTypeKind::kUnionPacked:
    case BaseTypeKind::kUnionTagged: {
      uint32_t max_w = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        if (f.type->kind == BaseTypeKind::kVoid) {
          continue;
        }
        SVPP_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        max_w = std::max(max_w, fw);
      }
      if (dt.kind == BaseTypeKind::kUnionTagged) {
        const uint32_t tw = std::max<uint32_t>(1u, Clog2U64(dt.struct_fields.size()));
        base_w = std::max<uint32_t>(1u, tw + max_w);
      } else {
        base_w = std::max<uint32_t>(1u, max_w);
      }
      break;
    }
    case BaseTypeKind::kNamed: {
      const ElabScopeEnv* lookup = &env;
      if (!dt.package_name.empty()) {
        if (const auto pit = pkg_envs.find(dt.package_name); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const auto tit = lookup->typedefs.find(dt.type_name); tit != lookup->typedefs.end()) {
        base_w = tit->second.width;
      } else {
        base_w = 32;
      }
      break;
    }
    default:
      base_w = 32;
      break;
  }
  uint32_t total = base_w;
  if (!dt.packed_dims.empty()) {
    if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
      total = 1;
    }
    for (const RangeDim& d : dt.packed_dims) {
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*d.msb, env, pkg_envs));
        SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*d.lsb, env, pkg_envs));
        total *= static_cast<uint32_t>(std::abs(hi - lo) + 1);
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*d.msb, env, pkg_envs));
        total *= static_cast<uint32_t>(std::max<int64_t>(1, sz));
      }
    }
  }
  return total;
}

}  // namespace svpp::lang::detail
