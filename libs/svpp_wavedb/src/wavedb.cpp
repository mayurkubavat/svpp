// =============================================================================
// libs/svpp_wavedb/src/wavedb.cpp — WaveDb Core Storage & Recording
// =============================================================================
//
// @file wavedb.cpp
// @brief Implements `WaveDb` signal/array/process storage, memory-budgeted
//        transition/branch/assertion/power/transaction recording, binary-search
//        queries, `MatchGlob`, and `WaveDbRecorder`.
//
// Invariants:
//   - `ClearProcessMetadata()` clears both `writers_of_signal_` and
//     `readers_of_signal_`; `AddStaticProcessMeta()` populates both.
//   - `RecordTransactionEvent()` enforces `TryAccountBytes()` so memory caps
//     (`--max-wave-mb`) bound transaction growth.
//   - `FormatArrayElementSuffix()` and `CollectSortedTimedEvents()` are shared
//     with `wavedb_vcd.cpp`, `fst_writer.cpp`, and `fst_recorder.cpp`.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "wavedb_internal.hpp"

namespace svpp::wavedb {

namespace detail {

std::string FormatSvValue(const Logic4& v) {
  return v.FormatCompactSv();
}

void AnalyzeXz(const Logic4& v, bool& has_x, bool& has_z, uint32_t& count,
               std::vector<uint32_t>& bits, size_t max_bits) {
  has_x = false;
  has_z = false;
  count = 0;
  bits.clear();
  for (uint32_t i = 0; i < v.Width(); ++i) {
    const Bit4 b = v.Bit(i);
    if (b == Bit4::kX || b == Bit4::kZ) {
      if (b == Bit4::kX) {
        has_x = true;
      } else {
        has_z = true;
      }
      ++count;
      if (bits.size() < max_bits) {
        bits.push_back(i);
      }
    }
  }
}

std::string FormatLoc(const ir::SimDesign& design, SourceLoc loc) {
  if (!loc.IsKnown()) {
    return {};
  }
  const uint32_t eff_file = loc.HasExpansion() ? loc.expansion_file : loc.file;
  const uint32_t eff_line = loc.HasExpansion() ? loc.expansion_line : loc.line;
  if (eff_file >= 1u && (eff_file - 1u) < design.files.size()) {
    return fmt::format("{}:{}", design.files[eff_file - 1u].path, eff_line);
  }
  return fmt::format("file{}:{}", eff_file, eff_line);
}

std::string FormatArrayElementSuffix(const ir::SimArray& arr, uint32_t linear_idx) {
  if (arr.dims.empty()) {
    return fmt::format("[{}]", linear_idx);
  }
  std::vector<int32_t> idxs(arr.dims.size(), 0);
  uint32_t rem = linear_idx;
  for (size_t d = arr.dims.size(); d-- > 0u;) {
    const uint32_t cnt = std::max<uint32_t>(1u, arr.dims[d].count);
    const uint32_t off = rem % cnt;
    rem /= cnt;
    idxs[d] = (arr.dims[d].left <= arr.dims[d].right)
                  ? (arr.dims[d].left + static_cast<int32_t>(off))
                  : (arr.dims[d].left - static_cast<int32_t>(off));
  }
  std::string suffix;
  for (int32_t idx : idxs) {
    suffix += fmt::format("[{}]", idx);
  }
  return suffix;
}

std::vector<TimedEvent> CollectSortedTimedEvents(const std::vector<WaveSignalRecord>& signals,
                                                 const FstDumpFilter& filter) {
  std::vector<TimedEvent> events;
  for (size_t i = 0; i < signals.size(); ++i) {
    if (signals[i].ip_protected_hidden || !MatchesDumpFilter(signals[i].path, filter)) {
      continue;
    }
    for (size_t k = 0; k < signals[i].transitions.size(); ++k) {
      events.push_back(TimedEvent{
          .time = signals[i].transitions[k].time,
          .delta = signals[i].transitions[k].delta,
          .sig_idx = static_cast<uint32_t>(i),
          .tx_idx = k,
      });
    }
  }
  std::ranges::sort(events, [](const TimedEvent& a, const TimedEvent& b) {
    if (a.time != b.time) {
      return a.time < b.time;
    }
    if (a.delta != b.delta) {
      return a.delta < b.delta;
    }
    if (a.sig_idx != b.sig_idx) {
      return a.sig_idx < b.sig_idx;
    }
    return a.tx_idx < b.tx_idx;
  });
  return events;
}

void InsertSignalIntoTree(HierNode& root, std::string_view full_path, uint32_t width, bool is_wire,
                          uint32_t orig_index, bool is_real, std::optional<uint32_t> enum_handle,
                          std::vector<WaveStructField> packed_struct_fields) {
  HierNode* cur = &root;
  size_t pos = 0;
  while (true) {
    const size_t dot = full_path.find('.', pos);
    if (dot == std::string_view::npos) {
      cur->vars.push_back(HierNode::VarEntry{
          .leaf_name = std::string(full_path.substr(pos)),
          .width = std::max<uint32_t>(1u, is_real ? 64u : width),
          .is_wire = is_wire,
          .is_real = is_real,
          .orig_index = orig_index,
          .enum_handle = enum_handle,
          .packed_struct_fields = std::move(packed_struct_fields),
      });
      return;
    }
    const std::string seg(full_path.substr(pos, dot - pos));
    auto it = cur->child_index.find(seg);
    if (it == cur->child_index.end()) {
      const size_t idx = cur->children.size();
      auto node = std::make_unique<HierNode>();
      node->name = seg;
      cur->child_index.emplace(seg, idx);
      cur->children.push_back(std::move(node));
      cur = cur->children.back().get();
    } else {
      cur = cur->children[it->second].get();
    }
    pos = dot + 1u;
  }
}

}  // namespace detail

bool MatchGlob(std::string_view pattern, std::string_view text) noexcept {
  size_t p = 0;
  size_t t = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star_p = p++;
      star_t = t;
    } else if (star_p != std::string_view::npos) {
      p = star_p + 1;
      t = ++star_t;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') {
    ++p;
  }
  return p == pattern.size();
}

