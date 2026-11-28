// =============================================================================
// svl_fc4sc/src/fc4sc_collector.cpp — Accellera FC4SC Adapter Implementation
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Translates format-neutral `svl::ir::CovergroupIR` into runtime FC4SC objects
// (`fc4sc::dynamic_covergroup_factory`, `fc4sc::dynamic_covergroup`,
// `fc4sc::coverpoint<int64_t>`, `fc4sc::cross<int64_t, ...>`) owned inside an
// isolated per-collector `fc4sc::global` context.
//
// Fork-issue defenses (documented in `research/fork-issues-flushed.md`):
//   - FC4SC-01: Every `noexcept` boundary catches `illegal_bin_sample_exception`,
//               `std::exception`, raw `std::string`, raw `const char*`, and `...`.
//   - FC4SC-02: `<fc4sc/fc4sc.hpp>` is isolated inside this `.cpp` only.
//   - FC4SC-03: Compile-time variadic `cross<int64_t, ...>` dispatched for
//               arities 2..8 using `cross_bin_array` as a runtime restriction bag.
//   - FC4SC-04: In-memory `Snapshot`/`Restore` captures and restores hit counts
//               for speculative `RunWhatIf` rollbacks.
//   - FC4SC-05: `XmlSaveMutex()` serializes `xml_printer::coverage_save()`
//               around its non-thread-safe `std::localtime()` call.
//   - FC4SC-06: `~SvlFc4scCollector()` explicitly frees `ctx_->dflt_scp` before
//               destroying `ctx_` (`~fc4sc::global()` omits `delete dflt_scp`).
//   - FC4SC-07: `Sample()` iterates `cg->cvps` directly so an illegal-bin hit
//               in one coverpoint does not abort sampling sibling coverpoints.
//   - FC4SC-08: Instance names are checked/disambiguated before calling
//               `new dynamic_covergroup(...)` so `name_check()` never executes
//               its uncatchable bare `throw;` (`std::terminate()`).
//   - FC4SC-09: Runtime transition step vectors (1..16 steps) and transition
//               lists (1..8 sequences) are dispatched to `fc4sc::trans<int64_t>`.
// =============================================================================

#include "svl/fc4sc/fc4sc_collector.hpp"

// Isolated FC4SC inclusion (FC4SC-02: fc4sc.hpp emits global `using` decls).
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fc4sc.hpp>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace svl::fc4sc_adapter {
namespace {

using CpFactory = fc4sc::dynamic_coverpoint_factory<int64_t(int64_t), bool(bool)>;
using Interval64 = fc4sc::interval_t<int64_t>;

/// Serializes `xml_printer::coverage_save` around `std::localtime()` (FC4SC-05).
std::mutex& XmlSaveMutex() noexcept {
  static std::mutex mu;
  return mu;
}

/// Exception-safe Error constructor for `noexcept` boundary methods (FC4SC-01).
[[nodiscard]] Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                     std::string_view detail = {}) noexcept {
  try {
    std::string msg;
    msg.reserve(prefix.size() + detail.size());
    msg.append(prefix);
    msg.append(detail);
    return Error::Make(code, std::move(msg));
  } catch (...) {
    return Error{.code = code, .message = {}, .loc = SourceLoc::Unknown(), .suggestions = {}};
  }
}

[[nodiscard]] std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (const char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

/// Computes the inclusive `[lo, hi]` signed/unsigned domain of a coverpoint expression
/// represented in `int64_t` (IEEE 1800-2023 §19.5.1).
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

template <size_t... Is>
[[nodiscard]] fc4sc::trans<int64_t> MakeTransFromStepsImpl(
    const std::vector<fc4sc::trans_repeat_t<std::vector<Interval64>>>& steps,
    std::index_sequence<Is...> /*seq*/) {
  return fc4sc::trans<int64_t>(steps[Is]...);
}

/// Runtime step-count dispatcher (1..16 steps) for `fc4sc::trans<int64_t>` (FC4SC-09).
[[nodiscard]] fc4sc::trans<int64_t> MakeTransFromSteps(
    const std::vector<ir::TransStepIR>& raw_steps, int64_t dom_lo, int64_t dom_hi) {
  std::vector<fc4sc::trans_repeat_t<std::vector<Interval64>>> steps;
  steps.reserve(raw_steps.size());
  for (const ir::TransStepIR& s : raw_steps) {
    steps.push_back(ConvertTransStep(s, dom_lo, dom_hi));
  }
  switch (steps.size()) {
    case 1:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<1>{});
    case 2:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<2>{});
    case 3:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<3>{});
    case 4:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<4>{});
    case 5:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<5>{});
    case 6:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<6>{});
    case 7:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<7>{});
    case 8:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<8>{});
    case 9:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<9>{});
    case 10:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<10>{});
    case 11:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<11>{});
    case 12:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<12>{});
    case 13:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<13>{});
    case 14:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<14>{});
    case 15:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<15>{});
    case 16:
      return MakeTransFromStepsImpl(steps, std::make_index_sequence<16>{});
    default:
      throw std::invalid_argument("transition bin step count must be in [1, 16]");
  }
}

template <typename BinT, size_t... Is>
void AddTransitionBinImpl(fc4sc::coverpoint<int64_t>& cvp, const std::string& name,
                          const std::vector<fc4sc::trans<int64_t>>& ts,
                          std::index_sequence<Is...> /*seq*/) {
  BinT(name, ts[Is]...).add_to_cvp(cvp);
}

template <typename BinT>
void AddTransitionBinList(fc4sc::coverpoint<int64_t>& cvp, const std::string& name,
                          const std::vector<fc4sc::trans<int64_t>>& ts) {
  switch (ts.size()) {
    case 1:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<1>{});
      return;
    case 2:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<2>{});
      return;
    case 3:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<3>{});
      return;
    case 4:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<4>{});
      return;
    case 5:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<5>{});
      return;
    case 6:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<6>{});
      return;
    case 7:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<7>{});
      return;
    case 8:
      AddTransitionBinImpl<BinT>(cvp, name, ts, std::make_index_sequence<8>{});
      return;
    default:
      throw std::invalid_argument("transition bin supports 1..8 comma-separated transitions");
  }
}

