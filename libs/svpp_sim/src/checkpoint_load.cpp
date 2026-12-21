// =============================================================================
// svpp_sim/src/checkpoint_load.cpp — Deterministic Checkpoint Restore Codec
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements `Kernel::LoadCheckpoint` to restore a `svpp::sim::Kernel` from a
// verified checkpoint payload produced by `Kernel::SaveCheckpoint`:
//   1. Verifies file framing, FNV-1a checksum, and structural design fingerprint
//      before mutating any kernel state.
//   2. Registers external engines (CRV solver, functional coverage, UPF low-
//      power engine) if loading into a fresh, uninitialized kernel.
//   3. Decodes driven & forced signal planes, string pools, memory arrays,
//      multi-driver net slots, process `ExecFrame` stacks (via deterministic
//      `StmtPointerTable` IDs), active/inactive/NBA queues, dynamic waiters,
//      time wheel, and V2 HVL/extended/UPF/DPI/VPI sections.
//   4. Validates every deserialized vector count against unread payload bytes
//      via `BinReader::NeedElements` prior to allocation.
// =============================================================================

/// @file checkpoint_load.cpp
/// @brief `Kernel::LoadCheckpoint` implementation for deterministic simulation
///        restart across RTL, HVL, UPF, DPI, and VPI subsystems.

#include <fmt/format.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "checkpoint_internal.hpp"
#include "svpp/sim/checkpoint.hpp"

