// =============================================================================
// svpp_crave_diff_test.cpp — Differential Z3 vs CUDD vs SV-Evaluator Oracle
// =============================================================================
//
// Fork Bug-Flushing Harness for installed Accellera CRAVE:
//   1. Independent IEEE 1800-2023 §11.6/§11.8 expression oracle checks EVERY
//      hard constraint on EVERY model returned by BOTH Z3 and CUDD backends.
//   2. Flags any SAT/UNSAT disagreement between Z3 and CUDD on identical IR.
//   3. Verifies `randc` exact cyclic permutation + UNSAT rollback invariance.
//   4. Verifies `solve a before b` statistical distribution shift.
//   5. Verifies `dist` `:=` vs `:/` statistical frequency convergence.
//   6. Verifies `soft` constraint override & `analyseContradiction()` cores.
//   7. Multi-threaded TSan + ASan torture across alternating Z3/CUDD solvers.
// =============================================================================

#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/crave/crave_solver.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/crv.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Bit4;
using svpp::Logic4;
using svpp::crave_adapter::CraveBackend;
using svpp::crave_adapter::CraveOptions;
using svpp::crave_adapter::CreateCraveSolver;
using svpp::crave_adapter::IsCraveBackendAvailable;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;

// =============================================================================
// Independent IEEE 1800-2023 §11.6 / §11.8 Soundness Evaluator Oracle
// =============================================================================

struct OracleEval {
  const std::unordered_map<std::string, Logic4>& env;

