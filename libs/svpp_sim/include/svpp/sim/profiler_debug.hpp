// =============================================================================
// svpp/sim/profiler_debug.hpp — Simulation Profiler, Hung-Process Introspection,
//                               Driver/Load Trace & Waveform Transaction Events
// =============================================================================

/// @file profiler_debug.hpp
/// @brief Runtime observability and debug report structures for `svpp::sim::Kernel`:
///        CPU/solver/heap profiling, hung-process and UVM objection call-stack
///        introspection, structural driver/load connectivity tracing, waveform
///        dump-control events, and transaction stream events.
///
/// Covers four observability subsystems:
/// - Low-overhead CPU/wall-time, `randomize()` constraint-solver, and per-class
///   live heap profiling (`ProfileOptions` / `ProfileReport`).
/// - Hung-process and UVM objection call-stack introspection (`HungProcessReport`)
///   with IEEE 1735 redaction on protected scopes.
/// - Structural and live signal driver/load tracing (`SignalConnectivityReport`).
/// - Runtime waveform dump control (`DumpControlEvent`) and transaction stream
///   events (`TransactionEvent`) forwarded via `PhaseHook`.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/sim/hvl_heap.hpp"

namespace svpp::sim {

/// @brief Runtime `$dumpfile`/`$dumpvars`/`$dumpoff`/`$dumpon`/`$dumplimit`/`$dumpflush` event.
struct DumpControlEvent {
  /// @brief Specific `$dump*` system task that emitted this event.
  enum class Kind : uint8_t {
    kDumpFile = 0,  ///< `$dumpfile(path)` selected a waveform output path.
    kDumpVars,      ///< `$dumpvars(level, targets...)` enabled variable recording.
    kDumpOff,       ///< `$dumpoff` paused waveform value recording.
    kDumpOn,        ///< `$dumpon` resumed waveform value recording.
    kDumpLimit,     ///< `$dumplimit(bytes)` configured a hard output byte limit.
    kDumpFlush,     ///< `$dumpflush` requested flushing buffered waveform data to disk.
    kDumpAll,       ///< `$dumpall` requested a full checkpoint of current dumped values.
  };

  Kind kind = Kind::kDumpVars;       ///< Dump control operation kind.
  uint64_t time = 0;                 ///< Simulation timestamp when the task executed.
  std::string path;                  ///< Output filename for `kDumpFile`.
  uint32_t level = 0;                ///< Scope traversal depth for `kDumpVars` (`0` = all levels).
  uint64_t limit_bytes = 0;          ///< Byte limit for `kDumpLimit`.
  std::vector<std::string> targets;  ///< Target hierarchical scopes or signals for `kDumpVars`.
};

/// @brief Runtime waveform transaction stream event (`$svpp_tr_begin` / `$svpp_tr_end` / C++ API).
struct TransactionEvent {
  uint64_t id = 0;         ///< Unique 1-based transaction identifier.
  bool is_begin = true;    ///< True for transaction begin; false for end.
  uint64_t time = 0;       ///< Simulation timestamp of the event.
  std::string stream;      ///< Transaction stream name.
  std::string label;       ///< Transaction display label.
  std::string status;      ///< Completion status string (on end events).
  uint64_t parent_id = 0;  ///< Parent transaction ID (`0` if root).
  std::vector<std::pair<std::string, std::string>>
      attributes;  ///< Key-value transaction metadata attributes.
};

/// @brief Single active call-stack frame inside a procedural process.
struct CallStackFrame {
  std::string name;        ///< Function, task, or block name.
  std::string frame_kind;  ///< Frame category (e.g., `"task"`, `"function"`, `"process"`).
  std::string source_loc;  ///< Formatted `"file:line"` location (redacted when protected).
};

/// @brief Detailed state of one active or waiting simulation process.
struct ProcessDebugInfo {
  ProcessId id = ProcessId::Invalid();  ///< Process identifier.
  std::string scope_path;               ///< Enclosing hierarchical scope path.
  std::string process_kind;        ///< Process category (`"initial"`, `"always"`, `"fork"`, etc.).
  std::string state;               ///< Current scheduler state (`"waiting"`, `"active"`, etc.).
  std::string wait_reason;         ///< Human-readable description of wait condition or sensitivity.
  bool is_hung_candidate = false;  ///< True when the process appears blocked indefinitely.
  std::vector<CallStackFrame>
      stack_frames;  ///< Active procedural call-stack frames (innermost or outermost order).
};

/// @brief Live UVM objection object discovered during hung-process or end-of-test introspection.
struct ActiveObjectionInfo {
  std::string class_name;                    ///< Objection class type name.
  ObjectId object_id = ObjectId::Invalid();  ///< Heap object handle of the objection instance.
  std::string name;                          ///< Objection instance name.
  int64_t raised_count = 0;                  ///< Outstanding net raised objection count.
};

/// @brief Structured hung-process and UVM objection call-stack introspection snapshot.
struct HungProcessReport {
  uint64_t time = 0;                                   ///< Simulation timestamp at inspection.
  uint32_t delta = 0;                                  ///< Delta-cycle index at inspection.
  std::vector<ProcessDebugInfo> active_processes;      ///< All live/active processes.
  std::vector<ProcessDebugInfo> hung_processes;        ///< Subset flagged as hung candidates.
  std::vector<ActiveObjectionInfo> active_objections;  ///< Live UVM objections with positive count.

