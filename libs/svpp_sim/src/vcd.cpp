/// @file vcd.cpp
/// @brief IEEE 1800-2023 §21.7 streaming Value Change Dump (VCD) writer with IP-protection &
/// `$dumplimit` enforcement.

#include "svpp/sim/vcd.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <bit>

#include "svpp/base/fs_util.hpp"
#include "svpp/base/state_buffer.hpp"

namespace svpp::sim {

namespace {

size_t CountPathDots(std::string_view sv) noexcept {
  size_t c = 0;
  for (char ch : sv) {
    if (ch == '.') {
      ++c;
    }
  }
  return c;
}

bool MatchesSingleRule(std::string_view path, const VcdDumpRule& rule) noexcept {
  const size_t last_dot = path.rfind('.');
  const std::string_view scope_path =
      (last_dot == std::string_view::npos) ? std::string_view{} : path.substr(0, last_dot);
  if (rule.target.empty()) {
    if (rule.depth == 0u || scope_path.empty()) {
      return true;
    }
    return (CountPathDots(scope_path) + 1u) <= rule.depth;
  }
  if (path == rule.target || scope_path == rule.target) {
    return true;
  }
  if (scope_path.size() > rule.target.size() && scope_path.starts_with(rule.target) &&
      scope_path[rule.target.size()] == '.') {
    if (rule.depth == 0u) {
      return true;
    }
    const std::string_view suffix = scope_path.substr(rule.target.size() + 1u);
    return (2u + CountPathDots(suffix)) <= rule.depth;
  }
  return false;
}

std::string FormatArrayElemSuffix(const ir::SimArray& arr, uint32_t linear_idx) {
  if (arr.dims.empty()) {
    return fmt::format("[{}]", linear_idx);
  }
  std::vector<int32_t> indices(arr.dims.size(), 0);
  uint32_t rem = linear_idx;
  for (size_t d = arr.dims.size(); d-- > 0u;) {
    const uint32_t cnt = std::max<uint32_t>(1u, arr.dims[d].count);
    const uint32_t off = rem % cnt;
    rem /= cnt;
    indices[d] = (arr.dims[d].left <= arr.dims[d].right)
                     ? (arr.dims[d].left + static_cast<int32_t>(off))
                     : (arr.dims[d].left - static_cast<int32_t>(off));
  }
  std::string out;
  for (int32_t idx : indices) {
    out += fmt::format("[{}]", idx);
  }
  return out;
}

}  // namespace

bool VcdWriter::MatchesRules(std::string_view path,
                             const std::vector<VcdDumpRule>& rules) noexcept {
  if (rules.empty()) {
    return true;
  }
  for (const VcdDumpRule& r : rules) {
    if (MatchesSingleRule(path, r)) {
      return true;
    }
  }
  return false;
}

std::string VcdWriter::EncodeId(uint32_t index) {
  std::string out;
  uint32_t n = index;
  do {
    out.push_back(static_cast<char>(33u + (n % 94u)));
    n /= 94u;
  } while (n > 0u);
  return out;
}

bool VcdWriter::WriteChecked(std::string_view chunk) {
  if (!file_.is_open() || hit_limit_ || has_error_) {
    return false;
  }
  if (dump_limit_bytes_ > 0u &&
      (chunk.size() > dump_limit_bytes_ || bytes_written_ > dump_limit_bytes_ - chunk.size())) {
    hit_limit_ = true;
    file_.flush();
    if (!file_.good()) {
      has_error_ = true;
    }
    return false;
  }
  file_.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
  if (!file_.good()) {
    has_error_ = true;
    return false;
  }
  bytes_written_ += chunk.size();
  return true;
}

Status VcdWriter::Open(const std::filesystem::path& path, const ir::SimDesign& design,
                       const std::vector<VcdDumpRule>& rules, uint32_t max_array_elems) {
  Close();
  has_error_ = false;
  file_.clear();
  SVPP_RETURN_IF_ERROR(base::EnsureParentDir(path));
  file_.open(path, std::ios::binary | std::ios::trunc);
  if (!file_.is_open()) {
    has_error_ = true;
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open VCD output '{}'", path.string())));
  }
  bytes_written_ = 0;
  hit_limit_ = false;
  dump_enabled_ = true;
  last_time_ = UINT64_MAX;

  vcd_ids_.assign(design.signals.size(), {});
  signal_widths_.assign(design.signals.size(), 1u);
  signal_is_real_.assign(design.signals.size(), false);
  signal_included_.assign(design.signals.size(), false);
  uint32_t next_id = 0;
  for (size_t i = 0; i < design.signals.size(); ++i) {
    const ir::SimSignal& s = design.signals[i];
    signal_widths_[i] = s.width;
    signal_is_real_[i] = s.is_real;
    if (!design.IsSignalWaveformAllowed(s.id) || !MatchesRules(s.full_path, rules)) {
      continue;
    }
    signal_included_[i] = true;
    vcd_ids_[i] = EncodeId(next_id++);
  }
  for (const ir::SimSignalAlias& alias : design.signal_aliases) {
    if (alias.ip_protected || !alias.target.IsValid() ||
        alias.target.Index() >= design.signals.size()) {
      continue;
    }
    if (!design.IsSignalWaveformAllowed(alias.target) || !MatchesRules(alias.full_path, rules)) {
      continue;
    }
    const size_t ti = alias.target.Index();
    if (!signal_included_[ti]) {
      signal_included_[ti] = true;
      vcd_ids_[ti] = EncodeId(next_id++);
    }
  }

  // Register multidimensional unpacked arrays up to `max_array_elems` (`0` = unlimited).
  array_elem_ids_.assign(design.arrays.size(), {});
  array_elem_widths_.assign(design.arrays.size(), 1u);
  if (include_memories_) {
    for (size_t i = 0; i < design.arrays.size(); ++i) {
      const ir::SimArray& a = design.arrays[i];
      array_elem_widths_[i] = a.elem_width;
      if (!design.IsArrayWaveformAllowed(a.id) || a.total_elems == 0u ||
          (max_array_elems > 0u && a.total_elems > max_array_elems) ||
          !MatchesRules(a.full_path, rules)) {
        continue;
      }
      array_elem_ids_[i].resize(a.total_elems);
      for (uint32_t k = 0; k < a.total_elems; ++k) {
        array_elem_ids_[i][k] = EncodeId(next_id++);
      }
    }
  }

  (void)WriteChecked("$version sv++ C++23 simulator $end\n");
  const char* ts_str = "1ns";
  switch (design.timescale.precision_exp) {
    case 0:
      ts_str = "1s";
      break;
    case -3:
      ts_str = "1ms";
      break;
    case -6:
      ts_str = "1us";
      break;
    case -9:
      ts_str = "1ns";
      break;
    case -12:
      ts_str = "1ps";
      break;
    case -15:
      ts_str = "1fs";
      break;
    default:
      ts_str = "1ns";
      break;
  }
  (void)WriteChecked(fmt::format("$timescale {} $end\n", ts_str));
  for (const ir::SimScope& sc : design.scopes) {
    if (!sc.parent.IsValid()) {
      EmitScopeTree(design, sc.id, rules);
    }
  }
  (void)WriteChecked("$enddefinitions $end\n");
  if (has_error_ || (!hit_limit_ && !file_.good())) {
    has_error_ = true;
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed writing VCD header to '{}'", path.string())));
  }
  return OkStatus();
}

void VcdWriter::EmitScopeTree(const ir::SimDesign& design, ScopeId sid,
                              const std::vector<VcdDumpRule>& rules) {
  const ir::SimScope& sc = design.scopes[sid.Index()];
  // Check if this scope or any descendant has at least one included signal or array.
  auto has_any_visible = [&](auto& self, ScopeId cur) -> bool {
    const ir::SimScope& s = design.scopes[cur.Index()];
    for (SignalId id : s.signals) {
      if (id.Index() < signal_included_.size() && signal_included_[id.Index()] &&
          MatchesRules(design.signals[id.Index()].full_path, rules)) {
        return true;
      }
    }
    for (uint32_t aidx : s.signal_aliases) {
      if (aidx < design.signal_aliases.size()) {
        const ir::SimSignalAlias& alias = design.signal_aliases[aidx];
        if (!alias.ip_protected && alias.target.IsValid() &&
            alias.target.Index() < signal_included_.size() &&
            signal_included_[alias.target.Index()] &&
            design.IsSignalWaveformAllowed(alias.target) && MatchesRules(alias.full_path, rules)) {
          return true;
        }
      }
    }
    for (ArrayId aid : s.arrays) {
      if (aid.Index() < array_elem_ids_.size() && !array_elem_ids_[aid.Index()].empty()) {
        return true;
      }
    }
    for (ScopeId ch : s.children) {
      if (self(self, ch)) {
        return true;
      }
    }
    return false;
  };
  if (!has_any_visible(has_any_visible, sid)) {
    return;
  }

  (void)WriteChecked(fmt::format("$scope module {} $end\n", sc.name));
  for (SignalId sig_id : sc.signals) {
    if (sig_id.Index() >= signal_included_.size() || !signal_included_[sig_id.Index()]) {
      continue;
    }
    const ir::SimSignal& s = design.signals[sig_id.Index()];
    if (!MatchesRules(s.full_path, rules)) {
      continue;
    }
    const char* kind = s.is_real ? "real" : ((s.net_kind != NetKind::kVar) ? "wire" : "reg");
    const uint32_t w = s.is_real ? 64u : s.width;
    (void)WriteChecked(
        fmt::format("$var {} {} {} {} $end\n", kind, w, vcd_ids_[sig_id.Index()], s.name));
  }
  for (uint32_t aidx : sc.signal_aliases) {
    if (aidx >= design.signal_aliases.size()) {
      continue;
    }
    const ir::SimSignalAlias& alias = design.signal_aliases[aidx];
    if (alias.ip_protected || !alias.target.IsValid() ||
        alias.target.Index() >= design.signals.size() ||
        alias.target.Index() >= signal_included_.size() ||
        !signal_included_[alias.target.Index()]) {
      continue;
    }
    if (!design.IsSignalWaveformAllowed(alias.target) || !MatchesRules(alias.full_path, rules)) {
      continue;
    }
    const ir::SimSignal& target = design.signals[alias.target.Index()];
    const char* kind =
        target.is_real ? "real" : ((alias.net_kind != NetKind::kVar) ? "wire" : "reg");
    const uint32_t w = target.is_real ? 64u : target.width;
    (void)WriteChecked(fmt::format("$var {} {} {} {} $end\n", kind, w,
                                   vcd_ids_[alias.target.Index()], alias.name));
  }
  for (ArrayId aid : sc.arrays) {
    if (aid.Index() >= array_elem_ids_.size() || array_elem_ids_[aid.Index()].empty()) {
      continue;
    }
    const ir::SimArray& a = design.arrays[aid.Index()];
    for (uint32_t k = 0; k < a.total_elems; ++k) {
      const std::string elem_name = a.name + FormatArrayElemSuffix(a, k);
      (void)WriteChecked(fmt::format("$var reg {} {} {} $end\n", a.elem_width,
                                     array_elem_ids_[aid.Index()][k], elem_name));
    }
  }
  for (ScopeId child : sc.children) {
    EmitScopeTree(design, child, rules);
  }
  (void)WriteChecked("$upscope $end\n");
}

void VcdWriter::EmitValue(SignalId id, const Logic4& value) {
  if (id.Index() >= signal_included_.size() || !signal_included_[id.Index()]) {
    return;
  }
  if (id.Index() < signal_is_real_.size() && signal_is_real_[id.Index()]) {
    const auto rv = std::bit_cast<double>(value.Resize(64, false).ToU64().value_or(0));
    (void)WriteChecked(fmt::format("r{:.16g} {}\n", rv, vcd_ids_[id.Index()]));
    return;
  }
  const uint32_t w = signal_widths_[id.Index()];
  if (w == 1u) {
    (void)WriteChecked(fmt::format("{}{}\n", Bit4ToChar(value.Bit(0)), vcd_ids_[id.Index()]));
  } else {
    (void)WriteChecked(fmt::format("b{} {}\n", value.ToVcdBits(), vcd_ids_[id.Index()]));
  }
}

void VcdWriter::EmitArrayElemValue(ArrayId arr, uint32_t linear_idx, const Logic4& value) {
  if (arr.Index() >= array_elem_ids_.size() || linear_idx >= array_elem_ids_[arr.Index()].size()) {
    return;
  }
  const std::string& code = array_elem_ids_[arr.Index()][linear_idx];
  const uint32_t w = array_elem_widths_[arr.Index()];
  if (w == 1u) {
    (void)WriteChecked(fmt::format("{}{}\n", Bit4ToChar(value.Bit(0)), code));
  } else {
    (void)WriteChecked(fmt::format("b{} {}\n", value.ToVcdBits(), code));
  }
}

void VcdWriter::WriteInitial(uint64_t time, const std::vector<Logic4>& values) {
  if (!file_.is_open() || !dump_enabled_ || hit_limit_) {
    return;
  }
  last_time_ = time;
  (void)WriteChecked(fmt::format("#{}\n$dumpvars\n", time));
  for (size_t i = 0; i < values.size(); ++i) {
    EmitValue(SignalId(static_cast<uint32_t>(i)), values[i]);
  }
  (void)WriteChecked("$end\n");
}

void VcdWriter::WriteInitialArrays(const ir::SimDesign& design, const StateBuffer& state) {
  if (!file_.is_open() || !dump_enabled_ || hit_limit_ || !include_memories_) {
    return;
  }
  for (size_t i = 0; i < design.arrays.size() && i < array_elem_ids_.size(); ++i) {
    if (array_elem_ids_[i].empty()) {
      continue;
    }
    const ArrayId aid(static_cast<uint32_t>(i));
    for (uint32_t k = 0; k < design.arrays[i].total_elems; ++k) {
      if (const auto v = state.ReadArrayElem(aid, k); v.has_value()) {
        EmitArrayElemValue(aid, k, *v);
      }
    }
  }
}

void VcdWriter::RecordChange(uint64_t time, SignalId id, const Logic4& value) {
  if (!file_.is_open() || !dump_enabled_ || hit_limit_) {
    return;
  }
  if (id.Index() >= signal_included_.size() || !signal_included_[id.Index()]) {
    return;
  }
  if (time != last_time_) {
    if (!WriteChecked(fmt::format("#{}\n", time))) {
      return;
    }
    last_time_ = time;
  }
  EmitValue(id, value);
}

void VcdWriter::RecordArrayChange(uint64_t time, ArrayId arr, uint32_t linear_idx,
                                  const Logic4& value) {
  if (!file_.is_open() || !dump_enabled_ || hit_limit_ || !include_memories_) {
    return;
  }
  if (arr.Index() >= array_elem_ids_.size() || linear_idx >= array_elem_ids_[arr.Index()].size()) {
    return;
  }
  if (time != last_time_) {
    if (!WriteChecked(fmt::format("#{}\n", time))) {
      return;
    }
    last_time_ = time;
  }
  EmitArrayElemValue(arr, linear_idx, value);
}

void VcdWriter::SetDumpEnabled(bool enabled, uint64_t time, const StateBuffer* state) {
  if (!file_.is_open() || hit_limit_ || dump_enabled_ == enabled) {
    dump_enabled_ = enabled;
    return;
  }
  if (time != last_time_) {
    (void)WriteChecked(fmt::format("#{}\n", time));
    last_time_ = time;
  }
  dump_enabled_ = enabled;
  if (!enabled) {
    (void)WriteChecked("$dumpoff\n");
    for (size_t i = 0; i < signal_included_.size(); ++i) {
      if (signal_included_[i]) {
        EmitValue(SignalId(static_cast<uint32_t>(i)), Logic4::AllX(signal_widths_[i]));
      }
    }
    (void)WriteChecked("$end\n");
  } else {
    (void)WriteChecked("$dumpon\n");
    if (state != nullptr) {
      for (size_t i = 0; i < signal_included_.size(); ++i) {
        if (signal_included_[i]) {
          const SignalId sid(static_cast<uint32_t>(i));
          if (const auto v = state->ReadEffective(sid); v.has_value()) {
            EmitValue(sid, *v);
          }
        }
      }
    }
    (void)WriteChecked("$end\n");
  }
}

void VcdWriter::DumpAll(uint64_t time, const StateBuffer& state) {
  if (!file_.is_open() || !dump_enabled_ || hit_limit_) {
    return;
  }
  if (time != last_time_) {
    if (!WriteChecked(fmt::format("#{}\n", time))) {
      return;
    }
    last_time_ = time;
  }
  (void)WriteChecked("$dumpall\n");
  for (size_t i = 0; i < signal_included_.size(); ++i) {
    if (signal_included_[i]) {
      const SignalId sid(static_cast<uint32_t>(i));
      if (const auto v = state.ReadEffective(sid); v.has_value()) {
        EmitValue(sid, *v);
      }
    }
  }
  (void)WriteChecked("$end\n");
}

VcdWriter::~VcdWriter() {
  Close();
}

void VcdWriter::Flush() {
  if (file_.is_open()) {
    file_.flush();
    if (!file_.good()) {
      has_error_ = true;
    }
  }
}

void VcdWriter::Close() {
  if (file_.is_open()) {
    file_.flush();
    if (!file_.good()) {
      has_error_ = true;
    }
    file_.close();
    if (file_.fail() || file_.bad()) {
      has_error_ = true;
    }
  }
}

}  // namespace svpp::sim
