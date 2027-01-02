// =============================================================================
// svpp_sim/src/checkpoint_hvl.cpp — Full HVL Heap Arena Checkpoint Codec
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Serializes and restores all 9 `HvlHeap` arenas for V2 checkpoints:
//   1. Named `event` slots (trigger timestamps + waiter lists)
//   2. `semaphore` slots (key counts + FIFO waiter queues)
//   3. `mailbox` slots (bound, queued `HvlValue` payloads, get/put waiters)
//   4. Bounded/unbounded queues (`[$]` / `[$:N]`) with slot liveness masks
//   5. Dynamic arrays (`[]`) with bounds, ordering, and slot liveness masks
//   6. Associative arrays (string/integer maps + default value + liveness)
//   7. OOP class instances (class ID, per-object PRNG state, fields, `rand_mode`,
//      and `constraint_mode` overrides)
//   8. Covergroup instance handles
//   9. Shared lexical local cells for `fork..join` closures
//
// Invariants:
// - Slot 0 in every `HvlHeap` arena is the reserved null/invalid sentinel; loops
//   start at index `1` and counts must be `>= 1`.
// - Every deserialized count is validated against remaining unread bytes via
//   `BinReader::NeedElements` before resizing vectors.
// - After restoring all 9 arenas, `HvlHeap::RebuildFreeListsAndStats()` is
//   called so GC telemetry and free-slot reuse lists remain exact.
// =============================================================================

/// @file checkpoint_hvl.cpp
/// @brief Binary checkpoint serializer and deserializer for `svpp::sim::HvlHeap`.

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "checkpoint_internal.hpp"

