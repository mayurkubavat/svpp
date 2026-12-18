// =============================================================================
// svpp/sim/ucis_db.hpp — Unified UCIS Merging, Exclusion Waivers & Test Ranking
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides a pure C++23 (`-fno-exceptions -fno-rtti`) Accellera UCIS 1.0
// database engine covering BOTH IEEE 1800-2023 §19 functional coverage AND
// RTL code coverage (Line/Branch/Condition/MC-DC/4-State Toggle/FSM):
//
//   seed_1.ucis.xml ──┐
//   seed_2.ucis.xml ──┼──► ReadUnifiedUcisXml() ──► MergeUnifiedUcis()
//   seed_N.ucis.xml ──┘                                   │
//                                                         ├──► ApplyExclusions()  (auditable
//                                                         waivers) ├──► RankTestsByCoverage()
//                                                         (greedy minimal set) └──►
//                                                         WriteUnifiedUcisXml()
//
// MC/DC truth-table rows (`<evalRow>`) are unioned across seeds before
// re-running `ComputeMcdcCoverage()`, so complementary seeds unlock exact
// cross-seed MC/DC independence pairs.
// =============================================================================

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/cov_port.hpp"

namespace svpp::sim {

/// Target domain of a coverage exclusion / waiver rule.
enum class ExclusionKind : uint8_t {
  kInstance = 0,       ///< Waive entire hierarchical scope prefix (functional + code).
  kCoverpointBin = 1,  ///< Waive specific coverpoint bin (`[cg.]cp.bin` or `bin`).
  kCrossBin = 2,       ///< Waive specific cross bin (`[cg.]cross.bin` or `bin`).
  kLine = 3,           ///< Waive executable RTL line (`[file:]line`).
  kBranch = 4,         ///< Waive branch arm (`[file:]line:label_or_idx`).
  kCondition = 5,      ///< Waive condition atom (`[file:]line:atom_or_idx`).
  kMcdc = 6,           ///< Waive MC/DC atom (`[file:]line:atom_or_idx`).
  kToggle = 7,         ///< Waive signal toggle (`sig`, `sig[b]`, `sig[b]:0->1`, `sig[b]:1->0`).
  kFsmState = 8,       ///< Waive unreachable FSM state (`[fsm_path:]state_name`).
  kFsmTransition = 9,  ///< Waive unreachable FSM arc (`[fsm_path:]from->to`).
};

/// Structured, auditable coverage waiver / exclusion rule.
struct ExclusionRule {
  std::string id;
  ExclusionKind kind = ExclusionKind::kInstance;
  std::string scope;   ///< Scope/instance filter (exact, prefix for kInstance, or glob `*`).
  std::string target;  ///< Metric-specific target pattern.
  std::string rationale;
  std::string author;
};

/// Collection of waiver rules loaded from a JSON waiver file or built programmatically.
struct ExclusionSet {
  std::vector<ExclusionRule> rules;
};

/// Per-rule match telemetry emitted by `ApplyExclusions()`.
struct ExclusionAuditEntry {
  ExclusionRule rule;
  uint64_t matched_items = 0;
};

/// Complete audit trail of applied waivers and before/after coverage impact.
struct ExclusionAuditReport {
  double func_pct_before = 0.0;
  double func_pct_after = 0.0;
  double code_pct_before = 0.0;
  double code_pct_after = 0.0;
  uint64_t total_excluded_items = 0;
  std::vector<ExclusionAuditEntry> entries;
};

/// Unified UCIS 1.0 coverage database combining functional & RTL code coverage.
struct UnifiedCoverageDb {
  std::string test_name;
  std::vector<std::string> merged_tests;
  CoverageReport functional;
  CodeCoverageReport code;
  std::vector<ExclusionRule> applied_exclusions;
};

/// Metric scope for greedy coverage-driven test ranking.
enum class RankingScope : uint8_t {
  kCombined = 0,        ///< Rank across all functional + RTL code coverage bins.
  kFunctionalOnly = 1,  ///< Rank across IEEE §19 functional coverage bins only.
  kCodeOnly = 2,        ///< Rank across RTL code coverage bins only.
};

/// Single ranked entry produced by `RankTestsByCoverage()`.
struct RankedTestEntry {
  uint32_t rank = 0;
  std::string test_name;
  uint64_t standalone_covered = 0;
  uint64_t incremental_covered = 0;
  uint64_t cumulative_covered = 0;
  uint64_t total_bins = 0;
  double standalone_pct = 0.0;
  double incremental_pct = 0.0;
  double cumulative_pct = 0.0;
  bool redundant = false;
};

/// Output of greedy coverage-driven test ranking across N per-test UCIS databases.
struct TestRankingReport {
  uint64_t total_coverable_bins = 0;
  uint64_t achieved_covered_bins = 0;
  double achieved_pct = 0.0;
  uint32_t selected_count = 0;
  uint32_t redundant_count = 0;
  std::vector<RankedTestEntry> ranked_tests;
  std::vector<std::string> minimal_subset;
  std::vector<std::string> redundant_tests;
};

/// Recomputes per-bin, per-coverpoint, per-cross, per-instance, per-type (`merge_instances`),
/// and overall percentages on `report`, excluding waived (`excluded == true`) bins.
void RecomputeFunctionalCoverageSummaries(CoverageReport& report);

/// Reads a standalone, functional-only, or unified UCIS 1.0 XML file into `UnifiedCoverageDb`.
[[nodiscard]] Result<UnifiedCoverageDb> ReadUnifiedUcisXml(std::string_view path);

/// Writes `db` (functional + code coverage + optional exclusion audit metadata) to UCIS 1.0 XML.
[[nodiscard]] Status WriteUnifiedUcisXml(const UnifiedCoverageDb& db, std::string_view path);

/// Deterministically merges one or more `UnifiedCoverageDb` instances via union aggregation.
[[nodiscard]] Result<UnifiedCoverageDb> MergeUnifiedUcis(std::span<const UnifiedCoverageDb> inputs);

/// Reads, merges, optionally applies `exclusions`, and optionally writes `output_path`.
[[nodiscard]] Result<UnifiedCoverageDb> MergeUnifiedUcisFiles(
    const std::vector<std::string>& input_paths, std::string_view output_path = {},
    const ExclusionSet* exclusions = nullptr);

/// Parses a structured JSON exclusion waiver file (`svpp.cov_exclusions/1`).
[[nodiscard]] Result<ExclusionSet> ParseExclusionJson(std::string_view json_text);

/// Loads and parses a structured JSON exclusion waiver file from disk.
[[nodiscard]] Result<ExclusionSet> LoadExclusionFile(std::string_view path);

/// Applies all waiver rules in `exclusions` to `db`, recomputes percentages, and returns an audit.
[[nodiscard]] ExclusionAuditReport ApplyExclusions(UnifiedCoverageDb& db,
                                                   const ExclusionSet& exclusions);

/// Greedy marginal-gain test ranking across N per-test coverage databases.
[[nodiscard]] TestRankingReport RankTestsByCoverage(std::span<const UnifiedCoverageDb> tests,
                                                    RankingScope scope = RankingScope::kCombined,
                                                    const ExclusionSet* exclusions = nullptr);

/// Loads N UCIS XML files and computes their greedy coverage-driven test ranking.
[[nodiscard]] Result<TestRankingReport> RankUcisFilesByCoverage(
    const std::vector<std::string>& input_paths, RankingScope scope = RankingScope::kCombined,
    const ExclusionSet* exclusions = nullptr);

/// Formats a human-readable coverage exclusion audit report.
[[nodiscard]] std::string FormatExclusionAuditText(const ExclusionAuditReport& audit);

/// Formats a deterministic JSON coverage exclusion audit report.
[[nodiscard]] std::string FormatExclusionAuditJson(const ExclusionAuditReport& audit);

/// Formats a human-readable greedy test ranking table.
[[nodiscard]] std::string FormatRankingReportText(const TestRankingReport& report);

/// Formats a deterministic JSON greedy test ranking report (`svpp.cov_rank/1`).
[[nodiscard]] std::string FormatRankingReportJson(const TestRankingReport& report);

}  // namespace svpp::sim
