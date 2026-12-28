// =============================================================================
// svpp_fc4sc/src/fc4sc_bins.cpp — Covergroup Factory & Bin Registration
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Compiles a format-neutral `ir::CovergroupIR` into an FC4SC
// `dynamic_covergroup_factory` plus `CpCustomMeta` / `CrossCustomMeta` tables
// in three ordered passes per coverpoint:
//   - Pass 1: `ignore_bins` and `illegal_bins` (value and transition), recording
//     excluded intervals for IEEE 1800-2023 §19.5.1 auto-bin subtraction.
//   - Pass 2: explicit, array (`bins b[]`), fixed-array (`bins b[N]`), and
//     transition bins — or width-aware automatic bins when no regular bin is
//     declared.
//   - Pass 3: `default` and `default sequence` bins last so FC4SC's
//     `update_default_bins()` observes all declared intervals.
//
// Wide / unsigned-64 / 4-state invariants:
//   - Unsigned coverpoints with `width >= 64` (values >= 2^63 cannot fit in
//     signed `int64_t`), coverpoints wider than 64 bits, and coverpoints with
//     explicit X/Z bin bounds set `is_wide_or_4state = true` so sampling routes
//     through `Logic4`-exact matching in `fc4sc_iff.cpp`.
//   - Element bins of `kArray` and `kFixedArray` receive ONLY their own element
//     or partition slice in `WildcardBinMeta::logic_ranges` (never the entire
//     parent `b.ranges`).
// =============================================================================

/// @file fc4sc_bins.cpp
/// @brief `SvppFc4scCollector::RegisterCovergroupImpl` and wide/4-state/unsigned-64
///        bin-array, fixed-array, and auto-bin materialization helpers.

#include <fmt/format.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <optional>
#include <tuple>
#include <vector>

#include "fc4sc_internal.hpp"

