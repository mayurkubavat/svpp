// =============================================================================
// svpp_fc4sc/src/fc4sc_ucis.cpp — UCIS 1.0 XML Persistence, Parsing & Merging
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements UCIS 1.0 XML persistence (`SetDbName`, `SaveUcis`, `LoadUcis`,
// `SaveUnifiedUcis`), multi-file merging (`MergeUcisCoverageFiles`), and
// FC4SC-XML-to-`sim::CoverageReport` parsing (`ReadUcisCoverageReport`).
//
// Invariants:
//   - `ReadUcisCoverageReport` delegates summary aggregation to
//     `sim::RecomputeFunctionalCoverageSummaries()` so per-coverpoint,
//     per-cross, per-instance, per-type (`merge_instances`), and total
//     coverage percentages match the canonical `svpp_sim` UCIS engine.
//   - Every `noexcept` entry point catches `std::exception` and `...`,
//     returning `svpp::Status` / `svpp::Result<T>` (FC4SC-01).
//   - UCIS XML export (`xml_printer`) uses thread-safe `localtime_r` (FC4SC-05).
// =============================================================================

/// @file fc4sc_ucis.cpp
/// @brief UCIS 1.0 XML save/load/merge/parse operations for `svpp_fc4sc`.

#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "fc4sc_internal.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/sim/ucis_db.hpp"

namespace svpp::fc4sc_adapter {

namespace detail {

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
    if (auto dir_st = base::EnsureParentDir(std::filesystem::path(target)); !dir_st.has_value()) {
      return dir_st;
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

/// Recursively walks `<instanceCoverages>` and `<covergroupCoverage>` XML nodes
/// and extracts raw covergroup, coverpoint, cross, and bin hit summaries.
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
      const auto cg_instances = child->elements("cgInstance");
      if (cg_instances.empty() && !child->elements("coverpoint").empty()) {
        // Support flat `<covergroupCoverage name="..."><coverpoint name="..."><bin name="..."
        // count="..."/>` emitted by `--lp-ucis` (SvppLpEngine) alongside standard UCIS
        // `<cgInstance>`.
        sim::CovergroupSummary cgs;
        cgs.inst_name = child->get("name");
        cgs.type_name = child->get("alias");
        if (cgs.type_name.empty()) {
          cgs.type_name = cgs.inst_name;
        }
        for (const auto* cp_node : child->elements("coverpoint")) {
          sim::CoverpointSummary cps;
          cps.name = cp_node->get("name");
          uint32_t at_least = 1;
          if (const auto* opts = cp_node->element("options")) {
            cps.weight = static_cast<uint32_t>(ParseU64(opts->get("weight"), 1));
            at_least = static_cast<uint32_t>(ParseU64(opts->get("at_least"), 1));
          }
          for (const auto* b_node : cp_node->elements("bin")) {
            sim::CoverageBinSummary bs;
            bs.name = b_node->get("name");
            bs.at_least = at_least;
            const std::string btype = b_node->get("type");
            bs.is_ignore = (btype == "ignore");
            bs.is_illegal = (btype == "illegal");
            bs.hits = ParseU64(b_node->get("count"), 0);
            cps.bins.push_back(std::move(bs));
          }
          for (const auto* b_node : cp_node->elements("coverpointBin")) {
            sim::CoverageBinSummary bs;
            bs.name = b_node->get("name");
            bs.at_least = at_least;
            const std::string btype = b_node->get("type");
            bs.is_ignore = (btype == "ignore");
            bs.is_illegal = (btype == "illegal");
            uint64_t total_hits = ParseU64(b_node->get("count"), 0);
            for (const auto* r_node : b_node->elements("range")) {
              if (const auto* stat = r_node->element("contents")) {
                total_hits += ParseU64(stat->get("coverageCount"), 0);
              }
            }
            bs.hits = total_hits;
            cps.bins.push_back(std::move(bs));
          }
          cgs.coverpoints.push_back(std::move(cps));
        }
        out.push_back(std::move(cgs));
      }
      for (const auto* cg_inst : cg_instances) {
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
            cps.bins.push_back(std::move(bs));
          }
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
            xs.bins.push_back(std::move(xbs));
          }
          cgs.crosses.push_back(std::move(xs));
        }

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
            txt.find("<fsmCoverage>") != std::string::npos ||
            txt.find("<assertionCoverage>") != std::string::npos ||
            (txt.find("<ucis") != std::string::npos &&
             txt.find("<covergroupCoverage ") != std::string::npos)) {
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
    // Recompute per-coverpoint, per-cross, per-instance, per-type (honoring
    // `type_option.merge_instances`), and overall `total_coverage_pct`.
    sim::RecomputeFunctionalCoverageSummaries(report);
    return report;
  } catch (const std::exception& ex) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "cov-report: ", ex.what()));
  } catch (...) {
    return std::unexpected(detail::MakeSafeErrorObj(ErrorCode::kIo, "cov-report: unknown error"));
  }
}

Status SaveUnifiedUcis(const sim::CoverageCollector* func_cov,
                       const sim::CodeCoverageReport* code_cov, std::string_view path,
                       std::span<const sim::AssertionCovItem> assertions) noexcept {
  try {
    if (path.empty()) {
      return std::unexpected(
          detail::MakeSafeErrorObj(ErrorCode::kIo, "SaveUnifiedUcis: empty output path"));
    }
    if (func_cov == nullptr && code_cov == nullptr && assertions.empty()) {
      return std::unexpected(detail::MakeSafeErrorObj(
          ErrorCode::kInvalidOption, "SaveUnifiedUcis: no coverage data to write"));
    }
    if (!assertions.empty()) {
      sim::UnifiedCoverageDb db;
      if (code_cov != nullptr) {
        db.code = *code_cov;
      }
      if (func_cov != nullptr) {
        db.functional = func_cov->BuildReport();
      }
      db.assertions.assign(assertions.begin(), assertions.end());
      sim::RecomputeAssertionCoverageSummary(db);
      return sim::WriteUnifiedUcisXml(db, path);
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

    if (auto dir_st = base::EnsureParentDir(std::filesystem::path(path)); !dir_st.has_value()) {
      return dir_st;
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
