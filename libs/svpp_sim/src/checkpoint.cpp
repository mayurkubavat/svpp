// =============================================================================
// svpp_sim/src/checkpoint.cpp — Checkpoint Framing, Inspection & Save Codec
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements framed deterministic checkpoint capture (`Kernel::SaveCheckpoint`),
// integrity-checked file loading (`ReadAndVerifyCheckpointFile`), and metadata
// inspection (`InspectCheckpoint`).
//
// Binary file layout:
//   [0..15]                  16-byte magic (`"SVPP_CKPT_V1\0\0\0\0"`)
//   [16..19]                 uint32_t format version (1..8)
//   [20..23]                 uint32_t JSON metadata header length (<= 1 MiB)
//   [24..24+json_len-1]      UTF-8 JSON metadata summary
//   [+0..+7]                 uint64_t binary payload length (<= 4 GiB)
//   [+8..+8+payload_len-1]   Deterministic binary kernel + HVL + UPF/DPI/VPI state
//   [end-8..end-1]           uint64_t FNV-1a 64-bit checksum over all preceding bytes
//
// Security / robustness invariants:
// - File size is validated against `kMaxCkptFileBytes` BEFORE allocating the
//   read buffer so oversized or malformed files cannot trigger OOM.
// - Checksum verification uses Layer-0 `svpp::base::Fnv1a64` before decoding
//   any header or payload structures.
// - Design compatibility is enforced via a deterministic structural fingerprint
//   covering signals, arrays, nets, processes, subprograms, and classes.
// =============================================================================

/// @file checkpoint.cpp
/// @brief Checkpoint file framing, FNV-1a verification, metadata inspection,
///        and `Kernel::SaveCheckpoint` serialization.

#include "svpp/sim/checkpoint.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "checkpoint_internal.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::sim {

namespace {

constexpr std::array<uint8_t, 16> kCkptMagic = {
    'S', 'V', 'P', 'P', '_', 'C', 'K', 'P', 'T', '_', 'V', '1', 0, 0, 0, 0,
};
constexpr uint32_t kCkptVersion = 10u;
constexpr uint64_t kMaxCkptHeaderJsonBytes = 1024ULL * 1024ULL;
constexpr uint64_t kCkptFramingOverheadBytes = 16ULL + 4ULL + 4ULL + 8ULL + 8ULL;

uint64_t HashU64(uint64_t h, uint64_t v) noexcept {
  std::array<uint8_t, 8> buf{};
  for (size_t i = 0; i < 8u; ++i) {
    buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
  }
  return base::Fnv1a64(std::span<const uint8_t>(buf), h);
}

}  // namespace