namespace svpp::sim::ckpt_detail {

void WriteHvlHeapSection(BinWriter& w, const HvlHeap& heap) {
  // 1. Named events.
  const auto& evs = heap.Events();
  w.U32(static_cast<uint32_t>(evs.size()));
  for (size_t i = 1u; i < evs.size(); ++i) {
    w.Bool(evs[i].last_triggered_time.has_value());
    w.U64(evs[i].last_triggered_time.value_or(0u));
    w.U32(static_cast<uint32_t>(evs[i].waiters.size()));
    for (ProcessId pid : evs[i].waiters) {
      w.U32(pid.raw);
    }
  }

  // 2. Semaphores.
  const auto& sems = heap.Semaphores();
  w.U32(static_cast<uint32_t>(sems.size()));
  for (size_t i = 1u; i < sems.size(); ++i) {
    w.I64(sems[i].keys);
    w.U32(static_cast<uint32_t>(sems[i].waiters.size()));
    for (const auto& sw : sems[i].waiters) {
      w.U32(sw.proc.raw);
      w.I64(sw.requested);
    }
  }

  // 3. Mailboxes.
  const auto& mbs = heap.Mailboxes();
  w.U32(static_cast<uint32_t>(mbs.size()));
  for (size_t i = 1u; i < mbs.size(); ++i) {
    w.U32(mbs[i].bound);
    w.U32(static_cast<uint32_t>(mbs[i].queue.size()));
    for (const HvlValue& hv : mbs[i].queue) {
      w.Value(hv);
    }
    w.U32(static_cast<uint32_t>(mbs[i].get_waiters.size()));
    for (ProcessId pid : mbs[i].get_waiters) {
      w.U32(pid.raw);
    }
    w.U32(static_cast<uint32_t>(mbs[i].put_waiters.size()));
    for (ProcessId pid : mbs[i].put_waiters) {
      w.U32(pid.raw);
    }
  }

  // 4. Queues.
  const auto& qs = heap.Queues();
  w.U32(static_cast<uint32_t>(qs.size()));
  for (size_t i = 1u; i < qs.size(); ++i) {
    const bool alive = heap.IsQueueAlive(static_cast<uint32_t>(i));
    w.Bool(alive);
    if (!alive) {
      continue;
    }
    w.U32(qs[i].elem_width);
    w.Bool(qs[i].elem_signed);
    w.Bool(qs[i].elem_four_state);
    w.Bool(qs[i].elem_string);
    w.Bool(qs[i].elem_is_handle);
    w.U32(qs[i].max_bound);
    w.U32(qs[i].elem_max_bound);
    w.U8(static_cast<uint8_t>(qs[i].elem_kind));
    w.U32(static_cast<uint32_t>(qs[i].elem_handle_offsets.size()));
    for (uint32_t off : qs[i].elem_handle_offsets) {
      w.U32(off);
    }
    w.U32(static_cast<uint32_t>(qs[i].elem_handle_kinds.size()));
    for (ir::HvlKind hk : qs[i].elem_handle_kinds) {
      w.U8(static_cast<uint8_t>(hk));
    }
    const size_t qn = qs[i].Size();
    w.U32(static_cast<uint32_t>(qn));
    for (size_t k = 0u; k < qn; ++k) {
      w.Value(qs[i].Get(k));
    }
  }

  // 5. Dynamic arrays.
  const auto& das = heap.DynArrays();
  w.U32(static_cast<uint32_t>(das.size()));
  for (size_t i = 1u; i < das.size(); ++i) {
    const bool alive = heap.IsDynArrayAlive(static_cast<uint32_t>(i));
    w.Bool(alive);
    if (!alive) {
      continue;
    }
    w.U32(das[i].elem_width);
    w.Bool(das[i].elem_signed);
    w.Bool(das[i].elem_four_state);
    w.Bool(das[i].elem_string);
    w.Bool(das[i].elem_is_handle);
    w.U32(das[i].elem_max_bound);
    w.I64(das[i].index_lo);
    w.Bool(das[i].index_descending);
    w.U8(static_cast<uint8_t>(das[i].elem_kind));
    w.U32(static_cast<uint32_t>(das[i].elem_handle_offsets.size()));
    for (uint32_t off : das[i].elem_handle_offsets) {
      w.U32(off);
    }
    w.U32(static_cast<uint32_t>(das[i].elem_handle_kinds.size()));
    for (ir::HvlKind hk : das[i].elem_handle_kinds) {
      w.U8(static_cast<uint8_t>(hk));
    }
    const size_t dan = das[i].Size();
    w.U32(static_cast<uint32_t>(dan));
    for (size_t k = 0u; k < dan; ++k) {
      w.Value(das[i].Get(k));
    }
  }

  // 6. Associative arrays.
  const auto& aas = heap.AssocArrays();
  w.U32(static_cast<uint32_t>(aas.size()));
  for (size_t i = 1u; i < aas.size(); ++i) {
    const bool alive = heap.IsAssocArrayAlive(static_cast<uint32_t>(i));
    w.Bool(alive);
    if (!alive) {
      continue;
    }
    w.U32(aas[i].elem_width);
    w.Bool(aas[i].elem_signed);
    w.Bool(aas[i].key_is_string);
    w.U32(aas[i].key_width);
    w.Bool(aas[i].key_signed);
    w.Bool(aas[i].elem_four_state);
    w.Bool(aas[i].elem_string);
    w.Bool(aas[i].elem_is_handle);
    w.Bool(aas[i].key_is_handle);
    w.Bool(aas[i].elem_fixed_is_handle);
    w.U32(aas[i].elem_max_bound);
    w.U32(aas[i].elem_fixed_size);
    w.I64(aas[i].elem_fixed_lo);
    w.Bool(aas[i].elem_fixed_descending);
    w.U8(static_cast<uint8_t>(aas[i].elem_kind));
    w.U32(static_cast<uint32_t>(aas[i].elem_handle_offsets.size()));
    for (uint32_t off : aas[i].elem_handle_offsets) {
      w.U32(off);
    }
    w.U32(static_cast<uint32_t>(aas[i].elem_handle_kinds.size()));
    for (ir::HvlKind hk : aas[i].elem_handle_kinds) {
      w.U8(static_cast<uint8_t>(hk));
    }
    w.U32(static_cast<uint32_t>(aas[i].str_map.size()));
    for (const auto& [k, v] : aas[i].str_map) {
      w.Str(k);
      w.Value(v);
    }
    w.U32(static_cast<uint32_t>(aas[i].int_map.size()));
    for (const auto& [k, v] : aas[i].int_map) {
      w.I64(k);
      w.Value(v);
    }
    if (const auto& def_v = aas[i].default_value; def_v.has_value()) {
      w.Bool(true);
      w.Value(*def_v);
    } else {
      w.Bool(false);
    }
    if (const auto& edef = aas[i].elem_default_val; edef.has_value()) {
      w.Bool(true);
      w.Logic(*edef);
    } else {
      w.Bool(false);
    }
  }

  // 7. OOP class objects (including per-object RNG state, fields, rand_mode, constraint_mode).
  const auto& objs = heap.Objects();
  w.U32(static_cast<uint32_t>(objs.size()));
  for (size_t i = 1u; i < objs.size(); ++i) {
    const bool alive = heap.IsObjectAlive(static_cast<uint32_t>(i));
    w.Bool(alive);
    if (!alive) {
      continue;
    }
    w.U32(objs[i].class_id.raw);
    w.U64(objs[i].rng_state);
    w.Bool(objs[i].rng_initialized);
    w.Bool(objs[i].rand_mode_disabled);
    w.U32(static_cast<uint32_t>(objs[i].fields.size()));
    for (const HvlValue& fv : objs[i].fields) {
      w.Value(fv);
    }
    w.U32(static_cast<uint32_t>(objs[i].field_rand_mode.size()));
    for (const auto& [k, v] : objs[i].field_rand_mode) {
      w.Str(k);
      w.Bool(v);
    }
    w.U32(static_cast<uint32_t>(objs[i].constraint_mode.size()));
    for (const auto& [k, v] : objs[i].constraint_mode) {
      w.Str(k);
      w.Bool(v);
    }
  }

  // 8. Covergroup instances.
  const auto& cgs = heap.Covergroups();
  w.U32(static_cast<uint32_t>(cgs.size()));
  for (size_t i = 1u; i < cgs.size(); ++i) {
    w.U32(cgs[i].covergroup_id);
    w.U32(cgs[i].collector_handle);
    w.U32(cgs[i].owner_obj.raw);
    w.Str(cgs[i].inst_name);
  }

  // 9. Shared local cells (`fork..join` lexical sharing).
  const auto& cells = heap.LocalCells();
  w.U32(static_cast<uint32_t>(cells.size()));
  for (size_t i = 1u; i < cells.size(); ++i) {
    w.Logic(cells[i]);
  }
}

Status ReadHvlHeapSection(BinReader& r, HvlHeap& heap, size_t nprocs, size_t nclasses,
                          uint32_t version) {
  auto fail = [](std::string_view msg) -> Status {
    return std::unexpected(Error::Make(ErrorCode::kIo, std::string(msg)));
  };
  auto valid_proc = [nprocs](ProcessId p) noexcept -> bool {
    return p.IsValid() && p.Index() < nprocs;
  };
  auto valid_elem_width = [](uint32_t w) noexcept -> bool { return w > 0u && w <= 1'048'576u; };

  // 1. Named events.
  uint32_t nev = 0;
  if (!r.U32(nev) || nev == 0u || !r.NeedElements(nev - 1u, 13u)) {
    return fail("invalid checkpoint HVL event count");
  }
  auto& evs = heap.MutableEvents();
  evs.assign(nev, EventSlot{});
  for (uint32_t i = 1u; i < nev; ++i) {
    bool has_t = false;
    uint64_t t = 0;
    uint32_t nw = 0;
    if (!r.Bool(has_t) || !r.U64(t) || !r.U32(nw) || !r.NeedElements(nw, 4u)) {
      return fail("truncated checkpoint HVL event");
    }
    if (has_t) {
      evs[i].last_triggered_time = t;
    }
    evs[i].waiters.resize(nw);
    for (uint32_t k = 0; k < nw; ++k) {
      if (!r.U32(evs[i].waiters[k].raw)) {
        return fail("truncated checkpoint HVL event waiter");
      }
      if (!valid_proc(evs[i].waiters[k])) {
        return fail("invalid ProcessId in checkpoint HVL event waiter");
      }
    }
  }

  // 2. Semaphores.
  uint32_t nsem = 0;
  if (!r.U32(nsem) || nsem == 0u || !r.NeedElements(nsem - 1u, 12u)) {
    return fail("invalid checkpoint HVL semaphore count");
  }
  auto& sems = heap.Semaphores();
  sems.assign(nsem, SemaphoreSlot{});
  for (uint32_t i = 1u; i < nsem; ++i) {
    uint32_t nw = 0;
    if (!r.I64(sems[i].keys) || !r.U32(nw) || !r.NeedElements(nw, 12u)) {
      return fail("truncated checkpoint HVL semaphore");
    }
    for (uint32_t k = 0; k < nw; ++k) {
      SemaphoreSlot::Waiter sw;
      if (!r.U32(sw.proc.raw) || !r.I64(sw.requested)) {
        return fail("truncated checkpoint HVL semaphore waiter");
      }
      if (!valid_proc(sw.proc)) {
        return fail("invalid ProcessId in checkpoint HVL semaphore waiter");
      }
      sems[i].waiters.push_back(sw);
    }
  }

  // 3. Mailboxes.
  uint32_t nmb = 0;
  if (!r.U32(nmb) || nmb == 0u || !r.NeedElements(nmb - 1u, 16u)) {
    return fail("invalid checkpoint HVL mailbox count");
  }
  auto& mbs = heap.MutableMailboxes();
  mbs.assign(nmb, MailboxSlot{});
  for (uint32_t i = 1u; i < nmb; ++i) {
    uint32_t nq = 0;
    if (!r.U32(mbs[i].bound) || !r.U32(nq) || !r.NeedElements(nq, 5u)) {
      return fail("truncated checkpoint HVL mailbox");
    }
    for (uint32_t k = 0; k < nq; ++k) {
      HvlValue hv;
      if (!r.Value(hv)) {
        return fail("truncated checkpoint HVL mailbox item");
      }
      mbs[i].queue.push_back(std::move(hv));
    }
    uint32_t ngw = 0;
    if (!r.U32(ngw) || !r.NeedElements(ngw, 4u)) {
      return fail("truncated checkpoint HVL mailbox get_waiters");
    }
    for (uint32_t k = 0; k < ngw; ++k) {
      ProcessId pid;
      if (!r.U32(pid.raw)) {
        return fail("truncated checkpoint HVL mailbox get_waiter");
      }
      if (!valid_proc(pid)) {
        return fail("invalid ProcessId in checkpoint HVL mailbox get_waiter");
      }
      mbs[i].get_waiters.push_back(pid);
    }
    uint32_t npw = 0;
    if (!r.U32(npw) || !r.NeedElements(npw, 4u)) {
      return fail("truncated checkpoint HVL mailbox put_waiters");
    }
    for (uint32_t k = 0; k < npw; ++k) {
      ProcessId pid;
      if (!r.U32(pid.raw)) {
        return fail("truncated checkpoint HVL mailbox put_waiter");
      }
      if (!valid_proc(pid)) {
        return fail("invalid ProcessId in checkpoint HVL mailbox put_waiter");
      }
      mbs[i].put_waiters.push_back(pid);
    }
  }

  // 4. Queues.
  uint32_t nq = 0;
  if (!r.U32(nq) || nq == 0u || !r.NeedElements(nq - 1u, 1u)) {
    return fail("invalid checkpoint HVL queue count");
  }
  auto& qs = heap.MutableQueues();
  auto& q_alive = heap.MutableQueueAlive();
  qs.assign(nq, QueueSlot{});
  q_alive.assign(nq, 0u);
  for (uint32_t i = 1u; i < nq; ++i) {
    bool alive = false;
    if (!r.Bool(alive)) {
      return fail("truncated checkpoint HVL queue flag");
    }
    q_alive[i] = alive ? 1u : 0u;
    if (!alive) {
      continue;
    }
    uint32_t nho = 0;
    uint32_t nhk = 0;
    uint32_t ne = 0;
    uint8_t ek_raw = 0;
    if (!r.U32(qs[i].elem_width) || !r.Bool(qs[i].elem_signed) ||
        (version >= 6u && !r.Bool(qs[i].elem_four_state)) || !r.Bool(qs[i].elem_string) ||
        !r.Bool(qs[i].elem_is_handle) || !r.U32(qs[i].max_bound) || !r.U32(qs[i].elem_max_bound) ||
        (version >= 5u && !r.U8(ek_raw)) || !r.U32(nho) || !r.NeedElements(nho, 4u)) {
      return fail("truncated checkpoint HVL queue header");
    }
    qs[i].elem_kind = (ek_raw <= static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef))
                          ? static_cast<ir::HvlKind>(ek_raw)
                          : ir::HvlKind::kNone;
    if (!valid_elem_width(qs[i].elem_width)) {
      return fail("invalid elem_width in checkpoint HVL queue");
    }
    qs[i].elem_handle_offsets.resize(nho);
    for (uint32_t k = 0; k < nho; ++k) {
      if (!r.U32(qs[i].elem_handle_offsets[k])) {
        return fail("truncated checkpoint HVL queue handle offset");
      }
      if (static_cast<uint64_t>(qs[i].elem_handle_offsets[k]) + 64u >
          static_cast<uint64_t>(qs[i].elem_width)) {
        return fail("invalid handle offset in checkpoint HVL queue");
      }
    }
    if (version >= 5u) {
      if (!r.U32(nhk) || !r.NeedElements(nhk, 1u)) {
        return fail("truncated checkpoint HVL queue handle kinds");
      }
      qs[i].elem_handle_kinds.resize(nhk);
      for (uint32_t k = 0; k < nhk; ++k) {
        uint8_t raw_hk = 0;
        if (!r.U8(raw_hk)) {
          return fail("truncated checkpoint HVL queue handle kind");
        }
        qs[i].elem_handle_kinds[k] = (raw_hk <= static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef))
                                         ? static_cast<ir::HvlKind>(raw_hk)
                                         : ir::HvlKind::kNone;
      }
    }
    if (version >= 6u) {
      qs[i].InitPackedStorage();
    }
    if (!r.U32(ne) || !r.NeedElements(ne, 5u)) {
      return fail("truncated checkpoint HVL queue elem count");
    }
    qs[i].Reserve(ne);
    for (uint32_t k = 0; k < ne; ++k) {
      HvlValue hv;
      if (!r.Value(hv)) {
        return fail("truncated checkpoint HVL queue elem");
      }
      qs[i].PushBack(std::move(hv));
    }
  }

  // 5. Dynamic arrays.
  uint32_t nda = 0;
  if (!r.U32(nda) || nda == 0u || !r.NeedElements(nda - 1u, 1u)) {
    return fail("invalid checkpoint HVL dyn_array count");
  }
  auto& das = heap.MutableDynArrays();
  auto& da_alive = heap.MutableDynArrayAlive();
  das.assign(nda, DynArraySlot{});
  da_alive.assign(nda, 0u);
  for (uint32_t i = 1u; i < nda; ++i) {
    bool alive = false;
    if (!r.Bool(alive)) {
      return fail("truncated checkpoint HVL dyn_array flag");
    }
    da_alive[i] = alive ? 1u : 0u;
    if (!alive) {
      continue;
    }
    uint32_t nho = 0;
    uint32_t nhk = 0;
    uint32_t ne = 0;
    uint8_t ek_raw = 0;
    if (!r.U32(das[i].elem_width) || !r.Bool(das[i].elem_signed) ||
        (version >= 6u && !r.Bool(das[i].elem_four_state)) || !r.Bool(das[i].elem_string) ||
        !r.Bool(das[i].elem_is_handle) || !r.U32(das[i].elem_max_bound) ||
        !r.I64(das[i].index_lo) || !r.Bool(das[i].index_descending) ||
        (version >= 5u && !r.U8(ek_raw)) || !r.U32(nho) || !r.NeedElements(nho, 4u)) {
      return fail("truncated checkpoint HVL dyn_array header");
    }
    das[i].elem_kind = (ek_raw <= static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef))
                           ? static_cast<ir::HvlKind>(ek_raw)
                           : ir::HvlKind::kNone;
    if (!valid_elem_width(das[i].elem_width)) {
      return fail("invalid elem_width in checkpoint HVL dyn_array");
    }
    das[i].elem_handle_offsets.resize(nho);
    for (uint32_t k = 0; k < nho; ++k) {
      if (!r.U32(das[i].elem_handle_offsets[k])) {
        return fail("truncated checkpoint HVL dyn_array handle offset");
      }
      if (static_cast<uint64_t>(das[i].elem_handle_offsets[k]) + 64u >
          static_cast<uint64_t>(das[i].elem_width)) {
        return fail("invalid handle offset in checkpoint HVL dyn_array");
      }
    }
    if (version >= 5u) {
      if (!r.U32(nhk) || !r.NeedElements(nhk, 1u)) {
        return fail("truncated checkpoint HVL dyn_array handle kinds");
      }
      das[i].elem_handle_kinds.resize(nhk);
      for (uint32_t k = 0; k < nhk; ++k) {
        uint8_t raw_hk = 0;
        if (!r.U8(raw_hk)) {
          return fail("truncated checkpoint HVL dyn_array handle kind");
        }
        das[i].elem_handle_kinds[k] = (raw_hk <= static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef))
                                          ? static_cast<ir::HvlKind>(raw_hk)
                                          : ir::HvlKind::kNone;
      }
    }
    if (version >= 6u) {
      das[i].InitPackedStorage();
    }
    if (!r.U32(ne) || !r.NeedElements(ne, 5u)) {
      return fail("truncated checkpoint HVL dyn_array elem count");
    }
    das[i].Reserve(ne);
    for (uint32_t k = 0; k < ne; ++k) {
      HvlValue hv;
      if (!r.Value(hv)) {
        return fail("truncated checkpoint HVL dyn_array elem");
      }
      das[i].PushBack(std::move(hv));
    }
  }

  // 6. Associative arrays.
  uint32_t naa = 0;
  if (!r.U32(naa) || naa == 0u || !r.NeedElements(naa - 1u, 1u)) {
    return fail("invalid checkpoint HVL assoc_array count");
  }
  auto& aas = heap.MutableAssocArrays();
  auto& aa_alive = heap.MutableAssocArrayAlive();
  aas.assign(naa, AssocArraySlot{});
  aa_alive.assign(naa, 0u);
  for (uint32_t i = 1u; i < naa; ++i) {
    bool alive = false;
    if (!r.Bool(alive)) {
      return fail("truncated checkpoint HVL assoc_array flag");
    }
    aa_alive[i] = alive ? 1u : 0u;
    if (!alive) {
      continue;
    }
    uint32_t nho = 0;
    uint32_t nhk = 0;
    uint32_t ns = 0;
    uint8_t ek_raw = 0;
    if (!r.U32(aas[i].elem_width) || !r.Bool(aas[i].elem_signed) || !r.Bool(aas[i].key_is_string) ||
        (version >= 5u && (!r.U32(aas[i].key_width) || !r.Bool(aas[i].key_signed) ||
                           !r.Bool(aas[i].elem_four_state))) ||
        !r.Bool(aas[i].elem_string) || !r.Bool(aas[i].elem_is_handle) ||
        !r.Bool(aas[i].key_is_handle) ||
        (version >= 6u && !r.Bool(aas[i].elem_fixed_is_handle)) || !r.U32(aas[i].elem_max_bound) ||
        (version >= 6u && (!r.U32(aas[i].elem_fixed_size) || !r.I64(aas[i].elem_fixed_lo) ||
                           !r.Bool(aas[i].elem_fixed_descending))) ||
        (version >= 5u && !r.U8(ek_raw)) || !r.U32(nho) || !r.NeedElements(nho, 4u)) {
      return fail("truncated checkpoint HVL assoc_array header");
    }
    aas[i].elem_kind = (ek_raw <= static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef))
                           ? static_cast<ir::HvlKind>(ek_raw)
                           : ir::HvlKind::kNone;
    if (!valid_elem_width(aas[i].elem_width)) {
      return fail("invalid elem_width in checkpoint HVL assoc_array");
    }
    aas[i].elem_handle_offsets.resize(nho);
    for (uint32_t k = 0; k < nho; ++k) {
      if (!r.U32(aas[i].elem_handle_offsets[k])) {
        return fail("truncated checkpoint HVL assoc_array handle offset");
      }
      if (static_cast<uint64_t>(aas[i].elem_handle_offsets[k]) + 64u >
          static_cast<uint64_t>(aas[i].elem_width)) {
        return fail("invalid handle offset in checkpoint HVL assoc_array");
      }
    }
    if (version >= 5u) {
      if (!r.U32(nhk) || !r.NeedElements(nhk, 1u)) {
        return fail("truncated checkpoint HVL assoc_array handle kinds");
      }
      aas[i].elem_handle_kinds.resize(nhk);
      for (uint32_t k = 0; k < nhk; ++k) {
        uint8_t raw_hk = 0;
        if (!r.U8(raw_hk)) {
          return fail("truncated checkpoint HVL assoc_array handle kind");
        }
        aas[i].elem_handle_kinds[k] = (raw_hk <= static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef))
                                          ? static_cast<ir::HvlKind>(raw_hk)
                                          : ir::HvlKind::kNone;
      }
    }
    if (!r.U32(ns) || !r.NeedElements(ns, 9u)) {
      return fail("truncated checkpoint HVL assoc_array str count");
    }
    for (uint32_t k = 0; k < ns; ++k) {
      std::string key;
      HvlValue val;
      if (!r.Str(key) || !r.Value(val)) {
        return fail("truncated checkpoint HVL assoc_array str entry");
      }
      aas[i].str_map.emplace(std::move(key), std::move(val));
    }
    uint32_t ni = 0;
    if (!r.U32(ni) || !r.NeedElements(ni, 13u)) {
      return fail("truncated checkpoint HVL assoc_array int count");
    }
    for (uint32_t k = 0; k < ni; ++k) {
      int64_t key = 0;
      HvlValue val;
      if (!r.I64(key) || !r.Value(val)) {
        return fail("truncated checkpoint HVL assoc_array int entry");
      }
      aas[i].int_map.emplace(key, std::move(val));
    }
    bool has_def = false;
    if (!r.Bool(has_def)) {
      return fail("truncated checkpoint HVL assoc_array default flag");
    }
    if (has_def) {
      HvlValue dv;
      if (!r.Value(dv)) {
        return fail("truncated checkpoint HVL assoc_array default value");
      }
      aas[i].default_value = std::move(dv);
    }
    if (version >= 5u) {
      bool has_edef = false;
      if (!r.Bool(has_edef)) {
        return fail("truncated checkpoint HVL assoc_array elem_default flag");
      }
      if (has_edef) {
        Logic4 edv;
        if (!r.Logic(edv)) {
          return fail("truncated checkpoint HVL assoc_array elem_default value");
        }
        aas[i].elem_default_val = std::move(edv);
      }
    }
  }

  // 7. OOP class objects.
  uint32_t nobj = 0;
  if (!r.U32(nobj) || nobj == 0u || !r.NeedElements(nobj - 1u, 1u)) {
    return fail("invalid checkpoint HVL object count");
  }
  auto& objs = heap.MutableObjects();
  auto& obj_alive = heap.MutableObjectAlive();
  objs.assign(nobj, ClassObjectSlot{});
  obj_alive.assign(nobj, 0u);
  for (uint32_t i = 1u; i < nobj; ++i) {
    bool alive = false;
    if (!r.Bool(alive)) {
      return fail("truncated checkpoint HVL object flag");
    }
    obj_alive[i] = alive ? 1u : 0u;
    if (!alive) {
      continue;
    }
    uint32_t nf = 0;
    if (!r.U32(objs[i].class_id.raw) || !r.U64(objs[i].rng_state) ||
        !r.Bool(objs[i].rng_initialized)) {
      return fail("truncated checkpoint HVL object header");
    }
    if (version >= 4u) {
      if (!r.Bool(objs[i].rand_mode_disabled)) {
        return fail("truncated checkpoint HVL object rand_mode_disabled flag");
      }
    } else {
      objs[i].rand_mode_disabled = false;
    }
    if (!r.U32(nf) || !r.NeedElements(nf, 5u)) {
      return fail("truncated checkpoint HVL object field count");
    }
    if (!objs[i].class_id.IsValid() || objs[i].class_id.Index() >= nclasses) {
      return fail("invalid ClassId in checkpoint HVL object");
    }
    objs[i].fields.resize(nf);
    for (uint32_t k = 0; k < nf; ++k) {
      if (!r.Value(objs[i].fields[k])) {
        return fail("truncated checkpoint HVL object field");
      }
    }
    uint32_t nrm = 0;
    if (!r.U32(nrm) || !r.NeedElements(nrm, 5u)) {
      return fail("truncated checkpoint HVL rand_mode count");
    }
    for (uint32_t k = 0; k < nrm; ++k) {
      std::string fname;
      bool mode = true;
      if (!r.Str(fname) || !r.Bool(mode)) {
        return fail("truncated checkpoint HVL rand_mode entry");
      }
      objs[i].field_rand_mode.emplace(std::move(fname), mode);
    }
    uint32_t ncm = 0;
    if (!r.U32(ncm) || !r.NeedElements(ncm, 5u)) {
      return fail("truncated checkpoint HVL constraint_mode count");
    }
    for (uint32_t k = 0; k < ncm; ++k) {
      std::string cname;
      bool mode = true;
      if (!r.Str(cname) || !r.Bool(mode)) {
        return fail("truncated checkpoint HVL constraint_mode entry");
      }
      objs[i].constraint_mode.emplace(std::move(cname), mode);
    }
  }

  // 8. Covergroups.
  uint32_t ncg = 0;
  if (!r.U32(ncg) || ncg == 0u || !r.NeedElements(ncg - 1u, 16u)) {
    return fail("invalid checkpoint HVL covergroup count");
  }
  auto& cgs = heap.MutableCovergroups();
  cgs.assign(ncg, CovergroupInstSlot{});
  for (uint32_t i = 1u; i < ncg; ++i) {
    if (!r.U32(cgs[i].covergroup_id) || !r.U32(cgs[i].collector_handle) ||
        !r.U32(cgs[i].owner_obj.raw) || !r.Str(cgs[i].inst_name)) {
      return fail("truncated checkpoint HVL covergroup");
    }
  }

  // 9. Shared local cells.
  uint32_t ncells = 0;
  if (!r.U32(ncells) || ncells == 0u || !r.NeedElements(ncells - 1u, 9u)) {
    return fail("invalid checkpoint HVL local cell count");
  }
  auto& cells = heap.MutableLocalCells();
  cells.assign(ncells, Logic4{});
  for (uint32_t i = 1u; i < ncells; ++i) {
    if (!r.Logic(cells[i])) {
      return fail("truncated checkpoint HVL local cell");
    }
  }

  heap.RebuildFreeListsAndStats();
  if (heap.IsMemoryLimitExceeded()) {
    return fail("checkpoint HVL heap exceeds configured memory limit");
  }
  return OkStatus();
}

}  // namespace svpp::sim::ckpt_detail