namespace svpp::fc4sc_adapter::detail {

namespace {

template <typename BinT>
void AddTransitionBinList(fc4sc::coverpoint<int64_t>& cvp, const std::string& name,
                          const std::vector<fc4sc::trans<int64_t>>& ts) {
  BinT(name, ts).add_to_cvp(cvp);
}

/// Materializes `kArray` (`bins b[] = { ... }`) for wide / unsigned-64 / 4-state coverpoints,
/// returning per-element `logic_ranges` so each created bin matches only its own value/range.
std::vector<std::vector<ir::BinRangeIR>> AddWideOr4StateArrayBins(
    const ir::BinSpecIR& b, uint32_t width, bool is_signed, int64_t dom_lo, int64_t dom_hi,
    fc4sc::coverpoint<int64_t>& raw_cp) {
  constexpr uint64_t kMaxArrayElems = 4096U;
  std::vector<ir::BinRangeIR> expanded;
  bool too_large = false;
  const Logic4 one = Logic4::FromU64(width, 1U, is_signed);

  for (const ir::BinRangeIR& r : b.ranges) {
    if (!r.is_range) {
      if (expanded.size() >= kMaxArrayElems) {
        too_large = true;
        break;
      }
      expanded.push_back(r);
      continue;
    }
    if (r.is_open_low || r.is_open_high) {
      too_large = true;
      break;
    }
    Logic4 lo = ResolveBoundLogic4(r.low_logic, r.low, width, is_signed);
    Logic4 hi = ResolveBoundLogic4(r.high_logic, r.high, width, is_signed);
    if (!lo.IsKnown() || !hi.IsKnown()) {
      too_large = true;
      break;
    }
    if (CompareKnownLogic4(lo, hi, is_signed) > 0) {
      std::swap(lo, hi);
    }
    const auto span = TryLogic4SpanU64(lo, hi, width, is_signed, kMaxArrayElems - expanded.size());
    if (!span.has_value()) {
      too_large = true;
      break;
    }
    Logic4 cur = lo;
    for (uint64_t k = 0; k < *span; ++k) {
      expanded.push_back(MakeLogic4BinRange(cur, cur, is_signed));
      if (k + 1U < *span) {
        cur = cur.Add(one).Resize(width, is_signed);
      }
    }
  }

  std::vector<std::vector<ir::BinRangeIR>> per_bin_ranges;
  const std::vector<ir::BinRangeIR>& elems =
      (!too_large && !expanded.empty()) ? expanded : b.ranges;
  per_bin_ranges.reserve(elems.size());
  for (size_t i = 0; i < elems.size(); ++i) {
    const std::string elem_name = fmt::format("{}[{}]", b.name, i);
    fc4sc::bin<int64_t>(elem_name, ResolveRange(elems[i], dom_lo, dom_hi)).add_to_cvp(raw_cp);
    per_bin_ranges.push_back({elems[i]});
  }
  return per_bin_ranges;
}

/// Materializes `kFixedArray` (`bins b[N] = { ... }`) for wide / unsigned-64 / 4-state coverpoints,
/// returning per-element `logic_ranges` so each created bin matches only its own partition.
std::vector<std::vector<ir::BinRangeIR>> AddWideOr4StateFixedArrayBins(
    const ir::BinSpecIR& b, uint32_t width, bool is_signed, int64_t dom_lo, int64_t dom_hi,
    fc4sc::coverpoint<int64_t>& raw_cp) {
  constexpr uint64_t kMaxFixedElems = 16384U;
  const uint32_t n_bins = std::max<uint32_t>(1U, b.fixed_count);
  std::vector<std::vector<ir::BinRangeIR>> per_bin_ranges;

  // Fast exact path for a single contiguous known range (avoids enumerating huge 64+/128-bit
  // spans).
  if (b.ranges.size() == 1U && b.ranges[0].is_range) {
    const ir::BinRangeIR& r = b.ranges[0];
    Logic4 lo = r.is_open_low ? DomainMinLogic4(width, is_signed)
                              : ResolveBoundLogic4(r.low_logic, r.low, width, is_signed);
    Logic4 hi = r.is_open_high ? DomainMaxLogic4(width, is_signed)
                               : ResolveBoundLogic4(r.high_logic, r.high, width, is_signed);
    if (lo.IsKnown() && hi.IsKnown()) {
      if (CompareKnownLogic4(lo, hi, is_signed) > 0) {
        std::swap(lo, hi);
      }
      const auto parts = SplitLogic4RangeIntoBins(lo, hi, width, is_signed, n_bins);
      per_bin_ranges.reserve(parts.size());
      for (size_t i = 0; i < parts.size(); ++i) {
        const ir::BinRangeIR pr = MakeLogic4BinRange(parts[i].first, parts[i].second, is_signed);
        const std::string elem_name = fmt::format("{}[{}]", b.name, i);
        fc4sc::bin<int64_t>(elem_name, ResolveRange(pr, dom_lo, dom_hi)).add_to_cvp(raw_cp);
        per_bin_ranges.push_back({pr});
      }
      return per_bin_ranges;
    }
  }

  // General path: expand discrete known values up to 16384 (keeping unenumerable/4-state entries
  // intact) and partition evenly per IEEE 1800-2023 §19.5.1.
  std::vector<ir::BinRangeIR> elems;
  const Logic4 one = Logic4::FromU64(width, 1U, is_signed);
  for (const ir::BinRangeIR& r : b.ranges) {
    if (elems.size() >= kMaxFixedElems) {
      break;
    }
    if (!r.is_range || r.is_open_low || r.is_open_high) {
      elems.push_back(r);
      continue;
    }
    Logic4 lo = ResolveBoundLogic4(r.low_logic, r.low, width, is_signed);
    Logic4 hi = ResolveBoundLogic4(r.high_logic, r.high, width, is_signed);
    if (!lo.IsKnown() || !hi.IsKnown()) {
      elems.push_back(r);
      continue;
    }
    if (CompareKnownLogic4(lo, hi, is_signed) > 0) {
      std::swap(lo, hi);
    }
    const auto span = TryLogic4SpanU64(lo, hi, width, is_signed, kMaxFixedElems - elems.size());
    if (!span.has_value()) {
      elems.push_back(MakeLogic4BinRange(lo, hi, is_signed));
      continue;
    }
    Logic4 cur = lo;
    for (uint64_t k = 0; k < *span; ++k) {
      elems.push_back(MakeLogic4BinRange(cur, cur, is_signed));
      if (k + 1U < *span) {
        cur = cur.Add(one).Resize(width, is_signed);
      }
    }
  }

  const size_t actual_bins = std::min<size_t>(n_bins, elems.size());
  if (actual_bins == 0U) {
    return per_bin_ranges;
  }
  const size_t chunk = elems.size() / actual_bins;
  per_bin_ranges.reserve(actual_bins);
  for (size_t i = 0; i < actual_bins; ++i) {
    const size_t start = i * chunk;
    const size_t end = (i + 1U == actual_bins) ? elems.size() : (start + chunk);
    std::vector<ir::BinRangeIR> bin_ranges(elems.begin() + static_cast<std::ptrdiff_t>(start),
                                           elems.begin() + static_cast<std::ptrdiff_t>(end));
    const std::string elem_name = fmt::format("{}[{}]", b.name, i);
    fc4sc::bin<int64_t>(elem_name, ResolveRanges(bin_ranges, dom_lo, dom_hi)).add_to_cvp(raw_cp);
    per_bin_ranges.push_back(std::move(bin_ranges));
  }
  return per_bin_ranges;
}

/// Materializes automatic bins over the full `(width, is_signed)` `Logic4` domain when
/// `cp_meta.is_wide_or_4state` is true, attaching exact `logic_ranges` to `cp_meta`.
void AddWideOr4StateAutoBins(uint32_t width, bool is_signed, uint32_t max_bins,
                             const std::vector<Logic4Interval>& norm_excl, size_t auto_spec_idx,
                             int64_t dom_lo, int64_t dom_hi, fc4sc::coverpoint<int64_t>& raw_cp,
                             CpCustomMeta& cp_meta) {
  const Logic4 dmin = DomainMinLogic4(width, is_signed);
  const Logic4 dmax = DomainMaxLogic4(width, is_signed);
  const std::vector<Logic4Interval> parts =
      SplitLogic4RangeIntoBins(dmin, dmax, width, is_signed, max_bins);
  for (const Logic4Interval& p : parts) {
    const std::vector<Logic4Interval> kept =
        SubtractLogic4Intervals(p, norm_excl, width, is_signed);
    if (kept.empty()) {
      continue;
    }
    std::vector<ir::BinRangeIR> kept_ranges;
    kept_ranges.reserve(kept.size());
    for (const Logic4Interval& k : kept) {
      kept_ranges.push_back(MakeLogic4BinRange(k.first, k.second, is_signed));
    }
    const std::string bname = FormatWideAutoBinName(p.first, p.second, width, is_signed);
    fc4sc::bin<int64_t>(bname, ResolveRanges(kept_ranges, dom_lo, dom_hi)).add_to_cvp(raw_cp);
    cp_meta.regular_spec_idx.push_back(auto_spec_idx);
    cp_meta.regular_wildcards.push_back(WildcardBinMeta{
        .has_real_intervals = true,
        .is_wildcard = false,
        .patterns = {},
        .logic_ranges = std::move(kept_ranges),
    });
  }
}

}  // namespace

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
    // Route wide (>64b) and unsigned >=64b coverpoints through the `Logic4` path so
    // unsigned values >= 2^63 never wrap negative when cast to signed `int64_t`.
    if (cp_meta.width > 64U || (!cp_meta.is_signed && cp_meta.width >= 64U)) {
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
                           const std::vector<ir::BinRangeIR>& l_ranges, bool is_wc,
                           const std::vector<std::vector<ir::BinRangeIR>>* per_bin_ranges =
                               nullptr) {
      for (size_t k = before; k < after; ++k) {
        idx_vec.push_back(spec_idx);
        if (wc_vec != nullptr) {
          std::vector<ir::BinRangeIR> bin_logic_ranges;
          if (cp_meta.is_wide_or_4state) {
            const size_t rel = k - before;
            if (per_bin_ranges != nullptr && rel < per_bin_ranges->size()) {
              bin_logic_ranges = (*per_bin_ranges)[rel];
            } else {
              bin_logic_ranges = l_ranges;
            }
          }
          wc_vec->push_back(WildcardBinMeta{
              .has_real_intervals = has_real_ivs,
              .is_wildcard = is_wc,
              .patterns = wcs,
              .logic_ranges = std::move(bin_logic_ranges),
          });
        }
      }
    };