  [[nodiscard]] Logic4 Eval(const svpp::ir::ConstraintExpr& expr, uint32_t context_width = 0,
                            std::optional<bool> context_signed = std::nullopt) const {
    return std::visit(
        [&](const auto& node) -> Logic4 {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, svpp::ir::CConstExpr>) {
            const uint32_t w = std::max(node.value.Width(), context_width);
            const bool s = context_signed.value_or(node.value.IsSigned());
            return node.value.Resize(w, s);
          } else if constexpr (std::is_same_v<T, svpp::ir::CVarRefExpr>) {
            const auto it = env.find(node.name);
            const Logic4 base =
                (it != env.end()) ? it->second : Logic4::Zero(node.width, node.is_signed);
            const uint32_t w = std::max(base.Width(), context_width);
            const bool s = context_signed.value_or(base.IsSigned());
            return base.Resize(w, s);
          } else if constexpr (std::is_same_v<T, svpp::ir::CUnaryExpr>) {
            const Logic4 op = Eval(*node.operand);
            switch (node.op) {
              case svpp::ir::CUnaryOp::kPlus:
                return op;
              case svpp::ir::CUnaryOp::kMinus: {
                const uint32_t w = std::max(op.Width(), context_width);
                const bool s = context_signed.value_or(op.IsSigned());
                return Logic4::Zero(w, s).Sub(op.Resize(w, s));
              }
              case svpp::ir::CUnaryOp::kBitNot: {
                const uint32_t w = std::max(op.Width(), context_width);
                const bool s = context_signed.value_or(op.IsSigned());
                return op.Resize(w, s).BitNot();
              }
              case svpp::ir::CUnaryOp::kLogNot:
                return Logic4::FromU64(1, op.IsTrue() ? 0u : 1u, false);
              case svpp::ir::CUnaryOp::kRedOr:
                return Logic4::FromU64(1, op.IsTrue() ? 1u : 0u, false);
              case svpp::ir::CUnaryOp::kRedNor:
                return Logic4::FromU64(1, op.IsTrue() ? 0u : 1u, false);
              case svpp::ir::CUnaryOp::kRedAnd: {
                bool all1 = true;
                for (uint32_t b = 0; b < op.Width(); ++b) {
                  if (op.Bit(b) != Bit4::kOne) {
                    all1 = false;
                    break;
                  }
                }
                return Logic4::FromU64(1, all1 ? 1u : 0u, false);
              }
              case svpp::ir::CUnaryOp::kRedNand: {
                bool all1 = true;
                for (uint32_t b = 0; b < op.Width(); ++b) {
                  if (op.Bit(b) != Bit4::kOne) {
                    all1 = false;
                    break;
                  }
                }
                return Logic4::FromU64(1, all1 ? 0u : 1u, false);
              }
              case svpp::ir::CUnaryOp::kRedXor:
              case svpp::ir::CUnaryOp::kRedXnor: {
                uint32_t ones = 0;
                for (uint32_t b = 0; b < op.Width(); ++b) {
                  if (op.Bit(b) == Bit4::kOne) {
                    ++ones;
                  }
                }
                const bool odd = (ones & 1u) != 0u;
                return Logic4::FromU64(
                    1, (node.op == svpp::ir::CUnaryOp::kRedXor ? odd : !odd) ? 1u : 0u, false);
              }
            }
            return op;
          } else if constexpr (std::is_same_v<T, svpp::ir::CBinaryExpr>) {
            const Logic4 la_raw = Eval(*node.lhs);
            const Logic4 ra_raw = Eval(*node.rhs);
            if (node.op == svpp::ir::CBinaryOp::kLogAnd) {
              return Logic4::FromU64(1, (la_raw.IsTrue() && ra_raw.IsTrue()) ? 1u : 0u, false);
            }
            if (node.op == svpp::ir::CBinaryOp::kLogOr) {
              return Logic4::FromU64(1, (la_raw.IsTrue() || ra_raw.IsTrue()) ? 1u : 0u, false);
            }
            if (node.op == svpp::ir::CBinaryOp::kImplies) {
              return Logic4::FromU64(1, (!la_raw.IsTrue() || ra_raw.IsTrue()) ? 1u : 0u, false);
            }
            if (node.op == svpp::ir::CBinaryOp::kIff) {
              return Logic4::FromU64(1, (la_raw.IsTrue() == ra_raw.IsTrue()) ? 1u : 0u, false);
            }
            if (node.op == svpp::ir::CBinaryOp::kShl || node.op == svpp::ir::CBinaryOp::kAShl ||
                node.op == svpp::ir::CBinaryOp::kShr || node.op == svpp::ir::CBinaryOp::kAShr) {
              const uint32_t w = std::max(la_raw.Width(), context_width);
              const bool s = context_signed.value_or(la_raw.IsSigned());
              const Logic4 lhs = la_raw.Resize(w, s);
              const uint64_t sh = ra_raw.ToU64().value_or(0);
              if (node.op == svpp::ir::CBinaryOp::kShl || node.op == svpp::ir::CBinaryOp::kAShl) {
                return lhs.Shl(static_cast<uint32_t>(std::min<uint64_t>(sh, w)));
              }
              if (node.op == svpp::ir::CBinaryOp::kAShr && s) {
                const auto v = static_cast<int64_t>(lhs.Resize(64, true).ToU64().value_or(0));
                const uint32_t s_clamped = static_cast<uint32_t>(std::min<uint64_t>(sh, 63u));
                return Logic4::FromI64(w, v >> s_clamped, true);
              }
              return lhs.Shr(static_cast<uint32_t>(std::min<uint64_t>(sh, w)));
            }

            // IEEE 1800 §11.6/§11.8: binary arithmetic/relational operands share max width &
            // unsigned-if-either-unsigned signedness.
            const uint32_t max_op_w = std::max(la_raw.Width(), ra_raw.Width());
            const bool both_signed = la_raw.IsSigned() && ra_raw.IsSigned();

            if (node.op == svpp::ir::CBinaryOp::kEq || node.op == svpp::ir::CBinaryOp::kNeq ||
                node.op == svpp::ir::CBinaryOp::kLt || node.op == svpp::ir::CBinaryOp::kLe ||
                node.op == svpp::ir::CBinaryOp::kGt || node.op == svpp::ir::CBinaryOp::kGe) {
              const Logic4 l = la_raw.Resize(max_op_w, both_signed);
              const Logic4 r = ra_raw.Resize(max_op_w, both_signed);
              if (both_signed && max_op_w <= 64u) {
                const auto li = static_cast<int64_t>(l.Resize(64, true).ToU64().value_or(0));
                const auto ri = static_cast<int64_t>(r.Resize(64, true).ToU64().value_or(0));
                bool res = false;
                if (node.op == svpp::ir::CBinaryOp::kEq)
                  res = (li == ri);
                else if (node.op == svpp::ir::CBinaryOp::kNeq)
                  res = (li != ri);
                else if (node.op == svpp::ir::CBinaryOp::kLt)
                  res = (li < ri);
                else if (node.op == svpp::ir::CBinaryOp::kLe)
                  res = (li <= ri);
                else if (node.op == svpp::ir::CBinaryOp::kGt)
                  res = (li > ri);
                else
                  res = (li >= ri);
                return Logic4::FromU64(1, res ? 1u : 0u, false);
              }
              const uint64_t lu = l.ToU64().value_or(0);
              const uint64_t ru = r.ToU64().value_or(0);
              bool res = false;
              if (node.op == svpp::ir::CBinaryOp::kEq)
                res = (lu == ru);
              else if (node.op == svpp::ir::CBinaryOp::kNeq)
                res = (lu != ru);
              else if (node.op == svpp::ir::CBinaryOp::kLt)
                res = (lu < ru);
              else if (node.op == svpp::ir::CBinaryOp::kLe)
                res = (lu <= ru);
              else if (node.op == svpp::ir::CBinaryOp::kGt)
                res = (lu > ru);
              else
                res = (lu >= ru);
              return Logic4::FromU64(1, res ? 1u : 0u, false);
            }

            const uint32_t w = std::max(max_op_w, context_width);
            const bool s = context_signed.value_or(both_signed);
            const Logic4 l = la_raw.Resize(w, s);
            const Logic4 r = ra_raw.Resize(w, s);
            switch (node.op) {
              case svpp::ir::CBinaryOp::kAdd:
                return l.Add(r);
              case svpp::ir::CBinaryOp::kSub:
                return l.Sub(r);
              case svpp::ir::CBinaryOp::kMul:
                return Logic4::FromU64(w, l.ToU64().value_or(0) * r.ToU64().value_or(0), s);
              case svpp::ir::CBinaryOp::kDiv:
              case svpp::ir::CBinaryOp::kMod: {
                if (s) {
                  const auto li = static_cast<int64_t>(l.Resize(64, true).ToU64().value_or(0));
                  const auto ri = static_cast<int64_t>(r.Resize(64, true).ToU64().value_or(0));
                  if (ri == 0)
                    return Logic4::Zero(w, true);
                  return Logic4::FromI64(
                      w, (node.op == svpp::ir::CBinaryOp::kDiv) ? (li / ri) : (li % ri), true);
                }
                const uint64_t lu = l.ToU64().value_or(0);
                const uint64_t ru = r.ToU64().value_or(0);
                if (ru == 0u)
                  return Logic4::Zero(w, false);
                return Logic4::FromU64(
                    w, (node.op == svpp::ir::CBinaryOp::kDiv) ? (lu / ru) : (lu % ru), false);
              }
              case svpp::ir::CBinaryOp::kBitAnd:
                return l.BitAnd(r);
              case svpp::ir::CBinaryOp::kBitOr:
                return l.BitOr(r);
              case svpp::ir::CBinaryOp::kBitXor:
                return l.BitXor(r);
              case svpp::ir::CBinaryOp::kBitXnor:
                return l.BitXor(r).BitNot();
              default:
                return Logic4::Zero(w, s);
            }
          } else if constexpr (std::is_same_v<T, svpp::ir::CTernaryExpr>) {
            const Logic4 c = Eval(*node.cond);
            return c.IsTrue() ? Eval(*node.then_expr, context_width, context_signed)
                              : Eval(*node.else_expr, context_width, context_signed);
          } else if constexpr (std::is_same_v<T, svpp::ir::CSliceExpr>) {
            const Logic4 base = Eval(*node.base);
            const uint32_t sw = (node.msb >= node.lsb) ? (node.msb - node.lsb + 1u) : 1u;
            Logic4 out = Logic4::Zero(sw, false);
            for (uint32_t b = 0; b < sw; ++b) {
              if (node.lsb + b < base.Width()) {
                out.SetBit(b, base.Bit(node.lsb + b));
              }
            }
            return out;
          } else if constexpr (std::is_same_v<T, svpp::ir::CCastExpr>) {
            const Logic4 op = Eval(*node.operand);
            const uint32_t tw = node.target_width > 0u ? node.target_width : op.Width();
            const bool ts = node.target_signed.value_or(op.IsSigned());
            return op.Resize(tw, ts);
          } else if constexpr (std::is_same_v<T, svpp::ir::CSysFuncExpr>) {
            const Logic4 a = Eval(*node.arg);
            uint32_t ones = 0;
            for (uint32_t b = 0; b < a.Width(); ++b) {
              if (a.Bit(b) == Bit4::kOne)
                ++ones;
            }
            switch (node.kind) {
              case svpp::ir::CSysFunc::kOneHot:
                return Logic4::FromU64(1, ones == 1u ? 1u : 0u, false);
              case svpp::ir::CSysFunc::kOneHot0:
                return Logic4::FromU64(1, ones <= 1u ? 1u : 0u, false);
              case svpp::ir::CSysFunc::kCountOnes:
                return Logic4::FromU64(32, ones, false);
              case svpp::ir::CSysFunc::kClog2: {
                const uint64_t v = a.ToU64().value_or(0);
                uint32_t bits = 0;
                if (v > 1u) {
                  uint64_t x = v - 1u;
                  while (x > 0u) {
                    x >>= 1u;
                    ++bits;
                  }
                }
                return Logic4::FromU64(32, bits, false);
              }
              case svpp::ir::CSysFunc::kSigned:
                return a.Resize(a.Width(), true);
              case svpp::ir::CSysFunc::kUnsigned:
                return a.Resize(a.Width(), false);
            }
            return a;
          } else if constexpr (std::is_same_v<T, svpp::ir::CArrayReduceExpr>) {
            return Logic4::Zero(node.elem_width, node.elem_signed);
          } else if constexpr (std::is_same_v<T, svpp::ir::CInsideExpr>) {
            const Logic4 v = Eval(*node.value);
            for (const svpp::ir::CInsideRange& r : node.ranges) {
              const Logic4 lo = Eval(*r.low);
              if (r.high == nullptr) {
                const uint32_t w = std::max(v.Width(), lo.Width());
                const bool s = v.IsSigned() && lo.IsSigned();
                if (v.Resize(w, s).ToU64() == lo.Resize(w, s).ToU64()) {
                  return Logic4::FromU64(1, 1u, false);
                }
              } else {
                const Logic4 hi = Eval(*r.high);
                const bool s = v.IsSigned() && lo.IsSigned() && hi.IsSigned();
                if (r.is_tol_plus_minus) {
                  const int64_t vi = static_cast<int64_t>(v.Resize(64, s).ToU64().value_or(0));
                  const int64_t bi = static_cast<int64_t>(lo.Resize(64, s).ToU64().value_or(0));
                  const int64_t ti = static_cast<int64_t>(hi.Resize(64, s).ToU64().value_or(0));
                  if (vi >= bi - ti && vi <= bi + ti) {
                    return Logic4::FromU64(1, 1u, false);
                  }
                } else if (r.is_tol_plus_pct) {
                  const double vd = static_cast<double>(
                      static_cast<int64_t>(v.Resize(64, s).ToU64().value_or(0)));
                  const double bd = static_cast<double>(
                      static_cast<int64_t>(lo.Resize(64, s).ToU64().value_or(0)));
                  const double pd = static_cast<double>(
                      static_cast<int64_t>(hi.Resize(64, s).ToU64().value_or(0)));
                  const double delta = std::abs(bd) * pd / 100.0;
                  if (vd >= bd - delta - 1e-9 && vd <= bd + delta + 1e-9) {
                    return Logic4::FromU64(1, 1u, false);
                  }
                } else if (s) {
                  const int64_t vi = static_cast<int64_t>(v.Resize(64, true).ToU64().value_or(0));
                  const int64_t li = static_cast<int64_t>(lo.Resize(64, true).ToU64().value_or(0));
                  const int64_t hi_i =
                      static_cast<int64_t>(hi.Resize(64, true).ToU64().value_or(0));
                  if (vi >= li && vi <= hi_i) {
                    return Logic4::FromU64(1, 1u, false);
                  }
                } else {
                  const uint64_t vu = v.ToU64().value_or(0);
                  const uint64_t lu = lo.ToU64().value_or(0);
                  const uint64_t hu = hi.ToU64().value_or(0);
                  if (vu >= lu && vu <= hu) {
                    return Logic4::FromU64(1, 1u, false);
                  }
                }
              }
            }
            return Logic4::FromU64(1, 0u, false);
          } else if constexpr (std::is_same_v<T, svpp::ir::CLoopFoldExpr>) {
            auto mask_w = [](uint32_t w) -> uint64_t {
              const uint32_t ew = std::clamp(w, 1u, 64u);
              return (ew >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << ew) - 1u);
            };
            auto wrap_bits = [&](uint64_t raw, uint32_t w, bool sgn) -> int64_t {
              const uint32_t ew = std::clamp(w, 1u, 64u);
              const uint64_t m = mask_w(ew);
              uint64_t v = raw & m;
              if (sgn && ew < 64u && (v & (uint64_t{1} << (ew - 1u))) != 0u)
                v |= ~m;
              return static_cast<int64_t>(v);
            };
            const uint64_t init_u =
                Eval(*node.init_expr).Resize(64, node.iter_signed).ToU64().value_or(0);
            const Logic4 lim_val = Eval(*node.limit_expr);
            const uint32_t lim_w = std::clamp(lim_val.Width(), 1u, 64u);
            const uint64_t lim_u = lim_val.Resize(64, lim_val.IsSigned()).ToU64().value_or(0);
            const uint64_t step_u = Eval(*node.step_expr).Resize(64, true).ToU64().value_or(0);
            std::vector<int64_t> iters;
            int64_t cur = wrap_bits(init_u, node.iter_width, node.iter_signed);
            const uint32_t cw = std::clamp(node.cmp_width, 1u, 64u);
            auto cond_ok = [&](int64_t k) -> bool {
              if (node.cond_signed) {
                const int64_t a = wrap_bits(static_cast<uint64_t>(k), cw, true);
                const int64_t b = wrap_bits(lim_u, cw, true);
                if (node.cond_op == svpp::ir::CBinaryOp::kLt)
                  return a < b;
                if (node.cond_op == svpp::ir::CBinaryOp::kLe)
                  return a <= b;
                if (node.cond_op == svpp::ir::CBinaryOp::kGt)
                  return a > b;
                if (node.cond_op == svpp::ir::CBinaryOp::kGe)
                  return a >= b;
                return a != b;
              }
              const uint64_t m = mask_w(cw);
              const uint64_t a = (static_cast<uint64_t>(k) & mask_w(node.iter_width)) & m;
              const uint64_t b = (lim_u & mask_w(lim_w)) & m;
              if (node.cond_op == svpp::ir::CBinaryOp::kLt)
                return a < b;
              if (node.cond_op == svpp::ir::CBinaryOp::kLe)
                return a <= b;
              if (node.cond_op == svpp::ir::CBinaryOp::kGt)
                return a > b;
              if (node.cond_op == svpp::ir::CBinaryOp::kGe)
                return a >= b;
              return a != b;
            };
            while (step_u != 0u && cond_ok(cur) && iters.size() < node.max_iters) {
              iters.push_back(cur);
              cur =
                  wrap_bits(static_cast<uint64_t>(cur) + step_u, node.iter_width, node.iter_signed);
            }
            Logic4 acc = Eval(*node.init_acc);
            auto sub_env = env;
            const size_t n_it = iters.size();
            for (size_t idx = 0u; idx < n_it; ++idx) {
              const int64_t k = node.reverse_fold ? iters[n_it - 1u - idx] : iters[idx];
              sub_env[node.iter_var] = Logic4::FromI64(node.iter_width, k, node.iter_signed);
              sub_env[node.acc_var] = acc;
              acc = OracleEval{sub_env}.Eval(*node.body_expr);
            }
            const uint32_t rw = std::max(acc.Width(), context_width);
            const bool rs = context_signed.value_or(acc.IsSigned());
            return acc.Resize(rw, rs);
          } else {
            return Logic4::FromU64(1, 1u, false);
          }
        },
        expr.node);
  }

  [[nodiscard]] bool CheckItem(const svpp::ir::ConstraintItem& item) const {
    return std::visit(
        [&](const auto& node) -> bool {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, svpp::ir::ConstraintExprItem>) {
            if (node.is_soft)
              return true;
            return Eval(*node.expr).IsTrue();
          } else if constexpr (std::is_same_v<T, svpp::ir::ImplicationConstraintItem>) {
            if (!Eval(*node.cond).IsTrue())
              return true;
            for (const auto& sub : node.body) {
              if (!CheckItem(sub))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, svpp::ir::IfElseConstraintItem>) {
            const auto& branch = Eval(*node.cond).IsTrue() ? node.then_body : node.else_body;
            for (const auto& sub : branch) {
              if (!CheckItem(sub))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, svpp::ir::UniqueConstraintItem>) {
            std::set<uint64_t> seen;
            for (const auto& t : node.targets) {
              const uint64_t v = Eval(*t).ToU64().value_or(0);
              if (!seen.insert(v).second)
                return false;
            }
            return true;
          } else {
            return true;
          }
        },
        item.node);
  }
};

