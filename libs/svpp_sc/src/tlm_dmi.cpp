// =============================================================================
// libs/svpp_sc/src/tlm_dmi.cpp — IEEE 1666 TLM-2.0 DMI & QuantumKeeper
// =============================================================================
//
// @file tlm_dmi.cpp
// @brief Implements `TlmMemoryTarget` and `TlmInitiatorDmiCache` for IEEE 1666
//        TLM-2.0 blocking transport, DMI grant/invalidation, and fast-path I/O.
//
// Invariants:
//   - `GetDirectMemPtr()` saturates `end_address` at `UINT64_MAX` without
//     unsigned wraparound when `base_address_ + mem_.size() - 1` overflows.
//   - `TlmInitiatorDmiCache::~TlmInitiatorDmiCache()` unregisters every
//     invalidation callback from targets whose weak lifetime token is still
//     live, preventing dangling-`this` UAF regardless of teardown order.
// =============================================================================

#include "svpp/sc/tlm_dmi.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace svpp::sc {

TlmMemoryTarget::TlmMemoryTarget(uint64_t base_address, size_t size_bytes, uint64_t read_latency,
                                 uint64_t write_latency)
    : base_address_(base_address),
      mem_(size_bytes, 0u),
      read_latency_(read_latency),
      write_latency_(write_latency) {}

void TlmMemoryTarget::BTransport(TlmPayload& trans, uint64_t& delay) {
  ++b_transport_count_;
  trans.dmi_allowed = dmi_enabled_ && (dmi_access_ != TlmDmiAccess::kNone);

  if (trans.command == TlmCommand::kIgnore) {
    trans.status = TlmResponseStatus::kOk;
    return;
  }
  if (trans.data.empty() || trans.address < base_address_) {
    trans.status = TlmResponseStatus::kAddressError;
    return;
  }
  const uint64_t offset = trans.address - base_address_;
  if (offset > mem_.size() || trans.data.size() > (mem_.size() - static_cast<size_t>(offset))) {
    trans.status = TlmResponseStatus::kAddressError;
    return;
  }

  const auto off_sz = static_cast<size_t>(offset);
  if (trans.command == TlmCommand::kRead) {
    std::memcpy(trans.data.data(), mem_.data() + off_sz, trans.data.size());
    delay += read_latency_;
    trans.status = TlmResponseStatus::kOk;
    return;
  }
  if (trans.command == TlmCommand::kWrite) {
    std::memcpy(mem_.data() + off_sz, trans.data.data(), trans.data.size());
    delay += write_latency_;
    trans.status = TlmResponseStatus::kOk;
    return;
  }
  trans.status = TlmResponseStatus::kCommandError;
}

bool TlmMemoryTarget::GetDirectMemPtr(const TlmPayload& trans, TlmDmiDescriptor& dmi_out) {
  dmi_out = TlmDmiDescriptor{};
  if (!dmi_enabled_ || dmi_access_ == TlmDmiAccess::kNone || mem_.empty()) {
    return false;
  }
  const uint64_t max_offset = static_cast<uint64_t>(mem_.size()) - 1u;
  const uint64_t end_addr = (base_address_ > std::numeric_limits<uint64_t>::max() - max_offset)
                                ? std::numeric_limits<uint64_t>::max()
                                : (base_address_ + max_offset);
  if (trans.address < base_address_ || trans.address > end_addr) {
    return false;
  }
  dmi_out.dmi_ptr = mem_.data();
  dmi_out.start_address = base_address_;
  dmi_out.end_address = end_addr;
  dmi_out.granted_access = dmi_access_;
  dmi_out.read_latency = read_latency_;
  dmi_out.write_latency = write_latency_;
  ++dmi_grant_count_;
  return true;
}

void TlmMemoryTarget::InvalidateDirectMemPtr(uint64_t start_range, uint64_t end_range) {
  ++dmi_invalidate_count_;
  // Copy callback snapshot so callbacks may safely unregister during broadcast.
  const auto snapshot = invalidators_;
  for (const auto& entry : snapshot) {
    if (entry.cb) {
      entry.cb(start_range, end_range);
    }
  }
}

void TlmMemoryTarget::RegisterInvalidationCallback(InvalidateCallback cb) {
  (void)RegisterInvalidationCallbackWithId(std::move(cb));
}

uint64_t TlmMemoryTarget::RegisterInvalidationCallbackWithId(InvalidateCallback cb) {
  const uint64_t id = next_callback_id_++;
  invalidators_.push_back(CallbackEntry{.id = id, .cb = std::move(cb)});
  return id;
}

void TlmMemoryTarget::UnregisterInvalidationCallback(uint64_t token) noexcept {
  std::erase_if(invalidators_, [token](const CallbackEntry& entry) { return entry.id == token; });
}