bool WaveDb::TryAccountBytes(uint64_t delta_bytes) noexcept {
  if (memory_cap_bytes_ > 0u) {
    if (delta_bytes > memory_cap_bytes_ || estimated_bytes_ > (memory_cap_bytes_ - delta_bytes)) {
      truncated_ = true;
      return false;
    }
  }
  estimated_bytes_ += delta_bytes;
  return true;
}

WaveDbStats WaveDb::Stats() const noexcept {
  return WaveDbStats{
      .signal_count = signals_.size(),
      .total_transitions = TotalTransitions(),
      .estimated_bytes = estimated_bytes_,
      .memory_cap_bytes = memory_cap_bytes_,
      .truncated = truncated_,
      .dropped_transitions = dropped_transitions_,
      .dropped_branches = dropped_branches_,
      .dropped_events = dropped_events_,
  };
}

void WaveDb::RegisterDesign(const ir::SimDesign& design) {
  signals_.clear();
  by_path_.clear();
  array_elem_signals_.clear();
  process_meta_.clear();
  writers_of_signal_.clear();
  readers_of_signal_.clear();
  source_files_.clear();
  branches_by_proc_.clear();
  assertions_.clear();
  illegal_bin_hits_.clear();
  power_events_.clear();
  pst_transitions_.clear();
  transactions_.clear();
  enum_tables_ = detail::BuildWaveEnumTablesFromDesign(design);
  max_time_ = 0;
  estimated_bytes_ = 0;
  truncated_ = false;
  dropped_transitions_ = 0;
  dropped_branches_ = 0;
  dropped_events_ = 0;
  timescale_exp_ = static_cast<int8_t>(design.timescale.precision_exp);
  timeunit_exp_ = static_cast<int8_t>(design.timescale.unit_exp);

  source_files_.reserve(design.files.size());
  for (const ir::SourceFileInfo& f : design.files) {
    source_files_.push_back(f.ip_protected ? "<protected>" : f.path);
  }

  signals_.reserve(design.signals.size());
  writers_of_signal_.resize(design.signals.size());
  readers_of_signal_.resize(design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    const bool wave_hidden = !design.IsSignalWaveformAllowed(s.id);
    const bool dbg_hidden = !design.IsSignalDebugAllowed(s.id);
    const std::optional<uint32_t> etbl =
        (s.enum_id.has_value() && *s.enum_id < enum_tables_.size()) ? s.enum_id : std::nullopt;
    signals_.push_back(WaveSignalRecord{
        .id = s.id,
        .path = s.full_path,
        .width = s.width,
        .is_signed = s.is_signed,
        .is_real = s.is_real,
        .ip_protected_hidden = wave_hidden,
        .ip_debug_hidden = dbg_hidden,
        .enum_table_idx = etbl,
        .packed_struct_fields = detail::BuildWaveStructFields(s),
        .transitions = {},
    });
    by_path_.emplace(s.full_path, s.id);
  }
  for (const ir::SimSignalAlias& alias : design.signal_aliases) {
    if (alias.ip_protected || !alias.target.IsValid() ||
        alias.target.Index() >= design.signals.size() ||
        !design.IsSignalWaveformAllowed(alias.target)) {
      continue;
    }
    by_path_.try_emplace(alias.full_path, alias.target);
  }

  // Register multidimensional unpacked array elements for waveform capture (bounded by
  // `max_array_elems_`, default 65536; 0 = unlimited).
  array_elem_signals_.resize(design.arrays.size());
  for (size_t ai = 0; ai < design.arrays.size(); ++ai) {
    const ir::SimArray& a = design.arrays[ai];
    if (!design.IsArrayWaveformAllowed(a.id) || a.total_elems == 0u ||
        (max_array_elems_ > 0u && a.total_elems > max_array_elems_)) {
      continue;
    }
    array_elem_signals_[ai].reserve(a.total_elems);
    for (uint32_t k = 0; k < a.total_elems; ++k) {
      const std::string suffix = detail::FormatArrayElementSuffix(a, k);
      const SignalId eid = AddSignal(a.full_path + suffix, a.elem_width, a.elem_signed, false);
      array_elem_signals_[ai].push_back(eid);
    }
  }
  writers_of_signal_.resize(signals_.size());
  readers_of_signal_.resize(signals_.size());

  process_meta_.reserve(design.processes.size());
  for (const ir::SimProcess& p : design.processes) {
    const bool proc_hidden = !design.IsScopeDebugAllowed(p.scope);
    process_meta_.push_back(ProcessMeta{
        .source_loc = proc_hidden ? "<protected>" : detail::FormatLoc(design, p.loc),
        .read_signals = p.read_signals,
        .write_signals = p.write_signals,
    });
    for (SignalId w : p.write_signals) {
      if (w.Index() < writers_of_signal_.size()) {
        writers_of_signal_[w.Index()].push_back(p.id);
      }
    }
    for (SignalId r : p.read_signals) {
      if (r.Index() < readers_of_signal_.size()) {
        readers_of_signal_[r.Index()].push_back(p.id);
      }
    }
  }
}

