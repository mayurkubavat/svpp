// =============================================================================
// svpp/sim/hvl_heap.hpp — Copyable Value-Semantic HVL Runtime Heap (`HvlHeap`)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Simulation-only SystemVerilog HVL constructs (IEEE 1800-2023 §6.16, §7.5-7.10,
// §8, §15, §25) require dynamic handles:
//   - Named `event` triggers & `triggered` state (persists for current time step)
//   - `semaphore` key pools & FIFO blocked-process queues
//   - `mailbox` bounded/unbounded FIFOs & blocked put/get queues
//   - Dynamic arrays `T[]`, queues `T[$]`, associative arrays `T[K]`, `string`s
//   - Non-`rand` OOP `class` instances (`ObjectId`, `0 == null`) & virtual interfaces
//
// Because `HvlHeap` stores EVERY handle in flat dense `std::vector` arenas with
// zero raw pointers, cloning `HvlHeap` for `KernelSnapshot` (`what_if` rollback)
// is a single trivial value copy — 100% ASan/TSan safe and deterministic!
// =============================================================================

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"

namespace svpp::sim {

/// Uniform runtime cell stored in HVL collections and class object fields.
struct HvlValue {
  Logic4 bits = Logic4::Zero(32, true);
  std::string str;
  bool is_string = false;

  [[nodiscard]] static HvlValue FromLogic(Logic4 v) {
    return HvlValue{.bits = std::move(v), .str = {}, .is_string = false};
  }
  [[nodiscard]] static HvlValue FromString(std::string s) {
    return HvlValue{.bits = Logic4::Zero(1), .str = std::move(s), .is_string = true};
  }
  [[nodiscard]] static HvlValue FromHandle(uint32_t handle) {
    return HvlValue{.bits = Logic4::FromU64(64, handle, false), .str = {}, .is_string = false};
  }
  [[nodiscard]] uint32_t AsHandle() const noexcept {
    return static_cast<uint32_t>(bits.ToU64().value_or(0));
  }
};

struct EventSlot {
  std::optional<uint64_t> last_triggered_time;
  std::vector<ProcessId> waiters;
};

struct SemaphoreSlot {
  int64_t keys = 0;
  struct Waiter {
    ProcessId proc = ProcessId::Invalid();
    int64_t requested = 1;
  };
  std::deque<Waiter> waiters;
};

struct MailboxSlot {
  uint32_t bound = 0;  ///< `0` means unbounded (IEEE 1800 §15.4.1).
  std::deque<HvlValue> queue;
  std::deque<ProcessId> get_waiters;
  std::deque<ProcessId> put_waiters;
};

struct QueueSlot {
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_string = false;
  uint32_t max_bound = 0;  ///< `0` means unbounded.
  std::deque<HvlValue> elems;

  // A ref argument follows its element as other entries shift (§7.10.3).
  // The identity token is immutable. Mutable values remain in each heap
  // snapshot, including the last value of an element removed during a call.
  struct Reference {
    std::weak_ptr<const uint8_t> token;
    std::optional<size_t> index;
    HvlValue detached;
  };
  std::vector<Reference> references;
  std::shared_ptr<const uint8_t> Bind(size_t index);
  HvlValue* Resolve(const std::shared_ptr<const uint8_t>& token);
  void BeforeErase(size_t index, size_t count = 1);
  void BeforeInsert(size_t index);
};

struct DynArraySlot {
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_string = false;
  int64_t index_lo = 0;
  bool index_descending = false;
  std::vector<HvlValue> elems;

  [[nodiscard]] std::optional<size_t> ResolveIndex(int64_t raw_idx) const noexcept {
    const auto n = static_cast<int64_t>(elems.size());
    if (n <= 0) {
      return std::nullopt;
    }
    const int64_t off = index_descending ? (index_lo + n - 1 - raw_idx) : (raw_idx - index_lo);
    if (off < 0 || off >= n) {
      return std::nullopt;
    }
    return static_cast<size_t>(off);
  }
};

struct AssocArraySlot {
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool key_is_string = false;
  std::map<std::string, HvlValue> str_map;
  std::map<int64_t, HvlValue> int_map;
  std::optional<HvlValue> default_value;
};

struct ClassObjectSlot {
  ClassId class_id = ClassId::Invalid();
  std::vector<HvlValue> fields;
  std::unordered_map<std::string, bool> field_rand_mode;
  std::unordered_map<std::string, bool> constraint_mode;
  uint64_t rng_state = 0;        ///< Per-object RNG state (IEEE 1800-2023 §18.14).
  bool rng_initialized = false;  ///< True once seeded from creating thread's RNG.
};

struct CovergroupInstSlot {
  uint32_t covergroup_id = 0;
  uint32_t collector_handle = 0;
  ObjectId owner_obj = ObjectId::Invalid();
  std::string inst_name;
};

/// Value-semantic arena holding all dynamic HVL runtime state (copyable for `KernelSnapshot`).
class HvlHeap {
 public:
  HvlHeap();

