// =============================================================================
// svpp_sim/src/checkpoint_hvl.cpp — Full HVL Heap, Fork/Threads & Queue Codec
// =============================================================================

#include <cstdint>
#include <string>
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
    w.Bool(qs[i].elem_string);
    w.Bool(qs[i].elem_is_handle);
    w.U32(qs[i].max_bound);
    w.U32(qs[i].elem_max_bound);
    w.U32(static_cast<uint32_t>(qs[i].elems.size()));
    for (const HvlValue& hv : qs[i].elems) {
      w.Value(hv);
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
    w.Bool(das[i].elem_string);
    w.Bool(das[i].elem_is_handle);
    w.U32(das[i].elem_max_bound);
    w.I64(das[i].index_lo);
    w.Bool(das[i].index_descending);
    w.U32(static_cast<uint32_t>(das[i].elems.size()));
    for (const HvlValue& hv : das[i].elems) {
      w.Value(hv);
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
    w.Bool(aas[i].elem_string);
    w.Bool(aas[i].elem_is_handle);
    w.Bool(aas[i].key_is_handle);
    w.U32(aas[i].elem_max_bound);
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

Status ReadHvlHeapSection(BinReader& r, HvlHeap& heap) {
  auto fail = [](std::string_view msg) -> Status {
    return std::unexpected(Error::Make(ErrorCode::kIo, std::string(msg)));
  };

  // 1. Named events.
  uint32_t nev = 0;
  if (!r.U32(nev) || nev == 0u) {
    return fail("invalid checkpoint HVL event count");
  }
  auto& evs = heap.MutableEvents();
  evs.assign(nev, EventSlot{});
  for (uint32_t i = 1u; i < nev; ++i) {
    bool has_t = false;
    uint64_t t = 0;
    uint32_t nw = 0;
    if (!r.Bool(has_t) || !r.U64(t) || !r.U32(nw)) {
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
    }
  }

  // 2. Semaphores.
  uint32_t nsem = 0;
  if (!r.U32(nsem) || nsem == 0u) {
    return fail("invalid checkpoint HVL semaphore count");
  }
  auto& sems = heap.Semaphores();
  sems.assign(nsem, SemaphoreSlot{});
  for (uint32_t i = 1u; i < nsem; ++i) {
    uint32_t nw = 0;
    if (!r.I64(sems[i].keys) || !r.U32(nw)) {
      return fail("truncated checkpoint HVL semaphore");
    }
    for (uint32_t k = 0; k < nw; ++k) {
      SemaphoreSlot::Waiter sw;
      if (!r.U32(sw.proc.raw) || !r.I64(sw.requested)) {
        return fail("truncated checkpoint HVL semaphore waiter");
      }
      sems[i].waiters.push_back(sw);
    }
  }

  // 3. Mailboxes.
  uint32_t nmb = 0;
  if (!r.U32(nmb) || nmb == 0u) {
    return fail("invalid checkpoint HVL mailbox count");
  }
  auto& mbs = heap.MutableMailboxes();
  mbs.assign(nmb, MailboxSlot{});
  for (uint32_t i = 1u; i < nmb; ++i) {
    uint32_t nq = 0;
    if (!r.U32(mbs[i].bound) || !r.U32(nq)) {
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
    if (!r.U32(ngw)) {
      return fail("truncated checkpoint HVL mailbox get_waiters");
    }
    for (uint32_t k = 0; k < ngw; ++k) {
      ProcessId pid;
      if (!r.U32(pid.raw)) {
        return fail("truncated checkpoint HVL mailbox get_waiter");
      }
      mbs[i].get_waiters.push_back(pid);
    }
    uint32_t npw = 0;
    if (!r.U32(npw)) {
      return fail("truncated checkpoint HVL mailbox put_waiters");
    }
    for (uint32_t k = 0; k < npw; ++k) {
      ProcessId pid;
      if (!r.U32(pid.raw)) {
        return fail("truncated checkpoint HVL mailbox put_waiter");
      }
      mbs[i].put_waiters.push_back(pid);
    }
  }

  // 4. Queues.
  uint32_t nq = 0;
  if (!r.U32(nq) || nq == 0u) {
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
    uint32_t ne = 0;
    if (!r.U32(qs[i].elem_width) || !r.Bool(qs[i].elem_signed) || !r.Bool(qs[i].elem_string) ||
        !r.Bool(qs[i].elem_is_handle) || !r.U32(qs[i].max_bound) || !r.U32(qs[i].elem_max_bound) ||
        !r.U32(ne)) {
      return fail("truncated checkpoint HVL queue header");
    }
    for (uint32_t k = 0; k < ne; ++k) {
      HvlValue hv;
      if (!r.Value(hv)) {
        return fail("truncated checkpoint HVL queue elem");
      }
      qs[i].elems.push_back(std::move(hv));
    }
  }

  // 5. Dynamic arrays.
  uint32_t nda = 0;
  if (!r.U32(nda) || nda == 0u) {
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
    uint32_t ne = 0;
    if (!r.U32(das[i].elem_width) || !r.Bool(das[i].elem_signed) || !r.Bool(das[i].elem_string) ||
        !r.Bool(das[i].elem_is_handle) || !r.U32(das[i].elem_max_bound) ||
        !r.I64(das[i].index_lo) || !r.Bool(das[i].index_descending) || !r.U32(ne)) {
      return fail("truncated checkpoint HVL dyn_array header");
    }
    das[i].elems.resize(ne);
    for (uint32_t k = 0; k < ne; ++k) {
      if (!r.Value(das[i].elems[k])) {
        return fail("truncated checkpoint HVL dyn_array elem");
      }
    }
  }

  // 6. Associative arrays.
  uint32_t naa = 0;
  if (!r.U32(naa) || naa == 0u) {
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
    uint32_t ns = 0;
    if (!r.U32(aas[i].elem_width) || !r.Bool(aas[i].elem_signed) || !r.Bool(aas[i].key_is_string) ||
        !r.Bool(aas[i].elem_string) || !r.Bool(aas[i].elem_is_handle) ||
        !r.Bool(aas[i].key_is_handle) || !r.U32(aas[i].elem_max_bound) || !r.U32(ns)) {
      return fail("truncated checkpoint HVL assoc_array header");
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
    if (!r.U32(ni)) {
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
  }

  // 7. OOP class objects.
  uint32_t nobj = 0;
  if (!r.U32(nobj) || nobj == 0u) {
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
        !r.Bool(objs[i].rng_initialized) || !r.U32(nf)) {
      return fail("truncated checkpoint HVL object header");
    }
    objs[i].fields.resize(nf);
    for (uint32_t k = 0; k < nf; ++k) {
      if (!r.Value(objs[i].fields[k])) {
        return fail("truncated checkpoint HVL object field");
      }
    }
    uint32_t nrm = 0;
    if (!r.U32(nrm)) {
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
    if (!r.U32(ncm)) {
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
  if (!r.U32(ncg) || ncg == 0u) {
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
  if (!r.U32(ncells) || ncells == 0u) {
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
  return OkStatus();
}

}  // namespace svpp::sim::ckpt_detail

namespace svpp::sim {

void Kernel::Impl::WriteExtendedCheckpointSection(void* writer_ptr, const void* stbl_ptr) const {
  auto& w = *static_cast<ckpt_detail::BinWriter*>(writer_ptr);
  const auto& stbl = *static_cast<const ckpt_detail::StmtPointerTable*>(stbl_ptr);
  const Kernel::Impl& impl = *this;
  // Extended per-process fields (per-process RNG, shared_local_cells, reactive/program metadata).
  w.U32(static_cast<uint32_t>(impl.procs.size()));
  for (const auto& pr : impl.procs) {
    w.U64(pr.rng_state);
    w.Bool(pr.rng_initialized);
    w.Bool(pr.resume_pending);
    w.Bool(pr.is_reactive);
    w.U32(pr.program_scope.raw);
    w.U32(pr.last_clock_sig.raw);
    w.U8(static_cast<uint8_t>(pr.last_clock_edge));
    w.U64(pr.last_deferred_assert_time);
    w.Bool(pr.origin_subprogram_id.has_value());
    w.U32(pr.origin_subprogram_id.value_or(0u));
    w.U32(static_cast<uint32_t>(pr.shared_local_cells.size()));
    for (uint32_t ch : pr.shared_local_cells) {
      w.U32(ch);
    }
    w.U32(static_cast<uint32_t>(pr.frames.size()));
    for (const auto& fr : pr.frames) {
      w.U32(static_cast<uint32_t>(fr.saved_shared_local_cells.size()));
      for (uint32_t sch : fr.saved_shared_local_cells) {
        w.U32(sch);
      }
    }
  }

  // Reactive queues & Re-NBA queues.
  w.U32(static_cast<uint32_t>(impl.reactive_queue.size()));
  for (ProcessId pid : impl.reactive_queue) {
    w.U32(pid.raw);
  }
  w.U32(static_cast<uint32_t>(impl.re_inactive_queue.size()));
  for (ProcessId pid : impl.re_inactive_queue) {
    w.U32(pid.raw);
  }
  w.U32(static_cast<uint32_t>(impl.re_nba_signal_queue.size()));
  for (const auto& nw : impl.re_nba_signal_queue) {
    w.U32(nw.sig.raw);
    w.Bool(nw.slice_lsb.has_value());
    w.I64(nw.slice_lsb.value_or(0));
    w.U32(nw.slice_width);
    w.Logic(nw.value);
    w.U32(nw.driver.raw);
  }
  w.U32(static_cast<uint32_t>(impl.re_nba_array_queue.size()));
  for (const auto& na : impl.re_nba_array_queue) {
    w.U32(na.arr.raw);
    w.U32(na.linear_idx);
    w.Bool(na.slice_lsb.has_value());
    w.I64(na.slice_lsb.value_or(0));
    w.U32(na.slice_width);
    w.Logic(na.value);
  }
  w.U32(static_cast<uint32_t>(impl.nba_event_triggers.size()));
  for (uint32_t eh : impl.nba_event_triggers) {
    w.U32(eh);
  }
  w.U32(static_cast<uint32_t>(impl.re_nba_event_triggers.size()));
  for (uint32_t eh : impl.re_nba_event_triggers) {
    w.U32(eh);
  }

  // Level-sensitive `wait (expr)` waiters & `wait_order` waiters.
  w.U32(static_cast<uint32_t>(impl.cond_waiters.size()));
  for (ProcessId pid : impl.cond_waiters) {
    w.U32(pid.raw);
  }
  w.U32(static_cast<uint32_t>(impl.wait_order_waiters.size()));
  for (const auto& wo : impl.wait_order_waiters) {
    w.U32(wo.proc.raw);
    w.U32(static_cast<uint32_t>(wo.event_handles.size()));
    for (uint32_t eh : wo.event_handles) {
      w.U32(eh);
    }
    w.U64(static_cast<uint64_t>(wo.next_idx));
    w.U32(stbl.EncodeStmt(wo.pass_stmt));
    w.U32(stbl.EncodeStmt(wo.fail_stmt));
  }

  // Strobe queue & pending delayed event triggers in time_wheel.
  w.U32(static_cast<uint32_t>(impl.strobe_queue.size()));
  for (const auto& se : impl.strobe_queue) {
    w.U32(stbl.EncodeDisplay(se.stmt));
    w.U32(static_cast<uint32_t>(se.locals_snapshot.size()));
    for (const Logic4& lv : se.locals_snapshot) {
      w.Logic(lv);
    }
  }
  w.U32(static_cast<uint32_t>(impl.time_wheel.size()));
  for (const auto& [ts, slot] : impl.time_wheel) {
    w.U64(ts);
    w.U32(static_cast<uint32_t>(slot.delayed_event_triggers.size()));
    for (const auto& [eh, is_re] : slot.delayed_event_triggers) {
      w.U32(eh);
      w.Bool(is_re);
    }
  }

  // Counters, program exit state, pinned GC objects.
  w.U64(impl.error_count);
  w.U64(impl.fatal_count);
  w.U64(impl.xprop_merges);
  w.U64(impl.xprop_2state_losses);
  w.Bool(impl.pending_implicit_finish);
  w.U32(static_cast<uint32_t>(impl.program_scope_exited.size()));
  for (bool ex : impl.program_scope_exited) {
    w.Bool(ex);
  }
  w.U32(static_cast<uint32_t>(impl.pinned_objects.size()));
  for (ObjectId pin : impl.pinned_objects) {
    w.U32(pin.raw);
  }
}

Status Kernel::Impl::ReadExtendedCheckpointSection(void* reader_ptr, const void* stbl_ptr) {
  auto& r = *static_cast<ckpt_detail::BinReader*>(reader_ptr);
  const auto& stbl = *static_cast<const ckpt_detail::StmtPointerTable*>(stbl_ptr);
  Kernel::Impl& impl = *this;
  auto fail = [](std::string_view msg) -> Status {
    return std::unexpected(Error::Make(ErrorCode::kIo, std::string(msg)));
  };

  uint32_t nprocs = 0;
  if (!r.U32(nprocs) || nprocs != impl.procs.size()) {
    return fail("checkpoint extended process count mismatch");
  }
  for (uint32_t pi = 0; pi < nprocs; ++pi) {
    auto& pr = impl.procs[pi];
    uint8_t edge_u8 = 0;
    bool has_origin = false;
    uint32_t origin_id = 0;
    uint32_t nsc = 0;
    if (!r.U64(pr.rng_state) || !r.Bool(pr.rng_initialized) || !r.Bool(pr.resume_pending) ||
        !r.Bool(pr.is_reactive) || !r.U32(pr.program_scope.raw) || !r.U32(pr.last_clock_sig.raw) ||
        !r.U8(edge_u8) || !r.U64(pr.last_deferred_assert_time) || !r.Bool(has_origin) ||
        !r.U32(origin_id) || !r.U32(nsc)) {
      return fail("truncated checkpoint extended process metadata");
    }
    pr.last_clock_edge = static_cast<ir::IrEdge>(edge_u8);
    if (has_origin) {
      pr.origin_subprogram_id = origin_id;
    } else {
      pr.origin_subprogram_id.reset();
    }
    pr.shared_local_cells.resize(nsc);
    for (uint32_t k = 0; k < nsc; ++k) {
      if (!r.U32(pr.shared_local_cells[k])) {
        return fail("truncated checkpoint shared_local_cells");
      }
    }
    uint32_t nfr = 0;
    if (!r.U32(nfr) || nfr != pr.frames.size()) {
      return fail("checkpoint extended frame count mismatch");
    }
    for (uint32_t fi = 0; fi < nfr; ++fi) {
      uint32_t nssc = 0;
      if (!r.U32(nssc)) {
        return fail("truncated checkpoint frame saved_shared_local_cells count");
      }
      pr.frames[fi].saved_shared_local_cells.resize(nssc);
      for (uint32_t k = 0; k < nssc; ++k) {
        if (!r.U32(pr.frames[fi].saved_shared_local_cells[k])) {
          return fail("truncated checkpoint frame saved_shared_local_cell");
        }
      }
    }
  }

  // Reactive & Re-NBA queues.
  impl.reactive_queue.clear();
  impl.re_inactive_queue.clear();
  impl.re_nba_signal_queue.clear();
  impl.re_nba_array_queue.clear();
  impl.nba_event_triggers.clear();
  impl.re_nba_event_triggers.clear();

  uint32_t nrq = 0;
  if (!r.U32(nrq)) {
    return fail("truncated reactive queue");
  }
  for (uint32_t i = 0; i < nrq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw)) {
      return fail("truncated reactive queue entry");
    }
    impl.reactive_queue.push_back(pid);
  }
  uint32_t nriq = 0;
  if (!r.U32(nriq)) {
    return fail("truncated re_inactive queue");
  }
  for (uint32_t i = 0; i < nriq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw)) {
      return fail("truncated re_inactive entry");
    }
    impl.re_inactive_queue.push_back(pid);
  }
  uint32_t nrenba_s = 0;
  if (!r.U32(nrenba_s)) {
    return fail("truncated re_nba signal queue");
  }
  for (uint32_t i = 0; i < nrenba_s; ++i) {
    Kernel::Impl::NbaSignalWrite nw;
    bool has_slice = false;
    int64_t lsb = 0;
    if (!r.U32(nw.sig.raw) || !r.Bool(has_slice) || !r.I64(lsb) || !r.U32(nw.slice_width) ||
        !r.Logic(nw.value) || !r.U32(nw.driver.raw)) {
      return fail("truncated re_nba signal entry");
    }
    if (has_slice) {
      nw.slice_lsb = lsb;
    }
    impl.re_nba_signal_queue.push_back(std::move(nw));
  }
  uint32_t nrenba_a = 0;
  if (!r.U32(nrenba_a)) {
    return fail("truncated re_nba array queue");
  }
  for (uint32_t i = 0; i < nrenba_a; ++i) {
    Kernel::Impl::NbaArrayWrite na;
    bool has_slice = false;
    int64_t lsb = 0;
    if (!r.U32(na.arr.raw) || !r.U32(na.linear_idx) || !r.Bool(has_slice) || !r.I64(lsb) ||
        !r.U32(na.slice_width) || !r.Logic(na.value)) {
      return fail("truncated re_nba array entry");
    }
    if (has_slice) {
      na.slice_lsb = lsb;
    }
    impl.re_nba_array_queue.push_back(std::move(na));
  }
  uint32_t nne = 0;
  if (!r.U32(nne)) {
    return fail("truncated nba_event_triggers");
  }
  impl.nba_event_triggers.resize(nne);
  for (uint32_t i = 0; i < nne; ++i) {
    if (!r.U32(impl.nba_event_triggers[i])) {
      return fail("truncated nba_event_trigger");
    }
  }
  uint32_t nrene = 0;
  if (!r.U32(nrene)) {
    return fail("truncated re_nba_event_triggers");
  }
  impl.re_nba_event_triggers.resize(nrene);
  for (uint32_t i = 0; i < nrene; ++i) {
    if (!r.U32(impl.re_nba_event_triggers[i])) {
      return fail("truncated re_nba_event_trigger");
    }
  }

  // Condition & wait_order waiters.
  uint32_t ncw = 0;
  if (!r.U32(ncw)) {
    return fail("truncated cond_waiters");
  }
  impl.cond_waiters.resize(ncw);
  for (uint32_t i = 0; i < ncw; ++i) {
    if (!r.U32(impl.cond_waiters[i].raw)) {
      return fail("truncated cond_waiter");
    }
  }
  uint32_t nwo = 0;
  if (!r.U32(nwo)) {
    return fail("truncated wait_order_waiters");
  }
  impl.wait_order_waiters.clear();
  impl.wait_order_waiters.resize(nwo);
  for (uint32_t i = 0; i < nwo; ++i) {
    auto& wo = impl.wait_order_waiters[i];
    uint32_t neh = 0;
    uint64_t next_idx = 0;
    uint32_t pass_id = 0;
    uint32_t fail_id = 0;
    if (!r.U32(wo.proc.raw) || !r.U32(neh)) {
      return fail("truncated wait_order header");
    }
    wo.event_handles.resize(neh);
    for (uint32_t k = 0; k < neh; ++k) {
      if (!r.U32(wo.event_handles[k])) {
        return fail("truncated wait_order event handle");
      }
    }
    if (!r.U64(next_idx) || !r.U32(pass_id) || !r.U32(fail_id) ||
        pass_id >= stbl.id_to_stmt.size() || fail_id >= stbl.id_to_stmt.size()) {
      return fail("invalid wait_order tail");
    }
    wo.next_idx = static_cast<size_t>(next_idx);
    wo.pass_stmt = stbl.id_to_stmt[pass_id];
    wo.fail_stmt = stbl.id_to_stmt[fail_id];
  }

  // Strobes & delayed event triggers.
  uint32_t nstrb = 0;
  if (!r.U32(nstrb)) {
    return fail("truncated strobe_queue");
  }
  impl.strobe_queue.clear();
  for (uint32_t i = 0; i < nstrb; ++i) {
    uint32_t ds_id = 0;
    uint32_t nloc = 0;
    if (!r.U32(ds_id) || !r.U32(nloc)) {
      return fail("truncated strobe entry");
    }
    Kernel::Impl::StrobeEntry se;
    se.stmt = stbl.DecodeDisplay(ds_id);
    se.locals_snapshot.resize(nloc);
    for (uint32_t k = 0; k < nloc; ++k) {
      if (!r.Logic(se.locals_snapshot[k])) {
        return fail("truncated strobe local");
      }
    }
    if (se.stmt != nullptr) {
      impl.strobe_queue.push_back(std::move(se));
    }
  }
  uint32_t ntw_ev = 0;
  if (!r.U32(ntw_ev)) {
    return fail("truncated time_wheel delayed events");
  }
  for (uint32_t i = 0; i < ntw_ev; ++i) {
    uint64_t ts = 0;
    uint32_t ndev = 0;
    if (!r.U64(ts) || !r.U32(ndev)) {
      return fail("truncated delayed event slot");
    }
    for (uint32_t k = 0; k < ndev; ++k) {
      uint32_t eh = 0;
      bool is_re = false;
      if (!r.U32(eh) || !r.Bool(is_re)) {
        return fail("truncated delayed event entry");
      }
      impl.time_wheel[ts].delayed_event_triggers.emplace_back(eh, is_re);
    }
  }

  // Counters, program exits, pinned objects.
  uint32_t npex = 0;
  if (!r.U64(impl.error_count) || !r.U64(impl.fatal_count) || !r.U64(impl.xprop_merges) ||
      !r.U64(impl.xprop_2state_losses) || !r.Bool(impl.pending_implicit_finish) || !r.U32(npex)) {
    return fail("truncated extended counters");
  }
  impl.program_scope_exited.resize(npex);
  for (uint32_t i = 0; i < npex; ++i) {
    bool ex = false;
    if (!r.Bool(ex)) {
      return fail("truncated program_scope_exited");
    }
    impl.program_scope_exited[i] = ex;
  }
  uint32_t npin = 0;
  if (!r.U32(npin)) {
    return fail("truncated pinned_objects");
  }
  impl.pinned_objects.resize(npin);
  for (uint32_t i = 0; i < npin; ++i) {
    if (!r.U32(impl.pinned_objects[i].raw)) {
      return fail("truncated pinned object id");
    }
  }
  return OkStatus();
}

}  // namespace svpp::sim
