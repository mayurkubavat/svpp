/// @file gls_sdf_parser.cpp
/// @brief Recursive-descent IEEE 1497-2001 SDF (`DELAYFILE`) tokenizer and parser.

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/ir/gls_timing.hpp"

namespace svpp::ir {

namespace {

using svpp::base::ToLowerAscii;
using svpp::base::ToUpperAscii;

enum class SdfTokKind : uint8_t {
  kLParen,
  kRParen,
  kString,
  kAtom,
  kEof,
};

struct SdfToken {
  SdfTokKind kind = SdfTokKind::kEof;
  std::string text;
  uint32_t line = 1;
};

[[nodiscard]] Result<std::vector<SdfToken>> TokenizeSdf(std::string_view text) {
  std::vector<SdfToken> toks;
  size_t pos = 0;
  uint32_t line = 1;
  const size_t n = text.size();

  while (pos < n) {
    const char c = text[pos];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
      ++pos;
      continue;
    }
    if (c == '\n') {
      ++line;
      ++pos;
      continue;
    }
    if (c == '/' && pos + 1u < n && text[pos + 1u] == '/') {
      pos += 2u;
      while (pos < n && text[pos] != '\n') {
        ++pos;
      }
      continue;
    }
    if (c == '/' && pos + 1u < n && text[pos + 1u] == '*') {
      pos += 2u;
      bool closed = false;
      while (pos + 1u < n) {
        if (text[pos] == '\n') {
          ++line;
        }
        if (text[pos] == '*' && text[pos + 1u] == '/') {
          pos += 2u;
          closed = true;
          break;
        }
        ++pos;
      }
      if (!closed) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, fmt::format("SDF line {}: unterminated /* comment", line)));
      }
      continue;
    }
    if (c == '(') {
      toks.push_back(SdfToken{.kind = SdfTokKind::kLParen, .text = "(", .line = line});
      ++pos;
      continue;
    }
    if (c == ')') {
      toks.push_back(SdfToken{.kind = SdfTokKind::kRParen, .text = ")", .line = line});
      ++pos;
      continue;
    }
    if (c == '"') {
      const uint32_t start_line = line;
      ++pos;
      std::string val;
      bool closed = false;
      while (pos < n) {
        if (text[pos] == '\\' && pos + 1u < n) {
          val.push_back(text[pos + 1u]);
          pos += 2u;
          continue;
        }
        if (text[pos] == '"') {
          ++pos;
          closed = true;
          break;
        }
        if (text[pos] == '\n') {
          ++line;
        }
        val.push_back(text[pos++]);
      }
      if (!closed) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        fmt::format("SDF line {}: unterminated string literal", start_line)));
      }
      toks.push_back(
          SdfToken{.kind = SdfTokKind::kString, .text = std::move(val), .line = start_line});
      continue;
    }

    // Atom (identifier, path with escaped chars like `u_bus\[0\]`, or number/triplet).
    const uint32_t start_line = line;
    std::string atom;
    while (pos < n) {
      const char ch = text[pos];
      if (ch == '\\' && pos + 1u < n) {
        atom.push_back(ch);
        atom.push_back(text[pos + 1u]);
        pos += 2u;
        continue;
      }
      if (ch == '(' || ch == ')' || ch == '"' || ch == ' ' || ch == '\t' || ch == '\r' ||
          ch == '\n' || ch == '\f' || ch == '\v') {
        break;
      }
      if (ch == '/' && pos + 1u < n && (text[pos + 1u] == '/' || text[pos + 1u] == '*')) {
        break;
      }
      atom.push_back(ch);
      ++pos;
    }
    if (!atom.empty()) {
      toks.push_back(
          SdfToken{.kind = SdfTokKind::kAtom, .text = std::move(atom), .line = start_line});
    }
  }
  toks.push_back(SdfToken{.kind = SdfTokKind::kEof, .text = {}, .line = line});
  return toks;
}

[[nodiscard]] std::optional<double> ParseDoubleStrict(std::string_view s) noexcept {
  if (s.empty()) {
    return std::nullopt;
  }
  std::string tmp(s);
  char* end = nullptr;
  const double v = std::strtod(tmp.c_str(), &end);
  if (end == tmp.c_str() || *end != '\0' || !std::isfinite(v)) {
    return std::nullopt;
  }
  return v;
}