namespace ckpt_detail {

uint64_t ComputeDesignFingerprint(const ir::SimDesign& design) noexcept {
  uint64_t h = base::kFnv1a64OffsetBasis;
  h = HashU64(h, design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    h = base::Fnv1a64(std::string_view(s.full_path), h);
    h = HashU64(h, s.width);
    h = HashU64(h, static_cast<uint64_t>(s.net_kind));
  }
  h = HashU64(h, design.arrays.size());
  for (const ir::SimArray& a : design.arrays) {
    h = base::Fnv1a64(std::string_view(a.full_path), h);
    h = HashU64(h, a.elem_width);
    h = HashU64(h, a.total_elems);
  }
  h = HashU64(h, design.nets.size());
  h = HashU64(h, design.processes.size());
  for (const ir::SimProcess& p : design.processes) {
    h = HashU64(h, static_cast<uint64_t>(p.kind));
  }
  h = HashU64(h, design.subprograms.size());
  h = HashU64(h, design.classes.size());
  return h;
}

Result<RawCheckpointFile> ReadAndVerifyCheckpointFile(const std::filesystem::path& path,
                                                      uint64_t max_payload_bytes) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open checkpoint '{}'", path.string())));
  }
  const std::streamoff fsize = in.tellg();
  if (std::cmp_less(fsize, kCkptFramingOverheadBytes)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("checkpoint '{}' is truncated", path.string())));
  }
  // Enforce the file size cap before allocating the read buffer so oversized or crafted
  // files cannot cause an unbounded heap allocation.
  if (max_payload_bytes > 0u) {
    const uint64_t overhead = kCkptFramingOverheadBytes + kMaxCkptHeaderJsonBytes;
    const uint64_t max_file_bytes =
        (max_payload_bytes > UINT64_MAX - overhead) ? UINT64_MAX : (overhead + max_payload_bytes);
    if (std::cmp_greater(fsize, max_file_bytes)) {
      return std::unexpected(Error::Make(
          ErrorCode::kResourceLimit,
          fmt::format("checkpoint '{}' exceeds maximum allowed size ({} bytes)", path.string(),
                      max_file_bytes)));
    }
  }

  std::vector<uint8_t> raw(static_cast<size_t>(fsize));
  in.seekg(0, std::ios::beg);
  in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
  if (!in.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed reading checkpoint '{}'", path.string())));
  }

  if (std::memcmp(raw.data(), kCkptMagic.data(), kCkptMagic.size()) != 0) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("invalid checkpoint magic in '{}'", path.string())));
  }

  const size_t body_len = raw.size() - 8u;
  BinReader trailer{.buf = std::span<const uint8_t>(raw).subspan(body_len, 8u)};
  uint64_t stored_hash = 0;
  if (!trailer.U64(stored_hash)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint checksum"));
  }
  const uint64_t calc_hash = base::Fnv1a64(std::span<const uint8_t>(raw).subspan(0, body_len));
  if (stored_hash != calc_hash) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("checkpoint '{}' failed integrity checksum", path.string())));
  }

  BinReader hdr{.buf = std::span<const uint8_t>(raw).subspan(16u, body_len - 16u)};
  uint32_t ver = 0;
  uint32_t json_len = 0;
  if (!hdr.U32(ver) || ver < 1u || ver > kCkptVersion || !hdr.U32(json_len) ||
      static_cast<uint64_t>(json_len) > kMaxCkptHeaderJsonBytes || !hdr.Need(json_len)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid or unsupported checkpoint header"));
  }
  std::string json_hdr(reinterpret_cast<const char*>(hdr.buf.data() + hdr.pos), json_len);
  hdr.pos += json_len;

  uint64_t payload_len = 0;
  if (!hdr.U64(payload_len) || payload_len > static_cast<uint64_t>(hdr.buf.size() - hdr.pos)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid checkpoint payload length"));
  }
  if (max_payload_bytes > 0u && payload_len > max_payload_bytes) {
    return std::unexpected(Error::Make(
        ErrorCode::kResourceLimit,
        fmt::format("checkpoint '{}' payload ({} bytes) exceeds max_checkpoint_bytes ({} bytes)",
                    path.string(), payload_len, max_payload_bytes)));
  }
  const auto payload_len_sz = static_cast<size_t>(payload_len);
  std::vector<uint8_t> payload(
      hdr.buf.begin() + static_cast<std::ptrdiff_t>(hdr.pos),
      hdr.buf.begin() + static_cast<std::ptrdiff_t>(hdr.pos + payload_len_sz));

  // Peek summary fields from payload prefix for CheckpointMetadata.
  BinReader ppeek{.buf = payload};
  CheckpointMetadata meta;
  meta.version = ver;
  meta.raw_json = std::move(json_hdr);
  if (!ppeek.U64(meta.design_hash) || !ppeek.U64(meta.time) || !ppeek.U32(meta.current_delta) ||
      !ppeek.U64(meta.delta_count) || !ppeek.U64(meta.prng_state) ||
      !ppeek.U64(meta.signal_count) || !ppeek.U64(meta.array_count) ||
      !ppeek.U64(meta.forced_count)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint metadata section"));
  }
  if (ver >= 2u) {
    if (!ppeek.U64(meta.hvl_object_count) || !ppeek.U64(meta.hvl_container_count) ||
        !ppeek.U64(meta.active_proc_count) || !ppeek.Bool(meta.has_upf_state) ||
        !ppeek.Bool(meta.has_dpi_meta) || !ppeek.Bool(meta.has_vpi_meta)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated v2 checkpoint metadata summary"));
    }
  }
  return RawCheckpointFile{.meta = std::move(meta), .payload = std::move(payload)};
}

void WriteStateBufferSection(BinWriter& w, const ir::SimDesign& design, const StateBuffer& state) {
  for (size_t i = 0; i < design.signals.size(); ++i) {
    const SignalId sid(static_cast<uint32_t>(i));
    const Logic4 driven = state.ReadDriven(sid).value_or(
        Logic4::AllX(design.signals[i].width, design.signals[i].is_signed));
    w.Logic(driven);
    const bool forced = state.IsForced(sid);
    w.Bool(forced);
    if (forced) {
      const Logic4 eff = state.ReadEffective(sid).value_or(driven);
      w.Logic(eff);
    }
  }
  for (size_t ai = 0; ai < design.arrays.size(); ++ai) {
    const ir::SimArray& arr = design.arrays[ai];
    const ArrayId aid(static_cast<uint32_t>(ai));
    w.U32(arr.total_elems);
    for (uint32_t e = 0; e < arr.total_elems; ++e) {
      const Logic4 v = state.ReadArrayElem(aid, e).value_or(arr.elem_init);
      w.Logic(v);
    }
  }
}

}  // namespace ckpt_detail

Result<CheckpointMetadata> InspectCheckpoint(const std::filesystem::path& path,
                                             uint64_t max_payload_bytes) {
  SVPP_ASSIGN_OR_RETURN(ckpt_detail::RawCheckpointFile f,
                        ckpt_detail::ReadAndVerifyCheckpointFile(path, max_payload_bytes));
  return f.meta;
}

