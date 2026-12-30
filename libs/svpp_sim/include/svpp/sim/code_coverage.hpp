// =============================================================================
// svpp/sim/code_coverage.hpp — RTL Code Coverage Engine (Line/Branch/Cond/MC-DC/Toggle/FSM)
// =============================================================================

/// @file code_coverage.hpp
/// @brief Thread-safe RTL code coverage collector (`svpp::sim::CodeCoverageCollector`),
///        structured report models (`svpp::sim::CodeCoverageReport`), MC/DC evaluation,
///        and text/JSON/UCIS XML formatters.
///
/// `CodeCoverageCollector` statically inspects an immutable `svpp::ir::SimDesign`
/// at attachment time to build the exact coverable universe across Line, Branch,
/// Condition, MC/DC, 4-State Toggle, and auto-detected FSM metrics, then records
/// runtime hits lock-free via atomic counters. Compiles cleanly under C++23 with
/// `-fno-exceptions -fno-rtti` and zero external XML or functional-coverage
/// dependencies.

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

/// @brief Configuration options for `CodeCoverageCollector`.
struct CodeCoverageOptions {
  /// @brief When true (default), toggle coverage counts strictly binary `0->1` and `1->0`
  ///        transitions (`X`/`Z` edges are recorded as telemetry without affecting percentage).
  ///        When false, 4-state `X`/`Z` transition bins (`to_x`, `from_x`, `to_z`, `from_z`)
  ///        are also included in toggle coverage percentage calculations.
  bool strict_2state_toggle = true;
};

/// @brief Aggregated covered, total, excluded, and percentage summary for one code coverage metric.
struct CodeCovMetricSummary {
  uint64_t covered = 0;   ///< Number of covered non-excluded items/bins.
  uint64_t total = 0;     ///< Total number of non-excluded coverable items/bins.
  uint64_t excluded = 0;  ///< Number of waived/excluded items/bins.
  double pct = 0.0;       ///< Coverage percentage in `[0.0, 100.0]`.
};

/// @brief Single executable RTL source line entry (per-instance with module attribution).
struct LineCovItem {
  uint32_t file_id = 0;             ///< Source file identifier in `SimDesign`.
  std::string file;                 ///< Resolved source file path.
  uint32_t line = 0;                ///< 1-based source line number.
  std::string scope;                ///< Hierarchical instance scope path.
  std::string module_name;          ///< Enclosing module definition name.
  uint64_t hits = 0;                ///< Total execution hit count.
  bool excluded = false;            ///< True if excluded by a coverage waiver rule.
  std::string exclusion_id;         ///< Waiver rule identifier (when `excluded` is true).
  std::string exclusion_rationale;  ///< Waiver justification text.
  std::string exclusion_author;     ///< Author of the applied waiver rule.
};

/// @brief Single branch arm (`then`/`else`, `case` item, ternary true/false, or loop enter/exit).
struct BranchArmCov {
  uint32_t index = 0;        ///< Zero-based arm index within the parent decision site.
  std::string label;         ///< Human-readable arm label (e.g., `"then"`, `"else"`, `"default"`).
  uint64_t hits = 0;         ///< Number of times this branch arm executed.
  bool excluded = false;     ///< True if excluded by a coverage waiver rule.
  std::string exclusion_id;  ///< Waiver rule identifier.
  std::string exclusion_rationale;  ///< Waiver justification text.
  std::string exclusion_author;     ///< Author of the applied waiver rule.
};

/// @brief Single branch decision site (`if`, `case`, `casex`, `casez`, `ternary`, `for`, `while`,
///        `repeat`).
struct BranchCovItem {
  uint32_t file_id = 0;            ///< Source file identifier in `SimDesign`.
  std::string file;                ///< Resolved source file path.
  uint32_t line = 0;               ///< 1-based source line number.
  std::string scope;               ///< Hierarchical instance scope path.
  std::string module_name;         ///< Enclosing module definition name.
  std::string kind;                ///< Decision statement/expression kind (`"if"`, `"case"`, etc.).
  std::string condition;           ///< Pretty-printed decision condition text.
  std::vector<BranchArmCov> arms;  ///< Per-arm hit and exclusion records.
};