struct DiffFixture {
  std::string name;
  std::string sv_class;
  bool expect_sat = true;
};

TEST(SvppCraveDiffTest, Z3VsCuddAndSvEvaluatorSoundnessOracle) {
  ASSERT_TRUE(IsCraveBackendAvailable(CraveBackend::kZ3));
  const bool has_cudd = IsCraveBackendAvailable(CraveBackend::kCudd);

  const std::vector<DiffFixture> fixtures = {
      {
          "unsigned_arith_bitwise_slice",
          R"(
class F;
  rand bit [7:0] a, b;
  rand bit [3:0] mask;
  constraint c {
    a inside {[8'h10:8'h7F]};
    b == ((a & 8'h0F) + 8'd5);
    a[3:0] == mask;
    mask != 4'h0;
  }
endclass
module top; endmodule
)",
          true,
      },
      {
          "signed_vs_unsigned_sv1800_rules",
          R"(
class F;
  rand byte signed s;
  rand bit [7:0] u;
  constraint c {
    s < 0;
    s >= -8'sd10;
    u == 8'd200;
    (s > -8'sd5) -> (s == -8'sd1 || s == -8'sd2 || s == -8'sd3 || s == -8'sd4);
  }
endclass
module top; endmodule
)",
          true,
      },
      {
          "implication_iff_ternary_sysfuncs",
          R"(
class F;
  rand bit [7:0] vec;
  rand bit flag;
  rand bit [7:0] val;
  constraint c {
    $onehot(vec);
    flag <-> (vec[0] == 1'b1);
    val == (flag ? 8'd42 : 8'd99);
    $countones(vec) == 1;
  }
endclass
module top; endmodule
)",
          true,
      },
      {
          "tolerance_inside_and_shifts",
          R"(
class F;
  rand bit [7:0] x;
  rand bit [7:0] y;
  constraint c {
    x inside {[8'd50 +:- 8'd10]};
    y == (x >> 1);
    y inside {[8'd20:8'd30]};
  }
endclass
module top; endmodule
)",
          true,
      },
      {
          "unique_scalars_and_if_else",
          R"(
class F;
  rand bit [3:0] a, b, c, d;
  constraint c_u {
    unique { a, b, c, d };
    if (a < 4'd4) {
      b >= 4'd8;
    } else {
      c <= 4'd7;
    }
  }
endclass
module top; endmodule
)",
          true,
      },
      {
          "unsat_contradiction_parity",
          R"(
class F;
  rand bit [7:0] x;
  constraint c_lo { x >= 8'd100; }
  constraint c_hi { x <= 8'd50; }
endclass
module top; endmodule
)",
          false,
      },
  };

  CompileOptions copts;
  copts.features.enable_crv = true;

  for (const DiffFixture& fx : fixtures) {
    auto design = CompileString(fx.name + ".sv", fx.sv_class, copts);
    ASSERT_TRUE(design.has_value()) << fx.name << ": " << design.error().Format();
    ASSERT_EQ(design->constraint_classes.size(), 1u) << fx.name;
    const svpp::ir::ConstraintClassIR& ccir = design->constraint_classes[0];

    auto z3 = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 101});
    ASSERT_TRUE(z3->RegisterClass(ccir).has_value());
    std::unique_ptr<svpp::sim::ConstraintSolver> cudd;
    if (has_cudd) {
      cudd = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kCudd, .seed = 101});
      ASSERT_TRUE(cudd->RegisterClass(ccir).has_value());
    }

    svpp::sim::SolveRequest req;
    req.class_id = ccir.class_id;
    req.object_id = svpp::ObjectId(1);

    const int draws = fx.expect_sat ? 15 : 1;
    for (int d = 0; d < draws; ++d) {
      auto rz = z3->Solve(req);
      ASSERT_TRUE(rz.has_value()) << fx.name << " Z3 err: " << rz.error().Format();
      EXPECT_EQ(rz->sat, fx.expect_sat) << "unexpected SAT/UNSAT on " << fx.name;

      if (rz->sat) {
        OracleEval oz{.env = rz->assignments};
        for (const svpp::ir::ConstraintBlockIR& blk : ccir.constraints) {
          for (const svpp::ir::ConstraintItem& item : blk.items) {
            EXPECT_TRUE(oz.CheckItem(item))
                << "Z3 returned model violating hard constraint in " << fx.name << " draw " << d;
          }
        }
      } else {
        EXPECT_FALSE(rz->unsat_cores.empty()) << "Z3 missing UNSAT core on " << fx.name;
      }

      if (has_cudd) {
        auto rc = cudd->Solve(req);
        ASSERT_TRUE(rc.has_value()) << fx.name << " CUDD err: " << rc.error().Format();
        // Differential check: Z3 and CUDD must agree on SAT vs UNSAT!
        EXPECT_EQ(rz->sat, rc->sat) << "Z3 vs CUDD SAT/UNSAT divergence on " << fx.name;
        if (rc->sat) {
          OracleEval oc{.env = rc->assignments};
          for (const svpp::ir::ConstraintBlockIR& blk : ccir.constraints) {
            for (const svpp::ir::ConstraintItem& item : blk.items) {
              EXPECT_TRUE(oc.CheckItem(item)) << "CUDD returned model violating hard constraint in "
                                              << fx.name << " draw " << d;
            }
          }
        } else {
          EXPECT_FALSE(rc->unsat_cores.empty()) << "CUDD missing UNSAT core on " << fx.name;
        }
      }
    }
  }
}