Status Kernel::SaveCheckpoint(const std::filesystem::path& path) const {
  // Reject non-checkpointable live states upfront instead of writing an unloadable or wedged file.
  for (const Impl::ProcRuntime& pr : impl_->procs) {
    if (pr.IsTerminal()) {
      continue;
    }
    for (const Impl::ExecFrame& fr : pr.frames) {
      if (fr.kind == Impl::ExecFrame::Kind::kDpiTaskResume) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo,
            "cannot save checkpoint while an import \"DPI-C\" context task fiber is active"));
      }
    }
    if (pr.IsBlockedOn(Impl::ProcWaitKind::kExpect)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          "cannot save checkpoint while a process is blocked in an SVA expect statement"));
    }
  }
  for (const auto& mon : impl_->sva_monitors) {
    for (ProcessId wpid : mon.event_waiters) {
      if (wpid.IsValid() && wpid.Index() < impl_->procs.size() &&
          impl_->procs[wpid.Index()].IsBlockedOn(Impl::ProcWaitKind::kEvent)) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo,
            "cannot save checkpoint while a process is waiting on an SVA sequence event"));
      }
    }
  }

  // Materialize any coalesced pure-FF clock edges and unboxed narrow NBAs into `procs` /
  // `active_queue` / `nba_signal_queue` before serializing runtime queues.
  impl_->MaterializePendingFfBatches();
  impl_->MaterializeNarrowNbaQueue();

  const uint64_t design_hash = ckpt_detail::ComputeDesignFingerprint(design_);
  const ckpt_detail::StmtPointerTable stbl = ckpt_detail::StmtPointerTable::Build(design_);
  const auto forced_count = static_cast<uint64_t>(state_.ForcedSignalCount());

  // Serialize optional UPF / DPI / VPI external state blobs upfront so metadata reflects them.
  std::vector<uint8_t> upf_blob;
  if (lp_ != nullptr) {
    SVPP_ASSIGN_OR_RETURN(upf_blob, lp_->SerializeState());
  }
  std::vector<uint8_t> dpi_blob;
  if (dpi_ != nullptr) {
    SVPP_ASSIGN_OR_RETURN(dpi_blob, dpi_->SerializeMetadata());
  }
  std::vector<uint8_t> vpi_blob;
  if (vpi_ckpt_hook_ != nullptr) {
    SVPP_ASSIGN_OR_RETURN(vpi_blob, vpi_ckpt_hook_->SerializeMetadata());
  }

  uint64_t active_procs = 0u;
  for (const Impl::ProcRuntime& pr : impl_->procs) {
    if (!pr.IsTerminal()) {
      ++active_procs;
    }
  }
  const HvlGcStats gcs = impl_->hvl_heap.GcStats();
  const bool has_upf = !upf_blob.empty();
  const bool has_dpi = !dpi_blob.empty();
  const bool has_vpi = !vpi_blob.empty();

  ckpt_detail::BinWriter w;
  w.U64(design_hash);
  w.U64(now_);
  w.U32(impl_->current_delta);
  w.U64(impl_->delta_count);
  w.U64(impl_->prng_state);
  w.U64(static_cast<uint64_t>(design_.signals.size()));
  w.U64(static_cast<uint64_t>(design_.arrays.size()));
  w.U64(forced_count);
  // V2+ summary prefix.
  w.U64(gcs.live_objects);
  w.U64(gcs.live_containers);
  w.U64(active_procs);
  w.Bool(has_upf);
  w.Bool(has_dpi);
  w.Bool(has_vpi);

  // V3 lifecycle flags & counters.
  w.Bool(impl_->initialized);
  w.Bool(impl_->final_blocks_ran);
  w.U8(static_cast<uint8_t>(impl_->term_state));
  w.Bool(impl_->time_slot_settled);
  w.Bool(impl_->preponed_captured);
  w.U32(impl_->next_fork_group_id);
  w.U64(impl_->next_local_str_id);
  w.U64(impl_->assertions_passed);
  w.U64(impl_->assertions_failed);
  w.U64(impl_->assertions_failed_unhandled);
  w.U64(impl_->assertions_vacuous);
  w.U64(impl_->assertions_covered);

  // 1. Signals: driven plane + active force plane + string signals + local string pool.
  for (size_t i = 0; i < design_.signals.size(); ++i) {
    const SignalId sid(static_cast<uint32_t>(i));
    const Logic4 driven = state_.ReadDriven(sid).value_or(
        Logic4::AllX(design_.signals[i].width, design_.signals[i].is_signed));
    w.Logic(driven);
    const bool forced = state_.IsForced(sid);
    w.Bool(forced);
    if (forced) {
      const Logic4 eff = state_.ReadEffective(sid).value_or(driven);
      w.Logic(eff);
    }
  }
  w.U32(static_cast<uint32_t>(impl_->string_signals.size()));
  for (const std::string& s : impl_->string_signals) {
    w.Str(s);
  }
  w.U32(static_cast<uint32_t>(impl_->local_string_pool.size()));
  for (const auto& [id, str] : impl_->local_string_pool) {
    w.U64(id);
    w.Str(str);
  }

  // 2. Unpacked memory arrays.
  for (size_t ai = 0; ai < design_.arrays.size(); ++ai) {
    const ir::SimArray& arr = design_.arrays[ai];
    const ArrayId aid(static_cast<uint32_t>(ai));
    w.U32(arr.total_elems);
    for (uint32_t e = 0; e < arr.total_elems; ++e) {
      const Logic4 v = state_.ReadArrayElem(aid, e).value_or(arr.elem_init);
      w.Logic(v);
    }
  }

  // 3. Multi-driver net slots.
  w.U32(static_cast<uint32_t>(impl_->net_drivers.size()));
  for (const auto& drv_list : impl_->net_drivers) {
    w.U32(static_cast<uint32_t>(drv_list.size()));
    for (const Logic4& dv : drv_list) {
      w.Logic(dv);
    }
  }

  // 4. Process runtimes & deterministic ExecFrame stacks (V3 typestate).
  w.U32(static_cast<uint32_t>(impl_->procs.size()));
  for (const Impl::ProcRuntime& pr : impl_->procs) {
    w.U8(static_cast<uint8_t>(pr.lifecycle));
    w.U8(static_cast<uint8_t>(pr.wait_kind));
    w.Bool(pr.suspended);
    w.Bool(pr.queued_active);
    w.U32(pr.parent_proc.raw);
    w.U32(pr.fork_group_id);
    w.U32(pr.waiting_fork_group);
    w.Bool(pr.wait_any_mode);
    w.U32(pr.current_this.raw);
    w.U32(static_cast<uint32_t>(pr.await_waiters.size()));
    for (ProcessId aw : pr.await_waiters) {
      w.U32(aw.raw);
    }
    w.U32(static_cast<uint32_t>(pr.locals.size()));
    for (const Logic4& loc : pr.locals) {
      w.Logic(loc);
    }
    w.U32(static_cast<uint32_t>(pr.frames.size()));
    for (const Impl::ExecFrame& fr : pr.frames) {
      w.U8(static_cast<uint8_t>(fr.kind));
      w.U32(stbl.EncodeStmt(fr.stmt));
      w.U64(static_cast<uint64_t>(fr.index));
      w.I64(fr.remaining);
      w.U32(fr.subprogram_id);
      if (const Impl::TaskCallPayload* tp = fr.Payload(); tp != nullptr) {
        w.U32(stbl.EncodeLvals(tp->out_lvals));
        w.U32(static_cast<uint32_t>(tp->saved_locals.size()));
        for (const Logic4& sl : tp->saved_locals) {
          w.Logic(sl);
        }
        w.U32(tp->saved_this.raw);
      } else {
        w.U32(0u);
        w.U32(0u);
        w.U32(ObjectId::Invalid().raw);
      }
      w.U32(fr.cycle_clk.raw);
      w.U8(static_cast<uint8_t>(fr.cycle_edge));
    }
  }

  // 5. Event queues & time wheel.
  w.U32(static_cast<uint32_t>(impl_->active_queue.size()));
  for (ProcessId pid : impl_->active_queue) {
    w.U32(pid.raw);
  }
  w.U32(static_cast<uint32_t>(impl_->inactive_queue.size()));
  for (ProcessId pid : impl_->inactive_queue) {
    w.U32(pid.raw);
  }
  w.U32(static_cast<uint32_t>(impl_->nba_signal_queue.size()));
  for (const Impl::NbaSignalWrite& nw : impl_->nba_signal_queue) {
    w.U32(nw.sig.raw);
    w.Bool(nw.slice_lsb.has_value());
    w.I64(nw.slice_lsb.value_or(0));
    w.U32(nw.slice_width);
    w.Logic(nw.value);
    w.U32(nw.driver.raw);
  }
  w.U32(static_cast<uint32_t>(impl_->nba_array_queue.size()));
  for (const Impl::NbaArrayWrite& na : impl_->nba_array_queue) {
    w.U32(na.arr.raw);
    w.U32(na.linear_idx);
    w.Bool(na.slice_lsb.has_value());
    w.I64(na.slice_lsb.value_or(0));
    w.U32(na.slice_width);
    w.Logic(na.value);
  }
  w.U32(static_cast<uint32_t>(impl_->dynamic_waiters.size()));
  for (const auto& wlist : impl_->dynamic_waiters) {
    std::vector<const Impl::DynamicWaiter*> live_waiters;
    live_waiters.reserve(wlist.size());
    for (const Impl::DynamicWaiter& dw : wlist) {
      if (dw.proc.IsValid() && dw.proc.Index() < impl_->procs.size() &&
          impl_->procs[dw.proc.Index()].wait_gen == dw.wait_gen &&
          (impl_->procs[dw.proc.Index()].IsBlockedOn(Impl::ProcWaitKind::kEvent) ||
           impl_->procs[dw.proc.Index()].IsBlockedOn(Impl::ProcWaitKind::kCycleDelay))) {
        live_waiters.push_back(&dw);
      }
    }
    w.U32(static_cast<uint32_t>(live_waiters.size()));
    for (const Impl::DynamicWaiter* dw : live_waiters) {
      w.U32(dw->proc.raw);
      w.U8(static_cast<uint8_t>(dw->edge));
      w.U32(stbl.EncodeExpr(dw->iff_expr));
    }
  }
  w.U32(static_cast<uint32_t>(impl_->time_wheel.size()));
  for (const auto& [ts, slot] : impl_->time_wheel) {
    w.U64(ts);
    w.U32(static_cast<uint32_t>(slot.wake_procs.size()));
    for (ProcessId pid : slot.wake_procs) {
      w.U32(pid.raw);
    }
  }

  // 6. V2/V3 Full-state HVL heap + extended threads/queues + V8 expr waiters + V9 clocking drives + Preponed state.
  ckpt_detail::WriteHvlHeapSection(w, impl_->hvl_heap);
  impl_->WriteExtendedCheckpointSection(&w, &stbl);
  impl_->WriteExprEventWaitersSection(&w, &stbl);
  impl_->WriteClockingDrivesSection(&w, design_);
  impl_->WriteDynamicArrayWaitersSection(&w);
  if (impl_->preponed_captured) {
    const StateBuffer& preponed_src =
        (impl_->preponed_state.SignalCount() == design_.signals.size()) ? impl_->preponed_state
                                                                        : state_;
    ckpt_detail::WriteStateBufferSection(w, design_, preponed_src);
  }
  w.Bytes(upf_blob);
  w.Bytes(dpi_blob);
  w.Bytes(vpi_blob);
  if (options_.max_checkpoint_bytes > 0u &&
      static_cast<uint64_t>(w.buf.size()) > options_.max_checkpoint_bytes) {
    return std::unexpected(Error::Make(
        ErrorCode::kResourceLimit,
        fmt::format("checkpoint payload ({} bytes) exceeds max_checkpoint_bytes ({} bytes)",
                    w.buf.size(), options_.max_checkpoint_bytes)));
  }

  // Assemble framed file with JSON metadata header + binary payload + FNV-1a checksum.
  const std::string json_hdr = fmt::format(
      R"({{"schema":"svpp.checkpoint/1","version":{},"time":{},"delta":{},"delta_count":{},"signals":{},"arrays":{},"forced":{},"hvl_objects":{},"hvl_containers":{},"active_procs":{},"has_upf":{},"has_dpi":{},"has_vpi":{},"prng_state":{},"design_hash":{}}})",
      kCkptVersion, now_, impl_->current_delta, impl_->delta_count, design_.signals.size(),
      design_.arrays.size(), forced_count, gcs.live_objects, gcs.live_containers, active_procs,
      has_upf ? "true" : "false", has_dpi ? "true" : "false", has_vpi ? "true" : "false",
      impl_->prng_state, design_hash);

  ckpt_detail::BinWriter file_buf;
  file_buf.buf.insert(file_buf.buf.end(), kCkptMagic.begin(), kCkptMagic.end());
  file_buf.U32(kCkptVersion);
  file_buf.U32(static_cast<uint32_t>(json_hdr.size()));
  file_buf.buf.insert(file_buf.buf.end(), json_hdr.begin(), json_hdr.end());
  file_buf.U64(static_cast<uint64_t>(w.buf.size()));
  file_buf.buf.insert(file_buf.buf.end(), w.buf.begin(), w.buf.end());
  const uint64_t checksum = base::Fnv1a64(std::span<const uint8_t>(file_buf.buf));
  file_buf.U64(checksum);

  SVPP_RETURN_IF_ERROR(base::EnsureParentDir(path));
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open checkpoint '{}'", path.string())));
  }
  out.write(reinterpret_cast<const char*>(file_buf.buf.data()),
            static_cast<std::streamsize>(file_buf.buf.size()));
  out.flush();
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed writing checkpoint '{}'", path.string())));
  }
  return OkStatus();
}

