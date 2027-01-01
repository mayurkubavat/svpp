/// @file wave_dump_manager.cpp
/// @brief Multi-database live waveform dump manager (`WaveDumpManager`) supporting
///        concurrent `.fst` and `.vcd` dump sessions with lazy header materialization,
///        mid-simulation initial-state seeding, enable/disable gating, and PhaseHook fan-out.

#include <fmt/format.h>

#include <utility>

#include "svpp/base/fs_util.hpp"
#include "svpp/control/sim_controller.hpp"

namespace svpp::control {

namespace {

std::vector<Logic4> SnapshotAllSignals(const ir::SimDesign& design, const StateBuffer& state) {
  std::vector<Logic4> vals;
  vals.reserve(design.signals.size());
  for (uint32_t i = 0; i < design.signals.size(); ++i) {
    auto v = state.ReadEffective(SignalId(i));
    if (v.has_value()) {
      vals.push_back(std::move(*v));
    } else {
      vals.push_back(Logic4::AllX(design.signals[i].width, design.signals[i].is_signed));
    }
  }
  return vals;
}

std::string NormalizeDumpPath(const std::filesystem::path& path) {
  std::error_code ec;
  const std::filesystem::path canon = std::filesystem::weakly_canonical(path, ec);
  if (!ec && !canon.empty()) {
    return canon.string();
  }
  return path.lexically_normal().string();
}

}  // namespace

std::string_view DumpFormatName(DumpFormat fmt) noexcept {
  switch (fmt) {
    case DumpFormat::kFst:
      return "fst";
    case DumpFormat::kVcd:
      return "vcd";
  }
  return "fst";
}

struct WaveDumpManager::DatabaseEntry {
  std::string name;
  std::filesystem::path path;
  std::string normalized_path;
  DumpFormat format = DumpFormat::kFst;
  uint64_t limit_bytes = 0;
  DbState state = DbState::kPending;
  bool include_memories = false;  ///< Orthogonal probe config flag (`-memories`).
  std::vector<sim::VcdDumpRule> rules;
  wavedb::FstWriter fst_writer;
  sim::VcdWriter vcd_writer;

  [[nodiscard]] bool IsWriterOpen() const noexcept {
    return (format == DumpFormat::kFst) ? fst_writer.IsOpen() : vcd_writer.IsOpen();
  }
  [[nodiscard]] bool EffectiveIncludeArrays() const noexcept {
    return include_memories || rules.empty();
  }
};

WaveDumpManager::WaveDumpManager(const ir::SimDesign& design, sim::PhaseHook* chained)
    : design_(design), chained_(chained) {}

WaveDumpManager::~WaveDumpManager() {
  Detach();
  const Status st = CloseAll();
  (void)st;
}

void WaveDumpManager::Attach(sim::Kernel& kernel) noexcept {
  if (kernel_ != nullptr && kernel_ != &kernel) {
    Detach();
  }
  sim::PhaseHook* prev = kernel.GetPhaseHook();
  if (prev == this) {
    kernel_ = &kernel;
    return;
  }
  chained_ = prev;
  kernel_ = &kernel;
  kernel.SetPhaseHook(this);
}

void WaveDumpManager::Detach() noexcept {
  if (kernel_ != nullptr) {
    if (kernel_->GetPhaseHook() == this) {
      kernel_->SetPhaseHook(chained_);
    }
    kernel_ = nullptr;
  }
}

void WaveDumpManager::RegisterExternalPath(const std::filesystem::path& path) {
  if (path.empty()) {
    return;
  }
  const std::string norm = NormalizeDumpPath(path);
  for (const auto& existing : external_paths_) {
    if (existing == norm) {
      return;
    }
  }
  external_paths_.push_back(norm);
}

bool WaveDumpManager::HasActivePath(const std::filesystem::path& path) const {
  if (path.empty()) {
    return false;
  }
  const std::string norm = NormalizeDumpPath(path);
  for (const auto& ext : external_paths_) {
    if (ext == norm) {
      return true;
    }
  }
  for (const auto& entry : entries_) {
    if (entry->state != DbState::kClosed && entry->normalized_path == norm) {
      return true;
    }
  }
  return false;
}

WaveDumpManager::DatabaseEntry* WaveDumpManager::ResolveEntry(std::string_view db_name) {
  const std::string_view target = db_name.empty() ? std::string_view(default_db_) : db_name;
  if (target.empty()) {
    return nullptr;
  }
  for (auto& e : entries_) {
    if (e->name == target) {
      return e.get();
    }
  }
  return nullptr;
}

Result<std::string> WaveDumpManager::OpenDatabase(std::string name, std::filesystem::path path,
                                                  DumpFormat format, bool make_default,
                                                  uint64_t limit_bytes) {
  const std::string raw_path = path.string();
  if (raw_path.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "waveform database requires a non-empty file path"));
  }
  if (raw_path.find('\0') != std::string::npos) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       "waveform database path contains embedded NUL byte"));
  }
  if (HasActivePath(path)) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("waveform file path '{}' is already active in another dump", raw_path)));
  }
  if (name.empty()) {
    bool collision = true;
    while (collision) {
      name = fmt::format("db{}", next_auto_id_++);
      collision = false;
      for (const auto& existing : entries_) {
        if (existing->state != DbState::kClosed && existing->name == name) {
          collision = true;
          break;
        }
      }
    }
  } else {
    for (const auto& existing : entries_) {
      if (existing->name == name && existing->state != DbState::kClosed) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption,
                        fmt::format("waveform database '{}' is already open", name)));
      }
    }
  }
  // Remove any previously closed entry with the same logical name so reopen works cleanly.
  std::erase_if(entries_, [&](const std::unique_ptr<DatabaseEntry>& e) {
    return e->name == name && e->state == DbState::kClosed;
  });

  auto entry = std::make_unique<DatabaseEntry>();
  entry->name = name;
  entry->normalized_path = NormalizeDumpPath(path);
  entry->path = std::move(path);
  entry->format = format;
  entry->limit_bytes = limit_bytes;
  entries_.push_back(std::move(entry));
  if (make_default || default_db_.empty()) {
    default_db_ = name;
  }
  return name;
}

