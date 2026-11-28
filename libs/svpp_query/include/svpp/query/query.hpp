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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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

}  // namespace svpp::query