/// Builds an FC4SC `select_expression` tree from `svl::ir::CrossSelectExpr`.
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

// =============================================================================
// Snapshot Data Model (FC4SC-04: fast in-memory rollback for `RunWhatIf`)
// =============================================================================

struct BinHitSnapshot {
  std::vector<uint64_t> interval_hits;
  std::map<int64_t, uint64_t> default_value_hits;
  struct PatternSnap {
    std::vector<fc4sc::trans_pattern<int64_t>::thread> threads;
    uint64_t last_sample = 0;
  };
  std::vector<PatternSnap> pattern_snaps;
};

struct CoverpointSnapshot {
  uint64_t misses = 0;
  std::vector<BinHitSnapshot> regular_bins;
  std::vector<BinHitSnapshot> illegal_bins;
  std::vector<BinHitSnapshot> ignore_bins;
  std::vector<BinHitSnapshot> default_bins;
};

struct CrossSnapshot {
  uint64_t misses = 0;
  std::map<std::vector<size_t>, uint64_t> auto_bins;
  std::vector<uint64_t> user_bin_hits;
};

struct InstanceSnapshot {
  uint32_t inst_id = 0;
  bool started = true;
  bool collect = true;
  std::vector<CoverpointSnapshot> coverpoints;
  std::vector<CrossSnapshot> crosses;
};

struct Fc4scSnapshotData final : public sim::CoverageSnapshotData {
  std::vector<InstanceSnapshot> instances;
  std::vector<sim::IllegalBinHit> illegal_hits;
};

BinHitSnapshot CaptureBinHit(const fc4sc::bin_base_data_model* bd) {
  BinHitSnapshot snap;
  if (bd == nullptr) {
    return snap;
  }
  auto* mut = const_cast<fc4sc::bin_base_data_model*>(bd);
  snap.interval_hits = mut->get_interval_hits();
  if (const auto* def = dynamic_cast<const fc4sc::default_bin_data_model<int64_t>*>(bd)) {
    snap.default_value_hits = def->value_hits;
  }
  if (const auto* tr = dynamic_cast<const fc4sc::transition_bin_data_model<int64_t>*>(bd)) {
    snap.pattern_snaps.reserve(tr->patterns.size());
    for (const auto& pat : tr->patterns) {
      snap.pattern_snaps.push_back(
          BinHitSnapshot::PatternSnap{.threads = pat.threads, .last_sample = pat.last_sample});
    }
  }
  return snap;
}

void RestoreBinHit(fc4sc::bin_base_data_model* bd, const BinHitSnapshot& snap) {
  if (bd == nullptr) {
    return;
  }
  bd->get_interval_hits() = snap.interval_hits;
  if (auto* def = dynamic_cast<fc4sc::default_bin_data_model<int64_t>*>(bd)) {
    def->value_hits = snap.default_value_hits;
  }
  if (auto* tr = dynamic_cast<fc4sc::transition_bin_data_model<int64_t>*>(bd)) {
    const size_t n = std::min(tr->patterns.size(), snap.pattern_snaps.size());
    for (size_t i = 0; i < n; ++i) {
      tr->patterns[i].threads = snap.pattern_snaps[i].threads;
      tr->patterns[i].last_sample = snap.pattern_snaps[i].last_sample;
    }
  }
}

// =============================================================================
// SvlFc4scCollector — Concrete Leaf Adapter for `sim::CoverageCollector`
// =============================================================================

class SvlFc4scCollector final : public sim::CoverageCollector {
 public:
  SvlFc4scCollector() : ctx_(fc4sc::global::create_new_context()) {}

  ~SvlFc4scCollector() override {
    // Destroy instances and factories before freeing `ctx_` so FC4SC's
    // weak_ptr `valid_data` checks never observe dangling `cvg_data`.
    instances_.clear();
    types_.clear();
    if (ctx_ != nullptr) {
      // Fork Issue FC4SC-06: `~fc4sc::global()` deletes `scps_data` entries
      // (which frees `dflt_scp->scp_data`) but never calls `delete dflt_scp`.
      delete ctx_->dflt_scp;
      ctx_->dflt_scp = nullptr;
      ctx_.reset();
    }
  }

  SvlFc4scCollector(const SvlFc4scCollector&) = delete;
  SvlFc4scCollector& operator=(const SvlFc4scCollector&) = delete;

