#include <fmt/format.h>

#include <charconv>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include "fc4sc_internal.hpp"
#include "svpp/sim/ucis_db.hpp"

namespace svpp::fc4sc_adapter {

namespace detail {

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

[[nodiscard]] Status SvppFc4scCollector::SetDbName(std::string_view path) noexcept {
  try {
    db_name_ = std::string(path);
    if (ctx_ != nullptr) {
      fc4sc::global::set_coverage_db_name(db_name_, ctx_.get());
    }
    return {};
  } catch (const std::exception& ex) {
    return std::unexpected(
        detail::MakeSafeErrorObj(ErrorCode::kIo, "fc4sc set_db_name: ", ex.what()));
  } catch (...) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "fc4sc set_db_name failed"));
  }
}

[[nodiscard]] Status SvppFc4scCollector::SaveUcis(std::string_view path) const noexcept {
  try {
    const std::string target = path.empty() ? db_name_ : std::string(path);
    if (target.empty()) {
      return std::unexpected(
          detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: empty coverage database path"));
    }
    {
      std::ofstream probe(target);
      if (!probe.is_open()) {
        return std::unexpected(detail::MakeSafeErrorObj(
            ErrorCode::kIo, "SaveUcis: unable to open for writing: ", target));
      }
    }
    xml_printer::coverage_save(target, ctx_.get());
    return {};
  } catch (const std::exception& ex) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: ", ex.what()));
  } catch (...) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUcis: unknown error"));
  }
}

[[nodiscard]] Result<uint64_t> SvppFc4scCollector::LoadUcis(std::string_view path) noexcept {
  try {
    if (ctx_ == nullptr) {
      return std::unexpected(
          detail::MakeSafeErrorObj(ErrorCode::kInternal, "LoadUcis: null context"));
    }
    const uint64_t loaded = fc4sc::load_coverage_db(std::string(path), ctx_.get());
    return loaded;
  } catch (const std::exception& ex) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "LoadUcis: ", ex.what()));
  } catch (...) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "LoadUcis: unknown error"));
  }
}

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
                      const auto* cpd_m = static_cast<const fc4sc::coverpoint_base_data_model*>(
                          crsd->cross_cvps[d]);
                      bname += cpd_m->bins_data[prod[d]]->get_name();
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