TlmInitiatorDmiCache::~TlmInitiatorDmiCache() {
  for (const AttachedTarget& att : attached_targets_) {
    if (att.target != nullptr && !att.lifetime.expired()) {
      att.target->UnregisterInvalidationCallback(att.token);
    }
  }
  attached_targets_.clear();
}

void TlmInitiatorDmiCache::AttachToTarget(TlmMemoryTarget& target) {
  const uint64_t token =
      target.RegisterInvalidationCallbackWithId([this](uint64_t start_range, uint64_t end_range) {
        OnInvalidateDirectMemPtr(start_range, end_range);
      });
  attached_targets_.push_back(AttachedTarget{
      .target = &target,
      .lifetime = target.LifetimeToken(),
      .token = token,
  });
}

void TlmInitiatorDmiCache::OnInvalidateDirectMemPtr(uint64_t start_range, uint64_t end_range) {
  ++invalidation_count_;
  if (start_range > end_range) {
    std::swap(start_range, end_range);
  }
  std::erase_if(regions_, [&](const TlmDmiDescriptor& d) {
    return d.end_address >= start_range && d.start_address <= end_range;
  });
}

const TlmDmiDescriptor* TlmInitiatorDmiCache::FindRegion(uint64_t addr, size_t len,
                                                         bool need_write) const noexcept {
  for (const TlmDmiDescriptor& d : regions_) {
    if (!d.Covers(addr, len)) {
      continue;
    }
    if (need_write ? d.IsWriteAllowed() : d.IsReadAllowed()) {
      return &d;
    }
  }
  return nullptr;
}

void TlmInitiatorDmiCache::InsertRegion(const TlmDmiDescriptor& desc) {
  if (desc.dmi_ptr == nullptr || desc.granted_access == TlmDmiAccess::kNone) {
    return;
  }
  // Evict any overlapping stale descriptor before inserting the fresh grant.
  std::erase_if(regions_, [&](const TlmDmiDescriptor& d) {
    return d.end_address >= desc.start_address && d.start_address <= desc.end_address;
  });
  regions_.push_back(desc);
}

TlmResponseStatus TlmInitiatorDmiCache::Read(TlmMemoryTarget& target, uint64_t addr, uint8_t* dst,
                                             size_t len, TlmQuantumKeeper& qk) {
  if (dst == nullptr || len == 0u) {
    return TlmResponseStatus::kAddressError;
  }
  if (const TlmDmiDescriptor* desc = FindRegion(addr, len, /*need_write=*/false); desc != nullptr) {
    const auto off = static_cast<size_t>(addr - desc->start_address);
    std::memcpy(dst, desc->dmi_ptr + off, len);
    ++dmi_hits_;
    qk.Inc(desc->read_latency);
    if (qk.NeedSync()) {
      (void)qk.Sync();
    }
    return TlmResponseStatus::kOk;
  }

  ++dmi_misses_;
  TlmPayload trans;
  trans.command = TlmCommand::kRead;
  trans.address = addr;
  trans.data.resize(len, 0u);
  uint64_t delay = 0;
  target.BTransport(trans, delay);
  if (trans.status == TlmResponseStatus::kOk) {
    std::memcpy(dst, trans.data.data(), len);
    if (trans.dmi_allowed) {
      TlmDmiDescriptor granted;
      if (target.GetDirectMemPtr(trans, granted)) {
        InsertRegion(granted);
      }
    }
  }
  qk.Inc(delay);
  if (qk.NeedSync()) {
    (void)qk.Sync();
  }
  return trans.status;
}

TlmResponseStatus TlmInitiatorDmiCache::Write(TlmMemoryTarget& target, uint64_t addr,
                                              const uint8_t* src, size_t len,
                                              TlmQuantumKeeper& qk) {
  if (src == nullptr || len == 0u) {
    return TlmResponseStatus::kAddressError;
  }
  if (const TlmDmiDescriptor* desc = FindRegion(addr, len, /*need_write=*/true); desc != nullptr) {
    const auto off = static_cast<size_t>(addr - desc->start_address);
    std::memcpy(desc->dmi_ptr + off, src, len);
    ++dmi_hits_;
    qk.Inc(desc->write_latency);
    if (qk.NeedSync()) {
      (void)qk.Sync();
    }
    return TlmResponseStatus::kOk;
  }

  ++dmi_misses_;
  TlmPayload trans;
  trans.command = TlmCommand::kWrite;
  trans.address = addr;
  trans.data.assign(src, src + len);
  uint64_t delay = 0;
  target.BTransport(trans, delay);
  if (trans.status == TlmResponseStatus::kOk && trans.dmi_allowed) {
    TlmDmiDescriptor granted;
    if (target.GetDirectMemPtr(trans, granted)) {
      InsertRegion(granted);
    }
  }
  qk.Inc(delay);
  if (qk.NeedSync()) {
    (void)qk.Sync();
  }
  return trans.status;
}

}  // namespace svpp::sc