void WaveDb::ClearProcessMetadata() noexcept {
  process_meta_.clear();
  for (auto& writers : writers_of_signal_) {
    writers.clear();
  }
  for (auto& readers : readers_of_signal_) {
    readers.clear();
  }
  writers_of_signal_.resize(signals_.size());
  readers_of_signal_.resize(signals_.size());
}

bool WaveDb::AddStaticProcessMeta(std::string source_loc,
                                  const std::vector<std::string>& read_paths,
                                  const std::vector<std::string>& write_paths) {
  if (writers_of_signal_.size() < signals_.size()) {
    writers_of_signal_.resize(signals_.size());
  }
  if (readers_of_signal_.size() < signals_.size()) {
    readers_of_signal_.resize(signals_.size());
  }
  std::vector<SignalId> writes;
  writes.reserve(write_paths.size());
  for (const std::string& wp : write_paths) {
    if (const auto sid = FindSignal(wp); sid.has_value()) {
      if (std::ranges::find(writes, *sid) == writes.end()) {
        writes.push_back(*sid);
      }
    }
  }
  if (writes.empty()) {
    return false;
  }
  std::vector<SignalId> reads;
  reads.reserve(read_paths.size());
  for (const std::string& rp : read_paths) {
    if (const auto sid = FindSignal(rp); sid.has_value()) {
      if (std::ranges::find(reads, *sid) == reads.end()) {
        reads.push_back(*sid);
      }
    }
  }
  const ProcessId pid(static_cast<uint32_t>(process_meta_.size()));
  for (SignalId w : writes) {
    if (w.Index() < writers_of_signal_.size()) {
      auto& vec = writers_of_signal_[w.Index()];
      if (std::ranges::find(vec, pid) == vec.end()) {
        vec.push_back(pid);
      }
    }
  }
  for (SignalId r : reads) {
    if (r.Index() < readers_of_signal_.size()) {
      auto& vec = readers_of_signal_[r.Index()];
      if (std::ranges::find(vec, pid) == vec.end()) {
        vec.push_back(pid);
      }
    }
  }
  process_meta_.push_back(ProcessMeta{
      .source_loc = std::move(source_loc),
      .read_signals = std::move(reads),
      .write_signals = std::move(writes),
  });
  return true;
}

