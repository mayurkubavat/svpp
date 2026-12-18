// =============================================================================
// svpp/sim/profiler_debug.hpp — Simulation Profiler, Hung-Process Introspection,
//                               Driver/Load Trace & Waveform Transaction Events
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides four runtime observability & debug subsystems on `svpp::sim::Kernel`:
//   1. Low-overhead CPU/wall-time, constraint-solver (`randomize()`), and live
//      per-class heap object/byte profiler (`ProfileOptions` / `ProfileReport`),
//      controllable via `RunOptions::profile` or `+svpp_profile` /
//      `+svpp_profile_json=<path>`.
//   2. Hung-process & UVM objection call-stack introspection (`HungProcessReport`)
//      reporting every active/waiting process, its wait condition/sensitivity,
//      and call-stack frames (with IEEE 1735 redaction on protected scopes).
//   3. Structural & live driver/load connectivity tracing (`SignalConnectivityReport`).
//   4. Runtime waveform dump control (`DumpControlEvent`) and transaction stream
//      recording (`TransactionEvent`) forwarded via `PhaseHook`.
// =============================================================================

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

/// Runtime `$dumpfile`/`$dumpvars`/`$dumpoff`/`$dumpon`/`$dumplimit`/`$dumpflush` event.
struct DumpControlEvent {
  enum class Kind : uint8_t {
    kDumpFile = 0,
    kDumpVars,
    kDumpOff,
    kDumpOn,
    kDumpLimit,
    kDumpFlush,
  };
  Kind kind = Kind::kDumpVars;
  uint64_t time = 0;
  std::string path;
  uint32_t level = 0;
  uint64_t limit_bytes = 0;
  std::vector<std::string> targets;
};

/// Runtime waveform transaction stream event (`$svpp_tr_begin` / `$svpp_tr_end` / C++ API).
struct TransactionEvent {
  uint64_t id = 0;
  bool is_begin = true;
  uint64_t time = 0;
  std::string stream;
  std::string label;
  std::string status;
  uint64_t parent_id = 0;
  std::vector<std::pair<std::string, std::string>> attributes;
};

/// Single active call-stack frame inside a procedural process.
struct CallStackFrame {
  std::string name;
  std::string frame_kind;
  std::string source_loc;
};

/// Detailed state of one active or waiting simulation process.
struct ProcessDebugInfo {
  ProcessId id = ProcessId::Invalid();
  std::string scope_path;
  std::string process_kind;
  std::string state;
  std::string wait_reason;
  bool is_hung_candidate = false;
  std::vector<CallStackFrame> stack_frames;
};

/// Live UVM objection object discovered during hung-process / end-of-test introspection.
struct ActiveObjectionInfo {
  std::string class_name;
  ObjectId object_id = ObjectId::Invalid();
  std::string name;
  int64_t raised_count = 0;
};

/// Structured hung-process & UVM objection call-stack introspection snapshot.
struct HungProcessReport {
  uint64_t time = 0;
  uint32_t delta = 0;
  std::vector<ProcessDebugInfo> active_processes;
  std::vector<ProcessDebugInfo> hung_processes;
  std::vector<ActiveObjectionInfo> active_objections;

  [[nodiscard]] std::string ToJson() const;
  [[nodiscard]] std::string ToText() const;
};

/// One structural driver or load process attached to a signal.
struct SignalDriverLoadEdge {
  ProcessId process = ProcessId::Invalid();
  std::string scope_path;
  std::string process_kind;
  std::string source_loc;
  std::vector<std::string> inputs;
  std::vector<std::string> outputs;
};

/// Causal driver & load connectivity report for a hierarchical signal path.
struct SignalConnectivityReport {
  std::string signal_path;
  std::string current_value;
  bool has_x = false;
  bool protected_redacted = false;
  std::vector<SignalDriverLoadEdge> drivers;
  std::vector<SignalDriverLoadEdge> loads;
};

/// Low-overhead simulation profiler configuration.
struct ProfileOptions {
  bool enabled = false;
  std::optional<std::filesystem::path> json_output_path;
};

struct ProcessProfileEntry {
  ProcessId id = ProcessId::Invalid();
  std::string scope_path;
  std::string module_name;
  std::string kind;
  std::string source_loc;
  uint64_t call_count = 0;
  uint64_t total_ns = 0;
  uint64_t max_ns = 0;
};

struct ModuleProfileEntry {
  std::string scope_path;
  std::string module_name;
  uint64_t process_count = 0;
  uint64_t total_calls = 0;
  uint64_t total_ns = 0;
};

struct ConstraintProfileEntry {
  std::string class_name;
  uint64_t call_count = 0;
  uint64_t sat_count = 0;
  uint64_t unsat_count = 0;
  uint64_t total_ns = 0;
  uint64_t max_ns = 0;
};

struct ClassHeapProfileEntry {
  std::string class_name;
  uint64_t live_objects = 0;
  uint64_t total_allocated = 0;
  uint64_t live_bytes = 0;
};

/// Structured CPU, constraint-solver, and live HVL heap profile report.
struct ProfileReport {
  bool enabled = false;
  uint64_t sim_end_time = 0;
  uint64_t total_deltas = 0;
  uint64_t total_profiled_ns = 0;
  std::vector<ModuleProfileEntry> modules;
  std::vector<ProcessProfileEntry> processes;
  std::vector<ConstraintProfileEntry> constraints;
  std::vector<ClassHeapProfileEntry> heap_classes;
  uint64_t total_live_objects = 0;
  uint64_t total_live_heap_bytes = 0;
  uint64_t queue_count = 0;
  uint64_t dyn_array_count = 0;
  uint64_t assoc_array_count = 0;
  HvlGcStats gc_stats{};

  [[nodiscard]] std::string ToJson() const;
  [[nodiscard]] std::string ToText() const;
  [[nodiscard]] Status WriteJson(const std::filesystem::path& path) const;
};

}  // namespace svpp::sim