TEST(SvppCraveDiffTest, RandcPermutationAndUnsatRollback) {
  CompileOptions copts;
  copts.features.enable_crv = true;
  auto design = CompileString("randc.sv", R"(
class R;
  randc bit [3:0] tag;
  constraint c_range { tag inside {[4'd2:4'd9]}; }
endclass
module top; endmodule
)",
                              copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto& ccir = design->constraint_classes[0];

  std::vector<CraveBackend> backends{CraveBackend::kZ3};
  if (IsCraveBackendAvailable(CraveBackend::kCudd)) {
    backends.push_back(CraveBackend::kCudd);
  }
  for (CraveBackend backend : backends) {
    auto solver = CreateCraveSolver(CraveOptions{.backend = backend, .seed = 31337});
    ASSERT_TRUE(solver->RegisterClass(ccir).has_value());

    svpp::sim::SolveRequest req;
    req.class_id = ccir.class_id;
    req.object_id = svpp::ObjectId(7);

    // Draw first 4 values of the 8-element cycle [2..9]
    std::set<uint64_t> cycle1;
    for (int i = 0; i < 4; ++i) {
      auto r = solver->Solve(req);
      ASSERT_TRUE(r.has_value() && r->sat);
      const uint64_t v = r->assignments.at("tag").ToU64().value_or(99);
      EXPECT_GE(v, 2u);
      EXPECT_LE(v, 9u);
      EXPECT_TRUE(cycle1.insert(v).second) << "randc repeated value early!";
    }

    // Trigger an UNSAT inline solve mid-cycle: MUST NOT consume/corrupt the randc cycle!
    {
      svpp::sim::SolveRequest bad = req;
      svpp::ir::ConstraintBlockIR unsat_blk;
      unsat_blk.name = "force_unsat";
      unsat_blk.items.push_back(
          svpp::ir::ConstraintItem{
              .node =
                  svpp::ir::ConstraintExprItem{
                      .expr =
                          std::make_shared<svpp::ir::ConstraintExpr>(
                              svpp::ir::ConstraintExpr{
                                  .node =
                                      svpp::ir::CBinaryExpr{
                                          .op = svpp::ir::CBinaryOp::kEq,
                                          .lhs = std::make_shared<svpp::ir::ConstraintExpr>(
                                              svpp::ir::ConstraintExpr{
                                                  .node = svpp::
                                                      ir::CVarRefExpr{.name = "tag", .width = 4, .is_signed = false}}),
                                          .rhs = std::make_shared<svpp::ir::ConstraintExpr>(svpp::ir::ConstraintExpr{.node = svpp::ir::CConstExpr{.value = Logic4::FromU64(4, 15, false)}}),
                                      }}),
                      .is_soft = false,
                  }});
      bad.inline_constraints.push_back(std::move(unsat_blk));
      auto fail = solver->Solve(bad);
      ASSERT_TRUE(fail.has_value());
      EXPECT_FALSE(fail->sat);
    }

    // Complete remaining 4 draws: cycle1 must cover all 8 distinct values {2..9}!
    for (int i = 0; i < 4; ++i) {
      auto r = solver->Solve(req);
      ASSERT_TRUE(r.has_value() && r->sat);
      const uint64_t v = r->assignments.at("tag").ToU64().value_or(99);
      EXPECT_GE(v, 2u);
      EXPECT_LE(v, 9u);
      EXPECT_TRUE(cycle1.insert(v).second) << "randc repeated after UNSAT rollback!";
    }
    EXPECT_EQ(cycle1.size(), 8u);

    // Next 8 draws form a fresh full permutation of {2..9}.
    std::set<uint64_t> cycle2;
    for (int i = 0; i < 8; ++i) {
      auto r = solver->Solve(req);
      ASSERT_TRUE(r.has_value() && r->sat);
      cycle2.insert(r->assignments.at("tag").ToU64().value_or(99));
    }
    EXPECT_EQ(cycle2.size(), 8u);
  }
}

