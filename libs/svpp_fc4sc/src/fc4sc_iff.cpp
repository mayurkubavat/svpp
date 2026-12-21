// =============================================================================
// svpp_fc4sc/src/fc4sc_iff.cpp — Custom Per-Bin `iff`, Wildcard & Wide Sampling
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Handles covergroup sampling whenever native FC4SC `coverpoint<int64_t>::sample()`
// is insufficient:
//   - Per-bin `iff` guards on coverpoint bins and user cross bins, or
//     cross-level `iff` guards (IEEE 1800-2023 §19.5 / §19.6).
//   - Sparse `wildcard bins` bitmask predicates `(sample & mask) == (value & mask)`
//     (evaluated BEFORE `logic_ranges` so mixed wildcard + wide/4-state bins
//     honor both bitmask patterns and exact ranges).
//   - Wide (`width > 64`), unsigned 64-bit (`width >= 64` unsigned, preventing
//     values >= 2^63 from wrapping negative in `int64_t`), and explicit 4-state
//     X/Z (`===`) bins via `Logic4` comparisons.
//   - Transition bins (`=>`, `[*m:n]`, `[->m:n]`, `[=m:n]`) with per-bin `iff`.
// =============================================================================

/// @file fc4sc_iff.cpp
/// @brief Custom sampling path for per-bin/cross `iff` guards, sparse wildcard
///        bitmasks, transition bins, and arbitrary-width / 4-state coverpoints.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "fc4sc_internal.hpp"