namespace {

struct DynEventExprTable {
  std::vector<const ir::IrExpr*> id_to_expr{nullptr};
  std::unordered_map<const ir::IrExpr*, uint32_t> expr_to_id;

  void Add(const ir::IrExpr* ex) {
    if (ex == nullptr || expr_to_id.contains(ex)) return;
    expr_to_id.emplace(ex, static_cast<uint32_t>(id_to_expr.size()));
    id_to_expr.push_back(ex);
  }

  static DynEventExprTable Build(const ckpt_detail::StmtPointerTable& stbl) {
    DynEventExprTable tbl;
    for (size_t i = 1u; i < stbl.id_to_stmt.size(); ++i) {
      const ir::IrStmt* st = stbl.id_to_stmt[i];
      if (st == nullptr) continue;
      if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&st->node); ew != nullptr) {
        for (const ir::DynamicSensitivity& dev : ew->dynamic_events) {
          tbl.Add(dev.target_expr.get());
          tbl.Add(dev.iff_expr.get());
        }
      }
    }
    return tbl;
  }

  [[nodiscard]] uint32_t Encode(const ir::IrExpr* ex) const noexcept {
    if (ex == nullptr) return 0u;
    const auto it = expr_to_id.find(ex);
    return (it != expr_to_id.end()) ? it->second : 0u;
  }
};

}  // namespace