  // Named events (`event ev;`) — 1-based handle (`0` = invalid/null).
  [[nodiscard]] uint32_t AllocEvent();
  [[nodiscard]] EventSlot* GetEvent(uint32_t handle) noexcept;
  [[nodiscard]] const EventSlot* GetEvent(uint32_t handle) const noexcept;

  // Semaphores (`semaphore sem = new(n);`) — 1-based handle (`0` = null).
  [[nodiscard]] uint32_t AllocSemaphore(int64_t initial_keys);
  [[nodiscard]] SemaphoreSlot* GetSemaphore(uint32_t handle) noexcept;

  // Mailboxes (`mailbox mb = new(bound);`) — 1-based handle (`0` = null).
  [[nodiscard]] uint32_t AllocMailbox(uint32_t bound = 0);
  [[nodiscard]] MailboxSlot* GetMailbox(uint32_t handle) noexcept;

  // Queues (`T q[$]`), dynamic arrays (`T d[]`), associative arrays (`T m[K]`) — 1-based handles.
  [[nodiscard]] uint32_t AllocQueue(uint32_t elem_width, bool elem_signed, bool elem_string = false,
                                    uint32_t max_bound = 0);
  [[nodiscard]] QueueSlot* GetQueue(uint32_t handle) noexcept;

  [[nodiscard]] uint32_t AllocDynArray(uint32_t elem_width, bool elem_signed,
                                       bool elem_string = false, uint32_t fixed_size = 0,
                                       bool elem_four_state = false, int64_t index_lo = 0,
                                       bool index_descending = false);
  [[nodiscard]] DynArraySlot* GetDynArray(uint32_t handle) noexcept;

  [[nodiscard]] uint32_t AllocAssocArray(uint32_t elem_width, bool elem_signed, bool key_is_string);
  [[nodiscard]] AssocArraySlot* GetAssocArray(uint32_t handle) noexcept;

  // OOP class objects (`Obj o = new(...);`) — 1-based `ObjectId` (`0` == `null`).
  [[nodiscard]] ObjectId AllocObject(ClassId class_id, size_t field_count);
  [[nodiscard]] ClassObjectSlot* GetObject(ObjectId id) noexcept;
  [[nodiscard]] const ClassObjectSlot* GetObject(ObjectId id) const noexcept;
  [[nodiscard]] size_t ObjectCount() const noexcept {
    return objects_.size() > 1u ? (objects_.size() - 1u) : 0u;
  }

  // Covergroup instances (`my_cg cg = new();`) — 1-based handle (`0` == `null`).
  [[nodiscard]] uint32_t AllocCovergroup(uint32_t covergroup_id, uint32_t collector_handle,
                                         ObjectId owner_obj, std::string inst_name);
  [[nodiscard]] CovergroupInstSlot* GetCovergroup(uint32_t handle) noexcept;
  [[nodiscard]] const CovergroupInstSlot* GetCovergroup(uint32_t handle) const noexcept;

  // Shared local-variable cells for `fork..join*` lexical sharing (IEEE §9.3.2) — 1-based handles.
  [[nodiscard]] uint32_t AllocLocalCell(Logic4 initial);
  [[nodiscard]] Logic4* GetLocalCell(uint32_t handle) noexcept;
  [[nodiscard]] const Logic4* GetLocalCell(uint32_t handle) const noexcept;

  /// Direct mutable access to semaphore slots (for draining waiters after `CancelWaiter`).
  [[nodiscard]] std::vector<SemaphoreSlot>& Semaphores() noexcept { return semaphores_; }

  /// Removes `pid` from all pending semaphore/mailbox/event wait queues (used by `disable fork`).
  void CancelWaiter(ProcessId pid) noexcept;

  // Dynamic memory accounting & cap enforcement (`--max-mem-mb`).
  void SetMemoryCapBytes(uint64_t max_bytes) noexcept { max_bytes_ = max_bytes; }
  [[nodiscard]] uint64_t MemoryCapBytes() const noexcept { return max_bytes_; }
  [[nodiscard]] uint64_t EstimatedBytes() const noexcept { return estimated_bytes_; }
  [[nodiscard]] bool IsMemoryLimitExceeded() const noexcept { return memory_limit_exceeded_; }
  [[nodiscard]] bool TryAccountBytes(uint64_t delta_bytes) noexcept;
  void ReleaseBytes(uint64_t delta_bytes) noexcept;
  [[nodiscard]] static uint64_t EstimateValueBytes(const HvlValue& val) noexcept;

 private:
  // Index 0 in every vector is a dummy sentinel so valid handles are always >= 1 (`0 == null`).
  std::vector<EventSlot> events_;
  std::vector<SemaphoreSlot> semaphores_;
  std::vector<MailboxSlot> mailboxes_;
  std::vector<QueueSlot> queues_;
  std::vector<DynArraySlot> dyn_arrays_;
  std::vector<AssocArraySlot> assoc_arrays_;
  std::vector<ClassObjectSlot> objects_;
  std::vector<CovergroupInstSlot> covergroups_;
  std::vector<Logic4> local_cells_;
  uint64_t max_bytes_ = 0;  ///< `0` means unlimited.
  uint64_t estimated_bytes_ = 0;
  bool memory_limit_exceeded_ = false;
};

}  // namespace svpp::sim