namespace svpp::fc4sc_adapter::detail {

namespace {

bool BinIffPasses(size_t spec_idx, const std::vector<uint8_t>& bin_iffs) noexcept {
  if (bin_iffs.empty() || spec_idx >= bin_iffs.size()) {
    return true;
  }
  return bin_iffs[spec_idx] != 0u;
}

bool ExactCaseEqLogic4(const Logic4& a, const Logic4& b, uint32_t width, bool is_signed) noexcept {
  const Logic4 sa = a.Resize(width, is_signed);
  const Logic4 sb = b.Resize(width, is_signed);
  for (uint32_t bit = 0u; bit < width; ++bit) {
    if (sa.Bit(bit) != sb.Bit(bit)) {
      return false;
    }
  }
  return true;
}

/// Evaluates whether a sample hits `bd`, checking sparse wildcard bitmasks
/// BEFORE `logic_ranges` so mixed wildcard + wide/unsigned-64/4-state bins work
/// without `logic_ranges` short-circuiting the bitmask check.
bool MatchAndHitBin(fc4sc::bin_base_data_model* bd, int64_t val, const WildcardBinMeta& wc_meta,
                    const CpCustomMeta& cp_meta, const Logic4* raw_val, bool has_xz) {
  if (bd == nullptr || bd->is_transition_bin()) {
    return false;
  }
  if (has_xz && wc_meta.is_wildcard) {
    return false;
  }
  if (!has_xz && !wc_meta.patterns.empty()) {
    const uint64_t uv = (raw_val != nullptr) ? raw_val->ToU64().value_or(static_cast<uint64_t>(val))
                                             : static_cast<uint64_t>(val);
    for (const ir::WildcardPatternIR& wp : wc_meta.patterns) {
      if ((uv & wp.mask) == (wp.value & wp.mask)) {
        auto& hits = bd->get_interval_hits();
        if (!hits.empty()) {
          hits[0]++;
        }
        return true;
      }
    }
    if (!wc_meta.has_real_intervals) {
      return false;
    }
  }
  if (cp_meta.is_wide_or_4state && raw_val != nullptr && !wc_meta.logic_ranges.empty()) {
    const Logic4 sample = raw_val->Resize(cp_meta.width, cp_meta.is_signed);
    for (size_t j = 0; j < wc_meta.logic_ranges.size(); ++j) {
      const ir::BinRangeIR& r = wc_meta.logic_ranges[j];
      const Logic4 lo = ResolveBoundLogic4(r.low_logic, r.low, cp_meta.width, cp_meta.is_signed);
      const Logic4 hi =
          r.is_range ? ResolveBoundLogic4(r.high_logic, r.high, cp_meta.width, cp_meta.is_signed)
                     : lo;
      bool matched = false;
      if (!r.is_range) {
        if (has_xz || !lo.IsKnown()) {
          // IEEE 1800-2023 §19.5.7: explicit non-wildcard singleton 4-state bins use exact `===`.
          matched = !wc_meta.is_wildcard && !lo.IsKnown() &&
                    ExactCaseEqLogic4(sample, lo, cp_meta.width, cp_meta.is_signed);
        } else {
          matched = CompareKnownLogic4(sample, lo, cp_meta.is_signed) == 0;
        }
      } else {
        // IEEE 1800-2023 §19.5.7: ranges `[lo:hi]` exclude samples or bounds containing X/Z.
        if (!has_xz && (r.is_open_low || lo.IsKnown()) && (r.is_open_high || hi.IsKnown())) {
          Logic4 rlo = lo;
          Logic4 rhi = hi;
          if (!r.is_open_low && !r.is_open_high &&
              CompareKnownLogic4(rlo, rhi, cp_meta.is_signed) > 0) {
            std::swap(rlo, rhi);
          }
          const bool lo_ok =
              r.is_open_low || CompareKnownLogic4(sample, rlo, cp_meta.is_signed) >= 0;
          const bool hi_ok =
              r.is_open_high || CompareKnownLogic4(sample, rhi, cp_meta.is_signed) <= 0;
          matched = lo_ok && hi_ok;
        }
      }
      if (matched) {
        auto& hits = bd->get_interval_hits();
        if (!hits.empty()) {
          hits[std::min(j, hits.size() - 1u)]++;
        }
        return true;
      }
    }
    return false;
  }
  if (has_xz) {
    return false;
  }
  auto* typed = dynamic_cast<fc4sc::bin_data_model<int64_t>*>(bd);
  if (typed == nullptr) {
    return false;
  }
  for (size_t j = 0; j < typed->intervals.size(); ++j) {
    if (val >= typed->intervals[j].first && val <= typed->intervals[j].second) {
      if (j < typed->interval_hits.size()) {
        typed->interval_hits[j]++;
      }
      return true;
    }
  }
  return false;
}

/// Steps all transition bins (ignore, illegal, regular, default sequence) on `cp`
/// while enforcing per-bin `iff` guards.
void SampleCoverpointTransitionsCustom(
    fc4sc::coverpoint<int64_t>& cp, fc4sc::coverpoint_base_data_model& cpd,
    const CpCustomMeta& meta, int64_t val, bool val_ignored, const std::vector<uint8_t>& bin_iffs,
    const std::string& type_name, const std::string& inst_name, SourceLoc loc, uint64_t sim_time,
    std::vector<sim::IllegalBinHit>& hits, std::vector<sim::IllegalBinHit>& recorded_illegal_hits) {
  size_t max_depth = 0u;
  bool any_trans = false;
  bool has_def_seq = false;
  auto scan_depth = [&](const std::vector<fc4sc::bin_base_data_model*>& vec) {
    for (const auto* bd : vec) {
      if (const auto* td = dynamic_cast<const fc4sc::transition_bin_data_model<int64_t>*>(bd)) {
        any_trans = true;
        for (const auto& s : td->sequences) {
          max_depth = std::max(max_depth, s.size());
        }
        if (!td->patterns.empty()) {
          max_depth = std::max<size_t>(max_depth, 1u);
        }
      }
    }
  };
  scan_depth(cpd.ignore_bins_data);
  scan_depth(cpd.illegal_bins_data);
  scan_depth(cpd.bins_data);
  for (const auto* bd : cpd.default_bins_data) {
    if (const auto* def = dynamic_cast<const fc4sc::default_bin_data_model<int64_t>*>(bd);
        def != nullptr && def->sequence) {
      has_def_seq = true;
    }
  }
  if (!any_trans && !has_def_seq) {
    return;
  }
  max_depth = std::max<size_t>(max_depth, 1u);

  auto ts = cp.snapshot_trans_state();
  ts.history.push_back(val);
  while (ts.history.size() > max_depth) {
    ts.history.pop_front();
  }
  ts.clean = val_ignored ? 0u : std::min(ts.clean + 1u, max_depth);
  ts.samples++;

  std::vector<const fc4sc::trans_pattern<int64_t>*> ignored_patterns;
  for (size_t i = 0; i < cpd.ignore_bins_data.size(); ++i) {
    const size_t sidx = (i < meta.ignore_spec_idx.size()) ? meta.ignore_spec_idx[i] : i;
    if (!BinIffPasses(sidx, bin_iffs)) {
      continue;
    }
    if (auto* td =
            dynamic_cast<fc4sc::transition_bin_data_model<int64_t>*>(cpd.ignore_bins_data[i])) {
      for (const auto& pat : td->patterns) {
        ignored_patterns.push_back(&pat);
      }
    }
  }

  const std::vector<const fc4sc::trans_pattern<int64_t>*> no_patterns;
  auto step_vec = [&](const std::vector<fc4sc::bin_base_data_model*>& vec,
                      const std::vector<size_t>& spec_idxs,
                      const std::vector<const fc4sc::trans_pattern<int64_t>*>& excl) {
    for (size_t i = 0; i < vec.size(); ++i) {
      auto* td = dynamic_cast<fc4sc::transition_bin_data_model<int64_t>*>(vec[i]);
      if (td == nullptr || td->patterns.empty()) {
        continue;
      }
      const size_t sidx = (i < spec_idxs.size()) ? spec_idxs[i] : i;
      if (val_ignored) {
        td->reset_patterns();
      } else if (BinIffPasses(sidx, bin_iffs)) {
        td->step_patterns(val, ts.samples, excl, max_depth);
      }
    }
  };
  step_vec(cpd.ignore_bins_data, meta.ignore_spec_idx, no_patterns);
  step_vec(cpd.illegal_bins_data, meta.illegal_spec_idx, ignored_patterns);
  step_vec(cpd.bins_data, meta.regular_spec_idx, ignored_patterns);

  if (val_ignored) {
    cp.restore_trans_state(ts);
    return;
  }

  std::vector<size_t> ignored_lengths;
  bool ignored_hit = false;
  for (size_t i = 0; i < cpd.ignore_bins_data.size(); ++i) {
    const size_t sidx = (i < meta.ignore_spec_idx.size()) ? meta.ignore_spec_idx[i] : i;
    if (!BinIffPasses(sidx, bin_iffs)) {
      continue;
    }
    if (auto* td =
            dynamic_cast<fc4sc::transition_bin_data_model<int64_t>*>(cpd.ignore_bins_data[i])) {
      if (td->sample(ts.history, ts.clean, nullptr, &ignored_lengths) >= 0) {
        ignored_hit = true;
      }
    }
  }

  const auto ill_bases = cp.get_illegal_bins_base();
  for (size_t i = 0; i < cpd.illegal_bins_data.size(); ++i) {
    const size_t sidx = (i < meta.illegal_spec_idx.size()) ? meta.illegal_spec_idx[i] : i;
    if (!BinIffPasses(sidx, bin_iffs)) {
      continue;
    }
    if (auto* td =
            dynamic_cast<fc4sc::transition_bin_data_model<int64_t>*>(cpd.illegal_bins_data[i])) {
      if (td->sample(ts.history, ts.clean, &ignored_lengths) >= 0) {
        sim::IllegalBinHit hit;
        hit.time = sim_time;
        hit.covergroup = type_name;
        hit.instance = inst_name;
        hit.coverpoint = cp.name();
        hit.bin_name = (i < ill_bases.size() && ill_bases[i] != nullptr) ? ill_bases[i]->name()
                                                                         : std::string("illegal");
        hit.value = val;
        hit.loc = loc;
        hits.push_back(hit);
        recorded_illegal_hits.push_back(std::move(hit));
        cp.restore_trans_state(ts);
        return;
      }
    }
  }

  bool trans_hit = ignored_hit;
  for (size_t i = 0; i < cpd.bins_data.size(); ++i) {
    const size_t sidx = (i < meta.regular_spec_idx.size()) ? meta.regular_spec_idx[i] : i;
    if (!BinIffPasses(sidx, bin_iffs)) {
      continue;
    }
    if (auto* td = dynamic_cast<fc4sc::transition_bin_data_model<int64_t>*>(cpd.bins_data[i])) {
      if (td->sample(ts.history, ts.clean, &ignored_lengths) >= 0) {
        cp.last_bin_index_hit = i;
        cp.last_sample_success = true;
        cp.last_bins_hit.push_back(i);
        trans_hit = true;
      }
    }
  }

  if (!trans_hit && has_def_seq) {
    for (size_t i = 0; i < cpd.default_bins_data.size(); ++i) {
      const size_t sidx = (i < meta.default_spec_idx.size()) ? meta.default_spec_idx[i] : i;
      if (!BinIffPasses(sidx, bin_iffs)) {
        continue;
      }
      if (auto* def =
              dynamic_cast<fc4sc::default_bin_data_model<int64_t>*>(cpd.default_bins_data[i]);
          def != nullptr && def->sequence && !def->interval_hits.empty()) {
        def->interval_hits[0]++;
      }
    }
  }

  cp.restore_trans_state(ts);
}

/// Samples a single coverpoint in IEEE 1800-2023 §19.5 priority order:
/// ignore -> illegal -> transition -> regular -> default.
void SampleCoverpointCustom(fc4sc::coverpoint<int64_t>& cp, const CpCustomMeta& meta, int64_t val,
                            const Logic4* raw_val, bool has_xz, bool cp_iff_pass,
                            const std::vector<uint8_t>& bin_iffs, const std::string& type_name,
                            const std::string& inst_name, SourceLoc loc, uint64_t sim_time,
                            std::vector<sim::IllegalBinHit>& hits,
                            std::vector<sim::IllegalBinHit>& recorded_illegal_hits) {
  cp.last_sample_success = false;
  cp.last_bin_index_hit = 0;
  cp.last_bins_hit.clear();
  if (!cp_iff_pass) {
    return;
  }

  auto* cpd = dynamic_cast<fc4sc::coverpoint_base_data_model*>(cp.get_data());
  if (cpd == nullptr) {
    return;
  }

  // 1. Ignore bins (only those whose per-bin `iff` evaluates true).
  const WildcardBinMeta default_wc{};
  for (size_t i = 0; i < cpd->ignore_bins_data.size(); ++i) {
    const size_t sidx = (i < meta.ignore_spec_idx.size()) ? meta.ignore_spec_idx[i] : i;
    if (!BinIffPasses(sidx, bin_iffs)) {
      continue;
    }
    const auto& wc = (i < meta.ignore_wildcards.size()) ? meta.ignore_wildcards[i] : default_wc;
    if (MatchAndHitBin(cpd->ignore_bins_data[i], val, wc, meta, raw_val, has_xz)) {
      if (!has_xz) {
        SampleCoverpointTransitionsCustom(cp, *cpd, meta, val, /*val_ignored=*/true, bin_iffs,
                                          type_name, inst_name, loc, sim_time, hits,
                                          recorded_illegal_hits);
      }
      cpd->misses++;
      return;
    }
  }

  // 2. Illegal bins (only those whose per-bin `iff` evaluates true).
  const auto ill_bases = cp.get_illegal_bins_base();
  for (size_t i = 0; i < cpd->illegal_bins_data.size(); ++i) {
    const size_t sidx = (i < meta.illegal_spec_idx.size()) ? meta.illegal_spec_idx[i] : i;
    if (!BinIffPasses(sidx, bin_iffs)) {
      continue;
    }
    const auto& wc = (i < meta.illegal_wildcards.size()) ? meta.illegal_wildcards[i] : default_wc;
    if (MatchAndHitBin(cpd->illegal_bins_data[i], val, wc, meta, raw_val, has_xz)) {
      if (!has_xz) {
        SampleCoverpointTransitionsCustom(cp, *cpd, meta, val, /*val_ignored=*/true, bin_iffs,
                                          type_name, inst_name, loc, sim_time, hits,
                                          recorded_illegal_hits);
      }
      sim::IllegalBinHit hit;
      hit.time = sim_time;
      hit.covergroup = type_name;
      hit.instance = inst_name;
      hit.coverpoint = cp.name();
      hit.bin_name = (i < ill_bases.size() && ill_bases[i] != nullptr) ? ill_bases[i]->name()
                                                                       : std::string("illegal");
      hit.value = val;
      hit.loc = loc;
      hits.push_back(hit);
      recorded_illegal_hits.push_back(std::move(hit));
      return;
    }
  }

  // 2b. Transition bins (ignore, illegal, regular, default sequence) with per-bin `iff`.
  if (!has_xz) {
    const size_t illegal_before = hits.size();
    SampleCoverpointTransitionsCustom(cp, *cpd, meta, val, /*val_ignored=*/false, bin_iffs,
                                      type_name, inst_name, loc, sim_time, hits,
                                      recorded_illegal_hits);
    if (hits.size() > illegal_before) {
      return;
    }
  }

  // 3. Regular bins (only those whose per-bin `iff` evaluates true).
  for (size_t i = 0; i < cpd->bins_data.size(); ++i) {
    const size_t sidx = (i < meta.regular_spec_idx.size()) ? meta.regular_spec_idx[i] : i;
    if (!BinIffPasses(sidx, bin_iffs)) {
      continue;
    }
    const auto& wc = (i < meta.regular_wildcards.size()) ? meta.regular_wildcards[i] : default_wc;
    if (MatchAndHitBin(cpd->bins_data[i], val, wc, meta, raw_val, has_xz)) {
      cp.last_bin_index_hit = i;
      cp.last_sample_success = true;
      cp.last_bins_hit.push_back(i);
    }
  }

  // 4. Default bins when no regular bin matched.
  if (!cp.last_sample_success) {
    if (!has_xz) {
      for (size_t i = 0; i < cpd->default_bins_data.size(); ++i) {
        const size_t sidx = (i < meta.default_spec_idx.size()) ? meta.default_spec_idx[i] : i;
        if (!BinIffPasses(sidx, bin_iffs)) {
          continue;
        }
        if (auto* def =
                dynamic_cast<fc4sc::default_bin_data_model<int64_t>*>(cpd->default_bins_data[i])) {
          if (!def->sequence) {
            if (meta.is_wide_or_4state) {
              if (!def->interval_hits.empty()) {
                def->interval_hits[0]++;
              }
              if (def->array) {
                def->value_hits[val]++;
              }
            } else {
              for (size_t j = 0; j < def->intervals.size(); ++j) {
                if (val >= def->intervals[j].first && val <= def->intervals[j].second) {
                  if (j < def->interval_hits.size()) {
                    def->interval_hits[j]++;
                  }
                  if (def->array) {
                    def->value_hits[val]++;
                  }
                  break;
                }
              }
            }
          }
        }
      }
    }
    cpd->misses++;
  }
}

}  // namespace

void SvppFc4scCollector::SampleCovergroupCustom(
    InstState& inst, uint64_t sim_time, std::span<const sim::SamplePointValue> values,
    std::vector<sim::IllegalBinHit>& hits, std::vector<sim::IllegalBinHit>& recorded_illegal_hits) {
  if (!inst.cg->is_enabled() || !inst.cg->is_collecting() || !inst.cg->eval_iff()) {
    return;
  }
  for (auto* cvp_base : inst.cg->cvps) {
    if (auto* d = cvp_base->get_data()) {
      d->sync_options_from_parent();
    }
  }

  // Index incoming coverpoint and cross sample records.
  std::unordered_map<std::string, const sim::SamplePointValue*> cp_sv_map;
  std::unordered_map<std::string, const sim::SamplePointValue*> cx_sv_map;
  for (const sim::SamplePointValue& sv : values) {
    if (sv.is_cross) {
      cx_sv_map[sv.coverpoint_name] = &sv;
    } else {
      cp_sv_map[sv.coverpoint_name] = &sv;
    }
  }

  const TypeState* ts = inst.type_state;
  for (auto* cvp_base : inst.cg->cvps) {
    if (auto* cp = dynamic_cast<fc4sc::coverpoint<int64_t>*>(cvp_base)) {
      // Guard against missing coverpoint index: never silently fall back to index 0.
      const auto idx_it = inst.cp_index.find(cp->name());
      const bool has_custom =
          (idx_it != inst.cp_index.end() && ts != nullptr &&
           idx_it->second < ts->cp_custom.size() && ts->cp_custom[idx_it->second].NeedsCustom());
      if (has_custom) {
        const size_t cp_idx = idx_it->second;
        const CpCustomMeta& cp_meta = ts->cp_custom[cp_idx];
        const std::vector<uint8_t> empty_iffs;
        const auto sv_it = cp_sv_map.find(cp->name());
        const sim::SamplePointValue* sv_ptr = (sv_it != cp_sv_map.end()) ? sv_it->second : nullptr;
        const auto& bin_iffs = (sv_ptr != nullptr) ? sv_ptr->bin_iff_pass : empty_iffs;
        std::optional<Logic4> synthesized_raw;
        const Logic4* raw_val = nullptr;
        if (sv_ptr != nullptr) {
          if (sv_ptr->raw_val.has_value()) {
            raw_val = &*sv_ptr->raw_val;
          } else if (!sv_ptr->has_xz && cp_meta.is_wide_or_4state) {
            synthesized_raw = cp_meta.is_signed
                                  ? Logic4::FromI64(cp_meta.width, sv_ptr->signed_val, true)
                                  : Logic4::FromU64(cp_meta.width, sv_ptr->unsigned_val, false);
            raw_val = &*synthesized_raw;
          }
        }
        const bool has_xz = (sv_ptr != nullptr) && sv_ptr->has_xz;
        const int64_t val = (cp_idx < inst.staged_vals.size()) ? inst.staged_vals[cp_idx] : 0;
        const bool iff_ok = (cp_idx < inst.staged_iffs.size()) ? inst.staged_iffs[cp_idx] : false;
        SampleCoverpointCustom(*cp, cp_meta, val, raw_val, has_xz, iff_ok, bin_iffs, inst.type_name,
                               inst.inst_name, inst.loc, sim_time, hits, recorded_illegal_hits);
      } else {
        try {
          cp->sample();
        } catch (fc4sc::illegal_bin_sample_exception& e) {
          e.update_cvg_info(inst.inst_name);
          cp->last_sample_success = false;
          cp->last_bins_hit.clear();
          RecordIllegalException(e, inst.type_name, inst.inst_name, inst.loc, sim_time,
                                 inst.cp_index, inst.staged_vals, hits, recorded_illegal_hits);
        }
      }
    } else if (auto* crs = dynamic_cast<fc4sc::cross_base*>(cvp_base)) {
      const auto sv_it = cx_sv_map.find(crs->name());
      if (sv_it != cx_sv_map.end() && sv_it->second != nullptr && !sv_it->second->iff_pass) {
        // Cross-level `iff (expr)` evaluated false: skip sampling this cross.
        continue;
      }
      if (ts != nullptr) {
        if (const auto cmit = ts->cross_custom.find(crs->name());
            cmit != ts->cross_custom.end() && cmit->second.any_bin_iff) {
          if (auto* crsd = dynamic_cast<fc4sc::cross_data_model*>(crs->get_data())) {
            const std::vector<uint8_t> empty_iffs;
            const auto& biffs = (sv_it != cx_sv_map.end() && sv_it->second != nullptr)
                                    ? sv_it->second->bin_iff_pass
                                    : empty_iffs;
            for (size_t ui = 0; ui < crsd->user_bins.size(); ++ui) {
              if (ui < cmit->second.user_bin_spec_idx.size()) {
                const bool ok = BinIffPasses(cmit->second.user_bin_spec_idx[ui], biffs);
                crsd->user_bins[ui].iff_cond = [ok]() -> bool { return ok; };
              }
            }
          }
        }
      }
      try {
        crs->sample();
      } catch (fc4sc::illegal_bin_sample_exception& e) {
        e.update_cvg_info(inst.inst_name);
        RecordIllegalException(e, inst.type_name, inst.inst_name, inst.loc, sim_time, inst.cp_index,
                               inst.staged_vals, hits, recorded_illegal_hits);
      }
    }
  }
}

}  // namespace svpp::fc4sc_adapter::detail
