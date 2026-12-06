#include "svpp/sim/vcd.hpp"

#include <fmt/format.h>

#include <bit>

namespace svpp::sim {

std::string VcdWriter::EncodeId(uint32_t index) {
  std::string out;
  uint32_t n = index;
  do {
    out.push_back(static_cast<char>(33u + (n % 94u)));
    n /= 94u;
  } while (n > 0u);
  return out;
}

Status VcdWriter::Open(const std::filesystem::path& path, const ir::SimDesign& design) {
  file_.open(path, std::ios::binary | std::ios::trunc);
  if (!file_.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open VCD output '{}'", path.string())));
  }

  vcd_ids_.resize(design.signals.size());
  signal_widths_.resize(design.signals.size());
  signal_is_real_.resize(design.signals.size(), false);
  for (size_t i = 0; i < design.signals.size(); ++i) {
    vcd_ids_[i] = EncodeId(static_cast<uint32_t>(i));
    signal_widths_[i] = design.signals[i].width;
    signal_is_real_[i] = design.signals[i].is_real;
  }

  file_ << "$version sv++ C++23 simulator $end\n";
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
  file_ << "$timescale " << ts_str << " $end\n";
  for (const ir::SimScope& sc : design.scopes) {
    if (!sc.parent.IsValid()) {
      EmitScopeTree(design, sc.id);
    }
  }
  file_ << "$enddefinitions $end\n";
  return OkStatus();
}

void VcdWriter::EmitScopeTree(const ir::SimDesign& design, ScopeId sid) {
  const ir::SimScope& sc = design.scopes[sid.Index()];
  file_ << "$scope module " << sc.name << " $end\n";
  for (SignalId sig_id : sc.signals) {
    const ir::SimSignal& s = design.signals[sig_id.Index()];
    const char* kind = s.is_real ? "real" : ((s.net_kind != NetKind::kVar) ? "wire" : "reg");
    const uint32_t w = s.is_real ? 64u : s.width;
    file_ << "$var " << kind << " " << w << " " << vcd_ids_[sig_id.Index()] << " " << s.name
          << " $end\n";
  }
  for (ScopeId child : sc.children) {
    EmitScopeTree(design, child);
  }
  file_ << "$upscope $end\n";
}

void VcdWriter::EmitValue(SignalId id, const Logic4& value) {
  if (id.Index() >= vcd_ids_.size()) {
    return;
  }
  if (id.Index() < signal_is_real_.size() && signal_is_real_[id.Index()]) {
    const auto rv = std::bit_cast<double>(value.Resize(64, false).ToU64().value_or(0));
    file_ << 'r' << fmt::format("{:.16g}", rv) << ' ' << vcd_ids_[id.Index()] << '\n';
    return;
  }
  const uint32_t w = signal_widths_[id.Index()];
  if (w == 1u) {
    file_ << Bit4ToChar(value.Bit(0)) << vcd_ids_[id.Index()] << '\n';
  } else {
    file_ << 'b' << value.ToVcdBits() << ' ' << vcd_ids_[id.Index()] << '\n';
  }
}

void VcdWriter::WriteInitial(uint64_t time, const std::vector<Logic4>& values) {
  if (!file_.is_open()) {
    return;
  }
  last_time_ = time;
  file_ << '#' << time << "\n$dumpvars\n";
  for (size_t i = 0; i < values.size(); ++i) {
    EmitValue(SignalId(static_cast<uint32_t>(i)), values[i]);
  }
  file_ << "$end\n";
}

void VcdWriter::RecordChange(uint64_t time, SignalId id, const Logic4& value) {
  if (!file_.is_open()) {
    return;
  }
  if (time != last_time_) {
    file_ << '#' << time << '\n';
    last_time_ = time;
  }
  EmitValue(id, value);
}

VcdWriter::~VcdWriter() {
  Close();
}

void VcdWriter::Flush() {
  if (file_.is_open()) {
    file_.flush();
  }
}

void VcdWriter::Close() {
  if (file_.is_open()) {
    file_.flush();
    file_.close();
  }
}

}  // namespace svpp::sim
