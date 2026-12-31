// =============================================================================
// ucis_db.cpp — Unified UCIS 1.0 I/O & Functional Coverage Summary Rollup
// =============================================================================

/// @file ucis_db.cpp
/// @brief IEEE 1800-2023 §19 functional coverage percentage recomputation
///        (`RecomputeFunctionalCoverageSummaries`) and unified UCIS 1.0 XML
///        persistence (`ReadUnifiedUcisXml`, `WriteUnifiedUcisXml`).
///
/// Architecture & Invariants:
///   - XML DOM parsing and `<instanceCoverages>` decoding live in
///     `ucis_db_xml.cpp` via `ucis_internal.hpp`.
///   - All XML attribute escaping delegates to Layer-0 `svpp::base::EscapeXml`.
///   - Type-level functional coverage respects `merge_instances`: when enabled,
///     per-bin hits are summed across instances of the same `type_name` and a
///     bin is treated as excluded iff every participating instance excluded it;
///     otherwise type coverage is the weighted mean of instance coverages.

#include "svpp/sim/ucis_db.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/sim/kernel.hpp"
#include "ucis_internal.hpp"

namespace svpp::sim {

void RecomputeFunctionalCoverageSummaries(CoverageReport& report) {
  for (CovergroupSummary& cg : report.covergroups) {
    double wsum = 0.0;
    double wtot = 0.0;
    for (CoverpointSummary& cp : cg.coverpoints) {
      cp.covered_bins = 0u;
      cp.total_bins = 0u;
      cp.excluded_bins = 0u;
      for (const CoverageBinSummary& b : cp.bins) {
        if (b.is_ignore || b.is_illegal) {
          continue;
        }
        if (b.excluded) {
          ++cp.excluded_bins;
          continue;
        }
        ++cp.total_bins;
        if (b.hits >= std::max<uint32_t>(1u, b.at_least)) {
          ++cp.covered_bins;
        }
      }
      cp.coverage_pct =
          cp.total_bins > 0u
              ? (100.0 * static_cast<double>(cp.covered_bins) / static_cast<double>(cp.total_bins))
              : (cp.excluded_bins > 0u ? 100.0 : 0.0);
      wsum += cp.coverage_pct * static_cast<double>(cp.weight);
      wtot += static_cast<double>(cp.weight);
    }
    for (CrossSummary& cx : cg.crosses) {
      if (!cx.bins.empty()) {
        cx.covered_bins = 0u;
        cx.total_bins = 0u;
        cx.excluded_bins = 0u;
        for (const CoverageBinSummary& b : cx.bins) {
          if (b.is_ignore || b.is_illegal) {
            continue;
          }
          if (b.excluded) {
            ++cx.excluded_bins;
            continue;
          }
          ++cx.total_bins;
          if (b.hits >= std::max<uint32_t>(1u, b.at_least)) {
            ++cx.covered_bins;
          }
        }
        cx.coverage_pct = cx.total_bins > 0u ? (100.0 * static_cast<double>(cx.covered_bins) /
                                                static_cast<double>(cx.total_bins))
                                             : (cx.excluded_bins > 0u ? 100.0 : 0.0);
      }
      wsum += cx.coverage_pct * static_cast<double>(cx.weight);
      wtot += static_cast<double>(cx.weight);
    }
    cg.inst_coverage_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
    cg.type_coverage_pct = cg.inst_coverage_pct;
  }

  // Group by `type_name` to compute type-level coverage honoring `merge_instances`.
  std::map<std::string, std::vector<size_t>> by_type;
  for (size_t i = 0; i < report.covergroups.size(); ++i) {
    by_type[report.covergroups[i].type_name].push_back(i);
  }
  double total_wsum = 0.0;
  double total_wtot = 0.0;
  for (const auto& [tname, idxs] : by_type) {
    (void)tname;
    bool merge_insts = false;
    uint32_t type_weight = 1u;
    for (const size_t idx : idxs) {
      if (report.covergroups[idx].merge_instances) {
        merge_insts = true;
      }
      type_weight = report.covergroups[idx].weight;
    }
    double type_pct = 0.0;
    if (idxs.size() == 1u) {
      type_pct = report.covergroups[idxs[0]].inst_coverage_pct;
    } else if (merge_insts) {
      // Union bins by name across all instances of this covergroup type.
      struct BinAgg {
        uint64_t hits = 0;
        uint32_t at_least = 1;
        bool all_excluded = true;
      };
      std::map<std::string, std::map<std::string, BinAgg>> cp_agg;
      std::map<std::string, uint32_t> cp_w;
      std::map<std::string, std::map<std::string, BinAgg>> cx_agg;
      std::map<std::string, uint32_t> cx_w;
      for (const size_t idx : idxs) {
        const CovergroupSummary& cg = report.covergroups[idx];
        for (const CoverpointSummary& cp : cg.coverpoints) {
          cp_w.try_emplace(cp.name, cp.weight);
          auto& bmap = cp_agg[cp.name];
          for (const CoverageBinSummary& b : cp.bins) {
            if (b.is_ignore || b.is_illegal) {
              continue;
            }
            auto& entry = bmap[b.name];
            entry.hits += b.hits;
            entry.at_least = std::max(entry.at_least, b.at_least);
            entry.all_excluded = entry.all_excluded && b.excluded;
          }
        }
        for (const CrossSummary& cx : cg.crosses) {
          cx_w.try_emplace(cx.name, cx.weight);
          auto& bmap = cx_agg[cx.name];
          for (const CoverageBinSummary& b : cx.bins) {
            if (b.is_ignore || b.is_illegal) {
              continue;
            }
            auto& entry = bmap[b.name];
            entry.hits += b.hits;
            entry.at_least = std::max(entry.at_least, b.at_least);
            entry.all_excluded = entry.all_excluded && b.excluded;
          }
        }
      }
      double wsum = 0.0;
      double wtot = 0.0;
      auto fold_map = [&](const std::map<std::string, std::map<std::string, BinAgg>>& agg,
                          const std::map<std::string, uint32_t>& weights) {
        for (const auto& [name, bmap] : agg) {
          uint64_t cov = 0u;
          uint64_t tot = 0u;
          uint64_t excl = 0u;
          for (const auto& [bn, ba] : bmap) {
            (void)bn;
            if (ba.all_excluded) {
              ++excl;
              continue;
            }
            ++tot;
            if (ba.hits >= std::max<uint32_t>(1u, ba.at_least)) {
              ++cov;
            }
          }
          const double pct = tot > 0u
                                 ? (100.0 * static_cast<double>(cov) / static_cast<double>(tot))
                                 : (excl > 0u ? 100.0 : 0.0);
          const uint32_t w = weights.at(name);
          wsum += pct * static_cast<double>(w);
          wtot += static_cast<double>(w);
        }
      };
      fold_map(cp_agg, cp_w);
      fold_map(cx_agg, cx_w);
      type_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
    } else {
      double wsum = 0.0;
      double wtot = 0.0;
      for (const size_t idx : idxs) {
        wsum += report.covergroups[idx].inst_coverage_pct *
                static_cast<double>(report.covergroups[idx].weight);
        wtot += static_cast<double>(report.covergroups[idx].weight);
      }
      type_pct = wtot > 0.0 ? (wsum / wtot) : 0.0;
    }
    for (const size_t idx : idxs) {
      report.covergroups[idx].type_coverage_pct = type_pct;
    }
    total_wsum += type_pct * static_cast<double>(type_weight);
    total_wtot += static_cast<double>(type_weight);
  }
  report.total_coverage_pct = total_wtot > 0.0 ? (total_wsum / total_wtot) : 0.0;
}

void RecomputeAssertionCoverageSummary(UnifiedCoverageDb& db) {
  AssertionCovSummary sum;
  sum.total_assertions = db.assertions.size();
  for (const AssertionCovItem& a : db.assertions) {
    sum.total_attempts += a.attempts;
    sum.total_passes += a.pass_count;
    sum.total_vacuous += a.vacuous_count;
    sum.total_fails += a.fail_count;
    sum.total_covers += a.cover_count;
    const bool covered = (a.cover_count > 0u || a.pass_count > 0u);
    if (covered) {
      ++sum.covered_assertions;
    }
  }
  sum.pct = sum.total_assertions > 0u ? (100.0 * static_cast<double>(sum.covered_assertions) /
                                         static_cast<double>(sum.total_assertions))
                                      : 0.0;
  db.assertion_summary = sum;
}

void PopulateAssertionCoverageFromStats(UnifiedCoverageDb& db,
                                        std::span<const AssertionStats> stats) {
  std::map<std::tuple<std::string, std::string, bool>, AssertionCovItem> agg;
  for (const AssertionStats& st : stats) {
    const auto key = std::make_tuple(st.label, st.kind, st.is_concurrent);
    auto& item = agg[key];
    if (item.label.empty() && item.kind.empty()) {
      item.label = st.label;
      item.kind = st.kind;
      item.is_concurrent = st.is_concurrent;
    }
    item.attempts += st.attempts;
    item.pass_count += st.nonvacuous_pass_count;
    item.vacuous_count += st.vacuous_pass_count;
    item.fail_count += st.fail_count;
    item.cover_count += st.cover_count;
    item.disabled_count += st.disabled_count;
    item.killed_count += st.killed_count;
  }
  db.assertions.clear();
  db.assertions.reserve(agg.size());
  for (auto& [k, item] : agg) {
    (void)k;
    db.assertions.push_back(std::move(item));
  }
  RecomputeAssertionCoverageSummary(db);
}

std::string FormatAssertionCoverageUcisFragment(std::span<const AssertionCovItem> assertions) {
  if (assertions.empty()) {
    return {};
  }
  std::ostringstream oss;
  oss << "    <assertionCoverage>\n";
  for (const AssertionCovItem& a : assertions) {
    oss << "      <assertion name=\"" << base::EscapeXml(a.label) << "\" kind=\""
        << base::EscapeXml(a.kind) << "\" concurrent=\"" << (a.is_concurrent ? "true" : "false")
        << "\">\n"
        << R"(        <assertionBin name="attempts" coverageCount=")" << a.attempts << "\"/>\n"
        << R"(        <assertionBin name="pass" coverageCount=")" << a.pass_count << "\"/>\n"
        << R"(        <assertionBin name="vacuous" coverageCount=")" << a.vacuous_count << "\"/>\n"
        << R"(        <assertionBin name="fail" coverageCount=")" << a.fail_count << "\"/>\n"
        << R"(        <assertionBin name="cover" coverageCount=")" << a.cover_count << "\"/>\n"
        << R"(        <assertionBin name="disabled" coverageCount=")" << a.disabled_count
        << "\"/>\n"
        << R"(        <assertionBin name="killed" coverageCount=")" << a.killed_count << "\"/>\n"
        << "      </assertion>\n";
  }
  oss << "    </assertionCoverage>\n";
  return oss.str();
}

