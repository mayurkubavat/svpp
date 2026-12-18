#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <queue>
#include <ranges>
#include <set>
#include <sstream>
#include <unordered_set>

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

}  // namespace detail

namespace {

std::string SerializePacket(const EvidencePacket& pkt, uint32_t stage, bool truncated) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_strncpy(doc, root, "schema", kEvidenceSchemaV1.data(),
                             kEvidenceSchemaV1.size());
  const std::string_view kname = EvidenceKindName(pkt.kind);
  yyjson_mut_obj_add_strncpy(doc, root, "kind", kname.data(), kname.size());
  yyjson_mut_obj_add_uint(doc, root, "query_time", pkt.query_time);
  yyjson_mut_obj_add_strncpy(doc, root, "query", pkt.query.data(), pkt.query.size());
  yyjson_mut_obj_add_strncpy(doc, root, "summary", pkt.summary.data(), pkt.summary.size());
  yyjson_mut_obj_add_bool(doc, root, "truncated", truncated || pkt.truncated);
  if (pkt.wavedb_truncated) {
    yyjson_mut_obj_add_bool(doc, root, "wavedb_truncated", true);
    yyjson_mut_obj_add_uint(doc, root, "wavedb_dropped_transitions",
                            pkt.wavedb_dropped_transitions);
  }
  yyjson_mut_obj_add_uint(doc, root, "compaction_stage", stage);

