// =============================================================================
// svpp/sim/checkpoint.hpp — Deterministic Disk Checkpoint & Restart Metadata
// =============================================================================

/// @file checkpoint.hpp
/// @brief Deterministic simulation checkpoint serialization hooks and metadata
///        inspection utilities (`svpp::sim::CheckpointMetadata`,
///        `svpp::sim::VpiCheckpointHook`, `svpp::sim::InspectCheckpoint`).
///
/// Serializes and restores the complete deterministic runtime state of a
/// `svpp::sim::Kernel` to and from a framed binary file with a JSON metadata
/// header and an FNV-1a integrity checksum:
/// - 16-byte magic header (`"SVPP_CKPT_V1\0\0\0\0"`)
/// - 4-byte format version (`1`)
/// - 4-byte JSON header length followed by a JSON metadata summary
/// - 8-byte binary payload length followed by design fingerprint, time/delta
///   counters, PRNG state, 4-state signals, force planes, string signals,
///   memory arrays, multi-driver net slots, process frames, and event queues
/// - 8-byte FNV-1a 64-bit integrity checksum over the header and payload
///
/// Resuming a checkpoint via `--restart <ckpt>` or `Kernel::LoadCheckpoint`
/// produces bit-for-bit identical simulation state and output to an
/// uninterrupted run.

#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "svpp/base/error.hpp"

namespace svpp::sim {

/// @brief Optional checkpoint serialization and re-binding hook for VPI sessions.
///
/// Implemented by `VpiSession` (`libs/svpp_vpi`) so `svpp_sim` stays decoupled
/// from VPI headers while preserving VPI callback and handle metadata across
/// checkpoint/restart boundaries.
class VpiCheckpointHook {
 public:
  /// @brief Virtual destructor.
  virtual ~VpiCheckpointHook() = default;

  /// @brief Serializes live VPI callback and handle metadata into a byte buffer.
  /// @return Serialized VPI metadata bytes, or an error status on failure.
  [[nodiscard]] virtual Result<std::vector<uint8_t>> SerializeMetadata() const {
    return std::vector<uint8_t>{};
  }

  /// @brief Restores VPI metadata from a checkpoint payload at @p restored_time.
  /// @param data Serialized VPI metadata bytes previously produced by `SerializeMetadata()`.
  /// @param restored_time Simulation timestamp restored from the checkpoint.
  /// @return `OkStatus()` on success, or an error status if restoration fails.
  [[nodiscard]] virtual Status RestoreMetadata(std::span<const uint8_t> data,
                                               uint64_t restored_time) {
    (void)data;
    (void)restored_time;
    return OkStatus();
  }
};

/// @brief Human-inspectable summary decoded from a checkpoint's framed JSON header.
struct CheckpointMetadata {
  uint32_t version = 0;              ///< Checkpoint binary schema version number.
  uint64_t time = 0;                 ///< Simulation timestamp at checkpoint capture.
  uint32_t current_delta = 0;        ///< Delta-cycle index within `time`.
  uint64_t delta_count = 0;          ///< Cumulative delta cycles executed prior to capture.
  uint64_t prng_state = 0;           ///< Deterministic kernel PRNG state word.
  uint64_t design_hash = 0;          ///< Elaborated design fingerprint hash for restart validation.
  uint64_t signal_count = 0;         ///< Number of serialized scalar/vector signals.
  uint64_t array_count = 0;          ///< Number of serialized unpacked memory arrays.
  uint64_t forced_count = 0;         ///< Number of signals with active force planes.
  uint64_t hvl_object_count = 0;     ///< Number of live HVL class objects captured.
  uint64_t hvl_container_count = 0;  ///< Number of live HVL dynamic containers captured.
  uint64_t active_proc_count = 0;    ///< Number of active or waiting simulation processes.
  bool has_upf_state = false;        ///< True if serialized IEEE 1801 UPF state is embedded.
  bool has_dpi_meta = false;         ///< True if serialized DPI-C runtime metadata is embedded.
  bool has_vpi_meta = false;         ///< True if serialized VPI session metadata is embedded.
  std::string raw_json;              ///< Unmodified JSON metadata header string.
};

/// @brief Default maximum serialized binary checkpoint payload size in bytes (4 GiB).
inline constexpr uint64_t kDefaultMaxCheckpointBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;

/// @brief Reads and validates the header and FNV-1a checksum of a checkpoint file without loading
///        its runtime payload into a kernel.
/// @param path Filesystem path to the checkpoint file to inspect.
/// @param max_payload_bytes Maximum allowed binary payload size in bytes (`0` = unlimited).
/// @return Decoded `CheckpointMetadata` on success, or an I/O / integrity / resource-limit error.
[[nodiscard]] Result<CheckpointMetadata> InspectCheckpoint(
    const std::filesystem::path& path,
    uint64_t max_payload_bytes = kDefaultMaxCheckpointBytes);

}  // namespace svpp::sim