std::string FormatAssertionCoverageSummaryText(const UnifiedCoverageDb& db) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2);
  oss << "==================== SVA Assertion Coverage Summary ====================\n";
  oss << fmt::format("{:<24} {:<8} {:>8} {:>8} {:>8} {:>8} {:>8}\n", "Assertion", "Kind",
                     "Attempts", "Pass", "Vacuous", "Fail", "Cover");
  oss << "------------------------------------------------------------------------\n";
  for (const AssertionCovItem& a : db.assertions) {
    oss << fmt::format("{:<24} {:<8} {:>8} {:>8} {:>8} {:>8} {:>8}\n", a.label, a.kind, a.attempts,
                       a.pass_count, a.vacuous_count, a.fail_count, a.cover_count);
  }
  oss << "------------------------------------------------------------------------\n";
  oss << fmt::format("Covered: {}/{} ({:.2f}%)\n", db.assertion_summary.covered_assertions,
                     db.assertion_summary.total_assertions, db.assertion_summary.pct);
  oss << "========================================================================\n";
  return oss.str();
}

std::string FormatAssertionCoverageJson(const UnifiedCoverageDb& db) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(4);
  const AssertionCovSummary& s = db.assertion_summary;
  oss << R"({"summary":{"covered":)" << s.covered_assertions << R"(,"total":)" << s.total_assertions
      << R"(,"attempts":)" << s.total_attempts << R"(,"passes":)" << s.total_passes
      << R"(,"vacuous":)" << s.total_vacuous << R"(,"fails":)" << s.total_fails << R"(,"covers":)"
      << s.total_covers << R"(,"pct":)" << s.pct << R"(},"assertions":[)";
  for (size_t i = 0; i < db.assertions.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const AssertionCovItem& a = db.assertions[i];
    oss << R"({"label":")" << base::EscapeJson(a.label) << R"(","kind":")"
        << base::EscapeJson(a.kind) << R"(","is_concurrent":)"
        << (a.is_concurrent ? "true" : "false") << R"(,"attempts":)" << a.attempts
        << R"(,"pass_count":)" << a.pass_count << R"(,"vacuous_count":)" << a.vacuous_count
        << R"(,"fail_count":)" << a.fail_count << R"(,"cover_count":)" << a.cover_count
        << R"(,"disabled_count":)" << a.disabled_count << R"(,"killed_count":)" << a.killed_count
        << '}';
  }
  oss << "]}";
  return oss.str();
}

