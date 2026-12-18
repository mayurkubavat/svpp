// =============================================================================
// svpp/wavedb/wavedb.hpp — Deterministic WaveDb & Bounded `svpp.evidence/1` Seams
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `WaveDb` records every 4-state signal transition (live via `WaveDbRecorder`,
// which implements `svpp::sim::PhaseHook`, OR loaded offline from an IEEE 1364
// VCD file via `WaveDb::LoadVcd`).
//
// Over this time-indexed database, `WaveDb` exposes the five bounded,
// deterministic `svpp.evidence/1` seams with 4-stage byte-budget compaction:
//   1. `InspectState`      — snapshot of matching signals at time T (X/Z bitsets)
//   2. `ActiveDriverCone`  — recursive backward causal cone using `driver` ProcessId
//   3. `FindXOrigin`       — earliest X introduction & upstream root-cause trace
//   4. `QueryWaveWindow`   — bounded transition stream over `[t_start, t_end]`
//   5. `DiffTraces`        — first divergence timestamp `t_div` across two traces
//
// Purity invariant:
//   `svpp_wavedb` has ZERO HTTP, ZERO sockets, ZERO LLM SDKs, and ZERO `svpp_lang`.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::wavedb {

inline constexpr std::string_view kEvidenceSchemaV1 = "svpp.evidence/1";
inline constexpr size_t kDefaultBudgetBytes = 8192;

enum class EvidenceKind : uint8_t {
  kInspectState,
  kActiveDriverCone,
  kFindXOrigin,
  kQueryWaveWindow,
  kDiffTraces,
};

[[nodiscard]] std::string_view EvidenceKindName(EvidenceKind kind) noexcept;

struct WaveTransition {
  uint64_t time = 0;
  uint32_t delta = 0;
  Logic4 value = Logic4::AllX(1);
  ProcessId driver = ProcessId::Invalid();
  bool forced = false;
};

/// Single zero-time delta-cycle transition observed at a specific simulation timestamp.
struct DeltaTransitionEntry {
  std::string path;
  uint32_t width = 1;
  uint64_t time = 0;
  uint32_t delta = 0;
  std::string value;
  std::string hex;
  bool has_x = false;
  bool has_z = false;
  bool forced = false;
  std::string source_loc;
};

struct WaveSignalRecord {
  SignalId id = SignalId::Invalid();
  std::string path;
  uint32_t width = 1;
  bool is_signed = false;
  bool is_real = false;
  bool ip_protected_hidden = false;  ///< True when IEEE 1735 rights forbid waveform visibility.
  bool ip_debug_hidden = false;      ///< True when IEEE 1735 rights forbid debug/driver trace.
  std::vector<WaveTransition> transitions;
};

struct InspectSignalEntry {
  std::string path;
  uint32_t width = 1;
  std::string value;
  std::optional<std::string> hex;
  bool has_x = false;
  bool has_z = false;
  uint32_t xz_bit_count = 0;
  std::vector<uint32_t> xz_bits;
  bool forced = false;
  uint64_t sample_time = 0;
};

struct BranchProvenance {
  std::string loc;  ///< `"file:line"` (or `"file:line:col"` when column known)
  uint32_t line = 0;
  uint32_t col = 0;
  std::string kind;       ///< `"if"` | `"case"` | `"casex"` | `"casez"`
  std::string condition;  ///< Source condition/selector text
  std::string evaluated;  ///< Runtime evaluated value
  bool taken = false;
  int32_t arm_index = -1;
  uint64_t time = 0;
  uint32_t delta = 0;
};

struct DriverConeNode {
  std::string signal;
  uint32_t depth = 0;
  std::string value;
  uint64_t last_change_time = 0;
  ProcessId driver_process = ProcessId::Invalid();
  std::string source_loc;
  std::vector<std::string> inputs;
  std::vector<std::string> loads;
  std::vector<BranchProvenance> branches;
  std::optional<std::string> power_domain;
  std::optional<std::string> power_cause;
};

struct WindowSignalSeries {
  std::string path;
  uint32_t width = 1;
  size_t total_transitions = 0;
  struct Sample {
    uint64_t time = 0;
    uint32_t delta = 0;
    std::string value;
    bool has_x = false;
  };
  std::vector<Sample> samples;
};

struct TraceDiffEntry {
  std::string path;
  uint64_t time = 0;
  std::string lhs_value;
  std::string rhs_value;
  std::string classification;  ///< "x_mismatch" | "value_mismatch" | "missing_signal"
};

/// Bounded, deterministic `svpp.evidence/1` packet emitted by all five seams.
struct EvidencePacket {
  EvidenceKind kind = EvidenceKind::kInspectState;
  uint64_t query_time = 0;
  std::string query;
  std::string summary;
  bool truncated = false;
  bool wavedb_truncated = false;
  uint64_t wavedb_dropped_transitions = 0;
  uint32_t compaction_stage = 0;  ///< 0 = uncompacted, 1..4 = applied compaction tier.

  // Seam-specific structured payloads:
  size_t total_matched = 0;
  std::vector<InspectSignalEntry> signals;
  std::vector<DriverConeNode> cone;
  std::optional<std::string> x_origin_signal;
  std::optional<uint64_t> x_origin_time;
  std::optional<std::string> x_origin_loc;
  std::optional<std::string> x_origin_power_domain;
  std::optional<std::string> x_origin_power_event;
  std::optional<std::string> x_origin_power_detail;
  std::vector<WindowSignalSeries> series;
  std::optional<uint64_t> first_divergence_time;
  std::vector<TraceDiffEntry> diffs;

  /// Serializes to bounded `svpp.evidence/1` JSON, applying 4-stage compaction if
  /// the raw payload exceeds `budget_bytes`.
  [[nodiscard]] std::string ToJson(size_t budget_bytes = kDefaultBudgetBytes) const;
};

/// Glob pattern matcher supporting `*` and `?` over hierarchical paths.
[[nodiscard]] bool MatchGlob(std::string_view pattern, std::string_view text) noexcept;

struct AssertionRecord {
  uint64_t time = 0;
  uint32_t cycle = 0;
  std::string label;
  std::string kind;
  std::string outcome;  ///< `"pass"` | `"fail"` | `"vacuous"` | `"cover"` | `"disabled"`
  bool is_concurrent = false;
  std::string source_loc;
  std::string message;
};

/// Memory-budget & truncation statistics for `WaveDb` (`--max-wave-mb`).
struct WaveDbStats {
  size_t signal_count = 0;
  size_t total_transitions = 0;
  uint64_t estimated_bytes = 0;
  uint64_t memory_cap_bytes = 0;  ///< `0` means unlimited.
  bool truncated = false;
  uint64_t dropped_transitions = 0;
  uint64_t dropped_branches = 0;
  uint64_t dropped_events = 0;

  [[nodiscard]] std::string ToJson() const;
};

/// Recorded transaction on a named stream (`$svpp_tr_begin`/`$svpp_tr_end` or `BeginTransaction`).
struct TransactionRecord {
  uint64_t id = 0;
  std::string stream;
  std::string label;
  uint64_t start_time = 0;
  uint64_t end_time = 0;
  bool active = true;
  std::string status = "active";
  uint64_t parent_id = 0;
  std::vector<std::pair<std::string, std::string>> attributes;
};

/// Selective IEEE 1800 §21.7.1.2 `$dumpvars(depth, scope)` filter for VCD/FST export.
struct FstDumpFilter {
  uint32_t depth = 0;  ///< `0` = all levels under `scope`; `1` = direct signals in `scope` only.
  std::string
      scope;  ///< Empty = entire design; otherwise hierarchical scope prefix (e.g. `top.u0`).
  int8_t timescale_exp = -9;  ///< Base-10 log seconds (`-9` = `1ns`, `-12` = `1ps`).
  uint64_t vc_block_max_bytes =
      4ULL * 1024ULL * 1024ULL;   ///< Max raw VC bytes before flushing a block.
  uint64_t dump_limit_bytes = 0;  ///< Optional `$dumplimit(bytes)` cap (`0` = unlimited).
  bool include_arrays = true;     ///< Include multidimensional unpacked array elements.
  /// Optional additional `(depth, scope)` rules when multiple `$dumpvars` targets are active.
  std::vector<std::pair<uint32_t, std::string>> extra_scopes;
};

/// Returns true if hierarchical signal `path` is included by `filter` (`$dumpvars(depth, scope)`).
[[nodiscard]] bool MatchesDumpFilter(std::string_view path, const FstDumpFilter& filter) noexcept;

/// Time-indexed 4-state waveform database with optional `SimDesign` driver metadata.
class WaveDb {
 public:
  WaveDb() = default;

  /// Registers all signals from `design` (preserving `SignalId` indices and `SourceLoc`).
  void RegisterDesign(const ir::SimDesign& design);

  /// Clears static/attached process driver metadata without disturbing recorded waveform signals
  /// or transitions.
  void ClearProcessMetadata() noexcept;

  /// Attaches a static process provenance entry (source location + read/write signal paths) onto
  /// an existing waveform database (e.g. loaded from `.fst`/`.vcd`) without modifying transitions.
  /// Returns `true` if at least one write signal matched an existing waveform signal.
  bool AddStaticProcessMeta(std::string source_loc, const std::vector<std::string>& read_paths,
                            const std::vector<std::string>& write_paths);

  /// Records a single signal value transition (appends in non-decreasing time order).
  void RecordTransition(SignalId sig, uint64_t time, uint32_t delta, const Logic4& value,
                        ProcessId driver = ProcessId::Invalid(), bool forced = false);

  /// Records a multidimensional unpacked array element transition.
  void RecordArrayTransition(ArrayId arr, uint32_t linear_idx, uint64_t time, uint32_t delta,
                             const Logic4& value, ProcessId driver = ProcessId::Invalid());

  /// Records a transaction stream begin/end event.
  void RecordTransactionEvent(const sim::TransactionEvent& event);

  [[nodiscard]] const std::vector<TransactionRecord>& Transactions() const noexcept {
    return transactions_;
  }
  [[nodiscard]] std::vector<TransactionRecord> TransactionsInWindow(std::string_view stream_glob,
                                                                    uint64_t t_start,
                                                                    uint64_t t_end) const;
  [[nodiscard]] std::string TransactionsToJson() const;

  /// Records a runtime `if`/`case` branch decision for causal provenance attribution.
  void RecordBranchDecision(const sim::BranchDecision& decision);

  /// Records a structured IEEE 1800-2023 immediate or concurrent SVA assertion event.
  void RecordAssertionEvent(const sim::AssertionEvent& event);

  /// Records a structured IEEE 1800-2023 §19.5.4 functional coverage `illegal_bins` hit.
  void RecordIllegalBinHit(const sim::IllegalBinHit& hit);

  /// Records a structured IEEE 1801 UPF power-domain event for causal X-origin attribution.
  void RecordPowerDomainEvent(const sim::PowerDomainEvent& event);

  /// Records a structured IEEE 1801 UPF Power State Table (PST) state transition.
  void RecordPstTransitionEvent(const sim::PstTransitionEvent& event);

  [[nodiscard]] const std::vector<AssertionRecord>& Assertions() const noexcept {
    return assertions_;
  }

  [[nodiscard]] const std::vector<sim::IllegalBinHit>& IllegalBinHits() const noexcept {
    return illegal_bin_hits_;
  }

  [[nodiscard]] const std::vector<sim::PowerDomainEvent>& PowerEvents() const noexcept {
    return power_events_;
  }

  [[nodiscard]] const std::vector<sim::PstTransitionEvent>& PstTransitions() const noexcept {
    return pst_transitions_;
  }

  /// Returns recorded branch decisions for a process at (or most recently at/before) `time`.
  [[nodiscard]] std::vector<BranchProvenance> BranchesForProcessAt(ProcessId proc,
                                                                   uint64_t time) const;

  /// Adds an ad-hoc signal (used by VCD/FST loaders or unit tests) and returns its `SignalId`.
  [[nodiscard]] SignalId AddSignal(std::string path, uint32_t width, bool is_signed = false,
                                   bool is_real = false);

  /// Loads an IEEE 1364 `.vcd` waveform file into a standalone `WaveDb`.
  [[nodiscard]] static Result<WaveDb> LoadVcd(const std::filesystem::path& path,
                                              uint64_t max_wave_bytes = 0);

  /// Loads a standard GTKWave binary `.fst` waveform file into a standalone `WaveDb`.
  [[nodiscard]] static Result<WaveDb> LoadFst(const std::filesystem::path& path,
                                              uint64_t max_wave_bytes = 0);

  /// Auto-detects `.fst` vs `.vcd` (by extension or binary header) and loads into a `WaveDb`.
  [[nodiscard]] static Result<WaveDb> LoadAuto(const std::filesystem::path& path,
                                               uint64_t max_wave_bytes = 0);

  /// Writes this `WaveDb` in standard GTKWave binary FST format (zlib-compressed).
  [[nodiscard]] Status WriteFst(const std::filesystem::path& path,
                                const FstDumpFilter& filter = {}) const;

  /// Writes this `WaveDb` in IEEE 1364 VCD text format.
  [[nodiscard]] Status WriteVcd(const std::filesystem::path& path,
                                const FstDumpFilter& filter = {}) const;

  void SetTimescaleExp(int8_t exp) noexcept { timescale_exp_ = exp; }
  [[nodiscard]] int8_t TimescaleExp() const noexcept { return timescale_exp_; }
  void SetTimeunitExp(int8_t exp) noexcept { timeunit_exp_ = exp; }
  [[nodiscard]] int8_t TimeunitExp() const noexcept { return timeunit_exp_; }

  /// Memory cap & truncation inspection (`--max-wave-mb`).
  void SetMemoryCapMb(uint64_t max_mb) noexcept {
    constexpr uint64_t kBytesPerMiB = 1024ULL * 1024ULL;
    constexpr uint64_t kMaxMiB = std::numeric_limits<uint64_t>::max() / kBytesPerMiB;
    memory_cap_bytes_ =
        (max_mb > kMaxMiB) ? std::numeric_limits<uint64_t>::max() : (max_mb * kBytesPerMiB);
  }
  void SetMemoryCapBytes(uint64_t max_bytes) noexcept { memory_cap_bytes_ = max_bytes; }
  [[nodiscard]] uint64_t MemoryCapBytes() const noexcept { return memory_cap_bytes_; }
  [[nodiscard]] uint64_t EstimatedBytes() const noexcept { return estimated_bytes_; }
  [[nodiscard]] bool IsTruncated() const noexcept { return truncated_; }
  [[nodiscard]] uint64_t DroppedTransitions() const noexcept { return dropped_transitions_; }
  [[nodiscard]] WaveDbStats Stats() const noexcept;

  /// Returns settled transition at or before `time` (binary search, `O(log N)`).
  [[nodiscard]] std::optional<WaveTransition> ValueAt(SignalId sig, uint64_t time) const;
  [[nodiscard]] std::optional<WaveTransition> ValueAtPath(std::string_view path,
                                                          uint64_t time) const;

  /// Returns all zero-time delta-cycle transitions recorded at exact timestamp `time`,
  /// ordered by `(delta, path)`.
  [[nodiscard]] std::vector<DeltaTransitionEntry> TransitionsAtTime(
      uint64_t time, const std::vector<std::string>& filter_signals = {},
      size_t max_entries = 128) const;

  [[nodiscard]] std::optional<SignalId> FindSignal(std::string_view path) const;
  [[nodiscard]] const std::vector<WaveSignalRecord>& Signals() const noexcept { return signals_; }
  [[nodiscard]] uint64_t MaxTime() const noexcept { return max_time_; }
  [[nodiscard]] size_t TotalTransitions() const noexcept;

  // --- Five Deterministic `svpp.evidence/1` Seams ---

  [[nodiscard]] EvidencePacket InspectState(uint64_t time, std::string_view glob_pattern = "*",
                                            size_t max_signals = 64) const;

  [[nodiscard]] EvidencePacket ActiveDriverCone(std::string_view signal_path, uint64_t time,
                                                uint32_t max_depth = 4) const;

  [[nodiscard]] EvidencePacket FindXOrigin(std::string_view signal_path, uint64_t time,
                                           uint32_t max_depth = 6) const;

  [[nodiscard]] EvidencePacket QueryWaveWindow(std::string_view glob_pattern, uint64_t t_start,
                                               uint64_t t_end, size_t max_transitions = 64) const;

  [[nodiscard]] static EvidencePacket DiffTraces(const WaveDb& lhs, const WaveDb& rhs,
                                                 std::string_view glob_pattern = "*",
                                                 size_t max_diffs = 32);

 private:
  struct ProcessMeta {
    std::string source_loc;
    std::vector<SignalId> read_signals;
    std::vector<SignalId> write_signals;
  };

  std::vector<WaveSignalRecord> signals_;
  std::unordered_map<std::string, SignalId> by_path_;
  std::vector<std::vector<SignalId>> array_elem_signals_;
  std::vector<ProcessMeta> process_meta_;
  std::vector<std::vector<ProcessId>> writers_of_signal_;
  std::vector<std::vector<ProcessId>> readers_of_signal_;
  std::vector<std::string> source_files_;
  std::unordered_map<uint32_t, std::vector<BranchProvenance>> branches_by_proc_;
  std::vector<AssertionRecord> assertions_;
  std::vector<sim::IllegalBinHit> illegal_bin_hits_;
  std::vector<sim::PowerDomainEvent> power_events_;
  std::vector<sim::PstTransitionEvent> pst_transitions_;
  std::vector<TransactionRecord> transactions_;
  uint64_t max_time_ = 0;
  uint64_t memory_cap_bytes_ = 0;  ///< `0` means unlimited.
  uint64_t estimated_bytes_ = 0;
  bool truncated_ = false;
  uint64_t dropped_transitions_ = 0;
  uint64_t dropped_branches_ = 0;
  uint64_t dropped_events_ = 0;
  int8_t timescale_exp_ = -9;
  int8_t timeunit_exp_ = -9;

  [[nodiscard]] bool TryAccountBytes(uint64_t delta_bytes) noexcept;
};

/// Live `svpp::sim::PhaseHook` adapter that records initial values and all transitions into
/// `WaveDb`.
class WaveDbRecorder final : public sim::PhaseHook {
 public:
  WaveDbRecorder(WaveDb& db, const ir::SimDesign& design);

  /// Captures the t=0 initial values from `state` before simulation begins.
  void CaptureInitial(const StateBuffer& state);

  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;
  void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                          const Logic4& value, ProcessId driver) override;
  void OnBranchDecision(const sim::BranchDecision& decision) override;
  void OnAssertionEvent(const sim::AssertionEvent& event) override;
  void OnIllegalBinHit(const sim::IllegalBinHit& hit) noexcept override;
  void OnPowerDomainEvent(const sim::PowerDomainEvent& event) override;
  void OnPstTransitionEvent(const sim::PstTransitionEvent& event) override;
  void OnTransactionEvent(const sim::TransactionEvent& event) override;

 private:
  WaveDb& db_;
  const ir::SimDesign& design_;
};

}  // namespace svpp::wavedb