/// @brief Single atomic boolean condition inside a decision expression (Condition + MC/DC).
struct ConditionAtomCov {
  uint32_t index = 0;               ///< Zero-based atom index within the parent decision.
  std::string expr;                 ///< Pretty-printed atomic boolean sub-expression.
  uint64_t true_hits = 0;           ///< Count of evaluations where this atom was `1`.
  uint64_t false_hits = 0;          ///< Count of evaluations where this atom was `0`.
  bool mcdc_covered = false;        ///< True when a valid MC/DC independence pair was observed.
  uint32_t mcdc_pair_row_a = 0;     ///< Index into `eval_rows` for the first MC/DC witness row.
  uint32_t mcdc_pair_row_b = 0;     ///< Index into `eval_rows` for the second MC/DC witness row.
  bool excluded = false;            ///< True if excluded by a coverage waiver rule.
  std::string exclusion_id;         ///< Waiver rule identifier.
  std::string exclusion_rationale;  ///< Waiver justification text.
  std::string exclusion_author;     ///< Author of the applied waiver rule.
};

/// @brief Observed truth-table row `(bits, mask) -> decision` for exact MC/DC and cross-seed
///        UCIS union aggregation.
struct ConditionEvalRow {
  uint32_t bits = 0;      ///< Bit `i` = evaluated truth value (`0` or `1`) of atom `i`.
  uint32_t mask = 0;      ///< Bit `i` = `1` if atom `i` was known/evaluated (not X/Z/masked).
  bool decision = false;  ///< Evaluated boolean outcome of the enclosing decision expression.
  uint64_t hits = 0;      ///< Number of times this exact `(bits, mask, decision)` vector occurred.
};

/// @brief Single decision expression instrumented for Condition Coverage and MC/DC.
struct ConditionCovItem {
  uint32_t file_id = 0;                 ///< Source file identifier in `SimDesign`.
  std::string file;                     ///< Resolved source file path.
  uint32_t line = 0;                    ///< 1-based source line number.
  std::string scope;                    ///< Hierarchical instance scope path.
  std::string module_name;              ///< Enclosing module definition name.
  std::string kind;                     ///< Enclosing construct kind (`"if"`, `"ternary"`, etc.).
  std::string expr;                     ///< Pretty-printed full decision expression.
  std::vector<ConditionAtomCov> atoms;  ///< Per-atom condition and MC/DC coverage state.
  std::vector<ConditionEvalRow> eval_rows;  ///< Observed truth-table evaluation rows.
  uint64_t covered_cond_bins = 0;           ///< Covered atomic true/false condition bins.
  uint64_t total_cond_bins = 0;             ///< Total non-excluded atomic condition bins.
  double cond_pct = 0.0;                    ///< Condition coverage percentage in `[0.0, 100.0]`.
  uint64_t covered_mcdc_atoms = 0;          ///< Number of atoms with a valid MC/DC pair.
  uint64_t total_mcdc_atoms = 0;            ///< Total non-excluded atoms eligible for MC/DC.
  double mcdc_pct = 0.0;                    ///< MC/DC coverage percentage in `[0.0, 100.0]`.
};

/// @brief Per-bit 4-state toggle transition counts (`0->1`, `1->0`, plus `X`/`Z` transition
///        telemetry).
struct ToggleBitCov {
  uint32_t bit = 0;                 ///< Zero-based bit index within the signal.
  uint64_t rise_01 = 0;             ///< Count of `0 -> 1` transitions.
  uint64_t fall_10 = 0;             ///< Count of `1 -> 0` transitions.
  uint64_t to_x = 0;                ///< Count of transitions into `X`.
  uint64_t from_x = 0;              ///< Count of transitions out of `X`.
  uint64_t to_z = 0;                ///< Count of transitions into `Z`.
  uint64_t from_z = 0;              ///< Count of transitions out of `Z`.
  bool excluded_01 = false;         ///< True if the `0 -> 1` bin is waived.
  bool excluded_10 = false;         ///< True if the `1 -> 0` bin is waived.
  std::string exclusion_id;         ///< Waiver rule identifier.
  std::string exclusion_rationale;  ///< Waiver justification text.
  std::string exclusion_author;     ///< Author of the applied waiver rule.
};

