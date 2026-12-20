// =============================================================================
// svpp/sim/code_coverage.hpp — RTL Code Coverage Engine (Line/Branch/Cond/MC-DC/Toggle/FSM)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `CodeCoverageCollector` instruments an immutable `svpp::ir::SimDesign` at
// construction/attachment time to build the exact static universe of coverable
// RTL items, then records runtime hits lock-free via atomic counters:
//
//   SimDesign (static walk) ──► Coverable Universe (per-instance + per-module):
//                                 ├── Line Coverage      (`scope:file:line` executable stmts)
//                                 ├── Branch Coverage    (`if`/`else`, `case*` arms, `?:`, loops)
//                                 ├── Condition & MC/DC  (atomic booleans + independence pairs)
//                                 ├── 4-State Toggle     (0->1, 1->0 + configurable X/Z tracking)
//                                 └── FSM Coverage       (auto-detected enum/localparam FSMs)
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

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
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

/// Configuration options for `CodeCoverageCollector`.
struct CodeCoverageOptions {
  /// When true (default), toggle coverage counts strictly binary 0->1 and 1->0
  /// transitions (X/Z edges are recorded as 4-state telemetry without polluting 0->1 / 1->0).
  /// When false, 4-state X/Z transition bins (to_x, from_x, to_z, from_z) are also included
  /// in toggle coverage percentage calculations.
  bool strict_2state_toggle = true;
};

/// Aggregated covered / total / excluded / percentage summary for one code coverage metric.
struct CodeCovMetricSummary {
  uint64_t covered = 0;
  uint64_t total = 0;
  uint64_t excluded = 0;
  double pct = 0.0;
};

/// Single executable RTL source line entry (per-instance with module attribution).
struct LineCovItem {
  uint32_t file_id = 0;
  std::string file;
  uint32_t line = 0;
  std::string scope;
  std::string module_name;
  uint64_t hits = 0;
  bool excluded = false;
  std::string exclusion_id;
  std::string exclusion_rationale;
  std::string exclusion_author;
};

/// Single branch arm (`then`/`else`, `case` item, ternary true/false, or loop enter/exit).
struct BranchArmCov {
  uint32_t index = 0;
  std::string label;
  uint64_t hits = 0;
  bool excluded = false;
  std::string exclusion_id;
  std::string exclusion_rationale;
  std::string exclusion_author;
};

/// Single branch decision site (`if`, `case`, `casex`, `casez`, `ternary`, `for`, `while`,
/// `repeat`).
struct BranchCovItem {
  uint32_t file_id = 0;
  std::string file;
  uint32_t line = 0;
  std::string scope;
  std::string module_name;
  std::string kind;
  std::string condition;
  std::vector<BranchArmCov> arms;
};

/// Single atomic boolean condition inside a decision expression (Condition + MC/DC).
struct ConditionAtomCov {
  uint32_t index = 0;
  std::string expr;
  uint64_t true_hits = 0;
  uint64_t false_hits = 0;
  bool mcdc_covered = false;
  uint32_t mcdc_pair_row_a = 0;
  uint32_t mcdc_pair_row_b = 0;
  bool excluded = false;
  std::string exclusion_id;
  std::string exclusion_rationale;
  std::string exclusion_author;
};

/// Observed truth-table row `(bits, mask) -> decision` for exact MC/DC & cross-seed UCIS union.
struct ConditionEvalRow {
  uint32_t bits = 0;      ///< Bit `i` = evaluated truth value (`0` or `1`) of atom `i`.
  uint32_t mask = 0;      ///< Bit `i` = `1` if atom `i` was known/evaluated (not X/Z/masked).
  bool decision = false;  ///< Evaluated boolean outcome of the enclosing decision expression.
  uint64_t hits = 0;      ///< Number of times this exact `(bits, mask, decision)` vector occurred.
};

/// Single decision expression instrumented for Condition Coverage and MC/DC.
struct ConditionCovItem {
  uint32_t file_id = 0;
  std::string file;
  uint32_t line = 0;
  std::string scope;
  std::string module_name;
  std::string kind;
  std::string expr;
  std::vector<ConditionAtomCov> atoms;
  std::vector<ConditionEvalRow> eval_rows;
  uint64_t covered_cond_bins = 0;
  uint64_t total_cond_bins = 0;
  double cond_pct = 0.0;
  uint64_t covered_mcdc_atoms = 0;
  uint64_t total_mcdc_atoms = 0;
  double mcdc_pct = 0.0;
};

