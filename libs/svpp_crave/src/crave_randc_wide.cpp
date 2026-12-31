// =============================================================================
// crave_randc_wide.cpp — Wide `randc`, Scalable `unique` & Constant Folding
// =============================================================================
//
// Architectural invariants:
//   * Wide `randc` (`width > crave::randc_max_bitsize`, i.e., > 16 bits,
//     including > 64-bit vectors) maintains per-`(ObjectId, field_name)` `Logic4`
//     history exclusions (`$pin_wide_randc_*`). When a solve becomes UNSAT solely
//     because a field exhausted its constrained cycle domain, that field's
//     history is cleared and the solve retries once (IEEE 1800-2023 §18.4.2)
//     while preserving any `<= 16`-bit `randc` states across failed attempts.
//   * Large `unique` arrays (`N >= kFastUniqueArrayThreshold`) whose elements
//     have no cross-element Z3 coupling are sampled in deterministic $O(N)$ time
//     via Floyd's Algorithm + Fisher-Yates shuffle over exact `__int128` interval
//     sets instead of emitting $O(N^2)$ pairwise `NotEqualOpr` Z3 clauses.
//   * Constant folding for `CUnaryExpr` / `CBinaryExpr` / `CTernaryExpr` /
//     `CSliceExpr` / `CCastExpr` strictly preserves IEEE 1800-2023 §11.6
//     context-determined bit widths and signedness.
// =============================================================================

/// @file crave_randc_wide.cpp
/// @brief Wide `randc` history-exclusion solver, $O(N)$ `unique` sampler, and IR constant folder.

#include <fmt/format.h>

#include <algorithm>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

// -----------------------------------------------------------------------------
// Exact `__int128` interval-set & uniform sampling helpers
// -----------------------------------------------------------------------------

[[nodiscard]] std::pair<WideInt128, WideInt128> FullBounds128(uint32_t width, bool is_signed) {
  if (!is_signed) {
    return {WideInt128{0}, (WideInt128{1} << width) - WideInt128{1}};
  }
  const WideInt128 half = WideInt128{1} << (width - 1u);
  return {-half, half - WideInt128{1}};
}

[[nodiscard]] FastDomainIntervals ClampInterval128(WideInt128 lo, WideInt128 hi,
                                                   std::pair<WideInt128, WideInt128> bounds) {
  const WideInt128 clo = std::max(lo, bounds.first);
  const WideInt128 chi = std::min(hi, bounds.second);
  return (clo <= chi) ? FastDomainIntervals{{clo, chi}} : FastDomainIntervals{};
}

[[nodiscard]] FastDomainIntervals IntersectDomains128(const FastDomainIntervals& a,
                                                      const FastDomainIntervals& b) {
  FastDomainIntervals out;
  for (size_t i = 0u, j = 0u; i < a.size() && j < b.size();) {
    const WideInt128 lo = std::max(a[i].first, b[j].first);
    const WideInt128 hi = std::min(a[i].second, b[j].second);
    if (lo <= hi) {
      out.emplace_back(lo, hi);
    }
    if (a[i].second < b[j].second) {
      ++i;
    } else {
      ++j;
    }
  }
  return out;
}

[[nodiscard]] FastDomainIntervals UnionDomains128(const FastDomainIntervals& a,
                                                  const FastDomainIntervals& b) {
  if (a.empty()) {
    return b;
  }
  if (b.empty()) {
    return a;
  }
  FastDomainIntervals out;
  out.reserve(a.size() + b.size());
  auto append = [&](const std::pair<WideInt128, WideInt128>& iv) {
    if (out.empty() || iv.first > out.back().second + WideInt128{1}) {
      out.push_back(iv);
    } else {
      out.back().second = std::max(out.back().second, iv.second);
    }
  };
  for (size_t i = 0u, j = 0u; i < a.size() || j < b.size();) {
    if (j >= b.size() || (i < a.size() && a[i].first <= b[j].first)) {
      append(a[i++]);
    } else {
      append(b[j++]);
    }
  }
  return out;
}