  /// @brief Serializes this report to deterministic JSON text.
  /// @return JSON-formatted string.
  [[nodiscard]] std::string ToJson() const;

  /// @brief Formats this report as human-readable diagnostic text.
  /// @return Multi-line text summary.
  [[nodiscard]] std::string ToText() const;
};

/// @brief One structural driver or load process attached to a signal.
struct SignalDriverLoadEdge {
  ProcessId process = ProcessId::Invalid();  ///< Connected process identifier.
  std::string scope_path;                    ///< Enclosing hierarchical scope path.
  std::string process_kind;          ///< Process category (`"assign"`, `"always_ff"`, etc.).
  std::string source_loc;            ///< Formatted `"file:line"` source location.
  std::vector<std::string> inputs;   ///< Input signal paths read by `process`.
  std::vector<std::string> outputs;  ///< Output signal paths driven by `process`.
};

/// @brief Causal driver and load connectivity report for a hierarchical signal path.
struct SignalConnectivityReport {
  std::string signal_path;          ///< Queried hierarchical signal path.
  std::string current_value;        ///< Formatted current 4-state signal value.
  bool has_x = false;               ///< True if the current value contains any `X` bit.
  bool protected_redacted = false;  ///< True if IEEE 1735 protection redacted internal details.
  std::vector<SignalDriverLoadEdge> drivers;  ///< Structural processes driving this signal.
  std::vector<SignalDriverLoadEdge>
      loads;  ///< Structural processes sensitive to or reading this signal.
};

/// @brief Low-overhead simulation profiler configuration.
struct ProfileOptions {
  bool enabled = false;  ///< Enable runtime CPU, solver, and heap profiling.
  std::optional<std::filesystem::path>
      json_output_path;        ///< Optional destination path for automatic JSON export.
  bool phase_profile = false;  ///< Enable live scheduler phase wall-time profiling.
  double phase_heartbeat_sec =
      0.0;  ///< Optional live heartbeat interval in seconds (`0.0` disables periodic printing).
};

/// @brief Nanosecond wall-time breakdown across scheduler phases and throughput counters.
struct PhaseProfileStats {
  bool enabled = false;              ///< True when live scheduler phase profiling ran.
  uint64_t preponed_sync_ns = 0;     ///< Cumulative Preponed state sync wall time (ns).
  uint64_t preponed_sync_calls = 0;  ///< Total Preponed state sync invocations.
  uint64_t active_eval_ns = 0;            ///< Cumulative Active region evaluation wall time (ns).
  uint64_t active_eval_calls = 0;         ///< Total Active region wave evaluations.
  uint64_t active_comb_eval_ns = 0;       ///< Cumulative Active comb/RTL wave wall time (ns).
  uint64_t active_comb_eval_calls = 0;    ///< Total Active comb/RTL wave evaluations.
  uint64_t active_ff_eval_ns = 0;         ///< Cumulative Active batched/parallel FF wall time (ns).
  uint64_t active_ff_eval_calls = 0;      ///< Total Active batched/parallel FF wave evaluations.
  uint64_t active_hvl_exec_ns = 0;        ///< Cumulative Active/Reactive HVL/procedural wall time (ns).
  uint64_t active_hvl_exec_calls = 0;     ///< Total Active/Reactive HVL/procedural executions.
  uint64_t active_net_resolve_ns = 0;     ///< Cumulative multi-driver/switch net resolution time (ns).
  uint64_t active_net_resolve_calls = 0;  ///< Total multi-driver/switch net resolution calls.
  uint64_t active_clocking_wakeup_ns = 0;  ///< Cumulative clocking/event/cond wakeup wall time (ns).
  uint64_t active_clocking_wakeup_calls = 0;  ///< Total clocking/event/cond wakeup invocations.
  uint64_t nba_commit_ns = 0;        ///< Cumulative NBA queue commit wall time (ns).
  uint64_t nba_commit_calls = 0;     ///< Total NBA region drain executions.
  uint64_t signal_fanout_ns = 0;     ///< Cumulative `OnSignalChanged` fanout wall time (ns).
  uint64_t signal_fanout_calls = 0;  ///< Total `OnSignalChanged` invocations.
  uint64_t sva_eval_ns = 0;          ///< Cumulative concurrent SVA tick wall time (ns).
  uint64_t sva_eval_calls = 0;       ///< Total `EvaluatePendingSvaTicks` invocations.
  uint64_t hvl_gc_ns = 0;            ///< Cumulative HVL mark-and-sweep GC wall time (ns).
  uint64_t hvl_gc_calls = 0;         ///< Total timed GC invocations.
  uint64_t event_cov_ns = 0;         ///< Cumulative event covergroup sampling wall time (ns).
  uint64_t event_cov_calls = 0;      ///< Total event covergroup sample batches.
  uint64_t wave_dump_ns = 0;         ///< Cumulative VCD/hook waveform dump wall time (ns).
  uint64_t wave_dump_calls = 0;      ///< Total timed waveform dump callbacks.
  uint64_t total_timesteps = 0;      ///< Total settled simulation timesteps.
  uint64_t total_dirty_signals_synced = 0;  ///< Total dirty packed signals copied on Preponed sync.
  uint64_t total_gc_runs = 0;               ///< Total HVL GC collections executed.
};

/// @brief Per-process CPU execution profile entry.
struct ProcessProfileEntry {
  ProcessId id = ProcessId::Invalid();  ///< Process identifier.
  std::string scope_path;               ///< Enclosing hierarchical scope path.
  std::string module_name;              ///< Enclosing module definition name.
  std::string kind;         ///< Process category (`"always_comb"`, `"always_ff"`, etc.).
  std::string source_loc;   ///< Formatted `"file:line"` location.
  uint64_t call_count = 0;  ///< Number of scheduler activations.
  uint64_t total_ns = 0;    ///< Cumulative wall time spent in this process (nanoseconds).
  uint64_t max_ns = 0;      ///< Single-activation maximum duration (nanoseconds).
};

/// @brief Per-module aggregated CPU execution profile entry.
struct ModuleProfileEntry {
  std::string scope_path;      ///< Instance scope path.
  std::string module_name;     ///< Module definition name.
  uint64_t process_count = 0;  ///< Number of profiled processes in this scope.
  uint64_t total_calls = 0;    ///< Total scheduler activations across processes in this scope.
  uint64_t total_ns = 0;  ///< Cumulative wall time across processes in this scope (nanoseconds).
};

/// @brief Per-class constraint solver (`randomize()`) profile entry.
struct ConstraintProfileEntry {
  std::string class_name;    ///< Randomized class name (or `"std::randomize"`).
  uint64_t call_count = 0;   ///< Total `randomize()` invocations.
  uint64_t sat_count = 0;    ///< Count of satisfiable solves.
  uint64_t unsat_count = 0;  ///< Count of unsatisfiable solves.
  uint64_t total_ns = 0;     ///< Cumulative solver wall time (nanoseconds).
  uint64_t max_ns = 0;       ///< Maximum single-solve wall time (nanoseconds).
};

/// @brief Per-class live HVL heap allocation profile entry.
struct ClassHeapProfileEntry {
  std::string class_name;        ///< SystemVerilog class name.
  uint64_t live_objects = 0;     ///< Currently live heap instances of this class.
  uint64_t total_allocated = 0;  ///< Cumulative allocated instances of this class.
  uint64_t live_bytes = 0;       ///< Estimated live byte footprint for instances of this class.
};

/// @brief Structured CPU, constraint-solver, and live HVL heap profile report.
struct ProfileReport {
  bool enabled = false;            ///< True if profiling was active during the run.
  uint64_t sim_end_time = 0;       ///< Simulation timestamp when report was captured.
  uint64_t total_deltas = 0;       ///< Total delta cycles executed.
  uint64_t total_profiled_ns = 0;  ///< Sum of profiled process execution time (nanoseconds).
  std::vector<ModuleProfileEntry> modules;     ///< Per-module CPU profile breakdown.
  std::vector<ProcessProfileEntry> processes;  ///< Per-process CPU profile breakdown.
  std::vector<ConstraintProfileEntry>
      constraints;  ///< Per-class constraint-solver profile breakdown.
  std::vector<ClassHeapProfileEntry> heap_classes;  ///< Per-class live heap allocation breakdown.
  uint64_t total_live_objects = 0;                  ///< Total live OOP class objects in `HvlHeap`.
  uint64_t total_live_heap_bytes = 0;               ///< Estimated total live `HvlHeap` bytes.
  uint64_t queue_count = 0;                         ///< Count of live queues in `HvlHeap`.
  uint64_t dyn_array_count = 0;                     ///< Count of live dynamic arrays in `HvlHeap`.
  uint64_t assoc_array_count = 0;   ///< Count of live associative arrays in `HvlHeap`.
  HvlGcStats gc_stats{};            ///< Snapshot of HVL mark-and-sweep GC counters.
  PhaseProfileStats phase_stats{};  ///< Live scheduler phase wall-time breakdown.

  /// @brief Serializes this profile report to deterministic JSON text.
  /// @return JSON-formatted string.
  [[nodiscard]] std::string ToJson() const;

  /// @brief Formats this profile report as a human-readable summary table.
  /// @return Multi-line text summary.
  [[nodiscard]] std::string ToText() const;

  /// @brief Formats this profile report (including scheduler phase timings when enabled) as a
  ///        human-readable summary.
  /// @return Multi-line text summary.
  [[nodiscard]] std::string FormatSummary() const;

  /// @brief Writes the JSON representation of this report to @p path.
  /// @param path Destination filesystem path.
  /// @return `OkStatus()` on success, or an I/O error status.
  [[nodiscard]] Status WriteJson(const std::filesystem::path& path) const;
};

}  // namespace svpp::sim