Status WaveDumpManager::AddProbe(std::string_view db_name, std::string target, uint32_t depth,
                                 bool include_memories) {
  DatabaseEntry* entry = ResolveEntry(db_name);
  if (entry == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, db_name.empty()
                                       ? "no default waveform database open"
                                       : fmt::format("unknown waveform database '{}'", db_name)));
  }
  if (entry->state == DbState::kClosed) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, fmt::format("waveform database '{}' is closed", entry->name)));
  }
  if (entry->IsWriterOpen()) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("cannot add probe to waveform database '{}' after dumping has started",
                    entry->name)));
  }
  entry->rules.push_back(sim::VcdDumpRule{.depth = depth, .target = std::move(target)});
  if (include_memories) {
    entry->include_memories = true;
  }
  return OkStatus();
}

Status WaveDumpManager::OpenEntryNow(DatabaseEntry& entry, uint64_t current_time,
                                     const StateBuffer& state,
                                     const std::vector<Logic4>& init_vals) {
  if (entry.state == DbState::kClosed || entry.state == DbState::kStreaming ||
      entry.IsWriterOpen()) {
    return OkStatus();
  }
  const bool start_paused = (entry.state == DbState::kPaused);
  SVPP_RETURN_IF_ERROR(base::EnsureParentDir(entry.path));
  const bool include_arrays = entry.EffectiveIncludeArrays();
  if (entry.format == DumpFormat::kFst) {
    wavedb::FstDumpFilter filter;
    filter.timescale_exp = static_cast<int8_t>(design_.timescale.precision_exp);
    filter.dump_limit_bytes = entry.limit_bytes;
    filter.include_arrays = include_arrays;
    if (!entry.rules.empty()) {
      filter.depth = entry.rules[0].depth;
      filter.scope = entry.rules[0].target;
      for (size_t i = 1u; i < entry.rules.size(); ++i) {
        filter.extra_scopes.emplace_back(entry.rules[i].depth, entry.rules[i].target);
      }
    }
    SVPP_RETURN_IF_ERROR(entry.fst_writer.Open(entry.path, design_, filter));
    entry.fst_writer.WriteInitial(current_time, init_vals);
    if (include_arrays) {
      entry.fst_writer.WriteInitialArrays(current_time, design_, state);
    }
    if (start_paused) {
      entry.fst_writer.SetDumpingEnabled(false);
    }
  } else {
    entry.vcd_writer.SetIncludeMemories(include_arrays);
    entry.vcd_writer.SetDumpLimitBytes(entry.limit_bytes);
    SVPP_RETURN_IF_ERROR(entry.vcd_writer.Open(entry.path, design_, entry.rules));
    entry.vcd_writer.WriteInitial(current_time, init_vals);
    if (include_arrays) {
      entry.vcd_writer.WriteInitialArrays(design_, state);
    }
    if (start_paused) {
      entry.vcd_writer.SetDumpEnabled(false, current_time, &state);
    }
    if (entry.vcd_writer.HasError()) {
      entry.vcd_writer.Close();
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("VCD write error initializing '{}'", entry.path.string())));
    }
  }
  SetEntryState(entry, start_paused ? DbState::kPaused : DbState::kStreaming);
  return OkStatus();
}

