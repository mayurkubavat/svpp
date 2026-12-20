#include <algorithm>
#include <cstdint>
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

int CompareKnownLogic4(const Logic4& a, const Logic4& b, bool is_signed) noexcept {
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

Logic4 ResolveBoundLogic4(const std::optional<Logic4>& exact, int64_t fallback, uint32_t width,
                          bool is_signed) noexcept {
  if (exact.has_value()) {
    return exact->Resize(width, is_signed);
  }
  if (is_signed) {
    return Logic4::FromI64(width, fallback, true);
  }
  return Logic4::FromU64(width, static_cast<uint64_t>(fallback), false);
}

bool MatchAndHitBin(fc4sc::bin_base_data_model* bd, int64_t val, const WildcardBinMeta& wc_meta,
                    const CpCustomMeta& cp_meta, const Logic4* raw_val, bool has_xz) {
  if (bd == nullptr || bd->is_transition_bin()) {
    return false;
  }
  if (cp_meta.is_wide_or_4state && raw_val != nullptr && !wc_meta.logic_ranges.empty()) {
    if (has_xz && wc_meta.is_wildcard) {
      return false;
    }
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
  if (!wc_meta.patterns.empty()) {
    const auto uv = static_cast<uint64_t>(val);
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

void RecordIllegalException(const fc4sc::illegal_bin_sample_exception& e,
                            const std::string& type_name, const std::string& inst_name,
                            SourceLoc loc, uint64_t sim_time,
                            const std::unordered_map<std::string, size_t>& cp_index,
                            const std::deque<int64_t>& staged_vals,
                            std::vector<sim::IllegalBinHit>& hits,
                            std::vector<sim::IllegalBinHit>& recorded_illegal_hits) {
  sim::IllegalBinHit hit;
  hit.time = sim_time;
  hit.covergroup = type_name;
  hit.instance = inst_name;
  hit.coverpoint = e.get_cvp_name();
  hit.bin_name = e.get_bin_name().empty() ? "illegal" : e.get_bin_name();
  hit.loc = loc;
  const auto idx_it = cp_index.find(hit.coverpoint);
  if (idx_it != cp_index.end() && idx_it->second < staged_vals.size()) {
    hit.value = staged_vals[idx_it->second];
  }
  ParseIllegalExceptionMessage(e.what(), hit.bin_name, hit.value);
  hits.push_back(hit);
  recorded_illegal_hits.push_back(std::move(hit));
}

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
      const auto idx_it = inst.cp_index.find(cp->name());
      const size_t cp_idx = (idx_it != inst.cp_index.end()) ? idx_it->second : 0u;
      const bool has_custom =
          (ts != nullptr && cp_idx < ts->cp_custom.size() && ts->cp_custom[cp_idx].NeedsCustom());
      if (has_custom) {
        const std::vector<uint8_t> empty_iffs;
        const auto sv_it = cp_sv_map.find(cp->name());
        const sim::SamplePointValue* sv_ptr = (sv_it != cp_sv_map.end()) ? sv_it->second : nullptr;
        const auto& bin_iffs = (sv_ptr != nullptr) ? sv_ptr->bin_iff_pass : empty_iffs;
        const Logic4* raw_val =
            (sv_ptr != nullptr && sv_ptr->raw_val.has_value()) ? &*sv_ptr->raw_val : nullptr;
        const bool has_xz = (sv_ptr != nullptr) && sv_ptr->has_xz;
        const int64_t val = (cp_idx < inst.staged_vals.size()) ? inst.staged_vals[cp_idx] : 0;
        const bool iff_ok = (cp_idx < inst.staged_iffs.size()) ? inst.staged_iffs[cp_idx] : false;
        SampleCoverpointCustom(*cp, ts->cp_custom[cp_idx], val, raw_val, has_xz, iff_ok, bin_iffs,
                               inst.type_name, inst.inst_name, inst.loc, sim_time, hits,
                               recorded_illegal_hits);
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
