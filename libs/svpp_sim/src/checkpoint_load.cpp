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
                        ckpt_detail::ReadAndVerifyCheckpointFile(path, options_.max_checkpoint_bytes));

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
  bool final_blocks_flag = false;
  Impl::SimTermState saved_term_state = Impl::SimTermState::kRunning;
  bool settled_flag = false;
  bool preponed_cap_flag = true;
  uint32_t next_fg = 1;
  uint64_t next_ls = 1;
  uint64_t ap = 0;
  uint64_t af = 0;
  uint64_t afu = 0;
  uint64_t av = 0;
  uint64_t ac = 0;
  if (f.meta.version >= 3u) {
    uint8_t term_u8 = 0;
    if (!r.Bool(init_flag) || !r.Bool(final_blocks_flag) || !r.U8(term_u8) ||
        !r.Bool(settled_flag) || !r.Bool(preponed_cap_flag) || !r.U32(next_fg) || !r.U64(next_ls) ||
        !r.U64(ap) || !r.U64(af)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated v3 checkpoint flags"));
    }
    if (f.meta.version >= 6u) {
      if (!r.U64(afu)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated v6 checkpoint flags"));
      }
    } else {
      afu = af;
    }
    if (!r.U64(av) || !r.U64(ac)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated v3 checkpoint flags"));
    }
    if (term_u8 > static_cast<uint8_t>(Impl::SimTermState::kEventExhausted)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid termination state in v3 checkpoint"));
    }
    saved_term_state = static_cast<Impl::SimTermState>(term_u8);
  } else {
    bool done_flag = false;
    bool stop_flag = false;
    if (!r.Bool(init_flag) || !r.Bool(final_blocks_flag) || !r.Bool(done_flag) ||
        !r.Bool(settled_flag) || !r.Bool(stop_flag) || !r.U32(next_fg) || !r.U64(next_ls) ||
        !r.U64(ap) || !r.U64(af) || !r.U64(av) || !r.U64(ac)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint flags"));
    }
    afu = af;
    if (stop_flag) {
      saved_term_state = Impl::SimTermState::kFinishedBySysTask;
    } else if (done_flag) {
      saved_term_state = Impl::SimTermState::kEventExhausted;
    } else {
      saved_term_state = Impl::SimTermState::kRunning;
    }
    preponed_cap_flag = true;
  }

  // Decode the entire checkpoint into staged temporaries and validate all IDs / variants before
  // mutating live kernel state (atomic commit on success, zero partial corruption on error).
  Impl::StagedCheckpoint staged;
  staged.state = state_;
  staged.hvl_heap.SetMemoryCapBytes(impl_->hvl_heap.MemoryCapBytes());

  auto valid_sig = [this](SignalId s) noexcept -> bool {
    return s.IsValid() && s.Index() < design_.signals.size();
  };
  auto valid_opt_sig = [this](SignalId s) noexcept -> bool {
    return !s.IsValid() || s.Index() < design_.signals.size();
  };
  auto valid_arr_elem = [this](ArrayId a, uint32_t lin) noexcept -> bool {
    return a.IsValid() && a.Index() < design_.arrays.size() &&
           lin < design_.arrays[a.Index()].total_elems;
  };

  // 1. Decode signals (driven + force planes).
  for (size_t i = 0; i < design_.signals.size(); ++i) {
    const SignalId sid(static_cast<uint32_t>(i));
    Logic4 driven;
    bool forced = false;
    if (!r.Logic(driven) || !r.Bool(forced)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint signal state"));
    }
    const auto rel_st = staged.state.Release(sid);
    (void)rel_st;
    SVPP_RETURN_IF_ERROR(staged.state.Deposit(sid, driven));
    if (forced) {
      Logic4 fval;
      if (!r.Logic(fval)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint force value"));
      }
      SVPP_RETURN_IF_ERROR(staged.state.Force(sid, fval));
    }
  }
  uint32_t nstr = 0;
  if (!r.U32(nstr) || nstr != design_.signals.size() || !r.NeedElements(nstr, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid checkpoint string signals"));
  }
  staged.string_signals.resize(nstr);
  for (uint32_t i = 0; i < nstr; ++i) {
    if (!r.Str(staged.string_signals[i])) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint string signal"));
    }
  }
  uint32_t nlpool = 0;
  if (!r.U32(nlpool) || !r.NeedElements(nlpool, 12u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint string pool"));
  }
  for (uint32_t i = 0; i < nlpool; ++i) {
    uint64_t lid = 0;
    std::string ls;
    if (!r.U64(lid) || !r.Str(ls)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint string pool entry"));
    }
    staged.local_string_pool.emplace(lid, std::move(ls));
  }

  // 2. Decode memory arrays.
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
      SVPP_RETURN_IF_ERROR(staged.state.WriteArrayElem(aid, e, v));
    }
  }

  // 3. Decode multi-driver net slots.
  uint32_t nnets = 0;
  if (!r.U32(nnets) || nnets != design_.nets.size() || !r.NeedElements(nnets, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint net count mismatch"));
  }
  staged.net_drivers.resize(nnets);
  for (uint32_t ni = 0; ni < nnets; ++ni) {
    uint32_t ndrv = 0;
    if (!r.U32(ndrv) || ndrv != design_.nets[ni].drivers.size() || !r.NeedElements(ndrv, 9u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint net driver count mismatch"));
    }
    staged.net_drivers[ni].resize(ndrv);
    for (uint32_t di = 0; di < ndrv; ++di) {
      if (!r.Logic(staged.net_drivers[ni][di])) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint net driver"));
      }
    }
  }

  // 4. Decode process runtimes & ExecFrame stacks with strict semantic validation.
  uint32_t nprocs = 0;
  if (!r.U32(nprocs) || nprocs < design_.processes.size() || !r.NeedElements(nprocs, 24u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid checkpoint process count"));
  }
  auto valid_proc = [nprocs](ProcessId p) noexcept -> bool {
    return p.IsValid() && p.Index() < nprocs;
  };
  auto valid_opt_proc = [nprocs](ProcessId p) noexcept -> bool {
    return !p.IsValid() || p.Index() < nprocs;
  };

  staged.procs.resize(nprocs);
  for (uint32_t pi = 0; pi < nprocs; ++pi) {
    Impl::ProcRuntime& pr = staged.procs[pi];
    if (pi < design_.processes.size()) {
      pr.owner_scope = design_.processes[pi].scope;
    }
    uint32_t n_aw = 0;
    uint32_t n_loc = 0;
    uint32_t n_fr = 0;
    if (f.meta.version >= 3u) {
      uint8_t lc_u8 = 0;
      uint8_t wk_u8 = 0;
      if (!r.U8(lc_u8) || !r.U8(wk_u8) || !r.Bool(pr.suspended) || !r.Bool(pr.queued_active) ||
          !r.U32(pr.parent_proc.raw) || !r.U32(pr.fork_group_id) || !r.U32(pr.waiting_fork_group) ||
          !r.Bool(pr.wait_any_mode) || !r.U32(pr.current_this.raw) || !r.U32(n_aw) ||
          !r.NeedElements(n_aw, 4u)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "truncated v3 checkpoint process metadata"));
      }
      if (lc_u8 > static_cast<uint8_t>(Impl::ProcLifecycle::kKilled) ||
          wk_u8 > static_cast<uint8_t>(Impl::ProcWaitKind::kWaitOrder)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid process lifecycle/wait kind in v3 checkpoint"));
      }
      pr.lifecycle = static_cast<Impl::ProcLifecycle>(lc_u8);
      pr.wait_kind = static_cast<Impl::ProcWaitKind>(wk_u8);
      if (!pr.CheckInvariant()) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, "inconsistent process lifecycle/wait kind in v3 checkpoint"));
      }
      if (pr.lifecycle == Impl::ProcLifecycle::kRunning ||
          pr.wait_kind == Impl::ProcWaitKind::kExpect) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, "non-restorable process lifecycle/wait kind in v3 checkpoint"));
      }
    } else {
      bool legacy_active = false;
      bool legacy_finished = false;
      bool legacy_killed = false;
      bool legacy_waiting_event = false;
      bool legacy_waiting_delay = false;
      bool legacy_waiting_fork = false;
      if (!r.Bool(legacy_active) || !r.Bool(legacy_finished) || !r.Bool(pr.suspended) ||
          !r.Bool(legacy_killed) || !r.Bool(legacy_waiting_event) ||
          !r.Bool(legacy_waiting_delay) || !r.Bool(pr.queued_active) ||
          !r.U32(pr.parent_proc.raw) || !r.U32(pr.fork_group_id) || !r.Bool(legacy_waiting_fork) ||
          !r.U32(pr.waiting_fork_group) || !r.Bool(pr.wait_any_mode) ||
          !r.U32(pr.current_this.raw) || !r.U32(n_aw) || !r.NeedElements(n_aw, 4u)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "truncated checkpoint process metadata"));
      }
      (void)legacy_active;
      if (legacy_killed) {
        pr.lifecycle = Impl::ProcLifecycle::kKilled;
        pr.wait_kind = Impl::ProcWaitKind::kNone;
      } else if (legacy_finished) {
        pr.lifecycle = Impl::ProcLifecycle::kFinished;
        pr.wait_kind = Impl::ProcWaitKind::kNone;
      } else if (legacy_waiting_fork) {
        pr.lifecycle = Impl::ProcLifecycle::kBlocked;
        pr.wait_kind = Impl::ProcWaitKind::kFork;
      } else if (legacy_waiting_delay) {
        pr.lifecycle = Impl::ProcLifecycle::kBlocked;
        pr.wait_kind = Impl::ProcWaitKind::kDelay;
      } else if (legacy_waiting_event) {
        pr.lifecycle = Impl::ProcLifecycle::kBlocked;
        pr.wait_kind = Impl::ProcWaitKind::kEvent;
      } else {
        pr.lifecycle = Impl::ProcLifecycle::kReady;
        pr.wait_kind = Impl::ProcWaitKind::kNone;
      }
    }
    if (!valid_opt_proc(pr.parent_proc)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid parent_proc ProcessId in checkpoint"));
    }
    pr.await_waiters.resize(n_aw);
    for (uint32_t k = 0; k < n_aw; ++k) {
      if (!r.U32(pr.await_waiters[k].raw)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint await waiter"));
      }
      if (!valid_proc(pr.await_waiters[k])) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid ProcessId in checkpoint await_waiters"));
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
      if (kind_u8 > static_cast<uint8_t>(Impl::ExecFrame::Kind::kBlockingIntraDelay)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid or non-restorable ExecFrame kind in checkpoint"));
      }
      if (stmt_id >= stbl.id_to_stmt.size() || lval_id >= stbl.id_to_lvals.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid statement index in checkpoint ExecFrame"));
      }
      fr.kind = static_cast<Impl::ExecFrame::Kind>(kind_u8);
      fr.stmt = stbl.id_to_stmt[stmt_id];
      fr.index = static_cast<size_t>(idx_u64);
      const auto* decoded_lvals = stbl.id_to_lvals[lval_id];

      // Validate that `fr.stmt` and `fr.subprogram_id` satisfy the exact variant required by kind.
      bool frame_ok = true;
      switch (fr.kind) {
        case Impl::ExecFrame::Kind::kBlock:
          frame_ok = fr.stmt != nullptr && std::holds_alternative<ir::BlockIrStmt>(fr.stmt->node);
          break;
        case Impl::ExecFrame::Kind::kFor:
          frame_ok = fr.stmt != nullptr && std::holds_alternative<ir::ForIrStmt>(fr.stmt->node);
          break;
        case Impl::ExecFrame::Kind::kWhile:
          frame_ok = fr.stmt != nullptr && std::holds_alternative<ir::WhileIrStmt>(fr.stmt->node);
          break;
        case Impl::ExecFrame::Kind::kRepeat:
          frame_ok = fr.stmt != nullptr && std::holds_alternative<ir::RepeatIrStmt>(fr.stmt->node);
          break;
        case Impl::ExecFrame::Kind::kForever:
          frame_ok = fr.stmt != nullptr && std::holds_alternative<ir::ForeverIrStmt>(fr.stmt->node);
          break;
        case Impl::ExecFrame::Kind::kTaskCall:
          frame_ok = fr.subprogram_id < design_.subprograms.size();
          break;
        case Impl::ExecFrame::Kind::kStmt:
        case Impl::ExecFrame::Kind::kAlwaysLoop:
        case Impl::ExecFrame::Kind::kCycleDelay:
          break;
        case Impl::ExecFrame::Kind::kDpiTaskResume:
          frame_ok = false;
          break;
        case Impl::ExecFrame::Kind::kBlockingIntraDelay:
          frame_ok = f.meta.version >= 7u && fr.stmt != nullptr &&
                     std::holds_alternative<ir::AssignIrStmt>(fr.stmt->node);
          break;
      }
      if (!frame_ok) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, "mismatched ExecFrame variant or subprogram_id in checkpoint"));
      }

      std::vector<Logic4> sl_tmp(n_sl);
      for (uint32_t k = 0; k < n_sl; ++k) {
        if (!r.Logic(sl_tmp[k])) {
          return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint saved_local"));
        }
      }
      ObjectId saved_this_tmp = ObjectId::Invalid();
      if (!r.U32(saved_this_tmp.raw) || !r.U32(fr.cycle_clk.raw) || !r.U8(edge_u8)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint frame tail"));
      }
      if (!valid_opt_sig(fr.cycle_clk) || !ckpt_detail::IsValidEdgeByte(edge_u8)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid cycle_clk or cycle_edge in checkpoint ExecFrame"));
      }
      if (fr.kind == Impl::ExecFrame::Kind::kTaskCall || decoded_lvals != nullptr ||
          !sl_tmp.empty() || saved_this_tmp.IsValid()) {
        Impl::TaskCallPayload& tp = fr.EnsurePayload();
        tp.out_lvals = decoded_lvals;
        tp.saved_locals = std::move(sl_tmp);
        tp.saved_this = saved_this_tmp;
      }
      fr.cycle_edge = static_cast<ir::IrEdge>(edge_u8);
    }
    pr.RecomputeActiveTaskFrameIdx();
  }
  for (size_t pi = 0; pi < staged.procs.size(); ++pi) {
    if (!staged.procs[pi].IsTerminal()) {
      const ProcessId par = staged.procs[pi].parent_proc;
      if (par.IsValid() && par.Index() < staged.procs.size()) {
        staged.procs[par.Index()].AddChildProc(ProcessId(static_cast<uint32_t>(pi)));
      }
    }
  }

  // 5. Decode event queues & time wheel.
  uint32_t naq = 0;
  if (!r.U32(naq) || !r.NeedElements(naq, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated active queue"));
  }
  for (uint32_t i = 0; i < naq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated active queue entry"));
    }
    if (!valid_proc(pid)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid ProcessId in checkpoint active queue"));
    }
    staged.active_queue.push_back(pid);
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
    if (!valid_proc(pid)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid ProcessId in checkpoint inactive queue"));
    }
    staged.inactive_queue.push_back(pid);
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
    if (!valid_sig(nw.sig) || !valid_opt_proc(nw.driver)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid SignalId/ProcessId in checkpoint NBA queue"));
    }
    if (has_slice) {
      nw.slice_lsb = lsb;
    }
    staged.nba_signal_queue.push_back(std::move(nw));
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
    if (!valid_arr_elem(na.arr, na.linear_idx)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid ArrayId/element index in checkpoint NBA queue"));
    }
    if (has_slice) {
      na.slice_lsb = lsb;
    }
    staged.nba_array_queue.push_back(std::move(na));
  }
  uint32_t ndw = 0;
  if (!r.U32(ndw) || ndw != design_.signals.size() || !r.NeedElements(ndw, 4u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint dynamic waiters mismatch"));
  }
  staged.dynamic_waiters.assign(ndw, {});
  for (uint32_t i = 0; i < ndw; ++i) {
    uint32_t nw = 0;
    if (!r.U32(nw) || !r.NeedElements(nw, 5u)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated dynamic waiter list"));
    }
    staged.dynamic_waiters[i].resize(nw);
    for (uint32_t k = 0; k < nw; ++k) {
      uint8_t edge_u8 = 0;
      uint32_t iff_id = 0;
      if (!r.U32(staged.dynamic_waiters[i][k].proc.raw) || !r.U8(edge_u8)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated dynamic waiter entry"));
      }
      if (!valid_proc(staged.dynamic_waiters[i][k].proc) ||
          !ckpt_detail::IsValidEdgeByte(edge_u8)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid ProcessId or edge in checkpoint dynamic_waiters"));
      }
      if (f.meta.version >= 2u) {
        if (!r.U32(iff_id) || iff_id >= stbl.id_to_expr.size()) {
          return std::unexpected(Error::Make(ErrorCode::kIo, "invalid dynamic waiter iff expr"));
        }
        staged.dynamic_waiters[i][k].iff_expr = stbl.id_to_expr[iff_id];
      }
      staged.dynamic_waiters[i][k].edge = static_cast<ir::IrEdge>(edge_u8);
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
      if (!valid_proc(slot.wake_procs[k])) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid ProcessId in checkpoint time_wheel"));
      }
    }
    staged.time_wheel.emplace(ts, std::move(slot));
  }

  // 6. V2/V3 sections: HVL heap, extended threads/queues, Preponed state, UPF, DPI, and VPI.
  std::vector<uint8_t> upf_blob;
  std::vector<uint8_t> dpi_blob;
  std::vector<uint8_t> vpi_blob;
  staged.preponed_captured = preponed_cap_flag;
  if (f.meta.version >= 2u) {
    SVPP_RETURN_IF_ERROR(ckpt_detail::ReadHvlHeapSection(r, staged.hvl_heap, nprocs,
                                                         design_.classes.size(), f.meta.version));
    SVPP_RETURN_IF_ERROR(
        Impl::ReadExtendedCheckpointSectionStaged(&r, &stbl, design_, staged, f.meta.version));
    if (f.meta.version >= 8u) {
      SVPP_RETURN_IF_ERROR(Impl::ReadExprEventWaitersSectionStaged(&r, &stbl, design_, staged));
    }
    if (f.meta.version >= 9u) {
      SVPP_RETURN_IF_ERROR(Impl::ReadClockingDrivesSectionStaged(&r, design_, staged));
    }
    if (f.meta.version >= 10u) {
      SVPP_RETURN_IF_ERROR(Impl::ReadDynamicArrayWaitersSectionStaged(&r, design_, staged));
    } else {
      staged.dynamic_array_waiters.assign(design_.arrays.size(), {});
    }
    if (f.meta.version >= 3u && preponed_cap_flag) {
      staged.preponed_state = state_;
      SVPP_RETURN_IF_ERROR(ckpt_detail::ReadStateBufferSection(r, design_, staged.preponed_state));
    }
    if (!r.Bytes(upf_blob) || !r.Bytes(dpi_blob) || !r.Bytes(vpi_blob)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated checkpoint UPF/DPI/VPI metadata section"));
    }
  }
  if (f.meta.version < 3u) {
    Impl::ReconstructLegacyWaitKinds(staged);
    staged.preponed_state = staged.state;
  }

  // Validate DPI metadata before committing kernel state (refuses untrusted library paths cleanly).
  if (dpi_ != nullptr && !dpi_blob.empty()) {
    SVPP_RETURN_IF_ERROR(dpi_->RestoreMetadata(dpi_blob));
  }

  // Atomic commit: tear down live fibers and replace kernel state cleanly.
  impl_->AbortAllDpiFibers();

  state_ = std::move(staged.state);
  impl_->string_signals = std::move(staged.string_signals);
  impl_->local_string_pool = std::move(staged.local_string_pool);
  impl_->net_drivers = std::move(staged.net_drivers);
  impl_->procs = std::move(staged.procs);
  impl_->active_queue = std::move(staged.active_queue);
  impl_->inactive_queue = std::move(staged.inactive_queue);
  impl_->nba_signal_queue = std::move(staged.nba_signal_queue);
  impl_->narrow_nba_queue.clear();
  impl_->nba_array_queue = std::move(staged.nba_array_queue);
  impl_->dynamic_waiters = std::move(staged.dynamic_waiters);
  impl_->dynamic_array_waiters_ = (staged.dynamic_array_waiters.size() == design_.arrays.size())
                                      ? std::move(staged.dynamic_array_waiters)
                                      : std::vector<std::vector<Impl::DynamicArrayWaiter>>(
                                            design_.arrays.size());
  impl_->time_wheel = std::move(staged.time_wheel);

  if (f.meta.version >= 2u) {
    impl_->hvl_heap = std::move(staged.hvl_heap);
    impl_->reactive_queue = std::move(staged.reactive_queue);
    impl_->re_inactive_queue = std::move(staged.re_inactive_queue);
    impl_->re_nba_signal_queue = std::move(staged.re_nba_signal_queue);
    impl_->re_nba_array_queue = std::move(staged.re_nba_array_queue);
    impl_->nba_event_triggers = std::move(staged.nba_event_triggers);
    impl_->re_nba_event_triggers = std::move(staged.re_nba_event_triggers);
    impl_->cond_waiters = std::move(staged.cond_waiters);
    impl_->wait_order_waiters = std::move(staged.wait_order_waiters);
    impl_->strobe_queue = std::move(staged.strobe_queue);
    impl_->error_count = staged.error_count;
    impl_->fatal_count = staged.fatal_count;
    impl_->xprop_merges = staged.xprop_merges;
    impl_->xprop_2state_losses = staged.xprop_2state_losses;
    impl_->pending_implicit_finish = staged.pending_implicit_finish;
    impl_->program_scope_exited = std::move(staged.program_scope_exited);
    impl_->pinned_objects = std::move(staged.pinned_objects);
  } else {
    impl_->reactive_queue.clear();
    impl_->re_inactive_queue.clear();
    impl_->re_nba_signal_queue.clear();
    impl_->re_nba_array_queue.clear();
    impl_->nba_event_triggers.clear();
    impl_->re_nba_event_triggers.clear();
    impl_->cond_waiters.clear();
    impl_->wait_order_waiters.clear();
    impl_->strobe_queue.clear();
  }

  // Clear stale pre-restore external callbacks, dynamic forces/assigns, deferred asserts,
  // file strobes, monitors, SVA runtime attempts/history, and clocking state.
  impl_->start_of_sim_time_callbacks.clear();
  impl_->next_start_of_sim_time_callbacks.clear();
  impl_->nba_synch_callbacks.clear();
  impl_->rw_synch_callbacks.clear();
  impl_->ro_synch_callbacks.clear();
  impl_->end_of_sim_time_callbacks.clear();
  impl_->next_sim_time_callbacks.clear();
  impl_->proc_assigns.clear();
  for (auto& fan : impl_->proc_assign_fanout) {
    fan.clear();
  }
  impl_->active_dynamic_forces.clear();
  for (auto& fan : impl_->force_fanout) {
    fan.clear();
  }
  impl_->observed_deferred_asserts.clear();
  impl_->final_deferred_asserts.clear();
  impl_->file_strobe_queue.clear();
  impl_->active_monitor = Impl::ActiveMonitor{};
  impl_->ClearPendingSvaTicks();
  impl_->fired_sva_clocks.clear();
  impl_->pending_sva_match_calls.clear();
  impl_->ClearPendingSampleClockTicks();
  impl_->clock_sva_history.clear();
  for (auto& site : impl_->gated_past_sites) {
    site.values.clear();
  }
  for (auto& mon : impl_->sva_monitors) {
    mon.prop_attempts.clear();
    mon.multiclk_attempts.clear();
    mon.event_attempts.clear();
    mon.event_waiters.clear();
    mon.last_event_match_time.reset();
  }
  impl_->ResetClockingRuntimeOnRestore();
  if (f.meta.version >= 9u) {
    impl_->ApplyRestoredClockingDrives(staged);
  }

  // Commit scalar kernel state cleanly (overwriting any pre-load $stop or termination flags).
  now_ = saved_now;
  impl_->current_delta = saved_cur_delta;
  impl_->delta_count = saved_delta_count;
  impl_->prng_state = saved_prng;
  impl_->initialized = init_flag;
  impl_->final_blocks_ran = final_blocks_flag;
  impl_->running_final_blocks = false;
  impl_->final_stop_requested = false;
  impl_->term_state = saved_term_state;
  impl_->current_region = Impl::SimRegion::kPreponed;
  impl_->time_slot_settled = settled_flag;
  impl_->preponed_captured = staged.preponed_captured;
  impl_->pre_timestep_ran_at_now = false;
  impl_->next_fork_group_id = next_fg;
  impl_->next_local_str_id = next_ls;
  impl_->assertions_passed = ap;
  impl_->assertions_failed = af;
  impl_->assertions_failed_unhandled = afu;
  impl_->assertions_vacuous = av;
  impl_->assertions_covered = ac;
  if (staged.preponed_captured) {
    impl_->preponed_state = std::move(staged.preponed_state);
  } else {
    impl_->preponed_state = StateBuffer{};
  }
  if (impl_->needs_sampled_history_ && impl_->sva_initial_snapshot == nullptr) {
    impl_->sva_initial_snapshot = impl_->CaptureSvaSampledSnapshot(design_, state_);
  }
  for (auto& ew : staged.expr_event_waiters) {
    if (ew && ew->proc.IsValid() && ew->proc.Index() < impl_->procs.size()) {
      ew->wait_gen = impl_->procs[ew->proc.Index()].wait_gen;
      impl_->ReindexExprEventWaiter(design_, state_, std::move(ew), now_);
    }
  }
  impl_->SyncRuntimeIndicesAfterRestore(design_, state_);
  impl_->RecordClockingHistory(now_, state_);
  impl_->stdout_buf.clear();
  impl_->runtime_error.reset();
  impl_->pending_stop.reset();
  impl_->skip_line_bp_once.reset();
  impl_->debugger.ResetTimeHitState();

  // Restore UPF and VPI runtime state/metadata if present and attached.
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
  if (vpi_ckpt_hook_ != nullptr) {
    SVPP_RETURN_IF_ERROR(vpi_ckpt_hook_->RestoreMetadata(vpi_blob, now_));
  }

  // Open VCD stream if requested on restarted kernel.
  if (options_.vcd_path.has_value() && !impl_->vcd.IsOpen()) {
    SVPP_RETURN_IF_ERROR(impl_->vcd.Open(*options_.vcd_path, design_, {},
                                         options_.wave_max_array_elems));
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
