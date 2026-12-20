#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <tuple>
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

/// Computes unsigned distance `hi - lo + 1` saturating at `UINT64_MAX`.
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

/// Splits `[lo, hi]` into at most `max_bins` bins per IEEE 1800-2023 §19.5.1
/// (`floor(N / M)` values each, remainder in last bin).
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

/// Converts a single `ir::TransStepIR` into FC4SC's `trans_repeat_t<vector<Interval64>>`.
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

/// Builds an `fc4sc::trans<int64_t>` directly from a runtime step vector (FC4SC-09).
[[nodiscard]] fc4sc::trans<int64_t> MakeTransFromSteps(
    const std::vector<ir::TransStepIR>& raw_steps, int64_t dom_lo, int64_t dom_hi) {
  std::vector<fc4sc::trans_repeat_t<std::vector<Interval64>>> steps;
  steps.reserve(raw_steps.size());
  for (const ir::TransStepIR& s : raw_steps) {
    steps.push_back(ConvertTransStep(s, dom_lo, dom_hi));
  }
  return fc4sc::trans<int64_t>(steps);
}

template <typename BinT>
void AddTransitionBinList(fc4sc::coverpoint<int64_t>& cvp, const std::string& name,
                          const std::vector<fc4sc::trans<int64_t>>& ts) {
  BinT(name, ts).add_to_cvp(cvp);
}

/// Builds an FC4SC `select_expression` tree from `svpp::ir::CrossSelectExpr`.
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