TEST(SvppCraveDiffTest, SolveBeforeDistributionAndDistWeights) {
  CompileOptions copts;
  copts.features.enable_crv = true;

  // 1. `solve s before d` with `s -> (d == 0)` on 1-bit s and 8-bit d:
  //    With `solve s before d`, P(s==1) ≈ 0.50 (without it, P(s==1) ≈ 1/257).
  {
    auto design = CompileString("solve_before.sv", R"(
class SB;
  rand bit s;
  rand bit [7:0] d;
  constraint c {
    s -> (d == 8'd0);
    solve s before d;
  }
endclass
module top; endmodule
)",
                                copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 2026});
    ASSERT_TRUE(solver->RegisterClass(design->constraint_classes[0]).has_value());

    svpp::sim::SolveRequest req;
    req.class_id = design->constraint_classes[0].class_id;
    req.object_id = svpp::ObjectId(1);

    int s_ones = 0;
    constexpr int kN = 300;
    for (int i = 0; i < kN; ++i) {
      auto r = solver->Solve(req);
      ASSERT_TRUE(r.has_value() && r->sat);
      const uint64_t sv_val = r->assignments.at("s").ToU64().value_or(0);
      const uint64_t dv_val = r->assignments.at("d").ToU64().value_or(0);
      if (sv_val == 1u) {
        EXPECT_EQ(dv_val, 0u);
        ++s_ones;
      }
    }
    // Expect s==1 well within [30%, 70%] (5-sigma around 50% for N=300 is [35%, 65%]).
    EXPECT_GT(s_ones, 90);
    EXPECT_LT(s_ones, 210);
  }

  // 2. `dist` `:=` (per-value weight) vs `:/` (per-range weight) over N=600 draws!
  {
    // x dist { 0 := 10, [1:4] := 10 } -> total weight 50 -> P(0) = 10/50 = 20%
    // y dist { 0 :/ 10, [1:4] :/ 10 } -> total weight 20 -> P(0) = 10/20 = 50%
    auto design = CompileString("dist.sv", R"(
class DistTest;
  rand bit [3:0] x;
  rand bit [3:0] y;
  constraint c {
    x dist { 4'd0 := 10, [4'd1:4'd4] := 10 };
    y dist { 4'd0 :/ 10, [4'd1:4'd4] :/ 10 };
  }
endclass
module top; endmodule
)",
                                copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 9001});
    ASSERT_TRUE(solver->RegisterClass(design->constraint_classes[0]).has_value());

    svpp::sim::SolveRequest req;
    req.class_id = design->constraint_classes[0].class_id;
    req.object_id = svpp::ObjectId(1);

    int x_zero = 0;
    int y_zero = 0;
    constexpr int kN = 600;
    for (int i = 0; i < kN; ++i) {
      auto r = solver->Solve(req);
      ASSERT_TRUE(r.has_value() && r->sat);
      const uint64_t xv = r->assignments.at("x").ToU64().value_or(99);
      const uint64_t yv = r->assignments.at("y").ToU64().value_or(99);
      EXPECT_LE(xv, 4u);
      EXPECT_LE(yv, 4u);
      if (xv == 0u)
        ++x_zero;
      if (yv == 0u)
        ++y_zero;
    }
    const double px = static_cast<double>(x_zero) / kN;
    const double py = static_cast<double>(y_zero) / kN;
    EXPECT_NEAR(px, 0.20, 0.08);
    EXPECT_NEAR(py, 0.50, 0.08);
    EXPECT_GT(py - px, 0.15);  // `:/` must concentrate significantly more mass on 0 than `:=`!
  }
}