  [[nodiscard]] Status RegisterCovergroup(const ir::CovergroupIR& cg) noexcept override {
    try {
      return RegisterCovergroupImpl(cg);
    } catch (const std::exception& ex) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc register error: ", ex.what()));
    } catch (const std::string& msg) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc register error: ", msg));
    } catch (const char* msg) {
      return std::unexpected(MakeSafeErrorObj(
          ErrorCode::kInternal, "fc4sc register error: ", msg != nullptr ? msg : "unknown"));
    } catch (...) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc register error: unknown exception"));
    }
  }

  [[nodiscard]] Result<uint32_t> Instantiate(std::string_view type_name,
                                             std::string_view inst_name) noexcept override {
    try {
      return InstantiateImpl(type_name, inst_name);
    } catch (const std::exception& ex) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc instantiate error: ", ex.what()));
    } catch (const std::string& msg) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc instantiate error: ", msg));
    } catch (const char* msg) {
      return std::unexpected(MakeSafeErrorObj(
          ErrorCode::kInternal, "fc4sc instantiate error: ", msg != nullptr ? msg : "unknown"));
    } catch (...) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc instantiate error: unknown exception"));
    }
  }

  [[nodiscard]] Result<std::vector<sim::IllegalBinHit>> Sample(
      uint32_t inst_id, uint64_t sim_time,
      std::span<const sim::SamplePointValue> values) noexcept override {
    try {
      return SampleImpl(inst_id, sim_time, values);
    } catch (const std::exception& ex) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc sample error: ", ex.what()));
    } catch (const std::string& msg) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc sample error: ", msg));
    } catch (const char* msg) {
      return std::unexpected(MakeSafeErrorObj(
          ErrorCode::kInternal, "fc4sc sample error: ", msg != nullptr ? msg : "unknown"));
    } catch (...) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc sample error: unknown exception"));
    }
  }

  void Start(uint32_t inst_id) noexcept override {
    try {
      auto it = instances_.find(inst_id);
      if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
        return;
      }
      it->second->started = true;
      it->second->cg->start();
    } catch (...) {
      // Ignore invalid-handle errors in noexcept control path.
      (void)inst_id;
    }
  }

  void Stop(uint32_t inst_id) noexcept override {
    try {
      auto it = instances_.find(inst_id);
      if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
        return;
      }
      it->second->started = false;
      it->second->cg->stop();
    } catch (...) {
      (void)inst_id;
    }
  }

  [[nodiscard]] double GetInstCoverage(uint32_t inst_id) const noexcept override {
    try {
      auto it = instances_.find(inst_id);
      if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
        return 0.0;
      }
      return it->second->cg->get_inst_coverage();
    } catch (...) {
      return 0.0;
    }
  }

  [[nodiscard]] double GetTypeCoverage(std::string_view type_name) const noexcept override {
    try {
      if (ctx_ == nullptr) {
        return 0.0;
      }
      const std::string tname(type_name);
      const auto& scopes = fc4sc::global::get_scopes_data(ctx_.get());
      const auto sit = scopes.find(_FC4SC_DEFAULT_SCOPE_TYPE_);
      if (sit == scopes.end() || sit->second == nullptr) {
        return 0.0;
      }
      if (sit->second->cvg_type_table.find(tname) == sit->second->cvg_type_table.end()) {
        return 0.0;
      }
      return fc4sc::global::get_coverage(_FC4SC_DEFAULT_SCOPE_TYPE_, tname, ctx_.get());
    } catch (...) {
      return 0.0;
    }
  }

  [[nodiscard]] double GetTotalCoverage() const noexcept override {
    try {
      if (ctx_ == nullptr || instances_.empty()) {
        return 0.0;
      }
      return fc4sc::global::get_coverage(ctx_.get());
    } catch (...) {
      return 0.0;
    }
  }

  [[nodiscard]] Status SetDbName(std::string_view path) noexcept override {
    try {
      db_name_ = std::string(path);
      if (ctx_ != nullptr) {
        fc4sc::global::set_coverage_db_name(db_name_, ctx_.get());
      }
      return {};
    } catch (const std::exception& ex) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "fc4sc set_db_name: ", ex.what()));
    } catch (...) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "fc4sc set_db_name failed"));
    }
  }

  [[nodiscard]] Status SaveUcis(std::string_view path) const noexcept override {
    try {
      const std::string target = path.empty() ? db_name_ : std::string(path);
      if (target.empty()) {
        return std::unexpected(
            MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: empty coverage database path"));
      }
      {
        std::ofstream probe(target);
        if (!probe.is_open()) {
          return std::unexpected(
              MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: unable to open for writing: ", target));
        }
      }
      {
        // Fork Issue FC4SC-05: guard `std::localtime()` inside `xml_printer::print_data_xml`.
        std::scoped_lock<std::mutex> lock(XmlSaveMutex());
        xml_printer::coverage_save(target, ctx_.get());
      }
      return {};
    } catch (const std::exception& ex) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: ", ex.what()));
    } catch (const std::string& msg) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: ", msg));
    } catch (const char* msg) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: ", msg != nullptr ? msg : ""));
    } catch (...) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: unknown error"));
    }
  }

  [[nodiscard]] Result<uint64_t> LoadUcis(std::string_view path) noexcept override {
    try {
      if (ctx_ == nullptr) {
        return std::unexpected(MakeSafeErrorObj(ErrorCode::kInternal, "LoadUcis: null context"));
      }
      const uint64_t loaded = fc4sc::load_coverage_db(std::string(path), ctx_.get());
      return loaded;
    } catch (const std::exception& ex) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "LoadUcis: ", ex.what()));
    } catch (const std::string& msg) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "LoadUcis: ", msg));
    } catch (const char* msg) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kIo, "LoadUcis: ", msg != nullptr ? msg : ""));
    } catch (...) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "LoadUcis: unknown error"));
    }
  }

  [[nodiscard]] sim::CoverageReport BuildReport() const noexcept override {
    sim::CoverageReport report;
    try {
      report.total_coverage_pct = GetTotalCoverage();
      report.illegal_hits = recorded_illegal_hits_;
      report.covergroups.reserve(instance_order_.size());

      for (const uint32_t inst_id : instance_order_) {
        const auto it = instances_.find(inst_id);
        if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
          continue;
        }
        const InstState& inst = *it->second;
        sim::CovergroupSummary cgs;
        cgs.type_name = inst.type_name;
        cgs.inst_name = inst.inst_name;
        cgs.inst_coverage_pct = inst.cg->get_inst_coverage();
        cgs.type_coverage_pct = GetTypeCoverage(inst.type_name);
        cgs.weight = inst.cg->option().weight;
        cgs.goal = inst.cg->option().goal;

        for (auto* cvp_base : inst.cg->cvps) {
          if (auto* cp = dynamic_cast<fc4sc::coverpoint<int64_t>*>(cvp_base)) {
            sim::CoverpointSummary cps;
            cps.name = cp->name();
            int covered = 0;
            int total = 0;
            cps.coverage_pct = cp->get_inst_coverage(covered, total);
            cps.weight = static_cast<uint32_t>(cp->get_weight());
            cps.covered_bins = static_cast<uint32_t>(std::max(0, covered));
            cps.total_bins = static_cast<uint32_t>(std::max(0, total));
            const uint32_t at_least = cp->option().at_least;

            for (const auto* bb : cp->get_bins_base()) {
              sim::CoverageBinSummary bs;
              bs.name = bb->name();
              bs.hits = bb->get_hitcount();
              bs.at_least = at_least;
              if (const auto* typed_b = dynamic_cast<const fc4sc::bin<int64_t>*>(bb)) {
                const auto& decs = typed_b->get_intervals_decimal();
                for (const auto& iv_str : decs) {
                  int64_t lo = 0;
                  int64_t hi = 0;
                  (void)std::from_chars(iv_str.first.data(),
                                        iv_str.first.data() + iv_str.first.size(), lo);
                  (void)std::from_chars(iv_str.second.data(),
                                        iv_str.second.data() + iv_str.second.size(), hi);
                  bs.intervals.emplace_back(lo, hi);
                }
              }
              cps.bins.push_back(std::move(bs));
            }
            for (const auto* bb : cp->get_illegal_bins_base()) {
              sim::CoverageBinSummary bs;
              bs.name = bb->name();
              bs.hits = bb->get_hitcount();
              bs.at_least = at_least;
              bs.is_illegal = true;
              cps.bins.push_back(std::move(bs));
            }
            for (const auto* bb : cp->get_ignore_bins_base()) {
              sim::CoverageBinSummary bs;
              bs.name = bb->name();
              bs.hits = bb->get_hitcount();
              bs.at_least = at_least;
              bs.is_ignore = true;
              cps.bins.push_back(std::move(bs));
            }
            cgs.coverpoints.push_back(std::move(cps));
          } else if (auto* crs = dynamic_cast<fc4sc::cross_base*>(cvp_base)) {
            sim::CrossSummary cs;
            cs.name = crs->name();
            int covered = 0;
            int total = 0;
            cs.coverage_pct = crs->get_inst_coverage(covered, total);
            cs.weight = static_cast<uint32_t>(crs->get_weight());
            cs.covered_bins = static_cast<uint32_t>(std::max(0, covered));
            cs.total_bins = static_cast<uint32_t>(std::max(0, total));
            cgs.crosses.push_back(std::move(cs));
          }
        }
        report.covergroups.push_back(std::move(cgs));
      }
    } catch (...) {
      // Return partial report safely.
      return report;
    }
    return report;
  }

  [[nodiscard]] std::shared_ptr<const sim::CoverageSnapshotData> CaptureSnapshot()
      const noexcept override {
    try {
      auto snap = std::make_shared<Fc4scSnapshotData>();
      snap->illegal_hits = recorded_illegal_hits_;
      snap->instances.reserve(instance_order_.size());

      for (const uint32_t inst_id : instance_order_) {
        const auto it = instances_.find(inst_id);
        if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
          continue;
        }
        const InstState& inst = *it->second;
        InstanceSnapshot is;
        is.inst_id = inst_id;
        is.started = inst.started;
        is.collect = inst.cg->is_collecting();

        for (auto* cvp_base : inst.cg->cvps) {
          auto* data = cvp_base->get_data();
          if (auto* cpd = dynamic_cast<fc4sc::coverpoint_base_data_model*>(data)) {
            CoverpointSnapshot cs;
            cs.misses = cpd->misses;
            for (const auto* b : cpd->bins_data) {
              cs.regular_bins.push_back(CaptureBinHit(b));
            }
            for (const auto* b : cpd->illegal_bins_data) {
              cs.illegal_bins.push_back(CaptureBinHit(b));
            }
            for (const auto* b : cpd->ignore_bins_data) {
              cs.ignore_bins.push_back(CaptureBinHit(b));
            }
            for (const auto* b : cpd->default_bins_data) {
              cs.default_bins.push_back(CaptureBinHit(b));
            }
            is.coverpoints.push_back(std::move(cs));
          } else if (auto* crsd = dynamic_cast<fc4sc::cross_data_model*>(data)) {
            CrossSnapshot xs;
            xs.misses = crsd->misses;
            xs.auto_bins = crsd->bins;
            xs.user_bin_hits.reserve(crsd->user_bins.size());
            for (const auto& ub : crsd->user_bins) {
              xs.user_bin_hits.push_back(ub.hits);
            }
            is.crosses.push_back(std::move(xs));
          }
        }
        snap->instances.push_back(std::move(is));
      }
      return snap;
    } catch (...) {
      return nullptr;
    }
  }

  void RestoreSnapshot(
      const std::shared_ptr<const sim::CoverageSnapshotData>& snap) noexcept override {
    try {
      const auto* fc_snap = dynamic_cast<const Fc4scSnapshotData*>(snap.get());
      if (fc_snap == nullptr) {
        return;
      }
      recorded_illegal_hits_ = fc_snap->illegal_hits;
      for (const InstanceSnapshot& is : fc_snap->instances) {
        auto it = instances_.find(is.inst_id);
        if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
          continue;
        }
        InstState& inst = *it->second;
        inst.started = is.started;
        if (is.collect) {
          inst.cg->start();
        } else {
          inst.cg->stop();
        }
        size_t cp_idx = 0;
        size_t crs_idx = 0;
        for (auto* cvp_base : inst.cg->cvps) {
          auto* data = cvp_base->get_data();
          if (auto* cpd = dynamic_cast<fc4sc::coverpoint_base_data_model*>(data)) {
            if (cp_idx >= is.coverpoints.size()) {
              break;
            }
            const CoverpointSnapshot& cs = is.coverpoints[cp_idx++];
            cpd->misses = cs.misses;
            for (size_t i = 0; i < std::min(cpd->bins_data.size(), cs.regular_bins.size()); ++i) {
              RestoreBinHit(cpd->bins_data[i], cs.regular_bins[i]);
            }
            for (size_t i = 0; i < std::min(cpd->illegal_bins_data.size(), cs.illegal_bins.size());
                 ++i) {
              RestoreBinHit(cpd->illegal_bins_data[i], cs.illegal_bins[i]);
            }
            for (size_t i = 0; i < std::min(cpd->ignore_bins_data.size(), cs.ignore_bins.size());
                 ++i) {
              RestoreBinHit(cpd->ignore_bins_data[i], cs.ignore_bins[i]);
            }
            for (size_t i = 0; i < std::min(cpd->default_bins_data.size(), cs.default_bins.size());
                 ++i) {
              RestoreBinHit(cpd->default_bins_data[i], cs.default_bins[i]);
            }
          } else if (auto* crsd = dynamic_cast<fc4sc::cross_data_model*>(data)) {
            if (crs_idx >= is.crosses.size()) {
              break;
            }
            const CrossSnapshot& xs = is.crosses[crs_idx++];
            crsd->misses = xs.misses;
            crsd->bins = xs.auto_bins;
            for (size_t i = 0; i < std::min(crsd->user_bins.size(), xs.user_bin_hits.size()); ++i) {
              crsd->user_bins[i].hits = xs.user_bin_hits[i];
            }
          }
        }
      }
    } catch (...) {
      // Best-effort restore on noexcept path.
      (void)snap;
    }
  }

 private:
  struct TypeState {
    ir::CovergroupIR ir;
    std::unique_ptr<fc4sc::dynamic_covergroup_factory> factory;
    std::vector<CpFactory> cp_factories;
    std::vector<std::string> cp_names;
  };

  struct InstState {
    std::string type_name;
    std::string inst_name;
    SourceLoc loc = SourceLoc::Unknown();
    std::vector<std::string> cp_names;
    std::unordered_map<std::string, size_t> cp_index;
    // Stable per-element addresses (`std::deque<bool>` is NOT bit-packed) so
    // `bind_sample` / `bind_condition` references remain valid for instance lifetime.
    std::deque<int64_t> staged_vals;
    std::deque<bool> staged_iffs;
    size_t cp_count = 0;
    std::unique_ptr<fc4sc::dynamic_covergroup> cg;
    bool started = true;
  };

  static void ApplyCoverpointOptions(fc4sc::coverpoint<int64_t>& cp,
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

  static void ApplyCrossOptions(fc4sc::cross_base& crs, const ir::CoverageOptionsIR& opt,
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

  static void ApplyCovergroupOptions(fc4sc::dynamic_covergroup& cg,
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
  }

  Status RegisterCovergroupImpl(const ir::CovergroupIR& cg) {
    if (types_.find(cg.name) != types_.end()) {
      return {};
    }
    auto state = std::make_unique<TypeState>();
    state->ir = cg;
    const std::string file_str =
        cg.loc.file == 0U ? std::string("<sv>") : fmt::format("file#{}", cg.loc.file);
    const int line_num = cg.loc.line > 0 ? static_cast<int>(cg.loc.line) : 1;
    state->factory = std::make_unique<fc4sc::dynamic_covergroup_factory>(
        cg.name.c_str(), file_str.c_str(), line_num);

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

      // Pass 1: ignore & illegal value/transition bins first, collecting excluded intervals.
      std::vector<Interval64> excl_intervals;
      bool has_regular_bin = false;
      for (const ir::BinSpecIR& b : cp.bins) {
        if (b.kind == ir::BinKind::kIgnore) {
          const auto ivs = ResolveRanges(b.ranges, dom_lo, dom_hi);
          excl_intervals.insert(excl_intervals.end(), ivs.begin(), ivs.end());
          if (!ivs.empty()) {
            fc4sc::ignore_bin<int64_t>(b.name, ivs).add_to_cvp(*raw_cp);
          }
        } else if (b.kind == ir::BinKind::kIllegal) {
          const auto ivs = ResolveRanges(b.ranges, dom_lo, dom_hi);
          excl_intervals.insert(excl_intervals.end(), ivs.begin(), ivs.end());
          if (!ivs.empty()) {
            fc4sc::illegal_bin<int64_t>(b.name, ivs).add_to_cvp(*raw_cp);
          }
        } else if (b.kind == ir::BinKind::kIgnoreTransition) {
          std::vector<fc4sc::trans<int64_t>> ts;
          ts.reserve(b.transitions.size());
          for (const auto& seq : b.transitions) {
            ts.push_back(MakeTransFromSteps(seq, dom_lo, dom_hi));
          }
          if (!ts.empty()) {
            AddTransitionBinList<fc4sc::ignore_transition_bin<int64_t>>(*raw_cp, b.name, ts);
          }
        } else if (b.kind == ir::BinKind::kIllegalTransition) {
          std::vector<fc4sc::trans<int64_t>> ts;
          ts.reserve(b.transitions.size());
          for (const auto& seq : b.transitions) {
            ts.push_back(MakeTransFromSteps(seq, dom_lo, dom_hi));
          }
          if (!ts.empty()) {
            AddTransitionBinList<fc4sc::illegal_transition_bin<int64_t>>(*raw_cp, b.name, ts);
          }
        } else if (b.kind == ir::BinKind::kExplicit || b.kind == ir::BinKind::kArray ||
                   b.kind == ir::BinKind::kFixedArray || b.kind == ir::BinKind::kTransition ||
                   b.kind == ir::BinKind::kTransitionArray) {
          has_regular_bin = true;
        }
      }
      const std::vector<Interval64> norm_excl = NormalizeIntervals(std::move(excl_intervals));

      // Pass 2: explicit value/array/fixed/transition bins, OR bit-width-aware auto bins.
      if (has_regular_bin) {
        for (const ir::BinSpecIR& b : cp.bins) {
          switch (b.kind) {
            case ir::BinKind::kExplicit: {
              const auto ivs = ResolveRanges(b.ranges, dom_lo, dom_hi);
              if (!ivs.empty()) {
                fc4sc::bin<int64_t>(b.name, ivs).add_to_cvp(*raw_cp);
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
      for (const ir::BinSpecIR& b : cp.bins) {
        if (b.kind == ir::BinKind::kDefault) {
          fc4sc::default_bin<int64_t>(b.name).add_to_cvp(*raw_cp);
        } else if (b.kind == ir::BinKind::kDefaultSequence) {
          fc4sc::default_sequence_bin<int64_t>(b.name).add_to_cvp(*raw_cp);
        }
      }

      cp_ptrs[cp.name] = raw_cp;
      state->cp_factories.push_back(std::move(cp_fact));
      state->cp_names.push_back(cp.name);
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

      const std::vector<std::tuple<int64_t>> empty_queue;
      fc4sc::cross_bin_array restrictions("", empty_queue);
      for (const ir::CrossBinSpecIR& cb : crs.bins) {
        if (cb.kind == ir::BinKind::kDefault) {
          restrictions.bins.push_back(fc4sc::default_cross_bin(cb.name));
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
      }

      AddCrossByArity(*state->factory, crs.name, cross_cps, restrictions,
                      !restrictions.bins.empty());
      if (!state->factory->cvps.empty()) {
        if (auto* raw_crs = dynamic_cast<fc4sc::cross_base*>(state->factory->cvps.back())) {
          ApplyCrossOptions(*raw_crs, crs.options, crs.type_options);
        }
      }
    }

    types_[cg.name] = std::move(state);
    return {};
  }

  Result<uint32_t> InstantiateImpl(std::string_view type_name, std::string_view inst_name) {
    const auto it = types_.find(std::string(type_name));
    if (it == types_.end() || it->second == nullptr) {
      return std::unexpected(MakeSafeErrorObj(
          ErrorCode::kRuntime, "unknown covergroup type '" + std::string(type_name) + "'"));
    }
    TypeState& type = *it->second;
    const uint32_t handle = next_inst_id_++;

    // Fork Issue FC4SC-08: ensure instance name is unique in default scope so
    // `scp_base_data_model::name_check()` never hits its bare `throw;` (`std::terminate()`).
    std::string base_name =
        inst_name.empty() ? fmt::format("{}_{}", type_name, handle) : std::string(inst_name);
    if (type.ir.options.name.has_value() && !type.ir.options.name->empty() && inst_name.empty()) {
      base_name = *type.ir.options.name;
    }
    std::string unique_name = base_name;
    uint32_t suffix = 1;
    while (used_inst_names_.contains(unique_name)) {
      unique_name = fmt::format("{}_{}", base_name, suffix++);
    }
    used_inst_names_.insert(unique_name);

    auto inst = std::make_unique<InstState>();
    inst->type_name = std::string(type_name);
    inst->inst_name = unique_name;
    inst->loc = type.ir.loc;
    inst->cp_names = type.cp_names;
    inst->cp_count = type.cp_names.size();
    if (inst->cp_count > 0U) {
      inst->staged_vals.assign(inst->cp_count, 0);
      inst->staged_iffs.assign(inst->cp_count, false);
      for (size_t i = 0; i < inst->cp_count; ++i) {
        inst->cp_index[inst->cp_names[i]] = i;
      }
    }

    const std::string file_str =
        type.ir.loc.file == 0U ? std::string("<sv>") : fmt::format("file#{}", type.ir.loc.file);
    const int line_num = type.ir.loc.line > 0 ? static_cast<int>(type.ir.loc.line) : 1;

    inst->cg = std::make_unique<fc4sc::dynamic_covergroup>(*type.factory, unique_name,
                                                           file_str.c_str(), line_num, ctx_.get());
    ApplyCovergroupOptions(*inst->cg, type.ir.options, type.ir.type_options);

    for (size_t i = 0; i < inst->cp_count; ++i) {
      type.cp_factories[i].bind_sample(*inst->cg, inst->staged_vals[i]);
      type.cp_factories[i].bind_condition(*inst->cg, inst->staged_iffs[i]);
    }

    instance_order_.push_back(handle);
    instances_[handle] = std::move(inst);
    return handle;
  }

  Result<std::vector<sim::IllegalBinHit>> SampleImpl(
      uint32_t inst_id, uint64_t sim_time, std::span<const sim::SamplePointValue> values) {
    auto it = instances_.find(inst_id);
    if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
      return std::unexpected(MakeSafeErrorObj(
          ErrorCode::kRuntime, fmt::format("unknown covergroup handle {}", inst_id)));
    }
    InstState& inst = *it->second;
    std::vector<sim::IllegalBinHit> hits;

    inst.cg->get_cvg_data()->sync_options();
    if (!inst.cg->is_enabled()) {
      return hits;
    }
    if (!inst.started || !inst.cg->is_collecting()) {
      for (auto* cvp : inst.cg->cvps) {
        cvp->on_stopped_sample();
      }
      return hits;
    }
    if (!inst.cg->eval_iff()) {
      return hits;
    }

    // Reset staging slots: missing coverpoints skip sampling via `iff = false`.
    for (size_t i = 0; i < inst.cp_count; ++i) {
      inst.staged_vals[i] = 0;
      inst.staged_iffs[i] = false;
    }
    for (const sim::SamplePointValue& sv : values) {
      const auto idx_it = inst.cp_index.find(sv.coverpoint_name);
      if (idx_it == inst.cp_index.end()) {
        continue;
      }
      const size_t idx = idx_it->second;
      // IEEE 1800-2023 §19.5: X/Z values are excluded from sampling.
      if (sv.has_xz || !sv.iff_pass) {
        inst.staged_iffs[idx] = false;
        continue;
      }
      inst.staged_vals[idx] = sv.is_signed ? sv.signed_val : static_cast<int64_t>(sv.unsigned_val);
      inst.staged_iffs[idx] = true;
    }

    // Fork Issue FC4SC-07: iterate `cg->cvps` directly so an illegal-bin hit in
    // one coverpoint records a structured `IllegalBinHit` without aborting
    // sibling coverpoints (also note FC4SC-10: `coverpoint::sample()` catches
    // `illegal_bin_sample_exception` as `std::exception` and logs a bogus
    // `"sample_expression is not binded"` message to stderr before rethrowing).
    for (auto* cvp : inst.cg->cvps) {
      try {
        cvp->sample();
      } catch (fc4sc::illegal_bin_sample_exception& e) {
        e.update_cvg_info(inst.inst_name);
        sim::IllegalBinHit hit;
        hit.time = sim_time;
        hit.covergroup = inst.type_name;
        hit.instance = inst.inst_name;
        hit.coverpoint = cvp->name();
        hit.bin_name = "illegal";
        hit.loc = inst.loc;
        const auto idx_it = inst.cp_index.find(cvp->name());
        if (idx_it != inst.cp_index.end()) {
          hit.value = inst.staged_vals[idx_it->second];
        }
        ParseIllegalExceptionMessage(e.what(), hit.bin_name, hit.value);
        // Clear `last_sample_success` so crosses on this coverpoint do not hit
        // on the illegal sample.
        cvp->last_sample_success = false;
        cvp->last_bins_hit.clear();
        hits.push_back(hit);
        recorded_illegal_hits_.push_back(std::move(hit));
      }
    }

    return hits;
  }

  std::unique_ptr<fc4sc::global> ctx_;
  std::string db_name_;
  uint32_t next_inst_id_ = 1;
  std::unordered_map<std::string, std::unique_ptr<TypeState>> types_;
  std::unordered_map<uint32_t, std::unique_ptr<InstState>> instances_;
  std::vector<uint32_t> instance_order_;
  std::unordered_set<std::string> used_inst_names_;
  std::vector<sim::IllegalBinHit> recorded_illegal_hits_;
};

// =============================================================================
// UCIS XML Report Reader (for `svl cov-report <file.xml> [--json]`)
// =============================================================================

[[nodiscard]] uint64_t ParseU64(const std::string& s, uint64_t fallback = 0) noexcept {
  uint64_t v = fallback;
  (void)std::from_chars(s.data(), s.data() + s.size(), v);
  return v;
}

[[nodiscard]] int64_t ParseI64(const std::string& s, int64_t fallback = 0) noexcept {
  int64_t v = fallback;
  (void)std::from_chars(s.data(), s.data() + s.size(), v);
  return v;
}

void CollectCovergroupsFromXml(const fc4sc::ucis_db::xml_node& node,
                               std::vector<sim::CovergroupSummary>& out) {
  for (const auto& child : node.children) {
    if (child == nullptr) {
      continue;
    }
    if (child->name == "instanceCoverages") {
      CollectCovergroupsFromXml(*child, out);
      continue;
    }
    if (child->name == "covergroupCoverage") {
      for (const auto* cg_inst : child->elements("cgInstance")) {
        sim::CovergroupSummary cgs;
        cgs.inst_name = cg_inst->get("name");
        cgs.type_name = cg_inst->get("alias");
        if (cgs.type_name.empty()) {
          cgs.type_name = cgs.inst_name;
        }
        if (const auto* opts = cg_inst->element("options")) {
          cgs.weight = static_cast<uint32_t>(ParseU64(opts->get("weight"), 1));
          cgs.goal = static_cast<uint32_t>(ParseU64(opts->get("goal"), 100));
        }

        double weighted_sum = 0.0;
        double total_weight = 0.0;

        for (const auto* cp_node : cg_inst->elements("coverpoint")) {
          sim::CoverpointSummary cps;
          cps.name = cp_node->get("name");
          uint32_t at_least = 1;
          if (const auto* opts = cp_node->element("options")) {
            cps.weight = static_cast<uint32_t>(ParseU64(opts->get("weight"), 1));
            at_least = static_cast<uint32_t>(ParseU64(opts->get("at_least"), 1));
          }
          for (const auto* b_node : cp_node->elements("coverpointBin")) {
            sim::CoverageBinSummary bs;
            bs.name = b_node->get("name");
            bs.at_least = at_least;
            const std::string btype = b_node->get("type");
            bs.is_ignore = (btype == "ignore");
            bs.is_illegal = (btype == "illegal");
            uint64_t total_hits = 0;
            for (const auto* r_node : b_node->elements("range")) {
              const int64_t lo = ParseI64(r_node->get("from"), 0);
              const int64_t hi = ParseI64(r_node->get("to"), lo);
              bs.intervals.emplace_back(lo, hi);
              if (const auto* stat = r_node->element("contents")) {
                total_hits += ParseU64(stat->get("coverageCount"), 0);
              }
            }
            bs.hits = total_hits;
            if (!bs.is_ignore && !bs.is_illegal) {
              cps.total_bins++;
              if (bs.hits >= bs.at_least) {
                cps.covered_bins++;
              }
            }
            cps.bins.push_back(std::move(bs));
          }
          cps.coverage_pct = cps.total_bins > 0U ? (100.0 * static_cast<double>(cps.covered_bins) /
                                                    static_cast<double>(cps.total_bins))
                                                 : 0.0;
          weighted_sum += cps.coverage_pct * static_cast<double>(cps.weight);
          total_weight += static_cast<double>(cps.weight);
          cgs.coverpoints.push_back(std::move(cps));
        }

        for (const auto* crs_node : cg_inst->elements("cross")) {
          sim::CrossSummary xs;
          xs.name = crs_node->get("name");
          uint32_t at_least = 1;
          if (const auto* opts = crs_node->element("options")) {
            xs.weight = static_cast<uint32_t>(ParseU64(opts->get("weight"), 1));
            at_least = static_cast<uint32_t>(ParseU64(opts->get("at_least"), 1));
          }
          for (const auto* xb_node : crs_node->elements("crossBin")) {
            const std::string btype = xb_node->get("type");
            if (btype == "ignore" || btype == "illegal") {
              continue;
            }
            xs.total_bins++;
            uint64_t hits = 0;
            if (const auto* contents = xb_node->element("contents")) {
              hits = ParseU64(contents->get("coverageCount"), 0);
            }
            if (hits >= at_least) {
              xs.covered_bins++;
            }
          }
          xs.coverage_pct = xs.total_bins > 0U ? (100.0 * static_cast<double>(xs.covered_bins) /
                                                  static_cast<double>(xs.total_bins))
                                               : 0.0;
          weighted_sum += xs.coverage_pct * static_cast<double>(xs.weight);
          total_weight += static_cast<double>(xs.weight);
          cgs.crosses.push_back(std::move(xs));
        }

        cgs.inst_coverage_pct = total_weight > 0.0 ? (weighted_sum / total_weight) : 0.0;
        cgs.type_coverage_pct = cgs.inst_coverage_pct;
        out.push_back(std::move(cgs));
      }
    }
  }
}

}  // namespace

std::unique_ptr<sim::CoverageCollector> CreateFc4scCollector() noexcept {
  try {
    return std::make_unique<SvlFc4scCollector>();
  } catch (...) {
    return nullptr;
  }
}

Status MergeUcisCoverageFiles(const std::vector<std::string>& inputs,
                              std::string_view output) noexcept {
  try {
    if (inputs.empty()) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kInvalidOption,
                                              "cov-merge requires at least one input file"));
    }
    if (output.empty()) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInvalidOption, "cov-merge requires an output file path"));
    }
    fc4sc::merge_coverage_db(inputs, std::string(output));
    return {};
  } catch (const std::exception& ex) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "cov-merge: ", ex.what()));
  } catch (const std::string& msg) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "cov-merge: ", msg));
  } catch (const char* msg) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kIo, "cov-merge: ", msg != nullptr ? msg : ""));
  } catch (...) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "cov-merge: unknown error"));
  }
}

