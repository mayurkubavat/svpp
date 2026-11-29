#include "svpp/sim/checkpoint.hpp"

#include <fmt/format.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

constexpr std::array<uint8_t, 16> kCkptMagic = {
    'S', 'V', 'P', 'P', '_', 'C', 'K', 'P', 'T', '_', 'V', '1', 0, 0, 0, 0,
};
constexpr uint32_t kCkptVersion = 1u;
constexpr uint64_t kMaxCkptPayloadBytes = 512ULL * 1024ULL * 1024ULL;

uint64_t Fnv1a64(std::span<const uint8_t> data, uint64_t seed = 14695981039346656037ULL) noexcept {
  uint64_t h = seed;
  for (uint8_t b : data) {
    h ^= static_cast<uint64_t>(b);
    h *= 1099511628211ULL;
  }
  return h;
}

uint64_t HashString(uint64_t h, std::string_view s) noexcept {
  return Fnv1a64(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()), h);
}

uint64_t HashU64(uint64_t h, uint64_t v) noexcept {
  std::array<uint8_t, 8> buf{};
  for (size_t i = 0; i < 8u; ++i) {
    buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
  }
  return Fnv1a64(buf, h);
}

uint64_t ComputeDesignFingerprint(const ir::SimDesign& design) noexcept {
  uint64_t h = 14695981039346656037ULL;
  h = HashU64(h, design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    h = HashString(h, s.full_path);
    h = HashU64(h, s.width);
    h = HashU64(h, static_cast<uint64_t>(s.net_kind));
  }
  h = HashU64(h, design.arrays.size());
  for (const ir::SimArray& a : design.arrays) {
    h = HashString(h, a.full_path);
    h = HashU64(h, a.elem_width);
    h = HashU64(h, a.total_elems);
  }
  h = HashU64(h, design.nets.size());
  h = HashU64(h, design.processes.size());
  for (const ir::SimProcess& p : design.processes) {
    h = HashU64(h, static_cast<uint64_t>(p.kind));
  }
  h = HashU64(h, design.subprograms.size());
  return h;
}

// Deterministic bidirectional index for immutable `IrStmt*` and `arg_lvals*` pointers.
struct StmtPointerTable {
  std::vector<const ir::IrStmt*> id_to_stmt;
  std::unordered_map<const ir::IrStmt*, uint32_t> stmt_to_id;
  std::vector<const std::vector<std::optional<ir::IrLvalue>>*> id_to_lvals;
  std::unordered_map<const std::vector<std::optional<ir::IrLvalue>>*, uint32_t> lvals_to_id;

  StmtPointerTable() {
    id_to_stmt.push_back(nullptr);   // 0 = nullptr
    id_to_lvals.push_back(nullptr);  // 0 = nullptr
  }

  void IndexStmt(const ir::IrStmt* st) {
    if (st == nullptr || stmt_to_id.contains(st)) {
      return;
    }
    const auto id = static_cast<uint32_t>(id_to_stmt.size());
    id_to_stmt.push_back(st);
    stmt_to_id.emplace(st, id);

    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const auto& s : node.stmts) {
              IndexStmt(s.get());
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            IndexStmt(node.then_branch.get());
            IndexStmt(node.else_branch.get());
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            for (const auto& item : node.items) {
              IndexStmt(item.body.get());
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (const auto& s : node.init) {
              IndexStmt(s.get());
            }
            for (const auto& s : node.step) {
              IndexStmt(s.get());
            }
            IndexStmt(node.body.get());
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                               std::is_same_v<T, ir::RepeatIrStmt> ||
                               std::is_same_v<T, ir::ForeverIrStmt> ||
                               std::is_same_v<T, ir::DelayIrStmt> ||
                               std::is_same_v<T, ir::EventWaitIrStmt> ||
                               std::is_same_v<T, ir::WaitCondIrStmt> ||
                               std::is_same_v<T, ir::WaitEventHandleIrStmt> ||
                               std::is_same_v<T, ir::CycleDelayIrStmt>) {
            IndexStmt(node.body.get());
          } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
            for (const auto& b : node.branches) {
              IndexStmt(b.get());
            }
          } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
            IndexStmt(node.pass_stmt.get());
            IndexStmt(node.fail_stmt.get());
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt> ||
                               std::is_same_v<T, ir::HvlMethodCallIrStmt>) {
            const auto* ptr = &node.arg_lvals;
            if (!lvals_to_id.contains(ptr)) {
              const auto lid = static_cast<uint32_t>(id_to_lvals.size());
              id_to_lvals.push_back(ptr);
              lvals_to_id.emplace(ptr, lid);
            }
          }
        },
        st->node);
  }

  static StmtPointerTable Build(const ir::SimDesign& design) {
    StmtPointerTable tbl;
    for (const ir::SimProcess& p : design.processes) {
      tbl.IndexStmt(p.body.get());
    }
    for (const ir::SimSubprogram& sub : design.subprograms) {
      for (const auto& s : sub.body) {
        tbl.IndexStmt(s.get());
      }
    }
    return tbl;
  }

  uint32_t EncodeStmt(const ir::IrStmt* st) const noexcept {
    if (st == nullptr) {
      return 0u;
    }
    const auto it = stmt_to_id.find(st);
    return (it != stmt_to_id.end()) ? it->second : 0u;
  }

  uint32_t EncodeLvals(const std::vector<std::optional<ir::IrLvalue>>* lv) const noexcept {
    if (lv == nullptr) {
      return 0u;
    }
    const auto it = lvals_to_id.find(lv);
    return (it != lvals_to_id.end()) ? it->second : 0u;
  }
};