void WaveDumpManager::SetEntryState(DatabaseEntry& entry, DbState next) noexcept {
  if (entry.state == DbState::kStreaming && streaming_count_ > 0u) {
    --streaming_count_;
  }
  entry.state = next;
  if (entry.state == DbState::kStreaming) {
    ++streaming_count_;
  }
}

void WaveDumpManager::ResyncFstEntry(DatabaseEntry& entry, uint64_t current_time,
                                     const StateBuffer& state) {
  for (uint32_t i = 0; i < design_.signals.size(); ++i) {
    const SignalId sid(i);
    if (const auto v = state.ReadEffective(sid); v.has_value()) {
      entry.fst_writer.RecordChange(current_time, sid, *v);
    }
  }
  if (entry.EffectiveIncludeArrays()) {
    for (uint32_t ai = 0; ai < design_.arrays.size(); ++ai) {
      const ArrayId aid(ai);
      const uint32_t total = design_.arrays[ai].total_elems;
      for (uint32_t k = 0; k < total; ++k) {
        if (const auto v = state.ReadArrayElem(aid, k); v.has_value()) {
          entry.fst_writer.RecordArrayChange(current_time, aid, k, *v);
        }
      }
    }
  }
}

Status WaveDumpManager::MaterializePending(uint64_t current_time, const StateBuffer& state) {
  std::optional<std::vector<Logic4>> snapshot;
  for (auto& entry : entries_) {
    if (entry->state == DbState::kClosed || entry->state == DbState::kStreaming ||
        entry->IsWriterOpen()) {
      continue;
    }
    if (!snapshot.has_value()) {
      snapshot = SnapshotAllSignals(design_, state);
    }
    SVPP_RETURN_IF_ERROR(OpenEntryNow(*entry, current_time, state, *snapshot));
  }
  return OkStatus();
}

void WaveDumpManager::ApplyEnabled(DatabaseEntry& entry, bool enabled, uint64_t current_time,
                                   const StateBuffer* state) {
  switch (entry.state) {
    case DbState::kClosed:
      return;
    case DbState::kPending:
      if (!enabled) {
        SetEntryState(entry, DbState::kPaused);
      }
      return;
    case DbState::kPaused:
      if (!enabled) {
        return;
      }
      if (!entry.IsWriterOpen()) {
        SetEntryState(entry, DbState::kPending);
        return;
      }
      if (entry.format == DumpFormat::kFst) {
        entry.fst_writer.SetDumpingEnabled(true);
        if (state != nullptr) {
          ResyncFstEntry(entry, current_time, *state);
        }
      } else {
        entry.vcd_writer.SetDumpEnabled(true, current_time, state);
      }
      SetEntryState(entry, DbState::kStreaming);
      return;
    case DbState::kStreaming:
      if (enabled) {
        return;
      }
      if (entry.format == DumpFormat::kFst) {
        entry.fst_writer.SetDumpingEnabled(false);
      } else {
        entry.vcd_writer.SetDumpEnabled(false, current_time, state);
      }
      SetEntryState(entry, DbState::kPaused);
      return;
  }
}

Status WaveDumpManager::SetEnabled(std::string_view db_name, bool enabled, uint64_t current_time,
                                   const StateBuffer* state) {
  if (db_name == "*") {
    for (auto& entry : entries_) {
      if (entry->state != DbState::kClosed) {
        ApplyEnabled(*entry, enabled, current_time, state);
      }
    }
    return OkStatus();
  }
  DatabaseEntry* entry = ResolveEntry(db_name);
  if (entry == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, db_name.empty()
                                       ? "no default waveform database open"
                                       : fmt::format("unknown waveform database '{}'", db_name)));
  }
  if (entry->state == DbState::kClosed) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, fmt::format("waveform database '{}' is closed", entry->name)));
  }
  ApplyEnabled(*entry, enabled, current_time, state);
  return OkStatus();
}

