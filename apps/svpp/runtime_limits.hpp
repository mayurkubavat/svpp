/// @file runtime_limits.hpp
/// @brief CLI runtime watchdog, memory-cap options (`--max-*`), and async-signal-safe
///        `SIGINT`/`SIGTERM` cooperative stop guard (`apps/svpp`).

#pragma once

#include <atomic>
#include <csignal>
#include <cstdint>
#include <optional>
#include <string_view>

#include "svpp/base/error.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::cli {

/// CLI runtime safety & memory-cap options (`--max-*`).
struct RuntimeLimitOptions {
  std::optional<uint64_t> max_loop_iters;
  std::optional<uint32_t> max_recursion_depth;
  std::optional<uint64_t> max_deltas_per_time;
  std::optional<uint64_t> max_mem_mb;
  std::optional<uint64_t> max_wave_mb;
  std::optional<uint32_t> wave_max_array_elems;
};

/// Resolves effective per-array waveform element cap from CLI plusarg, `SVPP_WAVE_MAX_ARRAY_ELEMS`
/// environment variable, or default (`65536`, `0` = unlimited).
[[nodiscard]] uint32_t ResolveWaveMaxArrayElems(const RuntimeLimitOptions& limits) noexcept;

/// Consumes one runtime-limit CLI flag (supporting both `--flag N` and `--flag=N`).
[[nodiscard]] bool TryConsumeRuntimeLimitOption(int argc, char** argv, int& i,
                                                RuntimeLimitOptions& out, svpp::Status& err_out);

/// Applies configured runtime watchdog & heap caps onto `RunOptions`.
void ApplyRuntimeLimits(const RuntimeLimitOptions& limits, svpp::sim::RunOptions& opts) noexcept;

/// Applies configured `--max-wave-mb` cap onto a `WaveDb`.
void ApplyWaveDbLimit(const RuntimeLimitOptions& limits, svpp::wavedb::WaveDb& db) noexcept;

/// Returns configured `WaveDb` cap in bytes (`0` if unlimited).
[[nodiscard]] uint64_t WaveDbCapBytes(const RuntimeLimitOptions& limits) noexcept;

/// Help lines for runtime safety options (appended to `sv++ --help`).
[[nodiscard]] std::string_view RuntimeLimitHelpText() noexcept;

/// RAII installer for an async-signal-safe `SIGINT` / `SIGTERM` cooperative stop handler.
class ScopedSignalStopGuard {
 public:
  ScopedSignalStopGuard() noexcept;
  ~ScopedSignalStopGuard() noexcept;

  ScopedSignalStopGuard(const ScopedSignalStopGuard&) = delete;
  ScopedSignalStopGuard& operator=(const ScopedSignalStopGuard&) = delete;

  [[nodiscard]] const std::atomic<bool>* StopFlag() const noexcept;
  [[nodiscard]] int ReceivedSignal() const noexcept;

 private:
#ifdef _WIN32
  void (*prev_sigint_)(int) = SIG_DFL;
  void (*prev_sigterm_)(int) = SIG_DFL;
#else
  struct sigaction prev_sigint_{};
  struct sigaction prev_sigterm_{};
#endif
  bool installed_sigint_ = false;
  bool installed_sigterm_ = false;
};

}  // namespace svpp::cli