Result<UnifiedCoverageDb> ReadUnifiedUcisXml(std::string_view path) {
  std::ifstream in{std::string(path)};
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("ReadUnifiedUcisXml: failed to open '{}'", path)));
  }
  std::ostringstream buf;
  buf << in.rdbuf();
  const std::string content = buf.str();

  SVPP_ASSIGN_OR_RETURN(auto root, detail::ParseUcisXmlDocument(content));
  if (root == nullptr || root->name != "UCIS") {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("ReadUnifiedUcisXml: '{}' is not a UCIS XML file", path)));
  }

  UnifiedCoverageDb db;
  db.test_name = std::filesystem::path(std::string(path)).stem().string();

  std::unordered_map<uint32_t, std::string> file_map;
  for (const detail::XmlElem* sf_grp : root->Children("sourceFiles")) {
    for (const detail::XmlElem* sf : sf_grp->Children("sourceFile")) {
      const auto fid = static_cast<uint32_t>(detail::ParseU64(sf->Attr("id"), 0u));
      if (fid > 0u) {
        file_map[fid] = sf->Attr("fileName");
      }
    }
  }
  for (const detail::XmlElem* hn : root->Children("historyNodes")) {
    const std::string ln = hn->Attr("logicalName");
    if (!ln.empty()) {
      db.merged_tests.push_back(ln);
    }
  }
  if (db.merged_tests.size() == 1u && db.merged_tests[0] != "svpp_unified") {
    db.test_name = db.merged_tests[0];
  }

  for (const detail::XmlElem* inst : root->Children("instanceCoverages")) {
    detail::ParseUcisInstanceCoverages(*inst, file_map, db);
  }

  for (const detail::XmlElem* excl_grp : root->Children("exclusions")) {
    for (const detail::XmlElem* ex : excl_grp->Children("exclusion")) {
      db.applied_exclusions.push_back(ExclusionRule{
          .id = ex->Attr("id"),
          .kind = detail::ParseExclusionKindStr(ex->Attr("kind")),
          .scope = ex->Attr("scope"),
          .target = ex->Attr("target"),
          .rationale = ex->Attr("rationale"),
          .author = ex->Attr("author"),
      });
    }
  }

  RecomputeFunctionalCoverageSummaries(db.functional);
  RecomputeCodeCoverageSummaries(db.code);
  RecomputeAssertionCoverageSummary(db);
  return db;
}

