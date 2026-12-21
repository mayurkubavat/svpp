// =============================================================================
// svpp/sim/cov_port.hpp — Pure Abstract Functional Coverage Port (IEEE 1800 §19)
// =============================================================================

/// @file cov_port.hpp
/// @brief Pure abstract IEEE 1800 §19 functional coverage port
///        (`svpp::sim::CoverageCollector`) and its structured sample/report types.
///
/// `svpp_sim` compiles with `-fno-exceptions -fno-rtti` and remains free of
/// third-party functional coverage and XML library headers. This header defines
/// the strict hexagonal port that `Kernel` invokes whenever SystemVerilog
/// instantiates or samples a `covergroup`, queries `.get_coverage()` /
/// `.get_inst_coverage()`, toggles `.start()` / `.stop()`, or executes
/// `$set_coverage_db_name` / `$load_coverage_db`. Concrete leaf adapters
/// implement this interface, catch all exceptions at the boundary, and return
/// `svpp::Result<T>` / `svpp::Status`.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/cov.hpp"

namespace svpp::sim {

/// @brief Opaque immutable hit-count snapshot owned by a `CoverageCollector` implementation.
///
/// Enables speculative `KernelSnapshot` and rollback workflows without polluting
/// live coverage counters.
struct CoverageSnapshotData {
  /// @brief Virtual destructor.
  virtual ~CoverageSnapshotData() = default;
};

/// @brief Structured illegal-bin hit event emitted to `PhaseHook`, waveform databases, CLI, and
///        diagnostics.
struct IllegalBinHit {
  uint64_t time = 0;                     ///< Simulation timestamp of the illegal-bin sample.
  std::string covergroup;                ///< Covergroup type name.
  std::string instance;                  ///< Covergroup instance name.
  std::string coverpoint;                ///< Coverpoint or cross name.
  std::string bin_name;                  ///< Name of the matched `illegal_bins` bin.
  int64_t value = 0;                     ///< Sampled integer value that triggered the illegal bin.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the sampling call or coverpoint.
};

/// @brief Single evaluated coverpoint (or cross `iff`) sample passed from `Kernel` to
///        `CoverageCollector::Sample()`.
struct SamplePointValue {
  std::string coverpoint_name;  ///< Target coverpoint or cross name.
  int64_t signed_val = 0;       ///< Signed 64-bit interpretation of the sampled expression.
  uint64_t unsigned_val = 0;    ///< Unsigned 64-bit interpretation of the sampled expression.
  bool is_signed = false;       ///< True if the sampled expression is signed.
  bool iff_pass = true;         ///< Result of the coverpoint or cross `iff` guard expression.
  bool has_xz = false;          ///< True if the sampled value contains any `X` or `Z` bits.
  bool is_cross = false;        ///< True when this entry carries a cross `iff` guard sample.
  /// @brief Full-width 4-state sampled value (used for >64-bit coverpoints and explicit X/Z bins).
  std::optional<Logic4> raw_val;
  /// @brief Per-bin `iff` guard results parallel to `CoverpointIR::bins` (or `CrossIR::bins`);
  ///        empty means all bin guards passed.
  std::vector<uint8_t> bin_iff_pass;
};

/// @brief Structured summary of one functional coverage bin for JSON, CLI, and reporting.
struct CoverageBinSummary {
  std::string name;                                    ///< Bin name.
  uint64_t hits = 0;                                   ///< Total observed hit count.
  uint32_t at_least = 1;                               ///< Minimum hit count required for coverage.
  bool is_illegal = false;                             ///< True if declared as `illegal_bins`.
  bool is_ignore = false;                              ///< True if declared as `ignore_bins`.
  bool is_transition = false;                          ///< True if declared as a transition bin.
  bool excluded = false;                               ///< True if waived by an exclusion rule.
  std::string exclusion_id;                            ///< Waiver rule identifier.
  std::string exclusion_rationale;                     ///< Waiver justification text.
  std::string exclusion_author;                        ///< Author of the applied waiver rule.
  std::vector<std::pair<int64_t, int64_t>> intervals;  ///< Value intervals covered by this bin.
  std::vector<std::string> sequences;                  ///< Transition sequence strings (if any).
};

/// @brief Structured summary of one coverpoint.
struct CoverpointSummary {
  std::string name;                      ///< Coverpoint name.
  double coverage_pct = 0.0;             ///< Coverpoint coverage percentage in `[0.0, 100.0]`.
  uint32_t weight = 1;                   ///< Coverpoint weighting factor.
  uint32_t covered_bins = 0;             ///< Number of covered non-excluded bins.
  uint32_t total_bins = 0;               ///< Total number of non-excluded coverable bins.
  uint32_t excluded_bins = 0;            ///< Number of excluded bins.
  std::vector<CoverageBinSummary> bins;  ///< Detailed per-bin summaries.
};

/// @brief Structured summary of one cross.
struct CrossSummary {
  std::string name;                      ///< Cross name.
  double coverage_pct = 0.0;             ///< Cross coverage percentage in `[0.0, 100.0]`.
  uint32_t weight = 1;                   ///< Cross weighting factor.
  uint32_t covered_bins = 0;             ///< Number of covered non-excluded cross bins.
  uint32_t total_bins = 0;               ///< Total number of non-excluded coverable cross bins.
  uint32_t excluded_bins = 0;            ///< Number of excluded cross bins.
  std::vector<CoverageBinSummary> bins;  ///< Detailed per-bin cross summaries.
};

/// @brief Structured summary of one covergroup instance.
struct CovergroupSummary {
  std::string type_name;           ///< Covergroup type name.
  std::string inst_name;           ///< Covergroup instance name.
  double inst_coverage_pct = 0.0;  ///< Per-instance coverage percentage `[0.0, 100.0]`.
  double type_coverage_pct = 0.0;  ///< Merged type coverage percentage `[0.0, 100.0]`.
  uint32_t weight = 1;             ///< Covergroup weighting factor.
  uint32_t goal = 100;             ///< Target coverage goal percentage.
  bool per_instance = false;       ///< True if `option.per_instance` is enabled.
  bool merge_instances = false;    ///< True if `type_option.merge_instances` is enabled.
  uint32_t at_least = 1;           ///< Default bin `at_least` threshold.
  uint32_t auto_bin_max = 64;      ///< Default `auto_bin_max` setting.
  std::vector<CoverpointSummary> coverpoints;  ///< Per-coverpoint summaries.
  std::vector<CrossSummary> crosses;           ///< Per-cross summaries.
};

/// @brief Complete functional coverage report emitted by `CoverageCollector::BuildReport()`.
struct CoverageReport {
  double total_coverage_pct = 0.0;  ///< Weighted overall coverage percentage `[0.0, 100.0]`.
  std::vector<CovergroupSummary> covergroups;  ///< Summaries for all instantiated covergroups.
  std::vector<IllegalBinHit> illegal_hits;     ///< All recorded `illegal_bins` violations.
};

/// @brief Pure abstract `noexcept` functional coverage port injected into `sim::Kernel`.
class CoverageCollector {
 public:
  /// @brief Virtual destructor.
  virtual ~CoverageCollector() = default;

