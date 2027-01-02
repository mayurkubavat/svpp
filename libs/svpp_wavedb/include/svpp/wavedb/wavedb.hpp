// =============================================================================
// svpp/wavedb/wavedb.hpp — Deterministic WaveDb & Bounded `svpp.evidence/1` Seams
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `WaveDb` records every 4-state signal transition (live via `WaveDbRecorder`,
// which implements `svpp::sim::PhaseHook`, OR loaded offline from an IEEE 1364
// VCD or binary FST file via `WaveDb::LoadVcd` / `WaveDb::LoadFst`).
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

/// @file wavedb.hpp
/// @brief Public waveform database, VCD/FST I/O, bounded `svpp.evidence/1`
///        causal debug seams, and `WaveDbRecorder` simulation hook.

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

/// @brief Time-indexed waveform database and `svpp.evidence/1` causal seams namespace.
namespace svpp::wavedb {

/// @brief Schema identifier embedded in every serialized `EvidencePacket` JSON payload.
inline constexpr std::string_view kEvidenceSchemaV1 = "svpp.evidence/1";
/// @brief Default byte budget for `EvidencePacket::ToJson()` 4-stage compaction.
inline constexpr size_t kDefaultBudgetBytes = 8192;
/// @brief Default maximum unpacked array elements captured per array (`0` = unlimited).
inline constexpr uint32_t kDefaultWaveMaxArrayElems = 65536u;

/// @brief Identifies which of the five `svpp.evidence/1` seams produced an `EvidencePacket`.
enum class EvidenceKind : uint8_t {
  kInspectState,      ///< Signal value snapshot at a single timestamp.
  kActiveDriverCone,  ///< Backward causal driver cone from a target signal.
  kFindXOrigin,       ///< Earliest X introduction and upstream root-cause chain.
  kQueryWaveWindow,   ///< Bounded transition stream over `[t_start, t_end]`.
  kDiffTraces,        ///< Trace-to-trace equivalence diff with first divergence time.
};

/// @brief Returns the canonical JSON string name for an `EvidenceKind` enumerator.
/// @param kind Evidence seam kind.
/// @return Snake-case seam name (e.g. `"inspect_state"`, `"diff_traces"`).
[[nodiscard]] std::string_view EvidenceKindName(EvidenceKind kind) noexcept;

/// @brief Single recorded 4-state transition of a signal in `WaveDb`.
struct WaveTransition {
  uint64_t time = 0;                        ///< Simulation timestamp of the transition.
  uint32_t delta = 0;                       ///< Delta-cycle index within `time`.
  Logic4 value = Logic4::AllX(1);           ///< Committed 4-state logic value.
  ProcessId driver = ProcessId::Invalid();  ///< Writing process ID (invalid for external/init).
  bool forced = false;                      ///< `true` when driven by an active procedural force.
};

/// @brief Single zero-time delta-cycle transition observed at a specific simulation timestamp.
struct DeltaTransitionEntry {
  std::string path;        ///< Full hierarchical signal path.
  uint32_t width = 1;      ///< Signal bit width.
  uint64_t time = 0;       ///< Simulation timestamp.
  uint32_t delta = 0;      ///< Zero-time delta-cycle ordinal.
  std::string value;       ///< Compact SV-formatted value string.
  std::string hex;         ///< Compact hexadecimal/SV value string.
  bool has_x = false;      ///< `true` if any bit is `X`.
  bool has_z = false;      ///< `true` if any bit is `Z`.
  bool forced = false;     ///< `true` if driven by an active procedural force.
  std::string source_loc;  ///< Source location of the driving process (if known).
};

/// @brief Packed struct member bit-slice descriptor attached to a `WaveSignalRecord`.
struct WaveStructField {
  std::string name;         ///< Member field identifier.
  uint32_t lsb_offset = 0;  ///< Zero-based bit LSB offset within the enclosing packed struct.
  uint32_t width = 1;       ///< Member field bit width.
};

/// @brief Enumeration value-to-literal mapping table attached to a `WaveDb` / FST hierarchy.
struct WaveEnumTable {
  std::string name;    ///< Enum type name.
  uint32_t width = 1;  ///< Bit width of each enumerator value.
  /// @brief Ordered `(literal_name, msb_first_bitstring)` pairs for this enumeration.
  std::vector<std::pair<std::string, std::string>> members;
};

/// @brief Per-signal metadata and time-ordered transition history stored in `WaveDb`.
struct WaveSignalRecord {
  SignalId id = SignalId::Invalid();  ///< Stable signal ID within this `WaveDb`.
  std::string path;                   ///< Full hierarchical signal path.
  uint32_t width = 1;                 ///< Signal bit width (`64` for `real`).
  bool is_signed = false;             ///< `true` for signed integral types.
  bool is_real = false;               ///< `true` for IEEE-754 `real` signals.
  bool ip_protected_hidden = false;   ///< `true` when IEEE 1735 rights forbid waveform visibility.
  bool ip_debug_hidden = false;       ///< `true` when IEEE 1735 rights forbid debug/driver trace.
  std::optional<uint32_t>
      enum_table_idx;  ///< Optional 0-based index into `WaveDb::EnumTables()` for enum signals.
  std::vector<WaveStructField>
      packed_struct_fields;  ///< Packed struct member layout (empty for non-struct signals).
  std::vector<WaveTransition> transitions;  ///< Non-decreasing `(time, delta)` transition stream.
};

/// @brief Single signal snapshot entry inside an `InspectState` `EvidencePacket`.
struct InspectSignalEntry {
  std::string path;                ///< Full hierarchical signal path.
  uint32_t width = 1;              ///< Signal bit width.
  std::string value;               ///< Compact SV-formatted value string.
  std::optional<std::string> hex;  ///< Optional multi-bit hexadecimal representation.
  bool has_x = false;              ///< `true` if any bit is `X`.
  bool has_z = false;              ///< `true` if any bit is `Z`.
  uint32_t xz_bit_count = 0;       ///< Total number of `X`/`Z` bits in `value`.
  std::vector<uint32_t> xz_bits;   ///< Bounded list of bit indices carrying `X` or `Z`.
  bool forced = false;             ///< `true` if currently forced.
  uint64_t sample_time = 0;        ///< Timestamp of the sampled transition.
};

/// @brief Runtime `if`/`case` branch decision linked to a driver cone node.
struct BranchProvenance {
  std::string loc;        ///< `"file:line"` (or `"file:line:col"` when column known).
  uint32_t line = 0;      ///< 1-based source line number.
  uint32_t col = 0;       ///< 1-based source column number.
  std::string kind;       ///< `"if"` | `"case"` | `"casex"` | `"casez"`.
  std::string condition;  ///< Source condition or case selector text.
  std::string evaluated;  ///< Runtime evaluated condition value.
  bool taken = false;     ///< `true` if the `then` branch or matched `case` arm executed.
  int32_t arm_index =
      -1;              ///< `0`=then/`1`=else for `if`; matched arm index (`-1`=default) for `case`.
  uint64_t time = 0;   ///< Simulation timestamp of the branch evaluation.
  uint32_t delta = 0;  ///< Delta-cycle index of the branch evaluation.
};

/// @brief Single node in an `ActiveDriverCone` or `FindXOrigin` causal trace.
struct DriverConeNode {
  std::string signal;             ///< Full hierarchical path of this signal node.
  uint32_t depth = 0;             ///< BFS/trace hop depth from the queried signal.
  std::string value;              ///< Compact SV-formatted value at query/entry time.
  uint64_t last_change_time = 0;  ///< Timestamp of the relevant transition.
  ProcessId driver_process = ProcessId::Invalid();  ///< Driving process ID (if known).
  std::string source_loc;                   ///< Source location of the driver (or `"<protected>"`).
  std::vector<std::string> inputs;          ///< Upstream signals read by the driving process.
  std::vector<std::string> loads;           ///< Downstream fanout signals written by readers.
  std::vector<BranchProvenance> branches;   ///< Runtime branch decisions at `last_change_time`.
  std::optional<std::string> power_domain;  ///< Attributed UPF power domain (if power-corrupted).
  std::optional<std::string> power_cause;   ///< Attributed UPF power event summary.
};

/// @brief Per-signal bounded transition stream inside a `QueryWaveWindow` `EvidencePacket`.
struct WindowSignalSeries {
  std::string path;              ///< Full hierarchical signal path.
  uint32_t width = 1;            ///< Signal bit width.
  size_t total_transitions = 0;  ///< Total transitions in `[t_start, t_end]` before truncation.

  /// @brief Individual timestamped sample within `WindowSignalSeries::samples`.
  struct Sample {
    uint64_t time = 0;   ///< Simulation timestamp.
    uint32_t delta = 0;  ///< Delta-cycle index.
    std::string value;   ///< Compact SV-formatted value string.
    bool has_x = false;  ///< `true` if any bit is `X`.
  };
  std::vector<Sample> samples;  ///< Bounded list of transition samples.
};

/// @brief Single signal divergence record emitted by `WaveDb::DiffTraces()`.
struct TraceDiffEntry {
  std::string path;            ///< Full hierarchical signal path.
  uint64_t time = 0;           ///< Earliest divergence timestamp (`0` for missing signals).
  std::string lhs_value;       ///< Left-hand trace value (or `"present"`/`"missing"`).
  std::string rhs_value;       ///< Right-hand trace value (or `"present"`/`"missing"`).
  std::string classification;  ///< `"x_mismatch"` | `"value_mismatch"` | `"missing_signal"`.
};

/// @brief Bounded, deterministic `svpp.evidence/1` packet emitted by all five seams.
struct EvidencePacket {
  EvidenceKind kind = EvidenceKind::kInspectState;  ///< Producing seam kind.
  uint64_t query_time = 0;                          ///< Query or first-divergence timestamp.
  std::string query;                                ///< Original signal path or glob query.
  std::string summary;                              ///< Concise human-readable summary string.
  bool truncated = false;                           ///< `true` if results or DB were truncated.
  bool wavedb_truncated = false;                    ///< `true` if backing `WaveDb` hit memory cap.
  uint64_t wavedb_dropped_transitions = 0;          ///< Dropped transition count on memory cap.
  uint32_t compaction_stage = 0;  ///< `0` = uncompacted, `1..4` = compaction tier.

  size_t total_matched = 0;                 ///< Total signals matching glob (`InspectState`).
  std::vector<InspectSignalEntry> signals;  ///< Signal snapshots (`InspectState`).
  std::vector<DriverConeNode> cone;  ///< Causal cone nodes (`ActiveDriverCone`/`FindXOrigin`).
  std::optional<std::string> x_origin_signal;  ///< Root-cause X signal path (`FindXOrigin`).
  std::optional<uint64_t> x_origin_time;       ///< Root-cause X introduction time (`FindXOrigin`).
  std::optional<std::string> x_origin_loc;     ///< Root-cause driver source location.
  std::optional<std::string>
      x_origin_power_domain;                        ///< Root-cause UPF domain name (if applicable).
  std::optional<std::string> x_origin_power_event;  ///< Root-cause UPF event kind name.
  std::optional<std::string> x_origin_power_detail;  ///< Root-cause UPF event detail string.
  std::vector<WindowSignalSeries> series;  ///< Per-signal transition series (`QueryWaveWindow`).
  std::optional<uint64_t> first_divergence_time;  ///< Earliest divergence timestamp (`DiffTraces`).
  std::vector<TraceDiffEntry> diffs;  ///< Sorted per-signal diff entries (`DiffTraces`).

  /// @brief Serializes to bounded `svpp.evidence/1` JSON, applying 4-stage compaction if
  ///        the raw payload exceeds @p budget_bytes.
  /// @param budget_bytes Maximum JSON byte budget (defaults to `kDefaultBudgetBytes`).
  /// @return Compact JSON string conforming to `svpp.evidence/1`.
  [[nodiscard]] std::string ToJson(size_t budget_bytes = kDefaultBudgetBytes) const;
};

/// @brief Glob pattern matcher supporting `*` and `?` over hierarchical paths.
/// @param pattern Wildcard pattern string.
/// @param text Candidate path string.
/// @return `true` if @p text matches @p pattern.
[[nodiscard]] bool MatchGlob(std::string_view pattern, std::string_view text) noexcept;

/// @brief Recorded immediate or concurrent SVA assertion evaluation event.
struct AssertionRecord {
  uint64_t time = 0;           ///< Simulation timestamp of the event.
  uint32_t cycle = 0;          ///< Clocking cycle counter for concurrent SVA.
  std::string label;           ///< Assertion label or synthesized identifier.
  std::string kind;            ///< Directive kind (`"assert"`, `"assume"`, `"cover"`).
  std::string outcome;         ///< `"pass"` | `"fail"` | `"vacuous"` | `"cover"` | `"disabled"`.
  bool is_concurrent = false;  ///< `true` for concurrent SVA assertions.
  std::string source_loc;      ///< Formatted source location (`"file:line"`).
  std::string message;         ///< Diagnostic or action-block message text.
};

/// @brief Memory-budget and truncation statistics for `WaveDb` (`--max-wave-mb`).
struct WaveDbStats {
  size_t signal_count = 0;           ///< Number of registered signals.
  size_t total_transitions = 0;      ///< Total stored transitions across all signals.
  uint64_t estimated_bytes = 0;      ///< Estimated in-memory footprint in bytes.
  uint64_t memory_cap_bytes = 0;     ///< Configured byte cap (`0` means unlimited).
  bool truncated = false;            ///< `true` if any transition/event was dropped due to cap.
  uint64_t dropped_transitions = 0;  ///< Number of signal transitions dropped.
  uint64_t dropped_branches = 0;     ///< Number of branch decisions dropped.
  uint64_t dropped_events = 0;  ///< Number of assertion/coverage/power/transaction events dropped.

  /// @brief Serializes these statistics as a `svpp.wavedb_stats/1` JSON object.
  /// @return JSON string.
  [[nodiscard]] std::string ToJson() const;
};

/// @brief Recorded transaction on a named stream (`$svpp_tr_begin`/`$svpp_tr_end`).
struct TransactionRecord {
  uint64_t id = 0;                ///< Unique transaction identifier.
  std::string stream;             ///< Logical transaction stream name.
  std::string label;              ///< Human-readable transaction label.
  uint64_t start_time = 0;        ///< Transaction start timestamp.
  uint64_t end_time = 0;          ///< Transaction end timestamp (equals `start_time` while active).
  bool active = true;             ///< `true` until closed by a matching end event.
  std::string status = "active";  ///< Transaction status (`"active"`, `"ok"`, `"error"`, etc.).
  uint64_t parent_id = 0;         ///< Optional parent transaction ID (`0` if root).
  std::vector<std::pair<std::string, std::string>>
      attributes;  ///< Key-value transaction attributes.
};

/// @brief Selective IEEE 1800 §21.7.1.2 `$dumpvars(depth, scope)` filter for VCD/FST export.
struct FstDumpFilter {
  uint32_t depth = 0;  ///< `0` = all levels under `scope`; `1` = direct signals in `scope` only.
  std::string
      scope;  ///< Empty = entire design; otherwise hierarchical scope prefix (e.g. `top.u0`).
  int8_t timescale_exp = -9;  ///< Base-10 log seconds (`-9` = `1ns`, `-12` = `1ps`).
  uint64_t vc_block_max_bytes =
      4ULL * 1024ULL * 1024ULL;   ///< Max raw VC bytes before flushing a block.
  uint64_t dump_limit_bytes = 0;  ///< Optional `$dumplimit(bytes)` cap (`0` = unlimited).
  bool include_arrays = true;     ///< Include multidimensional unpacked array elements.
  uint32_t max_array_elems =
      kDefaultWaveMaxArrayElems;  ///< Max unpacked elements expanded per array (`0` = unlimited).
  /// @brief Optional additional `(depth, scope)` rules when multiple `$dumpvars` targets are
  /// active.
  std::vector<std::pair<uint32_t, std::string>> extra_scopes;
};

/// @brief Checks whether hierarchical signal @p path passes @p filter (`$dumpvars(depth, scope)`).
/// @param path Full hierarchical signal path.
/// @param filter Selective dump filter specification.
/// @return `true` if @p path should be included in the waveform dump.
[[nodiscard]] bool MatchesDumpFilter(std::string_view path, const FstDumpFilter& filter) noexcept;

/// @brief Time-indexed 4-state waveform database with optional `SimDesign` driver metadata.
class WaveDb {
 public:
  /// @brief Constructs an empty waveform database.
  WaveDb() = default;

  /// @brief Registers all signals, arrays, and process metadata from @p design.
  /// @param design Elaborated simulation design.
  void RegisterDesign(const ir::SimDesign& design);

  /// @brief Clears static/attached process driver and reader metadata without disturbing recorded
  ///        waveform signals or transitions.
  void ClearProcessMetadata() noexcept;

  /// @brief Attaches a static process provenance entry onto an existing waveform database
  ///        (e.g. loaded from `.fst`/`.vcd`) without modifying transitions.
  /// @param source_loc Formatted `"file:line"` source location string.
  /// @param read_paths Signal paths read by the process.
  /// @param write_paths Signal paths written by the process.
  /// @return `true` if at least one write signal matched an existing waveform signal.
  bool AddStaticProcessMeta(std::string source_loc, const std::vector<std::string>& read_paths,
                            const std::vector<std::string>& write_paths);

  /// @brief Records a single signal value transition (appends in non-decreasing time order).
  /// @param sig Target signal ID.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index within @p time.
  /// @param value Committed 4-state value.
  /// @param driver Driving process ID (optional).
  /// @param forced `true` if driven by an active procedural force.
  void RecordTransition(SignalId sig, uint64_t time, uint32_t delta, const Logic4& value,
                        ProcessId driver = ProcessId::Invalid(), bool forced = false);

  /// @brief Records a multidimensional unpacked array element transition.
  /// @param arr Target array ID.
  /// @param linear_idx Zero-based flattened element index.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index within @p time.
  /// @param value Committed 4-state element value.
  /// @param driver Driving process ID (optional).
  void RecordArrayTransition(ArrayId arr, uint32_t linear_idx, uint64_t time, uint32_t delta,
                             const Logic4& value, ProcessId driver = ProcessId::Invalid());

  /// @brief Records a transaction stream begin/end event (respecting memory cap).
  /// @param event Transaction begin or end event.
  void RecordTransactionEvent(const sim::TransactionEvent& event);

  /// @brief Returns all recorded transactions.
  /// @return Const reference to the transaction list.
  [[nodiscard]] const std::vector<TransactionRecord>& Transactions() const noexcept {
    return transactions_;
  }

  /// @brief Returns all transactions whose stream matches @p stream_glob and overlap `[t_start,
  /// t_end]`.
  /// @param stream_glob Wildcard glob pattern matched against `TransactionRecord::stream`.
  /// @param t_start Inclusive window start timestamp.
  /// @param t_end Inclusive window end timestamp.
  /// @return Matching transaction records.
  [[nodiscard]] std::vector<TransactionRecord> TransactionsInWindow(std::string_view stream_glob,
                                                                    uint64_t t_start,
                                                                    uint64_t t_end) const;

  /// @brief Serializes all recorded transactions as a `svpp.transactions/1` JSON object.
  /// @return JSON string.
  [[nodiscard]] std::string TransactionsToJson() const;

  /// @brief Records a runtime `if`/`case` branch decision for causal provenance attribution.
  /// @param decision Structured branch decision event.
  void RecordBranchDecision(const sim::BranchDecision& decision);

  /// @brief Records a structured IEEE 1800-2023 immediate or concurrent SVA assertion event.
  /// @param event Structured assertion event.
  void RecordAssertionEvent(const sim::AssertionEvent& event);

  /// @brief Records a structured IEEE 1800-2023 §19.5.4 functional coverage `illegal_bins` hit.
  /// @param hit Illegal-bin hit record.
  void RecordIllegalBinHit(const sim::IllegalBinHit& hit);

  /// @brief Records a structured IEEE 1801 UPF power-domain event for causal X-origin attribution.
  /// @param event UPF power-domain event.
  void RecordPowerDomainEvent(const sim::PowerDomainEvent& event);

  /// @brief Records a structured IEEE 1801 UPF Power State Table (PST) state transition.
  /// @param event UPF PST transition event.
  void RecordPstTransitionEvent(const sim::PstTransitionEvent& event);

  /// @brief Returns all recorded assertion events.
  /// @return Const reference to the assertion record list.
  [[nodiscard]] const std::vector<AssertionRecord>& Assertions() const noexcept {
    return assertions_;
  }

  /// @brief Returns all recorded coverage `illegal_bins` hits.
  /// @return Const reference to the illegal-bin hit list.
  [[nodiscard]] const std::vector<sim::IllegalBinHit>& IllegalBinHits() const noexcept {
    return illegal_bin_hits_;
  }

  /// @brief Returns all recorded UPF power-domain events.
  /// @return Const reference to the power-domain event list.
  [[nodiscard]] const std::vector<sim::PowerDomainEvent>& PowerEvents() const noexcept {
    return power_events_;
  }

  /// @brief Returns all recorded UPF Power State Table transitions.
  /// @return Const reference to the PST transition list.
  [[nodiscard]] const std::vector<sim::PstTransitionEvent>& PstTransitions() const noexcept {
    return pst_transitions_;
  }

  /// @brief Returns recorded branch decisions for @p proc at (or most recently before) @p time.
  /// @param proc Driving process ID.
  /// @param time Upper-bound timestamp.
  /// @return Up to 8 matching branch provenance records.
  [[nodiscard]] std::vector<BranchProvenance> BranchesForProcessAt(ProcessId proc,
                                                                   uint64_t time) const;

  /// @brief Adds an ad-hoc signal (used by VCD/FST loaders or unit tests) and returns its
  /// `SignalId`.
  /// @param path Full hierarchical signal path.
  /// @param width Signal bit width (`64` when @p is_real is `true`).
  /// @param is_signed Signedness flag.
  /// @param is_real `true` for IEEE-754 `real` signals.
  /// @return Newly assigned or existing `SignalId` for @p path.
  [[nodiscard]] SignalId AddSignal(std::string path, uint32_t width, bool is_signed = false,
                                   bool is_real = false);

  /// @brief Loads an IEEE 1364 `.vcd` waveform file into a standalone `WaveDb`.
  /// @param path Filesystem path to the `.vcd` file.
  /// @param max_wave_bytes Optional in-memory byte cap (`0` = unlimited).
  /// @return Populated `WaveDb`, or `ErrorCode::kIo` on read failure.
  [[nodiscard]] static Result<WaveDb> LoadVcd(const std::filesystem::path& path,
                                              uint64_t max_wave_bytes = 0);

  /// @brief Loads a standard binary `.fst` waveform file into a standalone `WaveDb`.
  /// @param path Filesystem path to the `.fst` file.
  /// @param max_wave_bytes Optional in-memory byte cap (`0` = unlimited).
  /// @return Populated `WaveDb`, or an error if unreadable or corrupted.
  [[nodiscard]] static Result<WaveDb> LoadFst(const std::filesystem::path& path,
                                              uint64_t max_wave_bytes = 0);

  /// @brief Auto-detects `.fst` vs `.vcd` (by extension or binary header) and loads into a
  /// `WaveDb`.
  /// @param path Filesystem path to the waveform file.
  /// @param max_wave_bytes Optional in-memory byte cap (`0` = unlimited).
  /// @return Populated `WaveDb`, or an error on read failure.
  [[nodiscard]] static Result<WaveDb> LoadAuto(const std::filesystem::path& path,
                                               uint64_t max_wave_bytes = 0);

  /// @brief Writes this `WaveDb` in standard zlib-compressed binary FST format.
  /// @param path Output `.fst` file path.
  /// @param filter Selective `$dumpvars` and timescale export filter.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on write failure.
  [[nodiscard]] Status WriteFst(const std::filesystem::path& path,
                                const FstDumpFilter& filter = {}) const;

  /// @brief Writes this `WaveDb` in IEEE 1364 VCD text format.
  /// @param path Output `.vcd` file path.
  /// @param filter Selective `$dumpvars` and timescale export filter.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on write failure.
  [[nodiscard]] Status WriteVcd(const std::filesystem::path& path,
                                const FstDumpFilter& filter = {}) const;

  /// @brief Sets the waveform timescale precision exponent (base-10 log seconds).
  /// @param exp Precision exponent (e.g. `-9` for `1ns`, `-12` for `1ps`).
  void SetTimescaleExp(int8_t exp) noexcept { timescale_exp_ = exp; }

  /// @brief Returns the waveform timescale precision exponent.
  /// @return Base-10 precision exponent.
  [[nodiscard]] int8_t TimescaleExp() const noexcept { return timescale_exp_; }

  /// @brief Sets the waveform timeunit exponent (base-10 log seconds).
  /// @param exp Timeunit exponent (e.g. `-9` for `1ns`).
  void SetTimeunitExp(int8_t exp) noexcept { timeunit_exp_ = exp; }

  /// @brief Returns the waveform timeunit exponent.
  /// @return Base-10 timeunit exponent.
  [[nodiscard]] int8_t TimeunitExp() const noexcept { return timeunit_exp_; }

  /// @brief Sets the in-memory waveform cap in MiB (`0` = unlimited).
  /// @param max_mb Maximum memory budget in MiB.
  void SetMemoryCapMb(uint64_t max_mb) noexcept {
    constexpr uint64_t kBytesPerMiB = 1024ULL * 1024ULL;
    constexpr uint64_t kMaxMiB = std::numeric_limits<uint64_t>::max() / kBytesPerMiB;
    memory_cap_bytes_ =
        (max_mb > kMaxMiB) ? std::numeric_limits<uint64_t>::max() : (max_mb * kBytesPerMiB);
  }

  /// @brief Sets the in-memory waveform cap in bytes (`0` = unlimited).
  /// @param max_bytes Maximum memory budget in bytes.
  void SetMemoryCapBytes(uint64_t max_bytes) noexcept { memory_cap_bytes_ = max_bytes; }

  /// @brief Returns the configured memory cap in bytes (`0` = unlimited).
  /// @return Memory cap in bytes.
  [[nodiscard]] uint64_t MemoryCapBytes() const noexcept { return memory_cap_bytes_; }

  /// @brief Sets the maximum number of unpacked array elements captured per array (`0` =
  /// unlimited).
  /// @param max_elems Maximum element count per unpacked array.
  void SetMaxArrayElems(uint32_t max_elems) noexcept { max_array_elems_ = max_elems; }

  /// @brief Returns the configured per-array unpacked element capture limit (`0` = unlimited).
  /// @return Maximum unpacked elements captured per array.
  [[nodiscard]] uint32_t MaxArrayElems() const noexcept { return max_array_elems_; }

  /// @brief Registers an enumeration value-to-literal table and returns its 0-based table index.
  /// @param table Enumeration definition table to append.
  /// @return Zero-based index into `EnumTables()`.
  [[nodiscard]] uint32_t AddEnumTable(WaveEnumTable table) {
    const auto idx = static_cast<uint32_t>(enum_tables_.size());
    enum_tables_.push_back(std::move(table));
    return idx;
  }

  /// @brief Returns all registered enumeration tables associated with this waveform database.
  /// @return Const reference to the enumeration table list.
  [[nodiscard]] const std::vector<WaveEnumTable>& EnumTables() const noexcept {
    return enum_tables_;
  }

  /// @brief Associates signal @p sig with enumeration table index @p enum_table_idx.
  /// @param sig Target signal ID.
  /// @param enum_table_idx Zero-based index into `EnumTables()`.
  void SetSignalEnumTable(SignalId sig, uint32_t enum_table_idx) noexcept {
    if (sig.IsValid() && sig.Index() < signals_.size() && enum_table_idx < enum_tables_.size()) {
      signals_[sig.Index()].enum_table_idx = enum_table_idx;
    }
  }

  /// @brief Attaches packed struct member bit-slice metadata onto signal @p sig.
  /// @param sig Target signal ID.
  /// @param fields Ordered packed struct field descriptors.
  void SetSignalPackedStructFields(SignalId sig, std::vector<WaveStructField> fields) {
    if (sig.IsValid() && sig.Index() < signals_.size()) {
      signals_[sig.Index()].packed_struct_fields = std::move(fields);
    }
  }

  /// @brief Returns the estimated current in-memory footprint in bytes.
  /// @return Estimated bytes accounted by `WaveDb`.
  [[nodiscard]] uint64_t EstimatedBytes() const noexcept { return estimated_bytes_; }

  /// @brief Returns whether the memory cap was exceeded and transitions/events were dropped.
  /// @return `true` if truncated.
  [[nodiscard]] bool IsTruncated() const noexcept { return truncated_; }

  /// @brief Returns the number of signal transitions dropped due to memory cap.
  /// @return Dropped transition count.
  [[nodiscard]] uint64_t DroppedTransitions() const noexcept { return dropped_transitions_; }

  /// @brief Returns a snapshot of `WaveDbStats` memory and truncation counters.
  /// @return Current `WaveDbStats`.
  [[nodiscard]] WaveDbStats Stats() const noexcept;

  /// @brief Returns the settled transition at or before @p time (`O(log N)` binary search).
  /// @param sig Target signal ID.
  /// @param time Query timestamp.
  /// @return Latest transition with `t <= time`, or `std::nullopt` if none exists.
  [[nodiscard]] std::optional<WaveTransition> ValueAt(SignalId sig, uint64_t time) const;

  /// @brief Looks up a signal by @p path and returns its settled transition at or before @p time.
  /// @param path Full hierarchical signal path.
  /// @param time Query timestamp.
  /// @return Latest transition with `t <= time`, or `std::nullopt` if not found.
  [[nodiscard]] std::optional<WaveTransition> ValueAtPath(std::string_view path,
                                                          uint64_t time) const;

  /// @brief Returns all zero-time delta-cycle transitions recorded at exact timestamp @p time,
  ///        ordered by `(delta, path)`.
  /// @param time Exact simulation timestamp.
  /// @param filter_signals Optional subset of signal paths (empty = all signals).
  /// @param max_entries Maximum entries to return.
  /// @return Sorted list of delta-cycle transition entries.
  [[nodiscard]] std::vector<DeltaTransitionEntry> TransitionsAtTime(
      uint64_t time, const std::vector<std::string>& filter_signals = {},
      size_t max_entries = 128) const;

  /// @brief Resolves a hierarchical signal path to its `SignalId`.
  /// @param path Full hierarchical signal path.
  /// @return Matching `SignalId`, or `std::nullopt` if absent.
  [[nodiscard]] std::optional<SignalId> FindSignal(std::string_view path) const;

  /// @brief Returns read-only access to all registered signal records.
  /// @return Const reference to the signal vector.
  [[nodiscard]] const std::vector<WaveSignalRecord>& Signals() const noexcept { return signals_; }

  /// @brief Returns the highest simulation timestamp recorded in this database.
  /// @return Maximum recorded timestamp.
  [[nodiscard]] uint64_t MaxTime() const noexcept { return max_time_; }

  /// @brief Computes the total number of transitions stored across all signals.
  /// @return Total transition count.
  [[nodiscard]] size_t TotalTransitions() const noexcept;

  // --- Five Deterministic `svpp.evidence/1` Seams ---

  /// @brief Seam 1: Snapshots all visible signals matching @p glob_pattern at timestamp @p time.
  /// @param time Simulation timestamp to inspect.
  /// @param glob_pattern Wildcard glob pattern (defaults to `"*"`).
  /// @param max_signals Maximum number of signal entries to include.
  /// @return Bounded `EvidencePacket` (`EvidenceKind::kInspectState`).
  [[nodiscard]] EvidencePacket InspectState(uint64_t time, std::string_view glob_pattern = "*",
                                            size_t max_signals = 64) const;

  /// @brief Seam 2: Traces the backward causal driver cone for @p signal_path at @p time.
  /// @param signal_path Target hierarchical signal path.
  /// @param time Simulation timestamp.
  /// @param max_depth Maximum BFS cone depth.
  /// @return Bounded `EvidencePacket` (`EvidenceKind::kActiveDriverCone`).
  [[nodiscard]] EvidencePacket ActiveDriverCone(std::string_view signal_path, uint64_t time,
                                                uint32_t max_depth = 4) const;

  /// @brief Seam 3: Traces earliest `X` introduction and upstream root cause for @p signal_path.
  /// @param signal_path Target hierarchical signal path exhibiting `X`.
  /// @param time Simulation timestamp at which `X` was observed.
  /// @param max_depth Maximum backward trace depth.
  /// @return Bounded `EvidencePacket` (`EvidenceKind::kFindXOrigin`).
  [[nodiscard]] EvidencePacket FindXOrigin(std::string_view signal_path, uint64_t time,
                                           uint32_t max_depth = 6) const;

  /// @brief Seam 4: Queries bounded transition streams for visible signals over `[t_start, t_end]`.
  /// @param glob_pattern Wildcard glob pattern over signal paths.
  /// @param t_start Inclusive window start timestamp.
  /// @param t_end Inclusive window end timestamp.
  /// @param max_transitions Maximum samples per signal series.
  /// @return Bounded `EvidencePacket` (`EvidenceKind::kQueryWaveWindow`).
  [[nodiscard]] EvidencePacket QueryWaveWindow(std::string_view glob_pattern, uint64_t t_start,
                                               uint64_t t_end, size_t max_transitions = 64) const;

  /// @brief Seam 5: Compares visible signals matching @p glob_pattern across @p lhs and @p rhs.
  /// @param lhs Golden / baseline waveform database.
  /// @param rhs Actual / candidate waveform database.
  /// @param glob_pattern Wildcard glob filter (defaults to `"*"`).
  /// @param max_diffs Maximum diff entries to return.
  /// @return Bounded `EvidencePacket` (`EvidenceKind::kDiffTraces`).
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
  std::vector<WaveEnumTable> enum_tables_;
  uint64_t max_time_ = 0;
  uint64_t memory_cap_bytes_ = 0;  ///< `0` means unlimited.
  uint32_t max_array_elems_ = kDefaultWaveMaxArrayElems;  ///< `0` means unlimited.
  uint64_t estimated_bytes_ = 0;
  bool truncated_ = false;
  uint64_t dropped_transitions_ = 0;
  uint64_t dropped_branches_ = 0;
  uint64_t dropped_events_ = 0;
  int8_t timescale_exp_ = -9;
  int8_t timeunit_exp_ = -9;

  [[nodiscard]] bool TryAccountBytes(uint64_t delta_bytes) noexcept;
};

/// @brief Live `svpp::sim::PhaseHook` adapter recording initial values and transitions into
/// `WaveDb`.
class WaveDbRecorder final : public sim::PhaseHook {
 public:
  /// @brief Constructs a recorder and registers @p design inside @p db.
  /// @param db Target waveform database (must outlive this recorder).
  /// @param design Elaborated simulation design.
  WaveDbRecorder(WaveDb& db, const ir::SimDesign& design);

  /// @brief Captures t=0 initial values for all signals and visible arrays from @p state.
  /// @param state Initial kernel `StateBuffer`.
  void CaptureInitial(const StateBuffer& state);

  /// @brief Records a scalar/vector signal transition into `WaveDb`.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index.
  /// @param sig Changed signal ID.
  /// @param value Newly committed 4-state value.
  /// @param driver Driving process ID.
  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;

  /// @brief Records an unpacked array element transition into `WaveDb`.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index.
  /// @param arr Modified array ID.
  /// @param linear_idx Zero-based flattened element index.
  /// @param value Newly committed 4-state element value.
  /// @param driver Driving process ID.
  void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                          const Logic4& value, ProcessId driver) override;

  /// @brief Indicates that `WaveDbRecorder` is a read-only observer and never mutates simulator
  ///        state.
  /// @return Always `false`.
  [[nodiscard]] bool MayMutateState() const noexcept override { return false; }

  /// @brief Indicates that `WaveDbRecorder` records procedural branch decisions into `WaveDb`.
  /// @return Always `true`.
  [[nodiscard]] bool WantsBranchDecisions() const noexcept override { return true; }

  /// @brief Records a procedural branch decision into `WaveDb`.
  /// @param decision Branch decision metadata.
  void OnBranchDecision(const sim::BranchDecision& decision) override;

  /// @brief Records an SVA assertion event into `WaveDb`.
  /// @param event Assertion evaluation event.
  void OnAssertionEvent(const sim::AssertionEvent& event) override;

  /// @brief Records a functional coverage `illegal_bins` hit into `WaveDb`.
  /// @param hit Illegal-bin hit record.
  void OnIllegalBinHit(const sim::IllegalBinHit& hit) noexcept override;

  /// @brief Records a UPF power-domain event into `WaveDb`.
  /// @param event Power-domain event.
  void OnPowerDomainEvent(const sim::PowerDomainEvent& event) override;

  /// @brief Records a UPF Power State Table transition into `WaveDb`.
  /// @param event PST transition event.
  void OnPstTransitionEvent(const sim::PstTransitionEvent& event) override;

  /// @brief Records a transaction begin/end event into `WaveDb`.
  /// @param event Transaction event.
  void OnTransactionEvent(const sim::TransactionEvent& event) override;

 private:
  WaveDb& db_;
  const ir::SimDesign& design_;
};

}  // namespace svpp::wavedb