Status WriteUnifiedUcisXml(const UnifiedCoverageDb& db, std::string_view path) {
  if (path.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "WriteUnifiedUcisXml: empty output path"));
  }
  SVPP_RETURN_IF_ERROR(WriteCodeCoverageUcisXml(
      db.code, path, db.functional.covergroups.empty() ? nullptr : &db.functional));

  if (db.applied_exclusions.empty() && db.merged_tests.size() <= 1u && db.test_name.empty() &&
      db.assertions.empty()) {
    return OkStatus();
  }

  // Splice SVA assertion coverage, merged history nodes & exclusion audit block cleanly.
  std::ifstream in{std::string(path)};
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("WriteUnifiedUcisXml: re-read failed '{}'", path)));
  }
  std::ostringstream buf;
  buf << in.rdbuf();
  in.close();
  std::string xml = buf.str();

  if (!db.assertions.empty()) {
    const std::string sva_frag = FormatAssertionCoverageUcisFragment(db.assertions);
    const size_t inst_close = xml.rfind("  </instanceCoverages>");
    if (inst_close != std::string::npos) {
      xml.insert(inst_close, sva_frag);
    } else if (const size_t close_pos = xml.rfind("</ucis:UCIS>"); close_pos != std::string::npos) {
      xml.insert(close_pos,
                 "  <instanceCoverages name=\"svpp_assertions\" instanceId=\"999998\">\n" +
                     sva_frag + "  </instanceCoverages>\n");
    }
  }

  std::ostringstream extra;
  if (db.merged_tests.size() > 1u) {
    uint32_t hid = 2u;
    for (const std::string& tn : db.merged_tests) {
      extra << "  <historyNodes historyNodeId=\"" << hid++ << "\" logicalName=\""
            << base::EscapeXml(tn) << "\"/>\n";
    }
  } else if (!db.test_name.empty()) {
    const std::string needle = R"(logicalName="svpp_unified")";
    const size_t pos = xml.find(needle);
    if (pos != std::string::npos) {
      xml.replace(pos, needle.size(),
                  fmt::format(R"(logicalName="{}")", base::EscapeXml(db.test_name)));
    }
  }
  if (!db.applied_exclusions.empty()) {
    extra << "  <exclusions>\n";
    for (const ExclusionRule& r : db.applied_exclusions) {
      extra << "    <exclusion id=\"" << base::EscapeXml(r.id) << "\" kind=\""
            << detail::ExclusionKindToStr(r.kind) << "\" scope=\"" << base::EscapeXml(r.scope)
            << "\" target=\"" << base::EscapeXml(r.target) << "\" rationale=\""
            << base::EscapeXml(r.rationale) << "\" author=\"" << base::EscapeXml(r.author)
            << "\"/>\n";
    }
    extra << "  </exclusions>\n";
  }

  const std::string extra_str = extra.str();
  if (!extra_str.empty()) {
    const size_t close_pos = xml.rfind("</ucis:UCIS>");
    if (close_pos != std::string::npos) {
      xml.insert(close_pos, extra_str);
    }
  }

  std::ofstream out(std::string(path), std::ios::out | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("WriteUnifiedUcisXml: failed to open '{}'", path)));
  }
  out << xml;
  out.flush();
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("WriteUnifiedUcisXml: write failed '{}'", path)));
  }
  return OkStatus();
}

}  // namespace svpp::sim