SignalId WaveDb::AddSignal(std::string path, uint32_t width, bool is_signed, bool is_real) {
  if (const auto it = by_path_.find(path); it != by_path_.end()) {
    return it->second;
  }
  const SignalId id(static_cast<uint32_t>(signals_.size()));
  by_path_.emplace(path, id);
  signals_.push_back(WaveSignalRecord{
      .id = id,
      .path = std::move(path),
      .width = std::max<uint32_t>(1, is_real ? 64u : width),
      .is_signed = is_signed,
      .is_real = is_real,
      .transitions = {},
  });
  writers_of_signal_.resize(signals_.size());
  readers_of_signal_.resize(signals_.size());
  return id;
}

void WaveDb::RecordTransition(SignalId sig, uint64_t time, uint32_t delta, const Logic4& value,
                              ProcessId driver, bool forced) {
  if (!sig.IsValid() || sig.Index() >= signals_.size()) {
    return;
  }
  if (signals_[sig.Index()].ip_protected_hidden) {
    return;
  }
  max_time_ = std::max(max_time_, time);
  auto& tx = signals_[sig.Index()].transitions;
  if (!tx.empty() && tx.back().time == time && tx.back().delta == delta) {
    tx.back().value = value;
    tx.back().driver = driver;
    tx.back().forced = forced;
    return;
  }
  uint64_t cost = sizeof(WaveTransition);
  if (value.Width() > 64u) {
    cost += ((static_cast<uint64_t>(value.Width()) + 63u) / 64u) * 16u;
  }
  if (!TryAccountBytes(cost)) {
    ++dropped_transitions_;
    return;
  }
  tx.push_back(WaveTransition{
      .time = time,
      .delta = delta,
      .value = value,
      .driver = driver,
      .forced = forced,
  });
}

void WaveDb::RecordBranchDecision(const sim::BranchDecision& decision) {
  if (!decision.process.IsValid()) {
    return;
  }
  max_time_ = std::max(max_time_, decision.time);
  std::string loc_str;
  if (decision.loc.IsKnown()) {
    if (decision.loc.file >= 1u && (decision.loc.file - 1u) < source_files_.size()) {
      loc_str = fmt::format("{}:{}", source_files_[decision.loc.file - 1u], decision.loc.line);
    } else {
      loc_str = fmt::format("file{}:{}", decision.loc.file, decision.loc.line);
    }
  }
  const uint64_t cost = sizeof(BranchProvenance) + loc_str.size() + decision.kind.size() +
                        decision.condition.size() + decision.evaluated.size();
  if (!TryAccountBytes(cost)) {
    ++dropped_branches_;
    return;
  }
  branches_by_proc_[decision.process.raw].push_back(BranchProvenance{
      .loc = std::move(loc_str),
      .line = decision.loc.line,
      .col = decision.loc.column,
      .kind = decision.kind,
      .condition = decision.condition,
      .evaluated = decision.evaluated,
      .taken = decision.taken,
      .arm_index = decision.arm_index,
      .time = decision.time,
      .delta = decision.delta,
  });
}

