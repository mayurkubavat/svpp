#include "svl/wavedb/wavedb.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <queue>
#include <ranges>
#include <set>
#include <sstream>
#include <unordered_set>

namespace svl::wavedb {

namespace {

std::string FormatSvValue(const Logic4& v) {
  return v.FormatCompactSv();
}

void AnalyzeXz(const Logic4& v, bool& has_x, bool& has_z, uint32_t& count,
               std::vector<uint32_t>& bits, size_t max_bits = 32) {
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
  if (loc.file >= 1u && (loc.file - 1u) < design.files.size()) {
    return fmt::format("{}:{}", design.files[loc.file - 1u].path, loc.line);
  }
  return fmt::format("file{}:{}", loc.file, loc.line);
}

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

void WaveDb::RegisterDesign(const ir::SimDesign& design) {
  signals_.clear();
  by_path_.clear();
  process_meta_.clear();
  writers_of_signal_.clear();
  source_files_.clear();
  branches_by_proc_.clear();
  assertions_.clear();
  illegal_bin_hits_.clear();
  power_events_.clear();
  pst_transitions_.clear();
  max_time_ = 0;

  source_files_.reserve(design.files.size());
  for (const ir::SourceFileInfo& f : design.files) {
    source_files_.push_back(f.path);
  }

  signals_.reserve(design.signals.size());
  writers_of_signal_.resize(design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    signals_.push_back(WaveSignalRecord{
        .id = s.id,
        .path = s.full_path,
        .width = s.width,
        .is_signed = s.is_signed,
        .transitions = {},
    });
    by_path_.emplace(s.full_path, s.id);
  }

  process_meta_.reserve(design.processes.size());
  for (const ir::SimProcess& p : design.processes) {
    process_meta_.push_back(ProcessMeta{
        .source_loc = FormatLoc(design, p.loc),
        .read_signals = p.read_signals,
        .write_signals = p.write_signals,
    });
    for (SignalId w : p.write_signals) {
      if (w.Index() < writers_of_signal_.size()) {
        writers_of_signal_[w.Index()].push_back(p.id);
      }
    }
  }
}

SignalId WaveDb::AddSignal(std::string path, uint32_t width, bool is_signed) {
  if (const auto it = by_path_.find(path); it != by_path_.end()) {
    return it->second;
  }
  const SignalId id(static_cast<uint32_t>(signals_.size()));
  by_path_.emplace(path, id);
  signals_.push_back(WaveSignalRecord{
      .id = id,
      .path = std::move(path),
      .width = std::max<uint32_t>(1, width),
      .is_signed = is_signed,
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
  max_time_ = std::max(max_time_, time);
  auto& tx = signals_[sig.Index()].transitions;
  if (!tx.empty() && tx.back().time == time && tx.back().delta == delta) {
    tx.back().value = value;
    tx.back().driver = driver;
    tx.back().forced = forced;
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

Result<WaveDb> WaveDb::LoadVcd(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open VCD file '{}'", path.string())));
  }

  WaveDb db;
  std::vector<std::string> scope_stack;
  std::unordered_map<std::string, std::vector<SignalId>> id_map;
  bool in_header = true;
  uint64_t cur_time = 0;

  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string tok;
    if (!(iss >> tok)) {
      continue;
    }
    if (in_header) {
      if (tok == "$scope") {
        std::string kind;
        std::string name;
        if (iss >> kind >> name) {
          scope_stack.push_back(std::move(name));
        }
      } else if (tok == "$upscope") {
        if (!scope_stack.empty()) {
          scope_stack.pop_back();
        }
      } else if (tok == "$var") {
        std::string vtype;
        uint32_t width = 1;
        std::string code;
        std::string name;
        if (iss >> vtype >> width >> code >> name) {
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
          const SignalId sid = db.AddSignal(std::move(full), width, false);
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
    if (tok[0] == 'b' || tok[0] == 'B') {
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

size_t WaveDb::TotalTransitions() const noexcept {
  size_t total = 0;
  for (const WaveSignalRecord& s : signals_) {
    total += s.transitions.size();
  }
  return total;
}

EvidencePacket WaveDb::InspectState(uint64_t time, std::string_view glob_pattern,
                                    size_t max_signals) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kInspectState;
  pkt.query_time = time;
  pkt.query = std::string(glob_pattern);

  std::vector<SignalId> matched;
  for (const WaveSignalRecord& rec : signals_) {
    if (MatchGlob(glob_pattern, rec.path)) {
      matched.push_back(rec.id);
    }
  }
  pkt.total_matched = matched.size();
  pkt.truncated = matched.size() > max_signals;

  for (size_t i = 0; i < std::min(matched.size(), max_signals); ++i) {
    const WaveSignalRecord& rec = signals_[matched[i].Index()];
    const auto tv = ValueAt(rec.id, time);
    const Logic4 val = tv.has_value() ? tv->value : Logic4::AllX(rec.width, rec.is_signed);
    InspectSignalEntry e;
    e.path = rec.path;
    e.width = rec.width;
    e.value = FormatSvValue(val);
    if (rec.width > 1u) {
      e.hex = val.FormatCompactSv();
    }
    AnalyzeXz(val, e.has_x, e.has_z, e.xz_bit_count, e.xz_bits);
    e.forced = tv.has_value() && tv->forced;
    e.sample_time = tv.has_value() ? tv->time : 0u;
    pkt.signals.push_back(std::move(e));
  }
  pkt.summary = fmt::format("inspected {}/{} signals matching '{}' at t={}", pkt.signals.size(),
                            pkt.total_matched, glob_pattern, time);
  return pkt;
}

EvidencePacket WaveDb::ActiveDriverCone(std::string_view signal_path, uint64_t time,
                                        uint32_t max_depth) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kActiveDriverCone;
  pkt.query_time = time;
  pkt.query = std::string(signal_path);

  const auto root = FindSignal(signal_path);
  if (!root.has_value()) {
    pkt.summary = fmt::format("signal '{}' not found", signal_path);
    return pkt;
  }

  std::unordered_set<size_t> visited;
  std::queue<std::pair<SignalId, uint32_t>> bfs;
  bfs.emplace(*root, 0u);
  visited.insert(root->Index());

  auto find_power_cause = [&](SignalId sid, std::string_view sig_path, uint64_t t_change,
                              bool allow_earlier) -> const sim::PowerDomainEvent* {
    const sim::PowerDomainEvent* fallback = nullptr;
    for (const sim::PowerDomainEvent& ev : std::views::reverse(power_events_)) {
      if (ev.time > t_change) {
        continue;
      }
      if (ev.kind != sim::LpDomainEventKind::kEnterCorrupt &&
          ev.kind != sim::LpDomainEventKind::kRetentionHazard &&
          ev.kind != sim::LpDomainEventKind::kSramDisturb) {
        continue;
      }
      const bool sig_match =
          std::ranges::find(ev.affected_signals, sid) != ev.affected_signals.end() ||
          std::ranges::find(ev.affected_paths, sig_path) != ev.affected_paths.end();
      if (!sig_match) {
        continue;
      }
      if (ev.time == t_change) {
        return &ev;
      }
      if (allow_earlier && fallback == nullptr) {
        fallback = &ev;
      }
    }
    return fallback;
  };

  while (!bfs.empty()) {
    const auto [sid, depth] = bfs.front();
    bfs.pop();
    const WaveSignalRecord& rec = signals_[sid.Index()];
    const auto tv = ValueAt(sid, time);

    DriverConeNode node;
    node.signal = rec.path;
    node.depth = depth;
    node.value = tv.has_value() ? FormatSvValue(tv->value) : "unknown";
    node.last_change_time = tv.has_value() ? tv->time : 0u;

    const bool had_explicit_driver = tv.has_value() && tv->driver.IsValid();
    if (!had_explicit_driver && tv.has_value()) {
      if (const auto* pev = find_power_cause(sid, rec.path, node.last_change_time, true);
          pev != nullptr) {
        node.power_domain = pev->domain;
        node.power_cause =
            fmt::format("{}: {}", sim::LpDomainEventKindName(pev->kind), pev->detail);
      }
    }

    ProcessId drv = tv.has_value() ? tv->driver : ProcessId::Invalid();
    if (!drv.IsValid() && !node.power_domain.has_value() &&
        sid.Index() < writers_of_signal_.size() && !writers_of_signal_[sid.Index()].empty()) {
      drv = writers_of_signal_[sid.Index()][0];
    }
    node.driver_process = drv;

    if (drv.IsValid() && drv.Index() < process_meta_.size()) {
      const ProcessMeta& pm = process_meta_[drv.Index()];
      node.source_loc = pm.source_loc;
      node.branches = BranchesForProcessAt(drv, node.last_change_time);
      for (SignalId in_sid : pm.read_signals) {
        if (in_sid.Index() < signals_.size()) {
          node.inputs.push_back(signals_[in_sid.Index()].path);
          if (depth + 1u <= max_depth && visited.insert(in_sid.Index()).second) {
            bfs.emplace(in_sid, depth + 1u);
          }
        }
      }
    }
    pkt.cone.push_back(std::move(node));
  }

  pkt.summary = fmt::format("driver cone for '{}' at t={} ({} nodes, max_depth={})", signal_path,
                            time, pkt.cone.size(), max_depth);
  return pkt;
}

EvidencePacket WaveDb::FindXOrigin(std::string_view signal_path, uint64_t time,
                                   uint32_t max_depth) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kFindXOrigin;
  pkt.query_time = time;
  pkt.query = std::string(signal_path);

  const auto root = FindSignal(signal_path);
  if (!root.has_value()) {
    pkt.summary = fmt::format("signal '{}' not found", signal_path);
    return pkt;
  }

  // Helper: find earliest timestamp <= `limit_time` where `sig`'s settled per-timestep value
  // entered an X state continuously leading up to `limit_time` (ignoring transient intra-timestep
  // delta glitches such as ungated clock NBA writes immediately re-corrupted in PostDelta).
  auto find_x_entry = [&](SignalId sid, uint64_t limit_time) -> std::optional<WaveTransition> {
    const auto& tx = signals_[sid.Index()].transitions;
    std::optional<WaveTransition> entry;
    std::optional<uint64_t> seen_time;
    for (const WaveTransition& w : std::views::reverse(tx)) {
      if (w.time > limit_time) {
        continue;
      }
      if (seen_time.has_value() && w.time == *seen_time) {
        continue;
      }
      seen_time = w.time;
      if (w.value.HasX()) {
        entry = w;
      } else {
        break;
      }
    }
    return entry;
  };

  auto find_power_cause = [&](SignalId sid, std::string_view sig_path, uint64_t t_change,
                              bool allow_earlier) -> const sim::PowerDomainEvent* {
    const sim::PowerDomainEvent* fallback = nullptr;
    for (const sim::PowerDomainEvent& ev : std::views::reverse(power_events_)) {
      if (ev.time > t_change) {
        continue;
      }
      if (ev.kind != sim::LpDomainEventKind::kEnterCorrupt &&
          ev.kind != sim::LpDomainEventKind::kRetentionHazard &&
          ev.kind != sim::LpDomainEventKind::kSramDisturb) {
        continue;
      }
      const bool sig_match =
          std::ranges::find(ev.affected_signals, sid) != ev.affected_signals.end() ||
          std::ranges::find(ev.affected_paths, sig_path) != ev.affected_paths.end();
      if (!sig_match) {
        continue;
      }
      if (ev.time == t_change) {
        return &ev;
      }
      if (allow_earlier && fallback == nullptr) {
        fallback = &ev;
      }
    }
    return fallback;
  };

  auto cur_entry = find_x_entry(*root, time);
  if (!cur_entry.has_value()) {
    pkt.summary = fmt::format("signal '{}' has no X bits at t={}", signal_path, time);
    return pkt;
  }

  SignalId cur_sig = *root;
  uint64_t cur_time = cur_entry->time;
  std::unordered_set<size_t> visited;

  for (uint32_t depth = 0; depth <= max_depth; ++depth) {
    visited.insert(cur_sig.Index());
    const WaveSignalRecord& rec = signals_[cur_sig.Index()];

    DriverConeNode node;
    node.signal = rec.path;
    node.depth = depth;
    node.value = FormatSvValue(cur_entry->value);
    node.last_change_time = cur_time;

    const sim::PowerDomainEvent* power_ev =
        !cur_entry->driver.IsValid() ? find_power_cause(cur_sig, rec.path, cur_time, true)
                                     : nullptr;
    if (power_ev != nullptr) {
      node.power_domain = power_ev->domain;
      node.power_cause =
          fmt::format("{}: {}", sim::LpDomainEventKindName(power_ev->kind), power_ev->detail);
    }

    ProcessId drv = cur_entry->driver;
    if (!drv.IsValid() && power_ev == nullptr && cur_sig.Index() < writers_of_signal_.size() &&
        !writers_of_signal_[cur_sig.Index()].empty()) {
      drv = writers_of_signal_[cur_sig.Index()][0];
    }
    node.driver_process = drv;

    std::optional<SignalId> next_x_input;
    std::optional<WaveTransition> next_x_entry;

    if (power_ev == nullptr && drv.IsValid() && drv.Index() < process_meta_.size()) {
      const ProcessMeta& pm = process_meta_[drv.Index()];
      node.source_loc = pm.source_loc;
      node.branches = BranchesForProcessAt(drv, node.last_change_time);
      for (SignalId in_sid : pm.read_signals) {
        if (in_sid.Index() >= signals_.size()) {
          continue;
        }
        node.inputs.push_back(signals_[in_sid.Index()].path);
        if (visited.contains(in_sid.Index())) {
          continue;
        }
        if (auto in_entry = find_x_entry(in_sid, cur_time); in_entry.has_value()) {
          if (!next_x_entry.has_value() || in_entry->time <= next_x_entry->time) {
            next_x_input = in_sid;
            next_x_entry = in_entry;
          }
        }
      }
    }

    pkt.x_origin_signal = rec.path;
    pkt.x_origin_time = cur_time;
    if (!node.source_loc.empty()) {
      pkt.x_origin_loc = node.source_loc;
    }
    if (power_ev != nullptr) {
      pkt.x_origin_power_domain = power_ev->domain;
      pkt.x_origin_power_event = std::string(sim::LpDomainEventKindName(power_ev->kind));
      pkt.x_origin_power_detail = power_ev->detail;
    }
    pkt.cone.push_back(std::move(node));

    if (!next_x_input.has_value()) {
      break;
    }
    cur_sig = *next_x_input;
    cur_entry = next_x_entry;
    cur_time = cur_entry->time;
  }

  if (pkt.x_origin_power_domain.has_value()) {
    pkt.summary =
        fmt::format("earliest X origin for '{}' traces to '{}' at t={} (UPF {} on domain '{}': {})",
                    signal_path, pkt.x_origin_signal.value_or(""), pkt.x_origin_time.value_or(0),
                    pkt.x_origin_power_event.value_or("ENTER_CORRUPT"), *pkt.x_origin_power_domain,
                    pkt.x_origin_power_detail.value_or(""));
  } else {
    pkt.summary = fmt::format("earliest X origin for '{}' traces to '{}' at t={}", signal_path,
                              pkt.x_origin_signal.value_or(""), pkt.x_origin_time.value_or(0));
  }
  return pkt;
}

EvidencePacket WaveDb::QueryWaveWindow(std::string_view glob_pattern, uint64_t t_start,
                                       uint64_t t_end, size_t max_transitions) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kQueryWaveWindow;
  pkt.query_time = t_start;
  pkt.query = fmt::format("{} [{},{}]", glob_pattern, t_start, t_end);

  for (const WaveSignalRecord& rec : signals_) {
    if (!MatchGlob(glob_pattern, rec.path)) {
      continue;
    }
    WindowSignalSeries ser;
    ser.path = rec.path;
    ser.width = rec.width;
    for (const WaveTransition& w : rec.transitions) {
      if (w.time < t_start || w.time > t_end) {
        continue;
      }
      ++ser.total_transitions;
      if (ser.samples.size() < max_transitions) {
        ser.samples.push_back(WindowSignalSeries::Sample{
            .time = w.time,
            .delta = w.delta,
            .value = FormatSvValue(w.value),
            .has_x = w.value.HasX(),
        });
      } else {
        pkt.truncated = true;
      }
    }
    pkt.series.push_back(std::move(ser));
  }
  pkt.summary = fmt::format("window [{},{}] matched {} signals for '{}'", t_start, t_end,
                            pkt.series.size(), glob_pattern);
  return pkt;
}

EvidencePacket WaveDb::DiffTraces(const WaveDb& lhs, const WaveDb& rhs,
                                  std::string_view glob_pattern, size_t max_diffs) {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kDiffTraces;
  pkt.query = std::string(glob_pattern);

  std::set<std::string> all_paths;
  for (const WaveSignalRecord& s : lhs.signals_) {
    if (MatchGlob(glob_pattern, s.path)) {
      all_paths.insert(s.path);
    }
  }
  for (const WaveSignalRecord& s : rhs.signals_) {
    if (MatchGlob(glob_pattern, s.path)) {
      all_paths.insert(s.path);
    }
  }

  for (const std::string& path : all_paths) {
    const auto lid = lhs.FindSignal(path);
    const auto rid = rhs.FindSignal(path);
    if (!lid.has_value() || !rid.has_value()) {
      if (pkt.diffs.size() < max_diffs) {
        pkt.diffs.push_back(TraceDiffEntry{
            .path = path,
            .time = 0,
            .lhs_value = lid.has_value() ? "present" : "missing",
            .rhs_value = rid.has_value() ? "present" : "missing",
            .classification = "missing_signal",
        });
      }
      continue;
    }

    std::set<uint64_t> times;
    for (const WaveTransition& w : lhs.signals_[lid->Index()].transitions) {
      times.insert(w.time);
    }
    for (const WaveTransition& w : rhs.signals_[rid->Index()].transitions) {
      times.insert(w.time);
    }

    for (uint64_t t : times) {
      const auto lv = lhs.ValueAt(*lid, t);
      const auto rv = rhs.ValueAt(*rid, t);
      const std::string ls = lv.has_value() ? FormatSvValue(lv->value) : "none";
      const std::string rs = rv.has_value() ? FormatSvValue(rv->value) : "none";
      if (ls != rs) {
        if (!pkt.first_divergence_time.has_value() || t < *pkt.first_divergence_time) {
          pkt.first_divergence_time = t;
        }
        if (pkt.diffs.size() < max_diffs) {
          const bool either_x =
              (lv.has_value() && lv->value.HasX()) || (rv.has_value() && rv->value.HasX());
          pkt.diffs.push_back(TraceDiffEntry{
              .path = path,
              .time = t,
              .lhs_value = ls,
              .rhs_value = rs,
              .classification = either_x ? "x_mismatch" : "value_mismatch",
          });
        } else {
          pkt.truncated = true;
        }
        break;  // Report first divergence per signal.
      }
    }
  }

  std::ranges::sort(pkt.diffs, [](const TraceDiffEntry& a, const TraceDiffEntry& b) {
    if (a.time != b.time) {
      return a.time < b.time;
    }
    return a.path < b.path;
  });

  if (pkt.first_divergence_time.has_value()) {
    pkt.query_time = *pkt.first_divergence_time;
    pkt.summary = fmt::format("{} signal divergence(s); first t_div={}", pkt.diffs.size(),
                              *pkt.first_divergence_time);
  } else {
    pkt.summary = fmt::format("traces match across {} signal(s)", all_paths.size());
  }
  return pkt;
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
}

void WaveDbRecorder::OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                                   ProcessId driver) {
  db_.RecordTransition(sig, time, delta, value, driver, false);
}

void WaveDbRecorder::OnBranchDecision(const sim::BranchDecision& decision) {
  db_.RecordBranchDecision(decision);
}

void WaveDbRecorder::OnAssertionEvent(const sim::AssertionEvent& event) {
  db_.RecordAssertionEvent(event);
}

void WaveDb::RecordIllegalBinHit(const sim::IllegalBinHit& hit) {
  illegal_bin_hits_.push_back(hit);
}

void WaveDb::RecordPowerDomainEvent(const sim::PowerDomainEvent& event) {
  max_time_ = std::max(max_time_, event.time);
  power_events_.push_back(event);
}

void WaveDb::RecordPstTransitionEvent(const sim::PstTransitionEvent& event) {
  max_time_ = std::max(max_time_, event.time);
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

}  // namespace svl::wavedb