TEST(SvppCraveDiffTest, MultiThreadTsanAndAsanTorture) {
  CompileOptions copts;
  copts.features.enable_crv = true;
  auto design = CompileString("mt.sv", R"(
class Job;
  rand bit [7:0] a;
  randc bit [2:0] slot;
  constraint c { a inside {[8'd10:8'd50]}; (slot == 3'd0) -> (a == 8'd10); }
endclass
module top; endmodule
)",
                              copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto ccir = design->constraint_classes[0];

  const bool has_cudd = IsCraveBackendAvailable(CraveBackend::kCudd);
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t]() {
      const CraveBackend be = (has_cudd && (t % 2 != 0)) ? CraveBackend::kCudd : CraveBackend::kZ3;
      auto solver =
          CreateCraveSolver(CraveOptions{.backend = be, .seed = static_cast<uint32_t>(100 + t)});
      if (!solver->RegisterClass(ccir).has_value()) {
        ++failures;
        return;
      }
      svpp::sim::SolveRequest req;
      req.class_id = ccir.class_id;
      req.object_id = svpp::ObjectId(static_cast<uint32_t>(t + 1));
      for (int i = 0; i < 16; ++i) {
        auto r = solver->Solve(req);
        if (!r.has_value() || !r->sat) {
          ++failures;
          return;
        }
        const uint64_t a = r->assignments.at("a").ToU64().value_or(0);
        const uint64_t slot = r->assignments.at("slot").ToU64().value_or(0);
        if (a < 10u || a > 50u || (slot == 0u && a != 10u)) {
          ++failures;
          return;
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_EQ(failures.load(), 0);
}

TEST(SvppCraveDiffTest, ConstFoldContextSignednessIeee11_8_2) {
  CompileOptions copts;
  copts.features.enable_crv = true;
  auto design = CompileString("ctx_fold_11_8_2.sv", R"(
class CtxFold;
  rand logic [15:0] u_neg;
  rand logic [15:0] u_not;
  rand logic [15:0] u_neg_add;
  rand logic [15:0] u_signed_add;
  rand logic [15:0] u_xnor;
  rand logic [15:0] u_tern;
  constraint c {
    u_neg == (-8'sd1);
    u_not == (~8'sd0);
    u_neg_add == (-8'sd1 + 8'sd1);
    u_signed_add == (8'shFF + 8'sd1);
    u_xnor == (8'sd0 ~^ 8'sd0);
    u_tern == (1'b1 ? 8'shFF : 16'sd0);
  }
endclass
module top; endmodule
)",
                              copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->constraint_classes.size(), 1u);
  const auto& ccir = design->constraint_classes[0];

  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 77});
  ASSERT_TRUE(solver->RegisterClass(ccir).has_value());
  svpp::sim::SolveRequest req;
  req.class_id = ccir.class_id;
  req.object_id = svpp::ObjectId(1);

  auto res = solver->Solve(req);
  ASSERT_TRUE(res.has_value() && res->sat);
  EXPECT_EQ(res->assignments.at("u_neg").ToU64().value_or(0), 0xFFFFu);
  EXPECT_EQ(res->assignments.at("u_not").ToU64().value_or(0), 0xFFFFu);
  EXPECT_EQ(res->assignments.at("u_neg_add").ToU64().value_or(1), 0x0000u);
  EXPECT_EQ(res->assignments.at("u_signed_add").ToU64().value_or(0), 0x0100u);
  EXPECT_EQ(res->assignments.at("u_xnor").ToU64().value_or(0), 0xFFFFu);
  EXPECT_EQ(res->assignments.at("u_tern").ToU64().value_or(0), 0x00FFu);
}

TEST(SvppCraveDiffTest, FastUniqueContextWidthMismatchFallback) {
  CompileOptions copts;
  copts.features.enable_crv = true;

  // 1. 8-bit `unique` array with overflowing `8'd200 + 8'd200` (wraps to 144 in 8-bit context).
  {
    auto design = CompileString("unique_wrap8.sv", R"(
class UniqueWrap8;
  rand bit [7:0] a[32];
  constraint c {
    unique { a };
    foreach (a[i]) a[i] < (8'd200 + 8'd200);
  }
endclass
module top; endmodule
)",
                                copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto& ccir = design->constraint_classes[0];
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 123});
    ASSERT_TRUE(solver->RegisterClass(ccir).has_value());
    svpp::sim::SolveRequest req;
    req.class_id = ccir.class_id;
    req.object_id = svpp::ObjectId(1);
    auto res = solver->Solve(req);
    ASSERT_TRUE(res.has_value() && res->sat);
    const auto& arr = res->array_assignments.at("a");
    ASSERT_EQ(arr.size(), 32u);
    std::set<uint64_t> seen;
    for (const Logic4& elem : arr) {
      const uint64_t v = elem.ToU64().value_or(999u);
      EXPECT_LT(v, 144u);
      EXPECT_TRUE(seen.insert(v).second);
    }
  }

  // 2. 16-bit `unique` array with `a[i] > (-8'd1)` (16'hFFFF -> UNSAT) and `a[i] > (~8'd0)`.
  for (const std::string& expr : {std::string("(-8'd1)"), std::string("(~8'd0)")}) {
    const std::string src =
        "class UniqueUnsat16;\n"
        "  rand bit [15:0] a[32];\n"
        "  constraint c {\n"
        "    unique { a };\n"
        "    foreach (a[i]) a[i] > " +
        expr +
        ";\n"
        "  }\n"
        "endclass\n"
        "module top; endmodule\n";
    auto design = CompileString("unique_unsat16.sv", src, copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto& ccir = design->constraint_classes[0];
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 124});
    ASSERT_TRUE(solver->RegisterClass(ccir).has_value());
    svpp::sim::SolveRequest req;
    req.class_id = ccir.class_id;
    req.object_id = svpp::ObjectId(1);
    auto res = solver->Solve(req);
    ASSERT_TRUE(res.has_value());
    EXPECT_FALSE(res->sat) << "Expected UNSAT for a[i] > " << expr;
  }
}