namespace svpp::sim {

Status Kernel::LoadCheckpoint(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(ckpt_detail::RawCheckpointFile f,
                        ckpt_detail::ReadAndVerifyCheckpointFile(path));

  const uint64_t expected_hash = ckpt_detail::ComputeDesignFingerprint(design_);
  if (f.meta.design_hash != expected_hash) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("checkpoint '{}' was saved for a different design (fingerprint mismatch)",
                    path.string())));
  }

  // Ensure external engines (CRV, coverage, UPF) are registered before restoring runtime state.
  if (!impl_->initialized) {
    if (solver_ != nullptr) {
      for (const ir::ConstraintClassIR& cc : design_.constraint_classes) {
        SVPP_RETURN_IF_ERROR(solver_->RegisterClass(cc));
      }
    }
    if (coverage_ != nullptr) {
      for (const ir::SimCovergroup& scg : design_.covergroups) {
        SVPP_RETURN_IF_ERROR(coverage_->RegisterCovergroup(scg.spec));
      }
    }
    if (lp_ != nullptr) {
      SVPP_RETURN_IF_ERROR(lp_->OnElaborate(design_, state_));
      (void)lp_->DrainPendingEvents();
      (void)lp_->DrainPendingPstTransitions();
    }
  }

  const ckpt_detail::StmtPointerTable stbl = ckpt_detail::StmtPointerTable::Build(design_);
  ckpt_detail::BinReader r{.buf = f.payload};

  uint64_t design_hash = 0;
  uint64_t sig_cnt = 0;
  uint64_t arr_cnt = 0;
  uint64_t forced_cnt = 0;
  uint64_t saved_now = 0;
  uint32_t saved_cur_delta = 0;
  uint64_t saved_delta_count = 0;
  uint64_t saved_prng = 0;
  if (!r.U64(design_hash) || !r.U64(saved_now) || !r.U32(saved_cur_delta) ||
      !r.U64(saved_delta_count) || !r.U64(saved_prng) || !r.U64(sig_cnt) || !r.U64(arr_cnt) ||
      !r.U64(forced_cnt)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint header fields"));
  }
  if (f.meta.version >= 2u) {
    uint64_t hobj = 0;
    uint64_t hcont = 0;
    uint64_t aprocs = 0;
    bool hu = false;
    bool hd = false;
    bool hv = false;
    if (!r.U64(hobj) || !r.U64(hcont) || !r.U64(aprocs) || !r.Bool(hu) || !r.Bool(hd) ||
        !r.Bool(hv)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated v2 checkpoint summary"));
    }
  }
  if (sig_cnt != design_.signals.size() || arr_cnt != design_.arrays.size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint signal/array count mismatch"));
  }

  bool init_flag = false;
  bool fin_flag = false;
  bool done_flag = false;
  bool settled_flag = false;
  bool stop_flag = false;
  uint32_t next_fg = 1;
  uint64_t next_ls = 1;
  uint64_t ap = 0;
  uint64_t af = 0;
  uint64_t av = 0;
  uint64_t ac = 0;
  if (!r.Bool(init_flag) || !r.Bool(fin_flag) || !r.Bool(done_flag) || !r.Bool(settled_flag) ||
      !r.Bool(stop_flag) || !r.U32(next_fg) || !r.U64(next_ls) || !r.U64(ap) || !r.U64(af) ||
      !r.U64(av) || !r.U64(ac)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint flags"));
  }

  // 1. Restore signals (driven + force planes).
  for (size_t i = 0; i < design_.signals.size(); ++i) {
    const SignalId sid(static_cast<uint32_t>(i));
    Logic4 driven;
    bool forced = false;
    if (!r.Logic(driven) || !r.Bool(forced)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint signal state"));
    }
    const auto rel_st = state_.Release(sid);
    (void)rel_st;
    SVPP_RETURN_IF_ERROR(state_.Deposit(sid, driven));
    if (forced) {
      Logic4 fval;
      if (!r.Logic(fval)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint force value"));
      }
      SVPP_RETURN_IF_ERROR(state_.Force(sid, fval));
    }
  }
  uint32_t nstr = 0;
  if (!r.U32(nstr) || nstr != design_.signals.size() || !r.NeedElements(nstr, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid checkpoint string signals"));
  }
  impl_->string_signals.resize(nstr);
  for (uint32_t i = 0; i < nstr; ++i) {
    if (!r.Str(impl_->string_signals[i])) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint string signal"));
    }
  }
  uint32_t nlpool = 0;
  if (!r.U32(nlpool) || !r.NeedElements(nlpool, 12u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint string pool"));
  }
  impl_->local_string_pool.clear();
  for (uint32_t i = 0; i < nlpool; ++i) {
    uint64_t lid = 0;
    std::string ls;
    if (!r.U64(lid) || !r.Str(ls)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint string pool entry"));
    }
    impl_->local_string_pool.emplace(lid, std::move(ls));
  }

  // 2. Restore memory arrays.
  for (size_t ai = 0; ai < design_.arrays.size(); ++ai) {
    uint32_t ne = 0;
    if (!r.U32(ne) || ne != design_.arrays[ai].total_elems || !r.NeedElements(ne, 9u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint array size mismatch"));
    }
    const ArrayId aid(static_cast<uint32_t>(ai));
    for (uint32_t e = 0; e < ne; ++e) {
      Logic4 v;
      if (!r.Logic(v)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint array element"));
      }
      SVPP_RETURN_IF_ERROR(state_.WriteArrayElem(aid, e, v));
    }
  }

  // 3. Restore multi-driver net slots.
  uint32_t nnets = 0;
  if (!r.U32(nnets) || nnets != design_.nets.size() || !r.NeedElements(nnets, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint net count mismatch"));
  }
  impl_->net_drivers.resize(nnets);
  for (uint32_t ni = 0; ni < nnets; ++ni) {
    uint32_t ndrv = 0;
    if (!r.U32(ndrv) || ndrv != design_.nets[ni].drivers.size() || !r.NeedElements(ndrv, 9u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint net driver count mismatch"));
    }
    impl_->net_drivers[ni].resize(ndrv);
    for (uint32_t di = 0; di < ndrv; ++di) {
      if (!r.Logic(impl_->net_drivers[ni][di])) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint net driver"));
      }
    }
  }

  // 4. Restore process runtimes & ExecFrame stacks.
  uint32_t nprocs = 0;
  if (!r.U32(nprocs) || nprocs < design_.processes.size() || !r.NeedElements(nprocs, 24u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid checkpoint process count"));
  }
  impl_->procs.clear();
  impl_->procs.resize(nprocs);
  for (uint32_t pi = 0; pi < nprocs; ++pi) {
    Impl::ProcRuntime& pr = impl_->procs[pi];
    uint32_t n_aw = 0;
    uint32_t n_loc = 0;
    uint32_t n_fr = 0;
    if (!r.Bool(pr.active) || !r.Bool(pr.finished) || !r.Bool(pr.suspended) || !r.Bool(pr.killed) ||
        !r.Bool(pr.waiting_event) || !r.Bool(pr.waiting_delay) || !r.Bool(pr.queued_active) ||
        !r.U32(pr.parent_proc.raw) || !r.U32(pr.fork_group_id) || !r.Bool(pr.waiting_fork) ||
        !r.U32(pr.waiting_fork_group) || !r.Bool(pr.wait_any_mode) || !r.U32(pr.current_this.raw) ||
        !r.U32(n_aw) || !r.NeedElements(n_aw, 4u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint process metadata"));
    }
    pr.await_waiters.resize(n_aw);
    for (uint32_t k = 0; k < n_aw; ++k) {
      if (!r.U32(pr.await_waiters[k].raw)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint await waiter"));
      }
    }
    if (!r.U32(n_loc) || !r.NeedElements(n_loc, 9u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint locals count"));
    }
    pr.locals.resize(n_loc);
    for (uint32_t k = 0; k < n_loc; ++k) {
      if (!r.Logic(pr.locals[k])) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint local slot"));
      }
    }
    if (!r.U32(n_fr) || !r.NeedElements(n_fr, 32u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint frame count"));
    }
    pr.frames.resize(n_fr);
    for (uint32_t fi = 0; fi < n_fr; ++fi) {
      Impl::ExecFrame& fr = pr.frames[fi];
      uint8_t kind_u8 = 0;
      uint32_t stmt_id = 0;
      uint64_t idx_u64 = 0;
      uint32_t lval_id = 0;
      uint32_t n_sl = 0;
      uint8_t edge_u8 = 0;
      if (!r.U8(kind_u8) || !r.U32(stmt_id) || !r.U64(idx_u64) || !r.I64(fr.remaining) ||
          !r.U32(fr.subprogram_id) || !r.U32(lval_id) || !r.U32(n_sl) ||
          !r.NeedElements(n_sl, 9u)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint ExecFrame"));
      }
      if (stmt_id >= stbl.id_to_stmt.size() || lval_id >= stbl.id_to_lvals.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid statement index in checkpoint ExecFrame"));
      }
      fr.kind = static_cast<Impl::ExecFrame::Kind>(kind_u8);
      fr.stmt = stbl.id_to_stmt[stmt_id];
      fr.index = static_cast<size_t>(idx_u64);
      fr.out_lvals = stbl.id_to_lvals[lval_id];
      fr.saved_locals.resize(n_sl);
      for (uint32_t k = 0; k < n_sl; ++k) {
        if (!r.Logic(fr.saved_locals[k])) {
          return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint saved_local"));
        }
      }
      if (!r.U32(fr.saved_this.raw) || !r.U32(fr.cycle_clk.raw) || !r.U8(edge_u8)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint frame tail"));
      }
      fr.cycle_edge = static_cast<ir::IrEdge>(edge_u8);
    }
  }

  // 5. Restore event queues & time wheel.
  impl_->active_queue.clear();
  impl_->inactive_queue.clear();
  impl_->nba_signal_queue.clear();
  impl_->nba_array_queue.clear();
  impl_->time_wheel.clear();

  uint32_t naq = 0;
  if (!r.U32(naq) || !r.NeedElements(naq, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated active queue"));
  }
  for (uint32_t i = 0; i < naq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated active queue entry"));
    }
    impl_->active_queue.push_back(pid);
  }
  uint32_t niq = 0;
  if (!r.U32(niq) || !r.NeedElements(niq, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated inactive queue"));
  }
  for (uint32_t i = 0; i < niq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated inactive queue entry"));
    }
    impl_->inactive_queue.push_back(pid);
  }
  uint32_t nnba_s = 0;
  if (!r.U32(nnba_s) || !r.NeedElements(nnba_s, 30u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated NBA signal queue"));
  }
  for (uint32_t i = 0; i < nnba_s; ++i) {
    Impl::NbaSignalWrite nw;
    bool has_slice = false;
    int64_t lsb = 0;
    if (!r.U32(nw.sig.raw) || !r.Bool(has_slice) || !r.I64(lsb) || !r.U32(nw.slice_width) ||
        !r.Logic(nw.value) || !r.U32(nw.driver.raw)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated NBA signal entry"));
    }
    if (has_slice) {
      nw.slice_lsb = lsb;
    }
    impl_->nba_signal_queue.push_back(std::move(nw));
  }
  uint32_t nnba_a = 0;
  if (!r.U32(nnba_a) || !r.NeedElements(nnba_a, 30u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated NBA array queue"));
  }
  for (uint32_t i = 0; i < nnba_a; ++i) {
    Impl::NbaArrayWrite na;
    bool has_slice = false;
    int64_t lsb = 0;
    if (!r.U32(na.arr.raw) || !r.U32(na.linear_idx) || !r.Bool(has_slice) || !r.I64(lsb) ||
        !r.U32(na.slice_width) || !r.Logic(na.value)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated NBA array entry"));
    }
    if (has_slice) {
      na.slice_lsb = lsb;
    }
    impl_->nba_array_queue.push_back(std::move(na));
  }
  uint32_t ndw = 0;
  if (!r.U32(ndw) || ndw != design_.signals.size() || !r.NeedElements(ndw, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint dynamic waiters mismatch"));
  }
  impl_->dynamic_waiters.assign(ndw, {});
  for (uint32_t i = 0; i < ndw; ++i) {
    uint32_t nw = 0;
    if (!r.U32(nw) || !r.NeedElements(nw, 5u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated dynamic waiter list"));
    }
    impl_->dynamic_waiters[i].resize(nw);
    for (uint32_t k = 0; k < nw; ++k) {
      uint8_t edge_u8 = 0;
      uint32_t iff_id = 0;
      if (!r.U32(impl_->dynamic_waiters[i][k].proc.raw) || !r.U8(edge_u8)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated dynamic waiter entry"));
      }
      if (f.meta.version >= 2u) {
        if (!r.U32(iff_id) || iff_id >= stbl.id_to_expr.size()) {
          return std::unexpected(Error::Make(ErrorCode::kIo, "invalid dynamic waiter iff expr"));
        }
        impl_->dynamic_waiters[i][k].iff_expr = stbl.id_to_expr[iff_id];
      }
      impl_->dynamic_waiters[i][k].edge = static_cast<ir::IrEdge>(edge_u8);
    }
  }
  uint32_t ntw = 0;
  if (!r.U32(ntw) || !r.NeedElements(ntw, 12u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated time wheel"));
  }
  for (uint32_t i = 0; i < ntw; ++i) {
    uint64_t ts = 0;
    uint32_t nwp = 0;
    if (!r.U64(ts) || !r.U32(nwp) || !r.NeedElements(nwp, 4u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated time wheel slot"));
    }
    Impl::TimeSlot slot;
    slot.wake_procs.resize(nwp);
    for (uint32_t k = 0; k < nwp; ++k) {
      if (!r.U32(slot.wake_procs[k].raw)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated time wheel wake proc"));
      }
    }
    impl_->time_wheel.emplace(ts, std::move(slot));
  }

  // 6. V2 sections: HVL heap, extended threads/queues, UPF, DPI, and VPI metadata.
  std::vector<uint8_t> upf_blob;
  std::vector<uint8_t> dpi_blob;
  std::vector<uint8_t> vpi_blob;
  if (f.meta.version >= 2u) {
    SVPP_RETURN_IF_ERROR(ckpt_detail::ReadHvlHeapSection(r, impl_->hvl_heap));
    SVPP_RETURN_IF_ERROR(impl_->ReadExtendedCheckpointSection(&r, &stbl));
    if (!r.Bytes(upf_blob) || !r.Bytes(dpi_blob) || !r.Bytes(vpi_blob)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated checkpoint UPF/DPI/VPI metadata section"));
    }
  }

  // Commit scalar kernel state cleanly.
  now_ = saved_now;
  impl_->current_delta = saved_cur_delta;
  impl_->delta_count = saved_delta_count;
  impl_->prng_state = saved_prng;
  impl_->initialized = init_flag;
  impl_->finalized = fin_flag;
  impl_->finished = done_flag;
  impl_->time_slot_settled = settled_flag;
  impl_->stop_requested = stop_flag;
  impl_->next_fork_group_id = next_fg;
  impl_->next_local_str_id = next_ls;
  impl_->assertions_passed = ap;
  impl_->assertions_failed = af;
  impl_->assertions_vacuous = av;
  impl_->assertions_covered = ac;
  impl_->preponed_state = state_;
  impl_->stdout_buf.clear();
  impl_->pending_stop.reset();
  impl_->skip_line_bp_once.reset();
  impl_->debugger.ResetTimeHitState();

  // Restore UPF, DPI, and VPI runtime state/metadata if present and attached.
  if (lp_ != nullptr) {
    impl_->lp_prev_state.clear();
    impl_->lp_prev_state.reserve(design_.signals.size());
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      impl_->lp_prev_state.push_back(
          state_.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    if (!upf_blob.empty()) {
      SVPP_RETURN_IF_ERROR(lp_->DeserializeState(upf_blob, state_));
    }
  }
  if (dpi_ != nullptr && !dpi_blob.empty()) {
    SVPP_RETURN_IF_ERROR(dpi_->RestoreMetadata(dpi_blob));
  }
  if (vpi_ckpt_hook_ != nullptr && !vpi_blob.empty()) {
    SVPP_RETURN_IF_ERROR(vpi_ckpt_hook_->RestoreMetadata(vpi_blob, now_));
  }

  // Open VCD stream if requested on restarted kernel.
  if (options_.vcd_path.has_value() && !impl_->vcd.IsOpen()) {
    SVPP_RETURN_IF_ERROR(impl_->vcd.Open(*options_.vcd_path, design_));
    std::vector<Logic4> init_vals;
    init_vals.reserve(design_.signals.size());
    for (size_t i = 0; i < design_.signals.size(); ++i) {
      init_vals.push_back(
          state_.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    impl_->vcd.WriteInitial(now_, init_vals);
  }
  return OkStatus();
}

}  // namespace svpp::sim
