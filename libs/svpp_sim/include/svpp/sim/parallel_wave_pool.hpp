// =============================================================================
// svpp/sim/parallel_wave_pool.hpp — Per-Worker Epoch Spin-Barrier Pool
// =============================================================================
//
// Persistent thread pool for parallel RTL combinational/sequential wave
// evaluation. Each worker `w in [1, num_threads)` owns a dedicated 64B-aligned
// atomic `epoch` slot so `Dispatch(fn, ctx, active_workers)` wakes ONLY
// workers `1 .. min(active_workers, num_threads) - 1`. Inactive workers never
// wake, never touch `fn_`/`ctx_`/`remaining_`, and cannot race with subsequent
// dispatches of varying `active_workers`.
// =============================================================================

#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <thread>
#include <vector>

namespace svpp::sim::detail {

class ParallelWavePool {
 public:
  using WorkFn = void (*)(void*, uint32_t);

  explicit ParallelWavePool(uint32_t num_threads);
  ~ParallelWavePool();

  ParallelWavePool(const ParallelWavePool&) = delete;
  ParallelWavePool& operator=(const ParallelWavePool&) = delete;

  void Dispatch(WorkFn fn, void* ctx, uint32_t active_workers) noexcept;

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
