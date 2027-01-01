/// @file runtime_limits.cpp
/// @brief Implementation of CLI runtime safety limit parsing and cooperative signal stop handling
///        (`apps/svpp`).

#include "runtime_limits.hpp"

#include <fmt/format.h>

#include <charconv>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <system_error>

namespace svpp::cli {

namespace {

static_assert(std::atomic<bool>::is_always_lock_free,
              "std::atomic<bool> must be lock-free for async-signal-safe SIGINT/SIGTERM handling");
static_assert(std::atomic<int>::is_always_lock_free,
              "std::atomic<int> must be lock-free for async-signal-safe SIGINT/SIGTERM handling");

std::atomic<bool> g_sig_stop_requested{false};
std::atomic<int> g_sig_received{0};

extern "C" void SvppSignalStopHandler(int signum) noexcept {
  g_sig_received.store(signum, std::memory_order_relaxed);
  g_sig_stop_requested.store(true, std::memory_order_release);
}

svpp::Result<uint64_t> ParseU64Arg(std::string_view flag, std::string_view raw) {
  if (raw.empty()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                             fmt::format("missing value for '{}'", flag)));
  }
  uint64_t val = 0;
  const char* begin = raw.data();
  const char* end = raw.data() + raw.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val, 10);
  if (ec != std::errc{} || ptr != end) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                          fmt::format("invalid unsigned integer '{}' for '{}'", raw, flag)));
  }
  return val;
}

bool MatchFlagWithValue(int argc, char** argv, int& i, std::string_view flag,
                        std::string_view& val_out, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  if (arg == flag) {
    if (i + 1 >= argc) {
      err_out = std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption, fmt::format("option '{}' requires a value", flag)));
      return true;
    }
    val_out = argv[++i];
    return true;
  }
  if (arg.size() > flag.size() && arg.starts_with(flag) && arg[flag.size()] == '=') {
    val_out = arg.substr(flag.size() + 1u);
    return true;
  }
  return false;
}

}  // namespace

bool TryConsumeRuntimeLimitOption(int argc, char** argv, int& i, RuntimeLimitOptions& out,
                                  svpp::Status& err_out) {
  std::string_view raw;
  if (MatchFlagWithValue(argc, argv, i, "--max-loop-iters", raw, err_out)) {
    if (!err_out.has_value()) {
      return true;
    }
    auto parsed = ParseU64Arg("--max-loop-iters", raw);
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
      return true;
    }
    out.max_loop_iters = *parsed;
    return true;
  }
  if (MatchFlagWithValue(argc, argv, i, "--max-recursion-depth", raw, err_out)) {
    if (!err_out.has_value()) {
      return true;
    }
    auto parsed = ParseU64Arg("--max-recursion-depth", raw);
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
      return true;
    }
    if (*parsed > std::numeric_limits<uint32_t>::max()) {
      err_out = std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("value '{}' out of range for '--max-recursion-depth'", raw)));
      return true;
    }
    out.max_recursion_depth = static_cast<uint32_t>(*parsed);
    return true;
  }
  if (MatchFlagWithValue(argc, argv, i, "--max-deltas-per-time", raw, err_out)) {
    if (!err_out.has_value()) {
      return true;
    }
    auto parsed = ParseU64Arg("--max-deltas-per-time", raw);
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
      return true;
    }
    out.max_deltas_per_time = *parsed;
    return true;
  }
  if (MatchFlagWithValue(argc, argv, i, "--max-mem-mb", raw, err_out)) {
    if (!err_out.has_value()) {
      return true;
    }
    auto parsed = ParseU64Arg("--max-mem-mb", raw);
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
      return true;
    }
    constexpr uint64_t kMaxMiB = std::numeric_limits<uint64_t>::max() / (1024ULL * 1024ULL);
    if (*parsed > kMaxMiB) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("value '{}' out of range for '--max-mem-mb'", raw)));
      return true;
    }
    out.max_mem_mb = *parsed;
    return true;
  }
  if (MatchFlagWithValue(argc, argv, i, "--max-wave-mb", raw, err_out)) {
    if (!err_out.has_value()) {
      return true;
    }
    auto parsed = ParseU64Arg("--max-wave-mb", raw);
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
      return true;
    }
    constexpr uint64_t kMaxMiB = std::numeric_limits<uint64_t>::max() / (1024ULL * 1024ULL);
    if (*parsed > kMaxMiB) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("value '{}' out of range for '--max-wave-mb'", raw)));
      return true;
    }
    out.max_wave_mb = *parsed;
    return true;
  }
  return false;
}