void Kernel::Impl::WriteExprEventWaitersSection(void* writer_ptr, const void* stbl_ptr) const {
  auto& w = *static_cast<ckpt_detail::BinWriter*>(writer_ptr);
  const auto& stbl = *static_cast<const ckpt_detail::StmtPointerTable*>(stbl_ptr);
  const DynEventExprTable dyn_tbl = DynEventExprTable::Build(stbl);

  std::unordered_set<const ExprEventWaiter*> seen;
  std::vector<const ExprEventWaiter*> live;
  auto collect_vec = [&](const std::vector<std::shared_ptr<ExprEventWaiter>>& vec) {
    for (const auto& ew : vec) {
      if (!ew || !ew->proc.IsValid() || ew->proc.Index() >= procs.size() ||
          procs[ew->proc.Index()].wait_gen != ew->wait_gen ||
          !procs[ew->proc.Index()].IsBlockedOn(ProcWaitKind::kEvent) || ew->expr == nullptr)
        continue;
      if (seen.insert(ew.get()).second) live.push_back(ew.get());
    }
  };
  for (const auto& v : expr_waiters_by_sig_) collect_vec(v);
  for (const auto& v : expr_waiters_by_arr_) collect_vec(v);
  for (const auto& v : expr_waiters_by_clocking_) collect_vec(v);
  for (const auto& [k, v] : expr_waiters_by_obj_field_) {
    (void)k;
    collect_vec(v);
  }
  collect_vec(expr_event_waiters_always_poll_);

  w.U32(static_cast<uint32_t>(live.size()));
  for (const ExprEventWaiter* ew : live) {
    w.U32(ew->proc.raw);
    w.U64(ew->wait_gen);
    w.U8(static_cast<uint8_t>(ew->edge));
    w.U32(dyn_tbl.Encode(ew->expr));
    w.U32(dyn_tbl.Encode(ew->iff_expr));
    w.Logic(ew->prev_val);
    w.Bool(ew->prev_is_string);
    if (ew->prev_is_string) w.Str(ew->prev_str);
  }
}