Result<sim::CoverageReport> ReadUcisCoverageReport(std::string_view path) noexcept {
  try {
    auto root = fc4sc::ucis_db::read_xml_file(std::string(path));
    sim::CoverageReport report;
    if (root != nullptr) {
      CollectCovergroupsFromXml(*root, report.covergroups);
    }
    double weighted_sum = 0.0;
    double total_weight = 0.0;
    for (const sim::CovergroupSummary& cg : report.covergroups) {
      weighted_sum += cg.inst_coverage_pct * static_cast<double>(cg.weight);
      total_weight += static_cast<double>(cg.weight);
    }
    report.total_coverage_pct = total_weight > 0.0 ? (weighted_sum / total_weight) : 0.0;
    return report;
  } catch (const std::exception& ex) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "cov-report: ", ex.what()));
  } catch (const std::string& msg) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "cov-report: ", msg));
  } catch (const char* msg) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kIo, "cov-report: ", msg != nullptr ? msg : ""));
  } catch (...) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kIo, "cov-report: unknown error"));
  }
}

std::string FormatCoverageReportText(const sim::CoverageReport& report) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2);
  oss << "Total Coverage: " << report.total_coverage_pct << "%\n";
  for (const sim::CovergroupSummary& cg : report.covergroups) {
    oss << "  covergroup " << cg.type_name << " (" << cg.inst_name
        << "): inst=" << cg.inst_coverage_pct << "% type=" << cg.type_coverage_pct
        << "% weight=" << cg.weight << " goal=" << cg.goal << "\n";
    for (const sim::CoverpointSummary& cp : cg.coverpoints) {
      oss << "    coverpoint " << cp.name << ": " << cp.coverage_pct << "% (" << cp.covered_bins
          << "/" << cp.total_bins << " bins)\n";
      for (const sim::CoverageBinSummary& b : cp.bins) {
        if (b.is_ignore) {
          continue;
        }
        oss << "      bin " << b.name << (b.is_illegal ? " [ILLEGAL]" : "") << ": hits=" << b.hits
            << " (at_least=" << b.at_least << ")\n";
      }
    }
    for (const sim::CrossSummary& crs : cg.crosses) {
      oss << "    cross " << crs.name << ": " << crs.coverage_pct << "% (" << crs.covered_bins
          << "/" << crs.total_bins << " bins)\n";
    }
  }
  if (!report.illegal_hits.empty()) {
    oss << "Illegal Bin Hits: " << report.illegal_hits.size() << "\n";
    for (const sim::IllegalBinHit& h : report.illegal_hits) {
      oss << "  t=" << h.time << " " << h.covergroup << "/" << h.instance << "/" << h.coverpoint
          << "/" << h.bin_name << " value=" << h.value << "\n";
    }
  }
  return oss.str();
}