namespace {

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
          if (const auto* cgid = cg_inst->element("cgId")) {
            cgs.type_name = cgid->get("cgName");
          }
        }
        if (cgs.type_name.empty()) {
          cgs.type_name = cgs.inst_name;
        }
        if (const auto* opts = cg_inst->element("options")) {
          cgs.weight = static_cast<uint32_t>(ParseU64(opts->get("weight"), 1));
          cgs.goal = static_cast<uint32_t>(ParseU64(opts->get("goal"), 100));
          cgs.at_least = static_cast<uint32_t>(ParseU64(opts->get("at_least"), 1));
          cgs.auto_bin_max = static_cast<uint32_t>(ParseU64(opts->get("auto_bin_max"), 64));
          const std::string pi = opts->get("per_instance");
          cgs.per_instance = (pi == "true" || pi == "1");
          const std::string mi = opts->get("merge_instances");
          cgs.merge_instances = (mi == "true" || mi == "1");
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
            for (const auto* s_node : b_node->elements("sequence")) {
              bs.is_transition = true;
              if (const auto* stat = s_node->element("contents")) {
                total_hits += ParseU64(stat->get("coverageCount"), 0);
              }
              std::string seq_str;
              for (const auto* v_node : s_node->elements("seqValue")) {
                if (!seq_str.empty()) {
                  seq_str += " => ";
                }
                seq_str += v_node->text;
              }
              if (!seq_str.empty()) {
                bs.sequences.push_back(std::move(seq_str));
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
            sim::CoverageBinSummary xbs;
            xbs.name = xb_node->get("name");
            xbs.at_least = at_least;
            xbs.is_ignore = (btype == "ignore");
            xbs.is_illegal = (btype == "illegal");
            if (const auto* contents = xb_node->element("contents")) {
              xbs.hits = ParseU64(contents->get("coverageCount"), 0);
            }
            if (!xbs.is_ignore && !xbs.is_illegal) {
              xs.total_bins++;
              if (xbs.hits >= at_least) {
                xs.covered_bins++;
              }
            }
            xs.bins.push_back(std::move(xbs));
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

Status MergeUcisCoverageFiles(const std::vector<std::string>& inputs,
                              std::string_view output) noexcept {
  try {
    if (inputs.empty()) {
      return std::unexpected(detail::MakeSafeErrorObj(
          ErrorCode::kInvalidOption, "cov-merge requires at least one input file"));
    }
    if (output.empty()) {
      return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kInvalidOption,
                                                      "cov-merge requires an output file path"));
    }
    bool has_code_cov = false;
    for (const std::string& p : inputs) {
      std::ifstream in(p);
      if (in.is_open()) {
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string txt = ss.str();
        if (txt.find("<statementCoverage>") != std::string::npos ||
            txt.find("<branchCoverage>") != std::string::npos ||
            txt.find("<conditionCoverage>") != std::string::npos ||
            txt.find("<toggleCoverage>") != std::string::npos ||
            txt.find("<fsmCoverage>") != std::string::npos) {
          has_code_cov = true;
          break;
        }
      }
    }
    if (has_code_cov) {
      auto merged = sim::MergeUnifiedUcisFiles(inputs, output);
      if (!merged.has_value()) {
        return std::unexpected(merged.error());
      }
      return {};
    }
    // Validate covergroup/bin schema compatibility across all inputs before merging so
    // default merging and `--exclude` merging enforce identical model-compatibility rules.
    {
      std::vector<sim::UnifiedCoverageDb> dbs;
      dbs.reserve(inputs.size());
      for (const std::string& p : inputs) {
        auto db = sim::ReadUnifiedUcisXml(p);
        if (!db.has_value()) {
          return std::unexpected(db.error());
        }
        dbs.push_back(std::move(*db));
      }
      auto compat = sim::MergeUnifiedUcis(dbs);
      if (!compat.has_value()) {
        return std::unexpected(compat.error());
      }
    }
    fc4sc::merge_coverage_db(inputs, std::string(output));
    return {};
  } catch (const std::exception& ex) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "cov-merge: ", ex.what()));
  } catch (...) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "cov-merge: unknown error"));
  }
}

