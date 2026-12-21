// =============================================================================
// svpp_fc4sc/src/fc4sc_intervals.cpp — Interval Math, Cross Select & Options
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides pure helper algorithms shared across covergroup registration
// (`fc4sc_bins.cpp`) and custom sampling (`fc4sc_iff.cpp`):
//   1. Signed 64-bit (`int64_t`) domain computation, interval coalescing,
//      interval subtraction, and IEEE 1800-2023 §19.5.1 auto-bin splitting.
//   2. Arbitrary-width / unsigned-64 / 4-state `Logic4` comparison, domain
//      bounds, exact `(width + 1)`-bit range splitting (avoiding 64-bit signed
//      wraparound for unsigned values >= 2^63), and interval subtraction.
//   3. Transition-step conversion, cross `select_expression` construction,
//      arity-dispatched cross registration (arities 2..8, FC4SC-03), illegal
//      exception message parsing, and IEEE 1800 §19.7 option propagation.
// =============================================================================

/// @file fc4sc_intervals.cpp
/// @brief Interval algebra (int64 and arbitrary-width `Logic4`), transition and
///        cross builders, illegal-exception parsing, and option propagation.

#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <variant>

#include "fc4sc_internal.hpp"

namespace svpp::fc4sc_adapter::detail {

[[nodiscard]] std::pair<int64_t, int64_t> CoverpointDomain(uint32_t width,
                                                           bool is_signed) noexcept {
  const uint32_t w = width == 0U ? 32U : std::min(width, 64U);
  if (is_signed) {
    if (w >= 64U) {
      return {std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()};
    }
    const uint64_t half = uint64_t{1} << (w - 1U);
    return {-static_cast<int64_t>(half), static_cast<int64_t>(half - 1U)};
  }
  if (w >= 63U) {
    return {0, std::numeric_limits<int64_t>::max()};
  }
  const uint64_t max_u = (uint64_t{1} << w) - 1U;
  return {0, static_cast<int64_t>(max_u)};
}

[[nodiscard]] Interval64 ResolveRange(const ir::BinRangeIR& r, int64_t dom_lo,
                                      int64_t dom_hi) noexcept {
  int64_t lo = r.is_open_low ? dom_lo : r.low;
  int64_t hi = r.is_open_high ? dom_hi : (r.is_range ? r.high : r.low);
  if (lo > hi) {
    std::swap(lo, hi);
  }
  return fc4sc::interval<int64_t>(lo, hi);
}

[[nodiscard]] std::vector<Interval64> ResolveRanges(const std::vector<ir::BinRangeIR>& ranges,
                                                    int64_t dom_lo, int64_t dom_hi) {
  std::vector<Interval64> out;
  out.reserve(ranges.size());
  for (const ir::BinRangeIR& r : ranges) {
    out.push_back(ResolveRange(r, dom_lo, dom_hi));
  }
  return out;
}

[[nodiscard]] std::vector<Interval64> NormalizeIntervals(std::vector<Interval64> ivs) {
  if (ivs.empty()) {
    return ivs;
  }
  std::ranges::sort(ivs, [](const Interval64& a, const Interval64& b) {
    if (a.first != b.first) {
      return a.first < b.first;
    }
    return a.second < b.second;
  });
  std::vector<Interval64> merged;
  merged.push_back(ivs.front());
  for (size_t i = 1; i < ivs.size(); ++i) {
    auto& back = merged.back();
    if (ivs[i].first <= back.second ||
        (back.second < std::numeric_limits<int64_t>::max() && ivs[i].first == back.second + 1)) {
      back.second = std::max(back.second, ivs[i].second);
    } else {
      merged.push_back(ivs[i]);
    }
  }
  return merged;
}

[[nodiscard]] std::vector<Interval64> SubtractIntervals(const Interval64& base,
                                                        const std::vector<Interval64>& excl) {
  if (excl.empty()) {
    return {base};
  }
  std::vector<Interval64> kept;
  int64_t cur = base.first;
  bool done = false;
  for (const Interval64& ex : excl) {
    if (ex.second < cur) {
      continue;
    }
    if (ex.first > base.second) {
      break;
    }
    if (cur < ex.first) {
      kept.push_back(fc4sc::interval<int64_t>(cur, ex.first - 1));
    }
    if (ex.second >= base.second) {
      done = true;
      break;
    }
    cur = ex.second + 1;
  }
  if (!done && cur <= base.second) {
    kept.push_back(fc4sc::interval<int64_t>(cur, base.second));
  }
  return kept;
}

[[nodiscard]] uint64_t IntervalSpanCount(int64_t lo, int64_t hi) noexcept {
  if (hi < lo) {
    return 0;
  }
  const uint64_t diff = static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo);
  if (diff == std::numeric_limits<uint64_t>::max()) {
    return std::numeric_limits<uint64_t>::max();
  }
  return diff + 1U;
}