/// @brief Per-signal toggle coverage breakdown.
struct ToggleSignalCov {
  SignalId signal = SignalId::Invalid();  ///< Runtime signal identifier.
  std::string full_path;                  ///< Full hierarchical signal path.
  std::string scope;                      ///< Enclosing instance scope path.
  std::string module_name;                ///< Enclosing module definition name.
  uint32_t width = 1;                     ///< Signal bit-width.
  uint64_t covered_bins = 0;              ///< Covered non-excluded toggle bins across all bits.
  uint64_t total_bins = 0;                ///< Total non-excluded toggle bins across all bits.
  uint64_t excluded_bins = 0;             ///< Total excluded toggle bins across all bits.
  double pct = 0.0;                       ///< Toggle coverage percentage in `[0.0, 100.0]`.
  std::vector<ToggleBitCov> bits;         ///< Per-bit transition records.
};

/// @brief Single FSM state hit count.
struct FsmStateCov {
  uint64_t value = 0;               ///< Encoded integer value of the FSM state.
  std::string name;                 ///< Symbolic enum or `localparam` state name.
  uint64_t hits = 0;                ///< Number of times this state was entered or observed.
  bool excluded = false;            ///< True if excluded by a coverage waiver rule.
  std::string exclusion_id;         ///< Waiver rule identifier.
  std::string exclusion_rationale;  ///< Waiver justification text.
  std::string exclusion_author;     ///< Author of the applied waiver rule.
};

/// @brief Single FSM state-to-state transition arc hit count.
struct FsmTransitionCov {
  uint64_t from_val = 0;            ///< Encoded source state value.
  uint64_t to_val = 0;              ///< Encoded destination state value.
  std::string from_name;            ///< Symbolic source state name.
  std::string to_name;              ///< Symbolic destination state name.
  uint64_t hits = 0;                ///< Number of times this transition occurred.
  bool excluded = false;            ///< True if excluded by a coverage waiver rule.
  std::string exclusion_id;         ///< Waiver rule identifier.
  std::string exclusion_rationale;  ///< Waiver justification text.
  std::string exclusion_author;     ///< Author of the applied waiver rule.
};

/// @brief Auto-detected FSM coverage breakdown.
struct FsmCovItem {
  SignalId signal = SignalId::Invalid();      ///< Runtime signal ID of the state register.
  std::string full_path;                      ///< Full hierarchical path of the state register.
  std::string scope;                          ///< Enclosing instance scope path.
  std::string module_name;                    ///< Enclosing module definition name.
  std::vector<FsmStateCov> states;            ///< Per-state hit records.
  std::vector<FsmTransitionCov> transitions;  ///< Per-transition arc hit records.
  uint64_t covered_states = 0;                ///< Count of covered non-excluded states.
  uint64_t total_states = 0;                  ///< Total non-excluded states.
  uint64_t excluded_states = 0;               ///< Count of excluded states.
  double state_pct = 0.0;                     ///< State coverage percentage in `[0.0, 100.0]`.
  uint64_t covered_transitions = 0;           ///< Count of covered non-excluded transition arcs.
  uint64_t total_transitions = 0;             ///< Total non-excluded transition arcs.
  uint64_t excluded_transitions = 0;          ///< Count of excluded transition arcs.
  double transition_pct = 0.0;                ///< Transition coverage percentage in `[0.0, 100.0]`.
};

/// @brief Per-module union-aggregated code coverage summary across all instances of `module_name`.
struct ModuleCodeCovSummary {
  std::string module_name;                      ///< Module definition name.
  uint32_t instance_count = 0;                  ///< Number of elaborated instances aggregated.
  CodeCovMetricSummary line_summary;            ///< Union-aggregated line coverage summary.
  CodeCovMetricSummary branch_summary;          ///< Union-aggregated branch coverage summary.
  CodeCovMetricSummary condition_summary;       ///< Union-aggregated condition coverage summary.
  CodeCovMetricSummary mcdc_summary;            ///< Union-aggregated MC/DC coverage summary.
  CodeCovMetricSummary toggle_summary;          ///< Union-aggregated toggle coverage summary.
  CodeCovMetricSummary fsm_state_summary;       ///< Union-aggregated FSM state summary.
  CodeCovMetricSummary fsm_transition_summary;  ///< Union-aggregated FSM transition summary.
  double overall_pct = 0.0;                     ///< Combined unweighted metric average percentage.
};

