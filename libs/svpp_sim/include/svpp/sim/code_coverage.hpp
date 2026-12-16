// =============================================================================
// svpp/sim/code_coverage.hpp — RTL Code Coverage Engine (Line/Branch/Toggle/FSM)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `CodeCoverageCollector` instruments an immutable `svpp::ir::SimDesign` at
// construction/attachment time to build the exact static universe of coverable
// RTL items, then records runtime hits lock-free via atomic counters:
//
//   SimDesign (static walk) ──► Coverable Universe:
//                                 ├── Line Coverage   (`file:line` executable stmts)
//                                 ├── Branch Coverage (`if`/`else`, `case*` arms, `?:`)
//                                 ├── Toggle Coverage (per-bit 0->1 and 1->0, ignoring X/Z)
//                                 └── FSM Coverage    (auto-detected enum/localparam FSMs)
//
//   Kernel runtime hooks ─────► Lock-free atomic hit updates (TSan-clean in parallel mode)
//   BuildReport() ────────────► Structured `CodeCoverageReport`
//                                 ├── FormatCodeCoverageSummaryText() (CLI table)
//                                 ├── FormatCodeCoverageJson()        (Studio Coverage Panel)
//                                 └── WriteCodeCoverageUcisXml()      (Unified UCIS XML)
//
// Pure C++23 `-fno-exceptions -fno-rtti`, zero third-party XML/FC4SC deps so it
// works identically in both Full and Sim-Only (`SVPP_ENABLE_FC4SC=OFF`) builds.
// =============================================================================

#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/cov_port.hpp"

namespace svpp::sim {

/// Aggregated covered / total / percentage summary for one code coverage metric.
struct CodeCovMetricSummary {
  uint64_t covered = 0;
  uint64_t total = 0;
  double pct = 0.0;
};

/// Single executable RTL source line entry.
struct LineCovItem {
  uint32_t file_id = 0;
  std::string file;
  uint32_t line = 0;
  std::string scope;
  uint64_t hits = 0;
};

/// Single branch arm (`then`/`else`, `case` item, or ternary true/false).
struct BranchArmCov {
  uint32_t index = 0;
  std::string label;
  uint64_t hits = 0;
};

/// Single branch decision site (`if`, `case`, `casex`, `casez`, `ternary`).
struct BranchCovItem {
  uint32_t file_id = 0;
  std::string file;
  uint32_t line = 0;
  std::string scope;
  std::string kind;
  std::string condition;
  std::vector<BranchArmCov> arms;
};

/// Per-bit binary transition counts (strictly ignoring X/Z edges).
struct ToggleBitCov {
  uint32_t bit = 0;
  uint64_t rise_01 = 0;
  uint64_t fall_10 = 0;
};

/// Per-signal toggle coverage breakdown.
struct ToggleSignalCov {
  SignalId signal = SignalId::Invalid();
  std::string full_path;
  std::string scope;
  uint32_t width = 1;
  uint64_t covered_bins = 0;
  uint64_t total_bins = 0;
  double pct = 0.0;
  std::vector<ToggleBitCov> bits;
};

/// Single FSM state hit count.
struct FsmStateCov {
  uint64_t value = 0;
  std::string name;
  uint64_t hits = 0;
};

/// Single FSM state-to-state transition arc hit count.
struct FsmTransitionCov {
  uint64_t from_val = 0;
  uint64_t to_val = 0;
  std::string from_name;
  std::string to_name;
  uint64_t hits = 0;
};

/// Auto-detected FSM coverage breakdown.
struct FsmCovItem {
  SignalId signal = SignalId::Invalid();
  std::string full_path;
  std::string scope;
  std::vector<FsmStateCov> states;
  std::vector<FsmTransitionCov> transitions;
  uint64_t covered_states = 0;
  uint64_t total_states = 0;
  double state_pct = 0.0;
  uint64_t covered_transitions = 0;
  uint64_t total_transitions = 0;
  double transition_pct = 0.0;
};

/// Complete RTL code coverage report across Line, Branch, Toggle, and FSM metrics.
struct CodeCoverageReport {
  CodeCovMetricSummary line_summary;
  CodeCovMetricSummary branch_summary;
  CodeCovMetricSummary toggle_summary;
  CodeCovMetricSummary fsm_state_summary;
  CodeCovMetricSummary fsm_transition_summary;
  double overall_pct = 0.0;

  std::vector<LineCovItem> lines;
  std::vector<BranchCovItem> branches;
  std::vector<ToggleSignalCov> toggles;
  std::vector<FsmCovItem> fsms;

  // A waveform or standalone collector cannot establish the originating run's end time.
  struct RunContext {
    uint64_t ticks;
    int32_t precision_exp;
    std::string root_module;
  };
  std::optional<RunContext> run;
  void SetRunContext(const ir::SimDesign& design, uint64_t ticks);
};

/// Thread-safe RTL code coverage collector attached to `sim::Kernel`.
class CodeCoverageCollector {
 public:
  CodeCoverageCollector() = default;
  explicit CodeCoverageCollector(const ir::SimDesign& design);