namespace svpp::sim {

void Kernel::Impl::WriteDynamicArrayWaitersSection(void* writer_ptr) const {
  auto& w = *static_cast<ckpt_detail::BinWriter*>(writer_ptr);
  w.U32(static_cast<uint32_t>(dynamic_array_waiters_.size()));
  for (const auto& wlist : dynamic_array_waiters_) {
    std::vector<ProcessId> live;
    for (const DynamicArrayWaiter& dw : wlist) {
      if (dw.proc.IsValid() && dw.proc.Index() < procs.size() &&
          procs[dw.proc.Index()].wait_gen == dw.wait_gen &&
          procs[dw.proc.Index()].IsBlockedOn(ProcWaitKind::kEvent)) {
        live.push_back(dw.proc);
      }
    }
    w.U32(static_cast<uint32_t>(live.size()));
    for (ProcessId pid : live) {
      w.U32(pid.raw);
    }
  }
}

Status Kernel::Impl::ReadDynamicArrayWaitersSectionStaged(void* reader_ptr,
                                                          const ir::SimDesign& design,
                                                          StagedCheckpoint& staged) {
  auto& r = *static_cast<ckpt_detail::BinReader*>(reader_ptr);
  uint32_t na = 0u;
  if (!r.U32(na) || na != design.arrays.size() || !r.NeedElements(na, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint dynamic array waiters mismatch"));
  }
  staged.dynamic_array_waiters.assign(na, {});
  for (uint32_t i = 0u; i < na; ++i) {
    uint32_t nw = 0u;
    if (!r.U32(nw) || !r.NeedElements(nw, 4u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated dynamic array waiter list"));
    }
    staged.dynamic_array_waiters[i].resize(nw);
    for (uint32_t k = 0u; k < nw; ++k) {
      if (!r.U32(staged.dynamic_array_waiters[i][k].proc.raw) ||
          !staged.dynamic_array_waiters[i][k].proc.IsValid() ||
          staged.dynamic_array_waiters[i][k].proc.Index() >= staged.procs.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid ProcessId in checkpoint dynamic array waiters"));
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::sim
