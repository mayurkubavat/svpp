// =============================================================================
// libs/svpp_wavedb/src/wavedb_vcd.cpp — IEEE 1364 VCD Reader & Writer
// =============================================================================
//
// @file wavedb_vcd.cpp
// @brief Implements hardened `WaveDb::LoadVcd()` and `WaveDb::WriteVcd()` with
//        full timescale exponent support (`1fs`..`100s`).
//
// Invariants:
//   - `LoadVcd()` supports `$var real 0`, checked `std::from_chars`/`strtod`
//     numeric parsing, balanced scope nesting above depth 256, `$comment`
//     blocks, and multi-token lines.
//   - `WriteVcd()` formats every IEEE 1800 timescale exponent (`-15..2`) and
//     reuses `detail::CollectSortedTimedEvents()` and `detail::HierNode`.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "wavedb_internal.hpp"

namespace svpp::wavedb {

namespace {

std::optional<int8_t> ParseVcdTimescale(std::string_view raw) noexcept {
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
}

std::string_view FormatTimescaleVcd(int8_t exp) noexcept {
  switch (exp) {
    case 2:
      return "100s";
    case 1:
      return "10s";
    case 0:
      return "1s";
    case -1:
      return "100ms";
    case -2:
      return "10ms";
    case -3:
      return "1ms";
    case -4:
      return "100us";
    case -5:
      return "10us";
    case -6:
      return "1us";
    case -7:
      return "100ns";
    case -8:
      return "10ns";
    case -9:
      return "1ns";
    case -10:
      return "100ps";
    case -11:
      return "10ps";
    case -12:
      return "1ps";
    case -13:
      return "100fs";
    case -14:
      return "10fs";
    case -15:
      return "1fs";
    default:
      return "1ns";
  }
}

std::string EncodeVcdId(uint32_t index) {
  std::string out;
  uint32_t n = index;
  do {
    out.push_back(static_cast<char>(33u + (n % 94u)));
    n /= 94u;
  } while (n > 0u);
  return out;
}

void EmitVcdHier(std::ofstream& out, const detail::HierNode& node, bool is_root,
                 const std::vector<std::string>& vcd_ids) {
  if (!is_root) {
    out << "$scope module " << node.name << " $end\n";
  }
  for (const auto& v : node.vars) {
    const char* vkind = v.is_real ? "real " : (v.is_wire ? "wire " : "reg ");
    out << "$var " << vkind << (v.is_real ? 64u : v.width) << ' ' << vcd_ids[v.orig_index] << ' '
        << v.leaf_name << " $end\n";
  }
  for (const auto& ch : node.children) {
    EmitVcdHier(out, *ch, false, vcd_ids);
  }
  if (!is_root) {
    out << "$upscope $end\n";
  }
}

bool SkipUntilEnd(std::istream& in) {
  std::string tok;
  while (in >> tok) {
    if (tok == "$end") {
      return true;
    }
  }
  return false;
}

}  // namespace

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
  constexpr size_t kMaxScopeDepth = 256u;
  constexpr uint32_t kMaxVcdSignalWidth = 65536u;
  std::vector<std::string> scope_stack;
  size_t overflow_scope_depth = 0u;
  std::unordered_map<std::string, std::vector<SignalId>> id_map;
  bool in_header = true;
  uint64_t cur_time = 0;