[[nodiscard]] FastDomainIntervals ComplementDomain128(const FastDomainIntervals& a,
                                                      std::pair<WideInt128, WideInt128> bounds) {
  if (a.empty()) {
    return FastDomainIntervals{bounds};
  }
  FastDomainIntervals out;
  out.reserve(a.size() + 1u);
  WideInt128 cur = bounds.first;
  for (const auto& [lo, hi] : a) {
    if (lo > cur) {
      out.emplace_back(cur, lo - WideInt128{1});
    }
    cur = hi + WideInt128{1};
  }
  if (cur <= bounds.second) {
    out.emplace_back(cur, bounds.second);
  }
  return out;
}

[[nodiscard]] WideUint128 DomainCardinality128(const FastDomainIntervals& dom) {
  WideUint128 total{0};
  for (const auto& [lo, hi] : dom) {
    total += static_cast<WideUint128>(hi - lo) + WideUint128{1};
  }
  return total;
}

[[nodiscard]] WideUint128 DrawUniformU128(const WideUint128& total, std::mt19937& rng) {
  if (total <= WideUint128{1}) {
    return WideUint128{0};
  }
  auto draw64 = [&]() noexcept {
    return static_cast<uint64_t>(rng()) | (static_cast<uint64_t>(rng()) << 32u);
  };
  if (total <= (WideUint128{1} << 32u)) {
    const uint64_t n = static_cast<uint64_t>(total);
    if (n == (uint64_t{1} << 32u)) {
      return static_cast<WideUint128>(rng());
    }
    const auto bound = static_cast<uint32_t>(n);
    const uint32_t threshold = (uint32_t{0} - bound) % bound;
    uint32_t r = rng();
    while (r < threshold) {
      r = rng();
    }
    return static_cast<WideUint128>(r % bound);
  }
  if (total == (WideUint128{1} << 64u)) {
    return static_cast<WideUint128>(draw64());
  }
  const uint64_t bound = static_cast<uint64_t>(total);
  const uint64_t threshold = (uint64_t{0} - bound) % bound;
  uint64_t r = draw64();
  while (r < threshold) {
    r = draw64();
  }
  return static_cast<WideUint128>(r % bound);
}

// -----------------------------------------------------------------------------
// Fast-unique domain extraction helpers
// -----------------------------------------------------------------------------

void CollectItemNonSizeRefs(const ir::ConstraintItem& item, std::unordered_set<std::string>& out) {
  auto sub_e = [&](const ir::ConstraintExprPtr& p) {
    if (p) {
      CollectExprNonSizeRefs(*p, out);
    }
  };
  auto sub_i = [&](const std::vector<ir::ConstraintItem>& items) {
    for (const ir::ConstraintItem& s : items) {
      CollectItemNonSizeRefs(s, out);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          sub_e(node.expr);
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          sub_e(node.target);
          for (const ir::DistItemIR& di : node.items) {
            sub_e(di.low);
            sub_e(di.high);
            sub_e(di.weight);
          }
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          out.insert(node.before.begin(), node.before.end());
          out.insert(node.after.begin(), node.after.end());
          for (const auto& e : node.before_exprs) {
            sub_e(e);
          }
          for (const auto& e : node.after_exprs) {
            sub_e(e);
          }
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          sub_e(node.cond);
          sub_i(node.body);
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          sub_e(node.cond);
          sub_i(node.then_body);
          sub_i(node.else_body);
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          for (const auto& t : node.targets) {
            sub_e(t);
          }
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          if (!node.array_name.starts_with("__fixed:")) {
            out.insert(node.array_name);
          }
          sub_i(node.body);
        }
      },
      item.node);
}

struct FastUniqueCand {
  FastUniqueArraySpec spec;
  bool has_unique = false;
  bool has_foreach_bound = false;
  bool disqualified = false;
  std::vector<const ir::ConstraintItem*> items;
  std::vector<std::string> block_names;
};