Status Kernel::Impl::ReadExprEventWaitersSectionStaged(void* reader_ptr, const void* stbl_ptr,
                                                       const ir::SimDesign& design,
                                                       StagedCheckpoint& staged) {
  (void)design;
  auto& r = *static_cast<ckpt_detail::BinReader*>(reader_ptr);
  const auto& stbl = *static_cast<const ckpt_detail::StmtPointerTable*>(stbl_ptr);
  const DynEventExprTable dyn_tbl = DynEventExprTable::Build(stbl);
  auto fail = [](std::string_view msg) -> Status {
    return std::unexpected(Error::Make(ErrorCode::kIo, std::string(msg)));
  };
  uint32_t n_ew = 0u;
  if (!r.U32(n_ew) || !r.NeedElements(n_ew, 20u)) return fail("truncated checkpoint expr waiters");
  staged.expr_event_waiters.reserve(n_ew);
  for (uint32_t i = 0u; i < n_ew; ++i) {
    auto ew = std::make_shared<ExprEventWaiter>();
    uint8_t edge_u8 = 0u;
    uint32_t expr_id = 0u;
    uint32_t iff_id = 0u;
    if (!r.U32(ew->proc.raw) || !r.U64(ew->wait_gen) || !r.U8(edge_u8) || !r.U32(expr_id) ||
        !r.U32(iff_id) || !r.Logic(ew->prev_val) || !r.Bool(ew->prev_is_string))
      return fail("truncated checkpoint expr waiter entry");
    if (ew->prev_is_string && !r.Str(ew->prev_str))
      return fail("truncated checkpoint expr waiter string");
    if (!ew->proc.IsValid() || ew->proc.Index() >= staged.procs.size() ||
        !ckpt_detail::IsValidEdgeByte(edge_u8) || expr_id == 0u ||
        expr_id >= dyn_tbl.id_to_expr.size() || iff_id >= dyn_tbl.id_to_expr.size())
      return fail("invalid checkpoint expr waiter entry");
    ew->edge = static_cast<ir::IrEdge>(edge_u8);
    ew->expr = dyn_tbl.id_to_expr[expr_id];
    ew->iff_expr = dyn_tbl.id_to_expr[iff_id];
    staged.expr_event_waiters.push_back(std::move(ew));
  }
  return OkStatus();
}

void Kernel::Impl::ReindexExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                          std::shared_ptr<ExprEventWaiter> w, uint64_t now) {
  if (!w || !w->proc.IsValid() || w->proc.Index() >= procs.size() || w->expr == nullptr) return;
  const ProcessId pid = w->proc;
  const ObjectId saved_this = current_this_;
  const ProcessId saved_proc = current_proc_;
  const auto* saved_locals_base = current_locals_base_;
  auto* saved_caller_locals = caller_locals_for_calls_;
  auto* saved_shared_cells = current_shared_cells_;
  const auto* saved_local_metas = current_local_metas_;
  const auto* saved_ref_bindings = active_ref_bindings_;

  std::vector<Logic4> w_locals = procs[pid.Index()].locals;
  std::vector<uint32_t> w_shared = procs[pid.Index()].shared_local_cells;
  current_proc_ = pid;
  current_this_ = procs[pid.Index()].current_this;
  current_locals_base_ = &w_locals;
  caller_locals_for_calls_ = &w_locals;
  current_shared_cells_ = &w_shared;
  current_local_metas_ = ActiveLocalMetasForProc(design, pid);
  active_ref_bindings_ = nullptr;
  const ScopedTemplateContext tmpl_guard(
      *this,
      (pid.Index() < design.processes.size()) ? design.ProcessSigTable(design.processes[pid.Index()])
                                              : std::span<const SignalId>{},
      (pid.Index() < design.processes.size()) ? design.ProcessArrTable(design.processes[pid.Index()])
                                              : std::span<const ArrayId>{});
  IndexExprEventWaiter(design, state, std::move(w), w_locals, now);
  current_proc_ = saved_proc;
  current_this_ = saved_this;
  current_locals_base_ = saved_locals_base;
  caller_locals_for_calls_ = saved_caller_locals;
  current_shared_cells_ = saved_shared_cells;
  current_local_metas_ = saved_local_metas;
  active_ref_bindings_ = saved_ref_bindings;
}