/// @brief Complete RTL code coverage report across Line, Branch, Condition, MC/DC, Toggle, and FSM.
struct CodeCoverageReport {
  bool strict_2state_toggle = true;             ///< Toggle mode active when report was computed.
  CodeCovMetricSummary line_summary;            ///< Design-wide line coverage summary.
  CodeCovMetricSummary branch_summary;          ///< Design-wide branch coverage summary.
  CodeCovMetricSummary condition_summary;       ///< Design-wide condition coverage summary.
  CodeCovMetricSummary mcdc_summary;            ///< Design-wide MC/DC coverage summary.
  CodeCovMetricSummary toggle_summary;          ///< Design-wide toggle coverage summary.
  CodeCovMetricSummary fsm_state_summary;       ///< Design-wide FSM state coverage summary.
  CodeCovMetricSummary fsm_transition_summary;  ///< Design-wide FSM transition coverage summary.
  double overall_pct = 0.0;                     ///< Design-wide combined coverage percentage.

  std::vector<LineCovItem> lines;             ///< Per-instance executable line records.
  std::vector<BranchCovItem> branches;        ///< Per-instance branch decision records.
  std::vector<ConditionCovItem> conditions;   ///< Per-instance condition and MC/DC records.
  std::vector<ToggleSignalCov> toggles;       ///< Per-signal toggle records.
  std::vector<FsmCovItem> fsms;               ///< Auto-detected FSM records.
  std::vector<ModuleCodeCovSummary> modules;  ///< Per-module union-aggregated rollups.

  /// @brief Optional originating simulation run context (omitted when unavailable, e.g. from
  ///        standalone or waveform-only collectors).
  struct RunContext {
    uint64_t ticks;           ///< Final simulation time in simulator precision ticks.
    int32_t precision_exp;    ///< Base-10 time precision exponent (e.g., `-9` for 1 ns).
    std::string root_module;  ///< Top-level elaborated root module name.
  };

  std::optional<RunContext> run;  ///< Originating simulation run metadata, if known.

  /// @brief Populates `run` from @p design and the final simulation timestamp @p ticks.
  /// @param design Elaborated simulation design providing precision and root module metadata.
  /// @param ticks Final simulation timestamp in simulator precision ticks.
  void SetRunContext(const ir::SimDesign& design, uint64_t ticks);
};

/// @brief Runtime descriptor for one atomic condition inside a tracked decision expression.
struct ConditionAtomRef {
  const ir::IrExpr* expr = nullptr;  ///< Non-owning pointer to the atomic IR expression node.
  bool is_pure = true;               ///< True if evaluating `expr` has no side effects.
};

/// @brief Recomputes Condition coverage, MC/DC independence pairs, per-module rollups, and all
///        top-level summaries on @p report.
///
/// Used by `CodeCoverageCollector::BuildReport()`, UCIS merging, and exclusion waiver application.
/// @param report Code coverage report to recompute in place.
void RecomputeCodeCoverageSummaries(CodeCoverageReport& report);

/// @brief Evaluates MC/DC independence pairs on `item.eval_rows` and updates `item.atoms` and
///        condition/MC-DC summary percentages.
/// @param item Condition coverage item to update in place.
void ComputeMcdcCoverage(ConditionCovItem& item);

/// @brief Thread-safe RTL code coverage collector attached to `sim::Kernel`.
class CodeCoverageCollector {
 public:
  /// @brief Maximum number of atomic boolean conditions tracked per decision for MC/DC.
  static constexpr uint32_t kMaxMcdcAtoms = 12u;
  /// @brief Number of lock-free open-addressed slots per decision for truth-table rows.
  static constexpr size_t kCondRowTableSlots = 64u;

  /// @brief Default constructor creating an unattached collector.
  CodeCoverageCollector() = default;

  /// @brief Constructs a collector and immediately attaches it to @p design.
  /// @param design Immutable elaborated simulation design to instrument.
  /// @param options Collector configuration options.
  explicit CodeCoverageCollector(const ir::SimDesign& design, CodeCoverageOptions options = {});

  /// @brief Deleted copy constructor (owns non-copyable atomic counter storage).
  CodeCoverageCollector(const CodeCoverageCollector&) = delete;

  /// @brief Deleted copy assignment operator.
  CodeCoverageCollector& operator=(const CodeCoverageCollector&) = delete;

  /// @brief Analyzes @p design and initializes the static coverable item tables.
  /// @param design Immutable elaborated simulation design to instrument.
  /// @param options Collector configuration options.
  void Attach(const ir::SimDesign& design, CodeCoverageOptions options = {});