std::string FormatCoverageReportJson(const sim::CoverageReport& report) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(4);
  oss << R"({"total_coverage_pct":)" << report.total_coverage_pct << R"(,"covergroups":[)";
  for (size_t i = 0; i < report.covergroups.size(); ++i) {
    if (i > 0U) {
      oss << ',';
    }
    const sim::CovergroupSummary& cg = report.covergroups[i];
    oss << R"({"type_name":")" << EscapeJson(cg.type_name) << R"(","inst_name":")"
        << EscapeJson(cg.inst_name) << R"(","inst_coverage_pct":)" << cg.inst_coverage_pct
        << R"(,"type_coverage_pct":)" << cg.type_coverage_pct << R"(,"weight":)" << cg.weight
        << R"(,"goal":)" << cg.goal << R"(,"coverpoints":[)";
    for (size_t j = 0; j < cg.coverpoints.size(); ++j) {
      if (j > 0U) {
        oss << ',';
      }
      const sim::CoverpointSummary& cp = cg.coverpoints[j];
      oss << R"({"name":")" << EscapeJson(cp.name) << R"(","coverage_pct":)" << cp.coverage_pct
          << R"(,"weight":)" << cp.weight << R"(,"covered_bins":)" << cp.covered_bins
          << R"(,"total_bins":)" << cp.total_bins << R"(,"bins":[)";
      for (size_t k = 0; k < cp.bins.size(); ++k) {
        if (k > 0U) {
          oss << ',';
        }
        const sim::CoverageBinSummary& b = cp.bins[k];
        oss << R"({"name":")" << EscapeJson(b.name) << R"(","hits":)" << b.hits << R"(,"at_least":)"
            << b.at_least << R"(,"is_illegal":)" << (b.is_illegal ? "true" : "false")
            << R"(,"is_ignore":)" << (b.is_ignore ? "true" : "false") << '}';
      }
      oss << "]}";
    }
    oss << R"(],"crosses":[)";
    for (size_t j = 0; j < cg.crosses.size(); ++j) {
      if (j > 0U) {
        oss << ',';
      }
      const sim::CrossSummary& crs = cg.crosses[j];
      oss << R"({"name":")" << EscapeJson(crs.name) << R"(","coverage_pct":)" << crs.coverage_pct
          << R"(,"weight":)" << crs.weight << R"(,"covered_bins":)" << crs.covered_bins
          << R"(,"total_bins":)" << crs.total_bins << '}';
    }
    oss << "]}";
  }
  oss << R"(],"illegal_hits":[)";
  for (size_t i = 0; i < report.illegal_hits.size(); ++i) {
    if (i > 0U) {
      oss << ',';
    }
    const sim::IllegalBinHit& h = report.illegal_hits[i];
    oss << R"({"time":)" << h.time << R"(,"covergroup":")" << EscapeJson(h.covergroup)
        << R"(","instance":")" << EscapeJson(h.instance) << R"(","coverpoint":")"
        << EscapeJson(h.coverpoint) << R"(","bin_name":")" << EscapeJson(h.bin_name)
        << R"(","value":)" << h.value << '}';
  }
  oss << "]}";
  return oss.str();
}

}  // namespace svl::fc4sc_adapter
