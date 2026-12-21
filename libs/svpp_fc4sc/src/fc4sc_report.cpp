// =============================================================================
// svpp_fc4sc/src/fc4sc_report.cpp — Structured Report Extraction & Rendering
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Extracts live coverage state from FC4SC data models into the backend-neutral
// `sim::CoverageReport` structure (`SvppFc4scCollector::BuildReport`) and
// renders reports to human-readable text (`FormatCoverageReportText`) and
// deterministic RFC 8259 JSON (`FormatCoverageReportJson`).
//
// Invariants:
//   - JSON string escaping reuses Layer-0 `svpp::base::EscapeJson` from
//     `"svpp/base/text_util.hpp"` (zero duplicate escaping helpers).
//   - All FC4SC pointer accesses in `BuildReport` (bin wrappers, data models,
//     cross coverpoints, and Cartesian product bin indices) are null- and
//     bounds-checked before dereferencing.
// =============================================================================

/// @file fc4sc_report.cpp
/// @brief `SvppFc4scCollector::BuildReport`, `FormatCoverageReportText`, and
///        `FormatCoverageReportJson`.

#include <algorithm>
#include <charconv>
#include <iomanip>
#include <sstream>

#include "fc4sc_internal.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::fc4sc_adapter {

namespace detail {

[[nodiscard]] sim::CoverageReport SvppFc4scCollector::BuildReport() const noexcept {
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
      for (auto* cvp_base : inst.cg->cvps) {
        if (auto* d = cvp_base->get_data()) {
          d->sync_options_from_parent();
        }
      }
      sim::CovergroupSummary cgs;
      cgs.type_name = inst.type_name;
      cgs.inst_name = inst.inst_name;
      cgs.inst_coverage_pct = inst.cg->get_inst_coverage();
      cgs.type_coverage_pct = GetTypeCoverage(inst.type_name);
      cgs.weight = inst.cg->option().weight;
      cgs.goal = inst.cg->option().goal;
      cgs.per_instance = inst.cg->option().per_instance;
      cgs.merge_instances = inst.cg->type_option().merge_instances;
      cgs.at_least = inst.cg->option().at_least;
      cgs.auto_bin_max = inst.cg->option().auto_bin_max;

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

          const auto* cpd_raw =
              dynamic_cast<const fc4sc::coverpoint_base_data_model*>(cp->get_data());
          const auto reg_bases = cp->get_bins_base();
          for (size_t bi = 0; bi < reg_bases.size(); ++bi) {
            const auto* bb = reg_bases[bi];
            if (bb == nullptr) {
              continue;
            }
            sim::CoverageBinSummary bs;
            bs.name = bb->name();
            bs.hits = bb->get_hitcount();
            bs.at_least = at_least;
            const auto* bdm = (cpd_raw != nullptr && bi < cpd_raw->bins_data.size())
                                  ? cpd_raw->bins_data[bi]
                                  : nullptr;
            if (bdm != nullptr && bdm->is_transition_bin()) {
              bs.is_transition = true;
              for (const auto& seq : bdm->get_sequences_decimal()) {
                std::string s;
                for (size_t si = 0; si < seq.size(); ++si) {
                  if (si > 0u) {
                    s += " => ";
                  }
                  s += seq[si];
                }
                bs.sequences.push_back(std::move(s));
              }
            } else if (const auto* typed_b = dynamic_cast<const fc4sc::bin<int64_t>*>(bb)) {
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
          const auto ill_bases = cp->get_illegal_bins_base();
          for (size_t bi = 0; bi < ill_bases.size(); ++bi) {
            const auto* bb = ill_bases[bi];
            if (bb == nullptr) {
              continue;
            }
            sim::CoverageBinSummary bs;
            bs.name = bb->name();
            bs.hits = bb->get_hitcount();
            bs.at_least = at_least;
            bs.is_illegal = true;
            if (cpd_raw != nullptr && bi < cpd_raw->illegal_bins_data.size() &&
                cpd_raw->illegal_bins_data[bi] != nullptr &&
                cpd_raw->illegal_bins_data[bi]->is_transition_bin()) {
              bs.is_transition = true;
            }
            cps.bins.push_back(std::move(bs));
          }
          const auto ign_bases = cp->get_ignore_bins_base();
          for (size_t bi = 0; bi < ign_bases.size(); ++bi) {
            const auto* bb = ign_bases[bi];
            if (bb == nullptr) {
              continue;
            }
            sim::CoverageBinSummary bs;
            bs.name = bb->name();
            bs.hits = bb->get_hitcount();
            bs.at_least = at_least;
            bs.is_ignore = true;
            if (cpd_raw != nullptr && bi < cpd_raw->ignore_bins_data.size() &&
                cpd_raw->ignore_bins_data[bi] != nullptr &&
                cpd_raw->ignore_bins_data[bi]->is_transition_bin()) {
              bs.is_transition = true;
            }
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
          if (const auto* crsd = dynamic_cast<const fc4sc::cross_base_data_model*>(crs->get_data());
              crsd != nullptr) {
            const uint32_t x_at_least = crsd->option.at_least;
            for (const auto& ub : crsd->user_bins) {
              sim::CoverageBinSummary xbs;
              xbs.name = ub.name;
              xbs.hits = ub.hits;
              xbs.at_least = x_at_least;
              xbs.is_ignore = (ub.bin_type == fc4sc::bin_t::ignore_ ||
                               ub.bin_type == fc4sc::bin_t::default_bin_);
              xbs.is_illegal = (ub.bin_type == fc4sc::bin_t::illegal_);
              cs.bins.push_back(std::move(xbs));
            }
            // Enumerate legal automatically generated Cartesian cross bins (up to 16,384).
            if (!crsd->has_default_bin() && !crsd->cross_cvps.empty()) {
              std::vector<size_t> dims;
              uint64_t cart_size = 1u;
              bool can_enum = true;
              for (const auto* cpd_base : crsd->cross_cvps) {
                const auto* cpd_m =
                    dynamic_cast<const fc4sc::coverpoint_base_data_model*>(cpd_base);
                if (cpd_m == nullptr || cpd_m->bins_data.empty()) {
                  can_enum = false;
                  break;
                }
                const size_t sz = cpd_m->bins_data.size();
                if (cart_size > 16384u / std::max<size_t>(1u, sz)) {
                  can_enum = false;
                  break;
                }
                cart_size *= sz;
                dims.push_back(sz);
              }
              if (can_enum) {
                const auto& hit_map = crsd->get_cross_bins();
                std::vector<size_t> prod(dims.size(), 0u);
                for (uint64_t p = 0; p < cart_size; ++p) {
                  if (crsd->is_auto_bin(prod)) {
                    std::string bname;
                    for (size_t d = 0; d < prod.size(); ++d) {
                      if (d > 0u) {
                        bname.push_back(',');
                      }
                      const auto* cpd_m =
                          (d < crsd->cross_cvps.size())
                              ? dynamic_cast<const fc4sc::coverpoint_base_data_model*>(
                                    crsd->cross_cvps[d])
                              : nullptr;
                      if (cpd_m != nullptr && prod[d] < cpd_m->bins_data.size() &&
                          cpd_m->bins_data[prod[d]] != nullptr) {
                        bname += cpd_m->bins_data[prod[d]]->get_name();
                      } else {
                        bname += std::to_string(prod[d]);
                      }
                    }
                    uint64_t h = 0u;
                    if (const auto hit_it = hit_map.find(prod); hit_it != hit_map.end()) {
                      h = hit_it->second;
                    }
                    sim::CoverageBinSummary xbs;
                    xbs.name = std::move(bname);
                    xbs.hits = h;
                    xbs.at_least = x_at_least;
                    cs.bins.push_back(std::move(xbs));
                  }
                  for (size_t d = dims.size(); d-- > 0u;) {
                    if (++prod[d] < dims[d]) {
                      break;
                    }
                    prod[d] = 0u;
                  }
                }
              }
            }
          }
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

}  // namespace detail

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
    oss << R"({"type_name":")" << base::EscapeJson(cg.type_name) << R"(","inst_name":")"
        << base::EscapeJson(cg.inst_name) << R"(","inst_coverage_pct":)" << cg.inst_coverage_pct
        << R"(,"type_coverage_pct":)" << cg.type_coverage_pct << R"(,"weight":)" << cg.weight
        << R"(,"goal":)" << cg.goal << R"(,"coverpoints":[)";
    for (size_t j = 0; j < cg.coverpoints.size(); ++j) {
      if (j > 0U) {
        oss << ',';
      }
      const sim::CoverpointSummary& cp = cg.coverpoints[j];
      oss << R"({"name":")" << base::EscapeJson(cp.name) << R"(","coverage_pct":)"
          << cp.coverage_pct << R"(,"weight":)" << cp.weight << R"(,"covered_bins":)"
          << cp.covered_bins << R"(,"total_bins":)" << cp.total_bins << R"(,"bins":[)";
      for (size_t k = 0; k < cp.bins.size(); ++k) {
        if (k > 0U) {
          oss << ',';
        }
        const sim::CoverageBinSummary& b = cp.bins[k];
        oss << R"({"name":")" << base::EscapeJson(b.name) << R"(","hits":)" << b.hits
            << R"(,"at_least":)" << b.at_least << R"(,"is_illegal":)"
            << (b.is_illegal ? "true" : "false") << R"(,"is_ignore":)"
            << (b.is_ignore ? "true" : "false") << '}';
      }
      oss << "]}";
    }
    oss << R"(],"crosses":[)";
    for (size_t j = 0; j < cg.crosses.size(); ++j) {
      if (j > 0U) {
        oss << ',';
      }
      const sim::CrossSummary& crs = cg.crosses[j];
      oss << R"({"name":")" << base::EscapeJson(crs.name) << R"(","coverage_pct":)"
          << crs.coverage_pct << R"(,"weight":)" << crs.weight << R"(,"covered_bins":)"
          << crs.covered_bins << R"(,"total_bins":)" << crs.total_bins << '}';
    }
    oss << "]}";
  }
  oss << R"(],"illegal_hits":[)";
  for (size_t i = 0; i < report.illegal_hits.size(); ++i) {
    if (i > 0U) {
      oss << ',';
    }
    const sim::IllegalBinHit& h = report.illegal_hits[i];
    oss << R"({"time":)" << h.time << R"(,"covergroup":")" << base::EscapeJson(h.covergroup)
        << R"(","instance":")" << base::EscapeJson(h.instance) << R"(","coverpoint":")"
        << base::EscapeJson(h.coverpoint) << R"(","bin_name":")" << base::EscapeJson(h.bin_name)
        << R"(","value":)" << h.value << '}';
  }
  oss << "]}";
  return oss.str();
}

}  // namespace svpp::fc4sc_adapter
