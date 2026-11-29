// =============================================================================
// svpp/sc/tlm_dmi.hpp — IEEE 1666 TLM-2.0 Direct Memory Interface (DMI) &
// Temporal Decoupling (`TlmQuantumKeeper`) Bridged to `sv++` Simulation Time
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Pure C++23 (`-fno-exceptions -fno-rtti`, zero `<systemc>` header deps)
// implementation of IEEE 1666-2023 §11 TLM-2.0 Direct Memory Interface (DMI)
// and `tlm_utils::tlm_quantumkeeper` temporal decoupling:
//   1. `TlmDmiDescriptor`: mirrors `tlm::tlm_dmi` (`dmi_ptr`, `start_address`,
//      `end_address`, `granted_access`, `read_latency`, `write_latency`).
//   2. `TlmMemoryTarget`: blocking transport (`BTransport`), DMI grant
//      (`GetDirectMemPtr`), and range invalidation (`InvalidateDirectMemPtr`)
//      broadcasting to all registered initiators.
//   3. `TlmInitiatorDmiCache`: multi-region DMI cache supporting direct pointer
//      read/write fast paths, automatic `BTransport` slow-path fallback on miss
//      or after range invalidation, and `TlmQuantumKeeper` latency accounting.
//   4. `TlmQuantumKeeper`: `Inc`, `NeedSync`, `Sync`, `GetLocalTime`,
//      `GetCurrentTime`, `Set`, `SetAndSync`, `Reset`, with optional sync hook
//      bridging directly onto `svpp::sim::Kernel` simulation time.
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace svpp::sc {

/// Minimal TLM-2.0 generic payload mirroring `tlm::tlm_generic_payload`.
enum class TlmCommand : uint8_t {
  kRead,
  kWrite,
  kIgnore,
};

enum class TlmResponseStatus : uint8_t {
  kIncomplete,
  kOk,
  kAddressError,
  kCommandError,
};

struct TlmPayload {
  TlmCommand command = TlmCommand::kRead;
  uint64_t address = 0;
  std::vector<uint8_t> data;
  TlmResponseStatus status = TlmResponseStatus::kIncomplete;
  bool dmi_allowed = false;
};

/// IEEE 1666 TLM-2.0 DMI access permissions (`tlm::tlm_dmi::dmi_access_e`).
enum class TlmDmiAccess : uint8_t {
  kNone = 0,
  kRead = 1,
  kWrite = 2,
  kReadWrite = 3,
};

/// IEEE 1666 TLM-2.0 DMI descriptor (`tlm::tlm_dmi`).
struct TlmDmiDescriptor {
  uint8_t* dmi_ptr = nullptr;
  uint64_t start_address = 0;
  uint64_t end_address = 0;
  TlmDmiAccess granted_access = TlmDmiAccess::kNone;
  uint64_t read_latency = 0;
  uint64_t write_latency = 0;

  [[nodiscard]] bool IsReadAllowed() const noexcept {
    return dmi_ptr != nullptr &&
           (granted_access == TlmDmiAccess::kRead || granted_access == TlmDmiAccess::kReadWrite);
  }
  [[nodiscard]] bool IsWriteAllowed() const noexcept {
    return dmi_ptr != nullptr &&
           (granted_access == TlmDmiAccess::kWrite || granted_access == TlmDmiAccess::kReadWrite);
  }
  [[nodiscard]] bool Covers(uint64_t addr, size_t len) const noexcept {
    if (dmi_ptr == nullptr || len == 0u || addr < start_address) {
      return false;
    }
    const uint64_t last = addr + static_cast<uint64_t>(len) - 1u;
    return last >= addr && last <= end_address;
  }
};

/// IEEE 1666 TLM-2.0 `tlm_utils::tlm_quantumkeeper` temporal-decoupling tracker bridged to
/// `sv++` simulation time.
class TlmQuantumKeeper {
 public:
  using SyncCallback = std::function<void(uint64_t synced_sim_time)>;

  explicit TlmQuantumKeeper(uint64_t global_quantum = 100, uint64_t initial_sim_time = 0) noexcept
      : global_quantum_(global_quantum), sim_time_(initial_sim_time) {}

  void SetGlobalQuantum(uint64_t q) noexcept { global_quantum_ = q; }
  [[nodiscard]] uint64_t GlobalQuantum() const noexcept { return global_quantum_; }

  void AttachSimSync(uint64_t current_sim_time, SyncCallback on_sync) {
    sim_time_ = current_sim_time;
    on_sync_ = std::move(on_sync);
  }

  void UpdateSimTime(uint64_t current_sim_time) noexcept {
    if (current_sim_time > sim_time_) {
      sim_time_ = current_sim_time;
    }
  }

  void Reset() noexcept { local_offset_ = 0; }
  void Set(uint64_t local_offset) noexcept { local_offset_ = local_offset; }
  void Inc(uint64_t delay) noexcept { local_offset_ += delay; }

  [[nodiscard]] uint64_t LocalOffset() const noexcept { return local_offset_; }
  [[nodiscard]] uint64_t GetLocalTime() const noexcept { return local_offset_; }
  [[nodiscard]] uint64_t GetSimTime() const noexcept { return sim_time_; }
  [[nodiscard]] uint64_t GetCurrentTime() const noexcept { return sim_time_ + local_offset_; }

  [[nodiscard]] bool NeedSync() const noexcept {
    return global_quantum_ > 0u && local_offset_ >= global_quantum_;
  }

  uint64_t Sync() {
    const uint64_t flushed = local_offset_;
    sim_time_ += flushed;
    local_offset_ = 0;
    ++sync_count_;
    if (on_sync_) {
      on_sync_(sim_time_);
    }
    return flushed;
  }

  void SetAndSync(uint64_t local_offset) {
    Set(local_offset);
    if (NeedSync()) {
      (void)Sync();
    }
  }

  [[nodiscard]] uint64_t SyncCount() const noexcept { return sync_count_; }

 private:
  uint64_t global_quantum_ = 100;
  uint64_t sim_time_ = 0;
  uint64_t local_offset_ = 0;
  uint64_t sync_count_ = 0;
  SyncCallback on_sync_;
};

/// IEEE 1666 TLM-2.0 memory target supporting `BTransport`, `GetDirectMemPtr`, and
/// `InvalidateDirectMemPtr`.
class TlmMemoryTarget {
 public:
  using InvalidateCallback = std::function<void(uint64_t start_range, uint64_t end_range)>;

  TlmMemoryTarget(uint64_t base_address, size_t size_bytes, uint64_t read_latency = 2,
                  uint64_t write_latency = 2);

  void BTransport(TlmPayload& trans, uint64_t& delay);
  [[nodiscard]] bool GetDirectMemPtr(const TlmPayload& trans, TlmDmiDescriptor& dmi_out);
  void InvalidateDirectMemPtr(uint64_t start_range, uint64_t end_range);

  void RegisterInvalidationCallback(InvalidateCallback cb);
  void SetDmiEnabled(bool enabled) noexcept { dmi_enabled_ = enabled; }
  void SetDmiAccess(TlmDmiAccess access) noexcept { dmi_access_ = access; }
  [[nodiscard]] bool IsDmiEnabled() const noexcept { return dmi_enabled_; }

  [[nodiscard]] uint64_t BaseAddress() const noexcept { return base_address_; }
  [[nodiscard]] size_t SizeBytes() const noexcept { return mem_.size(); }
  [[nodiscard]] uint64_t BTransportCount() const noexcept { return b_transport_count_; }
  [[nodiscard]] uint64_t DmiGrantCount() const noexcept { return dmi_grant_count_; }
  [[nodiscard]] uint64_t DmiInvalidateCount() const noexcept { return dmi_invalidate_count_; }
  [[nodiscard]] const std::vector<uint8_t>& Storage() const noexcept { return mem_; }

 private:
  uint64_t base_address_ = 0;
  std::vector<uint8_t> mem_;
  uint64_t read_latency_ = 2;
  uint64_t write_latency_ = 2;
  bool dmi_enabled_ = true;
  TlmDmiAccess dmi_access_ = TlmDmiAccess::kReadWrite;
  std::vector<InvalidateCallback> invalidators_;
  uint64_t b_transport_count_ = 0;
  uint64_t dmi_grant_count_ = 0;
  uint64_t dmi_invalidate_count_ = 0;
};

/// IEEE 1666 TLM-2.0 initiator DMI cache with direct fast path, range invalidation, and
/// `TlmQuantumKeeper` temporal decoupling.
class TlmInitiatorDmiCache {
 public:
  void AttachToTarget(TlmMemoryTarget& target);
  void OnInvalidateDirectMemPtr(uint64_t start_range, uint64_t end_range);

  [[nodiscard]] TlmResponseStatus Read(TlmMemoryTarget& target, uint64_t addr, uint8_t* dst,
                                       size_t len, TlmQuantumKeeper& qk);
  [[nodiscard]] TlmResponseStatus Write(TlmMemoryTarget& target, uint64_t addr, const uint8_t* src,
                                        size_t len, TlmQuantumKeeper& qk);

  [[nodiscard]] size_t CachedRegionCount() const noexcept { return regions_.size(); }
  [[nodiscard]] uint64_t DmiHitCount() const noexcept { return dmi_hits_; }
  [[nodiscard]] uint64_t DmiMissCount() const noexcept { return dmi_misses_; }
  [[nodiscard]] uint64_t InvalidationCount() const noexcept { return invalidation_count_; }

 private:
  [[nodiscard]] const TlmDmiDescriptor* FindRegion(uint64_t addr, size_t len,
                                                   bool need_write) const noexcept;
  void InsertRegion(const TlmDmiDescriptor& desc);

  std::vector<TlmDmiDescriptor> regions_;
  uint64_t dmi_hits_ = 0;
  uint64_t dmi_misses_ = 0;
  uint64_t invalidation_count_ = 0;
};

}  // namespace svpp::sc