Result<sim::CoverageReport> ReadUcisCoverageReport(std::string_view path) noexcept {
  try {
    auto root = fc4sc::ucis_db::read_xml_file(std::string(path));
    sim::CoverageReport report;
    if (root != nullptr) {
      CollectCovergroupsFromXml(*root, report.covergroups);
    }
    // Recompute merged type_coverage_pct grouped by type_name honoring `merge_instances`.
    std::map<std::string, std::vector<size_t>> by_type;
    for (size_t i = 0; i < report.covergroups.size(); ++i) {
      by_type[report.covergroups[i].type_name].push_back(i);
    }
    for (const auto& [tname, idxs] : by_type) {
      (void)tname;
      if (idxs.size() <= 1u) {
        continue;
      }
      bool merge_insts = false;
      for (const size_t idx : idxs) {
        if (report.covergroups[idx].merge_instances) {
          merge_insts = true;
          break;
        }
      }
      double type_pct = 0.0;
      if (merge_insts) {
        // Union-sum bin hits across all instances of this covergroup type.
        std::map<std::string, std::map<std::string, std::pair<uint64_t, uint32_t>>> cp_bins;
        std::map<std::string, uint32_t> cp_weights;
        std::map<std::string, std::map<std::string, std::pair<uint64_t, uint32_t>>> cx_bins;
        std::map<std::string, uint32_t> cx_weights;
        for (const size_t idx : idxs) {
          const auto& cg = report.covergroups[idx];
          for (const auto& cp : cg.coverpoints) {
            cp_weights.try_emplace(cp.name, cp.weight);
            auto& bmap = cp_bins[cp.name];
            for (const auto& b : cp.bins) {
              if (b.is_ignore || b.is_illegal || b.excluded) {
                continue;
              }
              auto& entry = bmap[b.name];
              entry.first += b.hits;
              entry.second = std::max(entry.second, b.at_least);
            }
          }
          for (const auto& cx : cg.crosses) {
            cx_weights.try_emplace(cx.name, cx.weight);
            auto& bmap = cx_bins[cx.name];
            for (const auto& b : cx.bins) {
              if (b.is_ignore || b.is_illegal || b.excluded) {
                continue;
              }
              auto& entry = bmap[b.name];
              entry.first += b.hits;
              entry.second = std::max(entry.second, b.at_least);
            }
          }
        }
        double wsum = 0.0;
        double wtot = 0.0;
        for (const auto& [cp_name, bmap] : cp_bins) {
          uint64_t cov = 0;
          const uint64_t tot = bmap.size();
          for (const auto& [bname, hc] : bmap) {
            (void)bname;
            if (hc.first >= std::max<uint32_t>(1u, hc.second)) {
              ++cov;
            }
          }
          const double pct =
              tot > 0u ? (100.0 * static_cast<double>(cov) / static_cast<double>(tot)) : 0.0;
          const uint32_t w = cp_weights[cp_name];
          wsum += pct * static_cast<double>(w);
          wtot += static_cast<double>(w);
        }
        for (const auto& [cx_name, bmap] : cx_bins) {
          uint64_t cov = 0;
          const uint64_t tot = bmap.size();
          for (const auto& [bname, hc] : bmap) {
            (void)bname;
            if (hc.first >= std::max<uint32_t>(1u, hc.second)) {
              ++cov;
            }
          }
          const double pct =
              tot > 0u ? (100.0 * static_cast<double>(cov) / static_cast<double>(tot)) : 0.0;
          const uint32_t w = cx_weights[cx_name];
          wsum += pct * static_cast<double>(w);
          wtot += static_cast<double>(w);
        }
        type_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
      } else {
        double wsum = 0.0;
        double wtot = 0.0;
        for (const size_t idx : idxs) {
          const auto& cg = report.covergroups[idx];
          wsum += cg.inst_coverage_pct * static_cast<double>(cg.weight);
          wtot += static_cast<double>(cg.weight);
        }
        type_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
      }
      for (const size_t idx : idxs) {
        report.covergroups[idx].type_coverage_pct = type_pct;
      }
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
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "cov-report: ", ex.what()));
  } catch (...) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "cov-report: unknown error"));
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
    oss << R"({"type_name":")" << detail::EscapeJson(cg.type_name) << R"(","inst_name":")"
        << detail::EscapeJson(cg.inst_name) << R"(","inst_coverage_pct":)" << cg.inst_coverage_pct
        << R"(,"type_coverage_pct":)" << cg.type_coverage_pct << R"(,"weight":)" << cg.weight
        << R"(,"goal":)" << cg.goal << R"(,"coverpoints":[)";
    for (size_t j = 0; j < cg.coverpoints.size(); ++j) {
      if (j > 0U) {
        oss << ',';
      }
      const sim::CoverpointSummary& cp = cg.coverpoints[j];
      oss << R"({"name":")" << detail::EscapeJson(cp.name) << R"(","coverage_pct":)"
          << cp.coverage_pct << R"(,"weight":)" << cp.weight << R"(,"covered_bins":)"
          << cp.covered_bins << R"(,"total_bins":)" << cp.total_bins << R"(,"bins":[)";
      for (size_t k = 0; k < cp.bins.size(); ++k) {
        if (k > 0U) {
          oss << ',';
        }
        const sim::CoverageBinSummary& b = cp.bins[k];
        oss << R"({"name":")" << detail::EscapeJson(b.name) << R"(","hits":)" << b.hits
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
      oss << R"({"name":")" << detail::EscapeJson(crs.name) << R"(","coverage_pct":)"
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
    oss << R"({"time":)" << h.time << R"(,"covergroup":")" << detail::EscapeJson(h.covergroup)
        << R"(","instance":")" << detail::EscapeJson(h.instance) << R"(","coverpoint":")"
        << detail::EscapeJson(h.coverpoint) << R"(","bin_name":")" << detail::EscapeJson(h.bin_name)
        << R"(","value":)" << h.value << '}';
  }
  oss << "]}";
  return oss.str();
}