[[nodiscard]] FastDomainIntervals MapUnsignedIntervalToSigned(WideInt128 ulo, WideInt128 uhi,
                                                              uint32_t ew) {
  const WideInt128 mod = WideInt128{1} << ew;
  const WideInt128 half = WideInt128{1} << (ew - 1u);
  const WideInt128 clo = std::max(ulo, WideInt128{0});
  const WideInt128 chi = std::min(uhi, mod - WideInt128{1});
  if (clo > chi) {
    return {};
  }
  FastDomainIntervals out;
  if (chi >= half) {
    out.emplace_back(std::max(clo, half) - mod, chi - mod);
  }
  if (clo < half) {
    const WideInt128 phi = std::min(chi, half - WideInt128{1});
    if (!out.empty() && clo == out.back().second + WideInt128{1}) {
      out.back().second = phi;
    } else {
      out.emplace_back(clo, phi);
    }
  }
  return out;
}

[[nodiscard]] bool IsContextWidthInvariantBound(
    const ir::ConstraintExpr& expr, const std::unordered_map<std::string, Logic4>& state_values,
    bool signed_cmp) {
  auto sub = [&](const ir::ConstraintExprPtr& p) {
    return p != nullptr && IsContextWidthInvariantBound(*p, state_values, signed_cmp);
  };
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return !node.value.HasUnknown() && node.value.Width() <= 64u;
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto it = state_values.find(node.name); it != state_values.end()) {
            return !it->second.HasUnknown() && it->second.Width() <= 64u;
          }
          return node.width >= 1u && node.width <= 64u;
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          if (node.op == ir::CUnaryOp::kBitNot) {
            return false;
          }
          if (node.op == ir::CUnaryOp::kMinus) {
            if (!signed_cmp || !node.operand) {
              return false;
            }
            const auto* c = std::get_if<ir::CConstExpr>(&node.operand->node);
            return c != nullptr && !c->value.HasUnknown() && c->value.Width() >= 2u &&
                   c->value.Width() <= 64u && c->value.IsSigned() &&
                   c->value.Bit(c->value.Width() - 1u) == Bit4::kZero;
          }
          return sub(node.operand);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (node.op == ir::CBinaryOp::kBitXnor ||
              (signed_cmp && (node.op < ir::CBinaryOp::kLogAnd || node.op > ir::CBinaryOp::kGe)))
            return false;
          if (node.op >= ir::CBinaryOp::kEq && node.op <= ir::CBinaryOp::kGe && node.lhs &&
              node.rhs && InferConstraintExprSigned(*node.lhs, state_values) &&
              InferConstraintExprSigned(*node.rhs, state_values))
            return IsContextWidthInvariantBound(*node.lhs, state_values, true) &&
                   IsContextWidthInvariantBound(*node.rhs, state_values, true);
          return sub(node.lhs) && sub(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return sub(node.base);
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return node.operand != nullptr &&
                 IsContextWidthInvariantBound(
                     *node.operand, state_values,
                     signed_cmp || InferConstraintExprSigned(*node.operand, state_values));
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          return sub(node.arg);
        }
        return false;
      },
      expr.node);
}

