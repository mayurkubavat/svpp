// =============================================================================
// svpp/sim/ucis_db.hpp — Unified UCIS Merging, Exclusion Waivers & Test Ranking
// =============================================================================

/// @file ucis_db.hpp
/// @brief Unified Accellera UCIS 1.0 coverage database I/O, deterministic
///        cross-seed merging, auditable exclusion waivers, and greedy
///        coverage-driven test ranking.
///
/// Covers both IEEE 1800-2023 §19 functional coverage and RTL code coverage
/// (Line, Branch, Condition, MC/DC, 4-State Toggle, and FSM) in pure C++23 with
/// `-fno-exceptions -fno-rtti`. MC/DC truth-table rows (`<evalRow>`) are
/// unioned across seeds before re-running `ComputeMcdcCoverage()`, so
/// complementary seeds unlock exact cross-seed MC/DC independence pairs.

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

struct AssertionStats;

/// @brief Per-assertion SVA coverage metrics stored in UCIS 1.0 XML (`<assertionCoverage>`).
struct AssertionCovItem {
  std::string label;            ///< Assertion label or synthesized identifier.
  std::string kind;             ///< Directive kind (`"assert"`, `"assume"`, `"cover"`, `"expect"`).
  bool is_concurrent = false;   ///< True for concurrent SVA assertions.
  uint64_t attempts = 0;        ///< Total evaluation attempts initiated.
  uint64_t pass_count = 0;      ///< Total non-vacuous passes.
  uint64_t vacuous_count = 0;   ///< Total vacuous passes.
  uint64_t fail_count = 0;      ///< Total failures.
  uint64_t cover_count = 0;     ///< Total cover property/sequence hits.
  uint64_t disabled_count = 0;  ///< Total disabled evaluations.
  uint64_t killed_count = 0;    ///< Total killed evaluations.
};

/// @brief Aggregated SVA assertion coverage summary across all items in `UnifiedCoverageDb`.
struct AssertionCovSummary {
  uint64_t total_assertions = 0;    ///< Total assertions/covers tracked.
  uint64_t covered_assertions = 0;  ///< Assertions with non-zero pass or cover hits.
  uint64_t total_attempts = 0;      ///< Sum of attempts across all assertions.
  uint64_t total_passes = 0;        ///< Sum of non-vacuous passes.
  uint64_t total_vacuous = 0;       ///< Sum of vacuous passes.
  uint64_t total_fails = 0;         ///< Sum of failures.
  uint64_t total_covers = 0;        ///< Sum of cover hits.
  double pct = 0.0;                 ///< Percentage of assertions covered in `[0.0, 100.0]`.
};

/// @brief Target domain of a coverage exclusion / waiver rule.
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

/// @brief Structured, auditable coverage waiver / exclusion rule.
struct ExclusionRule {
  std::string id;                                 ///< Unique waiver identifier for audit tracking.
  ExclusionKind kind = ExclusionKind::kInstance;  ///< Target metric domain.
  std::string scope;      ///< Scope/instance filter (exact, prefix for `kInstance`, or glob `*`).
  std::string target;     ///< Metric-specific target pattern.
  std::string rationale;  ///< Engineering justification for the waiver.
  std::string author;     ///< Reviewer or engineer authoring the waiver.
};

/// @brief Collection of waiver rules loaded from a JSON waiver file or built programmatically.
struct ExclusionSet {
  std::vector<ExclusionRule> rules;  ///< Ordered list of exclusion rules.
};

/// @brief Per-rule match telemetry emitted by `ApplyExclusions()`.
struct ExclusionAuditEntry {
  ExclusionRule rule;          ///< Copy of the evaluated exclusion rule.
  uint64_t matched_items = 0;  ///< Number of coverage items/bins waived by `rule`.
};

/// @brief Complete audit trail of applied waivers and before/after coverage impact.
struct ExclusionAuditReport {
  double func_pct_before = 0.0;       ///< Functional coverage percentage prior to exclusions.
  double func_pct_after = 0.0;        ///< Functional coverage percentage after exclusions.
  double code_pct_before = 0.0;       ///< Code coverage percentage prior to exclusions.
  double code_pct_after = 0.0;        ///< Code coverage percentage after exclusions.
  uint64_t total_excluded_items = 0;  ///< Total items/bins marked excluded across all rules.
  std::vector<ExclusionAuditEntry> entries;  ///< Per-rule match counts and metadata.
};

/// @brief Unified UCIS 1.0 coverage database combining functional, RTL code, and SVA coverage.
struct UnifiedCoverageDb {
  std::string test_name;                     ///< Primary test name for this database.
  std::vector<std::string> merged_tests;     ///< Contributing test names after union merges.
  CoverageReport functional;                 ///< IEEE 1800 §19 functional coverage payload.
  CodeCoverageReport code;                   ///< RTL code coverage payload.
  std::vector<AssertionCovItem> assertions;  ///< Per-assertion SVA coverage payload.
  AssertionCovSummary assertion_summary;     ///< Aggregated SVA assertion coverage summary.
  std::vector<ExclusionRule>
      applied_exclusions;  ///< Audit log of waivers applied to this database.
};

