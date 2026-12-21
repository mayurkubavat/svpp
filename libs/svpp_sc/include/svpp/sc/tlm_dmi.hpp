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

/// @file tlm_dmi.hpp
/// @brief Pure C++23 IEEE 1666 TLM-2.0 DMI descriptors, memory target,
///        initiator DMI cache, and `TlmQuantumKeeper` temporal decoupling.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

/// @brief Native SystemC 3.0 / TLM-2.0 lockstep co-simulation namespace.
namespace svpp::sc {

/// @brief Minimal TLM-2.0 generic payload command mirroring `tlm::tlm_command`.
enum class TlmCommand : uint8_t {
  kRead,    ///< Memory read transaction.
  kWrite,   ///< Memory write transaction.
  kIgnore,  ///< No-op transaction (`TLM_IGNORE_COMMAND`).
};

/// @brief Minimal TLM-2.0 response status mirroring `tlm::tlm_response_status`.
enum class TlmResponseStatus : uint8_t {
  kIncomplete,    ///< Transaction has not yet been serviced.
  kOk,            ///< Transaction succeeded (`TLM_OK_RESPONSE`).
  kAddressError,  ///< Out-of-bounds or invalid address/length.
  kCommandError,  ///< Unsupported or invalid command code.
};

/// @brief Minimal TLM-2.0 generic payload mirroring `tlm::tlm_generic_payload`.
struct TlmPayload {
  TlmCommand command = TlmCommand::kRead;                     ///< Transaction command.
  uint64_t address = 0;                                       ///< Target byte address.
  std::vector<uint8_t> data;                                  ///< Payload byte buffer.
  TlmResponseStatus status = TlmResponseStatus::kIncomplete;  ///< Completion status.
  bool dmi_allowed = false;  ///< Target hint that DMI may be queried.
};

/// @brief IEEE 1666 TLM-2.0 DMI access permissions (`tlm::tlm_dmi::dmi_access_e`).
enum class TlmDmiAccess : uint8_t {
  kNone = 0,       ///< No direct memory access permitted.
  kRead = 1,       ///< Direct read access permitted.
  kWrite = 2,      ///< Direct write access permitted.
  kReadWrite = 3,  ///< Direct read and write access permitted.
};

/// @brief IEEE 1666 TLM-2.0 DMI descriptor (`tlm::tlm_dmi`).
struct TlmDmiDescriptor {
  uint8_t* dmi_ptr = nullptr;  ///< Direct host pointer to `start_address`.
  uint64_t start_address = 0;  ///< Inclusive start byte address of DMI region.
  uint64_t end_address = 0;    ///< Inclusive end byte address of DMI region.
  TlmDmiAccess granted_access = TlmDmiAccess::kNone;  ///< Granted read/write permissions.
  uint64_t read_latency = 0;   ///< Per-access read latency in simulation ticks.
  uint64_t write_latency = 0;  ///< Per-access write latency in simulation ticks.

  /// @brief Checks whether this descriptor grants direct read access.
  /// @return `true` if `dmi_ptr` is valid and read access is granted.
  [[nodiscard]] bool IsReadAllowed() const noexcept {
    return dmi_ptr != nullptr &&
           (granted_access == TlmDmiAccess::kRead || granted_access == TlmDmiAccess::kReadWrite);
  }

  /// @brief Checks whether this descriptor grants direct write access.
  /// @return `true` if `dmi_ptr` is valid and write access is granted.
  [[nodiscard]] bool IsWriteAllowed() const noexcept {
    return dmi_ptr != nullptr &&
           (granted_access == TlmDmiAccess::kWrite || granted_access == TlmDmiAccess::kReadWrite);
  }

  /// @brief Checks whether `[addr, addr + len - 1]` lies fully within this DMI region.
  /// @param addr Starting transaction byte address.
  /// @param len Byte length of the access.
  /// @return `true` if the entire range is covered without unsigned wraparound.
  [[nodiscard]] bool Covers(uint64_t addr, size_t len) const noexcept {
    if (dmi_ptr == nullptr || len == 0u || addr < start_address) {
      return false;
    }
    const uint64_t last = addr + static_cast<uint64_t>(len) - 1u;
    return last >= addr && last <= end_address;
  }
};

/// @brief IEEE 1666 TLM-2.0 `tlm_utils::tlm_quantumkeeper` temporal-decoupling tracker bridged to
///        `sv++` simulation time.
class TlmQuantumKeeper {
 public:
  /// @brief Callback invoked whenever `Sync()` advances global simulation time.
  using SyncCallback = std::function<void(uint64_t synced_sim_time)>;

