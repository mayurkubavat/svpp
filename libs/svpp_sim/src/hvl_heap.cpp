// =============================================================================
// hvl_heap.cpp — Arena-Backed HVL Object, Container & Synchronization Heap
// =============================================================================

/// @file hvl_heap.cpp
/// @brief Implements `svpp::sim::HvlHeap` allocation, free-list recycling,
///        byte-budget accounting (`TryAccountBytes`/`ReleaseBytes`), and
///        mark-and-sweep reclamation (`SweepUnmarked`).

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

std::optional<int64_t> AssocArraySlot::StepIntKey(std::string_view method,
                                                  int64_t cur_key) const noexcept {
  if (int_map.empty()) {
    return std::nullopt;
  }
  const bool unsigned_u64 = (!key_signed && key_width >= 64u);
  if (!unsigned_u64) {
    auto it = int_map.end();
    if (method == "first") {
      it = int_map.begin();
    } else if (method == "last") {
      it = std::prev(int_map.end());
    } else if (method == "next") {
      it = int_map.upper_bound(cur_key);
    } else if (method == "prev") {
      auto lb = int_map.lower_bound(cur_key);
      if (lb != int_map.begin()) {
        it = std::prev(lb);
      }
    }
    return (it != int_map.end()) ? std::optional<int64_t>{it->first} : std::nullopt;
  }
  auto zero_it = int_map.lower_bound(0);
  if (method == "first") {
    return (zero_it != int_map.end()) ? zero_it->first : int_map.begin()->first;
  }
  if (method == "last") {
    return (zero_it != int_map.begin()) ? std::prev(zero_it)->first
                                        : std::prev(int_map.end())->first;
  }
  if (method == "next") {
    auto it = int_map.upper_bound(cur_key);
    if (cur_key >= 0) {
      if (it != int_map.end()) {
        return it->first;
      }
      return (zero_it != int_map.begin()) ? std::optional<int64_t>{int_map.begin()->first}
                                          : std::nullopt;
    }
    return (it != int_map.end() && it->first < 0) ? std::optional<int64_t>{it->first}
                                                  : std::nullopt;
  }
  if (method == "prev") {
    auto lb = int_map.lower_bound(cur_key);
    if (cur_key < 0) {
      if (lb != int_map.begin()) {
        return std::prev(lb)->first;
      }
      return (zero_it != int_map.end()) ? std::optional<int64_t>{std::prev(int_map.end())->first}
                                        : std::nullopt;
    }
    return (lb != int_map.begin() && std::prev(lb)->first >= 0)
               ? std::optional<int64_t>{std::prev(lb)->first}
               : std::nullopt;
  }
  return std::nullopt;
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
  object_alive_.push_back(0u);
  queue_alive_.push_back(0u);
  dyn_array_alive_.push_back(0u);
  assoc_array_alive_.push_back(0u);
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
  if (estimated_bytes_ > gc_stats_.peak_estimated_bytes) {
    gc_stats_.peak_estimated_bytes = estimated_bytes_;
  }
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

const SemaphoreSlot* HvlHeap::GetSemaphore(uint32_t handle) const noexcept {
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

const MailboxSlot* HvlHeap::GetMailbox(uint32_t handle) const noexcept {
  return (handle > 0u && handle < mailboxes_.size()) ? &mailboxes_[handle] : nullptr;
}

uint32_t HvlHeap::AllocQueue(uint32_t elem_width, bool elem_signed, bool elem_string,
                             uint32_t max_bound, bool elem_is_handle,
                             std::vector<uint32_t> elem_handle_offsets, uint32_t elem_max_bound,
                             ir::HvlKind elem_kind, std::vector<ir::HvlKind> elem_handle_kinds,
                             bool elem_four_state) {
  if (!TryAccountBytes(sizeof(QueueSlot))) {
    return 0u;
  }
  QueueSlot slot{
      .elem_width = elem_width,
      .elem_signed = elem_signed,
      .elem_four_state = elem_four_state,
      .elem_string = elem_string,
      .elem_is_handle = elem_is_handle,
      .max_bound = max_bound,
      .elem_max_bound = elem_max_bound,
      .elem_kind = elem_kind,
      .elem_handle_offsets = std::move(elem_handle_offsets),
      .elem_handle_kinds = std::move(elem_handle_kinds),
      .elems = {},
  };
  uint32_t id = 0u;
  if (!free_queues_.empty()) {
    id = free_queues_.back();
    free_queues_.pop_back();
    queues_[id] = std::move(slot);
    queue_alive_[id] = 1u;
  } else {
    id = static_cast<uint32_t>(queues_.size());
    queues_.push_back(std::move(slot));
    queue_alive_.push_back(1u);
  }
  ++allocs_since_gc_;
  ++gc_stats_.live_containers;
  if (gc_stats_.live_containers > gc_stats_.peak_live_containers) {
    gc_stats_.peak_live_containers = gc_stats_.live_containers;
  }
  return id;
}

QueueSlot* HvlHeap::GetQueue(uint32_t handle) noexcept {
  return (handle > 0u && handle < queues_.size() && queue_alive_[handle] != 0u) ? &queues_[handle]
                                                                                : nullptr;
}

const QueueSlot* HvlHeap::GetQueue(uint32_t handle) const noexcept {
  return (handle > 0u && handle < queues_.size() && queue_alive_[handle] != 0u) ? &queues_[handle]
                                                                                : nullptr;
}

uint32_t HvlHeap::AllocDynArray(uint32_t elem_width, bool elem_signed, bool elem_string,
                                uint32_t fixed_size, bool elem_four_state, int64_t index_lo,
                                bool index_descending, bool elem_is_handle,
                                std::vector<uint32_t> elem_handle_offsets, uint32_t elem_max_bound,
                                ir::HvlKind elem_kind, std::vector<ir::HvlKind> elem_handle_kinds) {
  const uint64_t cost = sizeof(DynArraySlot) + static_cast<uint64_t>(fixed_size) * sizeof(HvlValue);
  if (!TryAccountBytes(cost)) {
    return 0u;
  }
  DynArraySlot slot{
      .elem_width = elem_width,
      .elem_signed = elem_signed,
      .elem_four_state = elem_four_state,
      .elem_string = elem_string,
      .elem_is_handle = elem_is_handle,
      .elem_max_bound = elem_max_bound,
      .index_lo = index_lo,
      .index_descending = index_descending,
      .elem_kind = elem_kind,
      .elem_handle_offsets = std::move(elem_handle_offsets),
      .elem_handle_kinds = std::move(elem_handle_kinds),
      .elems = {},
  };
  if (fixed_size > 0u) {
    const HvlValue fill =
        elem_is_handle
            ? HvlValue::FromHandle(0)
            : (elem_string
                   ? HvlValue::FromString({})
                   : HvlValue::FromLogic(elem_four_state ? Logic4::AllX(elem_width)
                                                         : Logic4::Zero(elem_width, elem_signed)));
    slot.elems.assign(fixed_size, fill);
  }
  uint32_t id = 0u;
  if (!free_dyn_arrays_.empty()) {
    id = free_dyn_arrays_.back();
    free_dyn_arrays_.pop_back();
    dyn_arrays_[id] = std::move(slot);
    dyn_array_alive_[id] = 1u;
  } else {
    id = static_cast<uint32_t>(dyn_arrays_.size());
    dyn_arrays_.push_back(std::move(slot));
    dyn_array_alive_.push_back(1u);
  }
  ++allocs_since_gc_;
  ++gc_stats_.live_containers;
  if (gc_stats_.live_containers > gc_stats_.peak_live_containers) {
    gc_stats_.peak_live_containers = gc_stats_.live_containers;
  }
  return id;
}

DynArraySlot* HvlHeap::GetDynArray(uint32_t handle) noexcept {
  return (handle > 0u && handle < dyn_arrays_.size() && dyn_array_alive_[handle] != 0u)
             ? &dyn_arrays_[handle]
             : nullptr;
}

const DynArraySlot* HvlHeap::GetDynArray(uint32_t handle) const noexcept {
  return (handle > 0u && handle < dyn_arrays_.size() && dyn_array_alive_[handle] != 0u)
             ? &dyn_arrays_[handle]
             : nullptr;
}

uint32_t HvlHeap::AllocAssocArray(uint32_t elem_width, bool elem_signed, bool key_is_string,
                                  bool elem_is_handle, bool key_is_handle,
                                  std::vector<uint32_t> elem_handle_offsets, bool elem_string,
                                  uint32_t elem_max_bound, ir::HvlKind elem_kind,
                                  std::vector<ir::HvlKind> elem_handle_kinds, uint32_t key_width,
                                  bool key_signed, bool elem_four_state,
                                  std::optional<Logic4> elem_default_val, uint32_t elem_fixed_size,
                                  int64_t elem_fixed_lo, bool elem_fixed_descending,
                                  bool elem_fixed_is_handle) {
  if (!TryAccountBytes(sizeof(AssocArraySlot))) {
    return 0u;
  }
  AssocArraySlot slot{
      .elem_width = elem_width,
      .elem_signed = elem_signed,
      .key_is_string = key_is_string,
      .key_width = key_width,
      .key_signed = key_signed,
      .elem_four_state = elem_four_state,
      .elem_string = elem_string,
      .elem_is_handle = elem_is_handle || (elem_fixed_size > 0u),
      .key_is_handle = key_is_handle,
      .elem_fixed_is_handle = elem_fixed_is_handle,
      .elem_max_bound = elem_max_bound,
      .elem_fixed_size = elem_fixed_size,
      .elem_fixed_lo = elem_fixed_lo,
      .elem_fixed_descending = elem_fixed_descending,
      .elem_kind = elem_kind,
      .elem_handle_offsets = std::move(elem_handle_offsets),
      .elem_handle_kinds = std::move(elem_handle_kinds),
      .str_map = {},
      .int_map = {},
      .default_value = std::nullopt,
      .elem_default_val = std::move(elem_default_val),
  };
  uint32_t id = 0u;
  if (!free_assoc_arrays_.empty()) {
    id = free_assoc_arrays_.back();
    free_assoc_arrays_.pop_back();
    assoc_arrays_[id] = std::move(slot);
    assoc_array_alive_[id] = 1u;
  } else {
    id = static_cast<uint32_t>(assoc_arrays_.size());
    assoc_arrays_.push_back(std::move(slot));
    assoc_array_alive_.push_back(1u);
  }
  ++allocs_since_gc_;
  ++gc_stats_.live_containers;
  if (gc_stats_.live_containers > gc_stats_.peak_live_containers) {
    gc_stats_.peak_live_containers = gc_stats_.live_containers;
  }
  return id;
}

uint32_t HvlHeap::AllocAssocElemFixedArray(uint32_t assoc_handle) {
  const auto* aa = GetAssocArray(assoc_handle);
  if (aa == nullptr || aa->elem_fixed_size == 0u) {
    return 0u;
  }
  const uint32_t ew = aa->elem_width;
  const bool esg = aa->elem_signed;
  const bool estr = aa->elem_string;
  const uint32_t fsz = aa->elem_fixed_size;
  const bool e4s = aa->elem_four_state;
  const int64_t flo = aa->elem_fixed_lo;
  const bool fdesc = aa->elem_fixed_descending;
  const bool eih = aa->elem_fixed_is_handle;
  const std::vector<uint32_t> offs = aa->elem_handle_offsets;
  const std::vector<ir::HvlKind> kinds = aa->elem_handle_kinds;
  const uint32_t emax = aa->elem_max_bound;
  return AllocDynArray(ew, esg, estr, fsz, e4s, flo, fdesc, eih, offs, emax, ir::HvlKind::kNone,
                       kinds);
}

AssocArraySlot* HvlHeap::GetAssocArray(uint32_t handle) noexcept {
  return (handle > 0u && handle < assoc_arrays_.size() && assoc_array_alive_[handle] != 0u)
             ? &assoc_arrays_[handle]
             : nullptr;
}

const AssocArraySlot* HvlHeap::GetAssocArray(uint32_t handle) const noexcept {
  return (handle > 0u && handle < assoc_arrays_.size() && assoc_array_alive_[handle] != 0u)
             ? &assoc_arrays_[handle]
             : nullptr;
}

ObjectId HvlHeap::AllocObject(ClassId class_id, size_t field_count) {
  const uint64_t cost =
      sizeof(ClassObjectSlot) + static_cast<uint64_t>(field_count) * sizeof(HvlValue);
  if (!TryAccountBytes(cost)) {
    return ObjectId::Invalid();
  }
  ClassObjectSlot slot{
      .class_id = class_id,
      .fields = std::vector<HvlValue>(field_count),
  };
  uint32_t raw_id = 0u;
  if (!free_objects_.empty()) {
    raw_id = free_objects_.back();
    free_objects_.pop_back();
    objects_[raw_id] = std::move(slot);
    object_alive_[raw_id] = 1u;
  } else {
    raw_id = static_cast<uint32_t>(objects_.size());
    objects_.push_back(std::move(slot));
    object_alive_.push_back(1u);
  }
  ++allocs_since_gc_;
  ++gc_stats_.total_allocated_objects;
  ++gc_stats_.live_objects;
  if (gc_stats_.live_objects > gc_stats_.peak_live_objects) {
    gc_stats_.peak_live_objects = gc_stats_.live_objects;
  }
  return ObjectId(raw_id);
}

ClassObjectSlot* HvlHeap::GetObject(ObjectId id) noexcept {
  return (id.IsValid() && id.raw > 0u && id.Index() < objects_.size() &&
          object_alive_[id.Index()] != 0u)
             ? &objects_[id.Index()]
             : nullptr;
}

const ClassObjectSlot* HvlHeap::GetObject(ObjectId id) const noexcept {
  return (id.IsValid() && id.raw > 0u && id.Index() < objects_.size() &&
          object_alive_[id.Index()] != 0u)
             ? &objects_[id.Index()]
             : nullptr;
}

void HvlHeap::SweepUnmarked(const std::vector<uint8_t>& marked_objects,
                            const std::vector<uint8_t>& marked_queues,
                            const std::vector<uint8_t>& marked_dyn_arrays,
                            const std::vector<uint8_t>& marked_assoc_arrays) noexcept {
  ++gc_stats_.collections;
  allocs_since_gc_ = 0u;

  for (size_t i = 1u; i < objects_.size(); ++i) {
    if (object_alive_[i] == 0u) {
      continue;
    }
    if (i < marked_objects.size() && marked_objects[i] != 0u) {
      continue;
    }
    uint64_t freed_bytes = sizeof(ClassObjectSlot);
    for (const HvlValue& fv : objects_[i].fields) {
      freed_bytes += EstimateValueBytes(fv);
    }
    objects_[i] = ClassObjectSlot{};
    object_alive_[i] = 0u;
    free_objects_.push_back(static_cast<uint32_t>(i));
    ReleaseBytes(freed_bytes);
    if (gc_stats_.live_objects > 0u) {
      --gc_stats_.live_objects;
    }
    ++gc_stats_.reclaimed_objects;
  }

  for (size_t i = 1u; i < queues_.size(); ++i) {
    if (queue_alive_[i] == 0u) {
      continue;
    }
    if (i < marked_queues.size() && marked_queues[i] != 0u) {
      continue;
    }
    uint64_t freed_bytes = sizeof(QueueSlot);
    for (const HvlValue& ev : queues_[i].elems) {
      freed_bytes += EstimateValueBytes(ev);
    }
    queues_[i] = QueueSlot{};
    queue_alive_[i] = 0u;
    free_queues_.push_back(static_cast<uint32_t>(i));
    ReleaseBytes(freed_bytes);
    if (gc_stats_.live_containers > 0u) {
      --gc_stats_.live_containers;
    }
    ++gc_stats_.reclaimed_containers;
  }

  for (size_t i = 1u; i < dyn_arrays_.size(); ++i) {
    if (dyn_array_alive_[i] == 0u) {
      continue;
    }
    if (i < marked_dyn_arrays.size() && marked_dyn_arrays[i] != 0u) {
      continue;
    }
    uint64_t freed_bytes = sizeof(DynArraySlot);
    for (const HvlValue& ev : dyn_arrays_[i].elems) {
      freed_bytes += EstimateValueBytes(ev);
    }
    dyn_arrays_[i] = DynArraySlot{};
    dyn_array_alive_[i] = 0u;
    free_dyn_arrays_.push_back(static_cast<uint32_t>(i));
    ReleaseBytes(freed_bytes);
    if (gc_stats_.live_containers > 0u) {
      --gc_stats_.live_containers;
    }
    ++gc_stats_.reclaimed_containers;
  }

  for (size_t i = 1u; i < assoc_arrays_.size(); ++i) {
    if (assoc_array_alive_[i] == 0u) {
      continue;
    }
    if (i < marked_assoc_arrays.size() && marked_assoc_arrays[i] != 0u) {
      continue;
    }
    uint64_t freed_bytes = sizeof(AssocArraySlot);
    for (const auto& [k, v] : assoc_arrays_[i].str_map) {
      freed_bytes += k.size() + EstimateValueBytes(v);
    }
    for (const auto& [k, v] : assoc_arrays_[i].int_map) {
      (void)k;
      freed_bytes += sizeof(int64_t) + EstimateValueBytes(v);
    }
    assoc_arrays_[i] = AssocArraySlot{};
    assoc_array_alive_[i] = 0u;
    free_assoc_arrays_.push_back(static_cast<uint32_t>(i));
    ReleaseBytes(freed_bytes);
    if (gc_stats_.live_containers > 0u) {
      --gc_stats_.live_containers;
    }
    ++gc_stats_.reclaimed_containers;
  }
}

void HvlHeap::RebuildFreeListsAndStats() noexcept {
  free_objects_.clear();
  free_queues_.clear();
  free_dyn_arrays_.clear();
  free_assoc_arrays_.clear();
  if (object_alive_.size() != objects_.size()) {
    object_alive_.assign(objects_.size(), 1u);
    if (!object_alive_.empty()) {
      object_alive_[0] = 0u;
    }
  }
  if (queue_alive_.size() != queues_.size()) {
    queue_alive_.assign(queues_.size(), 1u);
    if (!queue_alive_.empty()) {
      queue_alive_[0] = 0u;
    }
  }
  if (dyn_array_alive_.size() != dyn_arrays_.size()) {
    dyn_array_alive_.assign(dyn_arrays_.size(), 1u);
    if (!dyn_array_alive_.empty()) {
      dyn_array_alive_[0] = 0u;
    }
  }
  if (assoc_array_alive_.size() != assoc_arrays_.size()) {
    assoc_array_alive_.assign(assoc_arrays_.size(), 1u);
    if (!assoc_array_alive_.empty()) {
      assoc_array_alive_[0] = 0u;
    }
  }

  uint64_t total_bytes = 0u;
  if (events_.size() > 1u) {
    total_bytes += (events_.size() - 1u) * sizeof(EventSlot);
  }
  if (semaphores_.size() > 1u) {
    total_bytes += (semaphores_.size() - 1u) * sizeof(SemaphoreSlot);
  }
  for (size_t i = 1u; i < mailboxes_.size(); ++i) {
    total_bytes += sizeof(MailboxSlot);
    for (const HvlValue& hv : mailboxes_[i].queue) {
      total_bytes += EstimateValueBytes(hv);
    }
  }
  for (size_t i = 1u; i < covergroups_.size(); ++i) {
    total_bytes += sizeof(CovergroupInstSlot) + covergroups_[i].inst_name.size();
  }
  for (size_t i = 1u; i < local_cells_.size(); ++i) {
    total_bytes += sizeof(Logic4);
    if (local_cells_[i].Width() > 64u) {
      const uint64_t words = (static_cast<uint64_t>(local_cells_[i].Width()) + 63u) / 64u;
      total_bytes += words * 16u;
    }
  }

  uint64_t live_obj = 0u;
  for (size_t i = objects_.size(); i-- > 1u;) {
    if (object_alive_[i] != 0u) {
      ++live_obj;
      total_bytes += sizeof(ClassObjectSlot);
      for (const HvlValue& fv : objects_[i].fields) {
        total_bytes += EstimateValueBytes(fv);
      }
    } else {
      free_objects_.push_back(static_cast<uint32_t>(i));
    }
  }
  uint64_t live_cont = 0u;
  for (size_t i = queues_.size(); i-- > 1u;) {
    if (queue_alive_[i] != 0u) {
      ++live_cont;
      total_bytes += sizeof(QueueSlot);
      for (const HvlValue& ev : queues_[i].elems) {
        total_bytes += EstimateValueBytes(ev);
      }
    } else {
      free_queues_.push_back(static_cast<uint32_t>(i));
    }
  }
  for (size_t i = dyn_arrays_.size(); i-- > 1u;) {
    if (dyn_array_alive_[i] != 0u) {
      ++live_cont;
      total_bytes += sizeof(DynArraySlot);
      for (const HvlValue& ev : dyn_arrays_[i].elems) {
        total_bytes += EstimateValueBytes(ev);
      }
    } else {
      free_dyn_arrays_.push_back(static_cast<uint32_t>(i));
    }
  }
  for (size_t i = assoc_arrays_.size(); i-- > 1u;) {
    if (assoc_array_alive_[i] != 0u) {
      ++live_cont;
      const AssocArraySlot& aa = assoc_arrays_[i];
      total_bytes += sizeof(AssocArraySlot);
      for (const auto& [k, v] : aa.str_map) {
        total_bytes += k.size() + EstimateValueBytes(v);
      }
      for (const auto& [k, v] : aa.int_map) {
        (void)k;
        total_bytes += sizeof(int64_t) + EstimateValueBytes(v);
      }
      if (aa.default_value.has_value()) {
        total_bytes += EstimateValueBytes(*aa.default_value);
      }
    } else {
      free_assoc_arrays_.push_back(static_cast<uint32_t>(i));
    }
  }
  gc_stats_.live_objects = live_obj;
  gc_stats_.live_containers = live_cont;
  if (live_obj > gc_stats_.peak_live_objects) {
    gc_stats_.peak_live_objects = live_obj;
  }
  if (live_cont > gc_stats_.peak_live_containers) {
    gc_stats_.peak_live_containers = live_cont;
  }
  estimated_bytes_ = total_bytes;
  if (estimated_bytes_ > gc_stats_.peak_estimated_bytes) {
    gc_stats_.peak_estimated_bytes = estimated_bytes_;
  }
  allocs_since_gc_ = 0u;
  memory_limit_exceeded_ = (max_bytes_ > 0u && estimated_bytes_ > max_bytes_);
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
  uint64_t cost = sizeof(Logic4);
  if (initial.Width() > 64u) {
    const uint64_t words = (static_cast<uint64_t>(initial.Width()) + 63u) / 64u;
    cost += words * 16u;
  }
  if (!TryAccountBytes(cost)) {
    return 0u;
  }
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