  std::string tok;
  while (in >> tok) {
    if (in_header) {
      if (tok == "$comment" || tok == "$date" || tok == "$version") {
        (void)SkipUntilEnd(in);
        continue;
      }
      if (tok == "$timescale") {
        std::string pending_mag;
        std::string ts_tok;
        while (in >> ts_tok) {
          if (ts_tok == "$end") {
            break;
          }
          if (ts_tok == "1" || ts_tok == "10" || ts_tok == "100") {
            pending_mag = ts_tok;
            continue;
          }
          if (const auto exp = ParseVcdTimescale(ts_tok); exp.has_value()) {
            db.SetTimescaleExp(*exp);
            db.SetTimeunitExp(*exp);
            pending_mag.clear();
          } else if (!pending_mag.empty()) {
            const std::string combined = pending_mag + ts_tok;
            pending_mag.clear();
            if (const auto exp2 = ParseVcdTimescale(combined); exp2.has_value()) {
              db.SetTimescaleExp(*exp2);
              db.SetTimeunitExp(*exp2);
            }
          }
        }
        continue;
      }
      if (tok == "$scope") {
        std::string kind;
        std::string name;
        if ((in >> kind >> name) && kind != "$end" && name != "$end") {
          if (scope_stack.size() < kMaxScopeDepth) {
            scope_stack.push_back(std::move(name));
          } else {
            ++overflow_scope_depth;
          }
          (void)SkipUntilEnd(in);
        }
        continue;
      }
      if (tok == "$upscope") {
        if (overflow_scope_depth > 0u) {
          --overflow_scope_depth;
        } else if (!scope_stack.empty()) {
          scope_stack.pop_back();
        }
        (void)SkipUntilEnd(in);
        continue;
      }
      if (tok == "$var") {
        std::string vtype;
        std::string width_tok;
        std::string code;
        std::string name;
        if (in >> vtype >> width_tok >> code >> name) {
          // Consume optional trailing bit-range token(s) up to `$end`.
          if (name != "$end") {
            (void)SkipUntilEnd(in);
          } else {
            continue;
          }
          uint32_t width = 0;
          const char* wbegin = width_tok.data();
          const char* wend = wbegin + width_tok.size();
          const auto parsed = std::from_chars(wbegin, wend, width);
          const bool is_real_var = (vtype == "real" || vtype == "realtime");
          if (parsed.ec != std::errc{} || parsed.ptr != wend || width > kMaxVcdSignalWidth ||
              (!is_real_var && width == 0u)) {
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
          const SignalId sid =
              db.AddSignal(std::move(full), is_real_var ? 64u : width, false, is_real_var);
          id_map[code].push_back(sid);
        }
        continue;
      }
      if (tok == "$enddefinitions") {
        (void)SkipUntilEnd(in);
        in_header = false;
        continue;
      }
      continue;
    }

    if (tok == "$comment") {
      (void)SkipUntilEnd(in);
      continue;
    }
    if (tok[0] == '#') {
      if (tok.size() > 1u) {
        uint64_t parsed_t = 0;
        const char* tbegin = tok.data() + 1u;
        const char* tend = tok.data() + tok.size();
        const auto res = std::from_chars(tbegin, tend, parsed_t);
        if (res.ec == std::errc{} && res.ptr == tend) {
          cur_time = parsed_t;
        }
      }
      continue;
    }
    if (tok[0] == '$') {
      continue;
    }
    if (tok[0] == 'r' || tok[0] == 'R') {
      std::string code;
      if (in >> code) {
        if (const auto it = id_map.find(code); it != id_map.end() && tok.size() > 1u) {
          errno = 0;
          char* endp = nullptr;
          const double dv = std::strtod(tok.c_str() + 1, &endp);
          if (endp != tok.c_str() + 1 && endp != nullptr && *endp == '\0' && errno != ERANGE) {
            const Logic4 lv = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
            for (SignalId sid : it->second) {
              db.RecordTransition(sid, cur_time, 0, lv);
            }
          }
        }
      }
    } else if (tok[0] == 'b' || tok[0] == 'B') {
      std::string code;
      if (in >> code) {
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

Status WaveDb::WriteVcd(const std::filesystem::path& path, const FstDumpFilter& filter) const {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open VCD output '{}'", path.string())));
  }

  const int8_t ts =
      (filter.timescale_exp == -9 && timescale_exp_ != -9) ? timescale_exp_ : filter.timescale_exp;
  out << "$version sv++ C++23 simulator $end\n";
  out << "$timescale " << FormatTimescaleVcd(ts) << " $end\n";

  detail::HierNode root;
  std::vector<std::string> vcd_ids(signals_.size());
  uint32_t next_id = 0;
  for (size_t i = 0; i < signals_.size(); ++i) {
    if (signals_[i].ip_protected_hidden || !MatchesDumpFilter(signals_[i].path, filter)) {
      continue;
    }
    vcd_ids[i] = EncodeVcdId(next_id++);
    detail::InsertSignalIntoTree(root, signals_[i].path, signals_[i].width, false,
                                 static_cast<uint32_t>(i), signals_[i].is_real);
  }
  EmitVcdHier(out, root, true, vcd_ids);
  out << "$enddefinitions $end\n";

  const std::vector<detail::TimedEvent> events = detail::CollectSortedTimedEvents(signals_, filter);
  std::optional<uint64_t> last_t;
  for (const detail::TimedEvent& ev : events) {
    const WaveSignalRecord& s = signals_[ev.sig_idx];
    const WaveTransition& tr = s.transitions[ev.tx_idx];
    if (!last_t.has_value() || *last_t != tr.time) {
      out << '#' << tr.time << '\n';
      last_t = tr.time;
    }
    if (s.is_real) {
      const auto rv = std::bit_cast<double>(tr.value.Resize(64, false).ToU64().value_or(0));
      out << 'r' << fmt::format("{:.16g}", rv) << ' ' << vcd_ids[ev.sig_idx] << '\n';
    } else if (s.width == 1u) {
      out << Bit4ToChar(tr.value.Bit(0)) << vcd_ids[ev.sig_idx] << '\n';
    } else {
      out << 'b' << tr.value.ToVcdBits() << ' ' << vcd_ids[ev.sig_idx] << '\n';
    }
  }
  out.flush();
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed writing VCD '{}'", path.string())));
  }
  return OkStatus();
}

}  // namespace svpp::wavedb