  if (pkt.kind == EvidenceKind::kInspectState) {
    yyjson_mut_obj_add_uint(doc, root, "total_matched", pkt.total_matched);
    const size_t cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 16u : pkt.signals.size());
    const size_t n = std::min(pkt.signals.size(), cap);
    yyjson_mut_obj_add_uint(doc, root, "returned", n);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < n; ++i) {
      const InspectSignalEntry& e = pkt.signals[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "path", e.path.data(), e.path.size());
      yyjson_mut_obj_add_uint(doc, obj, "width", e.width);
      yyjson_mut_obj_add_strncpy(doc, obj, "value", e.value.data(), e.value.size());
      if (e.hex.has_value() && stage < 3u) {
        yyjson_mut_obj_add_strncpy(doc, obj, "hex", e.hex->data(), e.hex->size());
      }
      yyjson_mut_obj_add_bool(doc, obj, "has_x", e.has_x);
      yyjson_mut_obj_add_bool(doc, obj, "has_z", e.has_z);
      yyjson_mut_obj_add_uint(doc, obj, "xz_bit_count", e.xz_bit_count);
      if (stage == 0u && !e.xz_bits.empty()) {
        yyjson_mut_val* xzb = yyjson_mut_arr(doc);
        for (uint32_t b : e.xz_bits) {
          yyjson_mut_arr_add_uint(doc, xzb, b);
        }
        yyjson_mut_obj_add_val(doc, obj, "xz_bits", xzb);
      }
      yyjson_mut_obj_add_bool(doc, obj, "forced", e.forced);
      yyjson_mut_obj_add_uint(doc, obj, "sample_time", e.sample_time);
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "signals", arr);
  } else if (pkt.kind == EvidenceKind::kActiveDriverCone ||
             pkt.kind == EvidenceKind::kFindXOrigin) {
    if (pkt.x_origin_signal.has_value()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_signal", pkt.x_origin_signal->data(),
                                 pkt.x_origin_signal->size());
    }
    if (pkt.x_origin_time.has_value()) {
      yyjson_mut_obj_add_uint(doc, root, "x_origin_time", *pkt.x_origin_time);
    }
    if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_loc", pkt.x_origin_loc->data(),
                                 pkt.x_origin_loc->size());
    }
    if (pkt.x_origin_power_domain.has_value() && !pkt.x_origin_power_domain->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_power_domain",
                                 pkt.x_origin_power_domain->data(),
                                 pkt.x_origin_power_domain->size());
    }
    if (pkt.x_origin_power_event.has_value() && !pkt.x_origin_power_event->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_power_event",
                                 pkt.x_origin_power_event->data(),
                                 pkt.x_origin_power_event->size());
    }
    if (pkt.x_origin_power_detail.has_value() && !pkt.x_origin_power_detail->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_power_detail",
                                 pkt.x_origin_power_detail->data(),
                                 pkt.x_origin_power_detail->size());
    }
    const size_t cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 12u : pkt.cone.size());
    const size_t n = std::min(pkt.cone.size(), cap);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < n; ++i) {
      const DriverConeNode& c = pkt.cone[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "signal", c.signal.data(), c.signal.size());
      yyjson_mut_obj_add_uint(doc, obj, "depth", c.depth);
      yyjson_mut_obj_add_strncpy(doc, obj, "value", c.value.data(), c.value.size());
      yyjson_mut_obj_add_uint(doc, obj, "last_change_time", c.last_change_time);
      if (!c.source_loc.empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, "source_loc", c.source_loc.data(),
                                   c.source_loc.size());
      }
      if (c.power_domain.has_value() && !c.power_domain->empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, "power_domain", c.power_domain->data(),
                                   c.power_domain->size());
      }
      if (c.power_cause.has_value() && !c.power_cause->empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, "power_cause", c.power_cause->data(),
                                   c.power_cause->size());
      }
      if (stage < 3u && !c.inputs.empty()) {
        yyjson_mut_val* ins = yyjson_mut_arr(doc);
        for (const std::string& in_sig : c.inputs) {
          yyjson_mut_arr_add_strncpy(doc, ins, in_sig.data(), in_sig.size());
        }
        yyjson_mut_obj_add_val(doc, obj, "inputs", ins);
      }
      if (stage < 3u && !c.loads.empty()) {
        yyjson_mut_val* lds = yyjson_mut_arr(doc);
        for (const std::string& ld_sig : c.loads) {
          yyjson_mut_arr_add_strncpy(doc, lds, ld_sig.data(), ld_sig.size());
        }
        yyjson_mut_obj_add_val(doc, obj, "loads", lds);
      }
      if (stage < 3u && !c.branches.empty()) {
        yyjson_mut_val* brs = yyjson_mut_arr(doc);
        for (const BranchProvenance& br : c.branches) {
          yyjson_mut_val* bo = yyjson_mut_obj(doc);
          if (!br.loc.empty()) {
            yyjson_mut_obj_add_strncpy(doc, bo, "loc", br.loc.data(), br.loc.size());
          } else {
            yyjson_mut_obj_add_null(doc, bo, "loc");
          }
          yyjson_mut_obj_add_uint(doc, bo, "line", br.line);
          yyjson_mut_obj_add_uint(doc, bo, "col", br.col);
          yyjson_mut_obj_add_strncpy(doc, bo, "kind", br.kind.data(), br.kind.size());
          yyjson_mut_obj_add_strncpy(doc, bo, "condition", br.condition.data(),
                                     br.condition.size());
          yyjson_mut_obj_add_strncpy(doc, bo, "evaluated", br.evaluated.data(),
                                     br.evaluated.size());
          yyjson_mut_obj_add_bool(doc, bo, "taken", br.taken);
          yyjson_mut_obj_add_sint(doc, bo, "arm_index", br.arm_index);
          yyjson_mut_obj_add_uint(doc, bo, "time", br.time);
          yyjson_mut_obj_add_uint(doc, bo, "delta", br.delta);
          yyjson_mut_arr_append(brs, bo);
        }
        yyjson_mut_obj_add_val(doc, obj, "branches", brs);
      }
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "cone", arr);
  } else if (pkt.kind == EvidenceKind::kQueryWaveWindow) {
    const size_t s_cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 16u : pkt.series.size());
    const size_t t_cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 16u : 1024u);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < std::min(pkt.series.size(), s_cap); ++i) {
      const WindowSignalSeries& ser = pkt.series[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "path", ser.path.data(), ser.path.size());
      yyjson_mut_obj_add_uint(doc, obj, "width", ser.width);
      yyjson_mut_obj_add_uint(doc, obj, "total_transitions", ser.total_transitions);
      yyjson_mut_val* samps = yyjson_mut_arr(doc);
      for (size_t k = 0; k < std::min(ser.samples.size(), t_cap); ++k) {
        const auto& sp = ser.samples[k];
        yyjson_mut_val* so = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, so, "time", sp.time);
        yyjson_mut_obj_add_uint(doc, so, "delta", sp.delta);
        yyjson_mut_obj_add_strncpy(doc, so, "value", sp.value.data(), sp.value.size());
        yyjson_mut_obj_add_bool(doc, so, "has_x", sp.has_x);
        yyjson_mut_arr_append(samps, so);
      }
      yyjson_mut_obj_add_val(doc, obj, "samples", samps);
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "series", arr);
  } else if (pkt.kind == EvidenceKind::kDiffTraces) {
    if (pkt.first_divergence_time.has_value()) {
      yyjson_mut_obj_add_uint(doc, root, "first_divergence_time", *pkt.first_divergence_time);
    }
    const size_t cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 12u : pkt.diffs.size());
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < std::min(pkt.diffs.size(), cap); ++i) {
      const TraceDiffEntry& d = pkt.diffs[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "path", d.path.data(), d.path.size());
      yyjson_mut_obj_add_uint(doc, obj, "time", d.time);
      yyjson_mut_obj_add_strncpy(doc, obj, "lhs", d.lhs_value.data(), d.lhs_value.size());
      yyjson_mut_obj_add_strncpy(doc, obj, "rhs", d.rhs_value.data(), d.rhs_value.size());
      yyjson_mut_obj_add_strncpy(doc, obj, "classification", d.classification.data(),
                                 d.classification.size());
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "diffs", arr);
  }

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

}  // namespace