[[nodiscard]] std::vector<Interval64> SplitDomainIntoAutoBins(int64_t lo, int64_t hi,
                                                              uint32_t max_bins) {
  std::vector<Interval64> parts;
  if (hi < lo || max_bins == 0U) {
    return parts;
  }
  const uint64_t count = IntervalSpanCount(lo, hi);
  const uint64_t num_bins = std::min<uint64_t>(count, max_bins);
  if (num_bins == 0U) {
    return parts;
  }
  const uint64_t base_step = count / num_bins;
  parts.reserve(static_cast<size_t>(num_bins));
  int64_t cur = lo;
  for (uint64_t i = 0; i < num_bins; ++i) {
    int64_t end = hi;
    if (i + 1U < num_bins) {
      end = static_cast<int64_t>(static_cast<uint64_t>(cur) + base_step - 1U);
    }
    parts.push_back(fc4sc::interval<int64_t>(cur, end));
    if (end == hi) {
      break;
    }
    cur = end + 1;
  }
  return parts;
}

[[nodiscard]] int CompareKnownLogic4(const Logic4& a, const Logic4& b, bool is_signed) noexcept {
  const uint32_t w = std::max(a.Width(), b.Width());
  const Logic4 sa = a.Resize(w, is_signed);
  const Logic4 sb = b.Resize(w, is_signed);
  if (is_signed && w > 0u) {
    const bool neg_a = sa.Bit(w - 1u) == Bit4::kOne;
    const bool neg_b = sb.Bit(w - 1u) == Bit4::kOne;
    if (neg_a != neg_b) {
      return neg_a ? -1 : 1;
    }
  }
  for (uint32_t bit = w; bit-- > 0u;) {
    const bool ba = sa.Bit(bit) == Bit4::kOne;
    const bool bb = sb.Bit(bit) == Bit4::kOne;
    if (ba != bb) {
      return ba ? 1 : -1;
    }
  }
  return 0;
}

[[nodiscard]] Logic4 ResolveBoundLogic4(const std::optional<Logic4>& exact, int64_t fallback,
                                        uint32_t width, bool is_signed) noexcept {
  if (exact.has_value()) {
    return exact->Resize(width, is_signed);
  }
  if (is_signed) {
    return Logic4::FromI64(width, fallback, true);
  }
  return Logic4::FromU64(width, static_cast<uint64_t>(fallback), false);
}

[[nodiscard]] Logic4 DomainMinLogic4(uint32_t width, bool is_signed) {
  const uint32_t w = width == 0U ? 32U : width;
  Logic4 out = Logic4::Zero(w, is_signed);
  if (is_signed) {
    out.SetBit(w - 1U, Bit4::kOne);
  }
  return out;
}

[[nodiscard]] Logic4 DomainMaxLogic4(uint32_t width, bool is_signed) {
  const uint32_t w = width == 0U ? 32U : width;
  Logic4 out = Logic4::Zero(w, is_signed).BitNot();
  if (is_signed) {
    out.SetBit(w - 1U, Bit4::kZero);
  }
  return out;
}

