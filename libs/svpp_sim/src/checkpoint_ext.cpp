// =============================================================================
// svpp_sim/src/checkpoint_ext.cpp — Extended Process, Reactive & Queue Codec
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Serializes and restores V2 extended `Kernel::Impl` runtime state that
// complements the core RTL state in `checkpoint.cpp` / `checkpoint_load.cpp`:
//   - Per-process RNG state, reactive/program scope metadata, deferred-assert
//     timestamps, and `fork..join` shared local-cell bindings
//   - IEEE 1800 §4.4 Reactive / Re-Inactive / Re-NBA queues and event triggers
//   - Level-sensitive `wait (expr)` and `wait_order` waiters
//   - Postponed `$strobe` queues and future delayed event triggers on the
//     time wheel
//   - Error/fatal/X-Prop telemetry counters, program exit state, and GC-pinned
//     object handles
//
// Invariants:
// - `ReadExtendedCheckpointSection` expects `impl.procs` and each process's
//   `frames` to match the counts restored by `Kernel::LoadCheckpoint`.
// - Every deserialized vector count is validated via `BinReader::NeedElements`
//   prior to allocation to prevent OOM on corrupted payloads.
// =============================================================================

/// @file checkpoint_ext.cpp
/// @brief `Kernel::Impl::WriteExtendedCheckpointSection` and
///        `ReadExtendedCheckpointSection` for V2 checkpoints.

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "checkpoint_internal.hpp"