  /// @brief Resets all runtime hit counters back to zero while keeping static metadata.
  void Reset() noexcept;

  /// @brief Captures initial known FSM states at time 0 after elaboration.
  /// @param state Initial elaborated simulation state buffer.
  void RecordInitialState(const StateBuffer& state) noexcept;

  /// @brief Records a hit on executable statement source location @p loc attributed to @p scope.
  /// @param scope Instance scope executing the statement.
  /// @param loc Source file/line location of the statement.
  void RecordLineHit(ScopeId scope, SourceLoc loc) noexcept;

  /// @brief Backward-compatible line hit overload crediting the first matching `(file, line)` site.
  /// @param loc Source file/line location of the statement.
  void RecordLineHit(SourceLoc loc) noexcept;

  /// @brief Records a hit on branch site @p ir_node (`IrStmt*` or `IrExpr*`) arm @p arm_index
  ///        attributed to instance scope @p scope.
  /// @param scope Instance scope executing the branch.
  /// @param ir_node Pointer to the instrumented IR statement or expression node.
  /// @param arm_index Zero-based branch arm index taken at runtime.
  void RecordBranchHit(ScopeId scope, const void* ir_node, uint32_t arm_index) noexcept;

  /// @brief Backward-compatible overload crediting the first matching @p ir_node site.
  /// @param ir_node Pointer to the instrumented IR statement or expression node.
  /// @param arm_index Zero-based branch arm index taken at runtime.
  void RecordBranchHit(const void* ir_node, uint32_t arm_index) noexcept;

  /// @brief Returns the registered atomic sub-expressions for decision @p cond_expr in @p scope.
  /// @param scope Instance scope evaluating the decision.
  /// @param cond_expr Pointer to the decision IR expression node.
  /// @return Span of registered `ConditionAtomRef` descriptors, or an empty span if untracked.
  [[nodiscard]] std::span<const ConditionAtomRef> GetConditionAtoms(
      ScopeId scope, const ir::IrExpr* cond_expr) const noexcept;

  /// @brief Backward-compatible overload returning atoms for the first matching @p cond_expr.
  /// @param cond_expr Pointer to the decision IR expression node.
  /// @return Span of registered `ConditionAtomRef` descriptors, or an empty span if untracked.
  [[nodiscard]] std::span<const ConditionAtomRef> GetConditionAtoms(
      const ir::IrExpr* cond_expr) const noexcept;

  /// @brief Records one truth-table observation `(bits, mask) -> decision` for @p cond_expr in
  ///        @p scope.
  /// @param scope Instance scope evaluating the decision.
  /// @param cond_expr Pointer to the decision IR expression node.
  /// @param bits Bitmask of evaluated boolean truth values for each atom.
  /// @param mask Bitmask indicating which atoms were known/evaluated (not X/Z/short-circuited).
  /// @param decision Boolean outcome of the enclosing decision expression.
  void RecordConditionEval(ScopeId scope, const ir::IrExpr* cond_expr, uint32_t bits, uint32_t mask,
                           bool decision) noexcept;

  /// @brief Backward-compatible overload recording a truth-table observation for @p cond_expr.
  /// @param cond_expr Pointer to the decision IR expression node.
  /// @param bits Bitmask of evaluated boolean truth values for each atom.
  /// @param mask Bitmask indicating which atoms were known/evaluated (not X/Z/short-circuited).
  /// @param decision Boolean outcome of the enclosing decision expression.
  void RecordConditionEval(const ir::IrExpr* cond_expr, uint32_t bits, uint32_t mask,
                           bool decision) noexcept;

  /// @brief Records 4-state toggle transitions and FSM state/transition hits for @p sig.
  /// @param sig Signal identifier whose value changed.
  /// @param old_val Previous 4-state value of @p sig.
  /// @param new_val New 4-state value of @p sig.
  void RecordSignalChange(SignalId sig, const Logic4& old_val, const Logic4& new_val) noexcept;

  /// @brief Builds a deterministic, sorted `CodeCoverageReport` from current counters.
  /// @return Populated `CodeCoverageReport`.
  [[nodiscard]] CodeCoverageReport BuildReport() const;

  /// @brief Returns the active collector configuration options.
  /// @return Const reference to `CodeCoverageOptions`.
  [[nodiscard]] const CodeCoverageOptions& Options() const noexcept { return options_; }

