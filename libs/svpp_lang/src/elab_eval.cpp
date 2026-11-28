#include "elab_eval.hpp"

#include <fmt/format.h>

#include <string_view>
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

}  // namespace

Result<int64_t> EvalElabConstI64(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  SVPP_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(e, env, pkg_envs));
  const auto* lv = std::get_if<Logic4>(&cv);
  if (lv == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "expected integer constant expression", e.loc));
  }
  const auto wide = lv->Resize(64, lv->IsSigned()).ToU64();
  if (!wide.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant expression contains X/Z", e.loc));
  }
  return static_cast<int64_t>(*wide);
}

Result<ConstValue> EvalElabConst(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  return std::visit(
      [&](const auto& node) -> Result<ConstValue> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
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
          SVPP_ASSIGN_OR_RETURN(const int64_t v, EvalElabConstI64(*node.operand, env, pkg_envs));
          switch (node.op) {
            case UnaryOp::kPlus:
              return ConstValue{Logic4::FromI64(32, v, true)};
            case UnaryOp::kMinus:
              return ConstValue{Logic4::FromI64(32, -v, true)};
            case UnaryOp::kBitNot:
              return ConstValue{
                  Logic4::FromI64(32, static_cast<int64_t>(~static_cast<uint64_t>(v)), true)};
            case UnaryOp::kLogNot:
              return ConstValue{Logic4::FromU64(1, v == 0 ? 1u : 0u)};
            default:
              return ConstValue{Logic4::FromI64(32, v, true)};
          }
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(const int64_t a, EvalElabConstI64(*node.lhs, env, pkg_envs));
          SVPP_ASSIGN_OR_RETURN(const int64_t b, EvalElabConstI64(*node.rhs, env, pkg_envs));
          int64_t r = 0;
          switch (node.op) {
            case BinaryOp::kAdd:
              r = a + b;
              break;
            case BinaryOp::kSub:
              r = a - b;
              break;
            case BinaryOp::kMul:
              r = a * b;
              break;
            case BinaryOp::kDiv:
              r = (b != 0) ? (a / b) : 0;
              break;
            case BinaryOp::kMod:
              r = (b != 0) ? (a % b) : 0;
              break;
            case BinaryOp::kPow: {
              r = 1;
              for (int64_t k = 0; k < b && k < 63; ++k) {
                r *= a;
              }
              break;
            }
            case BinaryOp::kBitAnd:
              r = static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
              break;
            case BinaryOp::kBitOr:
              r = static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
              break;
            case BinaryOp::kBitXor:
              r = static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
              break;
            case BinaryOp::kBitXnor:
              r = static_cast<int64_t>(~(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b)));
              break;
            case BinaryOp::kLogAnd:
              r = (a != 0 && b != 0) ? 1 : 0;
              break;
            case BinaryOp::kLogOr:
              r = (a != 0 || b != 0) ? 1 : 0;
              break;
            case BinaryOp::kEq:
            case BinaryOp::kCaseEq:
            case BinaryOp::kWildEq:
              r = (a == b) ? 1 : 0;
              break;
            case BinaryOp::kNeq:
            case BinaryOp::kCaseNeq:
            case BinaryOp::kWildNeq:
              r = (a != b) ? 1 : 0;
              break;
            case BinaryOp::kLt:
              r = (a < b) ? 1 : 0;
              break;
            case BinaryOp::kLe:
              r = (a <= b) ? 1 : 0;
              break;
            case BinaryOp::kGt:
              r = (a > b) ? 1 : 0;
              break;
            case BinaryOp::kGe:
              r = (a >= b) ? 1 : 0;
              break;
            case BinaryOp::kShl:
            case BinaryOp::kAShl: {
              const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
              r = static_cast<int64_t>(static_cast<uint64_t>(a) << sh);
              break;
            }
            case BinaryOp::kShr: {
              const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
              r = static_cast<int64_t>(static_cast<uint64_t>(a) >> sh);
              break;
            }
            case BinaryOp::kAShr: {
              const auto sh = static_cast<uint32_t>(static_cast<uint64_t>(b) & 63u);
              const auto ua = static_cast<uint64_t>(a);
              const uint64_t fill = (a < 0 && sh > 0) ? (~uint64_t{0} << (64u - sh)) : 0u;
              r = static_cast<int64_t>((ua >> sh) | fill);
              break;
            }
            case BinaryOp::kImplies:
              r = (a == 0 || b != 0) ? 1 : 0;
              break;
            case BinaryOp::kIff:
              r = ((a != 0) == (b != 0)) ? 1 : 0;
              break;
          }
          return ConstValue{Logic4::FromI64(32, r, true)};
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(const int64_t c, EvalElabConstI64(*node.cond, env, pkg_envs));
          return EvalElabConst(c != 0 ? *node.then_expr : *node.else_expr, env, pkg_envs);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.callee->node); id != nullptr) {
            if (id->name == "$clog2" && node.args.size() == 1) {
              SVPP_ASSIGN_OR_RETURN(const int64_t v,
                                    EvalElabConstI64(*node.args[0], env, pkg_envs));
              const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
              return ConstValue{Logic4::FromU64(32, res, true)};
            }
            if (id->name == "$bits" && node.args.size() == 1) {
              if (const auto* tid = std::get_if<IdentExpr>(&node.args[0]->node); tid != nullptr) {
                if (const auto tit = env.typedefs.find(tid->name); tit != env.typedefs.end()) {
                  return ConstValue{Logic4::FromU64(32, tit->second.width, true)};
                }
              }
              return ConstValue{Logic4::FromU64(32, 32, true)};
            }
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported function call in constant expression", e.loc));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          return EvalElabConst(*node.operand, env, pkg_envs);
        } else {
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "non-constant expression in elaboration", e.loc));
        }
      },
      e.node);
}

}  // namespace svpp::lang::detail