[[nodiscard]] std::optional<FastDomainIntervals> EvalElemRelDomain(
    const FastUniqueArraySpec& sp, ir::CBinaryOp op, const ir::ConstraintExpr& bound_expr,
    std::string_view iter_var, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>& active_rand_vars) {
  std::unordered_set<std::string> refs;
  CollectExprNonSizeRefs(bound_expr, refs);
  if (refs.contains(std::string(iter_var))) {
    return std::nullopt;
  }
  static const std::unordered_map<std::string, int64_t> kEmptyIter;
  const bool expr_signed = InferConstraintExprSigned(bound_expr, state_values);
  const bool signed_cmp = sp.elem_signed && expr_signed;
  if (!IsContextWidthInvariantBound(bound_expr, state_values, signed_cmp)) {
    return std::nullopt;
  }
  const uint32_t ctx_w =
      std::max(sp.elem_width, InferConstraintExprWidth(bound_expr, state_values));
  WideInt128 cv{0};
  if (signed_cmp) {
    const auto v =
        TryEvalConstI64(bound_expr, state_values, kEmptyIter, array_sizes, &active_rand_vars);
    if (!v.has_value()) {
      return std::nullopt;
    }
    cv = static_cast<WideInt128>(*v);
    const auto ctx_b = FullBounds128(ctx_w, true);
    if (cv < ctx_b.first || cv > ctx_b.second) {
      return std::nullopt;
    }
  } else {
    const auto v =
        TryEvalConstU64(bound_expr, state_values, kEmptyIter, array_sizes, &active_rand_vars);
    if (!v.has_value() || *v > MaskForWidth(ctx_w)) {
      return std::nullopt;
    }
    cv = static_cast<WideInt128>(*v);
  }
  const auto bounds = FullBounds128(sp.elem_width, signed_cmp);
  FastDomainIntervals raw =
      (op == ir::CBinaryOp::kEq)    ? ClampInterval128(cv, cv, bounds)
      : (op == ir::CBinaryOp::kNeq) ? ComplementDomain128(ClampInterval128(cv, cv, bounds), bounds)
      : (op == ir::CBinaryOp::kLt)  ? ClampInterval128(bounds.first, cv - WideInt128{1}, bounds)
      : (op == ir::CBinaryOp::kLe)  ? ClampInterval128(bounds.first, cv, bounds)
      : (op == ir::CBinaryOp::kGt)  ? ClampInterval128(cv + WideInt128{1}, bounds.second, bounds)
                                    : ClampInterval128(cv, bounds.second, bounds);
  if (!signed_cmp && sp.elem_signed) {
    // IEEE 1800-2023 §11.8.1: map unsigned comparison bit-patterns onto signed element values.
    FastDomainIntervals mapped;
    for (const auto& [ulo, uhi] : raw) {
      mapped = UnionDomains128(mapped, MapUnsignedIntervalToSigned(ulo, uhi, sp.elem_width));
    }
    return mapped;
  }
  return raw;
}

[[nodiscard]] bool MatchElemIndexExpr(const ir::ConstraintExpr& expr, std::string_view iter_var,
                                      std::string& out_arr) {
  const auto* idx = std::get_if<ir::CArrayIndexExpr>(&expr.node);
  if (idx == nullptr || !idx->field_suffix.empty() || !idx->index) {
    return false;
  }
  const auto* vr = std::get_if<ir::CVarRefExpr>(&idx->index->node);
  if (vr == nullptr || vr->name != iter_var) {
    return false;
  }
  out_arr = idx->array_name;
  return true;
}