struct BinWriter {
  std::vector<uint8_t> buf;

  void U8(uint8_t v) { buf.push_back(v); }
  void Bool(bool v) { buf.push_back(v ? 1u : 0u); }
  void U32(uint32_t v) {
    for (size_t i = 0; i < 4u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void U64(uint64_t v) {
    for (size_t i = 0; i < 8u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void I64(int64_t v) { U64(static_cast<uint64_t>(v)); }
  void Str(std::string_view s) {
    U32(static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
  }
  void Logic(const Logic4& lv) {
    U32(lv.Width());
    Bool(lv.IsSigned());
    const auto vw = lv.ValWords();
    const auto xw = lv.XzWords();
    U32(static_cast<uint32_t>(vw.size()));
    for (uint32_t w : vw) {
      U32(w);
    }
    for (uint32_t w : xw) {
      U32(w);
    }
  }
};

struct BinReader {
  std::span<const uint8_t> buf;
  size_t pos = 0;

  bool Need(size_t n) const noexcept { return n <= buf.size() - pos; }
  bool U8(uint8_t& out) noexcept {
    if (!Need(1u))
      return false;
    out = buf[pos++];
    return true;
  }
  bool Bool(bool& out) noexcept {
    uint8_t b = 0;
    if (!U8(b))
      return false;
    out = (b != 0u);
    return true;
  }
  bool U32(uint32_t& out) noexcept {
    if (!Need(4u))
      return false;
    out = 0;
    for (size_t i = 0; i < 4u; ++i) {
      out |= static_cast<uint32_t>(buf[pos++]) << (i * 8u);
    }
    return true;
  }
  bool U64(uint64_t& out) noexcept {
    if (!Need(8u))
      return false;
    out = 0;
    for (size_t i = 0; i < 8u; ++i) {
      out |= static_cast<uint64_t>(buf[pos++]) << (i * 8u);
    }
    return true;
  }
  bool I64(int64_t& out) noexcept {
    uint64_t u = 0;
    if (!U64(u))
      return false;
    out = static_cast<int64_t>(u);
    return true;
  }
  bool Str(std::string& out) {
    uint32_t len = 0;
    if (!U32(len) || !Need(len))
      return false;
    out.assign(reinterpret_cast<const char*>(buf.data() + pos), len);
    pos += len;
    return true;
  }
  bool Logic(Logic4& out) {
    uint32_t width = 0;
    bool is_signed = false;
    uint32_t nwords = 0;
    if (!U32(width) || !Bool(is_signed) || !U32(nwords)) {
      return false;
    }
    if (width == 0u || width > 1'048'576u || nwords != WordCount(width)) {
      return false;
    }
    std::vector<uint32_t> vw(nwords);
    std::vector<uint32_t> xw(nwords);
    for (uint32_t& w : vw) {
      if (!U32(w))
        return false;
    }
    for (uint32_t& w : xw) {
      if (!U32(w))
        return false;
    }
    out = Logic4::FromPlanes(width, is_signed, std::move(vw), std::move(xw));
    return true;
  }
};

struct RawCheckpointFile {
  CheckpointMetadata meta;
  std::vector<uint8_t> payload;
};

Result<RawCheckpointFile> ReadAndVerifyCheckpointFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open checkpoint '{}'", path.string())));
  }
  const std::streamoff fsize = in.tellg();
  if (fsize < 16 + 4 + 4 + 8 + 8) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("checkpoint '{}' is truncated", path.string())));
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
  const uint64_t calc_hash = Fnv1a64(std::span<const uint8_t>(raw).subspan(0, body_len));
  if (stored_hash != calc_hash) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("checkpoint '{}' failed integrity checksum", path.string())));
  }

  BinReader hdr{.buf = std::span<const uint8_t>(raw).subspan(16u, body_len - 16u)};
  uint32_t ver = 0;
  uint32_t json_len = 0;
  if (!hdr.U32(ver) || ver != kCkptVersion || !hdr.U32(json_len) || !hdr.Need(json_len)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid or unsupported checkpoint header"));
  }
  std::string json_hdr(reinterpret_cast<const char*>(hdr.buf.data() + hdr.pos), json_len);
  hdr.pos += json_len;

  uint64_t payload_len = 0;
  if (!hdr.U64(payload_len) || payload_len > kMaxCkptPayloadBytes || !hdr.Need(payload_len)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid checkpoint payload length"));
  }
  std::vector<uint8_t> payload(
      hdr.buf.begin() + static_cast<std::ptrdiff_t>(hdr.pos),
      hdr.buf.begin() + static_cast<std::ptrdiff_t>(hdr.pos + payload_len));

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
  return RawCheckpointFile{.meta = std::move(meta), .payload = std::move(payload)};
}

}  // namespace

