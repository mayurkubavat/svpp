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
#include <string>

#include "svpp/base/error.hpp"

namespace svpp::sim {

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
  std::string raw_json;
};

/// Reads and validates the header + checksum of a checkpoint file without loading it.
[[nodiscard]] Result<CheckpointMetadata> InspectCheckpoint(const std::filesystem::path& path);

}  // namespace svpp::sim
