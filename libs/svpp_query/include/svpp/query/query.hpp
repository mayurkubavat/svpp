/// @file query.hpp
/// @brief TraceIndex, speculative `what_if`, interactive ActionJournal, UI sync, and partial
///        SystemVerilog source outline analysis (`libs/svpp_query`).
///
/// `svpp_query` provides interactive debugging primitives over `WaveDb` and
/// `svpp::sim::Kernel`:
///   - `TraceIndex`: fast edge search (`FindEdge`) and first-X search (`FindFirstX`).
///   - `RunWhatIf`: speculative force/deposit exploration using `KernelSnapshot` so live
///     sessions are never mutated.
///   - `ActionJournal`: structured audit log of interactive debug commands.
///   - `SyncUiFromEvidence`: projects `EvidencePacket` results onto `UiBridge`.
///   - `AnalyzeSourceOutline`: recovering syntax/semantic source outline extraction via
///     `sv::syntax` and `sv::sema`.
///
/// Purity invariant: ZERO HTTP, ZERO sockets, and ZERO LLM SDK dependencies.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/base/vfs.hpp"
#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/ui.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

/// Interactive trace query, speculative what-if, action journal, and source outline APIs.
namespace svpp::query {

/// Edge direction filter for `TraceIndex::FindEdge`.
enum class EdgeQueryKind : uint8_t {
  kPosedge,  ///< IEEE 1800 Table 9-2 posedge on LSB (`0->1`, `0->X`, `0->Z`, `X->1`, `Z->1`).
  kNegedge,  ///< IEEE 1800 Table 9-2 negedge on LSB (`1->0`, `1->X`, `1->Z`, `X->0`, `Z->0`).
  kAnyEdge,  ///< Any value transition across the full signal width.
};

/// Result record for a matching edge returned by `TraceIndex::FindEdge`.
struct EdgeHit {
  uint64_t time = 0;       ///< Simulation timestamp of the matching transition.
  uint32_t delta = 0;      ///< Delta cycle index of the matching transition.
  std::string prev_value;  ///< Formatted signal value immediately before the edge.
  std::string new_value;   ///< Formatted signal value immediately after the edge.
};

/// Result record for the earliest X-valued transition returned by `TraceIndex::FindFirstX`.
struct FirstXHit {
  std::string path;    ///< Hierarchical path of the signal that first became X.
  uint64_t time = 0;   ///< Simulation timestamp of the first X transition.
  uint32_t delta = 0;  ///< Delta cycle index of the first X transition.
  std::string value;   ///< Formatted 4-state value containing at least one X bit.
};

/// Fast query facade over a recorded `WaveDb`.
class TraceIndex {
 public:
  /// Constructs a read-only query index over an existing waveform database.
  /// @param db Waveform database to query (must outlive this `TraceIndex`).
  explicit TraceIndex(const wavedb::WaveDb& db) noexcept : db_(db) {}

  /// Finds the first edge of `signal_path` strictly after `after_time`.
  /// @param signal_path Hierarchical signal path to search.
  /// @param kind Edge direction filter (`kPosedge`, `kNegedge`, or `kAnyEdge`).
  /// @param after_time Exclusive lower timestamp bound (`transition.time > after_time`).
  /// @return Matching `EdgeHit`, or `std::nullopt` if the signal or edge was not found.
  [[nodiscard]] std::optional<EdgeHit> FindEdge(std::string_view signal_path, EdgeQueryKind kind,
                                                uint64_t after_time = 0) const;

  /// Finds the earliest X-containing transition among all signals matching `glob_pattern`.
  /// @param glob_pattern Wildcard filter over hierarchical signal paths (`*` matches all).
  /// @return Earliest `FirstXHit`, or `std::nullopt` if no matching signal ever contains X.
  [[nodiscard]] std::optional<FirstXHit> FindFirstX(std::string_view glob_pattern = "*") const;