[[nodiscard]] std::vector<Logic4Interval> SplitLogic4RangeIntoBins(const Logic4& lo,
                                                                   const Logic4& hi, uint32_t width,
                                                                   bool is_signed,
                                                                   uint32_t max_bins) {
  std::vector<Logic4Interval> parts;
  const uint32_t w = width == 0U ? 32U : width;
  if (max_bins == 0U || !lo.IsKnown() || !hi.IsKnown()) {
    return parts;
  }
  const Logic4 lo_w = lo.Resize(w, is_signed);
  const Logic4 hi_w = hi.Resize(w, is_signed);
  if (CompareKnownLogic4(hi_w, lo_w, is_signed) < 0) {
    return parts;
  }
  // Compute span = (hi - lo) + 1 in (w + 1) bits so full 2^w domains never overflow.
  const uint32_t ext_w = w + 1U;
  const Logic4 lo_ext = lo_w.Resize(ext_w, is_signed);
  const Logic4 hi_ext = hi_w.Resize(ext_w, is_signed);
  const Logic4 diff_u = hi_ext.Sub(lo_ext).Resize(ext_w, false);
  const Logic4 one_u = Logic4::FromU64(ext_w, 1U, false);
  const Logic4 count_u = diff_u.Add(one_u);
  const Logic4 max_b_u = Logic4::FromU64(ext_w, max_bins, false);
  const Logic4 num_bins_l = (CompareKnownLogic4(count_u, max_b_u, false) < 0) ? count_u : max_b_u;
  const uint64_t num_bins = num_bins_l.Resize(64U, false).ToU64().value_or(max_bins);
  if (num_bins == 0U) {
    return parts;
  }
  const Logic4 base_step = count_u.Div(Logic4::FromU64(ext_w, num_bins, false));
  parts.reserve(static_cast<size_t>(num_bins));
  Logic4 cur = lo_ext.Resize(ext_w, false);
  for (uint64_t i = 0; i < num_bins; ++i) {
    const Logic4 end_ext =
        (i + 1U < num_bins) ? cur.Add(base_step).Sub(one_u) : hi_ext.Resize(ext_w, false);
    parts.emplace_back(cur.Resize(w, is_signed), end_ext.Resize(w, is_signed));
    if (i + 1U < num_bins) {
      cur = end_ext.Add(one_u);
    }
  }
  return parts;
}

[[nodiscard]] std::vector<Logic4Interval> NormalizeLogic4Intervals(std::vector<Logic4Interval> ivs,
                                                                   uint32_t width, bool is_signed) {
  if (ivs.empty()) {
    return ivs;
  }
  const uint32_t w = width == 0U ? 32U : width;
  const Logic4 dom_max = DomainMaxLogic4(w, is_signed);
  const Logic4 one = Logic4::FromU64(w, 1U, is_signed);
  std::ranges::sort(ivs, [is_signed](const Logic4Interval& a, const Logic4Interval& b) {
    const int c = CompareKnownLogic4(a.first, b.first, is_signed);
    if (c != 0) {
      return c < 0;
    }
    return CompareKnownLogic4(a.second, b.second, is_signed) < 0;
  });
  std::vector<Logic4Interval> merged;
  merged.push_back(std::move(ivs.front()));
  for (size_t i = 1; i < ivs.size(); ++i) {
    auto& back = merged.back();
    const bool overlaps = CompareKnownLogic4(ivs[i].first, back.second, is_signed) <= 0;
    const bool adjacent = !overlaps && CompareKnownLogic4(back.second, dom_max, is_signed) < 0 &&
                          CompareKnownLogic4(ivs[i].first, back.second.Add(one), is_signed) == 0;
    if (overlaps || adjacent) {
      if (CompareKnownLogic4(ivs[i].second, back.second, is_signed) > 0) {
        back.second = ivs[i].second;
      }
    } else {
      merged.push_back(std::move(ivs[i]));
    }
  }
  return merged;
}