/// @brief Metric scope for greedy coverage-driven test ranking.
enum class RankingScope : uint8_t {
  kCombined = 0,        ///< Rank across all functional + RTL code coverage bins.
  kFunctionalOnly = 1,  ///< Rank across IEEE §19 functional coverage bins only.
  kCodeOnly = 2,        ///< Rank across RTL code coverage bins only.
};

/// @brief Single ranked test entry produced by `RankTestsByCoverage()`.
struct RankedTestEntry {
  uint32_t rank = 0;                 ///< 1-based greedy selection rank (`0` if unranked).
  std::string test_name;             ///< Test identifier.
  uint64_t standalone_covered = 0;   ///< Bins covered by this test alone.
  uint64_t incremental_covered = 0;  ///< Newly covered bins contributed over higher-ranked tests.
  uint64_t cumulative_covered = 0;   ///< Cumulative union of covered bins through this rank.
  uint64_t total_bins = 0;           ///< Total coverable non-excluded bins in the ranking scope.
  double standalone_pct = 0.0;       ///< Standalone coverage percentage `[0.0, 100.0]`.
  double incremental_pct = 0.0;      ///< Incremental marginal coverage gain percentage.
  double cumulative_pct = 0.0;       ///< Cumulative coverage percentage `[0.0, 100.0]`.
  bool redundant = false;            ///< True when `incremental_covered == 0`.
};

/// @brief Output of greedy coverage-driven test ranking across N per-test UCIS databases.
struct TestRankingReport {
  uint64_t total_coverable_bins = 0;   ///< Total coverable bins across the merged universe.
  uint64_t achieved_covered_bins = 0;  ///< Total bins covered by the full test suite.
  double achieved_pct = 0.0;           ///< Achieved union coverage percentage `[0.0, 100.0]`.
  uint32_t selected_count = 0;         ///< Number of non-redundant tests in the minimal subset.
  uint32_t redundant_count = 0;        ///< Number of redundant tests contributing zero new bins.
  std::vector<RankedTestEntry> ranked_tests;  ///< Full ranked list of tests in selection order.
  std::vector<std::string> minimal_subset;   ///< Names of tests required to achieve `achieved_pct`.
  std::vector<std::string> redundant_tests;  ///< Names of redundant tests.
};

/// @brief Recomputes per-bin, per-coverpoint, per-cross, per-instance, per-type
///        (`merge_instances`), and overall percentages on @p report, excluding waived
///        (`excluded == true`) bins.
/// @param report Functional coverage report to update in place.
void RecomputeFunctionalCoverageSummaries(CoverageReport& report);

/// @brief Recomputes aggregated SVA assertion coverage summary counters and percentage on @p db.
/// @param db Unified coverage database whose `assertion_summary` will be updated in place.
void RecomputeAssertionCoverageSummary(UnifiedCoverageDb& db);

/// @brief Populates `db.assertions` and `db.assertion_summary` from simulation `AssertionStats`.
/// @param db Unified coverage database to update in place.
/// @param stats Per-assertion simulation statistics emitted by `Kernel::Run()`.
void PopulateAssertionCoverageFromStats(UnifiedCoverageDb& db,
                                        std::span<const AssertionStats> stats);

/// @brief Renders a UCIS 1.0 XML `<assertionCoverage>` fragment for @p assertions.
/// @param assertions Span of assertion coverage items to serialize.
/// @return XML fragment string (empty when @p assertions is empty).
[[nodiscard]] std::string FormatAssertionCoverageUcisFragment(
    std::span<const AssertionCovItem> assertions);

/// @brief Formats a human-readable SVA assertion coverage summary table for @p db.
/// @param db Unified coverage database containing SVA assertion coverage entries.
/// @return Multi-line text summary report.
[[nodiscard]] std::string FormatAssertionCoverageSummaryText(const UnifiedCoverageDb& db);

/// @brief Formats a deterministic JSON SVA assertion coverage report for @p db.
/// @param db Unified coverage database containing SVA assertion coverage entries.
/// @return JSON-encoded SVA assertion coverage summary and per-assertion array.
[[nodiscard]] std::string FormatAssertionCoverageJson(const UnifiedCoverageDb& db);

/// @brief Reads a standalone, functional-only, or unified UCIS 1.0 XML file into
///        `UnifiedCoverageDb`.
/// @param path Source UCIS XML file path.
/// @return Parsed `UnifiedCoverageDb`, or an I/O / XML parse error.
[[nodiscard]] Result<UnifiedCoverageDb> ReadUnifiedUcisXml(std::string_view path);