/// Per-bit 4-state toggle transition counts (`0->1`, `1->0`, plus X/Z transition telemetry).
struct ToggleBitCov {
  uint32_t bit = 0;
  uint64_t rise_01 = 0;
  uint64_t fall_10 = 0;
  uint64_t to_x = 0;
  uint64_t from_x = 0;
  uint64_t to_z = 0;
  uint64_t from_z = 0;
  bool excluded_01 = false;
  bool excluded_10 = false;
  std::string exclusion_id;
  std::string exclusion_rationale;
  std::string exclusion_author;
};

/// Per-signal toggle coverage breakdown.
struct ToggleSignalCov {
  SignalId signal = SignalId::Invalid();
  std::string full_path;
  std::string scope;
  std::string module_name;
  uint32_t width = 1;
  uint64_t covered_bins = 0;
  uint64_t total_bins = 0;
  uint64_t excluded_bins = 0;
  double pct = 0.0;
  std::vector<ToggleBitCov> bits;
};

/// Single FSM state hit count.
struct FsmStateCov {
  uint64_t value = 0;
  std::string name;
  uint64_t hits = 0;
  bool excluded = false;
  std::string exclusion_id;
  std::string exclusion_rationale;
  std::string exclusion_author;
};

/// Single FSM state-to-state transition arc hit count.
struct FsmTransitionCov {
  uint64_t from_val = 0;
  uint64_t to_val = 0;
  std::string from_name;
  std::string to_name;
  uint64_t hits = 0;
  bool excluded = false;
  std::string exclusion_id;
  std::string exclusion_rationale;
  std::string exclusion_author;
};

/// Auto-detected FSM coverage breakdown.
struct FsmCovItem {
  SignalId signal = SignalId::Invalid();
  std::string full_path;
  std::string scope;
  std::string module_name;
  std::vector<FsmStateCov> states;
  std::vector<FsmTransitionCov> transitions;
  uint64_t covered_states = 0;
  uint64_t total_states = 0;
  uint64_t excluded_states = 0;
  double state_pct = 0.0;
  uint64_t covered_transitions = 0;
  uint64_t total_transitions = 0;
  uint64_t excluded_transitions = 0;
  double transition_pct = 0.0;
};

/// Per-module union-aggregated code coverage summary across all instances of `module_name`.
struct ModuleCodeCovSummary {
  std::string module_name;
  uint32_t instance_count = 0;
  CodeCovMetricSummary line_summary;
  CodeCovMetricSummary branch_summary;
  CodeCovMetricSummary condition_summary;
  CodeCovMetricSummary mcdc_summary;
  CodeCovMetricSummary toggle_summary;
  CodeCovMetricSummary fsm_state_summary;
  CodeCovMetricSummary fsm_transition_summary;
  double overall_pct = 0.0;
};

/// Complete RTL code coverage report across Line, Branch, Condition, MC/DC, Toggle, and FSM.
struct CodeCoverageReport {
  bool strict_2state_toggle = true;
  CodeCovMetricSummary line_summary;
  CodeCovMetricSummary branch_summary;
  CodeCovMetricSummary condition_summary;
  CodeCovMetricSummary mcdc_summary;
  CodeCovMetricSummary toggle_summary;
  CodeCovMetricSummary fsm_state_summary;
  CodeCovMetricSummary fsm_transition_summary;
  double overall_pct = 0.0;

  std::vector<LineCovItem> lines;
  std::vector<BranchCovItem> branches;
  std::vector<ConditionCovItem> conditions;
  std::vector<ToggleSignalCov> toggles;
  std::vector<FsmCovItem> fsms;
  std::vector<ModuleCodeCovSummary> modules;

  // A waveform or standalone collector cannot establish the originating run's end time.
  struct RunContext {
    uint64_t ticks;
    int32_t precision_exp;
    std::string root_module;
  };
  std::optional<RunContext> run;
  void SetRunContext(const ir::SimDesign& design, uint64_t ticks);
};