  /// @brief Registers a covergroup type definition before instantiation.
  /// @param cg Elaborated covergroup IR definition.
  /// @return `OkStatus()` on success, or an error status on invalid covergroup IR.
  [[nodiscard]] virtual Status RegisterCovergroup(const ir::CovergroupIR& cg) noexcept = 0;

  /// @brief Creates a new covergroup instance and returns its 1-based runtime handle (`0` = null).
  /// @param type_name Registered covergroup type name.
  /// @param inst_name Instance name assigned to the new covergroup instance.
  /// @return 1-based runtime instance handle, or an error status if @p type_name is unknown.
  [[nodiscard]] virtual Result<uint32_t> Instantiate(std::string_view type_name,
                                                     std::string_view inst_name) noexcept = 0;

  /// @brief Samples all coverpoints and crosses of @p inst_id, returning any `illegal_bins` hits.
  /// @param inst_id 1-based covergroup instance handle.
  /// @param sim_time Current simulation timestamp.
  /// @param values Evaluated coverpoint and cross-guard sample values.
  /// @return List of `IllegalBinHit` events triggered during this sample, or an error status.
  [[nodiscard]] virtual Result<std::vector<IllegalBinHit>> Sample(
      uint32_t inst_id, uint64_t sim_time, std::span<const SamplePointValue> values) noexcept = 0;