[[nodiscard]] bool TryExtractElemDomain(
    const ir::ConstraintExpr& expr, std::string_view iter_var,
    const std::unordered_map<std::string, FastUniqueCand>& cands,
    const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>& active_rand_vars, std::string& out_arr,
    FastDomainIntervals& out_dom) {
  if (const auto* ins = std::get_if<ir::CInsideExpr>(&expr.node); ins != nullptr) {
    if (!ins->value || !MatchElemIndexExpr(*ins->value, iter_var, out_arr)) {
      return false;
    }
    const auto cit = cands.find(out_arr);
    if (cit == cands.end() || cit->second.spec.elem_width > 64u) {
      return false;
    }
    const auto& sp = cit->second.spec;
    FastDomainIntervals acc;
    for (const ir::CInsideRange& r : ins->ranges) {
      if (!r.low || r.is_tol_plus_minus || r.is_tol_plus_pct) {
        return false;
      }
      if (!r.high) {
        const auto eq_d = EvalElemRelDomain(sp, ir::CBinaryOp::kEq, *r.low, iter_var, state_values,
                                            array_sizes, active_rand_vars);
        if (!eq_d.has_value()) {
          return false;
        }
        acc = UnionDomains128(acc, *eq_d);
      } else {
        // IEEE 1800-2023 §11.4.13: `v inside {[lo:hi]}` == `(v >= lo && v <= hi)` (never swapped).
        const auto ge_d = EvalElemRelDomain(sp, ir::CBinaryOp::kGe, *r.low, iter_var, state_values,
                                            array_sizes, active_rand_vars);
        const auto le_d = EvalElemRelDomain(sp, ir::CBinaryOp::kLe, *r.high, iter_var, state_values,
                                            array_sizes, active_rand_vars);
        if (!ge_d.has_value() || !le_d.has_value()) {
          return false;
        }
        acc = UnionDomains128(acc, IntersectDomains128(*ge_d, *le_d));
      }
    }
    out_dom = std::move(acc);
    return true;
  }
  if (const auto* bin = std::get_if<ir::CBinaryExpr>(&expr.node); bin != nullptr) {
    if (!bin->lhs || !bin->rhs) {
      return false;
    }
    if (bin->op == ir::CBinaryOp::kLogAnd) {
      std::string la;
      std::string ra;
      FastDomainIntervals ld;
      FastDomainIntervals rd;
      if (!TryExtractElemDomain(*bin->lhs, iter_var, cands, state_values, array_sizes,
                                active_rand_vars, la, ld) ||
          !TryExtractElemDomain(*bin->rhs, iter_var, cands, state_values, array_sizes,
                                active_rand_vars, ra, rd) ||
          la != ra) {
        return false;
      }
      out_arr = std::move(la);
      out_dom = IntersectDomains128(ld, rd);
      return true;
    }
    if (bin->op < ir::CBinaryOp::kEq || bin->op > ir::CBinaryOp::kGe) {
      return false;
    }
    const bool elem_on_lhs = MatchElemIndexExpr(*bin->lhs, iter_var, out_arr);
    const ir::ConstraintExpr* const_side = bin->rhs.get();
    ir::CBinaryOp eff_op = bin->op;
    if (!elem_on_lhs) {
      if (!MatchElemIndexExpr(*bin->rhs, iter_var, out_arr)) {
        return false;
      }
      const_side = bin->lhs.get();
      eff_op = (eff_op == ir::CBinaryOp::kLt)   ? ir::CBinaryOp::kGt
               : (eff_op == ir::CBinaryOp::kLe) ? ir::CBinaryOp::kGe
               : (eff_op == ir::CBinaryOp::kGt) ? ir::CBinaryOp::kLt
               : (eff_op == ir::CBinaryOp::kGe) ? ir::CBinaryOp::kLe
                                                : eff_op;
    }
    const auto cit = cands.find(out_arr);
    if (cit == cands.end() || cit->second.spec.elem_width > 64u) {
      return false;
    }
    const auto dom = EvalElemRelDomain(cit->second.spec, eff_op, *const_side, iter_var,
                                       state_values, array_sizes, active_rand_vars);
    if (!dom.has_value()) {
      return false;
    }
    out_dom = *dom;
    return true;
  }
  return false;
}

}  // namespace

// -----------------------------------------------------------------------------
// Fast-unique public entry points
// -----------------------------------------------------------------------------

