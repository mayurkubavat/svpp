#include <algorithm>
#include <cstdlib>
#include <limits>
#include <optional>
#include <utility>

#include "elab_eval.hpp"

namespace svpp::lang::detail {

namespace {

Logic4 Bool1Const(bool v) {
  return Logic4::FromU64(1, v ? 1u : 0u, false);
}

std::optional<int> CompareConstLogic(const Logic4& a, const Logic4& b, bool as_signed) {
  if (!a.IsKnown() || !b.IsKnown()) {
    return std::nullopt;
  }
  const uint32_t w = std::max(a.Width(), b.Width());
  const Logic4 sa = a.Resize(w, as_signed && a.IsSigned());
  const Logic4 sb = b.Resize(w, as_signed && b.IsSigned());
  if (as_signed) {
    const bool na = sa.Bit(w - 1) == Bit4::kOne;
    const bool nb = sb.Bit(w - 1) == Bit4::kOne;
    if (na != nb) {
      return na ? -1 : 1;
    }
  }
  for (uint32_t i = w; i-- > 0;) {
    if (sa.Bit(i) != sb.Bit(i)) {
      return (sa.Bit(i) == Bit4::kOne) ? 1 : -1;
    }
  }
  return 0;
}

}  // namespace

bool IsUnsizedFillRaw(std::string_view raw, Bit4& out_bit) noexcept {
  if (raw.size() != 2u || raw[0] != '\'') {
    return false;
  }
  if (raw[1] == '0') {
    out_bit = Bit4::kZero;
    return true;
  }
  if (raw[1] == '1') {
    out_bit = Bit4::kOne;
    return true;
  }
  if (raw[1] == 'x' || raw[1] == 'X') {
    out_bit = Bit4::kX;
    return true;
  }
  if (raw[1] == 'z' || raw[1] == 'Z') {
    out_bit = Bit4::kZ;
    return true;
  }
  return false;
}

Logic4 FillConstBits(uint32_t width, Bit4 bit, bool is_signed) {
  const uint32_t w = width == 0u ? 1u : width;
  if (bit == Bit4::kZero) {
    return Logic4::Zero(w, is_signed);
  }
  if (bit == Bit4::kX) {
    return Logic4::AllX(w, is_signed);
  }
  if (bit == Bit4::kZ) {
    return Logic4::AllZ(w, is_signed);
  }
  Logic4 out(w, is_signed);
  for (uint32_t i = 0; i < w; ++i) {
    out.SetBit(i, Bit4::kOne);
  }
  return out;
}

Logic4 Bit1Const(Bit4 b) {
  Logic4 out(1, false);
  out.SetBit(0, b);
  return out;
}

ConstTypeInfo InferConstType(const Expr& e, const ElabScopeEnv& env,
                             const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  return std::visit(
      [&](const auto& node) -> ConstTypeInfo {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          Bit4 fb = Bit4::kZero;
          if (IsUnsizedFillRaw(node.raw, fb)) {
            return {.width = 1u, .is_signed = false};
          }
          if (auto parsed = Logic4::ParseSvLiteral(node.raw); parsed.has_value()) {
            return {.width = parsed->Width(), .is_signed = parsed->IsSigned()};
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          const ElabScopeEnv* lookup = &env;
          if (!node.package_scope.empty()) {
            if (const auto pit = pkg_envs.find(node.package_scope); pit != pkg_envs.end()) {
              lookup = &pit->second;
            }
          }
          if (const auto pit = lookup->params.find(node.name); pit != lookup->params.end()) {
            if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
              return {.width = lv->Width(), .is_signed = lv->IsSigned()};
            }
          }
          if (const auto eit = lookup->enums.find(node.name); eit != lookup->enums.end()) {
            return {.width = eit->second.Width(), .is_signed = eit->second.IsSigned()};
          }
          return {.width = 32u, .is_signed = true};
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          if (node.op == UnaryOp::kPlus || node.op == UnaryOp::kMinus ||
              node.op == UnaryOp::kBitNot) {
            return InferConstType(*node.operand, env, pkg_envs);
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          switch (node.op) {
            case BinaryOp::kLogAnd:
            case BinaryOp::kLogOr:
            case BinaryOp::kImplies:
            case BinaryOp::kIff:
            case BinaryOp::kEq:
            case BinaryOp::kNeq:
            case BinaryOp::kCaseEq:
            case BinaryOp::kCaseNeq:
            case BinaryOp::kWildEq:
            case BinaryOp::kWildNeq:
            case BinaryOp::kLt:
            case BinaryOp::kLe:
            case BinaryOp::kGt:
            case BinaryOp::kGe:
              return {.width = 1u, .is_signed = false};
            case BinaryOp::kShl:
            case BinaryOp::kShr:
            case BinaryOp::kAShl:
            case BinaryOp::kAShr:
            case BinaryOp::kPow:
              return InferConstType(*node.lhs, env, pkg_envs);
            default: {
              const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
              const ConstTypeInfo ri = InferConstType(*node.rhs, env, pkg_envs);
              return {.width = std::max(li.width, ri.width),
                      .is_signed = li.is_signed && ri.is_signed};
            }
          }
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          const ConstTypeInfo ti = InferConstType(*node.then_expr, env, pkg_envs);
          const ConstTypeInfo ei = InferConstType(*node.else_expr, env, pkg_envs);
          return {.width = std::max(ti.width, ei.width), .is_signed = ti.is_signed && ei.is_signed};
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          uint32_t sum = 0;
          for (const ExprPtr& el : node.elements) {
            sum += InferConstType(*el, env, pkg_envs).width;
          }
          return {.width = std::max<uint32_t>(1u, sum), .is_signed = false};
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          const auto cnt = EvalElabConstI64(*node.count, env, pkg_envs);
          if (!cnt.has_value() || *cnt <= 0) {
            return {.width = 0u, .is_signed = false};
          }
          uint32_t unit = 0;
          for (const ExprPtr& el : node.elements) {
            unit += InferConstType(*el, env, pkg_envs).width;
          }
          return {.width = unit * static_cast<uint32_t>(*cnt), .is_signed = false};
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          if (node.kind == SliceKind::kConstRange) {
            const auto hi = EvalElabConstI64(*node.lhs, env, pkg_envs);
            const auto lo = EvalElabConstI64(*node.rhs, env, pkg_envs);
            if (hi.has_value() && lo.has_value()) {
              return {.width = static_cast<uint32_t>(std::abs(*hi - *lo) + 1), .is_signed = false};
            }
          } else {
            const auto w = EvalElabConstI64(*node.rhs, env, pkg_envs);
            if (w.has_value()) {
              return {.width = static_cast<uint32_t>(std::max<int64_t>(1, *w)), .is_signed = false};
            }
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          const ConstTypeInfo inner = InferConstType(*node.operand, env, pkg_envs);
          if (node.target_type == "signed") {
            return {.width = inner.width, .is_signed = true};
          }
          if (node.target_type == "unsigned") {
            return {.width = inner.width, .is_signed = false};
          }
          if (node.target_type == "byte") {
            return {.width = 8u, .is_signed = true};
          }
          if (node.target_type == "shortint") {
            return {.width = 16u, .is_signed = true};
          }
          if (node.target_type == "int" || node.target_type == "integer") {
            return {.width = 32u, .is_signed = true};
          }
          if (node.target_type == "longint") {
            return {.width = 64u, .is_signed = true};
          }
          if (node.target_type == "bit" || node.target_type == "logic") {
            return {.width = 1u, .is_signed = false};
          }
          if (node.width_expr != nullptr) {
            if (auto w = EvalElabConstI64(*node.width_expr, env, pkg_envs); w.has_value()) {
              return {.width = static_cast<uint32_t>(std::max<int64_t>(1, *w)),
                      .is_signed = inner.is_signed};
            }
          }
          return inner;
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.callee->node);
              id != nullptr && !node.args.empty()) {
            if (id->name == "$signed") {
              const ConstTypeInfo inner = InferConstType(*node.args[0], env, pkg_envs);
              return {.width = inner.width, .is_signed = true};
            }
            if (id->name == "$unsigned") {
              const ConstTypeInfo inner = InferConstType(*node.args[0], env, pkg_envs);
              return {.width = inner.width, .is_signed = false};
            }
          }
          return {.width = 32u, .is_signed = true};
        } else {
          return {.width = 32u, .is_signed = true};
        }
      },
      e.node);
}

