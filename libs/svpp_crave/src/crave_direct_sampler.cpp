// =============================================================================
// crave_direct_sampler.cpp — Zero-Z3 Exact `__int128` Interval-Set Direct Sampler
// =============================================================================
//
// Architectural invariants:
//   * Extracts single-variable non-`randc`, non-`dist`, non-`solve-before`
//     partitions (`1 <= width <= 64`, `!isBool()`) expressible in exact `__int128`
//     closed-interval-set algebra (zero Z3 context construction).
//   * Matches CRAVE `metaSMTNodeVisitorImpl` width/signedness semantics:
//     - `<, <=, >, >=, RangeExpr` in mathematical `__int128`.
//     - `==, !=, Inside` via exact `w_cmp`-bit bit-patterns (with zero/sign
//       extension of `v` and constants for mixed signed/unsigned).
//   * Re-reads live `StateVarRefExpr` values via `constantValue()` on every solve.
//   * Applies soft constraints in reverse declaration priority order
//     (IEEE 1800-2023 §18.5.14) and populates `inactive_softs` / `unsat_cores`.
// =============================================================================

/// @file crave_direct_sampler.cpp
/// @brief Zero-Z3 direct-sampling partition extractor and `__int128` interval-set solver.

#include <algorithm>
#include <chrono>
#include <crave/ir/ConstraintPartition.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/VariableContainer.hpp>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if !defined(__SIZEOF_INT128__) || defined(SVPP_FORCE_BOOST_INT128)
#include <boost/multiprecision/cpp_int.hpp>
#endif

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

#if defined(__SIZEOF_INT128__) && !defined(SVPP_FORCE_BOOST_INT128)
__extension__ using Int128 = __int128;
__extension__ using Uint128 = unsigned __int128;
#else
using Int128 = boost::multiprecision::int128_t;
using Uint128 = boost::multiprecision::uint128_t;
#endif

// Sorted, disjoint, non-adjacent closed intervals `[lo, hi]` with `lo <= hi`.
using DomainSet = std::vector<std::pair<Int128, Int128>>;
using ReadRefMap = std::unordered_map<int, std::shared_ptr<crave::ReferenceExpression>>;

constexpr uint32_t kMaxDirectCmpWidth = 126u;

[[nodiscard]] Uint128 MaskU128(uint32_t w) {
  if (w == 0u) {
    return Uint128{0};
  }
  return (w >= 128u) ? std::numeric_limits<Uint128>::max() : ((Uint128{1} << w) - Uint128{1});
}

[[nodiscard]] Int128 SignedValueFromBits(uint64_t raw, uint32_t w) {
  if (w == 0u) {
    return Int128{0};
  }
  const uint64_t m = MaskForWidth(w);
  const uint64_t bits = raw & m;
  if ((bits & (uint64_t{1} << (w - 1u))) != 0u) {
    return static_cast<Int128>(static_cast<int64_t>(w >= 64u ? bits : (bits | ~m)));
  }
  return static_cast<Int128>(bits);
}

[[nodiscard]] Uint128 ExtendPatternU128(uint64_t raw, uint32_t base_w, bool is_signed,
                                        uint32_t target_w) {
  const uint64_t masked = raw & MaskForWidth(base_w);
  Uint128 pat = static_cast<Uint128>(masked);
  if (is_signed && base_w > 0u && target_w > base_w &&
      (masked & (uint64_t{1} << (base_w - 1u))) != 0u) {
    pat |= (MaskU128(target_w) ^ MaskU128(base_w));
  }
  return pat & MaskU128(target_w);
}

[[nodiscard]] std::pair<Int128, Int128> FullBounds(uint32_t width, bool is_signed) {
  if (!is_signed) {
    return {Int128{0}, (Int128{1} << width) - Int128{1}};
  }
  const Int128 half = Int128{1} << (width - 1u);
  return {-half, half - Int128{1}};
}