FastUniqueArrayPlan PlanFastUniqueArrays(
    const sim::SolveRequest& req, const std::vector<const ir::RandFieldDecl*>& dedup_fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::unordered_map<std::string, size_t>& array_sizes) {
  FastUniqueArrayPlan plan;
  std::unordered_map<std::string, FastUniqueCand> cands;
  std::unordered_map<std::string, VarInfo> active_rand_vars;

  for (const ir::RandFieldDecl* fp : dedup_fields) {
    const ir::RandFieldDecl& f = *fp;
    bool effective_rand = (f.qual != ir::RandQualifier::kNone);
    if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
      effective_rand = effective_rand && mit->second;
    }
    if (!effective_rand) {
      continue;
    }
    active_rand_vars.emplace(f.name, VarInfo{.id = -1, .is_rand = true});
    if (!f.is_array) {
      continue;
    }
    const auto sit = array_sizes.find(f.name);
    if (sit == array_sizes.end() || sit->second < kFastUniqueArrayThreshold) {
      continue;
    }
    const uint32_t ew = std::max<uint32_t>(1u, f.elem_width);
    FastUniqueCand cand;
    cand.spec.name = f.name;
    cand.spec.length = sit->second;
    cand.spec.elem_width = ew;
    cand.spec.elem_signed = f.elem_signed;
    if (ew <= 64u) {
      cand.spec.domain.push_back(FullBounds128(ew, f.elem_signed));
    }
    cands.emplace(f.name, std::move(cand));
  }
  if (cands.empty()) {
    return plan;
  }

  auto disqualify_item = [&](const ir::ConstraintItem& item) {
    std::unordered_set<std::string> refs;
    CollectItemNonSizeRefs(item, refs);
    for (const std::string& rn : refs) {
      if (const auto cit = cands.find(rn); cit != cands.end()) {
        cit->second.disqualified = true;
      }
    }
  };

  for (const ir::ConstraintBlockIR* blk : blocks) {
    if (blk == nullptr) {
      continue;
    }
    for (const ir::ConstraintItem& item : blk->items) {
      if (blk->is_soft) {
        disqualify_item(item);
        continue;
      }
      if (const auto* uq = std::get_if<ir::UniqueConstraintItem>(&item.node); uq != nullptr) {
        if (uq->targets.size() == 1u && uq->targets[0] != nullptr) {
          if (const auto* vr = std::get_if<ir::CVarRefExpr>(&uq->targets[0]->node);
              vr != nullptr && cands.contains(vr->name)) {
            FastUniqueCand& c = cands[vr->name];
            c.has_unique = true;
            c.items.push_back(&item);
            if (!blk->name.empty()) {
              c.block_names.push_back(blk->name);
            }
            continue;
          }
        }
        disqualify_item(item);
        continue;
      }
      if (const auto* fe = std::get_if<ir::ForeachConstraintItem>(&item.node);
          fe != nullptr && !fe->body.empty()) {
        const ForeachIterRange rng = ResolveForeachRange(fe->array_name, array_sizes);
        std::string target_arr;
        FastDomainIntervals combined_dom;
        bool ok = true;
        for (const ir::ConstraintItem& sub : fe->body) {
          const auto* ei = std::get_if<ir::ConstraintExprItem>(&sub.node);
          if (ei == nullptr || ei->is_soft || ei->is_disable_soft || !ei->expr) {
            ok = false;
            break;
          }
          std::string arr_name;
          FastDomainIntervals sub_dom;
          if (!TryExtractElemDomain(*ei->expr, fe->iter_var, cands, req.state_values, array_sizes,
                                    active_rand_vars, arr_name, sub_dom)) {
            ok = false;
            break;
          }
          if (target_arr.empty()) {
            target_arr = arr_name;
            combined_dom = std::move(sub_dom);
          } else if (target_arr == arr_name) {
            combined_dom = IntersectDomains128(combined_dom, sub_dom);
          } else {
            ok = false;
            break;
          }
        }
        if (ok && !target_arr.empty()) {
          const size_t len = cands[target_arr].spec.length;
          const bool covers_all = (rng.count == len) &&
                                  ((rng.start == 0 && rng.step == 1) ||
                                   (rng.start == static_cast<int64_t>(len - 1u) && rng.step == -1));
          if (covers_all) {
            FastUniqueCand& c = cands[target_arr];
            c.has_foreach_bound = true;
            c.spec.domain = IntersectDomains128(c.spec.domain, combined_dom);
            c.items.push_back(&item);
            if (!blk->name.empty()) {
              c.block_names.push_back(blk->name);
            }
            continue;
          }
        }
        disqualify_item(item);
        continue;
      }
      disqualify_item(item);
    }
  }

  for (auto& [aname, cand] : cands) {
    if (!cand.has_unique || cand.disqualified) {
      continue;
    }
    if (cand.spec.elem_width > 64u && cand.has_foreach_bound) {
      continue;
    }
    if (cand.spec.elem_width <= 64u) {
      cand.spec.cardinality = DomainCardinality128(cand.spec.domain);
      if (cand.spec.cardinality < static_cast<WideUint128>(cand.spec.length)) {
        plan.unsat = true;
        if (!cand.block_names.empty()) {
          plan.unsat_cores.push_back(std::move(cand.block_names));
        }
        return plan;
      }
    }
    for (const ir::ConstraintItem* ip : cand.items) {
      plan.absorbed_items.insert(ip);
    }
    plan.arrays.emplace(aname, std::move(cand.spec));
  }
  return plan;
}

