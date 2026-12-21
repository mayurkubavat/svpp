/// @file kernel_safety.cpp
/// @brief Runtime watchdogs (external stop, loop/recursion/heap budgets) and output flush/close
/// hooks.

#include <fmt/format.h>

#include "kernel_internal.hpp"

namespace svpp::sim {

bool Kernel::Impl::CheckExternalStop() noexcept {
  if (owner_kernel_ != nullptr && owner_kernel_->IsStopRequested()) {
    stopped_externally = true;
    stop_requested = true;
    return true;
  }
  return false;
}

bool Kernel::Impl::CheckLoopBudget(uint64_t& iter_count, SourceLoc loc) {
  ++iter_count;
  if ((iter_count & 0x3FFu) == 0u && CheckExternalStop()) {
    return false;
  }
  const uint64_t limit = (owner_kernel_ != nullptr) ? owner_kernel_->options_.max_loop_iters : 0u;
  if (limit > 0u && iter_count > limit) {
    if (!runtime_error.has_value()) {
      const uint64_t cur_time = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
      runtime_error = Error::Make(
          ErrorCode::kWatchdogTimeout,
          fmt::format("procedural loop iteration limit ({}) exceeded at time {}", limit, cur_time),
          loc);
    }
    stop_requested = true;
    return false;
  }
  return true;
}

uint32_t Kernel::Impl::ActiveTaskCallDepth(ProcessId pid) const noexcept {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return 0u;
  }
  uint32_t depth = 0u;
  for (const ExecFrame& f : procs[pid.Index()].frames) {
    if (f.kind == ExecFrame::Kind::kTaskCall) {
      ++depth;
    }
  }
  return depth;
}

bool Kernel::Impl::CheckRecursionDepth(std::string_view sub_name, SourceLoc loc) {
  const uint32_t limit =
      (owner_kernel_ != nullptr) ? owner_kernel_->options_.max_recursion_depth : 256u;
  if (limit == 0u) {
    return true;
  }
  const uint32_t depth = ActiveTaskCallDepth(current_proc_) + sync_call_depth;
  if (depth >= limit) {
    if (!runtime_error.has_value()) {
      runtime_error = Error::Make(
          ErrorCode::kResourceLimit,
          fmt::format("call-stack recursion depth limit ({}) exceeded in '{}'", limit, sub_name),
          loc);
    }
    stop_requested = true;
    return false;
  }
  return true;
}

bool Kernel::Impl::CheckHeapBudget(uint64_t extra_bytes, SourceLoc loc) {
  if (hvl_heap.TryAccountBytes(extra_bytes)) {
    return true;
  }
  if (!runtime_error.has_value()) {
    runtime_error =
        Error::Make(ErrorCode::kResourceLimit,
                    fmt::format("HvlHeap memory limit exceeded (cap={} bytes, used={} bytes, "
                                "requested={} bytes)",
                                hvl_heap.MemoryCapBytes(), hvl_heap.EstimatedBytes(), extra_bytes),
                    loc);
  }
  stop_requested = true;
  return false;
}

void Kernel::Impl::ReportHeapLimitIfExceeded(SourceLoc loc) {
  if (!hvl_heap.IsMemoryLimitExceeded()) {
    return;
  }
  if (!runtime_error.has_value()) {
    runtime_error =
        Error::Make(ErrorCode::kResourceLimit,
                    fmt::format("HvlHeap memory limit exceeded (cap={} bytes, used={} bytes)",
                                hvl_heap.MemoryCapBytes(), hvl_heap.EstimatedBytes()),
                    loc);
  }
  stop_requested = true;
}

void Kernel::Impl::FlushAndCloseOutputs() noexcept {
  vcd.Flush();
  for (auto& ch : mcd_channels) {
    if (ch != nullptr && ch->stream.is_open()) {
      ch->stream.flush();
    }
  }
  for (auto& [fd, of] : open_files) {
    (void)fd;
    if (of != nullptr && of->stream.is_open()) {
      of->stream.flush();
    }
  }
}

}  // namespace svpp::sim