/// Runtime descriptor for one atomic condition inside a tracked decision expression.
struct ConditionAtomRef {
  const ir::IrExpr* expr = nullptr;
  bool is_pure = true;
};

/// Recomputes Condition coverage, MC/DC independence pairs, per-module rollups, and all
/// top-level summaries on `report` (used by `BuildReport()`, UCIS merge, and exclusion waivers).
void RecomputeCodeCoverageSummaries(CodeCoverageReport& report);

/// Evaluates MC/DC independence pairs on `item.eval_rows` and updates `item.atoms` / percentages.
void ComputeMcdcCoverage(ConditionCovItem& item);

/// Thread-safe RTL code coverage collector attached to `sim::Kernel`.
class CodeCoverageCollector {
 public:
  static constexpr uint32_t kMaxMcdcAtoms = 12u;
  static constexpr size_t kCondRowTableSlots = 64u;

  CodeCoverageCollector() = default;
  explicit CodeCoverageCollector(const ir::SimDesign& design, CodeCoverageOptions options = {});

  CodeCoverageCollector(const CodeCoverageCollector&) = delete;
  CodeCoverageCollector& operator=(const CodeCoverageCollector&) = delete;

  /// Analyzes `design` and initializes the static coverable item tables.
  void Attach(const ir::SimDesign& design, CodeCoverageOptions options = {});

  /// Resets all runtime hit counters back to zero while keeping static metadata.
  void Reset() noexcept;

  /// Captures initial known FSM states at time 0 after elaboration.
  void RecordInitialState(const StateBuffer& state) noexcept;

  /// Records a hit on executable statement source location `loc` attributed to `scope`.
  void RecordLineHit(ScopeId scope, SourceLoc loc) noexcept;

  /// Backward-compatible line hit overload (credits first matching `(file, line)` site).
  void RecordLineHit(SourceLoc loc) noexcept;

  /// Records a hit on branch site `ir_node` (`IrStmt*` or `IrExpr*`) arm `arm_index`.
  void RecordBranchHit(const void* ir_node, uint32_t arm_index) noexcept;

  /// Returns the registered atomic sub-expressions for a decision `cond_expr`, or empty span.
  [[nodiscard]] std::span<const ConditionAtomRef> GetConditionAtoms(
      const ir::IrExpr* cond_expr) const noexcept;

  /// Records one truth-table observation `(bits, mask) -> decision` for decision `cond_expr`.
  void RecordConditionEval(const ir::IrExpr* cond_expr, uint32_t bits, uint32_t mask,
                           bool decision) noexcept;

  /// Records 4-state toggle transitions and FSM state/transition hits for `sig`.
  void RecordSignalChange(SignalId sig, const Logic4& old_val, const Logic4& new_val) noexcept;

  /// Builds a deterministic, sorted `CodeCoverageReport`.
  [[nodiscard]] CodeCoverageReport BuildReport() const;

  [[nodiscard]] const CodeCoverageOptions& Options() const noexcept { return options_; }

