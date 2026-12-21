// =============================================================================
// svpp/sim/parallel_wave_pool.hpp — Per-Worker Epoch Spin-Barrier Pool
// =============================================================================

/// @file parallel_wave_pool.hpp
/// @brief Low-latency persistent worker pool (`svpp::sim::detail::ParallelWavePool`)
///        with per-worker 64-byte-aligned epoch spin-barriers for parallel RTL
///        combinational and sequential wave evaluation.
///
/// Each worker `w` in `[1, num_threads)` owns a dedicated 64-byte-aligned atomic
/// `epoch` slot so `Dispatch(fn, ctx, active_workers)` wakes only workers
/// `1 .. min(active_workers, num_threads) - 1`. Inactive workers never wake,
/// never touch shared dispatch fields, and cannot race with subsequent
/// dispatches of varying `active_workers`.

#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <thread>
#include <vector>

namespace svpp::sim::detail {

/// @brief Persistent spin-barrier thread pool for deterministic parallel RTL wave execution.
class ParallelWavePool {
 public:
  /// @brief Worker entry-point signature receiving opaque context pointer and worker index.
  using WorkFn = void (*)(void*, uint32_t);

  /// @brief Constructs a wave pool with @p num_threads total participating threads (including the
  ///        caller thread as worker `0`).
  /// @param num_threads Total thread count (clamped to at least `1`).
  explicit ParallelWavePool(uint32_t num_threads);

  /// @brief Destructor signaling shutdown and joining all background worker threads.
  ~ParallelWavePool();

  /// @brief Deleted copy constructor.
  ParallelWavePool(const ParallelWavePool&) = delete;

  /// @brief Deleted copy assignment operator.
  ParallelWavePool& operator=(const ParallelWavePool&) = delete;

  /// @brief Executes @p fn across `min(active_workers, ThreadCount())` workers and waits until all
  ///        participating workers finish.
  /// @param fn Function pointer invoked once per active worker with `(ctx, worker_idx)`.
  /// @param ctx Opaque shared context pointer forwarded to @p fn.
  /// @param active_workers Requested number of participating workers (including caller worker `0`).
  void Dispatch(WorkFn fn, void* ctx, uint32_t active_workers) noexcept;

  /// @brief Returns the total number of threads configured in this pool.
  /// @return Total thread count (including the calling thread).
  [[nodiscard]] uint32_t ThreadCount() const noexcept { return num_threads_; }

 private:
  struct alignas(64) WorkerSlot {
    std::atomic<uint64_t> epoch{0u};
  };

  void WorkerLoop(uint32_t worker_idx) noexcept;

  uint32_t num_threads_ = 1u;
  WorkFn fn_ = nullptr;
  void* ctx_ = nullptr;
  alignas(128) std::atomic<uint32_t> remaining_{0u};
  std::atomic<bool> shutdown_{false};
  std::deque<WorkerSlot> worker_slots_;
  std::vector<std::thread> workers_;
};

}  // namespace svpp::sim::detail
