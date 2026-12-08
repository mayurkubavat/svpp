// =============================================================================
// svpp/query/query.hpp — TraceIndex, Speculative `what_if`, Journal & UI Sync
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_query` provides interactive debugging primitives over `WaveDb` and
// `svpp::sim::Kernel`:
//   - `TraceIndex`     : fast edge search (`FindEdge`), first-X search (`FindFirstX`)
//   - `RunWhatIf`      : speculative force/deposit exploration using `KernelSnapshot`
//                        so the live session is never corrupted
//   - `ActionJournal`  : structured audit log of every interactive debug action
//   - `SyncUiFromEvidence`: pushes `UiCommand` focus/cone/annotations to Studio
//
// Purity invariant:
//   ZERO HTTP, ZERO sockets, ZERO LLM SDKs, and ZERO `svpp_lang`.
// =============================================================================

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

namespace svpp::query {

enum class EdgeQueryKind : uint8_t {
  kPosedge,
  kNegedge,
  kAnyEdge,
};

struct EdgeHit {
  uint64_t time = 0;
  uint32_t delta = 0;
  std::string prev_value;
  std::string new_value;
};

struct FirstXHit {
  std::string path;
  uint64_t time = 0;
  uint32_t delta = 0;
  std::string value;
};

/// Fast query facade over a recorded `WaveDb`.
class TraceIndex {
 public:
  explicit TraceIndex(const wavedb::WaveDb& db) noexcept : db_(db) {}

  [[nodiscard]] std::optional<EdgeHit> FindEdge(std::string_view signal_path, EdgeQueryKind kind,
                                                uint64_t after_time = 0) const;

  [[nodiscard]] std::optional<FirstXHit> FindFirstX(std::string_view glob_pattern = "*") const;

 private:
  const wavedb::WaveDb& db_;
};

/// One speculative signal perturbation applied during `RunWhatIf`.
struct WhatIfMutation {
  std::string signal_path;
  std::string value_literal;  ///< SV literal or integer (e.g. `"8'h00"`, `"1'b1"`, `"42"`).
  bool is_force = true;       ///< `true` = `force`, `false` = `deposit`.
};

struct SignalDiff {
  std::string path;
  std::string baseline_value;
  std::string mutated_value;
};

struct WhatIfReport {
  uint64_t end_time = 0;
  std::string baseline_stdout;
  std::string mutated_stdout;
  std::vector<SignalDiff> signal_diffs;
};

/// Runs a baseline vs mutated speculative simulation over `design` up to `max_time`
/// (starting from an optional `KernelSnapshot` if provided) and returns exact signal diffs.
[[nodiscard]] Result<WhatIfReport> RunWhatIf(const ir::SimDesign& design,
                                             const std::vector<WhatIfMutation>& mutations,
                                             std::optional<uint64_t> max_time = std::nullopt,
                                             const sim::KernelSnapshot* base_snapshot = nullptr);

struct JournalEntry {
  uint64_t seq = 0;
  uint64_t sim_time = 0;
  std::string action;
  std::string target;
  std::string detail;
};

/// Append-only audit log of interactive session commands (`force`, `release`, `step`, `what_if`).
class ActionJournal {
 public:
  void Record(uint64_t sim_time, std::string action, std::string target, std::string detail);
  [[nodiscard]] const std::vector<JournalEntry>& Entries() const noexcept { return entries_; }
  [[nodiscard]] std::string ExportJson() const;

 private:
  std::vector<JournalEntry> entries_;
};

/// Projects an `EvidencePacket` (X-origin, driver cone, or diff) onto a live `UiBridge`.
void SyncUiFromEvidence(UiBridge& bridge, const wavedb::EvidencePacket& pkt);

/// Single AST outline/hierarchy node with exact byte/location `SourceSpan` and macro call site.
struct SourceOutlineNode {
  std::string kind;
  std::string name;
  std::string qualified_name;
  std::string type_detail;
  SourceSpan span{};
  SourceLoc call_site_loc = SourceLoc::Unknown();
  std::vector<SourceOutlineNode> children;
};

/// Inactive `` `ifdef `` / `` `ifndef `` / `` `elsif `` / `` `else `` source range.
struct InactiveCodeRange {
  uint32_t file_id = 0;
  std::string file_path;
  uint32_t start_line = 0;
  uint32_t end_line = 0;
  uint32_t start_offset = 0;
  uint32_t end_offset = 0;
};

/// Options controlling `AnalyzeSourceOutline` (VFS overlay, budgets, VCS compat, HVL guards).
struct SourceOutlineOptions {
  std::vector<std::string> include_dirs;
  std::unordered_map<std::string, std::string> defines;
  uint64_t max_macro_expansions = 2'000'000;
  size_t max_expanded_bytes = size_t{256} * size_t{1024} * size_t{1024};
  bool vcs_compat_ops = false;
  bool enable_crv = true;
  bool enable_coverage = true;
  std::shared_ptr<const sv::VfsSnapshot> vfs;
};

/// Best-effort partial AST outline, inactive preprocessor ranges, and diagnostics.
struct SourceOutlineResult {
  bool had_errors = false;
  std::vector<SourceOutlineNode> nodes;
  std::vector<InactiveCodeRange> inactive_ranges;
  DiagnosticBag diagnostics;
};

/// Parses a SystemVerilog buffer (or VFS entry when `content` is empty and `options.vfs` is set)
/// with `ParseTokensRecovering()` and `PreprocessOptions::record_metadata = true` so mid-edit
/// syntax errors still yield partial AST outline/hierarchy with `SourceSpan` and macro call sites.
[[nodiscard]] SourceOutlineResult AnalyzeSourceOutline(std::string_view virtual_path,
                                                       std::string_view content,
                                                       const SourceOutlineOptions& options = {});

/// Serializes a `SourceOutlineResult` to deterministic JSON (`svpp.outline/1`).
[[nodiscard]] std::string ExportSourceOutlineJson(const SourceOutlineResult& outline);

}  // namespace svpp::query
