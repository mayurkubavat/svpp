#include <fmt/format.h>

#include <charconv>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include "fc4sc_internal.hpp"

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