void SampleFastUniqueArrays(const FastUniqueArrayPlan& plan, std::mt19937& active_rng,
                            std::unordered_map<std::string, std::vector<Logic4>>& out_arrays) {
  for (const auto& [aname, spec] : plan.arrays) {
    const size_t n = spec.length;
    std::vector<Logic4> elems;
    elems.reserve(n);
    if (spec.elem_width > 64u) {
      std::unordered_set<std::string> seen;
      seen.reserve(n * 2u);
      for (size_t i = 0u; i < n; ++i) {
        Logic4 v = DrawRandomLogic4(spec.elem_width, spec.elem_signed, active_rng);
        while (!seen.insert(v.ToVcdBits()).second) {
          v = DrawRandomLogic4(spec.elem_width, spec.elem_signed, active_rng);
        }
        elems.push_back(std::move(v));
      }
      out_arrays.emplace(aname, std::move(elems));
      continue;
    }

    // Floyd's Algorithm (F2) for exact uniform without-replacement sampling in O(N) time.
    const WideUint128 m = spec.cardinality;
    std::unordered_set<uint64_t> chosen_set;
    chosen_set.reserve(n * 2u);
    std::vector<uint64_t> chosen;
    chosen.reserve(n);
    for (size_t i = 0u; i < n; ++i) {
      const WideUint128 cand_u = m - static_cast<WideUint128>(n) + static_cast<WideUint128>(i);
      const WideUint128 t_u = DrawUniformU128(cand_u + WideUint128{1}, active_rng);
      const auto t = static_cast<uint64_t>(t_u);
      const auto cand = static_cast<uint64_t>(cand_u);
      if (chosen_set.insert(t).second) {
        chosen.push_back(t);
      } else {
        chosen_set.insert(cand);
        chosen.push_back(cand);
      }
    }
    // Fisher-Yates shuffle for uniformly random element ordering.
    for (size_t i = n; i > 1u; --i) {
      const auto j = static_cast<size_t>(DrawUniformU128(static_cast<WideUint128>(i), active_rng));
      std::swap(chosen[i - 1u], chosen[j]);
    }

    std::vector<WideUint128> prefix;
    prefix.reserve(spec.domain.size());
    WideUint128 acc{0};
    for (const auto& [lo, hi] : spec.domain) {
      acc += static_cast<WideUint128>(hi - lo) + WideUint128{1};
      prefix.push_back(acc);
    }
    for (const uint64_t idx_u : chosen) {
      const WideUint128 k = static_cast<WideUint128>(idx_u);
      const auto it = std::upper_bound(prefix.begin(), prefix.end(), k);
      const size_t iv_i = static_cast<size_t>(it - prefix.begin());
      const WideUint128 prev = (iv_i > 0u) ? prefix[iv_i - 1u] : WideUint128{0};
      const WideInt128 val = spec.domain[iv_i].first + static_cast<WideInt128>(k - prev);
      const uint64_t raw = WideSignedToU64(val);
      elems.push_back(spec.elem_signed
                          ? Logic4::FromI64(spec.elem_width, static_cast<int64_t>(raw), true)
                          : Logic4::FromU64(spec.elem_width, raw, false));
    }
    out_arrays.emplace(aname, std::move(elems));
  }
}

// -----------------------------------------------------------------------------
// Wide `randc` (`> 16` bits) O(1) keyed Feistel bijection & exclusion helpers
// -----------------------------------------------------------------------------

namespace {

[[nodiscard]] uint64_t FeistelMix64(uint64_t val, uint64_t rk) noexcept {
  uint64_t z = val ^ rk;
  z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31u);
}