  /// @brief Constructs a quantum keeper with the given global quantum and initial time.
  /// @param global_quantum Maximum local offset before `NeedSync()` becomes `true` (`0` disables).
  /// @param initial_sim_time Initial global simulation timestamp.
  explicit TlmQuantumKeeper(uint64_t global_quantum = 100, uint64_t initial_sim_time = 0) noexcept
      : global_quantum_(global_quantum), sim_time_(initial_sim_time) {}

  /// @brief Updates the global temporal-decoupling quantum.
  /// @param q New global quantum in simulation ticks.
  void SetGlobalQuantum(uint64_t q) noexcept { global_quantum_ = q; }

  /// @brief Returns the configured global quantum.
  /// @return Global quantum in simulation ticks.
  [[nodiscard]] uint64_t GlobalQuantum() const noexcept { return global_quantum_; }

  /// @brief Attaches a synchronization callback invoked on each `Sync()`.
  /// @param current_sim_time Current global simulation timestamp.
  /// @param on_sync Callback receiving the newly synchronized simulation timestamp.
  void AttachSimSync(uint64_t current_sim_time, SyncCallback on_sync) {
    sim_time_ = current_sim_time;
    on_sync_ = std::move(on_sync);
  }

  /// @brief Monotonically advances the tracked global simulation time.
  /// @param current_sim_time Latest global simulation timestamp.
  void UpdateSimTime(uint64_t current_sim_time) noexcept {
    if (current_sim_time > sim_time_) {
      sim_time_ = current_sim_time;
    }
  }

  /// @brief Resets the accumulated local time offset to zero.
  void Reset() noexcept { local_offset_ = 0; }

  /// @brief Sets the local time offset directly.
  /// @param local_offset New local offset in simulation ticks.
  void Set(uint64_t local_offset) noexcept { local_offset_ = local_offset; }

  /// @brief Increments the local time offset by @p delay ticks.
  /// @param delay Additional latency in simulation ticks.
  void Inc(uint64_t delay) noexcept { local_offset_ += delay; }

  /// @brief Returns the current local time offset.
  /// @return Local time offset in simulation ticks.
  [[nodiscard]] uint64_t LocalOffset() const noexcept { return local_offset_; }

  /// @brief Alias for `LocalOffset()` matching `tlm_quantumkeeper::get_local_time()`.
  /// @return Local time offset in simulation ticks.
  [[nodiscard]] uint64_t GetLocalTime() const noexcept { return local_offset_; }

  /// @brief Returns the last synchronized global simulation time.
  /// @return Synchronized global simulation time in ticks.
  [[nodiscard]] uint64_t GetSimTime() const noexcept { return sim_time_; }

  /// @brief Returns `GetSimTime() + GetLocalTime()`.
  /// @return Current decoupled local-view simulation timestamp.
  [[nodiscard]] uint64_t GetCurrentTime() const noexcept { return sim_time_ + local_offset_; }

  /// @brief Returns whether the accumulated local offset meets or exceeds the global quantum.
  /// @return `true` if `Sync()` should be invoked.
  [[nodiscard]] bool NeedSync() const noexcept {
    return global_quantum_ > 0u && local_offset_ >= global_quantum_;
  }

  /// @brief Flushes the local offset into global simulation time and invokes the sync hook.
  /// @return Number of local ticks flushed into global simulation time.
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

  /// @brief Sets the local offset and synchronizes immediately if `NeedSync()` is `true`.
  /// @param local_offset New local offset in simulation ticks.
  void SetAndSync(uint64_t local_offset) {
    Set(local_offset);
    if (NeedSync()) {
      (void)Sync();
    }
  }

  /// @brief Returns the total number of completed `Sync()` calls.
  /// @return Synchronization count.
  [[nodiscard]] uint64_t SyncCount() const noexcept { return sync_count_; }

 private:
  uint64_t global_quantum_ = 100;
  uint64_t sim_time_ = 0;
  uint64_t local_offset_ = 0;
  uint64_t sync_count_ = 0;
  SyncCallback on_sync_;
};

/// @brief IEEE 1666 TLM-2.0 memory target supporting `BTransport`, `GetDirectMemPtr`, and
///        `InvalidateDirectMemPtr`.
class TlmMemoryTarget {
 public:
  /// @brief Callback invoked when this target invalidates a DMI address range.
  using InvalidateCallback = std::function<void(uint64_t start_range, uint64_t end_range)>;

  /// @brief Constructs a flat byte-addressable TLM-2.0 memory target.
  /// @param base_address Starting byte address of the target memory window.
  /// @param size_bytes Size of the backing storage in bytes.
  /// @param read_latency Read access latency in simulation ticks.
  /// @param write_latency Write access latency in simulation ticks.
  TlmMemoryTarget(uint64_t base_address, size_t size_bytes, uint64_t read_latency = 2,
                  uint64_t write_latency = 2);