  CodeCoverageCollector(const CodeCoverageCollector&) = delete;
  CodeCoverageCollector& operator=(const CodeCoverageCollector&) = delete;

  /// Analyzes `design` and initializes the static coverable item tables.
  void Attach(const ir::SimDesign& design);

  /// Resets all runtime hit counters back to zero while keeping static metadata.
  void Reset() noexcept;

  /// Captures initial known FSM states at time 0 after elaboration.
  void RecordInitialState(const StateBuffer& state) noexcept;

  /// Records a hit on executable statement source location `loc`.
  void RecordLineHit(SourceLoc loc) noexcept;

  /// Records a hit on branch site `ir_node` (`IrStmt*` or `IrExpr*`) arm `arm_index`.
  void RecordBranchHit(const void* ir_node, uint32_t arm_index) noexcept;

  /// Records toggle transitions (0->1, 1->0) and FSM state/transition hits for `sig`.
  void RecordSignalChange(SignalId sig, const Logic4& old_val, const Logic4& new_val) noexcept;

  /// Builds a deterministic, sorted `CodeCoverageReport`.
  [[nodiscard]] CodeCoverageReport BuildReport() const;

 private:
  struct LineMeta {
    uint32_t file_id = 0;
    uint32_t line = 0;
    std::string scope;
    size_t counter_idx = 0;
  };

  struct BranchArmMeta {
    uint32_t index = 0;
    std::string label;
    size_t counter_idx = 0;
  };

  struct BranchMeta {
    uint32_t file_id = 0;
    uint32_t line = 0;
    std::string scope;
    std::string kind;
    std::string condition;
    std::vector<BranchArmMeta> arms;
  };

  struct ToggleMeta {
    SignalId signal = SignalId::Invalid();
    std::string full_path;
    std::string scope;
    uint32_t width = 0;
    size_t rise_base_idx = 0;
    size_t fall_base_idx = 0;
  };

  struct FsmStateMeta {
    uint64_t value = 0;
    std::string name;
    size_t counter_idx = 0;
  };

  struct FsmTransMeta {
    uint64_t from_val = 0;
    uint64_t to_val = 0;
    std::string from_name;
    std::string to_name;
    size_t counter_idx = 0;
  };

  struct FsmMeta {
    SignalId signal = SignalId::Invalid();
    std::string full_path;
    std::string scope;
    std::vector<FsmStateMeta> states;
    std::unordered_map<uint64_t, size_t> state_idx_by_val;
    std::vector<FsmTransMeta> transitions;
    std::unordered_map<uint64_t, size_t> trans_idx_by_key;
  };

  [[nodiscard]] size_t AllocCounter();
  void RegisterLineSite(SourceLoc loc, std::string_view scope_path);
  void RegisterExprBranches(const ir::IrExpr& expr, std::string_view scope_path);
  void RegisterStmtRecursive(const ir::IrStmt& stmt, std::string_view scope_path);
  void DetectFsms(const ir::SimDesign& design);
  [[nodiscard]] std::string ResolveFileName(uint32_t file_id) const;

  std::unordered_map<uint32_t, std::string> file_paths_;
  std::deque<std::atomic<uint64_t>> counters_;

  std::vector<LineMeta> lines_;
  std::unordered_map<uint64_t, size_t> line_by_key_;

  std::vector<BranchMeta> branches_;
  std::unordered_map<const void*, size_t> branch_by_ptr_;

  std::vector<ToggleMeta> toggles_;
  std::vector<int32_t> toggle_idx_by_sig_;

  std::vector<FsmMeta> fsms_;
  std::vector<int32_t> fsm_idx_by_sig_;
};

/// Renders a clean human-readable RTL code coverage summary table + uncovered holes.
[[nodiscard]] std::string FormatCodeCoverageSummaryText(const CodeCoverageReport& report);

/// Renders a deterministic structured JSON report (`svpp.code_cov/1`) for Studio & tooling.
[[nodiscard]] std::string FormatCodeCoverageJson(const CodeCoverageReport& report);

/// Renders the UCIS XML `<statementCoverage>`/`<branchCoverage>`/`<toggleCoverage>`/`<fsmCoverage>`
/// fragment for embedding inside a Unified UCIS XML document.
[[nodiscard]] std::string FormatCodeCoverageUcisFragment(const CodeCoverageReport& report);

/// Writes a standalone or unified UCIS 1.0 XML file merging `code_report` with optional
/// functional `func_report` (works in both Full and Sim-Only builds).
[[nodiscard]] Status WriteCodeCoverageUcisXml(const CodeCoverageReport& code_report,
                                              std::string_view path,
                                              const CoverageReport* func_report = nullptr);

}  // namespace svpp::sim