namespace svpp::sim {

void Kernel::Impl::WriteExtendedCheckpointSection(void* writer_ptr, const void* stbl_ptr) const {
  auto& w = *static_cast<ckpt_detail::BinWriter*>(writer_ptr);
  const auto& stbl = *static_cast<const ckpt_detail::StmtPointerTable*>(stbl_ptr);
  const Kernel::Impl& impl = *this;

  // 1. Extended per-process fields (per-process RNG, shared_local_cells, reactive metadata).
  w.U32(static_cast<uint32_t>(impl.procs.size()));
  for (const auto& pr : impl.procs) {
    w.U64(pr.rng_state);
    w.Bool(pr.rng_initialized);
    w.Bool(pr.resume_pending);
    w.Bool(pr.is_reactive);
    w.U32(pr.owner_scope.raw);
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

  // 2. Reactive queues & Re-NBA queues.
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

  // 3. Level-sensitive `wait (expr)` waiters & `wait_order` waiters.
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

  // 4. Strobe queue & pending delayed event triggers in time_wheel.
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
    auto write_nba_sigs = [&](const std::vector<NbaSignalWrite>& q) {
      w.U32(static_cast<uint32_t>(q.size()));
      for (const NbaSignalWrite& nw : q) {
        w.U32(nw.sig.raw);
        w.Bool(nw.slice_lsb.has_value());
        w.I64(nw.slice_lsb.value_or(0));
        w.U32(nw.slice_width);
        w.Logic(nw.value);
        w.U32(nw.driver.raw);
      }
    };
    auto write_nba_arrs = [&](const std::vector<NbaArrayWrite>& q) {
      w.U32(static_cast<uint32_t>(q.size()));
      for (const NbaArrayWrite& na : q) {
        w.U32(na.arr.raw);
        w.U32(na.linear_idx);
        w.Bool(na.slice_lsb.has_value());
        w.I64(na.slice_lsb.value_or(0));
        w.U32(na.slice_width);
        w.Logic(na.value);
      }
    };
    write_nba_sigs(slot.delayed_nba_signals);
    write_nba_arrs(slot.delayed_nba_arrays);
    write_nba_sigs(slot.delayed_re_nba_signals);
    write_nba_arrs(slot.delayed_re_nba_arrays);
  }

  // 5. Counters, program exit state, pinned GC objects.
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

Status Kernel::Impl::ReadExtendedCheckpointSectionStaged(void* reader_ptr, const void* stbl_ptr,
                                                         const ir::SimDesign& design,
                                                         StagedCheckpoint& staged) {
  auto& r = *static_cast<ckpt_detail::BinReader*>(reader_ptr);
  const auto& stbl = *static_cast<const ckpt_detail::StmtPointerTable*>(stbl_ptr);
  auto fail = [](std::string_view msg) -> Status {
    return std::unexpected(Error::Make(ErrorCode::kIo, std::string(msg)));
  };
  const size_t nprocs_total = staged.procs.size();
  auto valid_proc = [nprocs_total](ProcessId p) noexcept -> bool {
    return p.IsValid() && p.Index() < nprocs_total;
  };
  auto valid_opt_proc = [nprocs_total](ProcessId p) noexcept -> bool {
    return !p.IsValid() || p.Index() < nprocs_total;
  };
  auto valid_sig = [&design](SignalId s) noexcept -> bool {
    return s.IsValid() && s.Index() < design.signals.size();
  };
  auto valid_opt_sig = [&design](SignalId s) noexcept -> bool {
    return !s.IsValid() || s.Index() < design.signals.size();
  };
  auto valid_opt_scope = [&design](ScopeId sc) noexcept -> bool {
    return !sc.IsValid() || sc.Index() < design.scopes.size();
  };
  auto valid_arr_elem = [&design](ArrayId a, uint32_t lin) noexcept -> bool {
    return a.IsValid() && a.Index() < design.arrays.size() &&
           lin < design.arrays[a.Index()].total_elems;
  };

  // 1. Extended per-process metadata.
  uint32_t nprocs = 0;
  if (!r.U32(nprocs) || nprocs != staged.procs.size()) {
    return fail("checkpoint extended process count mismatch");
  }
  for (uint32_t pi = 0; pi < nprocs; ++pi) {
    auto& pr = staged.procs[pi];
    uint8_t edge_u8 = 0;
    bool has_origin = false;
    uint32_t origin_id = 0;
    uint32_t nsc = 0;
    if (!r.U64(pr.rng_state) || !r.Bool(pr.rng_initialized) || !r.Bool(pr.resume_pending) ||
        !r.Bool(pr.is_reactive) || !r.U32(pr.owner_scope.raw) || !r.U32(pr.program_scope.raw) ||
        !r.U32(pr.last_clock_sig.raw) || !r.U8(edge_u8) || !r.U64(pr.last_deferred_assert_time) ||
        !r.Bool(has_origin) || !r.U32(origin_id) || !r.U32(nsc) || !r.NeedElements(nsc, 4u)) {
      return fail("truncated checkpoint extended process metadata");
    }
    if (!valid_opt_scope(pr.owner_scope) || !valid_opt_scope(pr.program_scope) ||
        !valid_opt_sig(pr.last_clock_sig) || !ckpt_detail::IsValidEdgeByte(edge_u8)) {
      return fail("invalid scope/signal/edge in checkpoint extended process metadata");
    }
    pr.last_clock_edge = static_cast<ir::IrEdge>(edge_u8);
    if (has_origin) {
      if (origin_id >= design.subprograms.size()) {
        return fail("invalid origin_subprogram_id in checkpoint extended process metadata");
      }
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
      if (!r.U32(nssc) || !r.NeedElements(nssc, 4u)) {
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

  // 2. Reactive & Re-NBA queues.
  auto read_nba_sig_vec = [&](std::vector<Kernel::Impl::NbaSignalWrite>& dst,
                              std::string_view label) -> Status {
    uint32_t cnt = 0;
    if (!r.U32(cnt) || !r.NeedElements(cnt, 30u)) {
      return fail(label);
    }
    dst.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
      Kernel::Impl::NbaSignalWrite nw;
      bool has_slice = false;
      int64_t lsb = 0;
      if (!r.U32(nw.sig.raw) || !r.Bool(has_slice) || !r.I64(lsb) || !r.U32(nw.slice_width) ||
          !r.Logic(nw.value) || !r.U32(nw.driver.raw)) {
        return fail(label);
      }
      if (!valid_sig(nw.sig) || !valid_opt_proc(nw.driver)) {
        return fail("invalid SignalId/ProcessId in checkpoint NBA signal queue");
      }
      if (has_slice) {
        nw.slice_lsb = lsb;
      }
      dst.push_back(std::move(nw));
    }
    return OkStatus();
  };
  auto read_nba_arr_vec = [&](std::vector<Kernel::Impl::NbaArrayWrite>& dst,
                              std::string_view label) -> Status {
    uint32_t cnt = 0;
    if (!r.U32(cnt) || !r.NeedElements(cnt, 30u)) {
      return fail(label);
    }
    dst.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
      Kernel::Impl::NbaArrayWrite na;
      bool has_slice = false;
      int64_t lsb = 0;
      if (!r.U32(na.arr.raw) || !r.U32(na.linear_idx) || !r.Bool(has_slice) || !r.I64(lsb) ||
          !r.U32(na.slice_width) || !r.Logic(na.value)) {
        return fail(label);
      }
      if (!valid_arr_elem(na.arr, na.linear_idx)) {
        return fail("invalid ArrayId/element index in checkpoint NBA array queue");
      }
      if (has_slice) {
        na.slice_lsb = lsb;
      }
      dst.push_back(std::move(na));
    }
    return OkStatus();
  };

  uint32_t nrq = 0;
  if (!r.U32(nrq) || !r.NeedElements(nrq, 4u)) {
    return fail("truncated reactive queue");
  }
  for (uint32_t i = 0; i < nrq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw)) {
      return fail("truncated reactive queue entry");
    }
    if (!valid_proc(pid)) {
      return fail("invalid ProcessId in checkpoint reactive queue");
    }
    staged.reactive_queue.push_back(pid);
  }
  uint32_t nriq = 0;
  if (!r.U32(nriq) || !r.NeedElements(nriq, 4u)) {
    return fail("truncated re_inactive queue");
  }
  for (uint32_t i = 0; i < nriq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw)) {
      return fail("truncated re_inactive entry");
    }
    if (!valid_proc(pid)) {
      return fail("invalid ProcessId in checkpoint re_inactive queue");
    }
    staged.re_inactive_queue.push_back(pid);
  }
  SVPP_RETURN_IF_ERROR(read_nba_sig_vec(staged.re_nba_signal_queue, "truncated re_nba signal"));
  SVPP_RETURN_IF_ERROR(read_nba_arr_vec(staged.re_nba_array_queue, "truncated re_nba array"));

  uint32_t nne = 0;
  if (!r.U32(nne) || !r.NeedElements(nne, 4u)) {
    return fail("truncated nba_event_triggers");
  }
  staged.nba_event_triggers.resize(nne);
  for (uint32_t i = 0; i < nne; ++i) {
    if (!r.U32(staged.nba_event_triggers[i])) {
      return fail("truncated nba_event_trigger");
    }
  }
  uint32_t nrene = 0;
  if (!r.U32(nrene) || !r.NeedElements(nrene, 4u)) {
    return fail("truncated re_nba_event_triggers");
  }
  staged.re_nba_event_triggers.resize(nrene);
  for (uint32_t i = 0; i < nrene; ++i) {
    if (!r.U32(staged.re_nba_event_triggers[i])) {
      return fail("truncated re_nba_event_trigger");
    }
  }

  // 3. Condition & wait_order waiters.
  uint32_t ncw = 0;
  if (!r.U32(ncw) || !r.NeedElements(ncw, 4u)) {
    return fail("truncated cond_waiters");
  }
  staged.cond_waiters.resize(ncw);
  for (uint32_t i = 0; i < ncw; ++i) {
    if (!r.U32(staged.cond_waiters[i].raw)) {
      return fail("truncated cond_waiter");
    }
    if (!valid_proc(staged.cond_waiters[i])) {
      return fail("invalid ProcessId in checkpoint cond_waiters");
    }
  }
  uint32_t nwo = 0;
  if (!r.U32(nwo) || !r.NeedElements(nwo, 24u)) {
    return fail("truncated wait_order_waiters");
  }
  staged.wait_order_waiters.resize(nwo);
  for (uint32_t i = 0; i < nwo; ++i) {
    auto& wo = staged.wait_order_waiters[i];
    uint32_t neh = 0;
    uint64_t next_idx = 0;
    uint32_t pass_id = 0;
    uint32_t fail_id = 0;
    if (!r.U32(wo.proc.raw) || !r.U32(neh) || !r.NeedElements(neh, 4u)) {
      return fail("truncated wait_order header");
    }
    if (!valid_proc(wo.proc)) {
      return fail("invalid ProcessId in checkpoint wait_order_waiters");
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

  // 4. Strobes & delayed event triggers / delayed NBAs.
  uint32_t nstrb = 0;
  if (!r.U32(nstrb) || !r.NeedElements(nstrb, 8u)) {
    return fail("truncated strobe_queue");
  }
  for (uint32_t i = 0; i < nstrb; ++i) {
    uint32_t ds_id = 0;
    uint32_t nloc = 0;
    if (!r.U32(ds_id) || !r.U32(nloc) || !r.NeedElements(nloc, 9u)) {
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
      staged.strobe_queue.push_back(std::move(se));
    }
  }
  uint32_t ntw_ev = 0;
  if (!r.U32(ntw_ev) || !r.NeedElements(ntw_ev, 28u)) {
    return fail("truncated time_wheel delayed events");
  }
  for (uint32_t i = 0; i < ntw_ev; ++i) {
    uint64_t ts = 0;
    uint32_t ndev = 0;
    if (!r.U64(ts) || !r.U32(ndev) || !r.NeedElements(ndev, 5u)) {
      return fail("truncated delayed event slot");
    }
    auto& slot = staged.time_wheel[ts];
    for (uint32_t k = 0; k < ndev; ++k) {
      uint32_t eh = 0;
      bool is_re = false;
      if (!r.U32(eh) || !r.Bool(is_re)) {
        return fail("truncated delayed event entry");
      }
      slot.delayed_event_triggers.emplace_back(eh, is_re);
    }
    SVPP_RETURN_IF_ERROR(read_nba_sig_vec(slot.delayed_nba_signals, "truncated delayed_nba_sig"));
    SVPP_RETURN_IF_ERROR(read_nba_arr_vec(slot.delayed_nba_arrays, "truncated delayed_nba_arr"));
    SVPP_RETURN_IF_ERROR(
        read_nba_sig_vec(slot.delayed_re_nba_signals, "truncated delayed_re_nba_sig"));
    SVPP_RETURN_IF_ERROR(
        read_nba_arr_vec(slot.delayed_re_nba_arrays, "truncated delayed_re_nba_arr"));
  }

  // 5. Counters, program exits, pinned objects.
  uint32_t npex = 0;
  if (!r.U64(staged.error_count) || !r.U64(staged.fatal_count) || !r.U64(staged.xprop_merges) ||
      !r.U64(staged.xprop_2state_losses) || !r.Bool(staged.pending_implicit_finish) ||
      !r.U32(npex) || !r.NeedElements(npex, 1u)) {
    return fail("truncated extended counters");
  }
  staged.program_scope_exited.resize(npex);
  for (uint32_t i = 0; i < npex; ++i) {
    bool ex = false;
    if (!r.Bool(ex)) {
      return fail("truncated program_scope_exited");
    }
    staged.program_scope_exited[i] = ex;
  }
  uint32_t npin = 0;
  if (!r.U32(npin) || !r.NeedElements(npin, 4u)) {
    return fail("truncated pinned_objects");
  }
  staged.pinned_objects.resize(npin);
  for (uint32_t i = 0; i < npin; ++i) {
    if (!r.U32(staged.pinned_objects[i].raw)) {
      return fail("truncated pinned object id");
    }
  }
  return OkStatus();
}

}  // namespace svpp::sim
