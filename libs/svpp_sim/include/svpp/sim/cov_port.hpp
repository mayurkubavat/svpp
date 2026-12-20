// =============================================================================
// svpp/sim/cov_port.hpp — Pure Abstract Functional Coverage Port (IEEE 1800 §19)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_sim` compiles with `-fno-exceptions -fno-rtti` and MUST remain 100% free
// of third-party coverage headers/libraries (`fc4sc`, XML writers, `SystemC`).
//
// This header defines the strict hexagonal port (`sim::CoverageCollector`) that
// `Kernel` calls whenever SystemVerilog instantiates or samples a `covergroup`,
// queries `.get_coverage()` / `.get_inst_coverage()`, toggles `.start()`/`.stop()`,
// or executes `$set_coverage_db_name` / `$load_coverage_db`.
//
// Concrete leaf adapters (such as `libs/svpp_fc4sc`) implement this interface
// with `-fexceptions -frtti`, own an isolated per-`Kernel` `fc4sc::global`,
// catch ALL exceptions (including raw `std::string`/`const char*`) at the
// boundary, and return `svpp::Result<T>` / `svpp::Status`.
// =============================================================================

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

/// Opaque immutable hit-count snapshot owned by a `CoverageCollector` implementation
/// (enables speculative `KernelSnapshot` / `RunWhatIf` rollback without polluting coverage).
struct CoverageSnapshotData {
  virtual ~CoverageSnapshotData() = default;
};

/// Structured illegal-bin hit event emitted to `PhaseHook`, `WaveDb`, CLI, and MCP.
struct IllegalBinHit {
  uint64_t time = 0;
  std::string covergroup;
  std::string instance;
  std::string coverpoint;
  std::string bin_name;
  int64_t value = 0;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Single evaluated coverpoint (or cross `iff`) sample passed from `Kernel` to
/// `CoverageCollector::Sample()`.
struct SamplePointValue {
  std::string coverpoint_name;
  int64_t signed_val = 0;
  uint64_t unsigned_val = 0;
  bool is_signed = false;
  bool iff_pass = true;
  bool has_xz = false;
  bool is_cross = false;
  /// Full-width 4-state sampled value (used for >64-bit coverpoints and explicit X/Z bins).
  std::optional<Logic4> raw_val;
  /// Per-bin `iff` guard results parallel to `CoverpointIR::bins` (or `CrossIR::bins`); empty = all
  /// pass.
  std::vector<uint8_t> bin_iff_pass;
};

/// Structured summary of one bin for JSON/CLI/MCP/CDG reporting.
struct CoverageBinSummary {
  std::string name;
  uint64_t hits = 0;
  uint32_t at_least = 1;
  bool is_illegal = false;
  bool is_ignore = false;
  bool is_transition = false;
  bool excluded = false;
  std::string exclusion_id;
  std::string exclusion_rationale;
  std::string exclusion_author;
  std::vector<std::pair<int64_t, int64_t>> intervals;
  std::vector<std::string> sequences;
};

/// Structured summary of one coverpoint.
struct CoverpointSummary {
  std::string name;
  double coverage_pct = 0.0;
  uint32_t weight = 1;
  uint32_t covered_bins = 0;
  uint32_t total_bins = 0;
  uint32_t excluded_bins = 0;
  std::vector<CoverageBinSummary> bins;
};

/// Structured summary of one cross.
struct CrossSummary {
  std::string name;
  double coverage_pct = 0.0;
  uint32_t weight = 1;
  uint32_t covered_bins = 0;
  uint32_t total_bins = 0;
  uint32_t excluded_bins = 0;
  std::vector<CoverageBinSummary> bins;
};

/// Structured summary of one covergroup instance.
struct CovergroupSummary {
  std::string type_name;
  std::string inst_name;
  double inst_coverage_pct = 0.0;
  double type_coverage_pct = 0.0;
  uint32_t weight = 1;
  uint32_t goal = 100;
  bool per_instance = false;
  bool merge_instances = false;
  uint32_t at_least = 1;
  uint32_t auto_bin_max = 64;
  std::vector<CoverpointSummary> coverpoints;
  std::vector<CrossSummary> crosses;
};

/// Complete coverage report emitted by `CoverageCollector::BuildReport()`.
struct CoverageReport {
  double total_coverage_pct = 0.0;
  std::vector<CovergroupSummary> covergroups;
  std::vector<IllegalBinHit> illegal_hits;
};

/// Pure abstract `noexcept` functional coverage port injected into `sim::Kernel`.
class CoverageCollector {
 public:
  virtual ~CoverageCollector() = default;