[[nodiscard]] std::vector<Logic4Interval> SubtractLogic4Intervals(
    const Logic4Interval& base, const std::vector<Logic4Interval>& excl, uint32_t width,
    bool is_signed) {
  if (excl.empty()) {
    return {base};
  }
  const uint32_t w = width == 0U ? 32U : width;
  const Logic4 one = Logic4::FromU64(w, 1U, is_signed);
  std::vector<Logic4Interval> kept;
  Logic4 cur = base.first;
  bool done = false;
  for (const Logic4Interval& ex : excl) {
    if (CompareKnownLogic4(ex.second, cur, is_signed) < 0) {
      continue;
    }
    if (CompareKnownLogic4(ex.first, base.second, is_signed) > 0) {
      break;
    }
    if (CompareKnownLogic4(cur, ex.first, is_signed) < 0) {
      kept.emplace_back(cur, ex.first.Sub(one).Resize(w, is_signed));
    }
    if (CompareKnownLogic4(ex.second, base.second, is_signed) >= 0) {
      done = true;
      break;
    }
    cur = ex.second.Add(one).Resize(w, is_signed);
  }
  if (!done && CompareKnownLogic4(cur, base.second, is_signed) <= 0) {
    kept.emplace_back(cur, base.second);
  }
  return kept;
}

[[nodiscard]] std::optional<uint64_t> TryLogic4SpanU64(const Logic4& lo, const Logic4& hi,
                                                       uint32_t width, bool is_signed,
                                                       uint64_t limit) {
  if (!lo.IsKnown() || !hi.IsKnown()) {
    return std::nullopt;
  }
  const uint32_t w = width == 0U ? 32U : width;
  const uint32_t ext_w = w + 1U;
  const Logic4 lo_ext = lo.Resize(w, is_signed).Resize(ext_w, is_signed);
  const Logic4 hi_ext = hi.Resize(w, is_signed).Resize(ext_w, is_signed);
  const Logic4 diff_u = hi_ext.Sub(lo_ext).Resize(ext_w, false);
  const Logic4 lim_u = Logic4::FromU64(ext_w, limit, false);
  if (CompareKnownLogic4(diff_u, lim_u, false) >= 0) {
    return std::nullopt;
  }
  return diff_u.Resize(64U, false).ToU64().value_or(limit) + 1U;
}

[[nodiscard]] ir::BinRangeIR MakeLogic4BinRange(const Logic4& lo, const Logic4& hi,
                                                bool is_signed) {
  const int64_t lo_i64 = static_cast<int64_t>(lo.Resize(64U, is_signed).ToU64().value_or(0U));
  const int64_t hi_i64 = static_cast<int64_t>(hi.Resize(64U, is_signed).ToU64().value_or(0U));
  const bool is_rng = (CompareKnownLogic4(lo, hi, is_signed) != 0);
  return ir::BinRangeIR{
      .low = lo_i64,
      .high = hi_i64,
      .is_range = is_rng,
      .is_open_low = false,
      .is_open_high = false,
      .low_logic = lo,
      .high_logic = hi,
  };
}

[[nodiscard]] std::string FormatWideAutoBinName(const Logic4& lo, const Logic4& hi, uint32_t width,
                                                bool is_signed) {
  const bool single = (CompareKnownLogic4(lo, hi, is_signed) == 0);
  if (width <= 64U && !is_signed) {
    const uint64_t lo_u = lo.Resize(64U, false).ToU64().value_or(0U);
    const uint64_t hi_u = hi.Resize(64U, false).ToU64().value_or(0U);
    return single ? fmt::format("auto[{}]", lo_u) : fmt::format("auto[{}:{}]", lo_u, hi_u);
  }
  if (width <= 64U && is_signed) {
    const int64_t lo_i = static_cast<int64_t>(lo.Resize(64U, true).ToU64().value_or(0U));
    const int64_t hi_i = static_cast<int64_t>(hi.Resize(64U, true).ToU64().value_or(0U));
    return single ? fmt::format("auto[{}]", lo_i) : fmt::format("auto[{}:{}]", lo_i, hi_i);
  }
  return single ? fmt::format("auto[{}]", lo.FormatCompactSv())
                : fmt::format("auto[{}:{}]", lo.FormatCompactSv(), hi.FormatCompactSv());
}

