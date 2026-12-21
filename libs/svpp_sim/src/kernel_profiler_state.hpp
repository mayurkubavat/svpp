// =============================================================================
// kernel_profiler_state.hpp — Internal Profiler, Dump Control & Transaction State
// =============================================================================

/// @file kernel_profiler_state.hpp
/// @brief Internal state for low-overhead process/constraint/allocation
///        profiling, `$dumpfile`/`$dumpvars`/`$dumplimit` rules, and
///        transaction stream ID allocation composed into `Kernel::Impl`.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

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