    // Pass 1: ignore & illegal value/transition bins first, collecting excluded intervals.
    std::vector<Interval64> excl_intervals;
    std::vector<Logic4Interval> excl_logic_intervals;
    auto collect_wide_excl = [&](const std::vector<ir::BinRangeIR>& ranges) {
      if (!cp_meta.is_wide_or_4state) {
        return;
      }
      for (const ir::BinRangeIR& r : ranges) {
        Logic4 lo = r.is_open_low
                        ? DomainMinLogic4(cp_meta.width, cp_meta.is_signed)
                        : ResolveBoundLogic4(r.low_logic, r.low, cp_meta.width, cp_meta.is_signed);
        Logic4 hi = r.is_open_high
                        ? DomainMaxLogic4(cp_meta.width, cp_meta.is_signed)
                        : (r.is_range ? ResolveBoundLogic4(r.high_logic, r.high, cp_meta.width,
                                                           cp_meta.is_signed)
                                      : lo);
        if (!lo.IsKnown() || !hi.IsKnown()) {
          continue;
        }
        if (CompareKnownLogic4(lo, hi, cp_meta.is_signed) > 0) {
          std::swap(lo, hi);
        }
        excl_logic_intervals.emplace_back(std::move(lo), std::move(hi));
      }
    };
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
        collect_wide_excl(b.ranges);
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
        collect_wide_excl(b.ranges);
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
        std::vector<std::vector<ir::BinRangeIR>> per_bin_logic_ranges;
        bool use_per_bin_ranges = false;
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
            if (cp_meta.is_wide_or_4state) {
              per_bin_logic_ranges = AddWideOr4StateArrayBins(b, cp_meta.width, cp_meta.is_signed,
                                                              dom_lo, dom_hi, *raw_cp);
              use_per_bin_ranges = true;
              break;
            }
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
            if (cp_meta.is_wide_or_4state) {
              per_bin_logic_ranges = AddWideOr4StateFixedArrayBins(
                  b, cp_meta.width, cp_meta.is_signed, dom_lo, dom_hi, *raw_cp);
              use_per_bin_ranges = true;
              break;
            }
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
                    !b.ranges.empty(), b.wildcard_patterns, b.ranges, b.is_wildcard,
                    use_per_bin_ranges ? &per_bin_logic_ranges : nullptr);
      }
    } else {
      // IEEE 1800-2023 §19.5.1 automatic bins over the coverpoint's exact bit-width domain.
      const uint32_t max_bins =
          cp.options.auto_bin_max.value_or(cg.options.auto_bin_max.value_or(64U));
      if (cp_meta.is_wide_or_4state) {
        const auto norm_wide_excl = NormalizeLogic4Intervals(std::move(excl_logic_intervals),
                                                             cp_meta.width, cp_meta.is_signed);
        AddWideOr4StateAutoBins(cp_meta.width, cp_meta.is_signed, max_bins, norm_wide_excl,
                                cp.bins.size(), dom_lo, dom_hi, *raw_cp, cp_meta);
      } else {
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
  constexpr uint64_t kMaxCrossBinProducts = 1'000'000u;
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

    if (cross_cps.size() < 2u || cross_cps.size() > 8u) {
      fmt::print(stderr,
                 "[W_COVERAGE] skipping cross '{}.{}': arity {} is outside supported range "
                 "[2, 8]\n",
                 cg.name, crs.name, cross_cps.size());
      continue;
    }

    uint64_t product = 1u;
    bool product_exceeds_limit = false;
    for (const auto* cp_ptr : cross_cps) {
      const uint64_t sz = (cp_ptr != nullptr) ? cp_ptr->size() : 0u;
      if (sz == 0u) {
        product = 0u;
        break;
      }
      if (product > kMaxCrossBinProducts / sz) {
        product_exceeds_limit = true;
        break;
      }
      product *= sz;
    }
    if (product_exceeds_limit) {
      fmt::print(stderr,
                 "[W_COVERAGE] skipping cross '{}.{}': Cartesian bin product exceeds limit "
                 "({})\n",
                 cg.name, crs.name, kMaxCrossBinProducts);
      continue;
    }

    CrossCustomMeta cx_meta;
    cx_meta.name = crs.name;
    cx_meta.has_iff = crs.has_iff;
    const std::vector<std::tuple<int64_t>> empty_queue;
    fc4sc::cross_bin_array restrictions("", empty_queue);
    try {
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

      AddCrossByArity(*state->factory, crs.name, cross_cps, restrictions,
                      !restrictions.bins.empty());
    } catch (const std::exception& ex) {
      fmt::print(stderr, "[W_COVERAGE] skipping cross '{}.{}': {}\n", cg.name, crs.name, ex.what());
      continue;
    }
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