/// @brief Writes @p db (functional + code coverage + optional exclusion audit metadata) to UCIS
///        1.0 XML.
/// @param db Unified coverage database to serialize.
/// @param path Destination UCIS XML file path.
/// @return `OkStatus()` on success, or an I/O error.
[[nodiscard]] Status WriteUnifiedUcisXml(const UnifiedCoverageDb& db, std::string_view path);

/// @brief Deterministically merges one or more `UnifiedCoverageDb` instances via union aggregation.
/// @param inputs Span of input coverage databases to merge.
/// @return Merged `UnifiedCoverageDb`, or an error if @p inputs is empty.
[[nodiscard]] Result<UnifiedCoverageDb> MergeUnifiedUcis(std::span<const UnifiedCoverageDb> inputs);

/// @brief Reads, merges, optionally applies @p exclusions, and optionally writes @p output_path.
/// @param input_paths List of input UCIS XML file paths.
/// @param output_path Optional destination UCIS XML file path (empty skips writing).
/// @param exclusions Optional exclusion waiver set to apply after merging (may be `nullptr`).
/// @return Merged `UnifiedCoverageDb`, or an I/O / parse error.
[[nodiscard]] Result<UnifiedCoverageDb> MergeUnifiedUcisFiles(
    const std::vector<std::string>& input_paths, std::string_view output_path = {},
    const ExclusionSet* exclusions = nullptr);

/// @brief Parses a structured JSON exclusion waiver document (`svpp.cov_exclusions/1`).
/// @param json_text Raw JSON text containing waiver rules.
/// @return Parsed `ExclusionSet`, or a parse error.
[[nodiscard]] Result<ExclusionSet> ParseExclusionJson(std::string_view json_text);

/// @brief Loads and parses a structured JSON exclusion waiver file from disk.
/// @param path Filesystem path to the JSON waiver file.
/// @return Parsed `ExclusionSet`, or an I/O / parse error.
[[nodiscard]] Result<ExclusionSet> LoadExclusionFile(std::string_view path);

/// @brief Applies all waiver rules in @p exclusions to @p db, recomputes percentages, and returns
///        an audit trail.
/// @param db Unified coverage database to mutate in place.
/// @param exclusions Waiver rules to apply.
/// @return `ExclusionAuditReport` detailing per-rule matches and coverage delta.
[[nodiscard]] ExclusionAuditReport ApplyExclusions(UnifiedCoverageDb& db,
                                                   const ExclusionSet& exclusions);

/// @brief Computes greedy marginal-gain test ranking across N per-test coverage databases.
/// @param tests Per-test `UnifiedCoverageDb` entries to rank.
/// @param scope Metric scope (`kCombined`, `kFunctionalOnly`, or `kCodeOnly`).
/// @param exclusions Optional waiver set applied before ranking (may be `nullptr`).
/// @return `TestRankingReport` containing the minimal subset and redundant tests.
[[nodiscard]] TestRankingReport RankTestsByCoverage(std::span<const UnifiedCoverageDb> tests,
                                                    RankingScope scope = RankingScope::kCombined,
                                                    const ExclusionSet* exclusions = nullptr);

/// @brief Loads N UCIS XML files and computes their greedy coverage-driven test ranking.
/// @param input_paths List of per-test UCIS XML file paths.
/// @param scope Metric scope (`kCombined`, `kFunctionalOnly`, or `kCodeOnly`).
/// @param exclusions Optional waiver set applied before ranking (may be `nullptr`).
/// @return `TestRankingReport` on success, or an I/O / parse error.
[[nodiscard]] Result<TestRankingReport> RankUcisFilesByCoverage(
    const std::vector<std::string>& input_paths, RankingScope scope = RankingScope::kCombined,
    const ExclusionSet* exclusions = nullptr);

/// @brief Formats a human-readable coverage exclusion audit report.
/// @param audit Audit report returned by `ApplyExclusions()`.
/// @return Multi-line text audit report.
[[nodiscard]] std::string FormatExclusionAuditText(const ExclusionAuditReport& audit);

/// @brief Formats a deterministic JSON coverage exclusion audit report.
/// @param audit Audit report returned by `ApplyExclusions()`.
/// @return JSON-formatted string.
[[nodiscard]] std::string FormatExclusionAuditJson(const ExclusionAuditReport& audit);

/// @brief Formats a human-readable greedy test ranking table.
/// @param report Test ranking report returned by `RankTestsByCoverage()`.
/// @return Multi-line text ranking table.
[[nodiscard]] std::string FormatRankingReportText(const TestRankingReport& report);

/// @brief Formats a deterministic JSON greedy test ranking report (`svpp.cov_rank/1`).
/// @param report Test ranking report returned by `RankTestsByCoverage()`.
/// @return JSON-formatted string.
[[nodiscard]] std::string FormatRankingReportJson(const TestRankingReport& report);

}  // namespace svpp::sim