 private:
  struct LineSiteKey {
    uint32_t scope_raw = 0;
    uint32_t file_id = 0;
    uint32_t line = 0;
    bool operator==(const LineSiteKey&) const noexcept = default;
  };
  struct LineSiteKeyHash {
    size_t operator()(const LineSiteKey& k) const noexcept {
      const uint64_t a = (static_cast<uint64_t>(k.scope_raw) << 32u) | k.file_id;
      const uint64_t b = static_cast<uint64_t>(k.line) * 0x9E37'79B9'7F4A'7C15ULL;
      return static_cast<size_t>(a ^ (b + 0x9E37'79B9ULL + (a << 6u) + (a >> 2u)));
    }
  };

  struct LineMeta {
    uint32_t file_id = 0;
    uint32_t line = 0;
    std::string scope;
    std::string module_name;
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
    std::string module_name;
    std::string kind;
    std::string condition;
    std::vector<BranchArmMeta> arms;
  };

  struct CondRowSlot {
    std::atomic<uint64_t> key{0u};
    std::atomic<uint64_t> count{0u};
  };

  struct ConditionAtomMeta {
    std::string expr;
    size_t true_counter_idx = 0;
    size_t false_counter_idx = 0;
  };

  struct ConditionSiteMeta {
    uint32_t file_id = 0;
    uint32_t line = 0;
    std::string scope;
    std::string module_name;
    std::string kind;
    std::string expr;
    std::vector<ConditionAtomRef> atom_refs;
    std::vector<ConditionAtomMeta> atoms;
    std::array<CondRowSlot, kCondRowTableSlots> row_table{};
    mutable std::mutex overflow_mu;
    std::unordered_map<uint64_t, uint64_t> overflow_rows;
  };

  struct ToggleMeta {
    SignalId signal = SignalId::Invalid();
    std::string full_path;
    std::string scope;
    std::string module_name;
    uint32_t width = 0;
    size_t rise_base_idx = 0;
    size_t fall_base_idx = 0;
    size_t to_x_base_idx = 0;
    size_t from_x_base_idx = 0;
    size_t to_z_base_idx = 0;
    size_t from_z_base_idx = 0;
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
    std::string module_name;
    std::vector<FsmStateMeta> states;
    std::unordered_map<uint64_t, size_t> state_idx_by_val;
    std::vector<FsmTransMeta> transitions;
    std::unordered_map<uint64_t, size_t> trans_idx_by_key;
  };

  [[nodiscard]] size_t AllocCounter();
  void RegisterLineSite(ScopeId scope_id, SourceLoc loc, std::string_view scope_path,
                        std::string_view module_name);
  void RegisterConditionSite(const ir::SimDesign& design, const ir::IrExpr& expr,
                             std::string_view scope_path, std::string_view module_name,
                             std::string_view kind, std::string_view expr_text);
  void RegisterExprBranches(const ir::SimDesign& design, const ir::IrExpr& expr,
                            std::string_view scope_path, std::string_view module_name);
  void RegisterStmtRecursive(const ir::SimDesign& design, const ir::IrStmt& stmt, ScopeId scope_id,
                             std::string_view scope_path, std::string_view module_name);
  void DetectFsms(const ir::SimDesign& design);
  [[nodiscard]] std::string ResolveFileName(uint32_t file_id) const;

  CodeCoverageOptions options_{};
  std::unordered_map<uint32_t, std::string> file_paths_;
  std::deque<std::atomic<uint64_t>> counters_;

  std::vector<LineMeta> lines_;
  std::unordered_map<LineSiteKey, size_t, LineSiteKeyHash> line_by_scope_key_;
  std::unordered_map<uint64_t, size_t> line_by_key_;

  std::vector<BranchMeta> branches_;
  std::unordered_map<const void*, size_t> branch_by_ptr_;

  std::deque<ConditionSiteMeta> conditions_;
  std::unordered_map<const ir::IrExpr*, size_t> cond_by_ptr_;

  std::vector<ToggleMeta> toggles_;
  std::vector<int32_t> toggle_idx_by_sig_;

  std::vector<FsmMeta> fsms_;
  std::vector<int32_t> fsm_idx_by_sig_;
};

/// Renders a clean human-readable RTL code coverage summary table + uncovered holes.
[[nodiscard]] std::string FormatCodeCoverageSummaryText(const CodeCoverageReport& report);

/// Renders a deterministic structured JSON report (`svpp.code_cov/1`) for Studio & tooling.
[[nodiscard]] std::string FormatCodeCoverageJson(const CodeCoverageReport& report);

/// Renders the UCIS XML `<statementCoverage>`/`<branchCoverage>`/`<conditionCoverage>`/
/// `<toggleCoverage>`/`<fsmCoverage>` fragment for embedding inside a Unified UCIS XML document.
[[nodiscard]] std::string FormatCodeCoverageUcisFragment(const CodeCoverageReport& report);

/// Writes a standalone or unified UCIS 1.0 XML file merging `code_report` with optional
/// functional `func_report` (works in both Full and Sim-Only builds).
[[nodiscard]] Status WriteCodeCoverageUcisXml(const CodeCoverageReport& code_report,
                                              std::string_view path,
                                              const CoverageReport* func_report = nullptr);

}  // namespace svpp::sim