  /// @brief Resumes sampling on covergroup instance @p inst_id (IEEE 1800 §19.8 `start()`).
  /// @param inst_id 1-based covergroup instance handle.
  virtual void Start(uint32_t inst_id) noexcept = 0;

  /// @brief Pauses sampling on covergroup instance @p inst_id (IEEE 1800 §19.8 `stop()`).
  /// @param inst_id 1-based covergroup instance handle.
  virtual void Stop(uint32_t inst_id) noexcept = 0;

  /// @brief Renames covergroup instance @p inst_id (IEEE 1800 §19.8 `set_inst_name()`).
  /// @param inst_id 1-based covergroup instance handle.
  /// @param inst_name New instance name.
  /// @return `OkStatus()` on success, or an error status if @p inst_id is invalid.
  [[nodiscard]] virtual Status SetInstName(uint32_t inst_id, std::string_view inst_name) noexcept {
    (void)inst_id;
    (void)inst_name;
    return OkStatus();
  }

  /// @brief Returns instance coverage percentage `[0.0, 100.0]` (`cg.get_inst_coverage()`).
  /// @param inst_id 1-based covergroup instance handle.
  /// @return Instance coverage percentage in `[0.0, 100.0]`.
  [[nodiscard]] virtual double GetInstCoverage(uint32_t inst_id) const noexcept = 0;

  /// @brief Returns merged type coverage percentage `[0.0, 100.0]` (`cg::get_coverage()`).
  /// @param type_name Registered covergroup type name.
  /// @return Merged type coverage percentage in `[0.0, 100.0]`.
  [[nodiscard]] virtual double GetTypeCoverage(std::string_view type_name) const noexcept = 0;

  /// @brief Returns weighted overall coverage percentage `[0.0, 100.0]` (`$get_coverage()`).
  /// @return Weighted total functional coverage percentage in `[0.0, 100.0]`.
  [[nodiscard]] virtual double GetTotalCoverage() const noexcept = 0;

  /// @brief Sets the default UCIS XML database path (`$set_coverage_db_name`).
  /// @param path Filesystem path for subsequent default database saves.
  /// @return `OkStatus()` on success, or an error status.
  [[nodiscard]] virtual Status SetDbName(std::string_view path) noexcept = 0;

  /// @brief Saves the coverage database in UCIS XML format to @p path (or the configured default).
  /// @param path Destination UCIS XML path (empty uses the path set via `SetDbName()`).
  /// @return `OkStatus()` on success, or an I/O error status.
  [[nodiscard]] virtual Status SaveUcis(std::string_view path) const noexcept = 0;

  /// @brief Loads and merges hit counts from a UCIS XML file (`$load_coverage_db`).
  /// @param path Source UCIS XML file path.
  /// @return Number of merged coverage bin records, or an I/O / parse error status.
  [[nodiscard]] virtual Result<uint64_t> LoadUcis(std::string_view path) noexcept = 0;

  /// @brief Builds a complete structured report of all covergroups, bins, crosses, and illegal
  ///        hits.
  /// @return Populated `CoverageReport`.
  [[nodiscard]] virtual CoverageReport BuildReport() const noexcept = 0;

  /// @brief Captures lightweight in-memory hit counts for `KernelSnapshot` rollback.
  /// @return Immutable shared pointer to backend-specific snapshot data.
  [[nodiscard]] virtual std::shared_ptr<const CoverageSnapshotData> CaptureSnapshot()
      const noexcept = 0;

  /// @brief Restores hit counts from a previously captured snapshot.
  /// @param snap Snapshot previously returned by `CaptureSnapshot()`.
  virtual void RestoreSnapshot(
      const std::shared_ptr<const CoverageSnapshotData>& snap) noexcept = 0;
};

}  // namespace svpp::sim