Status SaveUnifiedUcis(const sim::CoverageCollector* func_cov,
                       const sim::CodeCoverageReport* code_cov, std::string_view path) noexcept {
  try {
    if (path.empty()) {
      return std::unexpected(
          detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUnifiedUcis: empty output path"));
    }
    if (func_cov == nullptr && code_cov == nullptr) {
      return std::unexpected(detail::MakeSafeErrorObj(
          ErrorCode::kInvalidOption, "SaveUnifiedUcis: no coverage data to write"));
    }
    if (func_cov == nullptr) {
      return sim::WriteCodeCoverageUcisXml(*code_cov, path, nullptr);
    }
    if (code_cov == nullptr) {
      return func_cov->SaveUcis(path);
    }
    // A live report has a measured timestamp and design identity. Use the same
    // writer regardless of the local FC4SC XML namespace spelling.
    if (code_cov->run) {
      const sim::CoverageReport functional = func_cov->BuildReport();
      return sim::WriteCodeCoverageUcisXml(*code_cov, path, &functional);
    }
    // Save FC4SC functional UCIS XML first, then splice RTL code-coverage sections cleanly
    // inside `<ucis:UCIS>` so both FC4SC `ReadUcisCoverageReport` and unified UCIS consumers
    // see complete functional + RTL code coverage in one valid XML document.
    if (auto st = func_cov->SaveUcis(path); !st.has_value()) {
      return st;
    }
    const std::string target_path(path);
    std::ifstream in(target_path);
    if (!in.is_open()) {
      return std::unexpected(detail::MakeSafeErrorObj(
          ErrorCode::kIo, "SaveUnifiedUcis: unable to re-read UCIS file: ", path));
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    in.close();
    std::string xml = buf.str();

    std::ostringstream block;
    block << "  <instanceCoverages name=\"svpp_rtl_code_coverage\" instanceId=\"999999\">\n";
    block << sim::FormatCodeCoverageUcisFragment(*code_cov);
    block << "  </instanceCoverages>\n";

    const size_t close_pos = xml.rfind("</ucis:UCIS>");
    if (close_pos != std::string::npos) {
      xml.insert(close_pos, block.str());
    } else {
      const sim::CoverageReport frep = func_cov->BuildReport();
      return sim::WriteCodeCoverageUcisXml(*code_cov, path, &frep);
    }

    std::ofstream out(std::string(path), std::ios::out | std::ios::trunc);
    if (!out.is_open()) {
      return std::unexpected(detail::MakeSafeErrorObj(
          ErrorCode::kIo, "SaveUnifiedUcis: unable to write merged UCIS file: ", path));
    }
    out << xml;
    out.flush();
    if (!out.good()) {
      return std::unexpected(
          detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUnifiedUcis: write failed for: ", path));
    }
    return {};
  } catch (const std::exception& ex) {
    return std::unexpected(
        detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUnifiedUcis: ", ex.what()));
  } catch (...) {
    return std::unexpected(
        detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUnifiedUcis: unknown error"));
  }
}

}  // namespace svpp::fc4sc_adapter