[[nodiscard]] DomainSet ClampInterval(Int128 lo, Int128 hi, std::pair<Int128, Int128> bounds) {
  const Int128 clo = std::max(lo, bounds.first);
  const Int128 chi = std::min(hi, bounds.second);
  return (clo <= chi) ? DomainSet{{clo, chi}} : DomainSet{};
}

[[nodiscard]] DomainSet IntersectDomains(const DomainSet& a, const DomainSet& b) {
  DomainSet out;
  for (size_t i = 0u, j = 0u; i < a.size() && j < b.size();) {
    const Int128 lo = std::max(a[i].first, b[j].first);
    const Int128 hi = std::min(a[i].second, b[j].second);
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

[[nodiscard]] DomainSet UnionDomains(const DomainSet& a, const DomainSet& b) {
  if (a.empty()) {
    return b;
  }
  if (b.empty()) {
    return a;
  }
  DomainSet out;
  out.reserve(a.size() + b.size());
  auto append = [&](const std::pair<Int128, Int128>& iv) {
    if (out.empty() || iv.first > out.back().second + Int128{1}) {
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

[[nodiscard]] DomainSet ComplementDomain(const DomainSet& a, std::pair<Int128, Int128> bounds) {
  if (a.empty()) {
    return DomainSet{bounds};
  }
  DomainSet out;
  out.reserve(a.size() + 1u);
  Int128 cur = bounds.first;
  for (const auto& [lo, hi] : a) {
    if (lo > cur) {
      out.emplace_back(cur, lo - Int128{1});
    }
    cur = hi + Int128{1};
  }
  if (cur <= bounds.second) {
    out.emplace_back(cur, bounds.second);
  }
  return out;
}

struct EvalAtom {
  bool is_var = false;
  uint32_t base_width = 1u;
  uint32_t eff_width = 1u;
  bool is_signed = false;
  Int128 const_val = 0;
  uint64_t const_raw = 0u;
};

[[nodiscard]] std::optional<EvalAtom> AtomFromConstant(const crave::Constant& c, bool read_val) {
  if (c.isBool() || c.bitsize() == 0u || c.bitsize() > 64u) {
    return std::nullopt;
  }
  const uint32_t cw = c.bitsize();
  const uint64_t raw = read_val ? (c.value() & MaskForWidth(cw)) : 0u;
  const Int128 val =
      read_val ? (c.sign() ? SignedValueFromBits(raw, cw) : static_cast<Int128>(raw)) : Int128{0};
  return EvalAtom{
      .is_var = false,
      .base_width = cw,
      .eff_width = cw,
      .is_signed = c.sign(),
      .const_val = val,
      .const_raw = raw,
  };
}

[[nodiscard]] std::optional<EvalAtom> ExtractAtom(const crave::Node& node, int target_vid,
                                                  const ReadRefMap& read_refs, bool read_live) {
  if (const auto* sde = dynamic_cast<const crave::SelfDeterminedExpr*>(&node); sde != nullptr) {
    return sde->child() ? ExtractAtom(*sde->child(), target_vid, read_refs, read_live)
                        : std::nullopt;
  }
  if (const auto* ext = dynamic_cast<const crave::ExtendExpression*>(&node); ext != nullptr) {
    auto inner =
        ext->child() ? ExtractAtom(*ext->child(), target_vid, read_refs, read_live) : std::nullopt;
    if (!inner.has_value() ||
        static_cast<uint64_t>(inner->eff_width) + ext->value() > kMaxDirectCmpWidth) {
      return std::nullopt;
    }
    inner->eff_width += ext->value();
    return inner;
  }
  if (const auto* ve = dynamic_cast<const crave::VariableExpr*>(&node); ve != nullptr) {
    if (ve->isBool() || ve->bitsize() == 0u || ve->bitsize() > 64u) {
      return std::nullopt;
    }
    const int vid = static_cast<int>(ve->id());
    if (vid == target_vid) {
      return EvalAtom{.is_var = true,
                      .base_width = ve->bitsize(),
                      .eff_width = ve->bitsize(),
                      .is_signed = ve->sign()};
    }
    const auto rit = read_refs.find(vid);
    return (rit != read_refs.end() && rit->second)
               ? AtomFromConstant(rit->second->constantValue(), read_live)
               : std::nullopt;
  }
  if (const auto* c = dynamic_cast<const crave::Constant*>(&node); c != nullptr) {
    return AtomFromConstant(*c, /*read_val=*/true);
  }
  return std::nullopt;
}

enum class RelOp : uint8_t { kEq, kNeq, kLt, kLe, kGt, kGe };

[[nodiscard]] RelOp FlipRelOp(RelOp op) noexcept {
  if (op == RelOp::kLt)
    return RelOp::kGt;
  if (op == RelOp::kLe)
    return RelOp::kGe;
  if (op == RelOp::kGt)
    return RelOp::kLt;
  if (op == RelOp::kGe)
    return RelOp::kLe;
  return op;
}

[[nodiscard]] std::optional<DomainSet> EvalAtomCompare(const EvalAtom& a, const EvalAtom& b,
                                                       RelOp op, std::pair<Int128, Int128> bounds) {
  const uint32_t w_cmp = std::max(a.eff_width, b.eff_width);
  if (w_cmp == 0u || w_cmp > kMaxDirectCmpWidth) {
    return std::nullopt;
  }
  if (!a.is_var && !b.is_var) {
    bool res = false;
    if (op == RelOp::kEq || op == RelOp::kNeq) {
      const Uint128 pa = ExtendPatternU128(a.const_raw, a.base_width, a.is_signed, w_cmp);
      const Uint128 pb = ExtendPatternU128(b.const_raw, b.base_width, b.is_signed, w_cmp);
      res = (op == RelOp::kEq) ? (pa == pb) : (pa != pb);
    } else {
      res = (op == RelOp::kLt)   ? (a.const_val < b.const_val)
            : (op == RelOp::kLe) ? (a.const_val <= b.const_val)
            : (op == RelOp::kGt) ? (a.const_val > b.const_val)
                                 : (a.const_val >= b.const_val);
    }
    return res ? DomainSet{bounds} : DomainSet{};
  }
  if (a.is_var && b.is_var) {
    return (op == RelOp::kEq || op == RelOp::kLe || op == RelOp::kGe) ? DomainSet{bounds}
                                                                      : DomainSet{};
  }

  const EvalAtom& va = a.is_var ? a : b;
  const EvalAtom& ca = a.is_var ? b : a;
  const RelOp eff_op = a.is_var ? op : FlipRelOp(op);

  if (eff_op == RelOp::kEq || eff_op == RelOp::kNeq) {
    const Uint128 c_pat = ExtendPatternU128(ca.const_raw, ca.base_width, ca.is_signed, w_cmp);
    const uint64_t v_low = static_cast<uint64_t>(c_pat & MaskU128(va.base_width));
    if (ExtendPatternU128(v_low, va.base_width, va.is_signed, w_cmp) != c_pat) {
      return (eff_op == RelOp::kEq) ? DomainSet{} : DomainSet{bounds};
    }
    const Int128 val =
        va.is_signed ? SignedValueFromBits(v_low, va.base_width) : static_cast<Int128>(v_low);
    const DomainSet eq_dom = ClampInterval(val, val, bounds);
    return (eff_op == RelOp::kEq) ? eq_dom : ComplementDomain(eq_dom, bounds);
  }

  const Int128 c = ca.const_val;
  const Int128 lo = (eff_op == RelOp::kGt)   ? (c + Int128{1})
                    : (eff_op == RelOp::kGe) ? c
                                             : bounds.first;
  const Int128 hi = (eff_op == RelOp::kLt)   ? (c - Int128{1})
                    : (eff_op == RelOp::kLe) ? c
                                             : bounds.second;
  return ClampInterval(lo, hi, bounds);
}

[[nodiscard]] std::optional<DomainSet> EvalDirectBool(const crave::Node& node, int target_vid,
                                                      const ReadRefMap& read_refs,
                                                      std::pair<Int128, Int128> bounds,
                                                      bool read_live) {
  if (const auto* sde = dynamic_cast<const crave::SelfDeterminedExpr*>(&node); sde != nullptr) {
    return sde->child() ? EvalDirectBool(*sde->child(), target_vid, read_refs, bounds, read_live)
                        : std::nullopt;
  }
  if (const auto* c = dynamic_cast<const crave::Constant*>(&node); c != nullptr) {
    if (!c->isBool()) {
      return std::nullopt;
    }
    return (c->value() != 0u) ? DomainSet{bounds} : DomainSet{};
  }
  if (const auto* n = dynamic_cast<const crave::NotOpr*>(&node); n != nullptr) {
    auto sub = n->child() ? EvalDirectBool(*n->child(), target_vid, read_refs, bounds, read_live)
                          : std::nullopt;
    return sub.has_value() ? std::optional<DomainSet>(ComplementDomain(*sub, bounds))
                           : std::nullopt;
  }
  auto eval_bin_bool = [&](const crave::BinaryOperator& bop,
                           auto&& combine) -> std::optional<DomainSet> {
    if (!bop.lhs() || !bop.rhs()) {
      return std::nullopt;
    }
    auto l = EvalDirectBool(*bop.lhs(), target_vid, read_refs, bounds, read_live);
    auto r = l.has_value() ? EvalDirectBool(*bop.rhs(), target_vid, read_refs, bounds, read_live)
                           : std::nullopt;
    return r.has_value() ? std::optional<DomainSet>(combine(*l, *r)) : std::nullopt;
  };
  if (const auto* la = dynamic_cast<const crave::LogicalAndOpr*>(&node); la != nullptr) {
    return eval_bin_bool(*la, IntersectDomains);
  }
  if (const auto* lo = dynamic_cast<const crave::LogicalOrOpr*>(&node); lo != nullptr) {
    return eval_bin_bool(*lo, UnionDomains);
  }
  if (const auto* liff = dynamic_cast<const crave::LogicalIffOpr*>(&node); liff != nullptr) {
    return eval_bin_bool(*liff, [&](const DomainSet& l, const DomainSet& r) {
      return UnionDomains(IntersectDomains(l, r), IntersectDomains(ComplementDomain(l, bounds),
                                                                   ComplementDomain(r, bounds)));
    });
  }
  if (const auto* rng = dynamic_cast<const crave::RangeExpr*>(&node); rng != nullptr) {
    auto va = rng->a() ? ExtractAtom(*rng->a(), target_vid, read_refs, read_live) : std::nullopt;
    auto lo = rng->b() ? ExtractAtom(*rng->b(), target_vid, read_refs, read_live) : std::nullopt;
    auto hi = rng->c() ? ExtractAtom(*rng->c(), target_vid, read_refs, read_live) : std::nullopt;
    if (!va || !lo || !hi) {
      return std::nullopt;
    }
    auto ge = EvalAtomCompare(*va, *lo, RelOp::kGe, bounds);
    auto le = EvalAtomCompare(*va, *hi, RelOp::kLe, bounds);
    return (ge && le) ? std::optional<DomainSet>(IntersectDomains(*ge, *le)) : std::nullopt;
  }
  if (const auto* ins = dynamic_cast<const crave::Inside*>(&node); ins != nullptr) {
    auto va =
        ins->child() ? ExtractAtom(*ins->child(), target_vid, read_refs, read_live) : std::nullopt;
    if (!va.has_value()) {
      return std::nullopt;
    }
    DomainSet acc;
    for (const crave::Constant& cv : ins->collection()) {
      auto ca = AtomFromConstant(cv, /*read_val=*/true);
      auto eq = ca.has_value() ? EvalAtomCompare(*va, *ca, RelOp::kEq, bounds) : std::nullopt;
      if (!eq.has_value()) {
        return std::nullopt;
      }
      acc = UnionDomains(acc, *eq);
    }
    return acc;
  }

  auto classify_rel = [](const crave::Node& nd) noexcept -> std::optional<RelOp> {
    if (dynamic_cast<const crave::EqualOpr*>(&nd) != nullptr)
      return RelOp::kEq;
    if (dynamic_cast<const crave::NotEqualOpr*>(&nd) != nullptr)
      return RelOp::kNeq;
    if (dynamic_cast<const crave::LessOpr*>(&nd) != nullptr)
      return RelOp::kLt;
    if (dynamic_cast<const crave::LessEqualOpr*>(&nd) != nullptr)
      return RelOp::kLe;
    if (dynamic_cast<const crave::GreaterOpr*>(&nd) != nullptr)
      return RelOp::kGt;
    if (dynamic_cast<const crave::GreaterEqualOpr*>(&nd) != nullptr)
      return RelOp::kGe;
    return std::nullopt;
  };
  const auto rop = classify_rel(node);
  if (!rop.has_value()) {
    return std::nullopt;
  }
  const auto& bop = static_cast<const crave::BinaryOperator&>(node);
  if (!bop.lhs() || !bop.rhs()) {
    return std::nullopt;
  }
  if ((*rop == RelOp::kEq || *rop == RelOp::kNeq) && crave::is_boolean_ir_node(*bop.lhs()) &&
      crave::is_boolean_ir_node(*bop.rhs())) {
    return eval_bin_bool(bop, [&](const DomainSet& l, const DomainSet& r) {
      const DomainSet nl = ComplementDomain(l, bounds);
      const DomainSet nr = ComplementDomain(r, bounds);
      return (*rop == RelOp::kEq) ? UnionDomains(IntersectDomains(l, r), IntersectDomains(nl, nr))
                                  : UnionDomains(IntersectDomains(l, nr), IntersectDomains(nl, r));
    });
  }
  auto la = ExtractAtom(*bop.lhs(), target_vid, read_refs, read_live);
  auto ra = ExtractAtom(*bop.rhs(), target_vid, read_refs, read_live);
  return (la.has_value() && ra.has_value()) ? EvalAtomCompare(*la, *ra, *rop, bounds)
                                            : std::nullopt;
}

[[nodiscard]] Uint128 DrawUniformIndex(Uint128 total, std::mt19937& rng) {
  if (total <= Uint128{1}) {
    return Uint128{0};
  }
  auto draw64 = [&]() noexcept {
    return static_cast<uint64_t>(rng()) | (static_cast<uint64_t>(rng()) << 32u);
  };
  if (total <= (Uint128{1} << 32u)) {
    const uint64_t n = static_cast<uint64_t>(total);
    if (n == (uint64_t{1} << 32u)) {
      return static_cast<Uint128>(rng());
    }
    const auto bound = static_cast<uint32_t>(n);
    const uint32_t threshold = (uint32_t{0} - bound) % bound;
    uint32_t r = rng();
    while (r < threshold) {
      r = rng();
    }
    return static_cast<Uint128>(r % bound);
  }
  if (total == (Uint128{1} << 64u)) {
    return static_cast<Uint128>(draw64());
  }
  const uint64_t bound = static_cast<uint64_t>(total);
  const uint64_t threshold = (uint64_t{0} - bound) % bound;
  uint64_t r = draw64();
  while (r < threshold) {
    r = draw64();
  }
  return static_cast<Uint128>(r % bound);
}

[[nodiscard]] Logic4 SampleFromDomain(const DomainSet& ds, const VarInfo& vi, std::mt19937& rng) {
  Uint128 total = 0;
  for (const auto& [lo, hi] : ds) {
    total += static_cast<Uint128>(hi - lo) + Uint128{1};
  }
  Uint128 k = DrawUniformIndex(total, rng);
  Int128 chosen = ds.front().first;
  for (const auto& [lo, hi] : ds) {
    const Uint128 len = static_cast<Uint128>(hi - lo) + Uint128{1};
    if (k < len) {
      chosen = lo + static_cast<Int128>(k);
      break;
    }
    k -= len;
  }
  return vi.is_signed ? Logic4::FromI64(vi.width, static_cast<int64_t>(chosen), true)
                      : Logic4::FromU64(vi.width, static_cast<uint64_t>(chosen), false);
}

[[nodiscard]] bool IsVarAnchorName(std::string_view name) noexcept {
  return name.starts_with("$var_") || name.starts_with("$p1_var_");
}

}  // namespace

void ExtractDirectSamplePartitions(const crave::VariableContainer& vcon,
                                   const std::vector<crave::ConstraintPartition>& all_partitions,
                                   const crave::SolveOrder& solve_order,
                                   const std::unordered_map<int, VarInfo>& active_by_id,
                                   std::vector<DirectSamplePartition>& out_direct,
                                   std::vector<crave::ConstraintPartition>& out_remaining) {
  out_direct.clear();
  out_remaining.clear();
  out_remaining.reserve(all_partitions.size());

  std::unordered_set<int> solve_order_vars;
  for (const auto& [before_id, after_id] : solve_order.pairs()) {
    solve_order_vars.insert(before_id);
    solve_order_vars.insert(after_id);
  }
  ReadRefMap read_refs_by_id;
  read_refs_by_id.reserve(vcon.read_references.size());
  for (const auto& [ref_vid, ref_expr] : vcon.read_references) {
    if (ref_expr) {
      read_refs_by_id.emplace(ref_vid, ref_expr);
    }
  }

  for (const crave::ConstraintPartition& cp : all_partitions) {
    bool eligible = true;
    std::vector<VarInfo> free_vars;
    std::vector<std::pair<int, std::shared_ptr<crave::ReferenceExpression>>> used_refs;

    for (const int vid : cp.supportSet()) {
      if (vcon.dist_ref_to_var_map.contains(vid) || solve_order_vars.contains(vid)) {
        eligible = false;
        break;
      }
      if (const auto ait = active_by_id.find(vid); ait != active_by_id.end()) {
        if (ait->second.is_randc) {
          eligible = false;
          break;
        }
        free_vars.push_back(ait->second);
      } else if (const auto rit = read_refs_by_id.find(vid); rit != read_refs_by_id.end()) {
        used_refs.emplace_back(vid, rit->second);
      } else {
        eligible = false;
        break;
      }
    }

    if (!eligible || free_vars.size() != 1u || free_vars[0].width < 1u ||
        free_vars[0].width > 64u || (free_vars[0].width == 1u && free_vars[0].is_signed)) {
      out_remaining.push_back(cp);
      continue;
    }

    const VarInfo& target = free_vars[0];
    const auto bounds = FullBounds(target.width, target.is_signed);
    DirectSamplePartition dp;
    dp.var = target;
    dp.read_refs = std::move(used_refs);
    for (const crave::ConstraintPtr& c : cp) {
      if (!c || !c->isEnabled()) {
        continue;
      }
      if (c->isCover() || !c->expr()) {
        eligible = false;
        break;
      }
      const std::string cname = c->name();
      if (dp.label.empty() && !IsVarAnchorName(cname)) {
        dp.label = cname;
      }
      if (IsVarAnchorName(cname)) {
        if (const auto* eq = dynamic_cast<const crave::EqualOpr*>(c->expr().get());
            eq != nullptr && eq->lhs() && eq->rhs()) {
          auto la = ExtractAtom(*eq->lhs(), target.id, read_refs_by_id, /*read_live=*/false);
          auto ra = ExtractAtom(*eq->rhs(), target.id, read_refs_by_id, /*read_live=*/false);
          if (la.has_value() && ra.has_value() && la->is_var && ra->is_var) {
            continue;
          }
        }
      }
      if (!EvalDirectBool(*c->expr(), target.id, read_refs_by_id, bounds, /*read_live=*/false)
               .has_value()) {
        eligible = false;
        break;
      }
      DirectSampleConstraint dsc{.id = c->id(), .name = cname, .expr = c->expr()};
      if (c->isSoft()) {
        dp.soft_constraints.push_back(std::move(dsc));
      } else {
        dp.hard_constraints.push_back(std::move(dsc));
      }
    }

    if (eligible) {
      // Restore declaration order across fixpoint partition merges (IEEE 1800-2023 §18.5.14).
      std::ranges::stable_sort(dp.soft_constraints, [](const DirectSampleConstraint& a,
                                                       const DirectSampleConstraint& b) noexcept {
        return a.id < b.id;
      });
      if (dp.label.empty()) {
        dp.label = "var#" + std::to_string(target.id);
      }
      out_direct.push_back(std::move(dp));
    } else {
      out_remaining.push_back(cp);
    }
  }
}

DirectSampleOutcome SolveDirectSamplePartitions(
    const std::vector<DirectSamplePartition>& partitions, std::mt19937& active_rng,
    CrvProfileStats* profile) {
  DirectSampleOutcome out;
  out.sat = true;
  if (partitions.empty()) {
    return out;
  }
  const auto total_t0 = (profile != nullptr) ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
  out.assignments.reserve(partitions.size());

  auto record_pt = [&](const DirectSamplePartition& part,
                       std::chrono::steady_clock::time_point t0) {
    if (profile != nullptr) {
      const auto dt = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - t0)
                                                .count());
      RecordCrvPartitionTiming(*profile, "direct:" + part.label, dt);
    }
  };

  for (const DirectSamplePartition& dp : partitions) {
    const auto pt0 = (profile != nullptr) ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    const auto bounds = FullBounds(dp.var.width, dp.var.is_signed);
    DomainSet dom{bounds};
    ReadRefMap live_refs;
    live_refs.reserve(dp.read_refs.size());
    for (const auto& [ref_vid, ref_expr] : dp.read_refs) {
      live_refs.emplace(ref_vid, ref_expr);
    }

    bool part_sat = true;
    for (const DirectSampleConstraint& hc : dp.hard_constraints) {
      auto cd = EvalDirectBool(*hc.expr, dp.var.id, live_refs, bounds, /*read_live=*/true);
      if (!cd.has_value() || (dom = IntersectDomains(dom, *cd)).empty()) {
        part_sat = false;
        break;
      }
    }
    if (profile != nullptr) {
      ++profile->direct_partitions_solved;
    }

    if (!part_sat) {
      out.sat = false;
      std::vector<std::string> core;
      for (const DirectSampleConstraint& hc : dp.hard_constraints) {
        if (!IsVarAnchorName(hc.name)) {
          core.push_back(hc.name);
        }
      }
      if (!core.empty()) {
        out.unsat_cores.push_back(std::move(core));
      }
      record_pt(dp, pt0);
      break;
    }

    // Apply soft constraints in reverse priority order (IEEE 1800-2023 §18.5.14).
    for (size_t si = dp.soft_constraints.size(); si-- > 0u;) {
      const DirectSampleConstraint& sc = dp.soft_constraints[si];
      auto sd = EvalDirectBool(*sc.expr, dp.var.id, live_refs, bounds, /*read_live=*/true);
      if (!sd.has_value()) {
        out.inactive_softs.push_back(sc.name);
        continue;
      }
      DomainSet next = IntersectDomains(dom, *sd);
      if (!next.empty()) {
        dom = std::move(next);
      } else {
        out.inactive_softs.push_back(sc.name);
      }
    }

    out.assignments.emplace(dp.var.id, SampleFromDomain(dom, dp.var, active_rng));
    record_pt(dp, pt0);
  }

  if (profile != nullptr) {
    profile->direct_solve_ns +=
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - total_t0)
                                  .count());
  }
  return out;
}

}  // namespace svpp::crave_adapter::detail