Logic4 EvalConstUnaryLogic(UnaryOp op, const Logic4& v) {
  switch (op) {
    case UnaryOp::kPlus:
      return v;
    case UnaryOp::kMinus:
      return v.IsKnown() ? Logic4::Zero(v.Width(), v.IsSigned()).Sub(v)
                         : Logic4::AllX(v.Width(), v.IsSigned());
    case UnaryOp::kBitNot:
      return v.BitNot();
    case UnaryOp::kLogNot:
      if (v.IsTrue()) {
        return Bool1Const(false);
      }
      if (v.HasUnknown()) {
        return Bit1Const(Bit4::kX);
      }
      return Bool1Const(true);
    case UnaryOp::kRedAnd:
    case UnaryOp::kRedNand: {
      bool saw_x = false;
      for (uint32_t i = 0; i < v.Width(); ++i) {
        const Bit4 b = v.Bit(i);
        if (b == Bit4::kZero) {
          return Bool1Const(op == UnaryOp::kRedNand);
        }
        if (b != Bit4::kOne) {
          saw_x = true;
        }
      }
      return saw_x ? Bit1Const(Bit4::kX) : Bool1Const(op == UnaryOp::kRedAnd);
    }
    case UnaryOp::kRedOr:
    case UnaryOp::kRedNor: {
      bool saw_x = false;
      for (uint32_t i = 0; i < v.Width(); ++i) {
        const Bit4 b = v.Bit(i);
        if (b == Bit4::kOne) {
          return Bool1Const(op == UnaryOp::kRedOr);
        }
        if (b != Bit4::kZero) {
          saw_x = true;
        }
      }
      return saw_x ? Bit1Const(Bit4::kX) : Bool1Const(op == UnaryOp::kRedNor);
    }
    case UnaryOp::kRedXor:
    case UnaryOp::kRedXnor: {
      uint32_t ones = 0;
      for (uint32_t i = 0; i < v.Width(); ++i) {
        const Bit4 b = v.Bit(i);
        if (b == Bit4::kX || b == Bit4::kZ) {
          return Bit1Const(Bit4::kX);
        }
        if (b == Bit4::kOne) {
          ++ones;
        }
      }
      const bool odd = (ones & 1u) != 0u;
      return Bool1Const(op == UnaryOp::kRedXor ? odd : !odd);
    }
    default:
      break;
  }
  return v;
}