std::string_view EvidenceKindName(EvidenceKind kind) noexcept {
  switch (kind) {
    case EvidenceKind::kInspectState:
      return "inspect_state";
    case EvidenceKind::kActiveDriverCone:
      return "active_driver_cone";
    case EvidenceKind::kFindXOrigin:
      return "find_x_origin";
    case EvidenceKind::kQueryWaveWindow:
      return "query_wave_window";
    case EvidenceKind::kDiffTraces:
      return "diff_traces";
  }
  return "inspect_state";
}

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

std::string EvidencePacket::ToJson(size_t budget_bytes) const {
  for (uint32_t stage = 0; stage <= 4u; ++stage) {
    std::string candidate = SerializePacket(*this, stage, stage > 0u);
    if (candidate.size() <= budget_bytes || stage == 4u) {
      return candidate;
    }
  }
  return SerializePacket(*this, 4u, true);
}

std::string WaveDbStats::ToJson() const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.wavedb_stats/1");
  yyjson_mut_obj_add_uint(doc, root, "signals", signal_count);
  yyjson_mut_obj_add_uint(doc, root, "total_transitions", total_transitions);
  yyjson_mut_obj_add_uint(doc, root, "estimated_bytes", estimated_bytes);
  yyjson_mut_obj_add_uint(doc, root, "memory_cap_bytes", memory_cap_bytes);
  yyjson_mut_obj_add_bool(doc, root, "truncated", truncated);
  yyjson_mut_obj_add_uint(doc, root, "dropped_transitions", dropped_transitions);
  yyjson_mut_obj_add_uint(doc, root, "dropped_branches", dropped_branches);
  yyjson_mut_obj_add_uint(doc, root, "dropped_events", dropped_events);

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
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
    signals_.push_back(WaveSignalRecord{
        .id = s.id,
        .path = s.full_path,
        .width = s.width,
        .is_signed = s.is_signed,
        .is_real = s.is_real,
        .ip_protected_hidden = wave_hidden,
        .ip_debug_hidden = dbg_hidden,
        .transitions = {},
    });
    by_path_.emplace(s.full_path, s.id);
  }

  // Register multidimensional unpacked array elements for waveform capture (bounded to 4096).
  array_elem_signals_.resize(design.arrays.size());
  for (size_t ai = 0; ai < design.arrays.size(); ++ai) {
    const ir::SimArray& a = design.arrays[ai];
    if (!design.IsArrayWaveformAllowed(a.id) || a.total_elems == 0u || a.total_elems > 4096u) {
      continue;
    }
    array_elem_signals_[ai].reserve(a.total_elems);
    for (uint32_t k = 0; k < a.total_elems; ++k) {
      std::string suffix;
      if (a.dims.empty()) {
        suffix = fmt::format("[{}]", k);
      } else {
        std::vector<int32_t> idxs(a.dims.size(), 0);
        uint32_t rem = k;
        for (size_t d = a.dims.size(); d-- > 0u;) {
          const uint32_t cnt = std::max<uint32_t>(1u, a.dims[d].count);
          const uint32_t off = rem % cnt;
          rem /= cnt;
          idxs[d] = (a.dims[d].left <= a.dims[d].right)
                        ? (a.dims[d].left + static_cast<int32_t>(off))
                        : (a.dims[d].left - static_cast<int32_t>(off));
        }
        for (int32_t idx : idxs) {
          suffix += fmt::format("[{}]", idx);
        }
      }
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
  writers_of_signal_.resize(signals_.size());
}

bool WaveDb::AddStaticProcessMeta(std::string source_loc,
                                  const std::vector<std::string>& read_paths,
                                  const std::vector<std::string>& write_paths) {
  if (writers_of_signal_.size() < signals_.size()) {
    writers_of_signal_.resize(signals_.size());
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
  process_meta_.push_back(ProcessMeta{
      .source_loc = std::move(source_loc),
      .read_signals = std::move(reads),
      .write_signals = writes,
  });
  for (SignalId w : writes) {
    if (w.Index() < writers_of_signal_.size()) {
      auto& vec = writers_of_signal_[w.Index()];
      if (std::ranges::find(vec, pid) == vec.end()) {
        vec.push_back(pid);
      }
    }
  }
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
  // Find the latest timestamp <= `time` where `proc` evaluated branches, and return all
  // branch decisions taken during that activation (capped to 8).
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

Result<WaveDb> WaveDb::LoadVcd(const std::filesystem::path& path, uint64_t max_wave_bytes) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open VCD file '{}'", path.string())));
  }

  WaveDb db;
  if (max_wave_bytes > 0u) {
    db.SetMemoryCapBytes(max_wave_bytes);
  }
  std::vector<std::string> scope_stack;
  std::unordered_map<std::string, std::vector<SignalId>> id_map;
  bool in_header = true;
  bool in_timescale = false;
  std::string pending_ts_mag;
  uint64_t cur_time = 0;

  auto parse_vcd_timescale = [](std::string_view raw) -> std::optional<int8_t> {
    size_t i = 0;
    while (i < raw.size() && (raw[i] >= '0' && raw[i] <= '9')) {
      ++i;
    }
    if (i == 0u || i >= raw.size()) {
      return std::nullopt;
    }
    const std::string_view mag = raw.substr(0, i);
    const std::string_view unit = raw.substr(i);
    int8_t mag_off = 0;
    if (mag == "1") {
      mag_off = 0;
    } else if (mag == "10") {
      mag_off = 1;
    } else if (mag == "100") {
      mag_off = 2;
    } else {
      return std::nullopt;
    }
    int8_t base = -9;
    if (unit == "s") {
      base = 0;
    } else if (unit == "ms") {
      base = -3;
    } else if (unit == "us") {
      base = -6;
    } else if (unit == "ns") {
      base = -9;
    } else if (unit == "ps") {
      base = -12;
    } else if (unit == "fs") {
      base = -15;
    } else {
      return std::nullopt;
    }
    return static_cast<int8_t>(base + mag_off);
  };

  auto consume_timescale_token = [&](std::string_view ts_tok) {
    if (ts_tok == "$end") {
      in_timescale = false;
      pending_ts_mag.clear();
      return;
    }
    if (ts_tok == "1" || ts_tok == "10" || ts_tok == "100") {
      pending_ts_mag = std::string(ts_tok);
      return;
    }
    if (const auto exp = parse_vcd_timescale(ts_tok); exp.has_value()) {
      db.SetTimescaleExp(*exp);
      db.SetTimeunitExp(*exp);
      pending_ts_mag.clear();
      return;
    }
    if (!pending_ts_mag.empty()) {
      const std::string combined = pending_ts_mag + std::string(ts_tok);
      pending_ts_mag.clear();
      if (const auto exp = parse_vcd_timescale(combined); exp.has_value()) {
        db.SetTimescaleExp(*exp);
        db.SetTimeunitExp(*exp);
      }
    }
  };

  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string tok;
    if (!(iss >> tok)) {
      continue;
    }
    if (in_header) {
      if (in_timescale) {
        consume_timescale_token(tok);
        std::string next_tok;
        while (in_timescale && (iss >> next_tok)) {
          consume_timescale_token(next_tok);
        }
        continue;
      }
      if (tok == "$timescale") {
        in_timescale = true;
        pending_ts_mag.clear();
        std::string ts_tok;
        while (in_timescale && (iss >> ts_tok)) {
          consume_timescale_token(ts_tok);
        }
      } else if (tok == "$scope") {
        std::string kind;
        std::string name;
        if (iss >> kind >> name) {
          constexpr size_t kMaxScopeDepth = 256;
          if (scope_stack.size() < kMaxScopeDepth) {
            scope_stack.push_back(std::move(name));
          }
        }
      } else if (tok == "$upscope") {
        if (!scope_stack.empty()) {
          scope_stack.pop_back();
        }
      } else if (tok == "$var") {
        std::string vtype;
        std::string width_tok;
        std::string code;
        std::string name;
        if (iss >> vtype >> width_tok >> code >> name) {
          uint32_t width = 0;
          const char* wbegin = width_tok.data();
          const char* wend = wbegin + width_tok.size();
          const auto parsed = std::from_chars(wbegin, wend, width);
          constexpr uint32_t kMaxVcdSignalWidth = 65536u;
          if (parsed.ec != std::errc{} || parsed.ptr != wend || width == 0u ||
              width > kMaxVcdSignalWidth) {
            continue;
          }
          std::string full;
          for (const std::string& sc : scope_stack) {
            if (!full.empty()) {
              full.push_back('.');
            }
            full += sc;
          }
          if (!full.empty()) {
            full.push_back('.');
          }
          full += name;
          const bool is_real_var = (vtype == "real" || vtype == "realtime");
          const SignalId sid =
              db.AddSignal(std::move(full), is_real_var ? 64u : width, false, is_real_var);
          id_map[code].push_back(sid);
        }
      } else if (tok == "$enddefinitions") {
        in_header = false;
      }
      continue;
    }

    if (tok[0] == '#') {
      cur_time = std::strtoull(tok.c_str() + 1, nullptr, 10);
      continue;
    }
    if (tok[0] == '$') {
      continue;
    }
    if (tok[0] == 'r' || tok[0] == 'R') {
      std::string code;
      if (iss >> code) {
        if (const auto it = id_map.find(code); it != id_map.end()) {
          char* endp = nullptr;
          const double dv = std::strtod(tok.c_str() + 1, &endp);
          const Logic4 lv = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
          for (SignalId sid : it->second) {
            db.RecordTransition(sid, cur_time, 0, lv);
          }
        }
      }
    } else if (tok[0] == 'b' || tok[0] == 'B') {
      std::string code;
      if (iss >> code) {
        if (const auto it = id_map.find(code); it != id_map.end()) {
          for (SignalId sid : it->second) {
            const uint32_t w = db.signals_[sid.Index()].width;
            const std::string lit = fmt::format("{}'b{}", w, tok.substr(1));
            if (auto lv = Logic4::ParseSvLiteral(lit); lv.has_value()) {
              db.RecordTransition(sid, cur_time, 0, *lv);
            }
          }
        }
      }
    } else if (tok.size() >= 2 && (tok[0] == '0' || tok[0] == '1' || tok[0] == 'x' ||
                                   tok[0] == 'X' || tok[0] == 'z' || tok[0] == 'Z')) {
      const std::string code = tok.substr(1);
      if (const auto it = id_map.find(code); it != id_map.end()) {
        Bit4 b = Bit4::kZero;
        if (tok[0] == '1') {
          b = Bit4::kOne;
        } else if (tok[0] == 'x' || tok[0] == 'X') {
          b = Bit4::kX;
        } else if (tok[0] == 'z' || tok[0] == 'Z') {
          b = Bit4::kZ;
        }
        Logic4 v(1, false);
        v.SetBit(0, b);
        for (SignalId sid : it->second) {
          db.RecordTransition(sid, cur_time, 0, v);
        }
      }
    }
  }
  return db;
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
  // Upper-bound on timestamp: returns the last transition with `t <= time`.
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
  for (size_t ai = 0; ai < design_.arrays.size(); ++ai) {
    const ir::SimArray& a = design_.arrays[ai];
    if (!design_.IsArrayWaveformAllowed(a.id) || a.total_elems > 4096u) {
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

std::string WaveDb::TransactionsToJson() const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.transactions/1");
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const TransactionRecord& tr : transactions_) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "id", tr.id);
    yyjson_mut_obj_add_strncpy(doc, o, "stream", tr.stream.data(), tr.stream.size());
    yyjson_mut_obj_add_strncpy(doc, o, "label", tr.label.data(), tr.label.size());
    yyjson_mut_obj_add_uint(doc, o, "start_time", tr.start_time);
    yyjson_mut_obj_add_uint(doc, o, "end_time", tr.end_time);
    yyjson_mut_obj_add_bool(doc, o, "active", tr.active);
    yyjson_mut_obj_add_strncpy(doc, o, "status", tr.status.data(), tr.status.size());
    yyjson_mut_obj_add_uint(doc, o, "parent_id", tr.parent_id);
    yyjson_mut_arr_append(arr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "transactions", arr);
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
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
