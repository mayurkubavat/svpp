#include "svpp/sim/hvl_heap.hpp"

#include <algorithm>

namespace svpp::sim {

std::shared_ptr<const uint8_t> QueueSlot::Bind(size_t index) {
  std::erase_if(references, [](const Reference& ref) { return ref.token.expired(); });
  for (const auto& ref : references) {
    if (ref.index == index) {
      return ref.token.lock();
    }
  }
  auto token = std::make_shared<const uint8_t>(uint8_t{0});
  references.push_back(Reference{.token = token, .index = index});
  return token;
}

HvlValue* QueueSlot::Resolve(const std::shared_ptr<const uint8_t>& token) {
  for (auto& ref : references) {
    if (ref.token.lock() == token) {
      return ref.index && *ref.index < elems.size() ? &elems[*ref.index] : &ref.detached;
    }
  }
  return nullptr;
}

void QueueSlot::BeforeErase(size_t index, size_t count) {
  for (auto& ref : references) {
    if (!ref.index || *ref.index < index || ref.token.expired()) {
      continue;
    }
    if (*ref.index < index + count) {
      ref.detached = elems[*ref.index];
      ref.index.reset();
    } else {
      *ref.index -= count;
    }
  }
}

void QueueSlot::BeforeInsert(size_t index) {
  for (auto& ref : references) {
    if (ref.index && *ref.index >= index) {
      ++*ref.index;
    }
  }
}

HvlHeap::HvlHeap() {
  // Reserve sentinel slot 0 in every arena so handle 0 unambiguously represents `null`.
  events_.emplace_back();
  semaphores_.emplace_back();
  mailboxes_.emplace_back();
  queues_.emplace_back();
  dyn_arrays_.emplace_back();
  assoc_arrays_.emplace_back();
  objects_.emplace_back();
  covergroups_.emplace_back();
  local_cells_.emplace_back();
}

uint64_t HvlHeap::EstimateValueBytes(const HvlValue& val) noexcept {
  uint64_t bytes = sizeof(HvlValue) + val.str.size();
  const uint32_t w = val.bits.Width();
  if (w > 64u) {
    const uint64_t words = (static_cast<uint64_t>(w) + 63u) / 64u;
    bytes += words * 16u;
  }
  return bytes;
}

bool HvlHeap::TryAccountBytes(uint64_t delta_bytes) noexcept {
  if (max_bytes_ > 0u) {
    if (delta_bytes > max_bytes_ || estimated_bytes_ > (max_bytes_ - delta_bytes)) {
      memory_limit_exceeded_ = true;
      return false;
    }
  }
  estimated_bytes_ += delta_bytes;
  return true;
}

void HvlHeap::ReleaseBytes(uint64_t delta_bytes) noexcept {
  if (delta_bytes >= estimated_bytes_) {
    estimated_bytes_ = 0;
  } else {
    estimated_bytes_ -= delta_bytes;
  }
}

uint32_t HvlHeap::AllocEvent() {
  if (!TryAccountBytes(sizeof(EventSlot))) {
    return 0u;
  }
  const auto id = static_cast<uint32_t>(events_.size());
  events_.emplace_back();
  return id;
}

EventSlot* HvlHeap::GetEvent(uint32_t handle) noexcept {
  return (handle > 0u && handle < events_.size()) ? &events_[handle] : nullptr;
}

const EventSlot* HvlHeap::GetEvent(uint32_t handle) const noexcept {
  return (handle > 0u && handle < events_.size()) ? &events_[handle] : nullptr;
}

uint32_t HvlHeap::AllocSemaphore(int64_t initial_keys) {
  if (!TryAccountBytes(sizeof(SemaphoreSlot))) {
    return 0u;
  }
  const auto id = static_cast<uint32_t>(semaphores_.size());
  semaphores_.push_back(SemaphoreSlot{.keys = initial_keys, .waiters = {}});
  return id;
}

SemaphoreSlot* HvlHeap::GetSemaphore(uint32_t handle) noexcept {
  return (handle > 0u && handle < semaphores_.size()) ? &semaphores_[handle] : nullptr;
}

uint32_t HvlHeap::AllocMailbox(uint32_t bound) {
  if (!TryAccountBytes(sizeof(MailboxSlot))) {
    return 0u;
  }
  const auto id = static_cast<uint32_t>(mailboxes_.size());
  mailboxes_.push_back(
      MailboxSlot{.bound = bound, .queue = {}, .get_waiters = {}, .put_waiters = {}});
  return id;
}

MailboxSlot* HvlHeap::GetMailbox(uint32_t handle) noexcept {
  return (handle > 0u && handle < mailboxes_.size()) ? &mailboxes_[handle] : nullptr;
}

uint32_t HvlHeap::AllocQueue(uint32_t elem_width, bool elem_signed, bool elem_string,
                             uint32_t max_bound) {
  if (!TryAccountBytes(sizeof(QueueSlot))) {
    return 0u;
  }
  const auto id = static_cast<uint32_t>(queues_.size());
  queues_.push_back(QueueSlot{
      .elem_width = elem_width,
      .elem_signed = elem_signed,
      .elem_string = elem_string,
      .max_bound = max_bound,
      .elems = {},
  });
  return id;
}

QueueSlot* HvlHeap::GetQueue(uint32_t handle) noexcept {
  return (handle > 0u && handle < queues_.size()) ? &queues_[handle] : nullptr;
}

uint32_t HvlHeap::AllocDynArray(uint32_t elem_width, bool elem_signed, bool elem_string,
                                uint32_t fixed_size, bool elem_four_state, int64_t index_lo,
                                bool index_descending) {
  const uint64_t cost = sizeof(DynArraySlot) + static_cast<uint64_t>(fixed_size) * sizeof(HvlValue);
  if (!TryAccountBytes(cost)) {
    return 0u;
  }
  const auto id = static_cast<uint32_t>(dyn_arrays_.size());
  DynArraySlot slot{
      .elem_width = elem_width,
      .elem_signed = elem_signed,
      .elem_string = elem_string,
      .index_lo = index_lo,
      .index_descending = index_descending,
      .elems = {},
  };
  if (fixed_size > 0u) {
    const HvlValue fill =
        elem_string ? HvlValue::FromString({})
                    : HvlValue::FromLogic(elem_four_state ? Logic4::AllX(elem_width)
                                                          : Logic4::Zero(elem_width, elem_signed));
    slot.elems.assign(fixed_size, fill);
  }
  dyn_arrays_.push_back(std::move(slot));
  return id;
}

DynArraySlot* HvlHeap::GetDynArray(uint32_t handle) noexcept {
  return (handle > 0u && handle < dyn_arrays_.size()) ? &dyn_arrays_[handle] : nullptr;
}

uint32_t HvlHeap::AllocAssocArray(uint32_t elem_width, bool elem_signed, bool key_is_string) {
  if (!TryAccountBytes(sizeof(AssocArraySlot))) {
    return 0u;
  }
  const auto id = static_cast<uint32_t>(assoc_arrays_.size());
  assoc_arrays_.push_back(AssocArraySlot{
      .elem_width = elem_width,
      .elem_signed = elem_signed,
      .key_is_string = key_is_string,
      .str_map = {},
      .int_map = {},
  });
  return id;
}

AssocArraySlot* HvlHeap::GetAssocArray(uint32_t handle) noexcept {
  return (handle > 0u && handle < assoc_arrays_.size()) ? &assoc_arrays_[handle] : nullptr;
}

ObjectId HvlHeap::AllocObject(ClassId class_id, size_t field_count) {
  const uint64_t cost =
      sizeof(ClassObjectSlot) + static_cast<uint64_t>(field_count) * sizeof(HvlValue);
  if (!TryAccountBytes(cost)) {
    return ObjectId::Invalid();
  }
  const ObjectId id(static_cast<uint32_t>(objects_.size()));
  objects_.push_back(ClassObjectSlot{
      .class_id = class_id,
      .fields = std::vector<HvlValue>(field_count),
  });
  return id;
}

ClassObjectSlot* HvlHeap::GetObject(ObjectId id) noexcept {
  return (id.IsValid() && id.raw > 0u && id.Index() < objects_.size()) ? &objects_[id.Index()]
                                                                       : nullptr;
}

const ClassObjectSlot* HvlHeap::GetObject(ObjectId id) const noexcept {
  return (id.IsValid() && id.raw > 0u && id.Index() < objects_.size()) ? &objects_[id.Index()]
                                                                       : nullptr;
}

uint32_t HvlHeap::AllocCovergroup(uint32_t covergroup_id, uint32_t collector_handle,
                                  ObjectId owner_obj, std::string inst_name) {
  const uint64_t cost = sizeof(CovergroupInstSlot) + inst_name.size();
  if (!TryAccountBytes(cost)) {
    return 0u;
  }
  const auto id = static_cast<uint32_t>(covergroups_.size());
  covergroups_.push_back(CovergroupInstSlot{
      .covergroup_id = covergroup_id,
      .collector_handle = collector_handle,
      .owner_obj = owner_obj,
      .inst_name = std::move(inst_name),
  });
  return id;
}

CovergroupInstSlot* HvlHeap::GetCovergroup(uint32_t handle) noexcept {
  return (handle > 0u && handle < covergroups_.size()) ? &covergroups_[handle] : nullptr;
}

const CovergroupInstSlot* HvlHeap::GetCovergroup(uint32_t handle) const noexcept {
  return (handle > 0u && handle < covergroups_.size()) ? &covergroups_[handle] : nullptr;
}

uint32_t HvlHeap::AllocLocalCell(Logic4 initial) {
  const auto id = static_cast<uint32_t>(local_cells_.size());
  local_cells_.push_back(std::move(initial));
  return id;
}

Logic4* HvlHeap::GetLocalCell(uint32_t handle) noexcept {
  return (handle > 0u && handle < local_cells_.size()) ? &local_cells_[handle] : nullptr;
}

const Logic4* HvlHeap::GetLocalCell(uint32_t handle) const noexcept {
  return (handle > 0u && handle < local_cells_.size()) ? &local_cells_[handle] : nullptr;
}

void HvlHeap::CancelWaiter(ProcessId pid) noexcept {
  for (EventSlot& ev : events_) {
    std::erase(ev.waiters, pid);
  }
  for (SemaphoreSlot& sem : semaphores_) {
    std::erase_if(sem.waiters, [pid](const SemaphoreSlot::Waiter& w) { return w.proc == pid; });
  }
  for (MailboxSlot& mb : mailboxes_) {
    std::erase(mb.get_waiters, pid);
    std::erase(mb.put_waiters, pid);
  }
}

}  // namespace svpp::sim