Logic4 EvalConstBinaryLogic(BinaryOp op, const Logic4& a, const Logic4& b) {
  switch (op) {
    case BinaryOp::kLogAnd: {
      if ((a.IsKnown() && !a.IsTrue()) || (b.IsKnown() && !b.IsTrue())) {
        return Bool1Const(false);
      }
      return (a.IsTrue() && b.IsTrue()) ? Bool1Const(true) : Bit1Const(Bit4::kX);
    }
    case BinaryOp::kLogOr: {
      if (a.IsTrue() || b.IsTrue()) {
        return Bool1Const(true);
      }
      return (a.IsKnown() && b.IsKnown()) ? Bool1Const(false) : Bit1Const(Bit4::kX);
    }
    case BinaryOp::kImplies: {
      if ((a.IsKnown() && !a.IsTrue()) || b.IsTrue()) {
        return Bool1Const(true);
      }
      if (a.IsTrue() && b.IsKnown() && !b.IsTrue()) {
        return Bool1Const(false);
      }
      return Bit1Const(Bit4::kX);
    }
    case BinaryOp::kIff: {
      const bool a_det = a.IsTrue() || a.IsKnown();
      const bool b_det = b.IsTrue() || b.IsKnown();
      if (!a_det || !b_det) {
        return Bit1Const(Bit4::kX);
      }
      return Bool1Const(a.IsTrue() == b.IsTrue());
    }
    case BinaryOp::kEq:
    case BinaryOp::kNeq:
    case BinaryOp::kCaseEq:
    case BinaryOp::kCaseNeq:
    case BinaryOp::kWildEq:
    case BinaryOp::kWildNeq: {
      const uint32_t w = std::max(a.Width(), b.Width());
      const bool sg = a.IsSigned() && b.IsSigned();
      const Logic4 sa = a.Resize(w, sg);
      const Logic4 sb = b.Resize(w, sg);
      const bool neg =
          (op == BinaryOp::kNeq || op == BinaryOp::kCaseNeq || op == BinaryOp::kWildNeq);
      if (op == BinaryOp::kCaseEq || op == BinaryOp::kCaseNeq) {
        for (uint32_t i = 0; i < w; ++i) {
          if (sa.Bit(i) != sb.Bit(i)) {
            return Bool1Const(neg);
          }
        }
        return Bool1Const(!neg);
      }
      bool saw_unk = false;
      for (uint32_t i = 0; i < w; ++i) {
        const Bit4 ba = sa.Bit(i);
        const Bit4 bb = sb.Bit(i);
        if ((op == BinaryOp::kWildEq || op == BinaryOp::kWildNeq) &&
            (bb == Bit4::kX || bb == Bit4::kZ)) {
          continue;
        }
        if (ba == Bit4::kX || ba == Bit4::kZ || bb == Bit4::kX || bb == Bit4::kZ) {
          saw_unk = true;
        } else if (ba != bb) {
          return Bool1Const(neg);
        }
      }
      return saw_unk ? Bit1Const(Bit4::kX) : Bool1Const(!neg);
    }
    case BinaryOp::kLt:
    case BinaryOp::kLe:
    case BinaryOp::kGt:
    case BinaryOp::kGe: {
      const auto cmp = CompareConstLogic(a, b, a.IsSigned() && b.IsSigned());
      if (!cmp.has_value()) {
        return Bit1Const(Bit4::kX);
      }
      if (op == BinaryOp::kLt) {
        return Bool1Const(*cmp < 0);
      }
      if (op == BinaryOp::kLe) {
        return Bool1Const(*cmp <= 0);
      }
      if (op == BinaryOp::kGt) {
        return Bool1Const(*cmp > 0);
      }
      return Bool1Const(*cmp >= 0);
    }
    case BinaryOp::kShl:
    case BinaryOp::kShr:
    case BinaryOp::kAShl:
    case BinaryOp::kAShr: {
      if (!b.IsKnown()) {
        return Logic4::AllX(a.Width(), a.IsSigned());
      }
      const auto sh_opt = b.ToU64();
      const uint32_t w = a.Width();
      if (!sh_opt.has_value() || *sh_opt >= w) {
        if (op == BinaryOp::kAShr && a.IsSigned()) {
          return FillConstBits(w, a.Bit(w - 1), true);
        }
        return Logic4::Zero(w, a.IsSigned());
      }
      const auto sh = static_cast<uint32_t>(*sh_opt);
      if (op == BinaryOp::kShl || op == BinaryOp::kAShl) {
        return a.Shl(sh);
      }
      if (op == BinaryOp::kShr || !a.IsSigned()) {
        return a.Shr(sh);
      }
      Logic4 out = a.Shr(sh);
      const Bit4 sign = a.Bit(w - 1);
      for (uint32_t i = w - sh; i < w; ++i) {
        out.SetBit(i, sign);
      }
      return out;
    }
    case BinaryOp::kPow: {
      const uint32_t w = a.Width();
      const bool sg = a.IsSigned() && b.IsSigned();
      if (!a.IsKnown() || !b.IsKnown()) {
        return Logic4::AllX(w, sg);
      }
      if (b.IsSigned() && b.Bit(b.Width() - 1) == Bit4::kOne) {
        // IEEE 1800-2023 Table 11-4: negative exponent rules (distinguish signed vs unsigned base).
        const auto ua = a.ToU64();
        if (ua.has_value() && *ua == 0u) {
          return Logic4::AllX(w, sg);
        }
        if (ua.has_value() && *ua == 1u) {
          return Logic4::FromU64(w, 1u, sg);
        }
        if (a.IsSigned()) {
          bool all_ones = true;
          for (uint32_t i = 0; i < a.Width(); ++i) {
            if (a.Bit(i) != Bit4::kOne) {
              all_ones = false;
              break;
            }
          }
          if (all_ones) {
            return Logic4::FromI64(w, (b.Bit(0) == Bit4::kOne) ? -1 : 1, sg);
          }
        }
        return Logic4::Zero(w, sg);
      }
      const uint64_t base = a.ToU64().value_or(0);
      const uint64_t exp = b.ToU64().value_or(0);
      uint64_t res = 1;
      for (uint64_t k = 0; k < exp && k < 64u; ++k) {
        res *= base;
      }
      return Logic4::FromU64(w, res, sg);
    }
    default:
      break;
  }

  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.IsSigned() && b.IsSigned();
  const Logic4 sa = a.Resize(w, sg);
  const Logic4 sb = b.Resize(w, sg);
  switch (op) {
    case BinaryOp::kBitAnd:
      return sa.BitAnd(sb);
    case BinaryOp::kBitOr:
      return sa.BitOr(sb);
    case BinaryOp::kBitXor:
      return sa.BitXor(sb);
    case BinaryOp::kBitXnor:
      return sa.BitXor(sb).BitNot();
    case BinaryOp::kAdd:
      return sa.Add(sb);
    case BinaryOp::kSub:
      return sa.Sub(sb);
    case BinaryOp::kMul: {
      if (!sa.IsKnown() || !sb.IsKnown()) {
        return Logic4::AllX(w, sg);
      }
      if (w <= 64u) {
        return Logic4::FromU64(w, sa.ToU64().value_or(0) * sb.ToU64().value_or(0), sg);
      }
      Logic4 acc = Logic4::Zero(w, sg);
      for (uint32_t i = 0; i < w; ++i) {
        if (sb.Bit(i) == Bit4::kOne) {
          acc = acc.Add(sa.Shl(i));
        }
      }
      return acc;
    }
    case BinaryOp::kDiv:
    case BinaryOp::kMod: {
      if (!sa.IsKnown() || !sb.IsKnown()) {
        return Logic4::AllX(w, sg);
      }
      if (w <= 64u) {
        if (sg) {
          const auto ia = static_cast<int64_t>(sa.Resize(64, true).ToU64().value_or(0));
          const auto ib = static_cast<int64_t>(sb.Resize(64, true).ToU64().value_or(0));
          if (ib == 0) {
            return Logic4::AllX(w, true);
          }
          if (ia == std::numeric_limits<int64_t>::min() && ib == -1) {
            return (op == BinaryOp::kDiv) ? Logic4::FromI64(w, ia, true) : Logic4::Zero(w, true);
          }
          return Logic4::FromI64(w, (op == BinaryOp::kDiv) ? (ia / ib) : (ia % ib), true);
        }
        const uint64_t ua = sa.ToU64().value_or(0);
        const uint64_t ub = sb.ToU64().value_or(0);
        if (ub == 0) {
          return Logic4::AllX(w, false);
        }
        return Logic4::FromU64(w, (op == BinaryOp::kDiv) ? (ua / ub) : (ua % ub), false);
      }
      return Logic4::Zero(w, sg);
    }
    default:
      return Logic4::AllX(w, sg);
  }
}

}  // namespace svpp::lang::detail