[[nodiscard]] Result<DelayTriplet> ParseTripletAtom(std::string_view atom, uint32_t line) {
  DelayTriplet tri;
  if (atom.empty()) {
    return tri;
  }
  const size_t c1 = atom.find(':');
  if (c1 == std::string_view::npos) {
    const auto v = ParseDoubleStrict(atom);
    if (!v.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, fmt::format("SDF line {}: invalid delay value '{}'", line, atom)));
    }
    return DelayTriplet::Single(*v);
  }
  const size_t c2 = atom.find(':', c1 + 1u);
  if (c2 == std::string_view::npos) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, fmt::format("SDF line {}: malformed delay triplet '{}'", line, atom)));
  }
  const std::string_view s_min = atom.substr(0, c1);
  const std::string_view s_typ = atom.substr(c1 + 1u, c2 - c1 - 1u);
  const std::string_view s_max = atom.substr(c2 + 1u);
  if (!s_min.empty()) {
    const auto v = ParseDoubleStrict(s_min);
    if (!v.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, fmt::format("SDF line {}: invalid min delay '{}'", line, s_min)));
    }
    tri.min_val = v;
  }
  if (!s_typ.empty()) {
    const auto v = ParseDoubleStrict(s_typ);
    if (!v.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, fmt::format("SDF line {}: invalid typ delay '{}'", line, s_typ)));
    }
    tri.typ_val = v;
  }
  if (!s_max.empty()) {
    const auto v = ParseDoubleStrict(s_max);
    if (!v.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, fmt::format("SDF line {}: invalid max delay '{}'", line, s_max)));
    }
    tri.max_val = v;
  }
  return tri;
}

[[nodiscard]] std::optional<double> ParseTimescaleSeconds(std::string_view num_str,
                                                          std::string_view unit_str) noexcept {
  const auto num = ParseDoubleStrict(num_str);
  if (!num.has_value() || *num <= 0.0) {
    return std::nullopt;
  }
  const std::string u = ToLowerAscii(unit_str);
  double unit_s = 0.0;
  if (u == "s") {
    unit_s = 1.0;
  } else if (u == "ms") {
    unit_s = 1e-3;
  } else if (u == "us") {
    unit_s = 1e-6;
  } else if (u == "ns") {
    unit_s = 1e-9;
  } else if (u == "ps") {
    unit_s = 1e-12;
  } else if (u == "fs") {
    unit_s = 1e-15;
  } else {
    return std::nullopt;
  }
  return (*num) * unit_s;
}

class SdfParser {
 public:
  explicit SdfParser(std::vector<SdfToken> tokens) : toks_(std::move(tokens)) {}