void WaveDb::RecordAssertionEvent(const sim::AssertionEvent& event) {
  max_time_ = std::max(max_time_, event.time);
  std::string loc_str;
  if (event.loc.IsKnown()) {
    if (event.loc.file >= 1u && (event.loc.file - 1u) < source_files_.size()) {
      loc_str = fmt::format("{}:{}", source_files_[event.loc.file - 1u], event.loc.line);
    } else {
      loc_str = fmt::format("file{}:{}", event.loc.file, event.loc.line);
    }
  }
  const uint64_t cost = sizeof(AssertionRecord) + event.label.size() + event.kind.size() +
                        loc_str.size() + event.message.size();
  if (!TryAccountBytes(cost)) {
    ++dropped_events_;
    return;
  }
  const char* ostr = "pass";
  switch (event.outcome) {
    case sim::AssertionOutcome::kPass:
      ostr = "pass";
      break;
    case sim::AssertionOutcome::kFail:
      ostr = "fail";
      break;
    case sim::AssertionOutcome::kVacuous:
      ostr = "vacuous";
      break;
    case sim::AssertionOutcome::kCover:
      ostr = "cover";
      break;
    case sim::AssertionOutcome::kDisabled:
      ostr = "disabled";
      break;
  }
  assertions_.push_back(AssertionRecord{
      .time = event.time,
      .cycle = event.cycle,
      .label = event.label,
      .kind = event.kind,
      .outcome = ostr,
      .is_concurrent = event.is_concurrent,
      .source_loc = std::move(loc_str),
      .message = event.message,
  });
}

std::vector<BranchProvenance> WaveDb::BranchesForProcessAt(ProcessId proc, uint64_t time) const {
  std::vector<BranchProvenance> out;
  if (!proc.IsValid()) {
    return out;
  }
  const auto it = branches_by_proc_.find(proc.raw);
  if (it == branches_by_proc_.end() || it->second.empty()) {
    return out;
  }
  const auto& all = it->second;
  std::optional<uint64_t> target_t;
  for (const BranchProvenance& br : std::views::reverse(all)) {
    if (br.time <= time) {
      target_t = br.time;
      break;
    }
  }
  if (!target_t.has_value()) {
    return out;
  }
  for (const BranchProvenance& br : all) {
    if (br.time == *target_t) {
      out.push_back(br);
      if (out.size() >= 8u) {
        break;
      }
    }
  }
  return out;
}

std::optional<SignalId> WaveDb::FindSignal(std::string_view path) const {
  if (const auto it = by_path_.find(std::string(path)); it != by_path_.end()) {
    return it->second;
  }
  return std::nullopt;
}

std::optional<WaveTransition> WaveDb::ValueAt(SignalId sig, uint64_t time) const {
  if (!sig.IsValid() || sig.Index() >= signals_.size()) {
    return std::nullopt;
  }
  const auto& tx = signals_[sig.Index()].transitions;
  if (tx.empty()) {
    return std::nullopt;
  }
  const auto it =
      std::ranges::upper_bound(tx, time, {}, [](const WaveTransition& w) { return w.time; });
  if (it == tx.begin()) {
    return std::nullopt;
  }
  return *(it - 1);
}

std::optional<WaveTransition> WaveDb::ValueAtPath(std::string_view path, uint64_t time) const {
  const auto sid = FindSignal(path);
  return sid.has_value() ? ValueAt(*sid, time) : std::nullopt;
}