/// @brief 4-round reversible Feistel bijection on `[0, 2^w - 1]` for any `2 <= w <= 64`.
[[nodiscard]] uint64_t PermuteBitsU64(uint64_t x, uint32_t w, uint64_t k0, uint64_t k1) noexcept {
  const uint32_t lo_bits = w / 2u;
  const uint32_t hi_bits = w - lo_bits;
  const uint64_t lo_mask = (uint64_t{1} << lo_bits) - 1u;
  const uint64_t hi_mask = (uint64_t{1} << hi_bits) - 1u;
  uint64_t l = (x >> lo_bits) & hi_mask;
  uint64_t r = x & lo_mask;
  for (uint32_t rnd = 0u; rnd < 4u; ++rnd) {
    const uint64_t rk_a = k0 ^ (k1 * (2u * rnd + 1u)) ^ (0x9E3779B97F4A7C15ULL * (rnd + 1u));
    const uint64_t rk_b = k1 ^ (k0 * (2u * rnd + 2u)) ^ (0xD1B54A32D192ED03ULL * (rnd + 1u));
    l = (l ^ FeistelMix64(r, rk_a)) & hi_mask;
    r = (r ^ FeistelMix64(l, rk_b)) & lo_mask;
  }
  return (l << lo_bits) | r;
}

}  // namespace

Logic4 SampleUnconstrainedWideRandc(uint32_t width, bool is_signed,
                                    const std::vector<Logic4>& history, std::mt19937& active_rng) {
  for (int attempt = 0; attempt < 16; ++attempt) {
    Logic4 cand = DrawRandomLogic4(width, is_signed, active_rng);
    if (history.empty() || std::ranges::find(history, cand) == history.end()) {
      return cand;
    }
  }
  return DrawRandomLogic4(width, is_signed, active_rng);
}

Logic4 NextUnconstrainedWideRandc(WideRandcPermState& state, uint32_t width, bool is_signed,
                                  std::mt19937& active_rng) {
  auto draw_u64 = [&active_rng]() noexcept {
    return static_cast<uint64_t>(active_rng()) | (static_cast<uint64_t>(active_rng()) << 32u);
  };
  if (!state.initialized || state.width != width) {
    state = WideRandcPermState{draw_u64(), draw_u64(), 0u, width, true};
  }
  const uint64_t k0 = state.key0;
  const uint64_t k1 = state.key1;
  const uint64_t w0 = PermuteBitsU64(state.counter, std::min<uint32_t>(width, 64u), k0, k1);
  if ((++state.counter == 0u && width >= 64u) ||
      (width < 64u && state.counter == (uint64_t{1} << width))) {
    state.counter = 0u;
    state.key0 = draw_u64();
    state.key1 = draw_u64();
  }
  if (width <= 64u) {
    return Logic4::FromU64(width, w0, is_signed);
  }
  Logic4 out = Logic4::Zero(width, is_signed);
  for (uint32_t wi = 0u; wi * 64u < width; ++wi) {
    const uint64_t word =
        (wi == 0u) ? w0
                   : FeistelMix64(w0 ^ (static_cast<uint64_t>(wi) * 0x9E3779B97F4A7C15ULL),
                                  k0 ^ (k1 + static_cast<uint64_t>(wi) * 0xBF58476D1CE4E5B9ULL));
    const uint32_t base = wi * 64u;
    for (uint32_t b = base, end = std::min(width, base + 64u); b < end; ++b) {
      out.SetBit(b, (((word >> (b - base)) & 1u) != 0u) ? Bit4::kOne : Bit4::kZero);
    }
  }
  return out;
}

void EmitWideRandcExclusions(crave::Context& ctx, crave::ConstraintManager& cm,
                             std::unordered_set<std::string>& emitted_names, int& next_local_cid,
                             const std::string& field_name, const VarInfo& vi,
                             const std::vector<Logic4>& history) {
  crave::FixWidthVisitor fwv;
  for (size_t i = 0u; i < history.size(); ++i) {
    crave::NodePtr neq(new crave::NotEqualOpr(vi.node, MakeCraveConstant(history[i])));
    const int cid = next_local_cid++;
    const std::string cname = fmt::format("$pin_wide_randc_{}_{}", field_name, i);
    emitted_names.insert(cname);
    cm.makeConstraint(cname, cid, fwv.fixWidth(*neq), &ctx, /*is_soft=*/false, /*is_cover=*/false);
  }
}

}  // namespace svpp::crave_adapter::detail