 private:
  const wavedb::WaveDb& db_;
};

/// One speculative signal perturbation applied during `RunWhatIf`.
struct WhatIfMutation {
  std::string signal_path;    ///< Hierarchical path of the target signal.
  std::string value_literal;  ///< SV literal or integer (e.g. `"8'h00"`, `"1'b1"`, `"42"`).
  bool is_force = true;       ///< `true` applies `force`; `false` applies `deposit`.
};

/// Per-signal end-state difference between baseline and mutated runs in `WhatIfReport`.
struct SignalDiff {
  std::string path;            ///< Hierarchical path of the diverging signal.
  std::string baseline_value;  ///< Formatted final value in the unmutated baseline run.
  std::string mutated_value;   ///< Formatted final value in the mutated speculative run.
};

/// Comparison summary produced by `RunWhatIf`.
struct WhatIfReport {
  uint64_t end_time = 0;                 ///< Final simulation time reached by the mutated run.
  std::string baseline_stdout;           ///< Captured `$display` output of the baseline run.
  std::string mutated_stdout;            ///< Captured `$display` output of the mutated run.
  std::vector<SignalDiff> signal_diffs;  ///< Signals whose final effective values diverged.
};

/// Runs a baseline vs mutated speculative simulation over `design` up to `max_time`
/// (starting from an optional `KernelSnapshot` if provided) and returns exact signal diffs.
/// @param design Compiled simulation design IR.
/// @param mutations Force/deposit perturbations applied to the mutated kernel.
/// @param max_time Optional simulation end-time cap applied to both runs.
/// @param base_snapshot Optional starting state snapshot restored onto both kernels.
/// @return `WhatIfReport` on success, or an `Error` if a signal/literal is invalid or execution
/// fails.
[[nodiscard]] Result<WhatIfReport> RunWhatIf(const ir::SimDesign& design,
                                             const std::vector<WhatIfMutation>& mutations,
                                             std::optional<uint64_t> max_time = std::nullopt,
                                             const sim::KernelSnapshot* base_snapshot = nullptr);

/// Single audit record stored in `ActionJournal`.
struct JournalEntry {
  uint64_t seq = 0;       ///< Monotonically increasing 1-based sequence number.
  uint64_t sim_time = 0;  ///< Simulation timestamp when the action was recorded.
  std::string action;     ///< Verb identifying the command (e.g. `"force"`, `"step"`).
  std::string target;     ///< Target signal path or session identifier.
  std::string detail;     ///< Supplementary detail string (e.g. value literal or delta count).
};

/// Append-only audit log of interactive session commands (`force`, `release`, `step`, `what_if`).
class ActionJournal {
 public:
  /// Appends a new journal entry.
  /// @param sim_time Simulation timestamp of the action.
  /// @param action Command verb.
  /// @param target Target signal path or session identifier.
  /// @param detail Additional human-readable context.
  void Record(uint64_t sim_time, std::string action, std::string target, std::string detail);

  /// Returns all recorded entries in chronological insertion order.
  /// @return Const reference to the entry vector.
  [[nodiscard]] const std::vector<JournalEntry>& Entries() const noexcept { return entries_; }

  /// Serializes the journal as a `svpp.journal/1` JSON document.
  /// @return JSON string encoding all recorded entries.
  [[nodiscard]] std::string ExportJson() const;