Status WaveDumpManager::FlushDatabase(std::string_view db_name) {
  auto flush_one = [](DatabaseEntry& entry) -> Status {
    if (entry.state == DbState::kClosed || !entry.IsWriterOpen()) {
      return OkStatus();
    }
    if (entry.format == DumpFormat::kFst) {
      return entry.fst_writer.Flush();
    }
    entry.vcd_writer.Flush();
    if (entry.vcd_writer.HasError()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("VCD flush failed for '{}'", entry.path.string())));
    }
    return OkStatus();
  };

  if (db_name == "*") {
    for (auto& entry : entries_) {
      SVPP_RETURN_IF_ERROR(flush_one(*entry));
    }
    return OkStatus();
  }
  DatabaseEntry* entry = ResolveEntry(db_name);
  if (entry == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, db_name.empty()
                                       ? "no default waveform database open"
                                       : fmt::format("unknown waveform database '{}'", db_name)));
  }
  if (entry->state == DbState::kClosed) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, fmt::format("waveform database '{}' is closed", entry->name)));
  }
  return flush_one(*entry);
}

Status WaveDumpManager::CloseDatabase(std::string_view db_name) {
  DatabaseEntry* entry = ResolveEntry(db_name);
  if (entry == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, db_name.empty()
                                       ? "no default waveform database open"
                                       : fmt::format("unknown waveform database '{}'", db_name)));
  }
  if (entry->state == DbState::kClosed) {
    return OkStatus();
  }
  Status st = OkStatus();
  if (entry->IsWriterOpen()) {
    if (entry->format == DumpFormat::kFst) {
      st = entry->fst_writer.Close();
    } else {
      entry->vcd_writer.Close();
      if (entry->vcd_writer.HasError()) {
        st = std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("VCD close failed for '{}'", entry->path.string())));
      }
    }
  }
  SetEntryState(*entry, DbState::kClosed);
  if (default_db_ == entry->name) {
    default_db_.clear();
    for (const auto& other : entries_) {
      if (other->state != DbState::kClosed) {
        default_db_ = other->name;
        break;
      }
    }
  }
  return st;
}

Status WaveDumpManager::CloseAll() {
  Status first_err = OkStatus();
  for (auto& entry : entries_) {
    if (entry->state == DbState::kClosed) {
      continue;
    }
    if (entry->IsWriterOpen()) {
      if (entry->format == DumpFormat::kFst) {
        if (Status st = entry->fst_writer.Close(); !st.has_value() && first_err.has_value()) {
          first_err = std::move(st);
        }
      } else {
        entry->vcd_writer.Close();
        if (entry->vcd_writer.HasError() && first_err.has_value()) {
          first_err = std::unexpected(Error::Make(
              ErrorCode::kIo, fmt::format("VCD close failed for '{}'", entry->path.string())));
        }
      }
    }
    SetEntryState(*entry, DbState::kClosed);
  }
  default_db_.clear();
  return first_err;
}

std::vector<DumpDatabaseInfo> WaveDumpManager::ListDatabases() const {
  std::vector<DumpDatabaseInfo> out;
  out.reserve(entries_.size());
  for (const auto& e : entries_) {
    if (e->state == DbState::kClosed) {
      continue;
    }
    DumpDatabaseInfo info;
    info.name = e->name;
    info.path = e->path;
    info.format = e->format;
    info.state = e->state;
    info.is_default = (e->name == default_db_);
    info.opened = e->IsWriterOpen();
    info.enabled = (e->state == DbState::kPending || e->state == DbState::kStreaming);
    info.probe_count = e->rules.size();
    if (info.opened) {
      info.bytes_written = (e->format == DumpFormat::kFst) ? e->fst_writer.BytesWritten()
                                                           : e->vcd_writer.BytesWritten();
    }
    out.push_back(std::move(info));
  }
  return out;
}

std::string WaveDumpManager::DefaultDatabaseName() const {
  return default_db_;
}