  TlmMemoryTarget(const TlmMemoryTarget&) = delete;
  TlmMemoryTarget& operator=(const TlmMemoryTarget&) = delete;
  TlmMemoryTarget(TlmMemoryTarget&&) = delete;
  TlmMemoryTarget& operator=(TlmMemoryTarget&&) = delete;
  ~TlmMemoryTarget() = default;

  /// @brief Executes a blocking TLM-2.0 read/write/ignore transport transaction.
  /// @param trans Generic payload updated in place with read data and response status.
  /// @param delay Annotated timing offset incremented by target access latency.
  void BTransport(TlmPayload& trans, uint64_t& delay);

  /// @brief Attempts to grant a DMI descriptor covering `trans.address`.
  /// @param trans Probe transaction supplying the target address.
  /// @param dmi_out Output descriptor populated on grant or cleared on denial.
  /// @return `true` if DMI was granted; `false` otherwise.
  [[nodiscard]] bool GetDirectMemPtr(const TlmPayload& trans, TlmDmiDescriptor& dmi_out);

  /// @brief Broadcasts a DMI range invalidation to all registered initiator callbacks.
  /// @param start_range Inclusive start address of the invalidated range.
  /// @param end_range Inclusive end address of the invalidated range.
  void InvalidateDirectMemPtr(uint64_t start_range, uint64_t end_range);

  /// @brief Registers a DMI invalidation listener callback.
  /// @param cb Callback invoked on `InvalidateDirectMemPtr()`.
  void RegisterInvalidationCallback(InvalidateCallback cb);

  /// @brief Registers a DMI invalidation listener and returns a handle for later removal.
  /// @param cb Callback invoked on `InvalidateDirectMemPtr()`.
  /// @return Non-zero registration token usable with `UnregisterInvalidationCallback()`.
  [[nodiscard]] uint64_t RegisterInvalidationCallbackWithId(InvalidateCallback cb);

  /// @brief Removes a previously registered DMI invalidation listener by token.
  /// @param token Token returned by `RegisterInvalidationCallbackWithId()`.
  void UnregisterInvalidationCallback(uint64_t token) noexcept;

  /// @brief Returns a weak lifetime token observing whether this target is still alive.
  /// @return Weak pointer that expires when this `TlmMemoryTarget` is destroyed.
  [[nodiscard]] std::weak_ptr<const uint8_t> LifetimeToken() const noexcept {
    return lifetime_token_;
  }

  /// @brief Enables or disables DMI grants from this target.
  /// @param enabled `true` to allow DMI grants; `false` to force `BTransport`.
  void SetDmiEnabled(bool enabled) noexcept { dmi_enabled_ = enabled; }

  /// @brief Configures the access permissions advertised by granted DMI descriptors.
  /// @param access Permitted DMI access mode.
  void SetDmiAccess(TlmDmiAccess access) noexcept { dmi_access_ = access; }

  /// @brief Returns whether DMI grants are currently enabled.
  /// @return `true` if DMI is enabled.
  [[nodiscard]] bool IsDmiEnabled() const noexcept { return dmi_enabled_; }

  /// @brief Returns the base byte address of the target memory window.
  /// @return Base address.
  [[nodiscard]] uint64_t BaseAddress() const noexcept { return base_address_; }

  /// @brief Returns the backing storage size in bytes.
  /// @return Backing memory size.
  [[nodiscard]] size_t SizeBytes() const noexcept { return mem_.size(); }

  /// @brief Returns the number of `BTransport()` transactions serviced.
  /// @return Blocking transport counter.
  [[nodiscard]] uint64_t BTransportCount() const noexcept { return b_transport_count_; }

  /// @brief Returns the number of successful `GetDirectMemPtr()` grants.
  /// @return DMI grant counter.
  [[nodiscard]] uint64_t DmiGrantCount() const noexcept { return dmi_grant_count_; }

  /// @brief Returns the number of `InvalidateDirectMemPtr()` broadcasts.
  /// @return DMI invalidation counter.
  [[nodiscard]] uint64_t DmiInvalidateCount() const noexcept { return dmi_invalidate_count_; }

  /// @brief Returns a read-only view of the backing storage bytes.
  /// @return Const reference to the backing byte vector.
  [[nodiscard]] const std::vector<uint8_t>& Storage() const noexcept { return mem_; }

 private:
  struct CallbackEntry {
    uint64_t id = 0;
    InvalidateCallback cb;
  };

