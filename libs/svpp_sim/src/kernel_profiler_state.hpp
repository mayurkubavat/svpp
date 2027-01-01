// =============================================================================
// kernel_profiler_state.hpp — Internal Profiler, Dump Control & Transaction State
// =============================================================================

/// @file kernel_profiler_state.hpp
/// @brief Internal state for low-overhead process/constraint/allocation
///        profiling, `$dumpfile`/`$dumpvars`/`$dumplimit` rules, and
///        transaction stream ID allocation composed into `Kernel::Impl`.

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/sim/profiler_debug.hpp"
#include "svpp/sim/vcd.hpp"

namespace svpp::sim::detail {

/// Profiler, waveform dump rule, and transaction stream state composed into `Kernel::Impl`.
struct ProfilerRuntimeState {
  struct ProcProfileCounter {
    uint64_t call_count = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;
  };

  struct ConstraintProfileCounter {
    uint64_t call_count = 0;
    uint64_t sat_count = 0;
    uint64_t unsat_count = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;
  };

  bool profiler_enabled = false;
  bool phase_profile_enabled_ = false;
  bool mem_profile_enabled_ = false;
  bool serial_top_enabled_ = false;
  double phase_heartbeat_sec_ = 0.0;
  double extra_heartbeat_interval_sec_ = 1.0;
  std::chrono::steady_clock::time_point phase_last_heartbeat_{};
  std::chrono::steady_clock::time_point extra_heartbeat_last_emit_{};
  std::optional<size_t> cached_static_edge_waiter_entries_;
  PhaseProfileStats phase_stats_{};
  std::optional<std::filesystem::path> profile_json_path;
  std::vector<ProcProfileCounter> proc_profile;
  std::unordered_map<std::string, ConstraintProfileCounter> constraint_profile;
  std::vector<uint64_t> class_alloc_counts;
  std::filesystem::path pending_dumpfile_path;
  std::vector<VcdDumpRule> dump_rules;
  uint64_t pending_dump_limit_bytes = 0;
  bool dump_rules_configured = false;
  uint64_t next_tr_id = 1;
};

}  // namespace svpp::sim::detail