[[nodiscard]] fc4sc::trans_repeat_t<std::vector<Interval64>> ConvertTransStep(
    const ir::TransStepIR& step, int64_t dom_lo, int64_t dom_hi) {
  std::vector<Interval64> ivs = ResolveRanges(step.values, dom_lo, dom_hi);
  if (ivs.empty()) {
    ivs.push_back(fc4sc::interval<int64_t>(0, 0));
  }
  const uint64_t lo = step.min_rep;
  const uint64_t hi = std::max({static_cast<uint64_t>(step.max_rep), lo, uint64_t{1}});
  switch (step.repeat) {
    case ir::TransRepeatKind::kGoto:
      return fc4sc::goto_repeat(std::move(ivs), std::max<uint64_t>(lo, 1U), hi);
    case ir::TransRepeatKind::kNonConsecutive:
      return fc4sc::nonconsecutive_repeat(std::move(ivs), std::max<uint64_t>(lo, 1U), hi);
    case ir::TransRepeatKind::kNone:
      return fc4sc::repeat(std::move(ivs), 1U, 1U);
    case ir::TransRepeatKind::kConsecutive:
      return fc4sc::repeat(std::move(ivs), lo, hi);
  }
  return fc4sc::repeat(std::move(ivs), 1U, 1U);
}

[[nodiscard]] fc4sc::trans<int64_t> MakeTransFromSteps(
    const std::vector<ir::TransStepIR>& raw_steps, int64_t dom_lo, int64_t dom_hi) {
  std::vector<fc4sc::trans_repeat_t<std::vector<Interval64>>> steps;
  steps.reserve(raw_steps.size());
  for (const ir::TransStepIR& s : raw_steps) {
    steps.push_back(ConvertTransStep(s, dom_lo, dom_hi));
  }
  return fc4sc::trans<int64_t>(steps);
}

[[nodiscard]] fc4sc::select_expression BuildCrossSelect(
    const ir::CrossSelectExpr& expr,
    const std::unordered_map<std::string, fc4sc::coverpoint<int64_t>*>& cp_map,
    const std::unordered_map<std::string, std::pair<int64_t, int64_t>>& cp_domains) {
  if (const auto* leaf = std::get_if<ir::CrossBinsofExpr>(&expr.node)) {
    auto it = cp_map.find(leaf->coverpoint);
    if (it == cp_map.end() || it->second == nullptr) {
      throw std::invalid_argument("cross binsof references unknown coverpoint '" +
                                  leaf->coverpoint + "'");
    }
    fc4sc::binsof<int64_t> cond(it->second, leaf->bin_name);
    if (leaf->has_intersect) {
      const auto dom_it = cp_domains.find(leaf->coverpoint);
      const int64_t dom_lo =
          dom_it != cp_domains.end() ? dom_it->second.first : std::numeric_limits<int64_t>::min();
      const int64_t dom_hi =
          dom_it != cp_domains.end() ? dom_it->second.second : std::numeric_limits<int64_t>::max();
      const std::vector<Interval64> ivs = ResolveRanges(leaf->intersect_ranges, dom_lo, dom_hi);
      return cond.intersect(ivs);
    }
    return cond;
  }
  if (const auto* neg = std::get_if<ir::CrossSelectNot>(&expr.node)) {
    if (neg->operand == nullptr) {
      throw std::invalid_argument("null operand in cross select negation");
    }
    return !BuildCrossSelect(*neg->operand, cp_map, cp_domains);
  }
  const auto& binop = std::get<ir::CrossSelectBinOp>(expr.node);
  if (binop.lhs == nullptr || binop.rhs == nullptr) {
    throw std::invalid_argument("null operand in cross select binary operator");
  }
  const fc4sc::select_expression lhs = BuildCrossSelect(*binop.lhs, cp_map, cp_domains);
  const fc4sc::select_expression rhs = BuildCrossSelect(*binop.rhs, cp_map, cp_domains);
  return binop.op == ir::CrossSelectBinOp::Op::kAnd ? (lhs && rhs) : (lhs || rhs);
}