uint32_t ResolveWaveMaxArrayElems(const RuntimeLimitOptions& limits) noexcept {
  if (limits.wave_max_array_elems.has_value()) {
    return *limits.wave_max_array_elems;
  }
  if (const char* env = std::getenv("SVPP_WAVE_MAX_ARRAY_ELEMS"); env != nullptr && *env != '\0') {
    const std::string_view raw(env);
    uint32_t val = 0u;
    const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), val, 10);
    if (ec == std::errc{} && ptr == raw.data() + raw.size()) {
      return val;
    }
  }
  return svpp::wavedb::kDefaultWaveMaxArrayElems;
}

void ApplyRuntimeLimits(const RuntimeLimitOptions& limits, svpp::sim::RunOptions& opts) noexcept {
  if (limits.max_loop_iters.has_value()) {
    opts.max_loop_iters = *limits.max_loop_iters;
  }
  if (limits.max_recursion_depth.has_value()) {
    opts.max_recursion_depth = *limits.max_recursion_depth;
  }
  if (limits.max_deltas_per_time.has_value()) {
    opts.max_deltas_per_time = *limits.max_deltas_per_time;
  }
  if (limits.max_mem_mb.has_value()) {
    opts.max_mem_mb = *limits.max_mem_mb;
  }
  opts.wave_max_array_elems = ResolveWaveMaxArrayElems(limits);
}

void ApplyWaveDbLimit(const RuntimeLimitOptions& limits, svpp::wavedb::WaveDb& db) noexcept {
  if (limits.max_wave_mb.has_value()) {
    db.SetMemoryCapMb(*limits.max_wave_mb);
  }
  db.SetMaxArrayElems(ResolveWaveMaxArrayElems(limits));
}

uint64_t WaveDbCapBytes(const RuntimeLimitOptions& limits) noexcept {
  if (!limits.max_wave_mb.has_value()) {
    return 0u;
  }
  constexpr uint64_t kBytesPerMiB = 1024ULL * 1024ULL;
  constexpr uint64_t kMaxMiB = std::numeric_limits<uint64_t>::max() / kBytesPerMiB;
  if (*limits.max_wave_mb > kMaxMiB) {
    return std::numeric_limits<uint64_t>::max();
  }
  return (*limits.max_wave_mb) * kBytesPerMiB;
}

std::string_view RuntimeLimitHelpText() noexcept {
  return "  --max-loop-iters <N>    Procedural loop watchdog limit (default: 10000000, 0=off)\n"
         "  --max-recursion-depth <N> Function/task recursion cap (default: 256, 0=off)\n"
         "  --max-deltas-per-time <N> Delta-cycle oscillation cap (default: 100000, 0=off)\n"
         "  --max-mem-mb <N>        HvlHeap dynamic memory cap in MiB (default: 0=off)\n"
         "  --max-wave-mb <N>       WaveDb memory cap in MiB with clean truncation (default: "
         "0=off)\n";
}

ScopedSignalStopGuard::ScopedSignalStopGuard() noexcept {
  g_sig_received.store(0, std::memory_order_relaxed);
  g_sig_stop_requested.store(false, std::memory_order_release);

#ifdef _WIN32
  if (auto* prev = std::signal(SIGINT, &SvppSignalStopHandler); prev != SIG_ERR) {
    prev_sigint_ = prev;
    installed_sigint_ = true;
  }
  if (auto* prev = std::signal(SIGTERM, &SvppSignalStopHandler); prev != SIG_ERR) {
    prev_sigterm_ = prev;
    installed_sigterm_ = true;
  }
#else
  struct sigaction sa{};
  sa.sa_handler = &SvppSignalStopHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;

  if (sigaction(SIGINT, &sa, &prev_sigint_) == 0) {
    installed_sigint_ = true;
  }
  if (sigaction(SIGTERM, &sa, &prev_sigterm_) == 0) {
    installed_sigterm_ = true;
  }
#endif
}

ScopedSignalStopGuard::~ScopedSignalStopGuard() noexcept {
#ifdef _WIN32
  if (installed_sigint_) {
    (void)std::signal(SIGINT, prev_sigint_);
  }
  if (installed_sigterm_) {
    (void)std::signal(SIGTERM, prev_sigterm_);
  }
#else
  if (installed_sigint_) {
    (void)sigaction(SIGINT, &prev_sigint_, nullptr);
  }
  if (installed_sigterm_) {
    (void)sigaction(SIGTERM, &prev_sigterm_, nullptr);
  }
#endif
}

const std::atomic<bool>* ScopedSignalStopGuard::StopFlag() const noexcept {
  return &g_sig_stop_requested;
}

int ScopedSignalStopGuard::ReceivedSignal() const noexcept {
  return g_sig_received.load(std::memory_order_relaxed);
}

}  // namespace svpp::cli