  uint64_t base_address_ = 0;
  std::vector<uint8_t> mem_;
  uint64_t read_latency_ = 2;
  uint64_t write_latency_ = 2;
  bool dmi_enabled_ = true;
  TlmDmiAccess dmi_access_ = TlmDmiAccess::kReadWrite;
  std::vector<CallbackEntry> invalidators_;
  uint64_t next_callback_id_ = 1;
  uint64_t b_transport_count_ = 0;
  uint64_t dmi_grant_count_ = 0;
  uint64_t dmi_invalidate_count_ = 0;
  std::shared_ptr<uint8_t> lifetime_token_ = std::make_shared<uint8_t>(static_cast<uint8_t>(1u));
};

/// @brief IEEE 1666 TLM-2.0 initiator DMI cache with direct fast path, range invalidation, and
///        `TlmQuantumKeeper` temporal decoupling.
///
/// Automatically unregisters all target invalidation callbacks on destruction
/// (guarded by target lifetime tokens so target-first or initiator-first
/// teardown is equally safe). Non-copyable and non-movable.
class TlmInitiatorDmiCache {
 public:
  /// @brief Constructs an empty initiator DMI cache.
  TlmInitiatorDmiCache() = default;

  /// @brief Unregisters all active DMI invalidation callbacks from live targets.
  ~TlmInitiatorDmiCache();

  TlmInitiatorDmiCache(const TlmInitiatorDmiCache&) = delete;
  TlmInitiatorDmiCache& operator=(const TlmInitiatorDmiCache&) = delete;
  TlmInitiatorDmiCache(TlmInitiatorDmiCache&&) = delete;
  TlmInitiatorDmiCache& operator=(TlmInitiatorDmiCache&&) = delete;

  /// @brief Subscribes this cache to DMI range invalidations broadcast by @p target.
  /// @param target Target memory instance to observe.
  void AttachToTarget(TlmMemoryTarget& target);

  /// @brief Evicts all cached DMI regions overlapping `[start_range, end_range]`.
  /// @param start_range Inclusive start address of invalidated range.
  /// @param end_range Inclusive end address of invalidated range.
  void OnInvalidateDirectMemPtr(uint64_t start_range, uint64_t end_range);

  /// @brief Reads @p len bytes at @p addr using cached DMI when available or `BTransport` on miss.
  /// @param target Target memory instance.
  /// @param addr Starting byte address.
  /// @param dst Destination buffer of at least @p len bytes.
  /// @param len Byte count to read.
  /// @param qk Quantum keeper accumulating transaction latency.
  /// @return TLM-2.0 response status.
  [[nodiscard]] TlmResponseStatus Read(TlmMemoryTarget& target, uint64_t addr, uint8_t* dst,
                                       size_t len, TlmQuantumKeeper& qk);

  /// @brief Writes @p len bytes at @p addr using cached DMI when available or `BTransport` on miss.
  /// @param target Target memory instance.
  /// @param addr Starting byte address.
  /// @param src Source buffer of at least @p len bytes.
  /// @param len Byte count to write.
  /// @param qk Quantum keeper accumulating transaction latency.
  /// @return TLM-2.0 response status.
  [[nodiscard]] TlmResponseStatus Write(TlmMemoryTarget& target, uint64_t addr, const uint8_t* src,
                                        size_t len, TlmQuantumKeeper& qk);

  /// @brief Returns the number of currently cached DMI regions.
  /// @return Cached region count.
  [[nodiscard]] size_t CachedRegionCount() const noexcept { return regions_.size(); }

  /// @brief Returns the total number of DMI fast-path read/write hits.
  /// @return DMI hit count.
  [[nodiscard]] uint64_t DmiHitCount() const noexcept { return dmi_hits_; }

  /// @brief Returns the total number of DMI misses served via `BTransport`.
  /// @return DMI miss count.
  [[nodiscard]] uint64_t DmiMissCount() const noexcept { return dmi_misses_; }

  /// @brief Returns the total number of invalidation notifications received.
  /// @return Invalidation count.
  [[nodiscard]] uint64_t InvalidationCount() const noexcept { return invalidation_count_; }

 private:
  struct AttachedTarget {
    TlmMemoryTarget* target = nullptr;
    std::weak_ptr<const uint8_t> lifetime;
    uint64_t token = 0;
  };

  [[nodiscard]] const TlmDmiDescriptor* FindRegion(uint64_t addr, size_t len,
                                                   bool need_write) const noexcept;
  void InsertRegion(const TlmDmiDescriptor& desc);

  std::vector<TlmDmiDescriptor> regions_;
  std::vector<AttachedTarget> attached_targets_;
  uint64_t dmi_hits_ = 0;
  uint64_t dmi_misses_ = 0;
  uint64_t invalidation_count_ = 0;
};

}  // namespace svpp::sc