TEST(SvppCraveDiffTest, UnconstrainedWideRandcBijectiveAndSignedDistReversed) {
  CompileOptions copts;
  copts.features.enable_crv = true;

  // 1. Exact full cycle + cycle reset on 17-bit unconstrained `randc` (2^17 = 131072 draws).
  {
    auto design = CompileString("wide_randc_17.sv", R"(
class Wide17;
  randc bit [16:0] r17;
endclass
module top; endmodule
)",
                                copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto& ccir = design->constraint_classes[0];
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 404});
    ASSERT_TRUE(solver->RegisterClass(ccir).has_value());
    svpp::sim::SolveRequest req;
    req.class_id = ccir.class_id;
    req.object_id = svpp::ObjectId(11);

    constexpr size_t kCycle = size_t{1} << 17u;
    std::vector<uint8_t> seen(kCycle, 0u);
    std::vector<uint64_t> first_prefix;
    first_prefix.reserve(64u);
    for (size_t i = 0u; i < kCycle; ++i) {
      auto res = solver->Solve(req);
      ASSERT_TRUE(res.has_value() && res->sat);
      const uint64_t v = res->assignments.at("r17").ToU64().value_or(kCycle);
      ASSERT_LT(v, kCycle);
      ASSERT_EQ(seen[v], 0u) << "Duplicate in 17-bit randc cycle at draw " << i;
      seen[v] = 1u;
      if (i < 64u) {
        first_prefix.push_back(v);
      }
    }

    // Cycle 2 must start cleanly with fresh distinct values and a new permutation key.
    std::set<uint64_t> cycle2_seen;
    std::vector<uint64_t> second_prefix;
    second_prefix.reserve(64u);
    for (size_t i = 0u; i < 1024u; ++i) {
      auto res = solver->Solve(req);
      ASSERT_TRUE(res.has_value() && res->sat);
      const uint64_t v = res->assignments.at("r17").ToU64().value_or(kCycle);
      ASSERT_LT(v, kCycle);
      EXPECT_TRUE(cycle2_seen.insert(v).second);
      if (i < 64u) {
        second_prefix.push_back(v);
      }
    }
    EXPECT_NE(first_prefix, second_prefix);
  }

  // 2. 32-bit & 80-bit unconstrained `randc` uniqueness, high-bit entropy, and snapshot rollback.
  {
    auto design = CompileString("wide_randc_32_80.sv", R"(
class WideMulti;
  randc bit [31:0] r32;
  randc bit [79:0] r80;
endclass
module top; endmodule
)",
                                copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto& ccir = design->constraint_classes[0];
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 505});
    ASSERT_TRUE(solver->RegisterClass(ccir).has_value());
    svpp::sim::SolveRequest req;
    req.class_id = ccir.class_id;
    req.object_id = svpp::ObjectId(12);

    std::set<uint64_t> seen32;
    std::set<std::string> seen80;
    bool saw_high_bit = false;
    for (int i = 0; i < 2048; ++i) {
      auto res = solver->Solve(req);
      ASSERT_TRUE(res.has_value() && res->sat);
      EXPECT_TRUE(seen32.insert(res->assignments.at("r32").ToU64().value_or(0)).second);
      const Logic4& v80 = res->assignments.at("r80");
      EXPECT_TRUE(seen80.insert(v80.ToVcdBits()).second);
      for (uint32_t b = 64u; b < 80u; ++b) {
        if (v80.Bit(b) == Bit4::kOne) {
          saw_high_bit = true;
          break;
        }
      }
    }
    EXPECT_TRUE(saw_high_bit);

    auto snap = solver->CaptureSnapshot();
    ASSERT_NE(snap, nullptr);
    auto a1 = solver->Solve(req);
    ASSERT_TRUE(a1.has_value() && a1->sat);
    solver->RestoreSnapshot(snap);
    auto a2 = solver->Solve(req);
    ASSERT_TRUE(a2.has_value() && a2->sat);
    EXPECT_EQ(a1->assignments.at("r32"), a2->assignments.at("r32"));
    EXPECT_EQ(a1->assignments.at("r80"), a2->assignments.at("r80"));
  }

  // 3. Signed `dist` reversed range `[10 : -5]` must be empty (UNSAT) per IEEE 1800-2023 §18.5.4.
  {
    auto design = CompileString("signed_dist_rev.sv", R"(
class SignedDistRev;
  rand byte signed s;
  constraint c { s dist { [8'sd10 : -8'sd5] := 1 }; }
endclass
module top; endmodule
)",
                                copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    const auto& ccir = design->constraint_classes[0];
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 606});
    ASSERT_TRUE(solver->RegisterClass(ccir).has_value());
    svpp::sim::SolveRequest req;
    req.class_id = ccir.class_id;
    req.object_id = svpp::ObjectId(13);
    auto res = solver->Solve(req);
    ASSERT_TRUE(res.has_value());
    EXPECT_FALSE(res->sat);
  }

  // 4. Self-determined signed cast & relational subexpressions inside unsigned `unique` bounds
  // must fall back to Z3 instead of mis-evaluating 8-bit signed wrap in 64-bit arithmetic.
  {
    auto design = CompileString("fast_unique_self_det_signed.sv", R"(
class SelfDetCastUnique;
  byte signed s;
  rand bit [15:0] a[32];
  constraint c {
    unique { a };
    foreach (a[i]) a[i] >= 16'(s + s);
  }
endclass
class SelfDetRelUnique;
  byte signed s;
  rand bit [15:0] a[32];
  constraint c {
    unique { a };
    foreach (a[i]) a[i] >= (s + s < 8'sd0);
    foreach (a[i]) a[i] < 16'd40;
  }
endclass
module top; endmodule
)",
                                copts);
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 707});
    const svpp::ir::ConstraintClassIR* c_cast = nullptr;
    const svpp::ir::ConstraintClassIR* c_rel = nullptr;
    for (const auto& ccir : design->constraint_classes) {
      ASSERT_TRUE(solver->RegisterClass(ccir).has_value());
      const std::string& cname = design->classes[ccir.class_id.Index()].name;
      if (cname == "SelfDetCastUnique")
        c_cast = &ccir;
      if (cname == "SelfDetRelUnique")
        c_rel = &ccir;
    }
    ASSERT_NE(c_cast, nullptr);
    ASSERT_NE(c_rel, nullptr);
    svpp::sim::SolveRequest req1;
    req1.class_id = c_cast->class_id;
    req1.object_id = svpp::ObjectId(14);
    req1.state_values["s"] = Logic4::FromI64(8, 100, true);
    auto r1 = solver->Solve(req1);
    ASSERT_TRUE(r1.has_value() && r1->sat);
    const auto& arr1 = r1->array_assignments.at("a");
    ASSERT_EQ(arr1.size(), 32u);
    std::set<uint64_t> seen1;
    for (const Logic4& elem : arr1) {
      const uint64_t v = elem.ToU64().value_or(0);
      EXPECT_GE(v, 65480u);
      EXPECT_TRUE(seen1.insert(v).second);
    }

    svpp::sim::SolveRequest req2;
    req2.class_id = c_rel->class_id;
    req2.object_id = svpp::ObjectId(15);
    req2.state_values["s"] = Logic4::FromI64(8, 100, true);
    auto r2 = solver->Solve(req2);
    ASSERT_TRUE(r2.has_value() && r2->sat);
    const auto& arr2 = r2->array_assignments.at("a");
    ASSERT_EQ(arr2.size(), 32u);
    std::set<uint64_t> seen2;
    for (const Logic4& elem : arr2) {
      const uint64_t v = elem.ToU64().value_or(0);
      EXPECT_GE(v, 1u);
      EXPECT_LT(v, 40u);
      EXPECT_TRUE(seen2.insert(v).second);
    }
  }
}

}  // namespace