/// Dispatches `add_cross_with_bins` for runtime arity 2..8 (FC4SC-03).
void AddCrossByArity(fc4sc::dynamic_covergroup_factory& factory, const std::string& crs_name,
                     const std::vector<fc4sc::coverpoint<int64_t>*>& cps,
                     const fc4sc::cross_bin_array& restrictions, bool has_restrictions) {
  auto dispatch = [&](auto... ptrs) {
    if (has_restrictions) {
      factory.add_cross_with_bins<decltype(ptrs)...>(crs_name, ptrs..., restrictions);
    } else {
      factory.add_cross_with_bins(crs_name, ptrs...);
    }
  };
  (void)dispatch;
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

/// Parses FC4SC's `illegal_bin_sample_exception::what()` message
/// `"Illegal sample in [cvg/cvp/bin] on value [val]!"` into `(bin_name, value)`.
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

Status SvppFc4scCollector::RegisterCovergroupImpl(const ir::CovergroupIR& cg) {
  if (types_.find(cg.name) != types_.end()) {
    return {};
  }
  auto state = std::make_unique<TypeState>();
  state->ir = cg;
  const std::string file_str =
      cg.loc.file == 0U ? std::string("<sv>") : fmt::format("file#{}", cg.loc.file);
  const int line_num = cg.loc.line > 0 ? static_cast<int>(cg.loc.line) : 1;
  state->factory = std::make_unique<fc4sc::dynamic_covergroup_factory>(cg.name.c_str(),
                                                                       file_str.c_str(), line_num);

  std::unordered_map<std::string, fc4sc::coverpoint<int64_t>*> cp_ptrs;
  std::unordered_map<std::string, std::pair<int64_t, int64_t>> cp_domains;

  for (const ir::CoverpointIR& cp : cg.coverpoints) {
    const auto [dom_lo, dom_hi] = CoverpointDomain(cp.width, cp.is_signed);
    cp_domains[cp.name] = {dom_lo, dom_hi};

    CpFactory cp_fact = state->factory->create_coverpoint<int64_t(int64_t), bool(bool)>(
        cp.name, std::function<int64_t(int64_t)>([](int64_t v) { return v; }),
        std::function<bool(bool)>([](bool c) { return c; }));
    fc4sc::coverpoint<int64_t>* raw_cp = cp_fact.get_cvp_fact();
    ApplyCoverpointOptions(*raw_cp, cp.options, cp.type_options);
    if (!cp.options.auto_bin_max.has_value() && cg.options.auto_bin_max.has_value()) {
      raw_cp->option().auto_bin_max = *cg.options.auto_bin_max;
    }
    if (!cp.options.at_least.has_value() && cg.options.at_least.has_value()) {
      raw_cp->option().at_least = *cg.options.at_least;
    }

    CpCustomMeta cp_meta;
    cp_meta.width = cp.width == 0U ? 32U : cp.width;
    cp_meta.is_signed = cp.is_signed;
    if (cp_meta.width > 64U) {
      cp_meta.is_wide_or_4state = true;
    }
    for (const ir::BinSpecIR& b : cp.bins) {
      if (!b.is_wildcard) {
        for (const ir::BinRangeIR& r : b.ranges) {
          if ((r.low_logic.has_value() && !r.low_logic->IsKnown()) ||
              (r.high_logic.has_value() && !r.high_logic->IsKnown())) {
            cp_meta.is_wide_or_4state = true;
            cp_meta.has_explicit_xz_bins = true;
          } else if ((r.low_logic.has_value() && r.low_logic->Width() > 64U) ||
                     (r.high_logic.has_value() && r.high_logic->Width() > 64U)) {
            cp_meta.is_wide_or_4state = true;
          }
        }
      }
    }
    auto* raw_cpd = dynamic_cast<fc4sc::coverpoint_base_data_model*>(raw_cp->get_data());
    auto track_added = [&](std::vector<size_t>& idx_vec, std::vector<WildcardBinMeta>* wc_vec,
                           size_t before, size_t after, size_t spec_idx, bool has_real_ivs,
                           const std::vector<ir::WildcardPatternIR>& wcs,
                           const std::vector<ir::BinRangeIR>& l_ranges, bool is_wc) {
      for (size_t k = before; k < after; ++k) {
        idx_vec.push_back(spec_idx);
        if (wc_vec != nullptr) {
          wc_vec->push_back(WildcardBinMeta{
              .has_real_intervals = has_real_ivs,
              .is_wildcard = is_wc,
              .patterns = wcs,
              .logic_ranges = cp_meta.is_wide_or_4state ? l_ranges : std::vector<ir::BinRangeIR>{},
          });
        }
      }
    };

    // Pass 1: ignore & illegal value/transition bins first, collecting excluded intervals.
    std::vector<Interval64> excl_intervals;
    bool has_regular_bin = false;
    for (size_t bi = 0; bi < cp.bins.size(); ++bi) {
      const ir::BinSpecIR& b = cp.bins[bi];
      if (b.has_iff) {
        cp_meta.any_bin_iff = true;
      }
      if (!b.wildcard_patterns.empty()) {
        cp_meta.any_sparse_wc = true;
      }
      if (b.kind == ir::BinKind::kIgnore) {
        const auto ivs = ResolveRanges(b.ranges, dom_lo, dom_hi);
        excl_intervals.insert(excl_intervals.end(), ivs.begin(), ivs.end());
        const size_t before = raw_cpd != nullptr ? raw_cpd->ignore_bins_data.size() : 0u;
        if (!ivs.empty()) {
          fc4sc::ignore_bin<int64_t>(b.name, ivs).add_to_cvp(*raw_cp);
        } else if (!b.wildcard_patterns.empty()) {
          fc4sc::ignore_bin<int64_t>(b.name, fc4sc::interval<int64_t>(0, 0)).add_to_cvp(*raw_cp);
        }
        const size_t after = raw_cpd != nullptr ? raw_cpd->ignore_bins_data.size() : 0u;
        track_added(cp_meta.ignore_spec_idx, &cp_meta.ignore_wildcards, before, after, bi,
                    !ivs.empty(), b.wildcard_patterns, b.ranges, b.is_wildcard);
      } else if (b.kind == ir::BinKind::kIllegal) {
        const auto ivs = ResolveRanges(b.ranges, dom_lo, dom_hi);
        excl_intervals.insert(excl_intervals.end(), ivs.begin(), ivs.end());
        const size_t before = raw_cpd != nullptr ? raw_cpd->illegal_bins_data.size() : 0u;
        if (!ivs.empty()) {
          fc4sc::illegal_bin<int64_t>(b.name, ivs).add_to_cvp(*raw_cp);
        } else if (!b.wildcard_patterns.empty()) {
          fc4sc::illegal_bin<int64_t>(b.name, fc4sc::interval<int64_t>(0, 0)).add_to_cvp(*raw_cp);
        }
        const size_t after = raw_cpd != nullptr ? raw_cpd->illegal_bins_data.size() : 0u;
        track_added(cp_meta.illegal_spec_idx, &cp_meta.illegal_wildcards, before, after, bi,
                    !ivs.empty(), b.wildcard_patterns, b.ranges, b.is_wildcard);
      } else if (b.kind == ir::BinKind::kIgnoreTransition) {
        std::vector<fc4sc::trans<int64_t>> ts;
        ts.reserve(b.transitions.size());
        for (const auto& seq : b.transitions) {
          ts.push_back(MakeTransFromSteps(seq, dom_lo, dom_hi));
        }
        const size_t before = raw_cpd != nullptr ? raw_cpd->ignore_bins_data.size() : 0u;
        if (!ts.empty()) {
          AddTransitionBinList<fc4sc::ignore_transition_bin<int64_t>>(*raw_cp, b.name, ts);
        }
        const size_t after = raw_cpd != nullptr ? raw_cpd->ignore_bins_data.size() : 0u;
        track_added(cp_meta.ignore_spec_idx, &cp_meta.ignore_wildcards, before, after, bi, true, {},
                    {}, false);
      } else if (b.kind == ir::BinKind::kIllegalTransition) {
        std::vector<fc4sc::trans<int64_t>> ts;
        ts.reserve(b.transitions.size());
        for (const auto& seq : b.transitions) {
          ts.push_back(MakeTransFromSteps(seq, dom_lo, dom_hi));
        }
        const size_t before = raw_cpd != nullptr ? raw_cpd->illegal_bins_data.size() : 0u;
        if (!ts.empty()) {
          AddTransitionBinList<fc4sc::illegal_transition_bin<int64_t>>(*raw_cp, b.name, ts);
        }
        const size_t after = raw_cpd != nullptr ? raw_cpd->illegal_bins_data.size() : 0u;
        track_added(cp_meta.illegal_spec_idx, &cp_meta.illegal_wildcards, before, after, bi, true,
                    {}, {}, false);
      } else if (b.kind == ir::BinKind::kExplicit || b.kind == ir::BinKind::kArray ||
                 b.kind == ir::BinKind::kFixedArray || b.kind == ir::BinKind::kTransition ||
                 b.kind == ir::BinKind::kTransitionArray) {
        has_regular_bin = true;
      }
    }
    const std::vector<Interval64> norm_excl = NormalizeIntervals(std::move(excl_intervals));

    // Pass 2: explicit value/array/fixed/transition bins, OR bit-width-aware auto bins.
    if (has_regular_bin) {
      for (size_t bi = 0; bi < cp.bins.size(); ++bi) {
        const ir::BinSpecIR& b = cp.bins[bi];
        const size_t before = raw_cpd != nullptr ? raw_cpd->bins_data.size() : 0u;
        switch (b.kind) {
          case ir::BinKind::kExplicit: {
            const auto ivs = ResolveRanges(b.ranges, dom_lo, dom_hi);
            if (!ivs.empty()) {
              fc4sc::bin<int64_t>(b.name, ivs).add_to_cvp(*raw_cp);
            } else if (!b.wildcard_patterns.empty()) {
              fc4sc::bin<int64_t>(b.name, fc4sc::interval<int64_t>(0, 0)).add_to_cvp(*raw_cp);
            }
            break;
          }
          case ir::BinKind::kArray: {
            const auto ivs = ResolveRanges(b.ranges, dom_lo, dom_hi);
            // IEEE 1800 §19.5.1: `bins b[] = { ... }` creates one bin per value.
            uint64_t total_vals = 0;
            bool too_large = false;
            for (const Interval64& iv : ivs) {
              const uint64_t span = IntervalSpanCount(iv.first, iv.second);
              if (span > 4096U || total_vals + span > 4096U) {
                too_large = true;
                break;
              }
              total_vals += span;
            }
            if (!too_large && total_vals > 0U) {
              std::vector<int64_t> vals;
              vals.reserve(static_cast<size_t>(total_vals));
              for (const Interval64& iv : ivs) {
                for (int64_t v = iv.first; v <= iv.second; ++v) {
                  vals.push_back(v);
                  if (v == iv.second) {
                    break;
                  }
                }
              }
              fc4sc::bin_array<int64_t>(b.name, vals).add_to_cvp(*raw_cp);
            } else if (!ivs.empty()) {
              auto copy_ivs = ivs;
              cp_fact.create_bin_array(b.name, std::move(copy_ivs));
            }
            break;
          }
          case ir::BinKind::kFixedArray: {
            const auto ivs = NormalizeIntervals(ResolveRanges(b.ranges, dom_lo, dom_hi));
            const uint32_t n_bins = std::max<uint32_t>(1U, b.fixed_count);
            if (ivs.size() == 1U) {
              // Single contiguous interval: split directly without materializing values.
              const auto parts = SplitDomainIntoAutoBins(ivs[0].first, ivs[0].second, n_bins);
              for (size_t i = 0; i < parts.size(); ++i) {
                const std::string elem_name = fmt::format("{}[{}]", b.name, i);
                fc4sc::bin<int64_t>(elem_name, parts[i]).add_to_cvp(*raw_cp);
              }
            } else if (!ivs.empty()) {
              // Multi-range fixed array: enumerate discrete values up to 16384 and partition
              // evenly (IEEE 1800 §19.5.1: floor(total/N) each, remainder in last bin).
              std::vector<int64_t> vals;
              for (const Interval64& iv : ivs) {
                for (int64_t v = iv.first; v <= iv.second && vals.size() < 16384U; ++v) {
                  vals.push_back(v);
                  if (v == iv.second) {
                    break;
                  }
                }
              }
              const size_t actual_bins = std::min<size_t>(n_bins, vals.size());
              if (actual_bins > 0U) {
                const size_t chunk = vals.size() / actual_bins;
                for (size_t i = 0; i < actual_bins; ++i) {
                  const size_t start = i * chunk;
                  const size_t end = (i + 1U == actual_bins) ? vals.size() : (start + chunk);
                  std::vector<Interval64> bin_ivs;
                  bin_ivs.reserve(end - start);
                  for (size_t k = start; k < end; ++k) {
                    bin_ivs.push_back(fc4sc::interval<int64_t>(vals[k], vals[k]));
                  }
                  const std::string elem_name = fmt::format("{}[{}]", b.name, i);
                  fc4sc::bin<int64_t>(elem_name, NormalizeIntervals(std::move(bin_ivs)))
                      .add_to_cvp(*raw_cp);
                }
              }
            }
            break;
          }
          case ir::BinKind::kTransition: {
            std::vector<fc4sc::trans<int64_t>> ts;
            ts.reserve(b.transitions.size());
            for (const auto& seq : b.transitions) {
              ts.push_back(MakeTransFromSteps(seq, dom_lo, dom_hi));
            }
            if (!ts.empty()) {
              AddTransitionBinList<fc4sc::transition_bin<int64_t>>(*raw_cp, b.name, ts);
            }
            break;
          }
          case ir::BinKind::kTransitionArray: {
            std::vector<fc4sc::trans<int64_t>> ts;
            ts.reserve(b.transitions.size());
            for (const auto& seq : b.transitions) {
              ts.push_back(MakeTransFromSteps(seq, dom_lo, dom_hi));
            }
            if (!ts.empty()) {
              AddTransitionBinList<fc4sc::transition_bin_array<int64_t>>(*raw_cp, b.name, ts);
            }
            break;
          }
          case ir::BinKind::kDefault:
          case ir::BinKind::kDefaultSequence:
          case ir::BinKind::kIgnore:
          case ir::BinKind::kIllegal:
          case ir::BinKind::kIgnoreTransition:
          case ir::BinKind::kIllegalTransition:
            break;
        }
        const size_t after = raw_cpd != nullptr ? raw_cpd->bins_data.size() : 0u;
        track_added(cp_meta.regular_spec_idx, &cp_meta.regular_wildcards, before, after, bi,
                    !b.ranges.empty(), b.wildcard_patterns, b.ranges, b.is_wildcard);
      }
    } else {
      // IEEE 1800-2023 §19.5.1 automatic bins over the coverpoint's exact bit-width domain.
      const uint32_t max_bins =
          cp.options.auto_bin_max.value_or(cg.options.auto_bin_max.value_or(64U));
      const std::vector<Interval64> parts = SplitDomainIntoAutoBins(dom_lo, dom_hi, max_bins);
      for (const Interval64& p : parts) {
        const std::vector<Interval64> kept = SubtractIntervals(p, norm_excl);
        if (kept.empty()) {
          continue;
        }
        const std::string bname = p.first == p.second
                                      ? fmt::format("auto[{}]", p.first)
                                      : fmt::format("auto[{}:{}]", p.first, p.second);
        fc4sc::bin<int64_t>(bname, kept).add_to_cvp(*raw_cp);
      }
    }

    // Pass 3: default & default sequence bins last so `update_default_bins()` sees all intervals.
    for (size_t bi = 0; bi < cp.bins.size(); ++bi) {
      const ir::BinSpecIR& b = cp.bins[bi];
      const size_t before = raw_cpd != nullptr ? raw_cpd->default_bins_data.size() : 0u;
      if (b.kind == ir::BinKind::kDefault) {
        fc4sc::default_bin<int64_t>(b.name).add_to_cvp(*raw_cp);
      } else if (b.kind == ir::BinKind::kDefaultSequence) {
        fc4sc::default_sequence_bin<int64_t>(b.name).add_to_cvp(*raw_cp);
      }
      const size_t after = raw_cpd != nullptr ? raw_cpd->default_bins_data.size() : 0u;
      track_added(cp_meta.default_spec_idx, nullptr, before, after, bi, true, {}, {}, false);
    }

    if (cp_meta.NeedsCustom()) {
      state->needs_custom_sample = true;
    }
    cp_ptrs[cp.name] = raw_cp;
    state->cp_factories.push_back(std::move(cp_fact));
    state->cp_names.push_back(cp.name);
    state->cp_custom.push_back(std::move(cp_meta));
  }

  // Build crosses (arity 2..8) using `cross_bin_array` as a runtime restriction bag (FC4SC-03).
  for (const ir::CrossIR& crs : cg.crosses) {
    std::vector<fc4sc::coverpoint<int64_t>*> cross_cps;
    cross_cps.reserve(crs.coverpoints.size());
    for (const std::string& cp_name : crs.coverpoints) {
      const auto it = cp_ptrs.find(cp_name);
      if (it == cp_ptrs.end()) {
        return std::unexpected(MakeSafeErrorObj(
            ErrorCode::kInvalidOption,
            "cross '" + crs.name + "' references unknown coverpoint '" + cp_name + "'"));
      }
      cross_cps.push_back(it->second);
    }

    CrossCustomMeta cx_meta;
    cx_meta.name = crs.name;
    cx_meta.has_iff = crs.has_iff;
    const std::vector<std::tuple<int64_t>> empty_queue;
    fc4sc::cross_bin_array restrictions("", empty_queue);
    for (size_t cbi = 0; cbi < crs.bins.size(); ++cbi) {
      const ir::CrossBinSpecIR& cb = crs.bins[cbi];
      if (cb.has_iff) {
        cx_meta.any_bin_iff = true;
      }
      if (cb.kind == ir::BinKind::kDefault) {
        restrictions.bins.push_back(fc4sc::default_cross_bin(cb.name));
        cx_meta.user_bin_spec_idx.push_back(cbi);
        continue;
      }
      if (cb.select == nullptr) {
        continue;
      }
      const fc4sc::select_expression sel = BuildCrossSelect(*cb.select, cp_ptrs, cp_domains);
      if (cb.kind == ir::BinKind::kIgnore) {
        restrictions.bins.push_back(fc4sc::ignore_cross_bin(cb.name, sel));
      } else if (cb.kind == ir::BinKind::kIllegal) {
        restrictions.bins.push_back(fc4sc::illegal_cross_bin(cb.name, sel));
      } else {
        restrictions.bins.emplace_back(cb.name, sel);
      }
      cx_meta.user_bin_spec_idx.push_back(cbi);
    }

    AddCrossByArity(*state->factory, crs.name, cross_cps, restrictions, !restrictions.bins.empty());
    if (!state->factory->cvps.empty()) {
      if (auto* raw_crs = dynamic_cast<fc4sc::cross_base*>(state->factory->cvps.back())) {
        ApplyCrossOptions(*raw_crs, crs.options, crs.type_options);
        if (!crs.options.at_least.has_value() && cg.options.at_least.has_value()) {
          raw_crs->option().at_least = *cg.options.at_least;
        }
      }
    }
    if (cx_meta.NeedsCustom()) {
      state->needs_custom_sample = true;
    }
    state->cross_custom.emplace(crs.name, std::move(cx_meta));
  }

  types_[cg.name] = std::move(state);
  return {};
}

}  // namespace svpp::fc4sc_adapter::detail