 private:
  struct CovSiteKey {
    uint32_t scope_raw = 0;
    const void* ptr = nullptr;
    bool operator==(const CovSiteKey&) const noexcept = default;
  };
  struct CovSiteKeyHash {
    size_t operator()(const CovSiteKey& k) const noexcept {
      const uint64_t a = static_cast<uint64_t>(k.scope_raw) * 0x9E37'79B9'7F4A'7C15ULL;
      const uint64_t b = reinterpret_cast<std::uintptr_t>(k.ptr);
      return static_cast<size_t>(a ^ (b + 0x9E37'79B9ULL + (a << 6u) + (a >> 2u)));
    }
  };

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
  void RegisterConditionSite(const ir::SimDesign& design, const ir::IrExpr& expr, ScopeId scope_id,
                             std::string_view scope_path, std::string_view module_name,
                             std::string_view kind, std::string_view expr_text,
                             std::span<const SignalId> sig_map = {});
  void RegisterExprBranches(const ir::SimDesign& design, const ir::IrExpr& expr, ScopeId scope_id,
                            std::string_view scope_path, std::string_view module_name,
                            std::span<const SignalId> sig_map = {});
  void RegisterStmtRecursive(const ir::SimDesign& design, const ir::IrStmt& stmt, ScopeId scope_id,
                             std::string_view scope_path, std::string_view module_name,
                             std::span<const SignalId> sig_map = {});
  void DetectFsms(const ir::SimDesign& design);
  [[nodiscard]] std::string ResolveFileName(uint32_t file_id) const;

  CodeCoverageOptions options_{};
  std::unordered_map<uint32_t, std::string> file_paths_;
  std::deque<std::atomic<uint64_t>> counters_;

  std::vector<LineMeta> lines_;
  std::unordered_map<LineSiteKey, size_t, LineSiteKeyHash> line_by_scope_key_;
  std::unordered_map<uint64_t, size_t> line_by_key_;

  std::vector<BranchMeta> branches_;
  std::unordered_map<CovSiteKey, size_t, CovSiteKeyHash> branch_by_ptr_;
  std::unordered_map<const void*, size_t> branch_by_raw_ptr_;

  std::deque<ConditionSiteMeta> conditions_;
  std::unordered_map<CovSiteKey, size_t, CovSiteKeyHash> cond_by_ptr_;
  std::unordered_map<const ir::IrExpr*, size_t> cond_by_raw_ptr_;

  std::vector<ToggleMeta> toggles_;
  std::vector<int32_t> toggle_idx_by_sig_;

  std::vector<FsmMeta> fsms_;
  std::vector<int32_t> fsm_idx_by_sig_;
};

/// @brief Renders a human-readable RTL code coverage summary table and uncovered holes.
/// @param report Code coverage report to format.
/// @return Formatted multi-line summary text.
[[nodiscard]] std::string FormatCodeCoverageSummaryText(const CodeCoverageReport& report);

/// @brief Renders a deterministic structured JSON report (`svpp.code_cov/1`) for UI and tooling.
/// @param report Code coverage report to serialize.
/// @return JSON-encoded coverage report string.
[[nodiscard]] std::string FormatCodeCoverageJson(const CodeCoverageReport& report);

/// @brief Renders the UCIS XML `<statementCoverage>`, `<branchCoverage>`, `<conditionCoverage>`,
///        `<toggleCoverage>`, and `<fsmCoverage>` fragment for embedding in a unified UCIS file.
/// @param report Code coverage report to serialize.
/// @return XML fragment string.
[[nodiscard]] std::string FormatCodeCoverageUcisFragment(const CodeCoverageReport& report);

/// @brief Writes a standalone or unified UCIS 1.0 XML file merging @p code_report with an
///        optional functional @p func_report.
/// @param code_report RTL code coverage report to write.
/// @param path Destination filesystem path for the UCIS XML file.
/// @param func_report Optional IEEE 1800 §19 functional coverage report to merge alongside code
///                    coverage (may be `nullptr`).
/// @return `OkStatus()` on success, or an I/O error status.
[[nodiscard]] Status WriteCodeCoverageUcisXml(const CodeCoverageReport& code_report,
                                              std::string_view path,
                                              const CoverageReport* func_report = nullptr);

}  // namespace svpp::sim