std::vector<DeltaTransitionEntry> WaveDb::TransitionsAtTime(
    uint64_t time, const std::vector<std::string>& filter_signals, size_t max_entries) const {
  std::vector<DeltaTransitionEntry> out;
  auto collect_signal = [&](const WaveSignalRecord& rec) {
    const auto& tx = rec.transitions;
    if (tx.empty()) {
      return;
    }
    auto it =
        std::ranges::lower_bound(tx, time, {}, [](const WaveTransition& w) { return w.time; });
    for (; it != tx.end() && it->time == time; ++it) {
      std::string loc;
      if (it->driver.IsValid() && it->driver.Index() < process_meta_.size()) {
        loc = process_meta_[it->driver.Index()].source_loc;
      }
      const std::string val_str = it->value.FormatCompactSv();
      out.push_back(DeltaTransitionEntry{
          .path = rec.path,
          .width = rec.width,
          .time = it->time,
          .delta = it->delta,
          .value = val_str,
          .hex = val_str,
          .has_x = it->value.HasX(),
          .has_z = it->value.HasZ(),
          .forced = it->forced,
          .source_loc = std::move(loc),
      });
    }
  };

  if (!filter_signals.empty()) {
    for (const std::string& p : filter_signals) {
      if (const auto sid = FindSignal(p); sid.has_value() && sid->Index() < signals_.size()) {
        collect_signal(signals_[sid->Index()]);
      }
    }
  } else {
    for (const WaveSignalRecord& rec : signals_) {
      collect_signal(rec);
    }
  }

  std::ranges::sort(out, [](const DeltaTransitionEntry& a, const DeltaTransitionEntry& b) {
    if (a.delta != b.delta) {
      return a.delta < b.delta;
    }
    return a.path < b.path;
  });
  if (out.size() > max_entries) {
    out.resize(max_entries);
  }
  return out;
}

size_t WaveDb::TotalTransitions() const noexcept {
  size_t total = 0;
  for (const WaveSignalRecord& s : signals_) {
    total += s.transitions.size();
  }
  return total;
}

WaveDbRecorder::WaveDbRecorder(WaveDb& db, const ir::SimDesign& design) : db_(db), design_(design) {
  db_.RegisterDesign(design_);
}

void WaveDbRecorder::CaptureInitial(const StateBuffer& state) {
  for (const ir::SimSignal& s : design_.signals) {
    if (const auto v = state.ReadEffective(s.id); v.has_value()) {
      db_.RecordTransition(s.id, 0, 0, *v, ProcessId::Invalid(), state.IsForced(s.id));
    }
  }
  const uint32_t max_elems = db_.MaxArrayElems();
  for (size_t ai = 0; ai < design_.arrays.size(); ++ai) {
    const ir::SimArray& a = design_.arrays[ai];
    if (!design_.IsArrayWaveformAllowed(a.id) || (max_elems > 0u && a.total_elems > max_elems)) {
      continue;
    }
    for (uint32_t k = 0; k < a.total_elems; ++k) {
      if (const auto v = state.ReadArrayElem(a.id, k); v.has_value()) {
        db_.RecordArrayTransition(a.id, k, 0, 0, *v, ProcessId::Invalid());
      }
    }
  }
}

void WaveDbRecorder::OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                                   ProcessId driver) {
  db_.RecordTransition(sig, time, delta, value, driver, false);
}

void WaveDbRecorder::OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr,
                                        uint32_t linear_idx, const Logic4& value,
                                        ProcessId driver) {
  db_.RecordArrayTransition(arr, linear_idx, time, delta, value, driver);
}

void WaveDbRecorder::OnTransactionEvent(const sim::TransactionEvent& event) {
  db_.RecordTransactionEvent(event);
}

void WaveDb::RecordArrayTransition(ArrayId arr, uint32_t linear_idx, uint64_t time, uint32_t delta,
                                   const Logic4& value, ProcessId driver) {
  if (!arr.IsValid() || arr.Index() >= array_elem_signals_.size() ||
      linear_idx >= array_elem_signals_[arr.Index()].size()) {
    return;
  }
  RecordTransition(array_elem_signals_[arr.Index()][linear_idx], time, delta, value, driver, false);
}