Result<CheckpointMetadata> InspectCheckpoint(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(RawCheckpointFile f, ReadAndVerifyCheckpointFile(path));
  return f.meta;
}

Status Kernel::SaveCheckpoint(const std::filesystem::path& path) const {
  const uint64_t design_hash = ComputeDesignFingerprint(design_);
  const StmtPointerTable stbl = StmtPointerTable::Build(design_);
  const auto forced_count = static_cast<uint64_t>(state_.ForcedSignalCount());

  BinWriter w;
  w.U64(design_hash);
  w.U64(now_);
  w.U32(impl_->current_delta);
  w.U64(impl_->delta_count);
  w.U64(impl_->prng_state);
  w.U64(static_cast<uint64_t>(design_.signals.size()));
  w.U64(static_cast<uint64_t>(design_.arrays.size()));
  w.U64(forced_count);

  // Flags & counters.
  w.Bool(impl_->initialized);
  w.Bool(impl_->finalized);
  w.Bool(impl_->finished);
  w.Bool(impl_->time_slot_settled);
  w.Bool(impl_->stop_requested);
  w.U32(impl_->next_fork_group_id);
  w.U64(impl_->next_local_str_id);
  w.U64(impl_->assertions_passed);
  w.U64(impl_->assertions_failed);
  w.U64(impl_->assertions_vacuous);
  w.U64(impl_->assertions_covered);

  // 1. Signals: driven plane + active force plane + string signals.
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

  // 4. Process runtimes & deterministic ExecFrame stacks.
  w.U32(static_cast<uint32_t>(impl_->procs.size()));
  for (const Impl::ProcRuntime& pr : impl_->procs) {
    w.Bool(pr.active);
    w.Bool(pr.finished);
    w.Bool(pr.suspended);
    w.Bool(pr.killed);
    w.Bool(pr.waiting_event);
    w.Bool(pr.waiting_delay);
    w.Bool(pr.queued_active);
    w.U32(pr.parent_proc.raw);
    w.U32(pr.fork_group_id);
    w.Bool(pr.waiting_fork);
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
      w.U32(stbl.EncodeLvals(fr.out_lvals));
      w.U32(static_cast<uint32_t>(fr.saved_locals.size()));
      for (const Logic4& sl : fr.saved_locals) {
        w.Logic(sl);
      }
      w.U32(fr.saved_this.raw);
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
    w.U32(static_cast<uint32_t>(wlist.size()));
    for (const Impl::DynamicWaiter& dw : wlist) {
      w.U32(dw.proc.raw);
      w.U8(static_cast<uint8_t>(dw.edge));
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

  // Assemble framed file with JSON metadata header + binary payload + FNV-1a checksum.
  const std::string json_hdr = fmt::format(
      R"({{"schema":"svpp.checkpoint/1","version":{},"time":{},"delta":{},"delta_count":{},"signals":{},"arrays":{},"forced":{},"prng_state":{},"design_hash":{}}})",
      kCkptVersion, now_, impl_->current_delta, impl_->delta_count, design_.signals.size(),
      design_.arrays.size(), forced_count, impl_->prng_state, design_hash);

  BinWriter file_buf;
  file_buf.buf.insert(file_buf.buf.end(), kCkptMagic.begin(), kCkptMagic.end());
  file_buf.U32(kCkptVersion);
  file_buf.U32(static_cast<uint32_t>(json_hdr.size()));
  file_buf.buf.insert(file_buf.buf.end(), json_hdr.begin(), json_hdr.end());
  file_buf.U64(static_cast<uint64_t>(w.buf.size()));
  file_buf.buf.insert(file_buf.buf.end(), w.buf.begin(), w.buf.end());
  const uint64_t checksum = Fnv1a64(file_buf.buf);
  file_buf.U64(checksum);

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

Status Kernel::LoadCheckpoint(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(RawCheckpointFile f, ReadAndVerifyCheckpointFile(path));

  const uint64_t expected_hash = ComputeDesignFingerprint(design_);
  if (f.meta.design_hash != expected_hash) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("checkpoint '{}' was saved for a different design (fingerprint mismatch)",
                    path.string())));
  }

  const StmtPointerTable stbl = StmtPointerTable::Build(design_);
  BinReader r{.buf = f.payload};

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
  if (!r.U32(nstr) || nstr != design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid checkpoint string signals"));
  }
  impl_->string_signals.resize(nstr);
  for (uint32_t i = 0; i < nstr; ++i) {
    if (!r.Str(impl_->string_signals[i])) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint string signal"));
    }
  }
  uint32_t nlpool = 0;
  if (!r.U32(nlpool)) {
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
    if (!r.U32(ne) || ne != design_.arrays[ai].total_elems) {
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
  if (!r.U32(nnets) || nnets != design_.nets.size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint net count mismatch"));
  }
  impl_->net_drivers.resize(nnets);
  for (uint32_t ni = 0; ni < nnets; ++ni) {
    uint32_t ndrv = 0;
    if (!r.U32(ndrv) || ndrv != design_.nets[ni].drivers.size()) {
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
  if (!r.U32(nprocs) || nprocs < design_.processes.size()) {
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
        !r.U32(n_aw)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint process metadata"));
    }
    pr.await_waiters.resize(n_aw);
    for (uint32_t k = 0; k < n_aw; ++k) {
      if (!r.U32(pr.await_waiters[k].raw)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint await waiter"));
      }
    }
    if (!r.U32(n_loc)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint locals count"));
    }
    pr.locals.resize(n_loc);
    for (uint32_t k = 0; k < n_loc; ++k) {
      if (!r.Logic(pr.locals[k])) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated checkpoint local slot"));
      }
    }
    if (!r.U32(n_fr)) {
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
          !r.U32(fr.subprogram_id) || !r.U32(lval_id) || !r.U32(n_sl)) {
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
  if (!r.U32(naq))
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated active queue"));
  for (uint32_t i = 0; i < naq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw))
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated active queue entry"));
    impl_->active_queue.push_back(pid);
  }
  uint32_t niq = 0;
  if (!r.U32(niq))
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated inactive queue"));
  for (uint32_t i = 0; i < niq; ++i) {
    ProcessId pid;
    if (!r.U32(pid.raw))
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated inactive queue entry"));
    impl_->inactive_queue.push_back(pid);
  }
  uint32_t nnba_s = 0;
  if (!r.U32(nnba_s))
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated NBA signal queue"));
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
  if (!r.U32(nnba_a))
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated NBA array queue"));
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
  if (!r.U32(ndw) || ndw != design_.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "checkpoint dynamic waiters mismatch"));
  }
  impl_->dynamic_waiters.assign(ndw, {});
  for (uint32_t i = 0; i < ndw; ++i) {
    uint32_t nw = 0;
    if (!r.U32(nw))
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated dynamic waiter list"));
    impl_->dynamic_waiters[i].resize(nw);
    for (uint32_t k = 0; k < nw; ++k) {
      uint8_t edge_u8 = 0;
      if (!r.U32(impl_->dynamic_waiters[i][k].proc.raw) || !r.U8(edge_u8)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated dynamic waiter entry"));
      }
      impl_->dynamic_waiters[i][k].edge = static_cast<ir::IrEdge>(edge_u8);
    }
  }
  uint32_t ntw = 0;
  if (!r.U32(ntw))
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated time wheel"));
  for (uint32_t i = 0; i < ntw; ++i) {
    uint64_t ts = 0;
    uint32_t nwp = 0;
    if (!r.U64(ts) || !r.U32(nwp))
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated time wheel slot"));
    Impl::TimeSlot slot;
    slot.wake_procs.resize(nwp);
    for (uint32_t k = 0; k < nwp; ++k) {
      if (!r.U32(slot.wake_procs[k].raw))
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated time wheel wake proc"));
    }
    impl_->time_wheel.emplace(ts, std::move(slot));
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
  return OkStatus();
}

}  // namespace svpp::sim