 private:
  std::vector<JournalEntry> entries_;
};

/// Projects an `EvidencePacket` (X-origin, driver cone, or diff) onto a live `UiBridge`.
/// @param bridge Target UI bridge receiving focus, highlight, and annotation commands.
/// @param pkt Evidence packet whose time focus, driver cone, and summary are projected.
void SyncUiFromEvidence(UiBridge& bridge, const wavedb::EvidencePacket& pkt);

/// Single AST outline/hierarchy node with exact byte/location `SourceSpan` and macro call site.
struct SourceOutlineNode {
  std::string kind;            ///< Declaration kind (e.g. `"module"`, `"class"`, `"field"`).
  std::string name;            ///< Unqualified declaration identifier.
  std::string qualified_name;  ///< Scope-qualified declaration name.
  std::string type_detail;     ///< Formatted data type or return type string, if any.
  SourceSpan span{};           ///< Source span covering the declaration.
  SourceLoc call_site_loc =
      SourceLoc::Unknown();  ///< Macro expansion call site, if expanded from a macro.
  std::vector<SourceOutlineNode> children;  ///< Nested declarations inside this scope.
};

/// Inactive `` `ifdef `` / `` `ifndef `` / `` `elsif `` / `` `else `` source range.
struct InactiveCodeRange {
  uint32_t file_id = 0;       ///< Internal `SourceManager` file identifier.
  std::string file_path;      ///< Path of the file containing the inactive range.
  uint32_t start_line = 0;    ///< 1-based starting line number of the inactive range.
  uint32_t end_line = 0;      ///< 1-based ending line number of the inactive range.
  uint32_t start_offset = 0;  ///< Starting byte offset within the file.
  uint32_t end_offset = 0;    ///< Ending byte offset within the file.
};

/// Options controlling `AnalyzeSourceOutline` (VFS overlay, preprocessor budgets, HVL guards).
struct SourceOutlineOptions {
  std::vector<std::string> include_dirs;  ///< Search paths for `` `include `` directives.
  std::unordered_map<std::string, std::string>
      defines;                                ///< Initial preprocessor macro definitions.
  uint64_t max_macro_expansions = 2'000'000;  ///< Maximum macro expansions before aborting.
  uint32_t max_macro_depth = 512;             ///< Maximum nested macro expansion depth.
  size_t max_expanded_bytes =
      size_t{256} * size_t{1024} * size_t{1024};  ///< Preprocessor output byte cap.
  bool vcs_compat_ops = false;  ///< Enables legacy preprocessor compatibility operators.
  bool enable_crv = true;       ///< Enables parsing of constrained-random constructs.
  bool enable_coverage = true;  ///< Enables parsing of functional coverage constructs.
  std::shared_ptr<const sv::VfsSnapshot> vfs;  ///< Optional in-memory virtual filesystem snapshot.
};

/// Best-effort partial AST outline, inactive preprocessor ranges, and diagnostics.
struct SourceOutlineResult {
  bool had_errors = false;               ///< `true` if preprocessing or parsing reported errors.
  std::vector<SourceOutlineNode> nodes;  ///< Top-level outline nodes extracted from the unit.
  std::vector<InactiveCodeRange> inactive_ranges;  ///< Inactive conditional compilation regions.
  DiagnosticBag diagnostics;  ///< Collected preprocessor and parser diagnostics.
};

/// Parses a SystemVerilog buffer (or VFS entry when `content` is empty and `options.vfs` is set)
/// with `ParseTokensRecovering()` and `PreprocessOptions::record_metadata = true` so mid-edit
/// syntax errors still yield partial AST outline/hierarchy with `SourceSpan` and macro call sites.
/// @param virtual_path Logical file path used in diagnostics and VFS lookup.
/// @param content In-memory source buffer (if empty and `options.vfs` is set, loads from VFS).
/// @param options Preprocessor, VFS, and feature-flag options.
/// @return Best-effort `SourceOutlineResult` containing outline nodes, inactive ranges, and
/// diagnostics.
[[nodiscard]] SourceOutlineResult AnalyzeSourceOutline(std::string_view virtual_path,
                                                       std::string_view content,
                                                       const SourceOutlineOptions& options = {});

/// Serializes a `SourceOutlineResult` to deterministic JSON (`svpp.outline/1`).
/// @param outline Source outline result to serialize.
/// @return Compact JSON string representing the outline tree and inactive ranges.
[[nodiscard]] std::string ExportSourceOutlineJson(const SourceOutlineResult& outline);

}  // namespace svpp::query