void AddCrossByArity(fc4sc::dynamic_covergroup_factory& factory, const std::string& crs_name,
                     const std::vector<fc4sc::coverpoint<int64_t>*>& cps,
                     const fc4sc::cross_bin_array& restrictions, bool has_restrictions) {
  switch (cps.size()) {
    case 2:
      if (has_restrictions) {
        factory.add_cross_with_bins<int64_t, int64_t>(crs_name, cps[0], cps[1], restrictions);
      } else {
        factory.add_cross_with_bins<int64_t, int64_t>(crs_name, cps[0], cps[1]);
      }
      return;
    case 3:
      if (has_restrictions) {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t>(crs_name, cps[0], cps[1], cps[2],
                                                               restrictions);
      } else {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t>(crs_name, cps[0], cps[1], cps[2]);
      }
      return;
    case 4:
      if (has_restrictions) {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t>(
            crs_name, cps[0], cps[1], cps[2], cps[3], restrictions);
      } else {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t>(crs_name, cps[0], cps[1],
                                                                        cps[2], cps[3]);
      }
      return;
    case 5:
      if (has_restrictions) {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t>(
            crs_name, cps[0], cps[1], cps[2], cps[3], cps[4], restrictions);
      } else {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t>(
            crs_name, cps[0], cps[1], cps[2], cps[3], cps[4]);
      }
      return;
    case 6:
      if (has_restrictions) {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>(
            crs_name, cps[0], cps[1], cps[2], cps[3], cps[4], cps[5], restrictions);
      } else {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>(
            crs_name, cps[0], cps[1], cps[2], cps[3], cps[4], cps[5]);
      }
      return;
    case 7:
      if (has_restrictions) {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>(
            crs_name, cps[0], cps[1], cps[2], cps[3], cps[4], cps[5], cps[6], restrictions);
      } else {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>(
            crs_name, cps[0], cps[1], cps[2], cps[3], cps[4], cps[5], cps[6]);
      }
      return;
    case 8:
      if (has_restrictions) {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                    int64_t>(crs_name, cps[0], cps[1], cps[2], cps[3], cps[4],
                                             cps[5], cps[6], cps[7], restrictions);
      } else {
        factory.add_cross_with_bins<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                                    int64_t>(crs_name, cps[0], cps[1], cps[2], cps[3], cps[4],
                                             cps[5], cps[6], cps[7]);
      }
      return;
    default:
      throw std::invalid_argument("cross '" + crs_name + "' arity " + std::to_string(cps.size()) +
                                  " is outside FC4SC supported range [2, 8]");
  }
}

void ParseIllegalExceptionMessage(std::string_view msg, std::string& bin_name,
                                  int64_t& value) noexcept {
  try {
    const size_t open1 = msg.find('[');
    const size_t close1 = open1 != std::string_view::npos ? msg.find(']', open1 + 1) : open1;
    if (open1 != std::string_view::npos && close1 != std::string_view::npos && close1 > open1) {
      const std::string_view inside = msg.substr(open1 + 1, close1 - open1 - 1);
      const size_t last_slash = inside.rfind('/');
      if (last_slash != std::string_view::npos && last_slash + 1 < inside.size()) {
        bin_name = std::string(inside.substr(last_slash + 1));
      } else if (!inside.empty()) {
        bin_name = std::string(inside);
      }
    }
    const size_t val_tag = msg.find("on value [");
    if (val_tag != std::string_view::npos) {
      const size_t vstart = val_tag + 10;
      const size_t vend = msg.find(']', vstart);
      if (vend != std::string_view::npos && vend > vstart) {
        const std::string_view vstr = msg.substr(vstart, vend - vstart);
        int64_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(vstr.data(), vstr.data() + vstr.size(), parsed);
        if (ec == std::errc{}) {
          value = parsed;
        }
      }
    }
  } catch (...) {
    // Keep fallback defaults on allocation error.
    (void)msg;
  }
}