void WaveDumpManager::OnValueChange(uint64_t time, uint32_t delta, SignalId sig,
                                    const Logic4& value, ProcessId driver) {
  for (auto& entry : entries_) {
    if (entry->state != DbState::kStreaming) {
      continue;
    }
    if (entry->format == DumpFormat::kFst) {
      entry->fst_writer.RecordChange(time, sig, value);
    } else {
      entry->vcd_writer.RecordChange(time, sig, value);
    }
  }
  if (chained_ != nullptr) {
    chained_->OnValueChange(time, delta, sig, value, driver);
  }
}

void WaveDumpManager::OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr,
                                         uint32_t linear_idx, const Logic4& value,
                                         ProcessId driver) {
  for (auto& entry : entries_) {
    if (entry->state != DbState::kStreaming || !entry->EffectiveIncludeArrays()) {
      continue;
    }
    if (entry->format == DumpFormat::kFst) {
      entry->fst_writer.RecordArrayChange(time, arr, linear_idx, value);
    } else {
      entry->vcd_writer.RecordArrayChange(time, arr, linear_idx, value);
    }
  }
  if (chained_ != nullptr) {
    chained_->OnArrayValueChange(time, delta, arr, linear_idx, value, driver);
  }
}

void WaveDumpManager::OnBranchDecision(const sim::BranchDecision& decision) {
  if (chained_ != nullptr) {
    chained_->OnBranchDecision(decision);
  }
}

void WaveDumpManager::OnAssertionEvent(const sim::AssertionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnAssertionEvent(event);
  }
}

void WaveDumpManager::OnIllegalBinHit(const sim::IllegalBinHit& hit) {
  if (chained_ != nullptr) {
    chained_->OnIllegalBinHit(hit);
  }
}

void WaveDumpManager::OnPowerDomainEvent(const sim::PowerDomainEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnPowerDomainEvent(event);
  }
}

void WaveDumpManager::OnPstTransitionEvent(const sim::PstTransitionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnPstTransitionEvent(event);
  }
}

void WaveDumpManager::OnDumpControl(const sim::DumpControlEvent& event) {
  for (auto& entry : entries_) {
    if (entry->state == DbState::kClosed) {
      continue;
    }
    switch (event.kind) {
      case sim::DumpControlEvent::Kind::kDumpOff:
        ApplyEnabled(*entry, false, event.time, nullptr);
        break;
      case sim::DumpControlEvent::Kind::kDumpOn: {
        const StateBuffer* st = (kernel_ != nullptr) ? &kernel_->State() : nullptr;
        ApplyEnabled(*entry, true, event.time, st);
        break;
      }
      case sim::DumpControlEvent::Kind::kDumpLimit:
        entry->limit_bytes = event.limit_bytes;
        if (entry->IsWriterOpen()) {
          if (entry->format == DumpFormat::kFst) {
            entry->fst_writer.SetDumpLimitBytes(event.limit_bytes);
          } else {
            entry->vcd_writer.SetDumpLimitBytes(event.limit_bytes);
          }
        }
        break;
      case sim::DumpControlEvent::Kind::kDumpFlush:
        if (entry->IsWriterOpen()) {
          if (entry->format == DumpFormat::kFst) {
            const Status st = entry->fst_writer.Flush();
            (void)st;
          } else {
            entry->vcd_writer.Flush();
          }
        }
        break;
      case sim::DumpControlEvent::Kind::kDumpAll:
        if (entry->IsWriterOpen() && entry->state == DbState::kStreaming && kernel_ != nullptr) {
          if (entry->format == DumpFormat::kFst) {
            ResyncFstEntry(*entry, event.time, kernel_->State());
          } else {
            entry->vcd_writer.DumpAll(event.time, kernel_->State());
          }
        }
        break;
      case sim::DumpControlEvent::Kind::kDumpFile:
      case sim::DumpControlEvent::Kind::kDumpVars:
        break;
    }
  }
  if (chained_ != nullptr) {
    chained_->OnDumpControl(event);
  }
}

void WaveDumpManager::OnTransactionEvent(const sim::TransactionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnTransactionEvent(event);
  }
}

void WaveDumpManager::OnPostponed(uint64_t time, const StateBuffer& state) {
  if (chained_ != nullptr) {
    chained_->OnPostponed(time, state);
  }
}

}  // namespace svpp::control