void Kernel::Impl::WriteClockingDrivesSection(void* writer_ptr, const ir::SimDesign& design) const {
  auto& w = *static_cast<ckpt_detail::BinWriter*>(writer_ptr);
  w.U32(static_cast<uint32_t>(clocking_last_event_time.size()));
  for (uint64_t t : clocking_last_event_time) w.U64(t);
  auto enc_iff = [&](const ir::IrExpr* iff) noexcept -> uint32_t {
    for (uint32_t i = 0u; iff != nullptr && i < design.clockings.size(); ++i)
      if (design.clockings[i].iff_expr.get() == iff) return i;
    return UINT32_MAX;
  };
  auto sorted_keys = [](const auto& m, uint32_t& total) {
    std::vector<uint32_t> ks;
    ks.reserve(m.size());
    for (const auto& [k, v] : m)
      if (!v.empty()) { ks.push_back(k); total += static_cast<uint32_t>(v.size()); }
    std::ranges::sort(ks);
    return ks;
  };
  uint32_t n_sd = 0u;
  const std::vector<uint32_t> sig_keys = sorted_keys(pending_cycle_drives_by_clk, n_sd);
  w.U32(n_sd);
  for (uint32_t k : sig_keys) {
    for (const PendingCycleDrive& pd : pending_cycle_drives_by_clk.at(k)) {
      w.U32(pd.clk_sig.raw); w.U8(static_cast<uint8_t>(pd.clk_edge)); w.U32(enc_iff(pd.clk_iff));
      w.U64(pd.remaining_cycles); w.U32(pd.target_sig.raw); w.U64(pd.output_skew);
      w.Bool(pd.slice.has_value()); w.I64(pd.slice ? pd.slice->lsb : 0);
      w.U32(pd.slice ? pd.slice->width : 0u); w.Logic(pd.value);
      w.U32(pd.driver.raw); w.U32(pd.net_id.raw); w.U32(pd.net_driver.raw); w.Bool(pd.is_cb_drive);
    }
  }
  uint32_t n_ad = 0u;
  const std::vector<uint32_t> arr_keys = sorted_keys(pending_cycle_array_drives_by_clk_, n_ad);
  w.U32(n_ad);
  for (uint32_t k : arr_keys) {
    for (const PendingCycleArrayDrive& pd : pending_cycle_array_drives_by_clk_.at(k)) {
      w.U32(pd.clk_sig.raw); w.U8(static_cast<uint8_t>(pd.clk_edge)); w.U32(enc_iff(pd.clk_iff));
      w.U64(pd.remaining_cycles); w.U64(pd.output_skew);
      w.U32(static_cast<uint32_t>(pd.writes.size()));
      for (const NbaArrayWrite& na : pd.writes) {
        w.U32(na.arr.raw); w.U32(na.linear_idx); w.Bool(na.slice_lsb.has_value());
        w.I64(na.slice_lsb.value_or(0)); w.U32(na.slice_width); w.Logic(na.value);
      }
    }
  }
}