void SvppFc4scCollector::ApplyCoverpointOptions(fc4sc::coverpoint<int64_t>& cp,
                                                const ir::CoverageOptionsIR& opt,
                                                const ir::CoverageOptionsIR& topt) {
  if (opt.weight.has_value()) {
    cp.option().weight = *opt.weight;
  }
  if (opt.goal.has_value()) {
    cp.option().goal = *opt.goal;
  }
  if (opt.at_least.has_value()) {
    cp.option().at_least = *opt.at_least;
  }
  if (opt.auto_bin_max.has_value()) {
    cp.option().auto_bin_max = *opt.auto_bin_max;
  }
  if (opt.comment.has_value()) {
    cp.option().comment = *opt.comment;
  }
  if (topt.weight.has_value()) {
    cp.get_data()->own_type_option.weight = *topt.weight;
  }
  if (topt.goal.has_value()) {
    cp.get_data()->own_type_option.goal = *topt.goal;
  }
  if (topt.comment.has_value()) {
    cp.get_data()->own_type_option.comment = *topt.comment;
  }
}

void SvppFc4scCollector::ApplyCrossOptions(fc4sc::cross_base& crs, const ir::CoverageOptionsIR& opt,
                                           const ir::CoverageOptionsIR& topt) {
  if (opt.weight.has_value()) {
    crs.option().weight = *opt.weight;
  }
  if (opt.goal.has_value()) {
    crs.option().goal = *opt.goal;
  }
  if (opt.at_least.has_value()) {
    crs.option().at_least = *opt.at_least;
  }
  if (opt.cross_num_print_missing.has_value()) {
    crs.option().cross_num_print_missing = *opt.cross_num_print_missing;
  }
  if (opt.comment.has_value()) {
    crs.option().comment = *opt.comment;
  }
  if (topt.weight.has_value()) {
    crs.get_data()->own_type_option.weight = *topt.weight;
  }
  if (topt.goal.has_value()) {
    crs.get_data()->own_type_option.goal = *topt.goal;
  }
  if (topt.comment.has_value()) {
    crs.get_data()->own_type_option.comment = *topt.comment;
  }
}

void SvppFc4scCollector::ApplyCovergroupOptions(fc4sc::dynamic_covergroup& cg,
                                                const ir::CoverageOptionsIR& opt,
                                                const ir::CoverageOptionsIR& topt) {
  if (opt.weight.has_value()) {
    cg.option().weight = *opt.weight;
  }
  if (opt.goal.has_value()) {
    cg.option().goal = *opt.goal;
  }
  if (opt.at_least.has_value()) {
    cg.option().at_least = *opt.at_least;
  }
  if (opt.auto_bin_max.has_value()) {
    cg.option().auto_bin_max = *opt.auto_bin_max;
  }
  if (opt.per_instance.has_value()) {
    cg.option().per_instance = *opt.per_instance;
    cg.option().get_inst_coverage = *opt.per_instance;
  }
  if (opt.cross_num_print_missing.has_value()) {
    cg.option().cross_num_print_missing = *opt.cross_num_print_missing;
  }
  if (opt.comment.has_value()) {
    cg.option().comment = *opt.comment;
  }
  if (topt.weight.has_value()) {
    cg.type_option().weight = *topt.weight;
  }
  if (topt.goal.has_value()) {
    cg.type_option().goal = *topt.goal;
  }
  if (topt.merge_instances.has_value()) {
    cg.type_option().merge_instances = *topt.merge_instances;
  }
  if (topt.comment.has_value()) {
    cg.type_option().comment = *topt.comment;
  }
  for (auto* cvp_base : cg.cvps) {
    if (auto* d = cvp_base->get_data()) {
      d->sync_options_from_parent();
    }
  }
}

}  // namespace svpp::fc4sc_adapter::detail