  [[nodiscard]] Result<SdfFile> Parse() {
    SdfFile sdf;
    SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(const std::string root_kw, ExpectAtom("DELAYFILE"));
    if (ToUpperAscii(root_kw) != "DELAYFILE") {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          fmt::format("SDF line {}: expected DELAYFILE, got '{}'", PrevLine(), root_kw)));
    }
    while (!AtEof() && !Check(SdfTokKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(const std::string kw_raw, ExpectAtom("header or CELL keyword"));
      const std::string kw = ToUpperAscii(kw_raw);
      const uint32_t kw_line = PrevLine();

      if (kw == "SDFVERSION") {
        if (!Check(SdfTokKind::kRParen)) {
          sdf.sdf_version = Advance().text;
        }
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      } else if (kw == "DESIGN") {
        if (!Check(SdfTokKind::kRParen)) {
          sdf.design_name = Advance().text;
        }
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      } else if (kw == "DIVIDER") {
        if (!Check(SdfTokKind::kRParen)) {
          const std::string div = Advance().text;
          if (!div.empty()) {
            sdf.divider = div[0];
          }
        }
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      } else if (kw == "TIMESCALE") {
        SVPP_RETURN_IF_ERROR(ParseTimescale(sdf, kw_line));
      } else if (kw == "CELL") {
        SVPP_ASSIGN_OR_RETURN(SdfCell cell, ParseCell(kw_line));
        sdf.cells.push_back(std::move(cell));
      } else {
        // Ignore informational header entries (DATE, VENDOR, PROGRAM, VERSION, VOLTAGE, PROCESS,
        // TEMPERATURE).
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      }
    }
    SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
    return sdf;
  }

 private:
  [[nodiscard]] bool AtEof() const noexcept {
    return pos_ >= toks_.size() || toks_[pos_].kind == SdfTokKind::kEof;
  }
  [[nodiscard]] const SdfToken& Peek() const noexcept {
    return toks_[std::min(pos_, toks_.size() - 1u)];
  }
  [[nodiscard]] bool Check(SdfTokKind k) const noexcept { return Peek().kind == k; }
  [[nodiscard]] uint32_t PrevLine() const noexcept {
    return pos_ > 0u ? toks_[pos_ - 1u].line : 1u;
  }
  const SdfToken& Advance() noexcept {
    if (pos_ < toks_.size()) {
      return toks_[pos_++];
    }
    return toks_.back();
  }

  [[nodiscard]] Status Expect(SdfTokKind k, std::string_view what) {
    if (Check(k)) {
      Advance();
      return OkStatus();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("SDF line {}: expected {}, got '{}'", Peek().line, what, Peek().text)));
  }

  [[nodiscard]] Result<std::string> ExpectAtom(std::string_view what) {
    if (Check(SdfTokKind::kAtom) || Check(SdfTokKind::kString)) {
      return Advance().text;
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("SDF line {}: expected {}, got '{}'", Peek().line, what, Peek().text)));
  }

  [[nodiscard]] Status SkipToRParen() {
    uint32_t depth = 1;
    while (!AtEof() && depth > 0u) {
      if (Check(SdfTokKind::kLParen)) {
        ++depth;
      } else if (Check(SdfTokKind::kRParen)) {
        --depth;
      }
      Advance();
    }
    if (depth != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, fmt::format("SDF line {}: missing closing ')'", PrevLine())));
    }
    return OkStatus();
  }

  [[nodiscard]] Status ParseTimescale(SdfFile& sdf, uint32_t line) {
    std::vector<std::string> parts;
    while (!AtEof() && !Check(SdfTokKind::kRParen)) {
      parts.push_back(Advance().text);
    }
    SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
    if (parts.empty()) {
      return OkStatus();
    }
    std::string num_str;
    std::string unit_str;
    if (parts.size() >= 2u) {
      num_str = parts[0];
      unit_str = parts[1];
    } else {
      const std::string& p = parts[0];
      size_t split = 0;
      while (split < p.size() &&
             (std::isdigit(static_cast<unsigned char>(p[split])) || p[split] == '.')) {
        ++split;
      }
      num_str = p.substr(0, split);
      unit_str = p.substr(split);
    }
    const auto secs = ParseTimescaleSeconds(num_str, unit_str);
    if (!secs.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          fmt::format("SDF line {}: invalid TIMESCALE '{} {}'", line, num_str, unit_str)));
    }
    sdf.timescale_seconds = *secs;
    sdf.has_timescale = true;
    return OkStatus();
  }

  [[nodiscard]] Result<SdfPortSpec> ParsePortSpec() {
    SdfPortSpec spec;
    if (Check(SdfTokKind::kLParen)) {
      Advance();
      SVPP_ASSIGN_OR_RETURN(const std::string kw_raw, ExpectAtom("port edge/COND"));
      const std::string kw = ToUpperAscii(kw_raw);
      if (kw == "POSEDGE") {
        spec.edge = GlsEdgeKind::kPosedge;
        SVPP_ASSIGN_OR_RETURN(spec.port, ExpectAtom("port name"));
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
      } else if (kw == "NEGEDGE") {
        spec.edge = GlsEdgeKind::kNegedge;
        SVPP_ASSIGN_OR_RETURN(spec.port, ExpectAtom("port name"));
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
      } else if (kw == "01") {
        spec.edge = GlsEdgeKind::kEdge01;
        SVPP_ASSIGN_OR_RETURN(spec.port, ExpectAtom("port name"));
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
      } else if (kw == "10") {
        spec.edge = GlsEdgeKind::kEdge10;
        SVPP_ASSIGN_OR_RETURN(spec.port, ExpectAtom("port name"));
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
      } else if (kw == "COND") {
        // `(COND expr port_spec)` — collect tokens up to final port_spec before closing `)`,
        // tracking nested parenthesis depth inside `expr`.
        std::vector<SdfToken> raw_cond;
        uint32_t paren_depth = 0;
        while (!AtEof()) {
          if (paren_depth == 0u && Check(SdfTokKind::kRParen)) {
            break;
          }
          if (paren_depth == 0u && Check(SdfTokKind::kLParen)) {
            // Look ahead: `(posedge p)` / `(negedge p)` / `(01 p)` / `(10 p)` right before `)`.
            if (pos_ + 3u < toks_.size() && toks_[pos_ + 3u].kind == SdfTokKind::kRParen &&
                pos_ + 4u < toks_.size() && toks_[pos_ + 4u].kind == SdfTokKind::kRParen) {
              const std::string sub = ToUpperAscii(toks_[pos_ + 1u].text);
              if (sub == "POSEDGE" || sub == "NEGEDGE" || sub == "01" || sub == "10") {
                SVPP_ASSIGN_OR_RETURN(SdfPortSpec inner, ParsePortSpec());
                spec.port = std::move(inner.port);
                spec.edge = inner.edge;
                break;
              }
            }
            ++paren_depth;
            raw_cond.push_back(Advance());
            continue;
          }
          if (paren_depth > 0u) {
            if (Check(SdfTokKind::kLParen)) {
              ++paren_depth;
            } else if (Check(SdfTokKind::kRParen)) {
              --paren_depth;
            }
            raw_cond.push_back(Advance());
            continue;
          }
          if (pos_ + 1u < toks_.size() && toks_[pos_ + 1u].kind == SdfTokKind::kRParen) {
            spec.port = Advance().text;
            break;
          }
          raw_cond.push_back(Advance());
        }
        for (size_t i = 0; i < raw_cond.size(); ++i) {
          if (i > 0u) {
            spec.cond_text.push_back(' ');
          }
          spec.cond_text += raw_cond[i].text;
        }
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
      } else {
        spec.port = kw_raw;
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      }
      return spec;
    }
    SVPP_ASSIGN_OR_RETURN(spec.port, ExpectAtom("port name"));
    return spec;
  }

  [[nodiscard]] Result<DelayTriplet> ParseParenthesizedTriplet() {
    SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kLParen, "'(' for delay triplet"));
    const uint32_t line = PrevLine();
    if (Check(SdfTokKind::kRParen)) {
      Advance();
      return DelayTriplet{};
    }
    std::string combined;
    while (!AtEof() && !Check(SdfTokKind::kRParen)) {
      combined += Advance().text;
    }
    SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
    return ParseTripletAtom(combined, line);
  }

  [[nodiscard]] Result<DelayTuple> ParseDelayTupleUntilRParen() {
    DelayTuple tup;
    while (!AtEof() && !Check(SdfTokKind::kRParen)) {
      if (Check(SdfTokKind::kLParen)) {
        // Optional `(RETAIN ...)` inside IOPATH — skip nested non-numeric block cleanly.
        if (pos_ + 1u < toks_.size() && ToUpperAscii(toks_[pos_ + 1u].text) == "RETAIN") {
          Advance();
          SVPP_RETURN_IF_ERROR(SkipToRParen());
          continue;
        }
        SVPP_ASSIGN_OR_RETURN(DelayTriplet tri, ParseParenthesizedTriplet());
        tup.values.push_back(tri);
      } else {
        const SdfToken& t = Advance();
        SVPP_ASSIGN_OR_RETURN(DelayTriplet tri, ParseTripletAtom(t.text, t.line));
        tup.values.push_back(tri);
      }
    }
    return tup;
  }

  [[nodiscard]] Status ParseDelayBlock(SdfCell& cell, bool is_increment) {
    while (!AtEof() && !Check(SdfTokKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(const std::string kw_raw, ExpectAtom("delay entry keyword"));
      const std::string kw = ToUpperAscii(kw_raw);
      const uint32_t entry_line = PrevLine();

      if (kw == "COND") {
        // `(COND expr (IOPATH ...))` — track parenthesized subexpressions in `expr`.
        std::string cond_str;
        uint32_t paren_depth = 0;
        while (!AtEof()) {
          if (paren_depth == 0u && Check(SdfTokKind::kRParen)) {
            break;
          }
          if (paren_depth == 0u && Check(SdfTokKind::kLParen) && pos_ + 1u < toks_.size() &&
              ToUpperAscii(toks_[pos_ + 1u].text) == "IOPATH") {
            Advance();  // '('
            Advance();  // 'IOPATH'
            SdfDelayEntry e;
            e.kind = SdfDelayEntry::Kind::kIopath;
            e.is_increment = is_increment;
            e.line = entry_line;
            SVPP_ASSIGN_OR_RETURN(e.src, ParsePortSpec());
            e.src.cond_text = cond_str;
            SVPP_ASSIGN_OR_RETURN(e.dst, ParsePortSpec());
            SVPP_ASSIGN_OR_RETURN(e.delays, ParseDelayTupleUntilRParen());
            SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
            cell.delays.push_back(std::move(e));
            break;
          }
          if (Check(SdfTokKind::kLParen)) {
            ++paren_depth;
          } else if (Check(SdfTokKind::kRParen) && paren_depth > 0u) {
            --paren_depth;
          }
          if (!cond_str.empty()) {
            cond_str.push_back(' ');
          }
          cond_str += Advance().text;
        }
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      } else if (kw == "IOPATH") {
        SdfDelayEntry e;
        e.kind = SdfDelayEntry::Kind::kIopath;
        e.is_increment = is_increment;
        e.line = entry_line;
        SVPP_ASSIGN_OR_RETURN(e.src, ParsePortSpec());
        SVPP_ASSIGN_OR_RETURN(e.dst, ParsePortSpec());
        SVPP_ASSIGN_OR_RETURN(e.delays, ParseDelayTupleUntilRParen());
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
        cell.delays.push_back(std::move(e));
      } else if (kw == "INTERCONNECT") {
        SdfDelayEntry e;
        e.kind = SdfDelayEntry::Kind::kInterconnect;
        e.is_increment = is_increment;
        e.line = entry_line;
        SVPP_ASSIGN_OR_RETURN(e.src, ParsePortSpec());
        SVPP_ASSIGN_OR_RETURN(e.dst, ParsePortSpec());
        SVPP_ASSIGN_OR_RETURN(e.delays, ParseDelayTupleUntilRParen());
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
        cell.delays.push_back(std::move(e));
      } else if (kw == "PORT") {
        SdfDelayEntry e;
        e.kind = SdfDelayEntry::Kind::kPort;
        e.is_increment = is_increment;
        e.line = entry_line;
        SVPP_ASSIGN_OR_RETURN(e.dst, ParsePortSpec());
        SVPP_ASSIGN_OR_RETURN(e.delays, ParseDelayTupleUntilRParen());
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
        cell.delays.push_back(std::move(e));
      } else if (kw == "NETDELAY") {
        SdfDelayEntry e;
        e.kind = SdfDelayEntry::Kind::kNetDelay;
        e.is_increment = is_increment;
        e.line = entry_line;
        SVPP_ASSIGN_OR_RETURN(e.dst, ParsePortSpec());
        SVPP_ASSIGN_OR_RETURN(e.delays, ParseDelayTupleUntilRParen());
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
        cell.delays.push_back(std::move(e));
      } else if (kw == "DEVICE") {
        SdfDelayEntry e;
        e.kind = SdfDelayEntry::Kind::kDevice;
        e.is_increment = is_increment;
        e.line = entry_line;
        if (!Check(SdfTokKind::kLParen) && !Check(SdfTokKind::kRParen)) {
          e.dst.port = Advance().text;
        }
        SVPP_ASSIGN_OR_RETURN(e.delays, ParseDelayTupleUntilRParen());
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
        cell.delays.push_back(std::move(e));
      } else {
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      }
    }
    return Expect(SdfTokKind::kRParen, "')'");
  }

  [[nodiscard]] Status ParseTimingCheckBlock(SdfCell& cell) {
    while (!AtEof() && !Check(SdfTokKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(const std::string kw_raw, ExpectAtom("TIMINGCHECK keyword"));
      const std::string kw = ToUpperAscii(kw_raw);
      const uint32_t entry_line = PrevLine();

      SdfTimingCheckEntry tc;
      tc.line = entry_line;
      bool recognized = true;
      bool two_ports = true;
      bool two_limits = false;

      if (kw == "SETUP") {
        tc.kind = TimingCheckKind::kSetup;
      } else if (kw == "HOLD") {
        tc.kind = TimingCheckKind::kHold;
      } else if (kw == "SETUPHOLD") {
        tc.kind = TimingCheckKind::kSetupHold;
        two_limits = true;
      } else if (kw == "RECOVERY") {
        tc.kind = TimingCheckKind::kRecovery;
      } else if (kw == "REMOVAL") {
        tc.kind = TimingCheckKind::kRemoval;
      } else if (kw == "RECREM") {
        tc.kind = TimingCheckKind::kRecRem;
        two_limits = true;
      } else if (kw == "WIDTH") {
        tc.kind = TimingCheckKind::kWidth;
        two_ports = false;
      } else if (kw == "PERIOD") {
        tc.kind = TimingCheckKind::kPeriod;
        two_ports = false;
      } else if (kw == "SKEW") {
        tc.kind = TimingCheckKind::kSkew;
      } else if (kw == "TIMESKEW") {
        tc.kind = TimingCheckKind::kTimeSkew;
      } else if (kw == "FULLSKEW") {
        tc.kind = TimingCheckKind::kFullSkew;
        two_limits = true;
      } else if (kw == "NOCHANGE") {
        tc.kind = TimingCheckKind::kNoChange;
        two_limits = true;
      } else {
        recognized = false;
      }

      if (!recognized) {
        SVPP_RETURN_IF_ERROR(SkipToRParen());
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(tc.arg1, ParsePortSpec());
      if (two_ports) {
        SVPP_ASSIGN_OR_RETURN(tc.arg2, ParsePortSpec());
      }
      if (!Check(SdfTokKind::kRParen)) {
        SVPP_ASSIGN_OR_RETURN(tc.limit1, ParseParenthesizedTriplet());
      }
      if (two_limits && !Check(SdfTokKind::kRParen)) {
        SVPP_ASSIGN_OR_RETURN(tc.limit2, ParseParenthesizedTriplet());
      }
      SVPP_RETURN_IF_ERROR(SkipToRParen());
      cell.timing_checks.push_back(std::move(tc));
    }
    return Expect(SdfTokKind::kRParen, "')'");
  }

  [[nodiscard]] Result<SdfCell> ParseCell(uint32_t cell_line) {
    SdfCell cell;
    cell.line = cell_line;
    while (!AtEof() && !Check(SdfTokKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(const std::string kw_raw, ExpectAtom("CELL entry keyword"));
      const std::string kw = ToUpperAscii(kw_raw);
      if (kw == "CELLTYPE") {
        if (!Check(SdfTokKind::kRParen)) {
          cell.celltype = Advance().text;
        }
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      } else if (kw == "INSTANCE") {
        if (Check(SdfTokKind::kRParen)) {
          cell.instance.clear();
          Advance();
        } else {
          cell.instance = Advance().text;
          if (cell.instance == "*") {
            cell.is_wildcard = true;
          }
          SVPP_RETURN_IF_ERROR(SkipToRParen());
        }
      } else if (kw == "DELAY") {
        while (!AtEof() && !Check(SdfTokKind::kRParen)) {
          SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kLParen, "'('"));
          SVPP_ASSIGN_OR_RETURN(const std::string dkw_raw, ExpectAtom("ABSOLUTE/INCREMENT"));
          const std::string dkw = ToUpperAscii(dkw_raw);
          if (dkw == "ABSOLUTE") {
            SVPP_RETURN_IF_ERROR(ParseDelayBlock(cell, false));
          } else if (dkw == "INCREMENT") {
            SVPP_RETURN_IF_ERROR(ParseDelayBlock(cell, true));
          } else {
            SVPP_RETURN_IF_ERROR(SkipToRParen());
          }
        }
        SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
      } else if (kw == "TIMINGCHECK") {
        SVPP_RETURN_IF_ERROR(ParseTimingCheckBlock(cell));
      } else {
        SVPP_RETURN_IF_ERROR(SkipToRParen());
      }
    }
    SVPP_RETURN_IF_ERROR(Expect(SdfTokKind::kRParen, "')'"));
    return cell;
  }

  std::vector<SdfToken> toks_;
  size_t pos_ = 0;
};

}  // namespace

Result<SdfFile> ParseSdfString(std::string_view text, std::string_view virtual_name) {
  auto toks = TokenizeSdf(text);
  if (!toks.has_value()) {
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       fmt::format("{}: {}", virtual_name, toks.error().message)));
  }
  SdfParser parser(std::move(*toks));
  auto parsed = parser.Parse();
  if (!parsed.has_value()) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, fmt::format("{}: {}", virtual_name, parsed.error().message)));
  }
  return parsed;
}

Result<SdfFile> ParseSdfFile(const std::filesystem::path& path) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open SDF file '{}'", path.string())));
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return ParseSdfString(oss.str(), path.string());
}

}  // namespace svpp::ir