Status Kernel::Impl::ReadClockingDrivesSectionStaged(void* reader_ptr, const ir::SimDesign& design,
                                                     StagedCheckpoint& staged) {
  auto& r = *static_cast<ckpt_detail::BinReader*>(reader_ptr);
  auto fail = [](std::string_view m) -> Status { return std::unexpected(Error::Make(ErrorCode::kIo, std::string(m))); };
  uint32_t n_cb = 0u, n_sd = 0u, n_ad = 0u;
  if (!r.U32(n_cb) || n_cb != design.clockings.size() || !r.NeedElements(n_cb, 8u))
    return fail("invalid checkpoint clocking event timestamp table");
  staged.clocking_last_event_time.resize(n_cb);
  for (uint64_t& t : staged.clocking_last_event_time) if (!r.U64(t)) return fail("truncated clocking time");
  if (!r.U32(n_sd) || !r.NeedElements(n_sd, 48u)) return fail("truncated clocking signal drives");
  for (uint32_t i = 0u; i < n_sd; ++i) {
    PendingCycleDrive pd;
    uint8_t edge_u8 = 0u; uint32_t iff_cb = UINT32_MAX, sl_w = 0u; bool has_sl = false; int64_t sl_lsb = 0;
    if (!r.U32(pd.clk_sig.raw) || !r.U8(edge_u8) || !r.U32(iff_cb) || !r.U64(pd.remaining_cycles) ||
        !r.U32(pd.target_sig.raw) || !r.U64(pd.output_skew) || !r.Bool(has_sl) || !r.I64(sl_lsb) ||
        !r.U32(sl_w) || !r.Logic(pd.value) || !r.U32(pd.driver.raw) || !r.U32(pd.net_id.raw) ||
        !r.U32(pd.net_driver.raw) || !r.Bool(pd.is_cb_drive))
      return fail("truncated clocking signal drive entry");
    if (!pd.clk_sig.IsValid() || pd.clk_sig.Index() >= design.signals.size() ||
        !pd.target_sig.IsValid() || pd.target_sig.Index() >= design.signals.size() ||
        !ckpt_detail::IsValidEdgeByte(edge_u8) ||
        (iff_cb != UINT32_MAX && iff_cb >= design.clockings.size()) ||
        (pd.driver.IsValid() && pd.driver.Index() >= staged.procs.size()) ||
        (pd.net_id.IsValid() && (pd.net_id.Index() >= design.nets.size() ||
                                 (pd.net_driver.IsValid() &&
                                  pd.net_driver.Index() >= design.nets[pd.net_id.Index()].drivers.size()))))
      return fail("invalid clocking signal drive entry");
    pd.clk_edge = static_cast<ir::IrEdge>(edge_u8);
    pd.clk_iff = (iff_cb != UINT32_MAX) ? design.clockings[iff_cb].iff_expr.get() : nullptr;
    if (has_sl) pd.slice = ClockingSlice{.lsb = sl_lsb, .width = sl_w};
    staged.pending_cycle_drives_by_clk[pd.clk_sig.raw].push_back(std::move(pd));
  }
  if (!r.U32(n_ad) || !r.NeedElements(n_ad, 28u)) return fail("truncated clocking array drives");
  for (uint32_t i = 0u; i < n_ad; ++i) {
    PendingCycleArrayDrive pd;
    uint8_t edge_u8 = 0u; uint32_t iff_cb = UINT32_MAX, n_wr = 0u;
    if (!r.U32(pd.clk_sig.raw) || !r.U8(edge_u8) || !r.U32(iff_cb) || !r.U64(pd.remaining_cycles) ||
        !r.U64(pd.output_skew) || !r.U32(n_wr) || !r.NeedElements(n_wr, 24u))
      return fail("truncated clocking array drive entry");
    if (!pd.clk_sig.IsValid() || pd.clk_sig.Index() >= design.signals.size() ||
        !ckpt_detail::IsValidEdgeByte(edge_u8) ||
        (iff_cb != UINT32_MAX && iff_cb >= design.clockings.size()))
      return fail("invalid clocking array drive entry");
    pd.clk_edge = static_cast<ir::IrEdge>(edge_u8);
    pd.clk_iff = (iff_cb != UINT32_MAX) ? design.clockings[iff_cb].iff_expr.get() : nullptr;
    pd.writes.reserve(n_wr);
    for (uint32_t k = 0u; k < n_wr; ++k) {
      NbaArrayWrite na; bool has_sl = false; int64_t sl_lsb = 0;
      if (!r.U32(na.arr.raw) || !r.U32(na.linear_idx) || !r.Bool(has_sl) || !r.I64(sl_lsb) ||
          !r.U32(na.slice_width) || !r.Logic(na.value))
        return fail("truncated clocking array write entry");
      if (!na.arr.IsValid() || na.arr.Index() >= design.arrays.size() ||
          na.linear_idx >= design.arrays[na.arr.Index()].total_elems)
        return fail("invalid clocking array write entry");
      if (has_sl) na.slice_lsb = sl_lsb;
      pd.writes.push_back(std::move(na));
    }
    staged.pending_cycle_array_drives_by_clk[pd.clk_sig.raw].push_back(std::move(pd));
  }
  return OkStatus();
}

void Kernel::Impl::ApplyRestoredClockingDrives(StagedCheckpoint& staged) {
  if (staged.clocking_last_event_time.size() == clocking_last_event_time.size())
    clocking_last_event_time = std::move(staged.clocking_last_event_time);
  pending_cycle_drives_by_clk = std::move(staged.pending_cycle_drives_by_clk);
  pending_cycle_array_drives_by_clk_ = std::move(staged.pending_cycle_array_drives_by_clk);
  auto mark_clk = [&](uint32_t raw_sig) {
    const SignalId sid(raw_sig);
    if (!sid.IsValid()) return;
    if (sid.Index() >= has_pending_cycle_drive.size()) has_pending_cycle_drive.resize(sid.Index() + 1u, 0u);
    has_pending_cycle_drive[sid.Index()] = 1u;
    SetSignalHookFlag(sid, kHookEventCovOrClocking);
  };
  for (const auto& [k, v] : pending_cycle_drives_by_clk) if (!v.empty()) mark_clk(k);
  for (const auto& [k, v] : pending_cycle_array_drives_by_clk_) if (!v.empty()) mark_clk(k);
}

}  // namespace svpp::sim