void WaveDb::RecordTransactionEvent(const sim::TransactionEvent& event) {
  max_time_ = std::max(max_time_, event.time);
  if (event.is_begin) {
    uint64_t cost =
        sizeof(TransactionRecord) + event.stream.size() + event.label.size() + event.status.size();
    for (const auto& [k, v] : event.attributes) {
      cost += sizeof(std::pair<std::string, std::string>) + k.size() + v.size();
    }
    if (!TryAccountBytes(cost)) {
      ++dropped_events_;
      return;
    }
    transactions_.push_back(TransactionRecord{
        .id = event.id,
        .stream = event.stream,
        .label = event.label,
        .start_time = event.time,
        .end_time = event.time,
        .active = true,
        .status = event.status.empty() ? "active" : event.status,
        .parent_id = event.parent_id,
        .attributes = event.attributes,
    });
    return;
  }
  for (TransactionRecord& tr : std::views::reverse(transactions_)) {
    if (tr.id == event.id) {
      tr.end_time = event.time;
      tr.active = false;
      tr.status = event.status.empty() ? "ok" : event.status;
      return;
    }
  }
}

std::vector<TransactionRecord> WaveDb::TransactionsInWindow(std::string_view stream_glob,
                                                            uint64_t t_start,
                                                            uint64_t t_end) const {
  std::vector<TransactionRecord> out;
  for (const TransactionRecord& tr : transactions_) {
    if (!MatchGlob(stream_glob, tr.stream)) {
      continue;
    }
    const uint64_t tr_end = tr.active ? max_time_ : tr.end_time;
    if (tr_end >= t_start && tr.start_time <= t_end) {
      out.push_back(tr);
    }
  }
  return out;
}

void WaveDbRecorder::OnBranchDecision(const sim::BranchDecision& decision) {
  db_.RecordBranchDecision(decision);
}

void WaveDbRecorder::OnAssertionEvent(const sim::AssertionEvent& event) {
  db_.RecordAssertionEvent(event);
}

void WaveDb::RecordIllegalBinHit(const sim::IllegalBinHit& hit) {
  const uint64_t cost = sizeof(sim::IllegalBinHit) + hit.covergroup.size() + hit.coverpoint.size() +
                        hit.bin_name.size();
  if (!TryAccountBytes(cost)) {
    ++dropped_events_;
    return;
  }
  illegal_bin_hits_.push_back(hit);
}

void WaveDb::RecordPowerDomainEvent(const sim::PowerDomainEvent& event) {
  max_time_ = std::max(max_time_, event.time);
  const uint64_t cost = sizeof(sim::PowerDomainEvent) + event.domain.size() + event.detail.size() +
                        event.affected_signals.size() * sizeof(SignalId);
  if (!TryAccountBytes(cost)) {
    ++dropped_events_;
    return;
  }
  power_events_.push_back(event);
}

void WaveDb::RecordPstTransitionEvent(const sim::PstTransitionEvent& event) {
  max_time_ = std::max(max_time_, event.time);
  const uint64_t cost = sizeof(sim::PstTransitionEvent) + event.pst_name.size() +
                        event.from_state.size() + event.to_state.size();
  if (!TryAccountBytes(cost)) {
    ++dropped_events_;
    return;
  }
  pst_transitions_.push_back(event);
}

void WaveDbRecorder::OnIllegalBinHit(const sim::IllegalBinHit& hit) noexcept {
  db_.RecordIllegalBinHit(hit);
}

void WaveDbRecorder::OnPowerDomainEvent(const sim::PowerDomainEvent& event) {
  db_.RecordPowerDomainEvent(event);
}

void WaveDbRecorder::OnPstTransitionEvent(const sim::PstTransitionEvent& event) {
  db_.RecordPstTransitionEvent(event);
}

}  // namespace svpp::wavedb