  /// Registers a covergroup type definition before instantiation.
  [[nodiscard]] virtual Status RegisterCovergroup(const ir::CovergroupIR& cg) noexcept = 0;

  /// Creates a new covergroup instance and returns its 1-based runtime handle (`0` = null).
  [[nodiscard]] virtual Result<uint32_t> Instantiate(std::string_view type_name,
                                                     std::string_view inst_name) noexcept = 0;

  /// Samples all coverpoints and crosses of `inst_id`, returning any `illegal_bins` hit.
  [[nodiscard]] virtual Result<std::vector<IllegalBinHit>> Sample(
      uint32_t inst_id, uint64_t sim_time, std::span<const SamplePointValue> values) noexcept = 0;

  /// Resumes sampling on covergroup instance `inst_id` (IEEE 1800 §19.8 `start()`).
  virtual void Start(uint32_t inst_id) noexcept = 0;

  /// Pauses sampling on covergroup instance `inst_id` (IEEE 1800 §19.8 `stop()`).
  virtual void Stop(uint32_t inst_id) noexcept = 0;

  /// Renames covergroup instance `inst_id` (IEEE 1800 §19.8 `set_inst_name()`).
  [[nodiscard]] virtual Status SetInstName(uint32_t inst_id, std::string_view inst_name) noexcept {
    (void)inst_id;
    (void)inst_name;
    return OkStatus();
  }

  /// Returns instance coverage percentage `[0.0, 100.0]` (`cg.get_inst_coverage()`).
  [[nodiscard]] virtual double GetInstCoverage(uint32_t inst_id) const noexcept = 0;

  /// Returns merged type coverage percentage `[0.0, 100.0]` (`cg::get_coverage()`).
  [[nodiscard]] virtual double GetTypeCoverage(std::string_view type_name) const noexcept = 0;

  /// Returns weighted overall coverage percentage `[0.0, 100.0]` (`$get_coverage()`).
  [[nodiscard]] virtual double GetTotalCoverage() const noexcept = 0;

  /// Sets the default UCIS XML database path (`$set_coverage_db_name`).
  [[nodiscard]] virtual Status SetDbName(std::string_view path) noexcept = 0;

  /// Saves coverage database in UCIS XML format to `path` (or configured default path).
  [[nodiscard]] virtual Status SaveUcis(std::string_view path) const noexcept = 0;

  /// Loads and merges hit counts from a UCIS XML file (`$load_coverage_db`).
  [[nodiscard]] virtual Result<uint64_t> LoadUcis(std::string_view path) noexcept = 0;

  /// Builds a complete structured report of all covergroups, bins, crosses, and illegal hits.
  [[nodiscard]] virtual CoverageReport BuildReport() const noexcept = 0;

  /// Captures lightweight in-memory hit counts for `KernelSnapshot` / `RunWhatIf`.
  [[nodiscard]] virtual std::shared_ptr<const CoverageSnapshotData> CaptureSnapshot()
      const noexcept = 0;

  /// Restores hit counts from a previously captured snapshot.
  virtual void RestoreSnapshot(
      const std::shared_ptr<const CoverageSnapshotData>& snap) noexcept = 0;
};

}  // namespace svpp::sim
