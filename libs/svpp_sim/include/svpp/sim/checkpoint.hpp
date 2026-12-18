// =============================================================================
// svpp/sim/checkpoint.hpp — Deterministic Disk Checkpoint & Restart Metadata
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Serializes and restores the complete deterministic runtime state of a
// `svpp::sim::Kernel` to/from a framed binary file with a JSON metadata header
// and an FNV-1a integrity checksum:
//
//   [16B Magic "SVPP_CKPT_V1\0\0\0\0"]
//   [4B  Version = 1]
//   [4B  JSON Header Length] [JSON metadata summary (time, delta, counts, hash)]
//   [8B  Binary Payload Length]
//   [Binary Payload:]
//     - Design fingerprint hash (validates design compatibility on restart)
//     - Time, delta_count, current_delta, prng_state, flags
//     - All signals (driven 4-state planes + active force planes + string signals)
//     - All memory arrays (all unpacked array elements, 4-state)
//     - Multi-driver net slots (`net_drivers`)
//     - All process runtimes (flags, locals, deterministic `IrStmt` frame stacks)
//     - Active/inactive queues, NBA queues, dynamic event waiters, time wheel
//   [8B  FNV-1a 64-bit Checksum over header + payload]
//
// Resuming a checkpoint via `--restart <ckpt>` or `Kernel::LoadCheckpoint`
// produces bit-for-bit identical simulation state and output to an uninterrupted
// run.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "svpp/base/error.hpp"

namespace svpp::sim {

/// Optional checkpoint serialization/re-binding hook implemented by `VpiSession` (`libs/svpp_vpi`)
/// so `svpp_sim` stays decoupled from VPI headers while preserving VPI callback/handle metadata.
class VpiCheckpointHook {
 public:
  virtual ~VpiCheckpointHook() = default;
  [[nodiscard]] virtual Result<std::vector<uint8_t>> SerializeMetadata() const noexcept {
    return std::vector<uint8_t>{};
  }
  [[nodiscard]] virtual Status RestoreMetadata(std::span<const uint8_t> data,
                                               uint64_t restored_time) noexcept {
    (void)data;
    (void)restored_time;
    return OkStatus();
  }
};

/// Human-inspectable summary decoded from a checkpoint's framed JSON header.
struct CheckpointMetadata {
  uint32_t version = 0;
  uint64_t time = 0;
  uint32_t current_delta = 0;
  uint64_t delta_count = 0;
  uint64_t prng_state = 0;
  uint64_t design_hash = 0;
  uint64_t signal_count = 0;
  uint64_t array_count = 0;
  uint64_t forced_count = 0;
  uint64_t hvl_object_count = 0;
  uint64_t hvl_container_count = 0;
  uint64_t active_proc_count = 0;
  bool has_upf_state = false;
  bool has_dpi_meta = false;
  bool has_vpi_meta = false;
  std::string raw_json;
};

/// Reads and validates the header + checksum of a checkpoint file without loading it.
[[nodiscard]] Result<CheckpointMetadata> InspectCheckpoint(const std::filesystem::path& path);

}  // namespace svpp::sim
